#include "prx/libSceAgcDriver/Unified/src/DrawRecorder/Recorder.hpp"

namespace AgcDriver::Unified::Record {

namespace {

inline std::size_t DrawRecorder::consumeDirtyReads(std::vector<std::pair<std::uint64_t, std::uint64_t>>& ranges, std::uint64_t submission, bool alreadyFiltered) {
    static_cast<void>(submission);
    if (!alreadyFiltered) {
        auto& core = MemoryCore::Get();
        const auto& pages = core.Pages();
        const auto floor = core.BusyCheckFloor();
        if (floor != 0u) {
            std::size_t kept = 0;
            for (const auto& range : ranges) {
                if (range.second == 0u) continue;
                if (pages.AlreadyCheckedIn(std::span<const std::pair<std::uint64_t, std::uint64_t>>(&range, 1u), floor, CleanConsumePageLimit) && core.BusyCheckFloor() == floor) {
                    continue;
                }
                ranges[kept++] = range;
            }
            ranges.resize(kept);
            if (ranges.empty()) return 0;
        }
    }
    return RouteMemory::ConsumeIn(ranges, nullptr, MemoryCore::Get().BusyCheckFloor());
}

inline bool DrawRecorder::shaderHasBdaPagetable(const std::shared_ptr<const ShaderRecompiler::RecompileResult>& result) {
    if (result == nullptr) return false;
    const auto* raw = result.get();
    const auto slot = static_cast<std::size_t>((reinterpret_cast<std::uintptr_t>(raw) * 0x9e3779b97f4a7c15ull) >> 53u) & (hasBdaPagetableCache.size() - 1u);
    auto& entry = hasBdaPagetableCache[slot];
    if (entry.result == raw && !entry.resultWeak.expired() && !entry.resultWeak.owner_before(result) && !result.owner_before(entry.resultWeak)) return entry.stores;
    const bool has = std::ranges::any_of(raw->bindings, [](const auto& binding) { return binding.role == ShaderRecompiler::DescriptorRole::BdaPagetable; });
    entry = {raw, result, has};
    return has;
}

inline bool DrawRecorder::shaderStoresThroughAddresses(const std::shared_ptr<const ShaderRecompiler::RecompileResult>& result) {
    if (result == nullptr) return false;
    const auto* raw = result.get();
    const auto slot = static_cast<std::size_t>((reinterpret_cast<std::uintptr_t>(raw) * 0x9e3779b97f4a7c15ull) >> 53u) & (storesThroughAddrCache.size() - 1u);
    auto& entry = storesThroughAddrCache[slot];
    if (entry.result == raw && !entry.resultWeak.expired() && !entry.resultWeak.owner_before(result) && !result.owner_before(entry.resultWeak)) return entry.stores;
    const bool stores = Graphics::ShaderStoresThroughAddresses(raw->spirv);
    entry = {raw, result, stores};
    return stores;
}

inline DrawRecorder::UnattributedBdaAccess DrawRecorder::shaderUnattributedBdaAccess(const Resolve::ResolvedStage& stage) {
    const auto& resultSp = stage.program.result;
    const auto* result = resultSp.get();
    if (result == nullptr) return {};
    const auto& variantSp = stage.program.variant;
    const auto* variant = variantSp.get();
    const auto* plan = stage.program.capture != nullptr ? stage.program.capture->plan.get() : nullptr;
    bool unattributedRead = false;
    bool unattributedStore = false;
    bool bindlessDescriptorRead = false;
    std::uint64_t readMask = 0;
    std::uint64_t storedMask = 0;
    bool hasPhysicalPointers = false;
    const auto key = (static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(result)) * 0x9e3779b97f4a7c15ull) ^ (static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(variant)) * 0xbf58476d1ce4e5b9ull) ^ (static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(plan)) * 0x94d049bb133111ebull);
    auto& entry = unattributedBdaCache[static_cast<std::size_t>(key >> 52u) & (unattributedBdaCache.size() - 1u)];
    const bool resultMatch = entry.result == result && !entry.resultWeak.expired() && !entry.resultWeak.owner_before(resultSp) && !resultSp.owner_before(entry.resultWeak);
    const bool variantMatch = entry.variant == variant && (variant == nullptr || (!entry.variantWeak.expired() && !entry.variantWeak.owner_before(variantSp) && !variantSp.owner_before(entry.variantWeak)));
    const bool planMatch = entry.plan == plan && (plan == nullptr || (!entry.planWeak.expired() && !entry.planWeak.owner_before(stage.program.capture->plan) && !stage.program.capture->plan.owner_before(entry.planWeak)));
    if (resultMatch && variantMatch && planMatch) {
        unattributedRead = entry.unattributedRead;
        unattributedStore = entry.unattributedStore;
        readMask = entry.readMask;
        storedMask = entry.storedMask;
        hasPhysicalPointers = entry.hasPhysicalPointers;
        bindlessDescriptorRead = entry.bindlessDescriptorRead;
    } else {
        const std::uint32_t kbDword = variant != nullptr ? variant->info.bindings.KnownBufferDword() : 0u;
        const std::uint32_t kbCount = variant != nullptr ? variant->info.bindings.knownBufferCount : 0u;
        const auto guestBases = variant != nullptr ? Unified::CollectKnownBufferGuestBases(variant->info, plan) : std::vector<Unified::KnownBufferGuestBase>{};
        const auto analysis = Unified::ShaderAnalyzeKnownBuffers(result->spirv, kbDword, kbCount, guestBases);
        std::weak_ptr<const ShaderRecompiler::IrResourcePlan> planWeak;
        if (stage.program.capture != nullptr) planWeak = stage.program.capture->plan;
        entry = {result, resultSp, variant, variantSp, plan, std::move(planWeak), analysis.unattributedRead, analysis.unattributedStore, analysis.readMask, analysis.storedMask, analysis.hasPhysicalPointers, analysis.bindlessDescriptorRead};
        unattributedRead = analysis.unattributedRead;
        unattributedStore = analysis.unattributedStore;
        readMask = analysis.readMask;
        storedMask = analysis.storedMask;
        hasPhysicalPointers = analysis.hasPhysicalPointers;
        bindlessDescriptorRead = analysis.bindlessDescriptorRead;
    }
    if (hasPhysicalPointers) {
        const std::size_t knownCount = variant != nullptr ? static_cast<std::size_t>(variant->info.bindings.knownBufferCount) : std::size_t{0};
        const std::size_t trackedCount = std::min<std::size_t>(knownCount, 64u);
        if (!stage.knownBuffers.empty()) {
            const std::size_t totalCount = std::max(stage.knownBuffers.size(), knownCount);
            for (std::size_t index = 0; index < totalCount; ++index) {
                const bool missing = index >= stage.knownBuffers.size() || (!stage.knownBuffers[index].empty && (stage.knownBuffers[index].address == 0u || stage.knownBuffers[index].bytes == 0u));
                if (missing) {
                    const bool accessedRead = index >= trackedCount || ((readMask >> index) & 1ull) != 0ull;
                    const bool accessedStore = index >= trackedCount || ((storedMask >> index) & 1ull) != 0ull;
                    if (accessedRead) unattributedRead = true;
                    if (accessedStore) unattributedStore = true;
                }
            }
        } else if (variant != nullptr && stage.program.capture != nullptr) {
            const auto& infos = variant->info.info.knownBuffers;
            const auto& values = stage.program.capture->snapshot.knownBuffers;
            const bool cleanSnapshot = stage.program.capture->snapshot.srtPoison.empty() && stage.program.capture->snapshot.nullRootReads == 0u;
            const std::size_t totalCount = std::max(infos.size(), knownCount);
            for (std::size_t index = 0; index < totalCount; ++index) {
                const auto [address, bytes] = index < infos.size() && index < values.size() ? Resolve::KnownBufferSpan(infos[index], values[index]) : std::pair<std::uint64_t, std::uint64_t>{0u, 0u};
                const bool resolvedEmpty = cleanSnapshot && index < infos.size() && !infos[index].Pointer() && index < values.size() && values[index].dwordCount >= 4u && (address == 0u || bytes == 0u);
                if (!resolvedEmpty && (address == 0u || bytes == 0u)) {
                    const bool accessedRead = index >= trackedCount || ((readMask >> index) & 1ull) != 0ull;
                    const bool accessedStore = index >= trackedCount || ((storedMask >> index) & 1ull) != 0ull;
                    if (accessedRead) unattributedRead = true;
                    if (accessedStore) unattributedStore = true;
                }
            }
        }
    }
    return {unattributedRead, unattributedStore, bindlessDescriptorRead};
}

inline DrawRecorder::UnattributedBdaAccess DrawRecorder::unnamedAccessOf(const Resolve::ResolvedDraw& draw, const RecordAhead::FoundPipeline& made) {
    auto& entry = unnamedAccesses[static_cast<std::size_t>((made.hash * 0x9e3779b97f4a7c15ull) >> 54u)];
    if (made.namesBuffers && entry.hash == made.hash && !entry.pipeline.owner_before(made.pipeline) && !made.pipeline.owner_before(entry.pipeline)) return entry.access;
    UnattributedBdaAccess all;
    for (const auto& stage : draw.stages) {
        const auto access = shaderUnattributedBdaAccess(stage);
        all.reads |= access.reads;
        all.stores |= access.stores;
        all.bindlessRead |= access.bindlessRead;
    }
    if (made.namesBuffers) entry = {made.pipeline, made.hash, all};
    return all;
}

inline bool DrawRecorder::shaderHasUnattributedBdaAccess(const Resolve::ResolvedStage& stage) {
    const auto access = shaderUnattributedBdaAccess(stage);
    return access.reads || access.stores || access.bindlessRead;
}

inline bool DrawRecorder::shaderHasUnattributedDataBdaAccess(const Resolve::ResolvedStage& stage) {
    const auto access = shaderUnattributedBdaAccess(stage);
    return access.reads || access.stores;
}

inline void DrawRecorder::consumeCombinedReads(std::span<const std::pair<std::uint64_t, std::uint64_t>> decodeReads, std::span<const Resolve::ResolvedStage> stages, std::uint64_t submission, bool splitTimers) {
    auto hMark = splitTimers ? TickClock::now() : TickClock::time_point{};
    if (!decodeReads.empty()) {
        const auto unmapped = ResidencyService::Get().UnmappedPagesIn(decodeReads);
        if (!unmapped.empty()) RouteMemory::ServeFaultPages(unmapped);
    }
    if (splitTimers) {
        totals.hotSplit[0] += elapsed(hMark);
        hMark = TickClock::now();
    }
    collectLargeReads(decodeReads, stages, largeKnownReadsScratch);
    if (largeKnownReadsScratch.empty()) return;
    DrawChain::SortReads(largeKnownReadsScratch, decodeReads.size());
    auto& core = MemoryCore::Get();
    const auto& pages = core.Pages();
    const auto quietBefore = totals.quietDecodeReads;
    const auto lockedBefore = totals.lockedDecodeReads;
    const auto busyFloor = core.BusyCheckFloor();
    bool skippedBusy = false;
    pages.DirtyRangesIn(largeKnownReadsScratch, true, dirtyDecodeReadsScratch, totals.quietDecodeReads, totals.lockedDecodeReads, busyFloor, &skippedBusy);
    bool filteredInScan = busyFloor != 0u;
    if (skippedBusy && core.BusyCheckFloor() != busyFloor) {
        totals.quietDecodeReads = quietBefore;
        totals.lockedDecodeReads = lockedBefore;
        pages.DirtyRangesIn(largeKnownReadsScratch, true, dirtyDecodeReadsScratch, totals.quietDecodeReads, totals.lockedDecodeReads, 0u, nullptr);
        filteredInScan = false;
    }
    if (splitTimers) totals.hotSplit[1] += elapsed(hMark);
    if (!dirtyDecodeReadsScratch.empty()) {
        if (splitTimers) hMark = TickClock::now();
        consumeDirtyReads(dirtyDecodeReadsScratch, submission, filteredInScan);
        if (splitTimers) totals.hotSplit[2] += elapsed(hMark);
    }
}

}

}
