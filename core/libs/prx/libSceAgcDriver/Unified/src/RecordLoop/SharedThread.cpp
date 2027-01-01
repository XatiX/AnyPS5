#include "prx/libSceAgcDriver/Unified/src/RecordLoop/Runner.hpp"

namespace AgcDriver::Unified::Loop {

namespace {

constexpr auto EarlierWorkLimit = std::chrono::microseconds(100);

template<class Run>
void runRecordWorker(Run run) {
    SparseFailure failure{};
    try {
        run();
        return;
    } catch (const SparseFailure& stopped) {
        failure = stopped;
    } catch (...) {
        failure.result = ResidencyService::Get().BindFailure();
        if (failure.result == VK_SUCCESS) throw;
    }
    if (const auto* hook = completionHook.load(std::memory_order_acquire); hook && hook->hook) {
        const auto reason = std::string("terminal sparse residency failure: Vulkan result ") + std::to_string(failure.result);
        hook->hook(hook->owner, failure.submission, std::make_exception_ptr(std::runtime_error(reason)));
    } else {
        std::fprintf(stderr, "[recode-loop] sparse bind failed without a completion hook: %d\n", static_cast<int>(failure.result));
    }
}

constexpr auto TokenHoldLimit = std::chrono::milliseconds(2);
constexpr auto ParkedProbeInterval = std::chrono::microseconds(250);
constexpr auto ParkedStallLimit = std::chrono::milliseconds(20);
constexpr auto IdleSleep = std::chrono::microseconds(1000);
constexpr auto SafetySleep = std::chrono::microseconds(100000);
constexpr auto ShortestSleep = std::chrono::microseconds(50);

std::chrono::microseconds blockingSleep(const std::vector<Runner*>& held, bool anyParked, bool anyAwaitsOwn, bool anyGuest, TickClock::time_point now, TickClock::time_point lastParkedSubmit) {
    auto limit = SafetySleep;
    auto reason = Waits::Timed::Safety;
    const auto pick = [&](std::chrono::microseconds candidate, Waits::Timed why) {
        if (candidate >= limit) return;
        limit = candidate;
        reason = why;
    };
    if (anyGuest) pick(std::chrono::duration_cast<std::chrono::microseconds>(ParkedProbeInterval), Waits::Timed::GuestLabel);
    if (anyParked) {
        const auto interval = anyAwaitsOwn ? std::min(WaitSubmitInterval, std::chrono::microseconds(1500)) : WaitSubmitInterval;
        const auto since = std::chrono::duration_cast<std::chrono::microseconds>(now - lastParkedSubmit);
        pick(since < interval ? interval - since : ShortestSleep, Waits::Timed::ParkedSubmit);
    }
    for (const auto* runner : held) {
        if (!runner->Parked() && runner->LockMissed()) pick(std::chrono::duration_cast<std::chrono::microseconds>(ParkedProbeInterval), Waits::Timed::LockBusy);
    }
    if (Graphics::Recorder::PendingUrgentSince().has_value()) pick(UrgentLabelDeadline, Waits::Timed::ParkedSubmit);
    const auto device = Resolve::AttachedDevice();
    const auto* recorder = device != nullptr ? device->graphicsContextRef().recorder : nullptr;
    if (Graphics::Recorder::PendingLabelSince().has_value() || Graphics::Recorder::RecordedWorkSinceSubmit() != 0u) pick(idleSubmitDelay(recorder), Waits::Timed::ParkedSubmit);
    if (recorder != nullptr && !recorder->HasTimeline()) pick(IdleSleep, Waits::Timed::NoTimeline);
    Waits::NoteTimed(reason);
    return std::max(limit, ShortestSleep);
}

void runSharedThread() {
    AgcDriver::DriverDetail::NameDriverThread("rc record");
    HostStall::MarkGuestBlockingThread();
    CpuCacheProfile::PinStageThread(CpuCacheProfile::StageThread::Record, "rc record");
    if (CpuCacheProfile::RecordCoreReserved()) Waits::MarkOwnCore();
    CommandEncoder::AttachThisThread();
    auto& shared = sharedThread();
    StartLoopSampler(0);
    std::vector<Runner*> held;
    std::uint64_t seenRegistered = ~std::uint64_t{0};
    std::unique_lock<RecordMutexType> token(RecordMutex(), std::defer_lock);
    auto tokenSince = TickClock::now();
    auto lastParkedSubmit = TickClock::now();
    bool newlyParked = false;
    std::optional<TickClock::time_point> stalledSince;
    bool stallReported = false;
    auto reported = TickClock::now();
    const auto releaseToken = [&] {
        if (!token.owns_lock()) return;
        token.unlock();
        shared.yields.fetch_add(1, std::memory_order_relaxed);
    };
    auto now = TickClock::now();
    std::uint32_t opsSinceClock = 0;
    EarlierWork earlier(EarlierWorkLimit);
    const bool blocks = Waits::Enabled();
    if (blocks) Graphics::Recorder::SetProgressHook(&Wake);
    for (;;) {
        if (const auto now = shared.registered.load(std::memory_order_acquire); now != seenRegistered) {
            std::lock_guard lock(shared.mutex);
            seenRegistered = now;
            held.clear();
            for (const auto& runner : shared.runners) held.push_back(runner.get());
        }
        const auto wakeSeen = WakeSerial();
        if (const auto requested = submitRequest().load(std::memory_order_acquire); requested != 0u) {
            requireResidency();
            if (const auto device = Resolve::AttachedDevice(); device != nullptr) {
                std::lock_guard lock(RecordMutex());
                if (auto* recorder = device->graphicsContextRef().recorder; recorder != nullptr) {
                    if (recorder->Submissions() < requested && !recorder->Idle()) {
                        submitRecorder(*recorder, SubmitCause::Asked);
                        noteSharedSubmit(TickClock::now());
                    }
                    auto expected = requested;
                    if (recorder->Submissions() >= requested || recorder->Idle()) submitRequest().compare_exchange_strong(expected, 0u, std::memory_order_acq_rel);
                }
            }
        }
        if (Graphics::Recorder::HasCompletedInFlight()) {
            if (const auto device = Resolve::AttachedDevice(); device != nullptr) {
                std::unique_lock lock(RecordMutex(), std::defer_lock);
                if (token.owns_lock() || lock.try_lock()) {
                    if (auto* recorder = device->graphicsContextRef().recorder; recorder != nullptr && recorder->Reap()) {
                        totals().keptReaps.fetch_add(1, std::memory_order_relaxed);
                    }
                }
            }
        }
        bool ran = false;
        bool anyParked = false;
        bool allParked = !held.empty();
        bool anyAwaitsOwn = false;
        bool anyGuest = false;
        for (auto* runner : held) {
            if (!runner->Parked()) {
                allParked = false;
                continue;
            }
            if (runner->Resume()) {
                FrameTimeline::Trace(FrameTimeline::Event::QueueResumed, runner->Queue());
                shared.resumes.fetch_add(1, std::memory_order_relaxed);
                ran = true;
                allParked = false;
            } else {
                anyParked = true;
                if (runner->AwaitsOwnWork()) anyAwaitsOwn = true;
                else anyGuest = true;
            }
        }
        Runner* chosen = nullptr;
        std::uint64_t lowest = ~std::uint64_t{0};
        for (auto* runner : held) {
            if (runner->Parked()) continue;
            const auto front = QueueFor(runner->Queue()).FrontSubmission();
            if (front && *front < lowest) {
                lowest = *front;
                chosen = runner;
            }
        }
        bool holding = false;
        if (chosen != nullptr) {
            auto awaited = lowest;
            for (auto* runner : held) {
                if (runner->Parked()) continue;
                const auto& queue = QueueFor(runner->Queue());
                const auto expected = queue.ExpectedSubmission();
                if (expected && *expected < awaited && !queue.FrontSubmission()) awaited = *expected;
            }
            holding = awaited < lowest && earlier.Holds(awaited, std::chrono::steady_clock::now());
            if (holding) chosen = nullptr;
            else earlier.Clear();
        }
        if (chosen != nullptr) {
            auto& queue = QueueFor(chosen->Queue());
            std::uint32_t stepped = 0;
            std::unique_lock<RecordMutexType> burstLock(RecordMutex(), std::defer_lock);
            bool encoderBatch = false;
            const auto closeBurstBatch = [&] {
                if (encoderBatch) {
                    encoderBatch = false;
                    CommandEncoder::EndBatch();
                }
                if (burstLock.owns_lock()) burstLock.unlock();
            };
            struct CloseBurstGuard {
                const decltype(closeBurstBatch)& close;
                ~CloseBurstGuard() { close(); }
            } closeBurstGuard{closeBurstBatch};
            for (std::uint32_t burst = 0; burst < 256u && !chosen->Parked(); ++burst) {
                if (burst != 0u) {
                    const auto next = queue.FrontSubmission();
                    if (!next || *next != lowest) break;
                    if (gpuSections().waiting.load(std::memory_order_relaxed) || submitRequest().load(std::memory_order_relaxed) != 0u || ((token.owns_lock() || burstLock.owns_lock()) && RecordMutex().Waiters() != 0u)) break;
                }
                Touches::Upcoming upcoming;
                auto* const item = queue.Next(Touches::Enabled() ? &upcoming : nullptr);
                if (item == nullptr) break;
                if (Touches::Enabled()) Touches::Prefetch(upcoming);
                const bool guarded = !item->guards.empty();
                const bool graphicsOp = IsDraw(item->operation.kind) || IsDispatch(item->operation.kind);
                const bool storeOp = item->operation.kind == OpKind::LabelStore || item->operation.kind == OpKind::Copy || item->operation.kind == OpKind::Fill;
                const bool simpleStore = item->operation.kind == OpKind::SampleDump || (storeOp && (item->operation.opcode == 0x37u || item->operation.opcode == 0x49u));
                const bool maySettle = guarded || (storeOp && !simpleStore);
                const bool keepBatchOp = !guarded && (graphicsOp || (encoderBatch && (item->operation.kind == OpKind::Marker || simpleStore)));
                if (keepBatchOp) {
                    if (!token.owns_lock() && !burstLock.owns_lock()) burstLock.lock();
                    if (!encoderBatch) {
                        CommandEncoder::BeginBatch();
                        encoderBatch = true;
                    }
                } else {
                    closeBurstBatch();
                    if (maySettle) releaseToken();
                }
                const auto stepStarted = FrameTimeline::Tracing() ? FrameTimeline::SteadyNow() : std::int64_t{0};
                chosen->Step(std::move(*item), true);
                if (stepStarted != 0) chosen->TraceStep(FrameTimeline::SteadyNow() - stepStarted);
                ++stepped;
                ran = true;
                if (chosen->Parked()) {
                    shared.parks.fetch_add(1, std::memory_order_relaxed);
                    newlyParked = true;
                    break;
                }
            }
            chosen->EndBurst();
            if (stepped != 0u) shared.operations.fetch_add(stepped, std::memory_order_relaxed);
        }
        if (!anyParked || newlyParked) {
            for (auto* runner : held) {
                if (runner->Parked()) {
                    anyParked = true;
                    if (runner->AwaitsOwnWork()) anyAwaitsOwn = true;
                }
            }
        }
        bool anyRunnable = false;
        if (anyParked) {
            for (auto* runner : held) {
                if (!runner->Parked() && QueueFor(runner->Queue()).FrontSubmission().has_value()) {
                    anyRunnable = true;
                    break;
                }
            }
        }
        if (!anyParked) {
            newlyParked = false;
        } else if (newlyParked) {
            if (!anyRunnable && (anyAwaitsOwn || Graphics::Recorder::PendingUrgentSince().has_value())) {
                lastParkedSubmit = TickClock::time_point{};
                newlyParked = false;
            } else if (!anyRunnable) {
                newlyParked = false;
            }
        }
        if (++opsSinceClock >= 16u || anyParked || !ran || (token.owns_lock() && (RecordMutex().Waiters() != 0u || gpuSections().waiting.load(std::memory_order_acquire)))) {
            opsSinceClock = 0;
            now = TickClock::now();
        }
        const auto lastSubmitAt = std::max(lastParkedSubmit, loadSharedSubmit());
        const bool urgentPending = Graphics::Recorder::PendingUrgentSince().has_value();
        const auto parkedInterval = (!ran && !anyRunnable && (anyAwaitsOwn || urgentPending)) ? std::min(WaitSubmitInterval, std::chrono::microseconds(1500)) : (!anyRunnable ? WaitSubmitInterval : std::max(WaitSubmitInterval, std::chrono::microseconds(16000)));
        if (anyParked && now - lastSubmitAt >= parkedInterval) {
            requireResidency();
            lastParkedSubmit = now;
            if (const auto device = Resolve::AttachedDevice(); device != nullptr) {
                std::lock_guard lock(RecordMutex());
                if (auto* recorder = device->graphicsContextRef().recorder; recorder != nullptr && !recorder->Idle()) {
                    if (!recorder->RenderPassOpen() || !anyRunnable || urgentPending || now - lastSubmitAt >= PassLabelDeadline) {
                        submitRecorder(*recorder, SubmitCause::Parked);
                        noteSharedSubmit(now);
                        static_cast<void>(recorder->Reap());
                    }
                }
            }
        }
        if (token.owns_lock() && (RecordMutex().Waiters() != 0u || gpuSections().waiting.load(std::memory_order_acquire) || now - tokenSince >= TokenHoldLimit)) releaseToken();
        if (gpuSections().waiting.load(std::memory_order_acquire)) runPendingGpuSection();
        if (now - reported > std::chrono::seconds(10)) {
            reported = now;
            for (auto* runner : held) runner->Report();
            std::fprintf(stderr, "[recode-record-thread] stalls with every queue parked that released a held flip: %llu\n", static_cast<unsigned long long>(shared.stallReleases.load()));
            std::fprintf(stderr, "[recode-record-thread] queues %zu, operations %llu, parks %llu, resumes %llu, token yields %llu, idle sleeps %llu, holds for earlier work %llu (%llu given up)\n", held.size(), static_cast<unsigned long long>(shared.operations.load()), static_cast<unsigned long long>(shared.parks.load()), static_cast<unsigned long long>(shared.resumes.load()), static_cast<unsigned long long>(shared.yields.load()), static_cast<unsigned long long>(shared.idles.load()), static_cast<unsigned long long>(earlier.Holding()), static_cast<unsigned long long>(earlier.GivenUp()));
            if (blocks) std::fprintf(stderr, "%s\n%s\n", Waits::CensusLine().c_str(), ConsumePublishes::CensusLine().c_str());
        }
        if (auto* hook = parkedStallHook.load(std::memory_order_acquire); hook != nullptr) {
            if (ran || !allParked || anyAwaitsOwn || chosen != nullptr) {
                stalledSince.reset();
                if (std::exchange(stallReported, false)) hook(false);
            } else if (!stalledSince) {
                stalledSince = now;
            } else if (!stallReported && now - *stalledSince >= ParkedStallLimit) {
                stallReported = true;
                shared.stallReleases.fetch_add(1, std::memory_order_relaxed);
                hook(true);
            }
        }
        if (holding && !ran) {
            CommandEncoder::Flush();
            releaseToken();
            const auto heldAt = FrameTimeline::Tracing() ? FrameTimeline::SteadyNow() : std::int64_t{0};
            if (Waits::SpinUntil(Waits::Now() + 50000, [&] { return WakeSerial() != wakeSeen; })) Waits::NoteSpinHit(Waits::Kind::Record);
            if (heldAt != 0) FrameTimeline::Trace(FrameTimeline::Event::HeldForEarlier, static_cast<std::uint64_t>(FrameTimeline::SteadyNow() - heldAt), lowest);
            continue;
        }
        if (ran) continue;
        requireResidency();
        CommandEncoder::Flush();
        releaseToken();
        Runner* settler = nullptr;
        for (auto* runner : held) {
            if (!runner->Parked()) {
                runner->Idle(false);
                if (settler == nullptr) settler = runner;
            }
        }
        if (settler != nullptr) settler->SettleSharedIdle();
        shared.idles.fetch_add(1, std::memory_order_relaxed);
        if (blocks) {
            const auto waitStarted = FrameTimeline::Tracing() ? FrameTimeline::SteadyNow() : std::int64_t{0};
            WaitForWake(wakeSeen, blockingSleep(held, anyParked, anyAwaitsOwn, anyGuest, now, lastParkedSubmit));
            if (waitStarted != 0) FrameTimeline::Trace(FrameTimeline::Event::RecorderWaited, static_cast<std::uint64_t>(FrameTimeline::SteadyNow() - waitStarted), anyParked ? 1u : 0u);
            continue;
        }
        WaitForWake(wakeSeen, anyParked ? std::chrono::duration_cast<std::chrono::microseconds>(ParkedProbeInterval) : IdleSleep);
    }
}

void ensureShared(std::uint32_t queue) {
    auto& shared = sharedThread();
    std::lock_guard lock(shared.mutex);
    auto runner = std::make_unique<Runner>(queue);
    runner->Attach(true);
    shared.runners.push_back(std::move(runner));
    shared.registered.fetch_add(1, std::memory_order_release);
    if (shared.started) return;
    shared.started = true;
    std::thread([] { runRecordWorker(runSharedThread); }).detach();
}

}

}
