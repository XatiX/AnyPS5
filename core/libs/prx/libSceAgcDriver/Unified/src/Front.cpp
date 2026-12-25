#include "prx/libSceAgcDriver/Unified/include/Front.hpp"
#include "prx/libSceAgcDriver/Unified/include/CpuCacheProfile.hpp"
#include "prx/libSceAgcDriver/Unified/include/Resolve.hpp"
#include "prx/libSceAgcDriver/Unified/include/StageCosts.hpp"
#include "prx/libSceAgcDriver/Unified/include/StructKey.hpp"
#include "prx/libSceAgcDriver/Unified/include/Waits.hpp"
#include "prx/libSceAgcDriver/Execution/include/Driver/Queues/WorkerAffinity.hpp"
#include "prx/libSceAgcDriver/Execution/include/HostStall.hpp"
#include "prx/libSceAgcDriver/Execution/include/WorkerSampler.hpp"
#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>

namespace AgcDriver::Unified {

struct Front::Lane {
    explicit Lane(std::uint32_t queue) : state(queue) {}

    class Forward : public Sink {
    public:
        Forward(Front& front, Lane& lane) : front(front), lane(lane) {}
        void Emit(const Operation& operation) override {
            lane.state.RetireBefore(operation.snapshots);
            if (operation.kind == OpKind::Wait) {
                Operation wait = operation;
                static_cast<void>(front.order.Resolve(wait));
                deliver(wait);
                return;
            }
            static_cast<void>(front.order.Note(operation));
            deliver(operation);
        }
        void MakeRoom() override { std::this_thread::yield(); }

    private:
        void deliver(const Operation& operation) {
            if (!front.consumer) return;
            if (!lane.timesDecode) {
                front.consumer(operation, lane.state);
                return;
            }
            const auto start = std::chrono::steady_clock::now();
            front.consumer(operation, lane.state);
            lane.consumerNanoseconds += static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - start).count());
        }
        Front& front;
        Lane& lane;
    };

    DecodeState state;
    SpscRing<Input, LaneDepth> input;
    std::atomic<std::uint32_t> wake{0};
    std::atomic<std::uint64_t> pushed{0};
    std::atomic<std::uint64_t> decoded{0};
    std::atomic<std::uint64_t> decodeNanoseconds{0};
    std::atomic<bool> stop{false};
    std::atomic<bool> sleeping{false};
    std::atomic<std::uint32_t> decodedWaiters{0};
    std::atomic<std::uint32_t> roomWaiters{0};
    std::atomic<std::uint32_t> room{0};
    const bool blocks = Waits::Enabled();
    std::mutex publishedMutex;
    LaneTotals published;
    std::thread thread;
    std::uint64_t lagNanoseconds = 0;
    std::uint64_t lagLongest = 0;
    std::uint64_t lagCount = 0;
    std::uint64_t lagBusyNanoseconds = 0;
    std::atomic<std::uint64_t> throttledShared{0};
    bool timesDecode = StructKey::Enabled();
    std::uint64_t consumerNanoseconds = 0;
    std::chrono::steady_clock::time_point lagReported = std::chrono::steady_clock::now();
};

namespace {

std::uint64_t laneMaxPending() {
    static const std::uint64_t limit = [] {
        const char* text = std::getenv("APS5_RECODE_LANE_MAX_PENDING");
        return text != nullptr ? static_cast<std::uint64_t>(std::strtoull(text, nullptr, 10)) : std::uint64_t{0};
    }();
    return limit;
}

void waitDecoded(std::atomic<std::uint64_t>& decoded, std::atomic<std::uint32_t>& waiters, bool blocks, const auto& done) {
    if (!blocks) {
        for (auto seen = decoded.load(std::memory_order_acquire); !done(seen); seen = decoded.load(std::memory_order_acquire)) decoded.wait(seen, std::memory_order_acquire);
        return;
    }
    waiters.fetch_add(1, std::memory_order_seq_cst);
    for (auto seen = decoded.load(std::memory_order_seq_cst); !done(seen); seen = decoded.load(std::memory_order_seq_cst)) decoded.wait(seen, std::memory_order_seq_cst);
    waiters.fetch_sub(1, std::memory_order_seq_cst);
}

}

Front::Front(Consumer consumer, bool resolve, UseSink uses, bool snapshots) : consumer(std::move(consumer)), resolve(resolve), snapshots(snapshots), uses(std::move(uses)) {}

Front::~Front() {
    std::lock_guard lock(lanesMutex);
    for (auto& [queue, lane] : lanes) {
        lane->stop.store(true, std::memory_order_release);
        lane->wake.fetch_add(1, std::memory_order_release);
        lane->wake.notify_one();
    }
    for (auto& [queue, lane] : lanes) {
        if (lane->thread.joinable()) lane->thread.join();
    }
}

Front::Lane& Front::laneFor(std::uint32_t queue) {
    std::lock_guard lock(lanesMutex);
    auto& lane = lanes[queue];
    if (lane == nullptr) {
        lane = std::make_unique<Lane>(queue);
        lane->state.SetResolve(resolve);
        lane->state.SetSnapshots(snapshots);
        lane->state.SetUses(uses);
        Lane& created = *lane;
        created.thread = std::thread([this, &created, queue] {
            char name[16];
            std::snprintf(name, sizeof(name), "rc lane %x", static_cast<unsigned>(queue));
            AgcDriver::DriverDetail::NameDriverThread(name);
            HostStall::MarkGuestBlockingThread();
            if (queue == 0u) CpuCacheProfile::PinStageThread(CpuCacheProfile::StageThread::Lane, name);
            StartLaneSampler(queue);
            run(created);
        });
    }
    return *lane;
}

void Front::Push(std::shared_ptr<const DriverDetail::Submission> submission, std::uint64_t ticket, bool frameEnd) {
    Lane& lane = laneFor(submission->queue);
    const bool reset = submission->queue == 0 && graphicsReset.exchange(false, std::memory_order_relaxed);
    if (const auto limit = laneMaxPending(); limit != 0u) {
        bool waited = false;
        waitDecoded(lane.decoded, lane.decodedWaiters, lane.blocks, [&](std::uint64_t done) {
            if (lane.pushed.load(std::memory_order_acquire) - done < limit) return true;
            waited = true;
            return false;
        });
        if (waited) lane.throttledShared.fetch_add(1, std::memory_order_relaxed);
    }
    Input item{std::move(submission), reset, ticket, frameEnd, std::chrono::steady_clock::now()};
    if (lane.blocks) {
        while (!lane.input.TryPush(item)) {
            if (Waits::Spin(Waits::Kind::LaneRoom, [&] { return lane.input.TryPush(item); })) break;
            lane.roomWaiters.fetch_add(1, std::memory_order_seq_cst);
            std::atomic_thread_fence(std::memory_order_seq_cst);
            const auto seen = lane.room.load(std::memory_order_seq_cst);
            const bool pushed = lane.input.TryPush(item);
            if (!pushed) {
                const auto sleptAt = Waits::Now();
                lane.room.wait(seen, std::memory_order_seq_cst);
                Waits::NoteSleep(Waits::Kind::LaneRoom, sleptAt);
            }
            lane.roomWaiters.fetch_sub(1, std::memory_order_seq_cst);
            if (pushed) break;
        }
        lane.pushed.fetch_add(1, std::memory_order_release);
        lane.wake.fetch_add(1, std::memory_order_seq_cst);
        if (lane.sleeping.load(std::memory_order_seq_cst)) {
            Waits::NoteWake(Waits::Kind::Lane);
            lane.wake.notify_one();
        }
        return;
    }
    while (!lane.input.TryPush(item)) std::this_thread::yield();
    lane.pushed.fetch_add(1, std::memory_order_release);
    lane.wake.fetch_add(1, std::memory_order_release);
    lane.wake.notify_one();
}

void Front::run(Lane& lane) {
    Lane::Forward sink(*this, lane);
    const auto sleep = [&lane] {
        if (Waits::Spin(Waits::Kind::Lane, [&lane] { return lane.input.Size() != 0u || lane.stop.load(std::memory_order_acquire); })) return;
        const auto sleptAt = Waits::Now();
        lane.sleeping.store(true, std::memory_order_seq_cst);
        const auto seen = lane.wake.load(std::memory_order_seq_cst);
        if (lane.input.Size() == 0u && !lane.stop.load(std::memory_order_seq_cst)) lane.wake.wait(seen, std::memory_order_seq_cst);
        lane.sleeping.store(false, std::memory_order_seq_cst);
        Waits::NoteSleep(Waits::Kind::Lane, sleptAt);
    };
    for (;;) {
        const auto seen = lane.wake.load(std::memory_order_acquire);
        auto next = lane.input.TryPop();
        if (!next.has_value()) {
            if (lane.stop.load(std::memory_order_acquire)) return;
            if (lane.blocks) sleep();
            else lane.wake.wait(seen, std::memory_order_acquire);
            continue;
        }
        if (lane.blocks) {
            std::atomic_thread_fence(std::memory_order_seq_cst);
            if (lane.roomWaiters.load(std::memory_order_relaxed) != 0u) {
                lane.room.fetch_add(1, std::memory_order_seq_cst);
                Waits::NoteWake(Waits::Kind::LaneRoom);
                lane.room.notify_all();
            }
        }
        const auto start = std::chrono::steady_clock::now();
        static const bool reportsLag = std::getenv("APS5_RECODE_LANE_LAG") != nullptr;
        if (reportsLag) {
            const auto lag = static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(start - next->pushedAt).count());
            lane.lagNanoseconds += lag;
            lane.lagLongest = std::max(lane.lagLongest, lag);
            lane.lagCount++;
            if (start - lane.lagReported >= std::chrono::seconds(10)) {
                std::fprintf(stderr, "[recode-lane-lag] queue 0x%x: %llu submissions, push to decode mean %.1f ms, longest %.1f ms; %llu submits throttled; busy %.0f ms; stages: %s\n", lane.state.Queue(), static_cast<unsigned long long>(lane.lagCount), lane.lagCount != 0u ? static_cast<double>(lane.lagNanoseconds) / 1e6 / static_cast<double>(lane.lagCount) : 0.0, static_cast<double>(lane.lagLongest) / 1e6, static_cast<unsigned long long>(lane.throttledShared.exchange(0, std::memory_order_relaxed)), static_cast<double>(lane.lagBusyNanoseconds) / 1e6, Resolve::LaneStageLine(lane.state.Queue()).c_str());
                lane.lagBusyNanoseconds = 0;
                lane.lagNanoseconds = 0;
                lane.lagLongest = 0;
                lane.lagCount = 0;
                lane.lagReported = start;
            }
        }
        if (next->reset) lane.state.ResetQueueState();
        if (next->ticket != 0u) {
            Prepare callback;
            {
                std::lock_guard lock(prepareMutex);
                callback = prepare;
            }
            if (callback) callback(next->ticket, next->frameEnd);
        }
        lane.state.Hold(next->submission);
        const auto decodeStart = lane.timesDecode ? std::chrono::steady_clock::now() : start;
        const auto decodedBefore = lane.state.Counts().operations;
        DecodeSubmission(*next->submission, lane.state, sink);
        Operation end{};
        end.kind = OpKind::SubmissionEnd;
        end.queue = next->submission->queue;
        end.submission = next->submission->serial;
        end.packetOffset = static_cast<std::uint32_t>(next->submission->commands.size());
        lane.state.Stamp(end);
        sink.Emit(end);
        lane.state.Hold(nullptr);
        const auto finished = std::chrono::steady_clock::now();
        if (lane.timesDecode) {
            const auto decoding = static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(finished - decodeStart).count());
            StageCosts::Note(StageCosts::Stage::Decode, decoding - std::min(decoding, lane.consumerNanoseconds), lane.state.Counts().operations - decodedBefore + 1u);
            lane.consumerNanoseconds = 0;
        }
        const auto spent = std::chrono::duration_cast<std::chrono::nanoseconds>(finished - start).count();
        lane.decodeNanoseconds.fetch_add(static_cast<std::uint64_t>(spent), std::memory_order_relaxed);
        lane.lagBusyNanoseconds += static_cast<std::uint64_t>(spent);
        next->submission.reset();
        {
            std::lock_guard lock(lane.publishedMutex);
            lane.published.queue = lane.state.Queue();
            ++lane.published.submissions;
            lane.published.decodeNanoseconds += static_cast<std::uint64_t>(spent);
            lane.published.counts = lane.state.Counts();
        }
        if (lane.blocks) {
            lane.decoded.fetch_add(1, std::memory_order_seq_cst);
            if (lane.decodedWaiters.load(std::memory_order_seq_cst) != 0u) lane.decoded.notify_all();
            continue;
        }
        lane.decoded.fetch_add(1, std::memory_order_release);
        lane.decoded.notify_all();
    }
}

void Front::Flush() {
    std::vector<Lane*> current;
    {
        std::lock_guard lock(lanesMutex);
        for (auto& [queue, lane] : lanes) current.push_back(lane.get());
    }
    for (Lane* lane : current) {
        const auto target = lane->pushed.load(std::memory_order_acquire);
        waitDecoded(lane->decoded, lane->decodedWaiters, lane->blocks, [target](std::uint64_t done) { return done >= target; });
    }
}

std::vector<LaneTotals> Front::Totals(bool flush) {
    if (flush) Flush();
    std::vector<LaneTotals> totals;
    std::lock_guard lock(lanesMutex);
    for (auto& [queue, lane] : lanes) {
        std::lock_guard publishedLock(lane->publishedMutex);
        totals.push_back(lane->published);
        totals.back().queue = queue;
    }
    return totals;
}

}
