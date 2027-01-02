#include "prx/libSceAgcDriver/Unified/src/DrawRecorder/Recorder.hpp"

namespace AgcDriver::Unified::Record {

namespace {

struct BatchPrograms {
    std::mutex mutex;
    std::map<std::uint64_t, OpenBatch> open;
    std::array<std::pair<std::uint64_t, std::string>, 4096> recent;
    std::size_t recentNext = 0;
    bool historyShown = false;
    Graphics::Recorder* recorder = nullptr;
};

BatchPrograms& batchPrograms() {
    static BatchPrograms programs;
    return programs;
}

void watchOpenBatches() {
    static const long long exitAfter = [] {
        const char* value = std::getenv("APS5_RECODE_HANG_EXIT");
        return value != nullptr ? static_cast<long long>(std::strtod(value, nullptr) * 1000.0) : 0ll;
    }();
    static const long long showAfter = [] {
        const char* value = std::getenv("APS5_RECODE_HANG_PROGRAMS");
        const auto seconds = value != nullptr ? std::strtoll(value, nullptr, 10) : 0ll;
        return seconds > 0 ? seconds : 5ll;
    }();
    for (;;) {
        std::this_thread::sleep_for(std::chrono::milliseconds(200));
        auto& programs = batchPrograms();
        std::lock_guard lock(programs.mutex);
        const auto now = TickClock::now();
        for (auto& [serial, batch] : programs.open) {
            if (batch.shown || now - batch.opened < std::chrono::seconds(showAfter)) continue;
            batch.shown = true;
            std::string list;
            for (const auto& work : batch.work) {
                list += " " + work.item;
                if (work.arguments == nullptr) continue;
                std::uint32_t counts[3] = {};
                std::memcpy(counts, work.arguments, sizeof(counts));
                list += "(" + std::to_string(counts[0]) + "x" + std::to_string(counts[1]) + "x" + std::to_string(counts[2]) + ")";
            }
            std::fprintf(stderr, "[recode-hang-batch] batch %llu not finished %lld s after its first recorded work; %zu items:%s\n", static_cast<unsigned long long>(serial), static_cast<long long>(std::chrono::duration_cast<std::chrono::seconds>(now - batch.opened).count()), batch.work.size(), list.c_str());
            if (programs.recorder != nullptr) std::fprintf(stderr, "[recode-hang-stamps] batch %llu, end stamps in order:%s\n", static_cast<unsigned long long>(serial), programs.recorder->StampProgress(serial).c_str());
            if (!programs.historyShown) {
                programs.historyShown = true;
                constexpr std::uint64_t window = 3ull;
                for (std::size_t index = 0; index < programs.recent.size(); ++index) {
                    const auto& [batchSerial, line] = programs.recent[(programs.recentNext + index) % programs.recent.size()];
                    if (!line.empty() && batchSerial + window >= serial && batchSerial <= serial) std::fprintf(stderr, "[recode-hang-history] %s\n", line.c_str());
                }
                Loop::PrintRecentWaits();
                std::fflush(stderr);
            }
        }
        if (exitAfter > 0 && !programs.open.empty() && now - programs.open.begin()->second.opened > std::chrono::milliseconds(exitAfter)) {
            std::fprintf(stderr, "[recode-hang-batch] batch %llu still not finished after %lld ms: ending the process (APS5_RECODE_HANG_EXIT)\n", static_cast<unsigned long long>(programs.open.begin()->first), exitAfter);
            std::fflush(stderr);
            std::_Exit(3);
        }
    }
}

void noteBatchWork(Graphics::Recorder& recorder, std::uint64_t serial, const char* kind, std::uint64_t program, std::uint64_t groups, const std::byte* arguments = nullptr, std::shared_ptr<const void> keep = nullptr, std::uint32_t queue = 0, std::uint64_t submission = 0) {
    if (!watchesBatchPrograms()) return;
    static std::once_flag started;
    std::call_once(started, [] { std::thread(watchOpenBatches).detach(); });
    auto& programs = batchPrograms();
    bool first = false;
    {
        std::lock_guard lock(programs.mutex);
        programs.recorder = &recorder;
        auto [found, inserted] = programs.open.try_emplace(serial);
        if (inserted) {
            found->second.opened = TickClock::now();
            first = true;
        }
        if (found->second.work.size() < 512u) {
            char item[256];
            std::snprintf(item, sizeof(item), "%s:%016llx/%llu", kind, static_cast<unsigned long long>(program), static_cast<unsigned long long>(groups));
            found->second.work.push_back({item, arguments, std::move(keep)});
        }
        {
            char line[320];
            std::snprintf(line, sizeof(line), "batch %llu queue 0x%x submission %llu %s:%016llx/%llu", static_cast<unsigned long long>(serial), queue, static_cast<unsigned long long>(submission), kind, static_cast<unsigned long long>(program), static_cast<unsigned long long>(groups));
            programs.recent[programs.recentNext++ % programs.recent.size()] = {serial, line};
        }
    }
    if (first) recorder.OnComplete([serial] {
        auto& programs = batchPrograms();
        std::lock_guard lock(programs.mutex);
        programs.open.erase(serial);
    });
}

void releaseDeferredForMemory() {
    if (auto* recorder = Graphics::Recorder::Active(); recorder != nullptr && recorder->Recording()) {
        recorder->FlushDeferredReleases();
    }
}

void ensureMemoryReliefHook() {
    static std::once_flag installed;
    std::call_once(installed, [] { Images::SetMemoryReliefHook(&releaseDeferredForMemory); });
}

inline bool DrawRecorder::Precheck(const Resolve::ResolvedDraw& draw, const Pm4::DrawParameters& parameters, std::vector<std::pair<std::uint64_t, std::uint64_t>>* reads, std::string& reason) {
    const bool excluded = excludedStages(draw, reason);
    if (!excluded && precheck(draw, parameters, reads, reason)) return true;
    noteStages(draw, Downgrades::Kind::ExistingPath, reason);
    if (!excluded) Downgrades::RefuseExistingPath(draw.stages.empty() ? 0u : draw.stages.back().program.codeAddress, "draw", reason);
    std::lock_guard lock(mutex);
    totals.existing++;
    const auto key = "existing path: " + reason.substr(0, 45);
    if (totals.reasons.size() < 24u || totals.reasons.contains(key)) totals.reasons[key]++;
    return false;
}

template<typename TVisit>
inline void DrawRecorder::forEachStageKnownBuffer(const Resolve::ResolvedStage& stage, TVisit&& visit) {
    if (!stage.knownBuffers.empty()) {
        for (const auto& kb : stage.knownBuffers) visit(kb.address, kb.bytes, kb.written);
        return;
    }
    const auto* variant = stage.program.variant.get();
    const auto* capture = stage.program.capture.get();
    if (variant == nullptr || capture == nullptr) return;
    const auto& infos = variant->info.info.knownBuffers;
    const auto& values = capture->snapshot.knownBuffers;
    for (std::size_t index = 0; index < infos.size() && index < values.size(); ++index) {
        const auto [address, bytes] = Resolve::KnownBufferSpan(infos[index], values[index]);
        visit(address, bytes, infos[index].written);
    }
}

inline void DrawRecorder::collectLargeReads(std::span<const std::pair<std::uint64_t, std::uint64_t>> decodeReads, std::span<const Resolve::ResolvedStage> stages, std::vector<std::pair<std::uint64_t, std::uint64_t>>& out) {
    out.clear();
    if (!decodeReads.empty()) out.insert(out.end(), decodeReads.begin(), decodeReads.end());
    for (const auto& stage : stages) {
        forEachStageKnownBuffer(stage, [&](std::uint64_t address, std::uint64_t bytes, bool written) {
            if (written || address == 0u || bytes <= DrawInputs::KnownCopyLimitBytes) return;
            out.emplace_back(address, bytes);
        });
    }
}

inline void DrawRecorder::WakeAhead(const Resolve::ResolvedDraw& work) {
    struct Scratch {
        std::vector<std::pair<std::uint64_t, std::uint64_t>> sleepers;
        Sleepers::PointerSearch search;
        Sleepers::Reads left;
    };
    static FastTls<Scratch> scratchTls;
    auto& [sleepers, search, left] = scratchTls.Get();
    left.clear();
    auto& core = MemoryCore::Get();
    const auto& pages = core.Pages();
    const auto changes = pages.SleepChanges();
    if (pages.AnyUnseen()) {
        sleepers.clear();
        for (const auto& use : work.uses) {
            if (use.size != 0u && pages.SleepingIn(use.address, use.size) && !copiedIfChanged(work, use)) sleepers.emplace_back(use.address, use.size);
        }
        const PageTable::WakesAhead ahead;
        if (!sleepers.empty() && (PassUnits::Enabled() || !RouteMemory::TryConsumeIn(sleepers))) return;
        if (Sleepers::ReadsThroughAddresses(work)) {
            if (work.sleepersAsked != nullptr && !work.sleepersAsked->load(std::memory_order_relaxed)) return;
            if (!Sleepers::PointsToNone(pages, core.Written(), work, search, left)) return;
        }
    }
    work.awake.Keep(changes, left);
}

inline void DrawRecorder::ConsumeReadsAhead(const Resolve::ResolvedDraw& work, std::uint64_t submission) {
    struct Scratch {
        std::vector<std::pair<std::uint64_t, std::uint64_t>> reads;
        std::vector<std::pair<std::uint64_t, std::uint64_t>> dirty;
        std::uint64_t quiet = 0;
        std::uint64_t locked = 0;
    };
    static FastTls<Scratch> scratchTls;
    auto& scratch = scratchTls.Get();
    const bool readsPageTable = std::ranges::any_of(work.layout.bindings, [](const auto& binding) { return binding.source == Bindings::Source::PageTable; });
    WakeAhead(work);
    const PageTable::WakesAhead ahead;
    collectLargeReads(readsPageTable ? std::span<const std::pair<std::uint64_t, std::uint64_t>>(work.decodeReads) : std::span<const std::pair<std::uint64_t, std::uint64_t>>{}, work.stages, scratch.reads);
    if (scratch.reads.empty()) return;
    DrawChain::SortReads(scratch.reads, readsPageTable ? work.decodeReads.size() : 0u);
    const MemoryCore::RecordingSubmission recording(submission);
    auto& core = MemoryCore::Get();
    const auto floor = core.BusyCheckFloor();
    core.Pages().DirtyRangesIn(scratch.reads, true, scratch.dirty, scratch.quiet, scratch.locked, floor, nullptr);
    if (!scratch.dirty.empty()) static_cast<void>(RouteMemory::TryConsumeIn(scratch.dirty, floor));
}

inline bool DrawRecorder::layoutUsesGds(const Bindings::Layout& layout) {
    for (const auto& binding : layout.bindings) {
        if (binding.source == Bindings::Source::Gds) return true;
    }
    return false;
}

inline bool DrawRecorder::findNonTargetWrite(const Resolve::ResolvedDraw& draw) {
    if (!draw.complete || layoutUsesGds(draw.layout)) return true;
    for (std::size_t index = 0; index < draw.uses.size(); ++index) {
        if (draw.uses[index].write && draw.uses[index].size != 0u && !(index >= draw.targetBegin && index < draw.targetEnd)) return true;
    }
    for (const auto& stage : draw.stages) {
        for (const auto& kb : stage.knownBuffers) {
            if (kb.written) return true;
        }
        if (stage.knownBuffers.empty() && stage.program.variant != nullptr) {
            for (const auto& info : stage.program.variant->info.info.knownBuffers) {
                if (info.written) return true;
            }
        }
    }
    std::lock_guard lock(mutex);
    for (const auto& stage : draw.stages) {
        if (shaderStoresThroughAddresses(stage.program.result.get())) return true;
    }
    return false;
}

inline bool DrawRecorder::RecordChained(const Context& context, const std::shared_ptr<const Resolve::ResolvedDraw>& offer, const Pm4::DrawParameters& parameters, const PackedDraw& source) {
    std::lock_guard lock(mutex);
    return recordChainedLocked(context, offer, parameters, source);
}

inline bool DrawRecorder::recordChainedLocked(const Context& context, const std::shared_ptr<const Resolve::ResolvedDraw>& offer, const Pm4::DrawParameters& parameters, const PackedDraw& source, std::span<const RunDraw> run, DrawChain::Miss knownMiss) {
    if (offer->aheadPipeline.Get() == nullptr) static_cast<void>(findPipeline(context, *offer));
    const auto& draw = *offer;
    const auto started = TickClock::now();
    bool emitted = false;
    auto miss = DrawChain::Miss::Failed;
    std::string reason;
    main.chain->expecting = false;
    const auto notes = Events::ThreadNotes();
    try {
        bool startedPass = false;
        if (knownMiss == DrawChain::Miss::Targets && startPass(context, offer, parameters, knownMiss)) {
            startedPass = true;
            runMissed = nullptr;
            miss = recordChained(main, context, offer, parameters, source, emitted, run);
            if (!emitted && (miss == DrawChain::Miss::Uploads || miss == DrawChain::Miss::Pass) && startPass(context, offer, parameters, miss)) {
                runMissed = nullptr;
                miss = recordChained(main, context, offer, parameters, source, emitted, run);
            }
        } else {
            miss = recordChained(main, context, offer, parameters, source, emitted, run);
            for (std::uint32_t round = 0; round < 2u && !emitted && (round == 0u ? passSolves(miss) : (miss == DrawChain::Miss::Uploads || miss == DrawChain::Miss::Pass)) && startPass(context, offer, parameters, miss); ++round) {
                startedPass = true;
                runMissed = nullptr;
                miss = recordChained(main, context, offer, parameters, source, emitted, run);
            }
        }
        if (startedPass && !emitted && miss != DrawChain::Miss::None) ++totals.passStartsInVain;
    } catch (const std::exception& error) {
        reason = std::string("chained draw failed: ") + error.what();
    }
    leaveBase(main);
    const auto spent = elapsed(started);
    if (!emitted) {
        if (Events::ThreadNotes() != notes && miss != DrawChain::Miss::None) takeNotes(notes);
        chainTried = spent;
        chainMissed = miss;
        chainCounts.missedNanoseconds += spent;
        if (miss != DrawChain::Miss::None) ++chainCounts.misses[static_cast<std::size_t>(miss)];
        return false;
    }
    totals.nanoseconds += spent;
    StageCosts::Note(StageCosts::Stage::Record, spent);
    if (reason.empty()) {
        ++chainCounts.chained;
        chainCounts.nanoseconds += spent;
        return true;
    }
    ++chainCounts.misses[static_cast<std::size_t>(DrawChain::Miss::Failed)];
    dropBase();
    noteStages(draw, Downgrades::Kind::Dropped, reason);
    refuse(reason);
    Downgrades::RefuseExistingPath(draw.stages.back().program.codeAddress, "draw", "dropped while recording: " + reason);
    return true;
}

inline std::uint64_t DrawRecorder::ShortDispatchesRecorded() {
    std::lock_guard lock(mutex);
    return computeCounts.recorded;
}

inline std::uint64_t DrawRecorder::PassesBegun() {
    std::lock_guard lock(mutex);
    return totals.passesBegun;
}

inline std::uint64_t DrawRecorder::PassesTakenUp() {
    std::lock_guard lock(mutex);
    return totals.passBasesOpened;
}

inline std::uint64_t DrawRecorder::PassesStarted() {
    std::lock_guard lock(mutex);
    return totals.passesStarted;
}

inline std::uint64_t DrawRecorder::FollowedDraws() {
    std::lock_guard lock(mutex);
    return chainCounts.followed;
}

inline std::uint64_t DrawRecorder::StoresPassed() {
    std::lock_guard lock(mutex);
    return chainCounts.storesPassed;
}

inline bool DrawRecorder::StorePassesChains(std::uint64_t address, std::uint64_t bytes) {
    std::lock_guard lock(mutex);
    return storePasses(address, bytes, 1u);
}

inline bool DrawRecorder::seenInBlocks(const Hand& hand, std::uint64_t address, std::uint64_t bytes) const {
    const auto end = address + bytes;
    for (const auto& block : hand.seenBlocks) {
        for (auto at = block.runsFrom; at < block.runsTo; ++at) {
            const auto& range = block.pack->ranges[at];
            if (range.first < end && address < range.second) return true;
        }
        for (auto at = block.pagesFrom; at < block.pagesTo; ++at) {
            const auto& page = block.pack->pages[at];
            if (page.address < end && address < page.address + page.bytes) return true;
        }
    }
    return false;
}

inline bool DrawRecorder::storePasses(std::uint64_t address, std::uint64_t bytes, std::uint32_t count) {
    if (main.seenBlocks.size() > 8u) settleSeen(main);
    const auto* table = Resolve::Surfaces();
    if (table == nullptr) {
        chainCounts.storesStopped += count;
        return false;
    }
    if (!registeredWrites.ranges.empty()) {
        const auto written = [&](const auto& range) { return range.first < address + bytes && address < range.second; };
        if (std::ranges::any_of(registeredWrites.ranges, written)) {
            chainCounts.storesStopped += count;
            return false;
        }
    }
    const bool seenMemory = main.chainRanges.Seen(address, bytes) || seenInBlocks(main, address, bytes);
    if (seenMemory && !tableImages.empty()) {
        chainCounts.storesStopped += count;
        return false;
    }
    bool clearOfImages = false;
    const auto page = address & ~std::uint64_t{4095u};
    const bool singlePage = bytes != 0u && ((address + bytes - 1u) & ~std::uint64_t{4095u}) == page;
    const auto creations = table->Creations();
    const auto depthGen = Images::Depths().Generation();
    if (singlePage) {
        auto& entry = cleanStorePages[static_cast<std::size_t>(((page >> 12u) * 0x9e3779b97f4a7c15ull) >> 57u)];
        if (entry.page == page && entry.surfaceCreations == creations && entry.depthGeneration == depthGen) {
            clearOfImages = true;
        } else {
            const std::array<std::pair<std::uint64_t, std::uint64_t>, 1> pageSpan{{{page, 4096u}}};
            if (!table->OccupiedIn(pageSpan) && !Images::Depths().Overlaps(page, 4096u, false)) {
                entry = {page, creations, depthGen};
                clearOfImages = true;
            }
        }
    }
    if (!clearOfImages) {
        const std::array<std::pair<std::uint64_t, std::uint64_t>, 1> span{{{address, bytes}}};
        clearOfImages = !table->OccupiedIn(span) && !Images::Depths().Overlaps(address, bytes, false);
    }
    if (!clearOfImages) {
        chainCounts.storesStopped += count;
        return false;
    }
    if (seenMemory) {
        clearChainRanges(main);
        main.chainCopies.Clear();
        ++chainCounts.cleared;
    }
    chainCounts.storesPassed += count;
    return true;
}

inline std::uint64_t DrawRecorder::DrawsLeftToEncoder() {
    std::lock_guard lock(mutex);
    return packCounts.blockDraws;
}

inline std::size_t DrawRecorder::RecordChainedRun(const Context& context, std::span<const RunDraw> run, RunSteps& steps) {
    const auto& first = run.front();
    const bool follows = first.pack != nullptr && followsRuns();
    encoding = encodesDraws();
    std::lock_guard lock(mutex);
    std::size_t total = 0;
    if (follows && !first.parameters->indirect.has_value()) {
        const bool stoppedHere = std::exchange(runStopped, nullptr) == first.draw->get();
        while (total < run.size()) {
            const auto& cur = run[total];
            DrawChain::Miss stopMiss = DrawChain::Miss::None;
            bool passedStopStores = false;
            if (total != 0u || !stoppedHere) {
                const auto done = followRun(main, context, cur.pack->draws[cur.packDraw].step, run.subspan(total), total, steps, &stopMiss, &passedStopStores);
                total += done;
                if (total >= run.size()) return total;
            }
            const auto& next = run[total];
            if (next.apart && !passedStopStores) {
                Follow dummy;
                dummy.notes = Events::ThreadNotes();
                passStores(next, total, steps, dummy);
            }
            if (!recordChainedLocked(context, *next.draw, *next.parameters, {next.pack, next.packDraw, next.owner}, run.subspan(total), stopMiss)) {
                runStopped = next.draw->get();
                return total;
            }
            ++total;
        }
        return total;
    }
    if (!recordChainedLocked(context, *first.draw, *first.parameters, {first.pack, first.packDraw, first.owner}, follows ? run : std::span<const RunDraw>{})) return 0u;
    return 1u;
}

inline bool DrawRecorder::Record(const Context& context, const Resolve::ResolvedDraw& draw, const Pm4::DrawParameters& parameters, std::string& reason, const std::shared_ptr<const Resolve::ResolvedDraw>* offer) {
    ensureMemoryReliefHook();
    const auto waitStarted = TickClock::now();
    std::lock_guard lock(mutex);
    chainOffer = offer;
    main.chain->bound = false;
    const auto started = TickClock::now();
    totals.drawLockNanoseconds += elapsed(waitStarted) - elapsed(started);
    if (hangMarking() && context.recorder != nullptr) markHangPhase(context, *context.recorder, 4u);
    bool recorded = false;
    const auto openSerial = context.recorder != nullptr ? context.recorder->OpenSerial() : 0u;
    try {
        if (Resolve::StorageHeapPressure()) reclaimStorageSlots(context, nullptr, true);
        lastHangDrawWork = parameters.indirect ? 0u : static_cast<std::uint64_t>(parameters.indexCount) * std::max(parameters.instanceCount, 1u);
        beginPlanned(draw, false);
        recorded = record(context, draw, parameters, reason);
        if (recorded && context.recorder != nullptr && !draw.stages.empty() && watchesBatchPrograms()) noteBatchWork(*context.recorder, openSerial, "draw", Downgrades::ProgramHash(draw.stages.back().program.codeAddress), lastHangDrawWork, nullptr, nullptr, draw.operation.queue, draw.operation.submission);
        const auto landStarted = TickClock::now();
        totals.drawBodyNanoseconds += elapsed(started) - elapsed(landStarted);
        landWrites();
        scheduleLandings(context);
        totals.drawLandingNanoseconds += elapsed(landStarted);
    } catch (const std::exception& error) {
        reason = std::string("record failed: ") + error.what();
    }
    chainOffer = nullptr;
    main.chain->expecting = false;
    if (!recorded) dropBase();
    const auto recordSpent = elapsed(started) + std::exchange(chainTried, 0u);
    totals.nanoseconds += recordSpent;
    const auto missed = std::exchange(chainMissed, DrawChain::Miss::None);
    if (missed == DrawChain::Miss::None) ++chainCounts.misses.front();
    chainCounts.missCosts[static_cast<std::size_t>(missed)] += recordSpent;
    StageCosts::Note(StageCosts::Stage::Record, recordSpent);
    endPlanned(draw, recorded, recordSpent);
    if (recorded) {
        totals.recorded++;
        noteExtent(draw);
        noteStagesWork(draw, Downgrades::Work::Draw, 0);
        if (!draw.stages.empty()) Downgrades::NoteDrawWork(draw.stages.front().program.codeAddress, draw.stages.back().program.codeAddress, static_cast<std::uint64_t>(parameters.indexCount) * std::max(parameters.instanceCount, 1u), static_cast<bool>(parameters.indirect));
        noteUses(draw, "draw");
        return true;
    }
    noteStages(draw, Downgrades::Kind::Dropped, reason);
    refuse(reason);
    Downgrades::RefuseExistingPath(draw.stages.empty() ? 0u : draw.stages.back().program.codeAddress, "draw", "dropped while recording: " + reason);
    return false;
}

inline void DrawRecorder::NoteLoopItem(std::uint32_t queue, std::uint64_t run, bool operation) {
    std::lock_guard lock(mutex);
    if (operation && runNotes.SameRun(queue, run) && runNotes.Operations() < RecordPlans::RunNoteOperations) return;
    flushRunNotes(RecordPlans::Flush::RunEnd);
}

inline void DrawRecorder::FlushRunNotes() {
    std::lock_guard lock(mutex);
    flushRunNotes(RecordPlans::Flush::Idle);
}

inline void DrawRecorder::NoteRecordFrame() {
    std::lock_guard lock(mutex);
    flushRunNotes(RecordPlans::Flush::Frame);
    tapeRun.open = false;
    dropRetiredTargets();
    RecordPlans::SharedRuns().Close();
    RecordPlans::NoteFlip();
    const auto planFrame = RecordPlans::Frame();
    if ((planFrame & 7u) == 0u) static_cast<void>(RecordPlans::Shared().EndFrame(planFrame));
}

inline bool DrawRecorder::DispatchPrecheck(const Context& context, VulkanDevice& owner, const Resolve::ResolvedDraw& dispatch, std::string& reason) {
    if (attachedDevice.load(std::memory_order_acquire) == context.device) attachedOwner.store(&owner, std::memory_order_release);
    std::unique_lock lock(mutex);
    const bool excluded = excludedStages(dispatch, reason);
    if (!excluded && dispatchPrecheck(dispatch, reason) && pipelineReady(context, owner, dispatch, lock, reason)) return true;
    noteStages(dispatch, Downgrades::Kind::ExistingPath, reason);
    if (!excluded) Downgrades::RefuseExistingPath(dispatch.stages.empty() ? 0u : dispatch.stages.front().program.codeAddress, "dispatch", reason);
    totals.dispatchExisting++;
    const auto key = "existing path dispatch: " + reason.substr(0, 45);
    if (totals.reasons.size() < 24u || totals.reasons.contains(key)) totals.reasons[key]++;
    return false;
}

inline bool DrawRecorder::RecordShortDispatch(const Context& context, const std::shared_ptr<const Resolve::ResolvedDraw>& offer, const std::array<std::uint32_t, 3>& groups, const PackedDraw& source, const DispatchesAhead& ahead) {
    using DrawChain::Miss;
    if (!shortDispatchAllowed() || context.recorder == nullptr) return false;
    std::lock_guard lock(mutex);
    const auto started = TickClock::now();
    compute.computes = true;
    computeExpected.dispatch = nullptr;
    bool emitted = false;
    auto miss = Miss::Failed;
    std::string reason;
    dispatchesAhead = ahead ? &ahead : nullptr;
    try {
        miss = recordShortDispatch(context, offer, groups, source, emitted);
        if (!emitted && (miss == Miss::Uploads || miss == Miss::Work)) {
            if (miss == Miss::Work && Resolve::Surfaces() != nullptr && (Resolve::Surfaces()->HasWork() || Resolve::Surfaces()->HasEvicted())) {
                drainSurfaces(context, *context.recorder);
            }
            if (RouteMemory::UploadsPendingNow()) recordUploads(*context.recorder);
            compute.chainScope = {};
            miss = recordShortDispatch(context, offer, groups, source, emitted);
        }
        auto* const setup = !emitted && readySolves(miss) ? computeSetup(context, offer, source.pack->draws[source.index].computeShape) : nullptr;
        if (setup != nullptr && readyDispatch(context, offer, setup)) {
            miss = recordShortDispatch(context, offer, groups, source, emitted);
            if (!emitted && (miss == Miss::Known || miss == Miss::Uploads) && RouteMemory::UploadsPendingNow()) {
                recordUploads(*context.recorder);
                compute.chainScope = {};
                miss = recordShortDispatch(context, offer, groups, source, emitted);
            }
            const bool vain = !emitted && miss != Miss::None;
            if (vain) ++computeCounts.readiedInVain;
            setup->vain = vain ? setup->vain + 1u : 0u;
        }
        if (emitted) {
            landWrites();
            scheduleLandings(context);
        }
    } catch (const std::exception& error) {
        reason = std::string("short dispatch failed: ") + error.what();
    }
    dispatchesAhead = nullptr;
    const auto spent = elapsed(started);
    totals.dispatchNanoseconds += spent;
    if (!emitted) {
        computeCounts.missedNanoseconds += spent;
        ++computeCounts.misses[static_cast<std::size_t>(miss)];
        computeTried = spent;
        computeMissed = miss;
        if (miss == Miss::Failed) compute.chainScope = {};
        return false;
    }
    const auto& dispatch = *offer;
    const auto code = dispatch.stages.front().program.codeAddress;
    followPlan(dispatch);
    if (reason.empty()) {
        const bool indirect = dispatch.operation.dispatch.indirect;
        ++computeCounts.recorded;
        computeCounts.nanoseconds += spent;
        totals.dispatches++;
        noteStagesWork(dispatch, indirect ? Downgrades::Work::IndirectDispatch : Downgrades::Work::Dispatch, indirect ? 0u : static_cast<std::uint64_t>(groups[0]) * groups[1] * groups[2]);
        return true;
    }
    ++computeCounts.misses[static_cast<std::size_t>(Miss::Failed)];
    noteStages(dispatch, Downgrades::Kind::Dropped, reason);
    refuse("dispatch " + reason);
    Downgrades::RefuseExistingPath(code, "dispatch", "dropped while recording: " + reason);
    return true;
}

inline bool DrawRecorder::RecordDispatch(const Context& context, const Resolve::ResolvedDraw& dispatch, const std::array<std::uint32_t, 3>& groups, std::string& reason, const DispatchesAhead& ahead) {
    ensureMemoryReliefHook();
    std::lock_guard lock(mutex);
    lastComputeHeapLayout = VK_NULL_HANDLE;
    const auto started = TickClock::now();
    if (hangMarking() && context.recorder != nullptr) markHangPhase(context, *context.recorder, 4u);
    bool recorded = false;
    const auto openSerial = context.recorder != nullptr ? context.recorder->OpenSerial() : 0u;
    lastHangArguments = nullptr;
    try {
        if (Resolve::StorageHeapPressure()) reclaimStorageSlots(context, nullptr, true);
        beginPlanned(dispatch, true);
        dispatchesAhead = ahead ? &ahead : nullptr;
        recorded = recordDispatch(context, dispatch, groups, reason);
        dispatchesAhead = nullptr;
        if (recorded && context.recorder != nullptr && !dispatch.stages.empty() && watchesBatchPrograms()) {
            char kind[160];
            if (dispatch.operation.dispatch.indirect) std::snprintf(kind, sizeof(kind), "indirect@%llx[record %08x %08x %08x %08x %08x %08x %08x %08x%s]", static_cast<unsigned long long>(lastArgumentsAddress), lastArgumentsCpu[0], lastArgumentsCpu[1], lastArgumentsCpu[2], lastArgumentsCpu[3], lastArgumentsCpu[4], lastArgumentsCpu[5], lastArgumentsCpu[6], lastArgumentsCpu[7], lastArgumentsGpu ? " gpu" : "");
            else std::snprintf(kind, sizeof(kind), "dispatch");
            noteBatchWork(*context.recorder, openSerial, kind, Downgrades::ProgramHash(dispatch.stages.front().program.codeAddress), static_cast<std::uint64_t>(groups[0]) * groups[1] * groups[2], lastHangArguments, lastHangArguments != nullptr ? hangArguments : nullptr, dispatch.operation.queue, dispatch.operation.submission);
        }
        landWrites();
        scheduleLandings(context);
    } catch (const std::exception& error) {
        reason = std::string("record failed: ") + error.what();
    }
    const auto spent = elapsed(started);
    totals.dispatchNanoseconds += spent;
    const auto missed = std::exchange(computeMissed, DrawChain::Miss::None);
    if (missed == DrawChain::Miss::None) ++computeCounts.misses.front();
    computeCounts.missCosts[static_cast<std::size_t>(missed)] += spent + std::exchange(computeTried, 0u);
    endPlanned(dispatch, recorded, spent);
    if (recorded) {
        totals.dispatches++;
        const bool indirect = dispatch.operation.dispatch.indirect;
        noteStagesWork(dispatch, indirect ? Downgrades::Work::IndirectDispatch : Downgrades::Work::Dispatch, indirect ? 0u : static_cast<std::uint64_t>(groups[0]) * groups[1] * groups[2]);
        noteUses(dispatch, "dispatch");
        return true;
    }
    noteStages(dispatch, Downgrades::Kind::Dropped, reason);
    refuse("dispatch " + reason);
    Downgrades::RefuseExistingPath(dispatch.stages.empty() ? 0u : dispatch.stages.front().program.codeAddress, "dispatch", "dropped while recording: " + reason);
    return false;
}

}

}
