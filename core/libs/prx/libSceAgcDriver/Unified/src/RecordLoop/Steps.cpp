#include "prx/libSceAgcDriver/Unified/src/RecordLoop/Runner.hpp"

namespace AgcDriver::Unified::Loop {

namespace {

constexpr auto UrgentInterval = std::chrono::microseconds(4000);

std::atomic<std::int64_t>& sharedLastWorkTicks() {
    static std::atomic<std::int64_t> ticks{0};
    return ticks;
}

void noteSharedWork(TickClock::time_point at) {
    sharedLastWorkTicks().store(at.time_since_epoch().count(), std::memory_order_relaxed);
}

TickClock::time_point loadSharedWork() {
    return TickClock::time_point(TickClock::duration(sharedLastWorkTicks().load(std::memory_order_relaxed)));
}

constexpr auto RecorderReapInterval = std::chrono::microseconds(1000);
constexpr std::uint64_t RecorderBatchCap = 2048;
constexpr std::uint64_t RecorderPassCap = 3072;

TickClock::duration waitReport() {
    if (longFrameNanoseconds() != 0u) return std::chrono::milliseconds(1000);
    return WaitReport;
}

std::int64_t nowNanoseconds() {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(TickClock::now().time_since_epoch()).count();
}

std::string stuckLine() {
    std::string line;
    const auto now = nowNanoseconds();
    std::lock_guard lock(progressMutex);
    for (const auto& [queue, progress] : progresses) {
        const auto since = progress->busySince.load(std::memory_order_acquire);
        if (since == 0 || now - since < 5'000'000'000ll) continue;
        char text[256];
        std::snprintf(text, sizeof(text), "\n[recode-loop] queue 0x%x stuck %.1f s in %s on submission %llu offset %u opcode 0x%x", queue, static_cast<double>(now - since) / 1e9, progress->stage.load(std::memory_order_relaxed), static_cast<unsigned long long>(progress->busySubmission.load(std::memory_order_relaxed)), progress->busyOffset.load(std::memory_order_relaxed), progress->busyOpcode.load(std::memory_order_relaxed));
        line += text;
    }
    return line;
}

class ItemReaper {
public:
    ItemReaper() {
        std::thread([this] { run(); }).detach();
    }

    void RetireBatch(std::vector<Item>& batch) {
        if (batch.empty()) return;
        {
            std::lock_guard lock(mutex);
            if (pending.empty()) {
                pending.swap(batch);
            } else {
                pending.insert(pending.end(), std::make_move_iterator(batch.begin()), std::make_move_iterator(batch.end()));
                batch.clear();
            }
        }
        rest.Wake(mutex, wake, [] {});
    }

    void RetirePassed(std::vector<std::vector<ItemPtr>>& passed) {
        if (passed.empty()) return;
        KeepFinished(passed);
        rest.Wake(mutex, wake, [] {});
    }

private:
    void run() {
        AgcDriver::DriverDetail::NameDriverThread("rc item reaper");
        CpuCacheProfile::PinBackgroundThread("rc item reaper");
        std::vector<Item> local;
        for (;;) {
            {
                std::unique_lock lock(mutex);
                rest.Wait(lock, wake, [&] { return !pending.empty() || AnyFinished(); });
                local.swap(pending);
            }
            local.clear();
            while (RetireFinished()) {
            }
        }
    }

    std::mutex mutex;
    std::condition_variable wake;
    Waits::SleepFlag rest;
    std::vector<Item> pending;
};

ItemReaper& itemReaper() {
    static auto* reaper = new ItemReaper();
    return *reaper;
}

inline void Runner::Attach(bool sharedThread) {
    busy = &progressFor(queue);
    parkable = sharedThread;
}

inline void Runner::Report() {
    if (TickClock::now() - reported <= std::chrono::seconds(10)) return;
    reported = TickClock::now();
    std::fprintf(stderr, "[recode-loop] queue 0x%x: %s%s\n[recode-loop] queue 0x%x stages (10 s): %s\n", queue, Line().c_str(), stuckLine().c_str(), queue, stageLine().c_str());
    if (CommandEncoder::Enabled()) std::fprintf(stderr, "%s\n", CommandEncoder::Line().c_str());
}

inline void Runner::Step(Item&& item, bool inPlace) {
    if (renderingStopped) return;
    requireResidency(item.operation.submission);
    const MemoryCore::RecordingSubmission recordingSubmission(item.operation.submission, handedFloor);
    auto& progress = *busy;
    stage("operation");
    lastWork = TickClock::now();
    static FastTls<TickClock::time_point> lastThreadEpochBumpTls;
    auto& lastThreadEpochBump = lastThreadEpochBumpTls.Get();
    const bool newSubmission = item.operation.submission != lastSubmission;
    const bool safetyDue = lastThreadEpochBump != TickClock::time_point{} && lastWork - lastThreadEpochBump >= std::chrono::milliseconds(8);
    if (safetyDue) {
        lastSubmission = item.operation.submission;
        lastThreadEpochBump = lastWork;
        static_cast<void>(MemoryCore::Get().BumpCheckEpoch());
    } else if (newSubmission) {
        lastSubmission = item.operation.submission;
        if (lastThreadEpochBump == TickClock::time_point{}) lastThreadEpochBump = lastWork;
        MemoryCore::Get().BumpStateEpoch();
    } else if (lastThreadEpochBump == TickClock::time_point{}) {
        lastThreadEpochBump = lastWork;
    }
    noteSharedWork(lastWork);
    progress.busySubmission.store(item.operation.submission, std::memory_order_relaxed);
    progress.busyOffset.store(item.operation.packetOffset, std::memory_order_relaxed);
    progress.busyOpcode.store(item.operation.opcode, std::memory_order_relaxed);
    progress.busySince.store(nowNanoseconds(), std::memory_order_release);
    try {
        if (!item.guards.empty()) stage("checking guards");
        if (item.guards.empty() || guardsPass(item)) handle(item);
        else if (item.operation.kind == OpKind::Flip) releaseFlip(item);
        if (renderingStopped) {
            progress.busySince.store(0, std::memory_order_release);
            return;
        }
        requireResidency(item.operation.submission);
        if (parkNext) {
            parkNext = false;
            parked = std::move(item);
            if (parkedForPipeline) {
                setPipelineHostStall(true);
                setPipelineClockPause(true);
            }
            parkedSince = lastWork;
            parkedWarned = lastWork;
            progress.busySince.store(0, std::memory_order_release);
            stage("waiting on memory");
            return;
        }
        stage("finishing an operation");
    } catch (const std::exception& error) {
        parkNext = false;
        parkedForPipeline = false;
        setPipelineHostStall(false);
        setDispatchPipelineWait(false);
        setPipelineClockPause(false);
        requireResidency(item.operation.submission);
        Record::RefuseUnrecorded("loop operation", 0, std::string("record loop threw: ") + error.what());
        totals().refused.fetch_add(1, std::memory_order_relaxed);
    }
    const auto* last = std::exchange(reached, nullptr);
    finish(last != nullptr ? *last : item);
    CommandEncoder::Flush();
    if (!inPlace) retireItem(std::move(item));
}

inline bool Runner::AwaitsOwnWork() const {
    if (!parked) return false;
    if (parkedForPipeline || parked->operation.kind == OpKind::RenderingWait) return true;
    return LabelsPending(parked->operation.address, static_cast<std::size_t>(parked->operation.size));
}

inline bool Runner::Resume() {
    if (!parked) return false;
    static const bool gatesThreads = std::getenv("APS5_SAMPLE_THREADS_GATED") != nullptr;
    if (gatesThreads && !stallGateOpen && TickClock::now() - parkedSince > std::chrono::milliseconds(300)) {
        GateThreadsSampler(true);
        stallGateOpen = true;
    }
    const bool resumed = resumeParked();
    if (resumed && stallGateOpen) {
        GateThreadsSampler(false);
        stallGateOpen = false;
    }
    return resumed;
}

inline bool Runner::resumeParked() {
    requireResidency(parked->operation.submission);
    const auto& operation = parked->operation;
    if (parkedForPipeline) {
        if (!Resolve::TakeRenewed(*parked)) {
            if (const auto now = TickClock::now(); now - parkedWarned > waitReport()) {
                parkedWarned = now;
                std::fprintf(stderr, "[recode-loop] queue 0x%x waits %.1f s for a dispatch to be decoded again (submission %llu, packet offset %u)\n", queue, std::chrono::duration<double>(now - parkedSince).count(), static_cast<unsigned long long>(operation.submission), operation.packetOffset);
            }
            return false;
        }
        const auto device = Resolve::AttachedDevice();
        if (device != nullptr && parked->resolved != nullptr) {
            const bool pending = IsDraw(operation.kind) ? Record::RecordDrawPipelinePending(device->graphicsContextRef(), *parked->resolved, true) : Record::RecordDispatchPipelinePending(device->graphicsContextRef(), *device, *parked->resolved);
            if (pending) {
                prebuildDrawsAhead(*device);
                if (const auto now = TickClock::now(); now - parkedWarned > waitReport()) {
                    parkedWarned = now;
                    std::fprintf(stderr, "[recode-loop] queue 0x%x waits %.1f s for a %s pipeline build (parked on the shared record thread, submission %llu; %zu queued operations looked at, %llu draws behind it found building)\n", queue, std::chrono::duration<double>(now - parkedSince).count(), IsDraw(operation.kind) ? "draw" : "dispatch", static_cast<unsigned long long>(operation.submission), aheadScanned, static_cast<unsigned long long>(aheadPending));
                }
                return false;
            }
        }
        parkedForPipeline = false;
        setPipelineHostStall(false);
        setDispatchPipelineWait(false);
        setPipelineClockPause(false);
        StoryQueueParked_nid_no_patch(queue, false);
        auto item = std::move(*parked);
        parked.reset();
        static_cast<void>(MemoryCore::Get().BumpCheckEpoch());
        Step(std::move(item));
        return true;
    }
    if (operation.kind == OpKind::RenderingWait) {
        if (!renderingReady(*parked)) {
            if (renderingStopped) {
                parked.reset();
                return true;
            }
            if (const auto now = TickClock::now(); now - parkedWarned > waitReport()) {
                parkedWarned = now;
                std::fprintf(stderr, "[recode-loop] queue 0x%x waits %.1f s for rendering (packet offset %llu; parked on the shared record thread, submission %llu)\n", queue, std::chrono::duration<double>(now - parkedSince).count(), static_cast<unsigned long long>(operation.packetOffset), static_cast<unsigned long long>(operation.submission));
            }
            return false;
        }
    } else if (!probeWait(operation, parkedSince)) {
        if (const auto now = TickClock::now(); now - parkedWarned > waitReport()) {
            parkedWarned = now;
            const auto latest = Labels::Table().Latest(operation.address, static_cast<std::size_t>(operation.size));
            std::fprintf(stderr, "[recode-loop] queue 0x%x waits %.1f s at 0x%llx (function %u ref 0x%llx mask 0x%llx; guest 0x%llx, label table %s0x%llx, pending %d; parked on the shared record thread, submission %llu)\n", queue, std::chrono::duration<double>(now - parkedSince).count(), static_cast<unsigned long long>(operation.address), static_cast<unsigned>(operation.function), static_cast<unsigned long long>(operation.value), static_cast<unsigned long long>(operation.mask), static_cast<unsigned long long>(guestValue(operation)), latest ? "" : "none ", latest ? static_cast<unsigned long long>(latest->value) : 0ull, LabelsPending(operation.address, static_cast<std::size_t>(operation.size)) ? 1 : 0, static_cast<unsigned long long>(operation.submission));
        }
        return false;
    }
    if (longFrameNanoseconds() != 0u) noteGapWait(*parked);
    auto item = std::move(*parked);
    parked.reset();
    stage("finishing an operation");
    finish(item);
    CommandEncoder::Flush();
    retireItem(std::move(item));
    return true;
}

inline void Runner::noteGapWait(const Item& item) {
    const auto& operation = item.operation;
    const auto spent = static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(TickClock::now() - parkedSince).count());
    auto& gap = gapStages();
    gap.parkedNanoseconds += spent;
    if (spent >= 50000000u) gap.longWaits++;
    if (spent <= gap.longestWait) return;
    gap.longestWait = spent;
    gap.longestQueue = queue;
    gap.longestAddress = operation.kind == OpKind::RenderingWait ? 0u : operation.address;
    gap.longestValue = operation.value;
    gap.longestFromTable = operation.kind != OpKind::RenderingWait && Labels::Table().Latest(operation.address, static_cast<std::size_t>(operation.size)).has_value();
    gap.longestSubmission = operation.submission;
}

inline void Runner::Idle(bool settleRecorder) {
    if (!retiredItems.empty()) itemReaper().RetireBatch(retiredItems);
    if (settleRecorder) {
        stage("reaping while idle");
        settleIdle();
    } else {
        reportIdle();
    }
    stage("waiting for operations");
}

inline void Runner::SettleSharedIdle() {
    stage("reaping while idle");
    settleIdle();
    stage("waiting for operations");
}

inline void Runner::EndBurst() {
    itemReaper().RetirePassed(QueueFor(queue).Passed());
    if (burstNeedsFence) {
        burstNeedsFence = false;
        auto& progress = *busy;
        std::atomic_thread_fence(std::memory_order_seq_cst);
        if (progress.waiters.load(std::memory_order_seq_cst) != 0u) {
            std::lock_guard lock(progress.mutex);
            progress.advanced.notify_all();
        }
    }
    if (!Parked()) stage("waiting for other queues");
}

inline void Runner::retireItem(Item&& item) {
    if (item.resolved == nullptr && item.submission == nullptr && item.words.empty() && item.guards.empty() && item.payload.empty()) return;
    retiredItems.push_back(std::move(item));
    if (retiredItems.size() >= 64u) itemReaper().RetireBatch(retiredItems);
}

inline void Runner::finish(const Item& item) {
    requireResidency(item.operation.submission);
    auto& progress = *busy;
    progress.busySince.store(0, std::memory_order_release);
    const auto nextSeq = progress.seq.load(std::memory_order_relaxed) + 1u;
    progress.seq.store(nextSeq, std::memory_order_relaxed);
    std::atomic_thread_fence(std::memory_order_release);
    progress.offset.store(item.operation.packetOffset, std::memory_order_relaxed);
    progress.submission.store(item.operation.submission, std::memory_order_relaxed);
    progress.seq.store(nextSeq + 1u, std::memory_order_release);
    progress.any.store(true, std::memory_order_release);
    const bool graphicsOp = IsDraw(item.operation.kind) || IsDispatch(item.operation.kind);
    if (!graphicsOp || progress.waiters.load(std::memory_order_relaxed) != 0u) {
        burstNeedsFence = false;
        std::atomic_thread_fence(std::memory_order_seq_cst);
        if (progress.waiters.load(std::memory_order_seq_cst) != 0u) {
            std::lock_guard lock(progress.mutex);
            progress.advanced.notify_all();
        }
    } else {
        burstNeedsFence = true;
    }
    if (item.operation.kind == OpKind::RenderingWait || item.operation.kind == OpKind::Flip) static_cast<void>(MemoryCore::Get().BumpCheckEpoch());
    if (submitRequest().load(std::memory_order_relaxed) != 0u) honourSubmitRequest();
    if (++opsSinceKeep >= 8u || !graphicsOp) {
        opsSinceKeep = 0;
        stage("keeping recorder moving");
        keepRecorderMoving();
        stage("finishing an operation");
    }
    if (!RecordMutex().HeldByThisThread() && gpuSections().waiting.load(std::memory_order_acquire)) {
        stage("present section");
        runPendingGpuSection();
        stage("finishing an operation");
    }
}

inline void Runner::reportIdle() {
    const auto now = TickClock::now();
    if (lastWork.time_since_epoch().count() == 0 || now - lastWork < std::chrono::seconds(5) || now - lastIdleReport < std::chrono::seconds(5)) return;
    lastIdleReport = now;
    std::string line;
    for (const auto& stored : recent) {
        if (stored.address == 0u) continue;
        std::uint64_t guest = 0;
        if (GuestMemory::Accessible(reinterpret_cast<const void*>(static_cast<std::uintptr_t>(stored.address)), stored.bytes)) std::memcpy(&guest, reinterpret_cast<const void*>(static_cast<std::uintptr_t>(stored.address)), stored.bytes);
        char text[96];
        std::snprintf(text, sizeof(text), " 0x%llx stored 0x%llx guest 0x%llx;", static_cast<unsigned long long>(stored.address), static_cast<unsigned long long>(stored.value), static_cast<unsigned long long>(guest));
        line += text;
    }
    const auto device = Resolve::AttachedDevice();
    const auto* recorder = device != nullptr ? device->graphicsContextRef().recorder : nullptr;
    std::fprintf(stderr, "[recode-loop] queue 0x%x idle %.1f s, recorder %s; last label stores:%s\n%s\n[recode-lanes] %s\n", queue, std::chrono::duration<double>(now - lastWork).count(), recorder == nullptr ? "none" : recorder->Idle() ? "idle" : "busy", line.c_str(), Releases::Line().c_str(), Resolve::LaneLine().c_str());
}

inline void Runner::honourSubmitRequest() {
    const auto requested = submitRequest().load(std::memory_order_acquire);
    if (requested == 0u) return;
    const auto device = Resolve::AttachedDevice();
    if (device == nullptr) return;
    std::lock_guard lock(RecordMutex());
    auto* recorder = device->graphicsContextRef().recorder;
    if (recorder == nullptr) return;
    if (recorder->Submissions() < requested && !recorder->Idle()) {
        submitRecorder(*recorder, SubmitCause::Asked);
        noteSharedSubmit(TickClock::now());
    }
    auto expected = requested;
    if (recorder->Submissions() >= requested || recorder->Idle()) submitRequest().compare_exchange_strong(expected, 0u, std::memory_order_acq_rel);
}

inline void Runner::keepRecorderMoving() {
    const auto now = TickClock::now();
    const auto urgentPending = Graphics::Recorder::PendingUrgentSince();
    const auto pending = Graphics::Recorder::PendingLabelSince();
    bool labelDue = false;
    const bool urgentAllowed = now - lastUrgentSubmit >= UrgentInterval;
    if (urgentPending.has_value() || pending.has_value()) {
        const auto steadyNow = std::chrono::steady_clock::now();
        if (urgentAllowed && urgentPending.has_value() && steadyNow - *urgentPending >= UrgentLabelDeadline) labelDue = true;
        else if (pending.has_value() && steadyNow - *pending >= RecorderLabelDeadline) labelDue = true;
    }
    const bool capped = Graphics::Recorder::RecordedWorkSinceSubmit() >= RecorderBatchCap;
    const bool completed = Graphics::Recorder::HasCompletedInFlight();
    const bool reapDue = completed || ((Graphics::Recorder::PendingCompletionLabels() != 0 || Graphics::Recorder::PendingWriteBackCompletions() != 0) && now - lastReap >= RecorderReapInterval);
    if (!labelDue && !capped && !reapDue) return;
    const auto device = Resolve::AttachedDevice();
    if (device == nullptr) return;
    std::unique_lock lock(RecordMutex(), std::defer_lock);
    if (labelDue || capped) lock.lock();
    else if (!lock.try_lock()) return;
    auto* recorder = device->graphicsContextRef().recorder;
    if (recorder == nullptr) return;
    const auto liveUrgent = Graphics::Recorder::PendingUrgentSince();
    const auto livePending = Graphics::Recorder::PendingLabelSince();
    bool submitForLabel = false;
    const bool passOpen = recorder->RenderPassOpen();
    auto cause = SubmitCause::Full;
    if (liveUrgent.has_value() || livePending.has_value()) {
        const auto steadyNow = std::chrono::steady_clock::now();
        if (urgentAllowed && liveUrgent.has_value() && steadyNow - *liveUrgent >= (passOpen ? UrgentPassDeadline : UrgentLabelDeadline)) {
            submitForLabel = true;
            lastUrgentSubmit = now;
            cause = SubmitCause::Interrupt;
        }
        else if (livePending.has_value()) {
            const auto effectiveDeadline = passOpen ? std::max(RecorderLabelDeadline, PassLabelDeadline) : RecorderLabelDeadline;
            submitForLabel = steadyNow - *livePending >= effectiveDeadline;
            if (submitForLabel) cause = SubmitCause::Label;
        }
    }
    if (submitForLabel || (capped && Graphics::Recorder::RecordedWorkSinceSubmit() >= (passOpen ? RecorderPassCap : RecorderBatchCap))) {
        submitRecorder(*recorder, cause);
        lastSubmit = now;
        noteSharedSubmit(now);
        totals().keptSubmits.fetch_add(1, std::memory_order_relaxed);
    }
    if (reapDue) {
        lastReap = now;
        if (recorder->Reap()) totals().keptReaps.fetch_add(1, std::memory_order_relaxed);
    }
}

inline void Runner::settleIdle() {
    requireResidency();
    lockMissed = false;
    if (Record::RunNotesPending()) Record::FlushRunNotes();
    reportIdle();
    honourSubmitRequest();
    keepRecorderMoving();
    if (!RecordMutex().HeldByThisThread() && gpuSections().waiting.load(std::memory_order_acquire)) {
        stage("present section");
        runPendingGpuSection();
        stage("reaping while idle");
    }
    const auto device = Resolve::AttachedDevice();
    if (device == nullptr) return;
    std::unique_lock lock(RecordMutex(), std::try_to_lock);
    if (!lock.owns_lock()) {
        lockMissed = true;
        return;
    }
    auto* recorder = device->graphicsContextRef().recorder;
    if (recorder == nullptr || recorder->Idle()) return;
    const auto recentWork = loadSharedWork();
    const auto now = TickClock::now();
    const bool deferIdleSubmit = !Graphics::Recorder::PendingUrgentSince().has_value() && recentWork.time_since_epoch().count() != 0 && now - recentWork < idleSubmitDelay(recorder);
    if (!deferIdleSubmit) {
        submitRecorder(*recorder, SubmitCause::Idle);
        noteSharedSubmit(now);
    }
    if (recorder->Reap()) totals().idleReaps.fetch_add(1, std::memory_order_relaxed);
}

inline bool Runner::renderingReady(const Item& item) {
    try {
        if (renderingDone.valid()) {
            if (renderingDone.wait_for(std::chrono::seconds(0)) != std::future_status::ready) return false;
            renderingDone.get();
            return true;
        }
        if (!item.submission) throw std::runtime_error("missing rendering submission");
        const auto& wait = item.submission->renderingWaits.at(item.operation.packetOffset);
        if (!wait) throw std::runtime_error("missing rendering ticket");
        if (!parkable) {
            wait->Wait();
            return true;
        }
        if (const auto ready = wait->Poll()) return *ready;
        std::packaged_task<void()> task([ticket = wait] { ticket->Wait(); });
        renderingDone = task.get_future();
        std::thread([task = std::move(task)]() mutable {
            task();
            Wake();
        }).detach();
        return false;
    } catch (const ProcessShutdown&) {
        renderingStopped = true;
    } catch (...) {
        renderingStopped = true;
        if (const auto* hook = completionHook.load(std::memory_order_acquire); hook != nullptr && hook->hook != nullptr) {
            hook->hook(hook->owner, item.operation.submission, std::current_exception());
        } else {
            std::fprintf(stderr, "[recode-loop] queue 0x%x rendering wait failed without a completion hook\n", queue);
        }
    }
    return false;
}

}

}
