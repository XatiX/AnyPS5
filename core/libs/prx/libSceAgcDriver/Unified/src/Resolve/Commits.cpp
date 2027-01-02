#include "prx/libSceAgcDriver/Unified/src/Resolve/Resolver.hpp"

namespace AgcDriver::Unified::Resolve {

namespace {

inline void Resolver::askCommit(std::uint32_t queue) {
    if (queue >= LaneQueues) return commitReady(queue);
    auto& asked = commitsAsked[queue];
    if (asked.fetch_add(1u, std::memory_order_acq_rel) != 0u) return;
    for (std::uint32_t answers = 1; answers != 0u;) {
        commitReady(queue);
        answers = asked.fetch_sub(answers, std::memory_order_acq_rel) - answers;
    }
}

inline SrwMutex& Resolver::commitMutexFor(std::uint32_t queue) {
    std::lock_guard pendingLock(pendingMutex);
    auto& slot = commitMutexes[queue];
    if (slot == nullptr) slot = std::make_unique<SrwMutex>();
    return *slot;
}

inline void Resolver::takeReady(std::uint32_t queue, std::size_t keepLimit, CommitBatch& batch, std::shared_ptr<BuiltDrawJob>& waitFor) {
    batch.jobs.clear();
    std::lock_guard pendingLock(pendingMutex);
    auto found = pendingBuilds.find(queue);
    if (found == pendingBuilds.end()) return;
    auto& waiting = found->second;
    while (waiting.size() > keepLimit && batch.jobs.size() < CommitBatch::Most) {
        if (!waiting.front()->done.load(std::memory_order_acquire)) {
            if (batch.jobs.empty()) waitFor = waiting.front();
            break;
        }
        batch.jobs.push_back(std::move(waiting.front()));
        waiting.pop_front();
    }
    const auto count = batch.jobs.size();
    if (count != 0u && queue < FastQueueCounts) noteRoom(pendingQueueCounts[queue].fetch_sub(count, std::memory_order_seq_cst) - count);
}

inline void Resolver::handOver(std::uint32_t queue, std::vector<Loop::ItemPtr>& items) {
    if (items.empty()) return;
    const auto count = items.size();
    std::vector<Operation> waits;
    for (const auto& item : items) {
        if (queue != 0u && orderingWait(item->operation)) waits.push_back(item->operation);
    }
    Loop::QueueFor(queue).Push(items);
    for (const auto& operation : waits) notePushed(operation);
    if (queue < FastQueueCounts) inFlightQueueCounts[queue].fetch_sub(count, std::memory_order_release);
}

inline void Resolver::commitBatch(std::uint32_t queue, CommitBatch& batch) {
    for (auto& job : batch.jobs) {
        if (!job->usedForWork) {
            batch.items.push_back(std::move(job->held));
            continue;
        }
        if (!job->passthrough) handOver(queue, batch.items);
        try {
            commitJob(*job);
        } catch (const std::exception& error) {
            std::fprintf(stderr, "[recode-resolve] commit on a builder threw: %s\n", error.what());
            job->Item().resolved = nullptr;
        }
        batch.items.push_back(std::move(job->held));
        job->Release();
        if (!job->pinnedBanks.empty()) job->pinnedBanks.clear();
        if (!job->pinnedSubmissions.empty()) job->pinnedSubmissions.clear();
    }
    handOver(queue, batch.items);
    batch.jobs.clear();
}

inline void Resolver::finishJob(void* resolver, BuiltDrawJob& job) {
    auto& self = *static_cast<Resolver*>(resolver);
    auto& item = job.Item();
    StageCosts::Note(StageCosts::Stage::Resolve, 0u, 1u);
    auto* learned = job.learn ? &job.learned : nullptr;
    auto draw = job.dispatch ? self.finishBuiltDispatch(job, learned) : self.finishBuiltDraw(job, learned);
    DrawPacks::Reference packed;
    if (draw != nullptr && job.dispatch) packed = DrawPacks::AddDispatch(*draw);
    else if (draw != nullptr && item.parameters) packed = DrawPacks::Add(*draw, *item.parameters);
    item.pack = std::move(packed.pack);
    item.packDraw = packed.index;
    item.follows = false;
    if (draw != nullptr) {
        if (job.learn) self.learnPlan(job, *draw);
        if (!job.dispatch) {
            if (item.parameters) item.offsetRefusal = ApplyDrawOffsets(*draw, *item.parameters);
            Record::PrepareOnBuilder(*draw, job.Op().submission, job.targets != nullptr ? job.targets->context : nullptr);
            if (item.parameters && item.offsetRefusal == nullptr) item.follows = DrawPacks::NoteCall({item.pack, item.packDraw}, draw, *item.parameters);
        } else {
            Record::WakeOnBuilder(*draw);
        }
    }
    Record::AnswerOnBuilder(item.pack, item.packDraw, job.Op().submission);
    item.resolved = std::move(draw);
    job.replayed = item.resolved != nullptr;
    job.passthrough = true;
    job.Release();
}

inline void Resolver::commitJob(BuiltDrawJob& job) {
    if (!job.passthrough) finishJob(this, job);
    if (job.replayed && job.Item().resolved != nullptr) finishReplayed(job.Op(), *job.Item().resolved, job.dispatch);
}

inline void Resolver::commitReady(std::uint32_t queue) {
    auto& commitMutex = commitMutexFor(queue);
    std::lock_guard commitLock(commitMutex);
    const auto previous = currentResolvingQueue();
    setResolvingQueue(queue);
    CommitBatch batch;
    for (;;) {
        std::shared_ptr<BuiltDrawJob> waitFor;
        takeReady(queue, 0u, batch, waitFor);
        if (batch.jobs.empty()) break;
        commitBatch(queue, batch);
    }
    setResolvingQueue(previous);
}

inline void Resolver::awaitRoom(std::uint32_t queue, std::size_t keepLimit) {
    constexpr auto LongestWait = std::chrono::milliseconds(1);
    const LaneStage watched(queue, "awaiting room for more builds");
    std::unique_lock lock(roomMutex);
    roomWaiters.fetch_add(1u, std::memory_order_seq_cst);
    roomCv.wait_for(lock, LongestWait, [&] { return pendingQueueCounts[queue].load(std::memory_order_seq_cst) <= keepLimit; });
    roomWaiters.fetch_sub(1u, std::memory_order_seq_cst);
}

inline void Resolver::noteRoom(std::size_t pending) {
    if (pending > PendingLimit || roomWaiters.load(std::memory_order_seq_cst) == 0u) return;
    { std::lock_guard lock(roomMutex); }
    roomCv.notify_all();
}

inline bool Resolver::lockForCommit(std::unique_lock<SrwMutex>& commitLock, std::uint32_t queue, std::size_t keepLimit) {
    if (keepLimit != 0u && queue < FastQueueCounts) {
        constexpr auto SpinLimit = std::chrono::microseconds(100);
        const auto started = std::chrono::steady_clock::now();
        while (!commitLock.try_lock()) {
            if (pendingQueueCounts[queue].load(std::memory_order_acquire) <= keepLimit) return false;
            if (std::chrono::steady_clock::now() - started >= SpinLimit) {
                awaitRoom(queue, keepLimit);
                continue;
            }
            Waits::Pause();
        }
        return true;
    }
    commitLock.lock();
    return true;
}

inline void Resolver::drainQueue(std::uint32_t queue, std::size_t keepLimit, bool onlyReady, const char* why) {
    if (queue < FastQueueCounts) {
        if (onlyReady) {
            if (pendingQueueCounts[queue].load(std::memory_order_acquire) == 0u) return;
        } else if (keepLimit == 0u) {
            if (inFlightQueueCounts[queue].load(std::memory_order_acquire) == 0u) return;
        } else {
            if (pendingQueueCounts[queue].load(std::memory_order_acquire) <= keepLimit) return;
        }
    }
    auto& commitMutex = commitMutexFor(queue);
    CommitBatch batch;
    for (;;) {
        std::shared_ptr<BuiltDrawJob> waitFor;
        {
            std::unique_lock commitLock(commitMutex, std::defer_lock);
            if (onlyReady) {
                if (!commitLock.try_lock()) return;
            } else if (!lockForCommit(commitLock, queue, keepLimit)) {
                return;
            }
            for (;;) {
                takeReady(queue, keepLimit, batch, waitFor);
                if (batch.jobs.empty()) break;
                commitBatch(queue, batch);
            }
        }
        if (waitFor == nullptr || onlyReady) return;
        const auto wallStarted = std::chrono::steady_clock::now();
        {
            const LaneStage watched(queue, why != nullptr ? why : waitFor->dispatch ? "awaiting a pooled dispatch build" : "awaiting a pooled draw build");
            static_cast<void>(Waits::Enabled() && Waits::Spin(Waits::Kind::Lane, [&] { return waitFor->done.load(std::memory_order_acquire); }));
            if (!waitFor->done.load(std::memory_order_acquire)) {
                waitFor->doneWaiters.fetch_add(1u, std::memory_order_acq_rel);
                std::atomic_thread_fence(std::memory_order_seq_cst);
                if (!waitFor->done.load(std::memory_order_acquire)) {
                    std::unique_lock doneLock(waitFor->doneMutex);
                    waitFor->doneCv.wait(doneLock, [&] { return waitFor->done.load(std::memory_order_acquire); });
                }
                waitFor->doneWaiters.fetch_sub(1u, std::memory_order_release);
            }
        }
        StageCosts::Note(StageCosts::Stage::Resolve, elapsed(wallStarted), 0u);
    }
}

inline void Resolver::drainAllQueues() {
    std::vector<std::uint32_t> queues;
    {
        std::lock_guard pendingLock(pendingMutex);
        for (const auto& [queue, list] : pendingBuilds) {
            if (!list.empty()) queues.push_back(queue);
        }
    }
    for (const auto queue : queues) drainQueue(queue);
    while (activeRenewals.load(std::memory_order_acquire) != 0u) std::this_thread::yield();
}

inline void Resolver::pushPendingLocked(std::uint32_t queue, std::shared_ptr<BuiltDrawJob> job) {
    pendingBuilds[queue].push_back(std::move(job));
    if (queue < FastQueueCounts) {
        pendingQueueCounts[queue].fetch_add(1u, std::memory_order_release);
        inFlightQueueCounts[queue].fetch_add(1u, std::memory_order_release);
    }
}

inline void Resolver::pushPendingBatchLocked(std::uint32_t queue, std::vector<std::shared_ptr<BuiltDrawJob>>& jobs) {
    if (jobs.empty()) return;
    const auto count = jobs.size();
    auto& dst = pendingBuilds[queue];
    for (auto& job : jobs) dst.push_back(std::move(job));
    if (queue < FastQueueCounts) {
        pendingQueueCounts[queue].fetch_add(count, std::memory_order_release);
        inFlightQueueCounts[queue].fetch_add(count, std::memory_order_release);
    }
}

}

}
