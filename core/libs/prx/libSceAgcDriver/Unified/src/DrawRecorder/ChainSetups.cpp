#include "prx/libSceAgcDriver/Unified/src/DrawRecorder/Recorder.hpp"

namespace AgcDriver::Unified::Record {

namespace {

inline bool DrawRecorder::chainAllowed() {
    static const bool allowed = DrawChain::Chosen() != DrawChain::Mode::Off && RouteMemory::ServesOwned() && !splitTimersEnabled();
    return allowed && !tapeDiagnostics();
}

inline void DrawRecorder::registerWrites(std::uint64_t serial, std::span<const std::pair<std::uint64_t, std::uint64_t>> writes) {
    const auto* table = Resolve::Surfaces();
    const auto now = RegisteredWrites{GuestAllocations::GuestAllocationsGeneration_nid_postfix(), table != nullptr ? table->Creations() : 0u, Images::Depths().Generation(), serial, ResidencyService::Get().Removals(), {}};
    if (!registeredWrites.SameTime(now)) {
        registeredWrites.allocations = now.allocations;
        registeredWrites.creations = now.creations;
        registeredWrites.depths = now.depths;
        registeredWrites.serial = now.serial;
        registeredWrites.removals = now.removals;
        registeredWrites.ranges.clear();
    }
    for (const auto& range : writes) {
        if (std::ranges::find(registeredWrites.ranges, range) == registeredWrites.ranges.end()) registeredWrites.ranges.push_back(range);
    }
}

inline bool DrawRecorder::isRegisteredWrite(const std::pair<std::uint64_t, std::uint64_t>& range, std::uint64_t serial) const {
    if (registeredWrites.ranges.empty()) return false;
    const auto* table = Resolve::Surfaces();
    const auto now = RegisteredWrites{GuestAllocations::GuestAllocationsGeneration_nid_postfix(), table != nullptr ? table->Creations() : 0u, Images::Depths().Generation(), serial, ResidencyService::Get().Removals(), {}};
    return registeredWrites.SameTime(now)
        && std::ranges::find(registeredWrites.ranges, range) != registeredWrites.ranges.end()
        && MemoryCore::Get().Pages().NoFaultsIn(range.first, range.second - range.first);
}

inline bool DrawRecorder::registerBufferWrites(const Context& context, const Resolve::ResolvedDraw& draw, std::uint64_t serial, std::span<const std::pair<std::uint64_t, std::uint64_t>> writes, bool allowsUpload) {
    if (writes.empty() || passStepOf(draw) == 0u || serial == 0u || !apartFromImages(writes)) return false;
    const auto allocations = GuestAllocations::GuestAllocationsGeneration_nid_postfix();
    const auto removals = ResidencyService::Get().Removals();
    std::uint64_t coveredMask = 0u;
    if (writes.size() > 64u) return false;
    struct Target {
        std::uint64_t address = 0;
        std::uint64_t bytes = 0;
        std::uint64_t noteAddress = 0;
        std::uint64_t noteBytes = 0;
    };
    std::array<Target, DrawPacks::MaxWrites> targets{};
    std::size_t targetCount = 0u;
    for (const auto& stage : draw.stages) {
        if (stage.program.variant == nullptr) continue;
        const std::size_t many = stage.program.variant->info.bindings.knownBufferCount;
        if (many == 0u) continue;
        if (stage.knownBuffers.size() != many) return false;
        for (std::size_t index = 0; index < many; ++index) {
            const auto& span = stage.knownBuffers[index];
            if (!span.written) continue;
            if (span.address == 0u || span.bytes == 0u) {
                if (!span.empty) return false;
                continue;
            }
            if (span.bytes > DrawInputs::KnownBufferLimitBytes || targetCount == targets.size()) return false;
            auto first = span.address + span.bytes;
            auto last = span.address;
            for (std::size_t at = 0; at < writes.size(); ++at) {
                const auto& [begin, end] = writes[at];
                if (begin < span.address || end > span.address + span.bytes) continue;
                coveredMask |= std::uint64_t{1} << at;
                first = std::min(first, begin);
                last = std::max(last, end);
            }
            const auto noteAddress = first < last ? first : span.address;
            const auto noteBytes = first < last ? last - first : span.bytes;
            if (!allowsUpload && (!knownWriteNoted(noteAddress, noteBytes, serial, allocations) || mirroredWrite(span.address, span.bytes, removals) == 0u)) return false;
            targets[targetCount++] = {span.address, span.bytes, noteAddress, noteBytes};
        }
    }
    const auto allMask = writes.size() == 64u ? ~std::uint64_t{0} : (std::uint64_t{1} << writes.size()) - 1u;
    if (coveredMask != allMask) return false;
    if (allowsUpload) {
        for (std::size_t at = 0; at < targetCount; ++at) {
            const auto& target = targets[at];
            if (mirrorKnownWrite(target.address, target.bytes, serial, target.noteAddress, target.noteBytes) == 0u) return false;
        }
        if (!knownWrites.empty()) {
            landWrites();
            scheduleLandings(context);
        }
    }
    Events::NoteRanges(writes, 0, "draw buffer writes");
    for (const auto& [begin, end] : writes) {
        main.chainRanges.Remove(begin, end - begin);
        std::erase_if(main.chainVertices, [&](const VertexRange& held) { return held.address < end && begin < held.address + held.bytes; });
    }
    ++main.chainRangesEpoch;
    registerWrites(serial, writes);
    return true;
}

inline void DrawRecorder::setChainOpen(Hand& hand, std::size_t slot, bool open) {
    hand.chains[slot].open = open;
    const auto bit = std::uint64_t{1} << (slot & 63u);
    if (open) hand.chainOpenMask[slot >> 6u] |= bit;
    else hand.chainOpenMask[slot >> 6u] &= ~bit;
}

inline void DrawRecorder::setChainOpen(Hand& hand, Chain* chain, bool open) {
    chain->open = open;
    if (chain >= hand.chains.data() && chain < hand.chains.data() + hand.chains.size()) {
        const auto slot = static_cast<std::size_t>(chain - hand.chains.data());
        const auto bit = std::uint64_t{1} << (slot & 63u);
        if (open) hand.chainOpenMask[slot >> 6u] |= bit;
        else hand.chainOpenMask[slot >> 6u] &= ~bit;
    }
}

inline void DrawRecorder::clearChainShapeIndex(Hand& hand) {
    hand.chainShapeInserted = 0u;
    if (++hand.chainShapeStamp == 0u) {
        hand.chainShapeIndex.fill({});
        hand.chainShapeStamp = 1u;
    }
}

inline void DrawRecorder::insertChainShape(Hand& hand, std::uint64_t shape, std::size_t slot) {
    if (shape == 0u) return;
    if (hand.chainShapeInserted >= (Hand::ChainShapeSlots * 3u) / 4u) {
        rebuildChainShapeIndex(hand);
        return;
    }
    const auto bucket = static_cast<std::size_t>((shape * 0x9e3779b97f4a7c15ull) >> 55u) & (Hand::ChainShapeSlots - 1u);
    for (std::size_t probe = 0; probe < Hand::ChainShapeSlots; ++probe) {
        auto& entry = hand.chainShapeIndex[(bucket + probe) & (Hand::ChainShapeSlots - 1u)];
        if (entry.stamp != hand.chainShapeStamp) {
            entry = {shape, hand.chainShapeStamp, static_cast<std::uint16_t>(slot)};
            ++hand.chainShapeInserted;
            return;
        }
        const auto existing = static_cast<std::size_t>(entry.slot);
        if (!hand.chains[existing].open || hand.chainShapes[existing] != entry.shape) {
            entry = {shape, hand.chainShapeStamp, static_cast<std::uint16_t>(slot)};
            return;
        }
    }
}

inline void DrawRecorder::rebuildChainShapeIndex(Hand& hand) {
    clearChainShapeIndex(hand);
    for (std::size_t word = 0; word < hand.chainOpenMask.size(); ++word) {
        for (auto bits = hand.chainOpenMask[word]; bits != 0u; bits &= bits - 1u) {
            const auto index = (word << 6u) + static_cast<std::size_t>(std::countr_zero(bits));
            if (index >= hand.chainsUsed) break;
            const auto shape = hand.chainShapes[index];
            if (shape == 0u) continue;
            const auto bucket = static_cast<std::size_t>((shape * 0x9e3779b97f4a7c15ull) >> 55u) & (Hand::ChainShapeSlots - 1u);
            for (std::size_t probe = 0; probe < Hand::ChainShapeSlots; ++probe) {
                auto& entry = hand.chainShapeIndex[(bucket + probe) & (Hand::ChainShapeSlots - 1u)];
                if (entry.stamp != hand.chainShapeStamp) {
                    entry = {shape, hand.chainShapeStamp, static_cast<std::uint16_t>(index)};
                    ++hand.chainShapeInserted;
                    break;
                }
            }
        }
    }
}

inline std::size_t DrawRecorder::pickChainSlot(const Hand& hand, std::size_t limit, const Chain* keep) {
    if (hand.chainsUsed < limit) return hand.chainsUsed;
    const std::size_t keepSlot = (keep >= hand.chains.data() && keep < hand.chains.data() + limit) ? static_cast<std::size_t>(keep - hand.chains.data()) : limit;
    for (std::size_t word = 0; word * 64u < limit; ++word) {
        const auto remaining = limit - word * 64u;
        auto freeBits = ~hand.chainOpenMask[word] & (remaining >= 64u ? ~std::uint64_t{0} : (std::uint64_t{1} << remaining) - 1u);
        if (keepSlot >= word * 64u && keepSlot < (word + 1u) * 64u) freeBits &= ~(std::uint64_t{1} << (keepSlot & 63u));
        if (freeBits != 0u) return (word << 6u) + static_cast<std::size_t>(std::countr_zero(freeBits));
    }
    std::size_t victim = keepSlot == 0u ? 1u : 0u;
    std::uint32_t oldest = hand.chainLastUsed[victim];
    for (std::size_t index = 0; index < limit; ++index) {
        if (index == keepSlot) continue;
        if (hand.chainLastUsed[index] < oldest) {
            oldest = hand.chainLastUsed[index];
            victim = index;
        }
    }
    return victim;
}

inline void DrawRecorder::dropChains() {
    pauseChains();
    main.directPrepDraw = nullptr;
    if (main.chainsUsed == 0u) return;
    for (std::size_t word = 0; word < main.chainOpenMask.size(); ++word) {
        for (auto bits = main.chainOpenMask[word]; bits != 0u; bits &= bits - 1u) {
            const auto index = (word << 6u) + static_cast<std::size_t>(std::countr_zero(bits));
            if (index >= main.chainsUsed) break;
            auto& held = main.chains[index];
            main.chainShapes[index] = 0u;
            main.chainLastUsed[index] = 0u;
            held.open = false;
            held.opener.reset();
            held.pipeline.reset();
        }
    }
    main.chainOpenMask = {};
    main.chainsUsed = 0u;
    main.chainUseClock = 0u;
    clearChainShapeIndex(main);
}

inline bool DrawRecorder::apartFromImages(Graphics::GuestRangeList writes) {
    const auto* table = Resolve::Surfaces();
    if (table == nullptr) return false;
    const auto creations = table->Creations();
    const auto depths = Images::Depths().Generation();
    if (std::exchange(apartCreations, creations) != creations || std::exchange(apartDepths, depths) != depths) apartWrites = {};
    for (const auto& write : writes) {
        if (write.first >= write.second || std::ranges::find(apartWrites, write) != apartWrites.end()) continue;
        const auto bytes = write.second - write.first;
        const auto over = table->Overlapping(write.first, bytes);
        if (std::ranges::any_of(over, [&](const auto& record) { return std::ranges::find(writtenRecords, record) == writtenRecords.end(); }) || Images::Depths().Overlaps(write.first, bytes, true)) return false;
        if (over.empty()) apartWrites[apartNext++ % apartWrites.size()] = write;
    }
    return true;
}

inline bool DrawRecorder::overlapsAny(std::uint64_t begin, std::uint64_t end, std::span<const std::pair<std::uint64_t, std::uint64_t>> ranges) {
    const auto next = std::ranges::upper_bound(ranges, begin, {}, &std::pair<std::uint64_t, std::uint64_t>::second);
    return next != ranges.end() && next->first < end;
}

inline bool DrawRecorder::notesReachSetup(const Resolve::ResolvedDraw& draw, std::span<const std::pair<std::uint64_t, std::uint64_t>> ranges) {
    if (std::ranges::any_of(draw.stages, [](const auto& stage) { return stage.tableMap != nullptr; })) return true;
    for (std::size_t index = draw.imageBegin; index < draw.uses.size(); ++index) {
        const auto& use = draw.uses[index];
        if (use.size != 0u && overlapsAny(use.address, use.address + use.size, ranges)) return true;
    }
    return false;
}

inline bool DrawRecorder::notesSpareSetups(std::uint64_t since) {
    if (!Events::ThreadNotesSince(since, notedRanges)) return false;
    return true;
}

inline void DrawRecorder::takeNotes(std::uint64_t since) {
    if (notesSpareSetups(since)) return closeNotedSetups();
    dropBase();
}

inline void DrawRecorder::dropBase() {
    passStartHandoff.offer = nullptr;
    passStartHandoff.pipeline.reset();
    passBase.open = false;
    passBase.opener.reset();
    dropChains();
}

inline bool DrawRecorder::standOnBase(Hand& hand, Graphics::Recorder& recorder) {
    if (!passBase.open || passBase.recorder != recorder.Id() || !recorder.RenderPassOpen() || passBase.generation != recorder.RenderPassGeneration() || passBase.serial != recorder.OpenBatchSerial()) return false;
    const auto* table = Resolve::Surfaces();
    const auto& residency = ResidencyService::Get();
    passBase.breaks = drawChainBreaks().load(std::memory_order_acquire);
    passBase.creations = table != nullptr ? table->Creations() : 0u;
    passBase.retirements = table != nullptr ? table->Retirements() : 0u;
    passBase.depthGeneration = Images::Depths().Generation();
    passBase.removals = residency.Removals();
    passBase.detaches = residency.Detaches();
    passBase.mapRetireEpoch = mapRetireEpoch;
    passBase.targetEpoch = recordTargetMemoEpoch;
    passBase.targets = passTargets.size();
    passBase.heap = Resolve::HeapDevice();
    hand.chain = &passBase;
    ++chainCounts.fromPass;
    return true;
}

inline void DrawRecorder::closeNotedSetups() {
    bool closedAny = false;
    for (std::size_t word = 0; word < main.chainOpenMask.size(); ++word) {
        for (auto bits = main.chainOpenMask[word]; bits != 0u; bits &= bits - 1u) {
            const auto index = (word << 6u) + static_cast<std::size_t>(std::countr_zero(bits));
            if (index >= main.chainsUsed) break;
            auto& held = main.chains[index];
            if (!notesReachSetup(*held.opener, notedRanges)) continue;
            main.chainShapes[index] = 0u;
            main.chainLastUsed[index] = 0u;
            setChainOpen(main, index, false);
            held.opener.reset();
            held.pipeline.reset();
            closedAny = true;
        }
    }
    if (!main.chain->open) {
        std::size_t firstOpen = main.chainsUsed;
        for (std::size_t word = 0; word < main.chainOpenMask.size(); ++word) {
            if (main.chainOpenMask[word] != 0u) {
                firstOpen = (word << 6u) + static_cast<std::size_t>(std::countr_zero(main.chainOpenMask[word]));
                break;
            }
        }
        if (firstOpen >= main.chainsUsed) return dropChains();
        main.chain = &main.chains[firstOpen];
        main.chain->bound = false;
        main.chain->matched = false;
        main.chain->expecting = false;
    }
    if (closedAny) rebuildChainShapeIndex(main);
}

inline void DrawRecorder::keepChains(Graphics::Recorder& recorder) {
    if (!main.chain->open || !inOpenPass(*main.chain, recorder)) return dropChains();
    ++chainCounts.keptOver;
    drawChainOpen().store(true, std::memory_order_release);
}

inline DrawChain::Miss DrawRecorder::sameChain(const Resolve::ResolvedDraw& opener, const Resolve::ResolvedDraw& draw) {
    const auto miss = DrawChain::SameKeyedShape(opener, draw);
    if (DrawChain::Chosen() != DrawChain::Mode::Compare || shapeCompareTurn++ % DrawChain::CompareEvery() != 0u) return miss;
    const auto whole = DrawChain::SameShape(opener, draw);
    if (miss == DrawChain::Miss::None && whole != DrawChain::Miss::None) {
        ++chainCounts.differed;
        std::fprintf(stderr, "[recode-draw-chain-differs] program %016llx: the shape key hides another %s\n", static_cast<unsigned long long>(Downgrades::ProgramHash(draw.stages.back().program.codeAddress)), std::string(DrawChain::MissName(whole)).c_str());
    }
    return whole;
}

inline void DrawRecorder::takeChainSlot(const Resolve::ResolvedDraw& draw, Graphics::Recorder& recorder) {
    if (main.chain->open && !inOpenPass(*main.chain, recorder)) dropChains();
    if (main.chainsUsed == 0u) {
        main.chain = &main.chains.front();
        main.chainNext = 0u;
        return;
    }
    const auto limit = DrawChain::Held();
    if (limit < 2u || !main.chain->open || sameChain(*main.chain->opener, draw) == DrawChain::Miss::None) return;
    main.chainNext = pickChainSlot(main, limit, nullptr);
    main.chain = &main.chains[main.chainNext];
}

inline DrawChain::Miss DrawRecorder::findChain(Hand& hand, const Resolve::ResolvedDraw& draw) {
    auto miss = hand.chain->open ? sameChain(*hand.chain->opener, draw) : DrawChain::Miss::NotOpen;
    if (miss == DrawChain::Miss::None) {
        if (hand.chain >= hand.chains.data() && hand.chain < hand.chains.data() + hand.chains.size()) {
            hand.chainLastUsed[static_cast<std::size_t>(hand.chain - hand.chains.data())] = ++hand.chainUseClock;
        }
        return miss;
    }
    const auto limit = DrawChain::Held();
    if (limit < 2u || hand.chainsUsed == 0u) return miss;
    const auto* found = draw.aheadPipeline.Get();
    if (found == nullptr || found->shape == 0u) return miss;
    const auto bucket = static_cast<std::size_t>((found->shape * 0x9e3779b97f4a7c15ull) >> 55u) & (Hand::ChainShapeSlots - 1u);
    for (std::size_t probe = 0; probe < Hand::ChainShapeSlots; ++probe) {
        const auto& entry = hand.chainShapeIndex[(bucket + probe) & (Hand::ChainShapeSlots - 1u)];
        if (entry.stamp != hand.chainShapeStamp) break;
        if (entry.shape != found->shape) continue;
        const auto index = static_cast<std::size_t>(entry.slot);
        auto& held = hand.chains[index];
        if (hand.chainShapes[index] != found->shape || &held == hand.chain || !held.open) continue;
        if (const auto differs = sameChain(*held.opener, draw); differs != DrawChain::Miss::None) {
            miss = std::max(miss, differs);
            continue;
        }
        hand.chain = &held;
        hand.chainLastUsed[index] = ++hand.chainUseClock;
        hand.chain->bound = false;
        hand.chain->matched = false;
        hand.chain->expecting = false;
        ++chainCounts.switched;
        return DrawChain::Miss::None;
    }
    return miss;
}

inline DrawChain::Refusal DrawRecorder::chainRefusal(const Resolve::ResolvedDraw& draw, std::span<const Resolve::ResolvedStage> stages, const Graphics::Recorder& recorder, const std::shared_ptr<Graphics::Pipeline>& pipeline, const std::shared_ptr<Images::DepthRecord>& depthRecord, bool forced, bool anyWrites, bool knownWrites) {
    if (!chainAllowed()) return DrawChain::Refusal::Diagnostics;
    if (!recorder.RenderPassOpen()) return DrawChain::Refusal::Pass;
    if (forced) return DrawChain::Refusal::Forced;
    if (anyWrites || (!knownWrites && !passWritesScratch.empty()) || !stageStorageImages.empty() || !residentsScratch.empty()) return DrawChain::Refusal::Writes;
    const auto& state = *draw.state;
    if (!draw.complete) return DrawChain::Refusal::Incomplete;
    if (!DrawChain::PlainStages(state) || layoutUsesGds(draw.layout) || ringAddress == 0u) return DrawChain::Refusal::Shape;
    if (gpuImagesProgram(draw) != nullptr) return DrawChain::Refusal::GpuImages;
    const auto* ahead = draw.aheadPipeline.Get();
    if (ahead == nullptr || ahead->pipeline.lock().get() != static_cast<const void*>(pipeline.get())) return DrawChain::Refusal::Pipeline;
    if (!recordTargetMemo.valid || recordTargetMemo.recorder != recorder.Id() || recordTargetMemo.generation != recorder.RenderPassGeneration() || (depthRecord != nullptr && (depthRecord->PendingClear() || depthRecord->HasPendingUpdates()))) return DrawChain::Refusal::Memos;
    if (readsPassTargets(passReadsScratch, passStepOf(draw))) return DrawChain::Refusal::Feedback;
    for (const auto& stage : stages) {
        const auto access = shaderUnattributedBdaAccess(stage);
        if (access.stores) return DrawChain::Refusal::UnnamedStores;
    }
    return DrawChain::Refusal::None;
}

inline void DrawRecorder::rememberBase(Graphics::Recorder& recorder, const ChainStart& start) {
    const auto& memo = recordTargetMemo;
    if (!chainAllowed() || !recorder.RenderPassOpen() || start.forced || start.anyWrites || !passWritesScratch.empty() || !stageStorageImages.empty() || !residentsScratch.empty()) return;
    if (!memo.valid || memo.recorder != recorder.Id() || memo.generation != recorder.RenderPassGeneration() || (start.depthRecord != nullptr && (start.depthRecord->PendingClear() || start.depthRecord->HasPendingUpdates()))) return;
    if (readsPassTargets(passReadsScratch, passStepOf(**chainOffer))) return;
    passBase.opener = *chainOffer;
    passBase.recorder = recorder.Id();
    passBase.generation = recorder.RenderPassGeneration();
    passBase.serial = recorder.OpenBatchSerial();
    passBase.clearGeneration = metadataClears != nullptr ? metadataClears->PendingGeneration() : 0u;
    passBase.passKey = start.passKey;
    passBase.fenced = start.fenced;
    passBase.open = true;
    drawChainOpen().store(true, std::memory_order_release);
}

inline void DrawRecorder::openChain(const Resolve::ResolvedDraw& draw, std::span<const Resolve::ResolvedStage> stages, Graphics::Recorder& recorder, const ChainStart& start) {
    if (chainOffer == nullptr || chainOffer->get() != &draw) {
        dropChains();
        return;
    }
    if (chainQuiet || start.sparesSetups) rememberBase(recorder, start);
    if (!chainQuiet) {
        main.chain->matched = false;
        if (start.sparesSetups) keepChains(recorder);
        else dropChains();
        ++chainCounts.refusals[static_cast<std::size_t>(DrawChain::Refusal::Noted)];
        return;
    }
    if (std::exchange(main.chain->matched, false) && !main.chain->noted) {
        setChainOpen(main, main.chain, true);
        drawChainOpen().store(true, std::memory_order_release);
        return;
    }
    if (const auto refusal = chainRefusal(draw, stages, recorder, start.pipeline, start.depthRecord, start.forced, start.anyWrites, start.knownWrites); refusal != DrawChain::Refusal::None) {
        if (start.knownWrites || DrawChain::LeavesSetups(refusal)) keepChains(recorder);
        else dropChains();
        if (start.knownWrites && main.chain->open) registerWrites(recorder.OpenBatchSerial(), passWritesScratch);
        ++chainCounts.refusals[static_cast<std::size_t>(refusal)];
        return;
    }
    takeChainSlot(draw, recorder);
    if (start.knownWrites) registerWrites(recorder.OpenBatchSerial(), passWritesScratch);
    const auto* table = Resolve::Surfaces();
    main.chain->prepared = false;
    main.chain->bound = false;
    main.chain->fenced = start.fenced;
    main.chain->samplesDepth = start.samplesDepth;
    main.chain->anyReads = start.anyReads;
    noteUnnamedReads(*main.chain, stages);
    main.chain->split = start.split;
    main.chain->opener = *chainOffer;
    const auto slot = static_cast<std::size_t>(main.chain - main.chains.data());
    main.chainShapes[slot] = draw.aheadPipeline.Get()->shape;
    main.chainLastUsed[slot] = ++main.chainUseClock;
    main.chainsUsed = std::max(main.chainsUsed, slot + 1u);
    if (start.knownWrites) main.chain->writes.assign(passWritesScratch.begin(), passWritesScratch.end());
    else main.chain->writes.clear();
    main.chain->writeAllocations = GuestAllocations::GuestAllocationsGeneration_nid_postfix();
    main.chain->pipeline = start.pipeline;
    main.chain->recorder = recorder.Id();
    main.chain->generation = recorder.RenderPassGeneration();
    main.chain->serial = recorder.OpenBatchSerial();
    main.chain->breaks = drawChainBreaks().load(std::memory_order_acquire);
    main.chain->creations = table != nullptr ? table->Creations() : 0u;
    main.chain->retirements = table != nullptr ? table->Retirements() : 0u;
    main.chain->depthGeneration = Images::Depths().Generation();
    main.chain->clearGeneration = metadataClears != nullptr ? metadataClears->PendingGeneration() : 0u;
    main.chain->removals = ResidencyService::Get().Removals();
    main.chain->detaches = ResidencyService::Get().Detaches();
    main.chain->mapRetireEpoch = mapRetireEpoch;
    main.chain->targetEpoch = recordTargetMemoEpoch;
    main.chain->targets = passTargets.size();
    main.chain->heap = Resolve::HeapDevice();
    main.chain->pageTable = start.pageTable;
    main.chain->sets = start.sets;
    main.chain->pushStages = start.pushStages;
    main.chain->passKey = start.passKey;
    main.chain->timedProgram = start.timedProgram;
    main.chain->slots.resize(stages.size());
    main.chain->tables.assign(stages.size(), nullptr);
    for (std::size_t index = 0; index < stages.size(); ++index) {
        if (DrawChain::Chosen() == DrawChain::Mode::Compare) main.chain->tables[index] = stageTableMap(index, stages[index]);
        main.chain->slots[index].clear();
        if (hasStageOverrides && index < stageOverridesScratch.size() && stageOverridesScratch[index].hasWords) main.chain->slots[index] = stageOverridesScratch[index].slots;
    }
    setChainOpen(main, slot, true);
    insertChainShape(main, main.chainShapes[slot], slot);
    drawChainOpen().store(true, std::memory_order_release);
    ++chainCounts.opened;
}

inline DrawRecorder::ChainPrepEntry* DrawRecorder::findChainPrep(const Resolve::ResolvedDraw& draw) {
    const auto* made = draw.aheadPipeline.Get();
    if (made == nullptr || made->hash == 0u || made->shape == 0u || draw.stages.empty() || draw.stages.size() > 4u || draw.state == nullptr) return nullptr;
    const auto setIndex = static_cast<std::size_t>(((made->hash ^ made->shape) * 0x9e3779b97f4a7c15ull) >> 55u) & (ChainPrepSets - 1u);
    auto& set = chainPrepCache[setIndex];
    const bool meshStage = draw.state->stages.mesh.has_value();
    for (auto& entry : set) {
        if (!entry.valid || entry.pipelineHash != made->hash || entry.drawShape != made->shape || entry.alignment != alignment
            || entry.stageCount != draw.stages.size() || entry.bindingCount != draw.layout.bindings.size()
            || entry.split != draw.layout.split || entry.meshStage != meshStage) continue;
        bool sameResults = true;
        for (std::size_t i = 0; i < draw.stages.size(); ++i) {
            if (entry.stageResults[i] != draw.stages[i].program.result.get()) {
                sameResults = false;
                break;
            }
        }
        if (sameResults) return &entry;
    }
    std::size_t victim = ChainPrepWays;
    for (std::size_t i = 0; i < ChainPrepWays; ++i) {
        if (!set[i].valid) {
            victim = i;
            break;
        }
    }
    if (victim == ChainPrepWays) victim = chainPrepNext[setIndex]++ & (ChainPrepWays - 1u);
    auto& entry = set[victim];
    entry = {};
    entry.pipelineHash = made->hash;
    entry.drawShape = made->shape;
    entry.alignment = alignment;
    entry.stageCount = static_cast<std::uint32_t>(draw.stages.size());
    entry.bindingCount = static_cast<std::uint32_t>(draw.layout.bindings.size());
    entry.split = draw.layout.split;
    entry.meshStage = meshStage;
    auto& shaders = shadersScratch;
    shaders.clear();
    for (std::size_t i = 0; i < draw.stages.size(); ++i) {
        const auto& stage = draw.stages[i];
        entry.stageResults[i] = stage.program.result.get();
        shaders.push_back({stage.program.stage, stage.program.result.get(), stage.program.pushOffset});
        if (entry.timedProgram == 0u || stage.program.stage == ShaderRecompiler::ShaderStage::Fragment) entry.timedProgram = stage.program.codeAddress;
    }
    entry.pushStages = Graphics::PushConstantStages(shaders) | (meshStage ? VkShaderStageFlags{VK_SHADER_STAGE_MESH_BIT_EXT} : VkShaderStageFlags{0});
    entry.meshWindow = Graphics::UsesMeshWindow(shaders);
    entry.fragOutputs = fragmentOutputs(shaders);
    entry.wordsOk = true;
    entry.precheckStagesOk = true;
    for (const auto& stage : draw.stages) {
        if (stage.program.result->readsDepthRemapPush) {
            entry.precheckStagesOk = false;
            break;
        }
    }
    for (std::size_t idx = 0; idx < draw.layout.bindings.size(); ++idx) {
        const auto& binding = draw.layout.bindings[idx];
        if (binding.count != 1u || binding.source == Bindings::Source::Guest || (binding.source == Bindings::Source::TableMap && draw.stages.at(binding.stage).tableMap == nullptr)) {
            entry.precheckStagesOk = false;
        }
        if (binding.set < 2u) {
            if (binding.source == Bindings::Source::PageTable) entry.hasPageTable[binding.set] = true;
            else if (binding.source == Bindings::Source::Fault) entry.hasFault[binding.set] = true;
            else if (binding.source == Bindings::Source::TableMap) entry.hasTableMap[binding.set] = true;
        }
        if (binding.count != 1u || binding.set > 1u || binding.stage >= draw.stages.size()) {
            entry.wordsOk = false;
            continue;
        }
        if (binding.source == Bindings::Source::PageTable || binding.source == Bindings::Source::Fault || binding.source == Bindings::Source::TableMap) continue;
        if (!isDynamicWordsBinding(binding) || entry.wordCounts[binding.set] == entry.wordIdx[binding.set].size()) {
            entry.wordsOk = false;
            continue;
        }
        entry.wordIdx[binding.set][entry.wordCounts[binding.set]++] = static_cast<std::uint16_t>(idx);
    }
    entry.packsOk = entry.wordsOk && DrawPacks::LayOut(draw, alignment, entry.packed) && entry.packed.blockCount == entry.wordCounts[0] + entry.wordCounts[1];
    entry.valid = true;
    return &entry;
}

inline bool DrawRecorder::prepareChain(Hand& hand, const Context& context) {
    const auto& opener = *hand.chain->opener;
    if (opener.stages.front().program.vertexAttributes.size() > ChainVertexBuffers) return false;
    const ChainPrepEntry* prep = nullptr;
    if (hand.directPrepDraw == &opener) {
        prep = hand.directPrep;
        hand.directPrepDraw = nullptr;
    } else {
        prep = findChainPrep(opener);
    }
    if (prep != nullptr) {
        if (!prep->wordsOk) return false;
        hand.chain->wordCounts = prep->wordCounts;
        for (std::size_t set = 0; set < 2u; ++set) {
            for (std::uint32_t i = 0; i < prep->wordCounts[set]; ++i) {
                hand.chain->words[set][i] = &opener.layout.bindings[prep->wordIdx[set][i]];
            }
        }
        hand.chain->meshWindow = prep->meshWindow;
        if (hand.chain->meshWindow) Graphics::PrepareMeshWindow(context);
        hand.chain->masked = maskedOutputs(*opener.state, prep->fragOutputs);
        hand.chain->packs = packArena != 0u && prep->packsOk;
        if (hand.chain->packs) hand.chain->packed = prep->packed;
        for (std::size_t stage = 0; hand.chain->packs && stage < hand.chain->slots.size(); ++stage) {
            const auto& place = hand.chain->packed.stages[stage];
            hand.chain->packs = hand.chain->slots[stage].empty() || (place.slots != DrawPacks::NoPlace && hand.chain->slots[stage].size() * sizeof(std::uint32_t) <= place.slotBytes);
        }
        const auto& stages = opener.state->stages;
        hand.chain->encodes = hand.chain->packs && !hand.chain->meshWindow && !stages.mesh.has_value() && !stages.tessellation.has_value();
        hand.chain->encoded = false;
        hand.chain->prepared = true;
        return true;
    }
    hand.chain->wordCounts = {};
    for (const auto& binding : opener.layout.bindings) {
        if (binding.count != 1u || binding.set > 1u || binding.stage >= opener.stages.size()) return false;
        if (binding.source == Bindings::Source::PageTable || binding.source == Bindings::Source::Fault || binding.source == Bindings::Source::TableMap) continue;
        if (!isDynamicWordsBinding(binding) || hand.chain->wordCounts[binding.set] == hand.chain->words[binding.set].size()) return false;
        hand.chain->words[binding.set][hand.chain->wordCounts[binding.set]++] = &binding;
    }
    auto& shaders = shadersScratch;
    shaders.clear();
    for (const auto& stage : opener.stages) shaders.push_back({stage.program.stage, stage.program.result.get(), stage.program.pushOffset});
    hand.chain->meshWindow = Graphics::UsesMeshWindow(shaders);
    if (hand.chain->meshWindow) Graphics::PrepareMeshWindow(context);
    hand.chain->masked = maskedOutputs(*opener.state, fragmentOutputs(shaders));
    hand.chain->packs = packArena != 0u && DrawPacks::LayOut(opener, alignment, hand.chain->packed) && hand.chain->packed.blockCount == hand.chain->wordCounts[0] + hand.chain->wordCounts[1];
    for (std::size_t stage = 0; hand.chain->packs && stage < hand.chain->slots.size(); ++stage) {
        const auto& place = hand.chain->packed.stages[stage];
        hand.chain->packs = hand.chain->slots[stage].empty() || (place.slots != DrawPacks::NoPlace && hand.chain->slots[stage].size() * sizeof(std::uint32_t) <= place.slotBytes);
    }
    const auto& stages = opener.state->stages;
    hand.chain->encodes = hand.chain->packs && !hand.chain->meshWindow && !stages.mesh.has_value() && !stages.tessellation.has_value();
    hand.chain->encoded = false;
    hand.chain->prepared = true;
    return true;
}

inline DrawChain::Miss DrawRecorder::chainCurrent(Hand& hand, const Context& context, const Resolve::ResolvedDraw& draw, DrawChain::Miss& shape) {
    using DrawChain::Miss;
    auto& recorder = *context.recorder;
    shape = findChain(hand, draw);
    if (hand.chain->open && hand.chain->breaks != drawChainBreaks().load(std::memory_order_acquire)) {
        if (!passBase.open) return Miss::Broken;
        dropChains();
        shape = Miss::Broken;
    }
    if (!hand.chain->open && !standOnBase(hand, recorder)) return shape == Miss::Broken ? shape : Miss::NotOpen;
    if (device != context.device || recorder.Id() != hand.chain->recorder || !recorder.RenderPassOpen() || recorder.RenderPassGeneration() != hand.chain->generation || recorder.OpenBatchSerial() != hand.chain->serial) return Miss::Pass;
    const auto* table = Resolve::Surfaces();
    if (table == nullptr || table->Creations() != hand.chain->creations || table->Retirements() != hand.chain->retirements || Resolve::HeapDevice() != hand.chain->heap) return Miss::Surfaces;
    if (table->HasWork() || table->HasEvicted() || Resolve::StorageHeapPressure()) return Miss::Work;
    if (Images::Depths().Generation() != hand.chain->depthGeneration) return Miss::Depths;
    const auto& memo = recordTargetMemo;
    if (!memo.valid || memo.recorder != hand.chain->recorder || memo.generation != hand.chain->generation || memo.surfaceRetirements != hand.chain->retirements || memo.depthGeneration != hand.chain->depthGeneration || recordTargetMemoEpoch != hand.chain->targetEpoch || passTargets.size() != hand.chain->targets) return Miss::Targets;
    if (memo.depthRecord != nullptr && memo.depthRecord->HasPendingUpdates()) return Miss::Depths;
    if ((metadataClears != nullptr ? metadataClears->PendingGeneration() : 0u) != hand.chain->clearGeneration) return Miss::Clears;
    const auto& residency = ResidencyService::Get();
    if (residency.Removals() != hand.chain->removals || residency.Detaches() != hand.chain->detaches) return Miss::Residency;
    if (!pendingTableStores.empty() || mapRetireEpoch != hand.chain->mapRetireEpoch || (hand.chain->pageTable != VK_NULL_HANDLE && mirrorTableHandle() != hand.chain->pageTable)) return Miss::Queued;
    return Miss::None;
}

inline SampledMemo* DrawRecorder::sampledMemoFor(const Heap::DeferredImage& deferred, std::size_t slot) {
    const SampledMemoKey key{deferred.request.kind, deferred.request.words};
    auto& fast = sampledFast[slot];
    if (fast.memo != nullptr && fast.key == key) return fast.memo;
    const auto found = sampledMemos.find(key);
    if (found == sampledMemos.end()) return nullptr;
    fast = {key, &found->second};
    return &found->second;
}

inline void DrawRecorder::seekImages(const Resolve::ResolvedDraw& draw) {
    directSeen.clear();
    for (const auto& stage : draw.stages) {
        for (const auto& deferred : stage.deferredImages) {
            if ((deferred.request.flags & Heap::RequestFlag::Storage) != 0u) continue;
            const auto slot = sampledPlace({deferred.request.kind, deferred.request.words});
            CpuCacheProfile::PrefetchRead(&sampledFast[slot]);
            directSeen.push_back({slot, nullptr});
        }
    }
}

inline void DrawRecorder::seekMemos(const Resolve::ResolvedDraw& draw) {
    std::size_t at = 0;
    for (const auto& stage : draw.stages) {
        for (const auto& deferred : stage.deferredImages) {
            if ((deferred.request.flags & Heap::RequestFlag::Storage) != 0u) continue;
            auto& seen = directSeen[at++];
            seen.memo = sampledMemoFor(deferred, seen.slot);
            if (seen.memo == nullptr) return;
            const auto* const lines = reinterpret_cast<const std::byte*>(seen.memo);
            for (std::size_t offset = 0; offset < sizeof(SampledMemo); offset += 64u) CpuCacheProfile::PrefetchRead(lines + offset);
        }
    }
    for (const auto& seen : directSeen) {
        const auto* const place = static_cast<const std::byte*>(seen.memo->place);
        if (place == nullptr) continue;
        for (std::size_t offset = 0; offset < sizeof(Images::Surface); offset += 64u) CpuCacheProfile::PrefetchRead(place + offset);
        CpuCacheProfile::PrefetchRead(place - 16);
        CpuCacheProfile::PrefetchRead(seen.memo->vulkan);
    }
}

inline bool DrawRecorder::metadataPlaceOpen(const Images::Surface& record, std::span<const std::uint32_t, 8> words) const {
    if (metadataClears == nullptr || Images::MetadataAccessOf(words) != Images::MetadataAccess::Compressed || ShaderRecompiler::GcnGuestShaders()) return false;
    const auto place = Images::MetadataPlaceOf(words);
    return place.surface == record.key.address && !metadataClears->PlaceIsSettled(place.surface, record.key.bytes, place.metadata);
}

inline void DrawRecorder::keepArray(Graphics::Recorder& recorder, SampledMemo& memo, const std::shared_ptr<Images::DepthArray>& array) {
    if (const auto serial = recorder.OpenBatchSerial(); serial == 0u || memo.keptSerial != serial) {
        recorder.Keep(array);
        memo.keptSerial = serial;
    }
    totals.depthRecordsSampled++;
    totals.depthArraysSampled++;
}

inline void DrawRecorder::rememberArray(const SampledMemoKey& key, std::size_t fast, const std::shared_ptr<Images::DepthArray>& array, std::uint32_t slot, std::uint64_t depths) {
    if (sampledMemos.size() >= SampledMemosKept) forgetSampled();
    SampledMemo memo;
    memo.array = array;
    memo.gathered = true;
    memo.depths = depths;
    memo.slot = slot;
    memo.heap = Resolve::HeapDevice();
    auto& stored = (sampledMemos[key] = std::move(memo));
    sampledFast[fast] = {key, &stored};
}

inline bool DrawRecorder::directArray(Graphics::Recorder& recorder, SampledMemo& memo, std::uint64_t depths) {
    const auto array = memo.array.lock();
    if (array == nullptr || memo.depths != depths) return false;
    keepArray(recorder, memo, array);
    return true;
}

inline bool DrawRecorder::directDepth(Graphics::Recorder& recorder, SampledMemo& memo, const DirectImageFrame& frame) {
    const auto depth = memo.depth.lock();
    if (depth == nullptr || depth->Retired() || depth->PendingClear()) return false;
    if (memo.depths != frame.depths) {
        bool stencilPlane = false;
        if (Images::Depths().At(memo.depthAddress, stencilPlane) != depth || stencilPlane != memo.stencil) return false;
        memo.depths = frame.depths;
    }
    if (depth->CurrentLayout() != depth->Settled(VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL)) return false;
    if (memo.keptSerial != frame.serial) {
        recorder.Keep(depth);
        memo.keptSerial = frame.serial;
    }
    totals.depthRecordsSampled++;
    return true;
}

inline bool DrawRecorder::recordReady(const std::shared_ptr<Images::Surface>& record, SampledMemo& memo, std::span<const std::uint32_t, 8> words, bool anyMetaPending) const {
    if (record == nullptr || !record->seeded || record->retired || record->device == nullptr || memo.surfaceGeneration != record->generation) return false;
    if (metadataPlaceOpen(*record, words) || (anyMetaPending && metadataClears->Pending(record->key.address, record->key.bytes))) return false;
    if (memo.cachedDevice != record->device.get()) {
        memo.place = record.get();
        memo.cachedDevice = record->device.get();
        memo.vulkan = dynamic_cast<Images::VulkanSurface*>(record->device.get());
    }
    return memo.vulkan != nullptr && !memo.vulkan->PendingClear();
}

inline bool DrawRecorder::recordCurrent(Images::SurfaceTable& table, const std::shared_ptr<Images::Surface>& record, SampledMemo& memo, const DirectImageFrame& frame) {
    if (record->gpuNewer || record->mirrorStale) {
        if (memo.cleanStamp != 0u) memo.cleanStamp = 0u;
    } else if (memo.sharedStamp != frame.latest) {
        if ((memo.cleanStamp == 0u || Events::Shared().RecordChangedSince(record->key.address, record->key.bytes, memo.cleanStamp, Images::OwnerOf(*record))) && table.RefreshIfChanged(record)) {
            totals.recordsRefreshed++;
            return false;
        }
        memo.cleanStamp = frame.shared;
    }
    if (memo.sharedStamp != frame.shared) memo.sharedStamp = frame.shared;
    if (memo.touchedFrame != frame.frame) {
        table.Touch(*record);
        memo.touchedFrame = frame.frame;
    }
    return true;
}

inline bool DrawRecorder::directColor(Graphics::Recorder& recorder, Images::SurfaceTable& table, SampledMemo& memo, std::span<const std::uint32_t, 8> words, const DirectImageFrame& frame) {
    const auto record = memo.record.lock();
    if (!recordReady(record, memo, words, frame.anyMetaPending)) return false;
    if (memo.depths != frame.depths) {
        if (Images::Depths().Overlaps(record->key.address, record->key.bytes)) return false;
        memo.depths = frame.depths;
    }
    if (memo.vulkan->OptimalLayout() && memo.vulkan->CurrentLayout() != VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL) return false;
    if (!recordCurrent(table, record, memo, frame)) return false;
    if (memo.keptSerial != frame.serial) {
        recorder.Keep(record->device);
        if (auto owner = record->SlotOwner(); owner != nullptr) recorder.Keep(std::move(owner));
        memo.keptSerial = frame.serial;
    }
    totals.recordSampled++;
    return true;
}

inline SampledMemo* DrawRecorder::storageMemoFor(const Heap::DeferredImage& deferred) {
    const SampledMemoKey key{deferred.request.kind, deferred.request.words, deferred.request.flags};
    const auto slot = static_cast<std::size_t>((SampledMemoHash{}(key) * 11400714819323198485ull) >> 53u) & (storageFastPtrs.size() - 1u);
    if (storageFastPtrs[slot] != nullptr && storageFastKeys[slot] == key) return storageFastPtrs[slot];
    const auto found = storageMemos.find(key);
    if (found == storageMemos.end()) return nullptr;
    storageFastKeys[slot] = key;
    storageFastPtrs[slot] = &found->second;
    return &found->second;
}

inline bool DrawRecorder::directStorage(Graphics::Recorder& recorder, Images::SurfaceTable& table, const Heap::DeferredImage& deferred, std::uint32_t& slot, const DirectImageFrame& frame) {
    if ((deferred.request.flags & Heap::RequestFlag::Atomic64) != 0u) return false;
    auto* const memo = storageMemoFor(deferred);
    if (memo == nullptr || memo->slot == Heap::NoSlot || memo->heap != Resolve::HeapDevice()) return false;
    auto record = memo->record.lock();
    if (!recordReady(record, *memo, deferred.request.words, frame.anyMetaPending) || !record->device->SupportsStorage() || !recordCurrent(table, record, *memo, frame)) return false;
    if (frame.serial == 0u || memo->keptSerial != frame.serial) {
        recorder.Keep(record->device);
        if (auto owner = record->StorageSlotOwner(); owner != nullptr) recorder.Keep(std::move(owner));
        memo->keptSerial = frame.serial;
    }
    slot = memo->slot;
    totals.storageMemoHits++;
    if ((deferred.request.flags & Heap::RequestFlag::Written) == 0u) return true;
    if (Images::MetadataAccessOf(deferred.request.words) == Images::MetadataAccess::Raw) record->rawWritten = true;
    writtenRecords.push_back(std::move(record));
    return true;
}

inline DrawChain::Miss DrawRecorder::directImages(Hand& hand, Graphics::Recorder& recorder, const Resolve::ResolvedDraw& draw, bool sought) {
    using DrawChain::Miss;
    if (hand.directSlots.size() < draw.stages.size()) hand.directSlots.resize(draw.stages.size());
    bool anyDeferred = false;
    for (std::size_t index = 0; index < draw.stages.size(); ++index) {
        if (!draw.stages[index].deferredImages.empty()) {
            anyDeferred = true;
            break;
        }
        hand.directSlots[index].clear();
    }
    if (!anyDeferred) return Miss::None;
    if (!sought) seekImages(draw);
    seekMemos(draw);
    auto* table = Resolve::Surfaces();
    const auto* heap = Resolve::HeapDevice();
    const DirectImageFrame frame{
        Events::Shared().Serial(),
        Events::Shared().SettledSerial(),
        Images::Depths().Generation(),
        ResidencyService::Get().Frame(),
        recorder.OpenBatchSerial(),
        metadataClears != nullptr && metadataClears->AnyPending()
    };
    std::size_t at = 0;
    for (std::size_t index = 0; index < draw.stages.size(); ++index) {
        const auto& stage = draw.stages[index];
        auto& slots = hand.directSlots[index];
        slots.clear();
        if (stage.deferredImages.empty()) continue;
        if (table == nullptr || !stage.program.result->directHeap || stage.slots.size() != stage.program.result->directSlotCount) return Miss::ImageNotReady;
        slots.assign(stage.slots.begin(), stage.slots.end());
        for (const auto& deferred : stage.deferredImages) {
            if ((deferred.request.flags & Heap::RequestFlag::Storage) != 0u) {
                if (!hand.computes || !DrawChain::ShortStores()) return Miss::Written;
                if (deferred.index >= slots.size() || !directStorage(recorder, *table, deferred, slots[deferred.index], frame)) return Miss::ImageNotReady;
                continue;
            }
            auto* const memo = directSeen[at++].memo;
            if (memo == nullptr || deferred.index >= slots.size() || memo->slot == Heap::NoSlot || memo->heap != heap) return Miss::ImageNotReady;
            if (!(memo->gathered ? directArray(recorder, *memo, frame.depths) : memo->depthAddress != 0u ? directDepth(recorder, *memo, frame) : directColor(recorder, *table, *memo, deferred.request.words, frame))) return Miss::ImageNotReady;
            slots[deferred.index] = memo->slot;
            totals.sampledMemoHits++;
        }
    }
    return Miss::None;
}

inline VkImageLayout DrawRecorder::depthLayoutFor(const Images::DepthRecord& record, bool sampled, bool writable) {
    if (record.OneLayout()) return VK_IMAGE_LAYOUT_GENERAL;
    if (sampled) return writable ? VK_IMAGE_LAYOUT_GENERAL : VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL;
    if (writable) return VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
    return record.CurrentLayout() == VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL ? VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL : VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
}

inline bool DrawRecorder::directDepthFits(Hand& hand, const Resolve::ResolvedDraw& draw) {
    const auto& record = recordTargetMemo.depthRecord;
    if (record == nullptr || (!record->OneLayout() && record->CurrentLayout() == VK_IMAGE_LAYOUT_GENERAL)) return true;
    const auto planes = planeRangesOf(*record);
    const auto reads = [&](const std::pair<std::uint64_t, std::uint64_t>& plane, const GuestUse& use) { return use.address < plane.first + plane.second && plane.first < use.address + use.size; };
    bool sampled = false;
    for (std::size_t index = 0; index < draw.uses.size() && !sampled; ++index) {
        const auto& use = draw.uses[index];
        if (use.size == 0u || use.write || (index >= draw.targetBegin && index < draw.targetEnd)) continue;
        sampled = std::ranges::any_of(planes, [&](const auto& plane) { return plane.first != 0u && plane.second != 0u && reads(plane, use); });
    }
    const auto& state = *draw.state;
    if (!sampled && depthWritesOf(state) == 0u && gpuImagesProgram(draw) != nullptr) {
        const auto* const gpuTable = GpuImages::Installed();
        sampled = std::ranges::any_of(planeRangesOf(*record), [&](const auto& plane) { return plane.first != 0u && plane.second != 0u && gpuTable->OverlapsLive(plane.first, plane.first + plane.second); });
    }
    if (record->OneLayout()) {
        hand.directSamplesDepth = sampled;
        return shareDepth(passStepOf(draw), sampled, depthWritesOf(state) != 0u);
    }
    return record->CurrentLayout() == depthLayoutFor(*record, sampled, state.depthWrite || (state.stencilTest && writesStencil(state)) || record->PendingClear());
}

inline DrawChain::Miss DrawRecorder::directUses(Hand& hand, const Context& context, const Resolve::ResolvedDraw& draw) {
    using DrawChain::Miss;
    hand.chainImages.clear();
    hand.directTargets.clear();
    hand.directWrites.clear();
    hand.directSamplesDepth = false;
    bool needsRegistration = false;
    for (std::size_t index = 0; index < draw.uses.size(); ++index) {
        const auto& use = draw.uses[index];
        if (use.size == 0u) continue;
        const std::pair range{use.address, use.address + use.size};
        if (index >= draw.targetBegin && index < draw.targetEnd) {
            hand.directTargets.push_back(range);
        } else if (use.write) {
            if (index >= draw.imageBegin) return Miss::Written;
            if (!isRegisteredWrite(range, hand.chain->serial)) needsRegistration = true;
            hand.directWrites.push_back(range);
        } else if (index >= draw.imageBegin) {
            hand.chainImages.push_back(range);
        }
    }
    if (needsRegistration && !registerBufferWrites(context, draw, hand.chain->serial, hand.directWrites, false)) return Miss::Written;
    const auto& state = *draw.state;
    const bool depthWritten = state.depth.has_value() && state.depthWrite;
    const bool stencilWritten = state.depth.has_value() && state.stencilTest && writesStencil(state);
    for (const auto& range : hand.directTargets) {
        const bool readOnlyDepth = state.depth.has_value() && (
            (!depthWritten && state.depth->address != 0u && range.first == state.depth->address) ||
            (!stencilWritten && state.depth->stencilAddress != 0u && range.first == state.depth->stencilAddress) ||
            (!depthWritten && !stencilWritten && state.depth->htileAddress != 0u && range.first == state.depth->htileAddress));
        if (!readOnlyDepth && std::ranges::find(passTargets, range) == passTargets.end()) return Miss::Targets;
    }
    if (readsPassTargets(hand.chainImages, passStepOf(draw))) return Miss::Feedback;
    return state.depth.has_value() && !directDepthFits(hand, draw) ? Miss::Feedback : Miss::None;
}

inline DrawChain::Miss DrawRecorder::directPlace(const Hand& hand, const Resolve::ResolvedDraw& draw, const Chain*& base) const {
    using DrawChain::Miss;
    auto miss = Miss::NotOpen;
    if (hand.chain->open) {
        if (hand.chain->opener->operation.queue != draw.operation.queue || hand.chain->opener->operation.submission != draw.operation.submission) return Miss::Submission;
        if (hand.chain->opener->state == draw.state) {
            base = hand.chain;
            return Miss::None;
        }
        miss = DrawChain::SamePass(*hand.chain->opener->state, *draw.state);
        if (miss == Miss::None) base = hand.chain;
        if (miss != Miss::State) return miss;
    }
    const auto gen = hand.chain->generation;
    const auto ser = hand.chain->serial;
    for (std::size_t word = 0; word < hand.chainOpenMask.size(); ++word) {
        for (auto bits = hand.chainOpenMask[word]; bits != 0u; bits &= bits - 1u) {
            const auto index = (word << 6u) + static_cast<std::size_t>(std::countr_zero(bits));
            if (index >= hand.chainsUsed) break;
            const auto& held = hand.chains[index];
            if (&held == hand.chain || !held.open || held.generation != gen || held.serial != ser) continue;
            if (held.opener->operation.queue != draw.operation.queue || held.opener->operation.submission != draw.operation.submission) return Miss::Submission;
            miss = DrawChain::SamePass(*held.opener->state, *draw.state);
            if (miss == Miss::None) base = &held;
            if (miss != Miss::State) return miss;
        }
    }
    return miss;
}

inline std::pair<std::uint64_t, std::uint64_t> DrawRecorder::depthFeedbackOf(const Context& context, const Resolve::ResolvedDraw& draw) {
    if (context.oneImageLayout || draw.state == nullptr || !draw.state->depth.has_value()) return {};
    const auto& state = *draw.state;
    bool writable = state.depthWrite || (state.stencilTest && writesStencil(state));
    if (!writable) {
        bool stencilPlane = false;
        const auto live = Images::Depths().At(state.depth->address, stencilPlane);
        writable = live != nullptr && live->PendingClear();
    }
    return writable ? std::pair{state.depth->address, state.depth->stencilAddress} : std::pair<std::uint64_t, std::uint64_t>{};
}

inline bool DrawRecorder::depthWaitsForSampling(const Images::DepthRecord* keep) const {
    return std::ranges::any_of(depthsInAttachmentLayout, [&](const auto& held) {
        return held != nullptr && !held->Retired() && held.get() != keep && held->CurrentLayout() != VK_IMAGE_LAYOUT_UNDEFINED && held->CurrentLayout() != VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL;
    });
}

inline bool DrawRecorder::colorWaitsForSampling(std::span<const std::shared_ptr<Images::Surface>> targets) const {
    return std::ranges::any_of(colorsInAttachmentLayout, [&](const auto& held) {
        if (held == nullptr || held->retired || held->device == nullptr) return false;
        const auto* vulkan = dynamic_cast<Images::VulkanSurface*>(held->device.get());
        if (vulkan == nullptr || !vulkan->OptimalLayout() || vulkan->CurrentLayout() == VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL) return false;
        return std::ranges::none_of(targets, [&](const auto& target) { return target == held; });
    });
}

inline DrawChain::Miss DrawRecorder::readyGpuImages(const Hand& hand, const Context& context, const Resolve::ResolvedDraw& draw) {
    using DrawChain::Miss;
    if (!context.oneImageLayout) return Miss::Images;
    std::string reason;
    if (!prepareGpuImages(context, draw, reason)) return Miss::Images;
    auto& recorder = *context.recorder;
    const auto* const table = Resolve::Surfaces();
    if (!recorder.RenderPassOpen() || recorder.RenderPassGeneration() != hand.chain->generation || recorder.OpenBatchSerial() != hand.chain->serial) return Miss::Pass;
    if (table == nullptr || table->Creations() != hand.chain->creations || table->Retirements() != hand.chain->retirements) return Miss::Surfaces;
    if (Images::Depths().Generation() != hand.chain->depthGeneration) return Miss::Depths;
    return table->HasWork() || table->HasEvicted() ? Miss::Work : Miss::None;
}

inline DrawChain::Miss DrawRecorder::directTables(Hand& hand, const Context& context, const Resolve::ResolvedDraw& draw) {
    using DrawChain::Miss;
    if (std::ranges::none_of(draw.stages, tableImagesDeferred)) return Miss::None;
    auto& recorder = *context.recorder;
    if (runNotes.Pending()) flushRunNotes(RecordPlans::Flush::Reader);
    const auto [feedbackDepth, feedbackStencil] = depthFeedbackOf(context, draw);
    recordingProgram = draw.stages.back().program.codeAddress;
    std::string reason;
    for (std::size_t index = 0; index < draw.stages.size(); ++index) {
        const auto& stage = draw.stages[index];
        if (!tableImagesDeferred(stage)) continue;
        if (!bindTableImages(context, stage, stageOverridesScratch[index].tableMap, reason, feedbackDepth, feedbackStencil)) return Miss::Tables;
        if (lastTableEntry == nullptr || !lastTableEntry->storagePositions.empty()) return Miss::Written;
    }
    if (!recorder.RenderPassOpen() || recorder.RenderPassGeneration() != hand.chain->generation || recorder.OpenBatchSerial() != hand.chain->serial) return Miss::Pass;
    const auto* table = Resolve::Surfaces();
    if (table == nullptr || table->Creations() != hand.chain->creations || table->Retirements() != hand.chain->retirements) return Miss::Surfaces;
    if (table->HasWork() || table->HasEvicted() || !pendingTableStores.empty()) return Miss::Work;
    if (Images::Depths().Generation() != hand.chain->depthGeneration) return Miss::Depths;
    if (depthWaitsForSampling(recordTargetMemo.depthRecord.get()) || colorWaitsForSampling(recordTargetMemo.targetRecords)) return Miss::ImageNotReady;
    ++chainCounts.directTables;
    return Miss::None;
}

inline bool DrawRecorder::directSet(Hand& hand, const Context& context, const Resolve::ResolvedDraw& draw, std::uint32_t set, VkDescriptorSetLayout layout, VkBuffer& pageTable, VkBuffer& fault, VkDescriptorSet& target) {
    const auto completed = context.recorder->CompletedThrough();
    StaticSetEntry* place = nullptr;
    StaticSetEntry key;
    if (tryReuseStaticSet(context, draw, draw.stages, set, layout, hand.chain->serial, completed, pageTable, fault, target, place, key)) return true;
    if (place == nullptr || (!key.hasTableMap && staticSetsAllocated >= MaxStaticSets)) return false;
    bool cached = false;
    std::string reason;
    target = allocateStaticSet(context, layout, key.hasTableMap, hand.chain->serial, completed, cached);
    if (!writeSet(context, draw, draw.stages, set, target, hand.chain->serial, completed, pageTable, reason, true, true, &fault)) return false;
    if (!cached) return true;
    key.mapRetireEpoch = key.hasTableMap ? tableMapStaticEpoch : 0u;
    key.set = target;
    *place = key;
    return true;
}

inline DrawChain::Miss DrawRecorder::openDirect(Hand& hand, const Context& context, const std::shared_ptr<const Resolve::ResolvedDraw>& offer, const Pm4::DrawParameters& parameters, DrawChain::Miss shape) {
    using DrawChain::Miss;
    const auto& draw = *offer;
    auto& recorder = *context.recorder;
    const auto limit = DrawChain::Held();
    const auto* made = draw.aheadPipeline.Get();
    if (limit < 2u || !chainAllowed()) return shape;
    if (made == nullptr || made->shape == 0u) return Miss::Pipeline;
    if (!draw.complete || draw.state == nullptr || draw.stages.empty() || ringAddress == 0u || layoutUsesGds(draw.layout)) return Miss::Stages;
    const auto handoff = std::exchange(passStartHandoff, PassStartHandoff{});
    const auto* tableForHandoff = Resolve::Surfaces();
    const bool fromPassStart = &hand == &main && handoff.offer == offer.get() && handoff.pipeline != nullptr && tableForHandoff != nullptr &&
        handoff.recorder == recorder.Id() && handoff.generation == recorder.RenderPassGeneration() && handoff.serial == recorder.OpenBatchSerial() &&
        handoff.creations == tableForHandoff->Creations() && handoff.retirements == tableForHandoff->Retirements() &&
        handoff.depthGeneration == Images::Depths().Generation() &&
        handoff.clearGeneration == (metadataClears != nullptr ? metadataClears->PendingGeneration() : 0u) &&
        handoff.sharedSerial == Events::Shared().Serial();
    const Chain* base = nullptr;
    bool anyDeferredImages = false;
    if (!(fromPassStart && handoff.directImagesReady)) {
        for (const auto& stage : draw.stages) {
            if (!stage.deferredImages.empty()) {
                anyDeferredImages = true;
                break;
            }
        }
        if (anyDeferredImages) seekImages(draw);
    }
    if (const auto miss = directPlace(hand, draw, base); miss != Miss::None) return miss;
    if (made->device != handleBits(context.device) || made->heap != handleBits(hand.chain->heap->Layout())) return Miss::Pipeline;
    if (Downgrades::Watching() || nanCensus().draws != 0u || frameCapture().ops != 0u) return shape;
    const bool picksImages = gpuImagesProgram(draw) != nullptr;
    if (picksImages) {
        if (const auto miss = readyGpuImages(hand, context, draw); miss != Miss::None) return miss;
    }
    const auto access = unnamedAccessOf(draw, *made);
    if (access.stores) return Miss::Written;
    auto* const prep = (fromPassStart && handoff.prep != nullptr && handoff.prep->valid && handoff.prep->pipelineHash == made->hash && handoff.prep->drawShape == made->shape) ? handoff.prep : findChainPrep(draw);
    if (prep != nullptr && prep->precheckStagesOk && !draw.state->stages.mesh.has_value() && !draw.state->stages.tessellation.has_value() && draw.state->tessellationCapture == nullptr) {
        const auto& state = *draw.state;
        for (const auto& color : state.colors) {
            if (!supportedTargetSamples(color) || color.layers == 0u) return Miss::Stages;
        }
        if (state.depth && !supportedSampleCount(std::max(state.depth->samples, 1u))) return Miss::Stages;
        for (const auto& attribute : draw.stages.front().program.vertexAttributes) {
            if (Graphics::NullVertexDescriptor(attribute) || Graphics::VertexFetchOutOfRange(attribute) || attribute.fetchIndex > 1u) return Miss::Stages;
        }
        if (parameters.indexed && parameters.indexSize != 2u && parameters.indexSize != 4u) return Miss::Stages;
        if (parameters.indirect && (parameters.indirect->drawIndexEnabled || parameters.indirect->drawIndexSgpr >= 0 || parameters.indirect->RangeBytes() == 0u)) return Miss::Stages;
    } else {
        std::string reason;
        if (!precheck(draw, parameters, nullptr, reason)) return Miss::Stages;
    }
    if (const auto miss = directUses(hand, context, draw); miss != Miss::None) return miss;
    const auto openSerial = hand.chain->serial;
    auto& pipeSlot = batchPipelines[static_cast<std::size_t>((made->hash * 0x9e3779b97f4a7c15ull) >> 58u)];
    std::shared_ptr<Graphics::Pipeline> pipeline;
    if (fromPassStart) {
        pipeline = handoff.pipeline;
        if (pipeline != nullptr) pipeSlot = {made->hash, openSerial, openSerial, pipeline};
    } else if (pipeSlot.serial == openSerial && pipeSlot.hash == made->hash && pipeSlot.pipeline != nullptr && !made->pipeline.owner_before(pipeSlot.pipeline) && !pipeSlot.pipeline.owner_before(made->pipeline)) {
        pipeline = pipeSlot.pipeline;
    } else {
        pipeline = Graphics::TouchCachedPipeline(context, made->hash, std::static_pointer_cast<Graphics::Pipeline>(made->pipeline.lock()));
        if (pipeline != nullptr) pipeSlot = {made->hash, openSerial, 0u, pipeline};
    }
    if (pipeline == nullptr) return Miss::Pipeline;
    const StageOverrideScope overrides(*this, draw.stages.size());
    if (const auto miss = directTables(hand, context, draw); miss != Miss::None) return miss;
    std::array<VkDescriptorSet, 2> sets{};
    VkBuffer pageTable = VK_NULL_HANDLE;
    VkBuffer fault = VK_NULL_HANDLE;
    const auto completed = recorder.CompletedThrough();
    for (std::uint32_t set = 0; set < (draw.layout.split ? 2u : 1u); ++set) {
        const auto layout = handleFrom<VkDescriptorSetLayout>(set == 0u ? made->mainLayout : made->fragmentLayout);
        if (prep != nullptr && prep->wordsOk && !prep->hasTableMap[set]) {
            auto& memo = prep->setMemos[set];
            VkBuffer setPageTable = VK_NULL_HANDLE;
            if (prep->hasPageTable[set]) {
                if (pageTable == VK_NULL_HANDLE) pageTable = mirrorTableHandle();
                if (pageTable == VK_NULL_HANDLE) return Miss::Set;
                setPageTable = pageTable;
            }
            VkBuffer setFault = VK_NULL_HANDLE;
            if (prep->hasFault[set]) {
                if (fault == VK_NULL_HANDLE) fault = faultFor(context, openSerial, completed);
                setFault = fault;
            }
            if (memo.set != VK_NULL_HANDLE && memo.layout == layout && memo.ringHandle == ring->Handle() && memo.pageTable == setPageTable && memo.fault == setFault) {
                sets[set] = memo.set;
                continue;
            }
            if (!directSet(hand, context, draw, set, layout, pageTable, fault, sets[set])) return Miss::Set;
            memo = {layout, ring->Handle(), setPageTable, setFault, sets[set]};
        } else {
            if (!directSet(hand, context, draw, set, layout, pageTable, fault, sets[set])) return Miss::Set;
        }
    }
    if (!(fromPassStart && handoff.directImagesReady)) {
        if (anyDeferredImages) {
            if (const auto miss = directImages(hand, recorder, draw, true); miss != Miss::None) return miss;
        } else {
            if (hand.directSlots.size() < draw.stages.size()) hand.directSlots.resize(draw.stages.size());
            for (std::size_t index = 0; index < draw.stages.size(); ++index) hand.directSlots[index].clear();
        }
    }
    const auto next = pickChainSlot(hand, limit, base);
    hand.chainNext = next;
    auto& held = hand.chains[next];
    const auto passKey = base->passKey;
    const auto from = &held == hand.chain ? nullptr : hand.chain;
    if (from != nullptr) {
        held.recorder = from->recorder;
        held.generation = from->generation;
        held.serial = from->serial;
        held.breaks = from->breaks;
        held.creations = from->creations;
        held.retirements = from->retirements;
        held.depthGeneration = from->depthGeneration;
        held.clearGeneration = from->clearGeneration;
        held.removals = from->removals;
        held.detaches = from->detaches;
        held.targetEpoch = from->targetEpoch;
        held.targets = from->targets;
        held.heap = from->heap;
    }
    held.mapRetireEpoch = mapRetireEpoch;
    held.prepared = false;
    held.bound = false;
    held.matched = false;
    held.expecting = false;
    held.later = false;
    held.noted = false;
    held.fenced = base->fenced;
    held.samplesDepth = hand.directSamplesDepth;
    held.anyReads = pageTable != VK_NULL_HANDLE || picksImages;
    held.picksImages = picksImages;
    held.unnamedReads = access.reads;
    held.unnamedImages = access.bindlessRead || picksImages;
    held.split = draw.layout.split;
    held.opener = offer;
    held.pipeline = pipeline;
    held.writes.assign(hand.directWrites.begin(), hand.directWrites.end());
    held.writeAllocations = GuestAllocations::GuestAllocationsGeneration_nid_postfix();
    held.pageTable = pageTable;
    held.sets = sets;
    held.passKey = passKey;
    hand.directPrep = prep;
    hand.directPrepDraw = prep != nullptr ? offer.get() : nullptr;
    if (prep != nullptr) {
        held.timedProgram = prep->timedProgram;
        held.pushStages = prep->pushStages;
    } else {
        held.timedProgram = 0u;
        auto& shaders = shadersScratch;
        shaders.clear();
        for (const auto& stage : draw.stages) {
            shaders.push_back({stage.program.stage, stage.program.result.get(), stage.program.pushOffset});
            if (held.timedProgram == 0u || stage.program.stage == ShaderRecompiler::ShaderStage::Fragment) held.timedProgram = stage.program.codeAddress;
        }
        held.pushStages = Graphics::PushConstantStages(shaders) | (draw.state->stages.mesh.has_value() ? VkShaderStageFlags{VK_SHADER_STAGE_MESH_BIT_EXT} : VkShaderStageFlags{0});
    }
    held.slots.resize(draw.stages.size());
    const bool compareMode = DrawChain::Chosen() == DrawChain::Mode::Compare;
    if (compareMode) held.tables.assign(draw.stages.size(), nullptr);
    else held.tables.clear();
    for (std::size_t index = 0; index < draw.stages.size(); ++index) {
        if (hand.directSlots[index].empty()) held.slots[index].clear();
        else held.slots[index].assign(hand.directSlots[index].begin(), hand.directSlots[index].end());
        const auto& map = stageTableMap(index, draw.stages[index]);
        if (map == nullptr) continue;
        keepOwnerOnce(recorder, openSerial, map);
        if (compareMode) held.tables[index] = map;
    }
    setChainOpen(hand, next, true);
    hand.chainShapes[next] = made->shape;
    hand.chainLastUsed[next] = ++hand.chainUseClock;
    hand.chainsUsed = std::max(hand.chainsUsed, next + 1u);
    insertChainShape(hand, made->shape, next);
    hand.chain = &held;
    return Miss::None;
}

inline void DrawRecorder::closeDirect(Hand& hand, Chain* base) {
    const auto slot = static_cast<std::size_t>(hand.chain - hand.chains.data());
    hand.chainShapes[slot] = 0u;
    hand.chainLastUsed[slot] = 0u;
    hand.directPrepDraw = nullptr;
    setChainOpen(hand, slot, false);
    hand.chain->opener.reset();
    hand.chain->pipeline.reset();
    if (slot + 1u == hand.chainsUsed) --hand.chainsUsed;
    if (base == hand.chain) return;
    hand.chain = base;
    hand.chain->bound = false;
}

inline bool DrawRecorder::queuedStoresTouch(const Graphics::Recorder& recorder, std::span<const std::pair<std::uint64_t, std::uint64_t>> ranges) {
    const bool hasKeyStores = recorder.HasQueuedKeyStores();
    const bool hasStores = recorder.HasQueuedStores();
    if (!hasKeyStores && !hasStores) return false;
    std::pair<std::uint64_t, std::uint64_t> hull{~std::uint64_t{0}, 0u};
    for (const auto& [begin, end] : ranges) hull = {std::min(hull.first, begin), std::max(hull.second, end)};
    const auto touches = [&hull, &ranges](std::uint64_t begin, std::uint64_t end) {
        return begin < hull.second && hull.first < end && std::ranges::any_of(ranges, [&](const auto& range) { return begin < range.second && range.first < end; });
    };
    return (hasKeyStores && recorder.AnyQueuedKeyStore(touches)) || (hasStores && recorder.AnyQueuedStore(touches));
}

inline DrawChain::Miss DrawRecorder::verifyDirect(Hand& hand, Graphics::Recorder& recorder) {
    using DrawChain::Miss;
    if (hand.chainImages.empty()) return Miss::None;
    if (RouteMemory::PublishesInFlight()) RouteMemory::AwaitPublishesOver(hand.chainImages);
    if (RouteMemory::UploadsPendingNowOverlappingRanges(hand.chainImages)) return Miss::Uploads;
    if (queuedStoresTouch(recorder, hand.chainImages)) return Miss::Stores;
    hand.chainPairs.insert(hand.chainPairs.end(), hand.chainImages.begin(), hand.chainImages.end());
    return Miss::None;
}

inline std::optional<std::uint64_t> DrawRecorder::snapshotArguments(const Pm4::DrawParameters::IndirectDraw& args, std::size_t bytes, std::uint64_t serial, std::uint64_t completed) {
    using Rule = Pm4::DrawParameters::IndirectDraw::Rule;
    const auto* source = reinterpret_cast<const std::byte*>(args.arguments);
    auto& copy = argumentCopyScratch;
    copy.assign(source, source + bytes);
    for (std::uint32_t record = 0; record < args.count; ++record) {
        const auto base = static_cast<std::size_t>(record) * args.stride;
        if (args.vertexRule == Rule::Constant) std::memcpy(copy.data() + base + args.VertexDwordOffset(), &args.vertexConstant, 4);
        if (args.instanceRule == Rule::Constant) std::memcpy(copy.data() + base + args.InstanceDwordOffset(), &args.instanceConstant, 4);
        if (base + 8u <= copy.size()) {
            std::uint32_t words[2] = {};
            std::memcpy(words, copy.data() + base, sizeof(words));
            const auto work = static_cast<std::uint64_t>(words[0]) * words[1];
            lastHangDrawWork += work;
        }
    }
    const auto offset = ringWrite(copy, serial, completed);
    if (offset.has_value()) totals.snapshotArguments++;
    return offset;
}

inline void DrawRecorder::noteUnnamedReads(Chain& held, std::span<const Resolve::ResolvedStage> stages) {
    bool reads = false;
    bool images = false;
    for (const auto& stage : stages) {
        const auto access = shaderUnattributedBdaAccess(stage);
        reads |= access.reads;
        images |= access.bindlessRead;
    }
    held.unnamedReads = reads;
    held.unnamedImages = images;
}

inline DrawChain::Miss DrawRecorder::verifyUnnamed(Hand& hand, Graphics::Recorder& recorder) {
    using DrawChain::Miss;
    if (!hand.chain->unnamedReads && !hand.chain->unnamedImages) return Miss::None;
    if (!pendingGhosts.empty() && (hand.chain->unnamedReads || pendingGhostsOverlapGpuImages(GpuImages::Installed()))) return Miss::Ghosts;
    if (hand.chain->pageTable != VK_NULL_HANDLE || hand.chain->picksImages) {
        if (recorder.HasQueuedKeyStores() || recorder.HasQueuedStores()) return Miss::UnnamedReads;
        if (!RouteMemory::PublishesSettled() && !RouteMemory::PublishesCovered()) return Miss::UnnamedReads;
        if (RouteMemory::UploadsAnnounced()) return Miss::UnnamedReads;
    }
    ++chainCounts.unnamed;
    return Miss::None;
}

inline void DrawRecorder::keepOwnerOnce(Graphics::Recorder& recorder, std::uint64_t serial, const std::shared_ptr<const void>& owner) {
    const void* const ptr = owner.get();
    if (ptr == nullptr) return;
    auto& entry = keptOwners[static_cast<std::size_t>((reinterpret_cast<std::uintptr_t>(ptr) * 0x9e3779b97f4a7c15ull) >> 58u)];
    if (entry.serial == serial && entry.ptr == ptr) return;
    recorder.Keep(std::const_pointer_cast<void>(owner));
    entry = {ptr, serial};
}

inline void DrawRecorder::keepDirect(Hand& hand, Graphics::Recorder& recorder, const Resolve::ResolvedDraw& draw) {
    const auto serial = hand.chain->serial;
    const auto* made = draw.aheadPipeline.Get();
    bool pipelineKept = false;
    if (made != nullptr && made->hash != 0u) {
        auto& pipeSlot = batchPipelines[static_cast<std::size_t>((made->hash * 0x9e3779b97f4a7c15ull) >> 58u)];
        if (pipeSlot.serial == serial && pipeSlot.hash == made->hash && pipeSlot.pipeline == hand.chain->pipeline) {
            if (pipeSlot.keptSerial == serial) pipelineKept = true;
            else pipeSlot.keptSerial = serial;
        }
    }
    if (!pipelineKept) recorder.Keep(hand.chain->pipeline);
    for (const auto& stage : draw.stages) {
        for (const auto& owner : stage.owners) keepOwnerOnce(recorder, serial, owner);
    }
    if (hand.chain->pageTable != VK_NULL_HANDLE && cachedMirrorTable != nullptr) {
        if (keptMirrorTableSerial != serial || keptMirrorTableHandle != hand.chain->pageTable) {
            recorder.Keep(cachedMirrorTable);
            keptMirrorTableSerial = serial;
            keptMirrorTableHandle = hand.chain->pageTable;
        }
    }
}

}

}
