#include "prx/libSceAgcDriver/Unified/src/Resolve/Resolver.hpp"

namespace AgcDriver::Unified::Resolve {

namespace {

bool resolvesEarly(std::uint32_t queue) {
    return queue != 0u && queue < LaneQueues;
}

void awaitOwnRecord(std::uint32_t queue) {
    if (queue == 0u) return;
    auto& state = catchUp();
    std::pair<std::uint64_t, std::uint32_t> last;
    {
        std::lock_guard lock(state.mutex);
        const auto found = state.lastPushed.find(queue);
        if (found == state.lastPushed.end()) return;
        last = found->second;
    }
    if (Loop::Passed(queue, last.first, last.second)) return;
    state.waits.fetch_add(1, std::memory_order_relaxed);
    const LaneStage watched(queue, "awaiting its own record"); 
    for (std::uint32_t round = 0; round < 10u; ++round) {
        if (Loop::WaitPassed(queue, last.first, last.second, std::chrono::milliseconds(2000))) return;
    }
    if (state.timeouts.fetch_add(1, std::memory_order_relaxed) < 20u) std::fprintf(stderr, "[recode-resolve-after-record] queue 0x%x waited 2 s for submission %llu offset %u to be recorded\n", queue, static_cast<unsigned long long>(last.first), last.second);
}

std::uint64_t computeProgram(const QueueState& state) {
    return (static_cast<std::uint64_t>(DriverDetail::readRegister(state.shader, 0x20c)) << 8u) | (static_cast<std::uint64_t>(DriverDetail::readRegister(state.shader, 0x20d) & 0xffu) << 40u);
}

inline void Resolver::awaitTurn(std::uint32_t queue) {
    if (resolvesEarly(queue)) drainQueue(queue, 0u, false, "awaiting builds: before an operation that keeps its turn");
    awaitOwnRecord(queue);
}

inline SharedBanks& Resolver::banksFor(std::uint32_t queue) {
    static FastTls<SharedBanks> elsewhere;
    return queue < LaneQueues ? sharedBanks[queue] : elsewhere.Get();
}

inline std::shared_ptr<BuiltDrawJob> Resolver::newJob(std::uint32_t queue) {
    if (queue >= LaneQueues) return std::make_shared<BuiltDrawJob>();
    auto job = laneJobs[queue].Take();
    job->Renew();
    return job;
}

inline std::shared_ptr<BuiltDrawJob> Resolver::newPassthroughJob(std::uint32_t queue) {
    auto job = queue < LaneQueues ? laneJobs[queue].Take() : std::make_shared<BuiltDrawJob>();
    job->RenewPassthrough();
    return job;
}

inline std::shared_ptr<BuiltDrawJob> Resolver::dispatchJob(const Operation& operation, const ResolveInput& state, bool allocateItem, BatchPin* pin) {
    auto job = newJob(operation.queue);
    const auto patch = state.Patch();
    job->patch.assign(patch.begin(), patch.end());
    job->state.Take(state.Live(), state.versions, banksFor(operation.queue), patch.empty() || patch.size() >= StructKeys::PatchLimit ? 0u : state.shaderBase, pin);
    job->submission = state.CurrentSubmission();
    if (allocateItem) {
        job->held = Loop::NewItem();
        job->Op() = operation;
        if (pin != nullptr) pin->PinSubmission(state.Held());
        else job->Item().submission = state.Held();
    } else {
        if (pin != nullptr) pin->PinSubmission(state.Held());
        job->held = loopItem(operation, nullptr, state, pin == nullptr);
    }
    job->targets = buildTargets.load(std::memory_order_acquire);
    job->memoryTicket = state.memoryTicket;
    job->finish = &Resolver::finishJob;
    job->resolver = this;
    job->dispatch = true;
    return job;
}

inline std::shared_ptr<BuiltDrawJob> Resolver::drawJob(const Operation& operation, const ResolveInput& state, BatchPin* pin) {
    auto job = newJob(operation.queue);
    const auto patch = state.Patch();
    job->patch.assign(patch.begin(), patch.end());
    job->state.Take(state.Live(), state.versions, banksFor(operation.queue), patch.empty() || patch.size() >= StructKeys::PatchLimit ? 0u : state.shaderBase, pin);
    job->submission = state.CurrentSubmission();
    if (pin != nullptr) pin->PinSubmission(state.Held());
    job->held = loopItem(operation, nullptr, state, pin == nullptr);
    job->targets = buildTargets.load(std::memory_order_acquire);
    job->memoryTicket = state.memoryTicket;
    job->finish = &Resolver::finishJob;
    job->resolver = this;
    return job;
}

inline void Resolver::awaitMemory(const Operation& operation, const ResolveInput& state) {
    if (state.memoryTicket == 0u || Intake::MemoryCollected(state.memoryTicket)) return;
    const LaneStage watched(operation.queue, "awaiting the memory the game changed");
    Intake::AwaitMemory(state.memoryTicket);
}

inline void Resolver::holdDispatch(const Operation& operation, const ResolveInput& state) {
    auto& held = heldDraws[operation.queue];
    const std::uint64_t groupKey = operation.barrierEpoch != 0u ? operation.barrierEpoch : operation.submission;
    if (PassUnits::Enabled() && !held.Empty() && !held.SameGroup(true, groupKey)) sendHeldDraws(operation.queue);
    auto job = dispatchJob(operation, state, false, &heldPins[operation.queue]);
    job->replay = &Resolver::replayDispatch;
    held.Hold(std::move(job), true, true, groupKey);
    if (held.Full(pooledReplayBatch())) sendHeldDraws(operation.queue);
}

inline bool Resolver::replayDispatch(void* resolver, BuiltDrawJob& job) {
    auto& self = *static_cast<Resolver*>(resolver);
    ResolveInput state;
    state.job = &job;
    state.submission = job.submission;
    state.patch = job.patch;
    auto attempt = Plans::Enabled() ? self.attemptReplay(job.Op(), state, true) : PlanAttempt{};
    if (attempt.resolved == nullptr) {
        job.learn = attempt.learn;
        return false;
    }
    job.Item().resolved = std::move(attempt.resolved);
    job.Item().pack = std::move(attempt.packed.pack);
    job.Item().packDraw = attempt.packed.index;
    Record::WakeOnBuilder(*job.Item().resolved);
    Record::AnswerOnBuilder(job.Item().pack, job.Item().packDraw, job.Op().submission);
    job.passthrough = true;
    job.replayed = true;
    return true;
}

inline void Resolver::holdDraw(const Operation& operation, const ResolveInput& state) {
    auto& held = heldDraws[operation.queue];
    const std::uint64_t groupKey = operation.submission;
    if (PassUnits::Enabled() && !held.Empty() && !held.SameGroup(false, groupKey)) sendHeldDraws(operation.queue);
    auto job = drawJob(operation, state, &heldPins[operation.queue]);
    job->replay = &Resolver::replayHeld;
    held.Hold(std::move(job), true, false, groupKey);
    if (held.Full(pooledReplayBatch())) sendHeldDraws(operation.queue);
}

inline bool Resolver::holdMarker(const Operation& operation, const ResolveInput& state) {
    if (!StaysAmongDraws(operation) || operation.queue >= LaneQueues || heldDraws[operation.queue].Empty()) return false;
    auto job = newPassthroughJob(operation.queue);
    job->held = loopItem(operation, nullptr, state);
    auto& held = heldDraws[operation.queue];
    held.Hold(std::move(job), false);
    if (held.Full(pooledReplayBatch())) sendHeldDraws(operation.queue);
    return true;
}

inline void Resolver::pushBehindBuilds(const Operation& operation, Loop::ItemPtr item) {
    auto job = newPassthroughJob(operation.queue);
    job->held = std::move(item);
    if (auto& held = heldDraws[operation.queue]; !held.Empty()) {
        held.Hold(std::move(job), false);
        if (held.Full(pooledReplayBatch())) sendHeldDraws(operation.queue);
        return;
    }
    {
        std::lock_guard pendingLock(pendingMutex);
        pushPendingLocked(operation.queue, std::move(job));
    }
    askCommit(operation.queue);
}

inline void Resolver::sendHeldDraws(std::uint32_t queue) {
    if (queue >= LaneQueues || heldDraws[queue].Empty()) return;
    auto taken = heldDraws[queue].Take();
    if (!taken.work.empty()) heldPins[queue].MoveInto(taken.work.back()->pinnedBanks, taken.work.back()->pinnedSubmissions);
    else heldPins[queue].Clear();
    {
        std::lock_guard pendingLock(pendingMutex);
        pushPendingBatchLocked(queue, taken.ordered);
    }
    auto first = std::move(taken.work.front());
    taken.work.erase(taken.work.begin());
    first->followers = std::move(taken.work);
    builderPool.Submit(std::move(first), [this](std::uint32_t asked) { askCommit(asked); }, [this](ProgramSet& programs) { prepareTables(programs); });
    drainQueue(queue, PendingLimit, false, "awaiting builds: pending limit at a batch of draws");
}

inline bool Resolver::replayHeld(void* resolver, BuiltDrawJob& job) {
    auto& self = *static_cast<Resolver*>(resolver);
    ResolveInput state;
    state.job = &job;
    state.submission = job.submission;
    state.patch = job.patch;
    auto attempt = self.attemptReplay(job.Op(), state, false, false, job.Item().parameters ? &*job.Item().parameters : nullptr);
    if (attempt.resolved == nullptr) {
        job.learn = attempt.learn;
        return false;
    }
    if (job.Item().parameters) job.Item().offsetRefusal = ApplyDrawOffsets(*attempt.resolved, *job.Item().parameters);
    job.Item().resolved = std::move(attempt.resolved);
    job.Item().pack = std::move(attempt.packed.pack);
    job.Item().packDraw = attempt.packed.index;
    job.passthrough = true;
    job.replayed = true;
    Record::PrepareOnBuilder(*job.Item().resolved, job.Op().submission, job.targets != nullptr ? job.targets->context : nullptr);
    Record::AnswerOnBuilder(job.Item().pack, job.Item().packDraw, job.Op().submission);
    if (job.Item().parameters && job.Item().offsetRefusal == nullptr) job.Item().follows = DrawPacks::NoteCall({job.Item().pack, job.Item().packDraw}, job.Item().resolved, *job.Item().parameters);
    return true;
}

inline std::shared_ptr<EarlyDispatch> Resolver::earlyDispatch(const Operation& operation, const ResolveInput& state) {
    const auto queue = operation.queue;
    if (!resolvesEarly(queue)) {
        awaitOwnRecord(queue);
        return nullptr;
    }
    auto& waited = orderingWaits[queue];
    if (!waited.has_value()) return nullptr;
    if (Loop::Passed(queue, waited->first, waited->second)) {
        waited.reset();
        return nullptr;
    }
    const auto program = computeProgram(state.Live());
    if (tableMissed[queue] == operation.submission || EarlyResolve::Keepers().Keeps(program)) {
        awaitTurn(queue);
        return nullptr;
    }
    auto early = std::make_shared<EarlyDispatch>();
    early->program = program;
    early->again = dispatchJob(operation, state);
    EarlyResolve::NoteEarly();
    return early;
}

inline Resolver::PlanAttempt Resolver::attemptDispatch(const Operation& operation, const ResolveInput& state, EarlyDispatch* early) {
    if (!Plans::Enabled()) return {};
    auto attempt = attemptReplay(operation, state, true);
    if (early == nullptr || attempt.resolved == nullptr) return attempt;
    early->witness = EarlyResolve::Witness::Take(readsOf(*attempt.resolved), EarlyResolve::GuestAccess());
    attempt = attemptReplay(operation, state, true, true);
    if (attempt.resolved != nullptr && !early->witness.Covers(readsOf(*attempt.resolved))) attempt = {};
    return attempt;
}

inline bool Resolver::EarlyHolds(const Loop::Item& item) {
    auto& early = *item.early;
    if (early.again == nullptr) return true;
    const auto verdict = EarlyResolve::CheckAtRecord(early.witness);
    if (verdict == EarlyResolve::Verdict::Holds) return true;
    EarlyResolve::NoteRenewed(early.program, verdict);
    auto job = std::move(early.again);
    early.again.reset();
    job->finish = nullptr;
    activeRenewals.fetch_add(1u, std::memory_order_acq_rel);
    job->renew = [this, held = std::weak_ptr<EarlyDispatch>(item.early)](BuiltDrawJob& built) {
        struct ReleaseRenewal {
            std::atomic<std::uint32_t>& active;
            ~ReleaseRenewal() { active.fetch_sub(1u, std::memory_order_acq_rel); }
        } guard{activeRenewals};
        if (const auto target = held.lock()) renewDispatch(built, *target);
    };
    builderPool.Submit(std::move(job), [this](std::uint32_t queue) { askCommit(queue); }, [this](ProgramSet& programs) { prepareTables(programs); });
    return false;
}

inline void Resolver::renewDispatch(BuiltDrawJob& job, EarlyDispatch& early) {
    std::shared_ptr<const ResolvedDraw> dispatch;
    const auto previous = currentResolvingQueue();
    setResolvingQueue(job.Op().queue);
    try {
        const TableUpdates::PointScope tablePoint({job.Op().queue, job.Op().submission, job.Op().packetOffset});
        dispatch = finishBuiltDispatch(job);
        if (dispatch != nullptr) finishReplayed(job.Op(), *dispatch, true);
    } catch (const std::exception& error) {
        std::fprintf(stderr, "[recode-resolve] decoding a dispatch again threw: %s\n", error.what());
        dispatch = nullptr;
    }
    setResolvingQueue(previous);
    early.renewed = std::move(dispatch);
    early.done.store(true, std::memory_order_release);
    Loop::Wake();
}

}

}
