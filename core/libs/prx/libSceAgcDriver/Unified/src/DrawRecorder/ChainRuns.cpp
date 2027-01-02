#include "prx/libSceAgcDriver/Unified/src/DrawRecorder/Recorder.hpp"

namespace AgcDriver::Unified::Record {

namespace {

inline void DrawRecorder::keepOwners(const Hand& hand, Graphics::Recorder& recorder, const Resolve::ResolvedDraw& draw) {
    const auto& opener = *hand.chain->opener;
    const auto serial = hand.chain->serial;
    for (std::size_t index = 0; index < draw.stages.size(); ++index) {
        const auto& owners = draw.stages[index].owners;
        const auto& held = opener.stages[index].owners;
        for (std::size_t owner = 0; owner < owners.size(); ++owner) {
            if (owner >= held.size() || held[owner] != owners[owner]) keepOwnerOnce(recorder, serial, owners[owner]);
        }
    }
}

inline void DrawRecorder::settleTargetMemo() {
    auto& memo = recordTargetMemo;
    const auto* table = Resolve::Surfaces();
    memo.valid = table != nullptr && (table->Retirements() == memo.surfaceRetirements || std::ranges::none_of(memo.targetRecords, [](const auto& record) { return record == nullptr || record->retired; }));
    if (!memo.valid) return;
    memo.surfaceRetirements = table->Retirements();
    memo.depthGeneration = Images::Depths().Generation();
}

inline void DrawRecorder::followPlan(const Resolve::ResolvedDraw& draw) {
    const auto& facts = draw.operation.structure;
    RecordPlans::SharedRuns().Follow(draw.operation.queue, facts.run, facts.position, facts.Present() ? facts.key : reinterpret_cast<std::uintptr_t>(draw.lanePlan.get()));
}

inline bool DrawRecorder::followsRuns() {
    static const bool plain = !Downgrades::Active();
    return plain;
}

inline std::uint32_t DrawRecorder::depthWritesOf(const Graphics::State& state) {
    if (!state.depth.has_value()) return 0u;
    return (state.depthWrite ? 1u : 0u) | (state.stencilTest && writesStencil(state) ? 2u : 0u);
}

inline bool DrawRecorder::comparesNext() {
    if (DrawChain::Chosen() == DrawChain::Mode::Compare && chainCompareTurn % DrawChain::CompareEvery() == 0u) return true;
    if (DrawPacks::Chosen() == DrawChain::Mode::Compare && packCompareTurn % DrawPacks::CompareEvery() == 0u) return true;
    ++chainCompareTurn;
    ++packCompareTurn;
    return false;
}

inline bool DrawRecorder::continueFollowed(Hand& hand, Graphics::Recorder& recorder, const Resolve::ResolvedDraw& draw, Follow& follow) {
    if (follow.commands != VK_NULL_HANDLE && hand.chainOwed.empty() && hand.chainWrites.empty() && hand.chain->fenced == follow.fenced && (follow.anyReads || !hand.chain->anyReads) && hand.chainPairs.empty() && !recorder.PassHoldsWrites() && (!recorder.CountingSamples() || recorder.SamplesRunning())) return true;
    hand.chainPairs.insert(hand.chainPairs.end(), hand.chainOwed.begin(), hand.chainOwed.end());
    Graphics::PassAccess access{hand.chainPairs, hand.chainWrites, {}, {}};
    access.anyReads = hand.chain->anyReads;
    access.step = passStepOf(draw);
    follow.commands = recorder.ContinueDrawPass(hand.chain->passKey, hand.chain->fenced, access);
    if (follow.commands == VK_NULL_HANDLE) {
        if (!hand.chainOwed.empty()) {
            hand.chainScope = {};
            hand.packUse->alone = true;
            ++packCounts.alone;
        }
        return false;
    }
    hand.chainOwed.clear();
    follow.fenced = hand.chain->fenced;
    follow.anyReads |= access.anyReads;
    return true;
}

inline bool DrawRecorder::openInRun(Hand& hand, const Context& context, const RunDraw& item, DrawChain::Miss shape) {
    if (gpuImagesProgram(**item.draw) != nullptr) return false;
    auto* const base = hand.chain;
    runMiss = openDirect(hand, context, *item.draw, *item.parameters, shape);
    if (runMiss != DrawChain::Miss::None) {
        runMissed = item.draw->get();
        return false;
    }
    if (prepareChain(hand, context)) return true;
    closeDirect(hand, base);
    return false;
}

inline bool DrawRecorder::endsRun(Follow& follow, RunEnd why, DrawChain::Miss miss) {
    follow.end = why;
    follow.miss = miss;
    return false;
}

inline bool DrawRecorder::followDraw(Hand& hand, const Context& context, Graphics::Recorder& recorder, std::span<const RunDraw> rest, Follow& follow) {
    using DrawChain::Miss;
    const auto& item = rest.front();
    const auto& draw = **item.draw;
    const auto& entry = item.pack->draws[item.packDraw];
    if (entry.step != follow.step && (recorder.PassHoldsWrites() || passDepth.read != 0u)) return endsRun(follow, RunEnd::Step);
    if (draw.state == nullptr || draw.aheadPipeline.Get() == nullptr) return endsRun(follow, RunEnd::Pipeline);
    if (comparesNext()) return endsRun(follow, RunEnd::Compared);
    const bool otherState = draw.state.get() != follow.state;
    if (otherState) {
        follow.placesStages = draw.state->stages.mesh.has_value() || draw.state->stages.tessellation.has_value();
        const auto written = depthWritesOf(*draw.state);
        if ((written & ~follow.allowed) != 0u) return endsRun(follow, RunEnd::DepthAspects);
        follow.written = written;
    }
    if (follow.placesStages && !DrawChain::MeshFits(*draw.state, *item.parameters)) return endsRun(follow, RunEnd::Stages);
    auto shape = Miss::None;
    if (const auto miss = chainCurrent(hand, context, draw, shape); miss != Miss::None) return endsRun(follow, RunEnd::Items, miss);
    if (shape == Miss::None && hand.chain->picksImages) return endsRun(follow, RunEnd::PicksImages);
    auto* const base = hand.chain;
    const bool opens = shape != Miss::None;
    if (opens && !openInRun(hand, context, item, shape)) return endsRun(follow, RunEnd::Items, runMiss == Miss::None ? shape : runMiss);
    if (!opens && !hand.chain->prepared && !prepareChain(hand, context)) return endsRun(follow, RunEnd::Unprepared);
    if (!opens && !shareDepth(passStepOf(draw), hand.chain->samplesDepth, follow.written != 0u)) return endsRun(follow, RunEnd::DepthTurn);
    if (followOnSetup(hand, context, recorder, rest, opens, otherState, follow)) return true;
    if (opens) closeDirect(hand, base);
    return false;
}

inline bool DrawRecorder::followOnSetup(Hand& hand, const Context& context, Graphics::Recorder& recorder, std::span<const RunDraw> rest, bool opens, bool otherState, Follow& follow) {
    using DrawChain::Miss;
    const auto& item = rest.front();
    const auto& draw = **item.draw;
    const auto& parameters = *item.parameters;
    const PackedDraw source{item.pack, item.packDraw, item.owner};
    if (chainReadsUnnamed(hand) && wakeFor(draw)) return endsRun(follow, RunEnd::Sleeping);
    openChainRanges(hand, draw, recorder);
    hand.packReader = &draw;
    hand.packRun = rest;
    const auto* const packed = packedDraw(hand, context, recorder, source);
    hand.packRun = {};
    if (packed == nullptr) return endsRun(follow, RunEnd::Pack);
    if (!notePackWrites(hand, *source.pack, *packed)) return endsRun(follow, RunEnd::Writes);
    if (opens && verifyDirect(hand, recorder) != Miss::None) return endsRun(follow, RunEnd::Images);
    if (verifyUnnamed(hand, recorder) != Miss::None) return endsRun(follow, RunEnd::UnnamedReads);
    std::optional<EncodedDraws::Block> block;
    bool crossedMarker = false;
    if (const auto count = encodedDraws(hand, recorder, rest, crossedMarker); count != 0u) block = placeBlock(hand, item, count, recorder.CompletedThrough());
    if (!block.has_value()) {
        auto& next = hand.chain->Next();
        next.arguments = VK_NULL_HANDLE;
        next.argumentOffset = 0;
        next.argumentCopy = 0;
        next.mesh.reset();
        if (buildPacked(hand, context, *source.pack, *packed, parameters, next, recorder.CompletedThrough()) != Miss::None) return endsRun(follow, RunEnd::Data);
        if (follow.placesStages && (!placeTessellationLevels(*draw.state, draw.stages, next.block) || !placeChainMesh(hand, context, draw, parameters))) return endsRun(follow, RunEnd::Stages);
    }
    if (!continueFollowed(hand, recorder, draw, follow)) return endsRun(follow, RunEnd::Pass);
    follow.emitted = true;
    if (opens) {
        keepDirect(hand, recorder, draw);
        ++chainCounts.direct;
        ++chainCounts.openedInRuns;
    }
    follow.taken = block.has_value() ? block->count : 1u;
    if (block.has_value()) {
        sendBlock(hand, context, recorder, follow.commands, rest.first(follow.taken), *block);
        if (crossedMarker) recorder.SealPassWriteOnly();
    } else emitChain(hand, context, recorder, follow.commands, draw, parameters);
    if (!opens) keepOwners(hand, recorder, draw);
    followPlan(draw);
    for (std::uint32_t at = 1; at < follow.taken; ++at) {
        const auto& call = item.pack->calls[item.packDraw + at];
        RecordPlans::SharedRuns().Follow(draw.operation.queue, call.run, call.position, call.key);
    }
    if (otherState) {
        if (follow.repeats != 0u) noteExtent(*follow.last, follow.repeats);
        follow.repeats = 0u;
        follow.state = draw.state.get();
    }
    follow.repeats += follow.taken;
    follow.last = rest[follow.taken - 1u].draw->get();
    follow.writers[follow.written] = follow.last;
    if (const auto notes = Events::ThreadNotes(); notes != follow.notes) {
        takeNotes(follow.notes);
        follow.notes = notes;
    }
    return true;
}

inline void DrawRecorder::endRun(const Context& context, Graphics::Recorder& recorder, const Follow& follow, const Pm4::DrawParameters& parameters, std::size_t count) {
    const auto depthRecord = recordTargetMemo.depthRecord;
    if (depthRecord != nullptr) {
        depthRecord->MarkDrawn();
        totals.depthRecordDraws += count;
    }
    recordingProgram = follow.last->stages.back().program.codeAddress;
    for (const auto* writer : follow.writers) {
        if (writer == nullptr) continue;
        const bool sameNotedPass = lastNotedPassRecorder == follow.recorder && lastNotedPassGen == follow.generation && lastNotedPassSerial == follow.serial;
        noteDrawWritten(context, recorder, *writer->state, writer->stages, depthRecord, recordTargetMemo.targetRecords, sameNotedPass, follow.serial);
    }
    settleTargetMemo();
    noteExtent(*follow.last, follow.repeats);
    RecordPlans::Note(RecordPlans::Count::Operations, count);
    lastHangDrawWork = static_cast<std::uint64_t>(parameters.indexCount) * std::max(parameters.instanceCount, 1u);
    totals.passesContinued += count;
    totals.recorded += count;
    chainCounts.chained += count;
    chainCounts.followed += count;
}

inline void DrawRecorder::passStores(const RunDraw& next, std::size_t index, RunSteps& steps, Follow& follow) {
    for (const auto& store : next.stores) {
        if (!storePasses(store.address, store.bytes, store.count)) drawChainBreaks().fetch_add(1u, std::memory_order_acq_rel);
    }
    steps.PassStores(index);
    follow.notes = Events::ThreadNotes();
}

inline std::size_t DrawRecorder::followRun(Hand& hand, const Context& context, std::uint32_t step, std::span<const RunDraw> run, std::size_t ahead, RunSteps& steps, DrawChain::Miss* stopMiss, bool* passedStopStores) {
    if (stopMiss != nullptr) *stopMiss = DrawChain::Miss::None;
    if (passedStopStores != nullptr) *passedStopStores = false;
    const auto& pass = hand.chain->open ? *hand.chain : passBase;
    if (!pass.open || hand.chain->expecting || context.recorder == nullptr || !recordTargetMemo.valid) return 0u;
    auto& recorder = *context.recorder;
    const auto started = TickClock::now();
    if (runNotes.Pending()) flushRunNotes(RecordPlans::Flush::Reader);
    refreshTapeDepth();
    Follow follow;
    follow.notes = Events::ThreadNotes();
    follow.recorder = pass.recorder;
    follow.generation = pass.generation;
    follow.serial = pass.serial;
    follow.step = step;
    const auto* depth = recordTargetMemo.depthRecord.get();
    if (depth != nullptr && lastNotedDepthRecord == depth) follow.allowed = ((lastNotedDepthAspects & VK_IMAGE_ASPECT_DEPTH_BIT) != 0u ? 1u : 0u) | ((lastNotedDepthAspects & VK_IMAGE_ASPECT_STENCIL_BIT) != 0u ? 2u : 0u);
    std::size_t done = 0;
    std::string reason;
    bool stopStoresDone = false;
    try {
        while (done < run.size()) {
            steps.Prefetch(done + ahead);
            if (run[done].apart) {
                passStores(run[done], done + ahead, steps, follow);
                stopStoresDone = true;
            } else {
                stopStoresDone = false;
            }
            follow.emitted = false;
            if (!followDraw(hand, context, recorder, run.subspan(done), follow)) break;
            stopStoresDone = false;
            done += follow.taken;
        }
    } catch (const std::exception& error) {
        reason = std::string("draw of a run failed: ") + error.what();
    }
    leaveBase(hand);
    runStopped = done < run.size() ? run[done].draw->get() : nullptr;
    if (stopMiss != nullptr && done < run.size() && reason.empty()) *stopMiss = follow.miss;
    if (passedStopStores != nullptr && done < run.size()) *passedStopStores = stopStoresDone;
    ++totals.runs;
    if (done == run.size()) ++totals.runEnds[static_cast<std::size_t>(RunEnd::Items)];
    else if (!reason.empty()) ++totals.runEnds[static_cast<std::size_t>(RunEnd::Failed)];
    else if (follow.miss != DrawChain::Miss::None) ++totals.runMisses[static_cast<std::size_t>(follow.miss)];
    else ++totals.runEnds[static_cast<std::size_t>(follow.end)];
    if (Events::ThreadNotes() != follow.notes && done < run.size()) takeNotes(follow.notes);
    if (follow.last != nullptr) endRun(context, recorder, follow, *run[done == 0u ? 0u : done - 1u].parameters, done);
    const auto spent = elapsed(started);
    totals.nanoseconds += spent;
    chainCounts.nanoseconds += spent;
    StageCosts::Note(StageCosts::Stage::Record, spent, done);
    if (reason.empty()) return done;
    dropBase();
    if (!follow.emitted) return done;
    const auto& draw = **run[done].draw;
    ++chainCounts.misses[static_cast<std::size_t>(DrawChain::Miss::Failed)];
    noteStages(draw, Downgrades::Kind::Dropped, reason);
    refuse(reason);
    Downgrades::RefuseExistingPath(draw.stages.back().program.codeAddress, "draw", "dropped while recording: " + reason);
    return done + 1u;
}

inline void DrawRecorder::finishChained(Hand& hand, const Context& context, Graphics::Recorder& recorder, const Resolve::ResolvedDraw& draw, const Pm4::DrawParameters& parameters) {
    keepOwners(hand, recorder, draw);
    auto& memo = recordTargetMemo;
    const auto depthRecord = memo.depthRecord;
    if (depthRecord != nullptr) {
        depthRecord->MarkDrawn();
        totals.depthRecordDraws++;
    }
    recordingProgram = draw.stages.back().program.codeAddress;
    const bool sameNotedPass = lastNotedPassRecorder == hand.chain->recorder && lastNotedPassGen == hand.chain->generation && lastNotedPassSerial == hand.chain->serial;
    noteDrawWritten(context, recorder, *draw.state, draw.stages, depthRecord, memo.targetRecords, sameNotedPass, hand.chain->serial);
    settleTargetMemo();
    if (parameters.indirect.has_value()) {
        prepatchedArguments.erase({draw.operation.queue, draw.operation.submission, draw.operation.packetOffset});
        totals.indirect++;
        if (hand.chain->Last().argumentCopy == 0u) totals.mirrorArguments++;
    }
    followPlan(draw);
    RecordPlans::Note(RecordPlans::Count::Operations);
    lastHangDrawWork = parameters.indirect ? 0u : static_cast<std::uint64_t>(parameters.indexCount) * std::max(parameters.instanceCount, 1u);
    totals.passesContinued++;
    totals.recorded++;
    noteExtent(draw);
    noteStagesWork(draw, Downgrades::Work::Draw, 0);
    Downgrades::NoteDrawWork(draw.stages.front().program.codeAddress, draw.stages.back().program.codeAddress, static_cast<std::uint64_t>(parameters.indexCount) * std::max(parameters.instanceCount, 1u), parameters.indirect.has_value());
    noteUses(draw, "draw");
}

inline DrawChain::Miss DrawRecorder::recordChained(Hand& hand, const Context& context, const std::shared_ptr<const Resolve::ResolvedDraw>& offer, const Pm4::DrawParameters& parameters, const PackedDraw& source, bool& emitted, std::span<const RunDraw> run) {
    using DrawChain::Miss;
    leaveBase(hand);
    auto shape = Miss::None;
    const bool missed = std::exchange(runMissed, nullptr) == offer.get();
    if (offer->state != nullptr && !DrawChain::MeshFits(*offer->state, parameters)) return Miss::Stages;
    if (const auto miss = chainCurrent(hand, context, *offer, shape); miss != Miss::None) return miss;
    if (shape == Miss::None) return recordOnChain(hand, context, *offer, parameters, source, false, emitted, run);
    if (missed) return runMiss;
    auto* base = hand.chain;
    if (const auto miss = openDirect(hand, context, offer, parameters, shape); miss != Miss::None) return miss;
    const auto miss = recordOnChain(hand, context, *offer, parameters, source, true, emitted, run);
    if (miss != Miss::None) closeDirect(hand, base);
    else ++chainCounts.direct;
    return miss;
}

inline DrawChain::Miss DrawRecorder::askUsual(Hand& hand, const Context& context, Graphics::Recorder& recorder, const Resolve::ResolvedDraw& draw, const Pm4::DrawParameters& parameters) {
    using DrawChain::Miss;
    if (const auto miss = askChainInputs(hand, recorder, draw, parameters); miss != Miss::None) return miss;
    if (const auto miss = askChainKnown(hand, draw); miss != Miss::None) return miss;
    hand.chainReader = &draw;
    const auto miss = verifyChain(hand, context, recorder);
    hand.chainReader = nullptr;
    return miss;
}

inline DrawChain::Miss DrawRecorder::recordOnChain(Hand& hand, const Context& context, const Resolve::ResolvedDraw& draw, const Pm4::DrawParameters& parameters, const PackedDraw& source, bool direct, bool& emitted, std::span<const RunDraw> run) {
    using DrawChain::Miss;
    auto& recorder = *context.recorder;
    if (!direct && !shareDepth(passStepOf(draw), hand.chain->samplesDepth, depthWritesOf(*draw.state) != 0u)) return Miss::Feedback;
    if (!hand.chain->prepared && !prepareChain(hand, context)) {
        ++chainCounts.refusals[static_cast<std::size_t>(DrawChain::Refusal::Bindings)];
        setChainOpen(hand, hand.chain, false);
        return Miss::NotOpen;
    }
    if (parameters.indirect.has_value() && parameters.indirect->count > 1u && !context.multiDrawIndirect) return Miss::Indirect;
    if (!direct && hand.chain->picksImages) {
        if (const auto miss = readyGpuImages(hand, context, draw); miss != Miss::None) return miss;
    }
    if (runNotes.Pending()) flushRunNotes(RecordPlans::Flush::Reader);
    const auto notes = Events::ThreadNotes();
    wakeChained(hand, draw);
    openChainRanges(hand, draw, recorder);
    hand.packReader = &draw;
    hand.packRun = run;
    const auto* const packed = packedDraw(hand, context, recorder, source);
    hand.packRun = {};
    const bool usual = packed == nullptr || (DrawPacks::Chosen() == DrawChain::Mode::Compare && packCompareTurn++ % DrawPacks::CompareEvery() == 0u);
    const bool compares = usual && packed != nullptr && buildPacked(hand, context, *source.pack, *packed, parameters, hand.packNext, recorder.CompletedThrough()) == Miss::None;
    std::string difference;
    if (compares && askChainInputs(hand, recorder, draw, parameters) == Miss::None && askChainKnown(hand, draw) == Miss::None) difference = packUncovered(hand, *source.pack, source.index);
    if (compares) openChainRanges(hand, draw, recorder);
    if (const auto miss = usual ? askUsual(hand, context, recorder, draw, parameters) : notePackWrites(hand, *source.pack, *packed) ? Miss::None : Miss::Written; miss != Miss::None) return miss;
    if (const auto miss = direct ? verifyDirect(hand, recorder) : Miss::None; miss != Miss::None) return miss;
    if (const auto miss = verifyUnnamed(hand, recorder); miss != Miss::None) return miss;
    if (const auto miss = usual ? buildChain(hand, context, draw, parameters, recorder.CompletedThrough()) : buildPacked(hand, context, *source.pack, *packed, parameters, hand.chain->Next(), recorder.CompletedThrough()); miss != Miss::None) return miss;
    if (!usual) {
        if (const auto miss = findArguments(hand, draw, parameters); miss != Miss::None) return miss;
        if (const auto miss = placeArguments(hand, context, parameters, recorder.CompletedThrough()); miss != Miss::None) return miss;
    }
    if (compares) comparePacked(hand, draw, parameters, source, std::move(difference));
    if (!placeTessellationLevels(*draw.state, draw.stages, hand.chain->Next().block) || !placeChainMesh(hand, context, draw, parameters)) return Miss::Layout;
    const bool noted = Events::ThreadNotes() != notes;
    const bool sparesSetups = noted && notesSpareSetups(notes);
    const bool harmless = sparesSetups && !notesReachSetup(draw, notedRanges);
    const bool closesNoted = sparesSetups;
    hand.chainPairs.insert(hand.chainPairs.end(), hand.chainOwed.begin(), hand.chainOwed.end());
    Graphics::PassAccess access{hand.chainPairs, hand.chainWrites, {}, {}};
    access.anyReads = hand.chain->anyReads;
    access.step = passStepOf(draw);
    if (DrawChain::Chosen() == DrawChain::Mode::Compare && chainCompareTurn++ % DrawChain::CompareEvery() == 0u) {
        if (!recorder.ContinuesDrawPass(hand.chain->passKey, hand.chain->fenced, access)) return Miss::Pass;
        if (direct) keepDirect(hand, recorder, draw);
        hand.chain->expecting = true;
        chainEndedIn = nullptr;
        hand.chain->later = false;
        hand.chain->noted = noted && !harmless;
        return Miss::None;
    }
    const auto commands = recorder.ContinueDrawPass(hand.chain->passKey, hand.chain->fenced, access);
    if (commands == VK_NULL_HANDLE) {
        if (!hand.chainOwed.empty()) {
            hand.chainScope = {};
            hand.packUse->alone = true;
            ++packCounts.alone;
        }
        return Miss::Pass;
    }
    hand.chainOwed.clear();
    emitted = true;
    if (direct) keepDirect(hand, recorder, draw);
    emitChain(hand, context, recorder, commands, draw, parameters);
    finishChained(hand, context, recorder, draw, parameters);
    if (closesNoted) closeNotedSetups();
    else if (noted) dropBase();
    return Miss::None;
}

}

}
