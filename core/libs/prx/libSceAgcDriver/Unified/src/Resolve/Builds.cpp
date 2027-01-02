#include "prx/libSceAgcDriver/Unified/src/Resolve/Resolver.hpp"

namespace AgcDriver::Unified::Resolve {

namespace {

inline Finishing& Resolver::finishing() {
    static FastTls<std::shared_ptr<Finishing>> ownTls;
    auto& own = ownTls.Get();
    if (own == nullptr) {
        own = std::make_shared<Finishing>();
        std::lock_guard lock(finishersMutex);
        finishers.push_back(own);
    }
    return *own;
}

inline bool Resolver::canResolve(const ResolveInput& state) {
    const auto* submission = state.CurrentSubmission();
    if (submission == nullptr || submission->shaders == nullptr) return false;
    const auto ready = [&] { return attachedDevice.load(std::memory_order_acquire) != nullptr && hasRefill.load(std::memory_order_acquire); };
    if (ready()) return true;
    { std::lock_guard attaching(mutex); }
    return ready();
}

inline void Resolver::noteNoDevice(bool dispatch) {
    auto& work = finishing();
    std::lock_guard own(work.mutex);
    auto& counts = work.Begin(dispatch, attachments.load(std::memory_order_acquire), nullptr);
    counts.noDevice++;
    noteRefusal("no device");
}

inline std::shared_ptr<const ResolvedDraw> Resolver::finishBuiltDispatch(BuiltDrawJob& job, std::vector<Plans::StageLearn>* learned) {
    if (!hasRefill.load(std::memory_order_acquire)) {
        noteNoDevice(true);
        return nullptr;
    }
    auto& work = finishing();
    std::lock_guard own(work.mutex);
    auto& counts = work.Begin(true, attachments.load(std::memory_order_acquire), learned);
    for (std::size_t phase = 0; phase < PhaseCount; ++phase) counts.phases[phase] += job.Programs().nanoseconds[phase];
    counts.programNanoseconds += job.buildNanoseconds;
    if (!job.built) {
        refuse(work, job.reason);
        return nullptr;
    }
    ResolvedDraw dispatch{job.Op(), {}, {}, true};
    const auto& facts = job.Op().dispatch;
    if (facts.indirect) {
        counts.indirect++;
        if (facts.indirectAddress != 0u) dispatch.uses.push_back({facts.indirectAddress, 3u * sizeof(std::uint32_t), false});
        else dispatch.complete = false;
    } else if (job.Programs().compute.has_value()) {
        auto applied = *job.Programs().compute;
        ApplyPartialThreads(applied, facts, job.Shader());
        dispatch.hasOverwriteDispatch = true;
        dispatch.overwriteDispatch.groups = {facts.groupsX, facts.groupsY, facts.groupsZ};
        dispatch.overwriteDispatch.partialThreads = applied.partialThreads;
        dispatch.overwriteDispatch.userCount = 16u;
        const auto present = job.Shader().PresentIn(0x240u, 16u);
        const auto* const words = present != 0u ? job.Shader().ValuesAt(0x240u) : nullptr;
        for (std::uint32_t i = 0; i < 16u; ++i) dispatch.overwriteDispatch.userData[i] = ((present >> i) & 1u) != 0u ? words[i] : 0u;
    }
    dispatch.decodeReads = job.Programs().decodeReads;
    for (const auto& [address, size] : dispatch.decodeReads) {
        if (address != 0u && size != 0u) dispatch.uses.push_back({address, size, false});
    }
    const auto beforeTargets = dispatch.uses.size();
    return resolveStages(work, std::move(dispatch), job, beforeTargets);
}

inline std::shared_ptr<const ResolvedDraw> Resolver::finishBuiltDraw(BuiltDrawJob& job, std::vector<Plans::StageLearn>* learned) {
    if (!hasRefill.load(std::memory_order_acquire)) {
        noteNoDevice(false);
        return nullptr;
    }
    auto& work = finishing();
    std::lock_guard own(work.mutex);
    auto& counts = work.Begin(false, attachments.load(std::memory_order_acquire), learned);
    for (std::size_t phase = 0; phase < PhaseCount; ++phase) counts.phases[phase] += job.Programs().nanoseconds[phase];
    counts.programNanoseconds += job.buildNanoseconds;
    if (!job.built) {
        std::vector<GuestUse> targets;
        TargetUses(job.Whole(), targets);
        noteTargetWrites(targets);
        refuse(work, job.reason);
        return nullptr;
    }
    if (!firstBuilt.exchange(true, std::memory_order_relaxed)) std::fprintf(stderr, "[recode-resolve] first program set: %zu stages\n", job.Programs().stages.size());
    ResolvedDraw draw{job.Op(), {}, {}, true};
    const auto& facts = job.Op().draw;
    if (facts.indexed && facts.indexAddress != 0u) draw.uses.push_back({facts.indexAddress, static_cast<std::uint64_t>(facts.indexCount) * facts.indexSize, false});
    if (facts.indirect) {
        counts.indirect++;
        if (facts.indirectAddress != 0u && facts.indirectBytes != 0u) draw.uses.push_back({facts.indirectAddress, facts.indirectBytes, false});
        else draw.complete = false;
        if (facts.countAddress != 0u) draw.uses.push_back({facts.countAddress, sizeof(std::uint32_t), false});
    }
    draw.decodeReads = job.Programs().decodeReads;
    for (const auto& [address, size] : draw.decodeReads) {
        if (address != 0u && size != 0u) draw.uses.push_back({address, size, false});
    }
    const auto beforeTargets = draw.uses.size();
    TargetUses(job.Programs().decode.state, draw.uses);
    noteTargetWrites(std::span<const GuestUse>(draw.uses).subspan(beforeTargets));
    counts.targetUses += draw.uses.size() - beforeTargets;
    draw.targetBegin = beforeTargets;
    draw.targetEnd = draw.uses.size();
    auto state = std::make_shared<Graphics::State>(job.Programs().decode.state);
    state->passShape.number = DrawChain::PassShapeOf(*state);
    draw.state = std::move(state);
    draw.offsets = frontOffsets(job.Programs());
    return resolveStages(work, std::move(draw), job, beforeTargets);
}

}

}
