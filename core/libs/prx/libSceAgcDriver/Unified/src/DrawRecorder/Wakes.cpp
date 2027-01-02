#include "prx/libSceAgcDriver/Unified/src/DrawRecorder/Recorder.hpp"

namespace AgcDriver::Unified::Record {

namespace {

inline bool DrawRecorder::readsUnknownAddresses(const Resolve::ResolvedDraw& operation) {
    return Sleepers::ReadsThroughAddresses(operation) && std::ranges::any_of(operation.stages, [this](const Resolve::ResolvedStage& stage) { return shaderHasUnattributedBdaAccess(stage); });
}

inline void DrawRecorder::wakePointed(PageTable& pages, const Resolve::ResolvedDraw& operation) {
    sleeperSearch.Begin(operation);
    sleeperSearch.InWords(pages);
    auto budget = Sleepers::MostScannedBytes;
    const auto submission = operation.operation.submission;
    const auto stamp = Events::Shared().SettledSerial();
    const auto generation = pages.SleepGeneration();
    for (const auto& [address, size] : operation.decodeReads) {
        if (address == 0u || size == 0u || budget == 0u) continue;
        const auto bytes = std::min(size, budget);
        auto& memo = sleepScans[static_cast<std::size_t>(((address * 11400714819323198485ull) ^ (bytes * 14029467366897019727ull)) >> 52u) & (sleepScans.size() - 1u)];
        if (memo.address == address && memo.bytes == bytes && memo.generation == generation && (memo.submission == submission || memo.stamp == stamp || !Events::Shared().ChangedSince(address, bytes, memo.stamp))) {
            memo.submission = submission;
            memo.stamp = stamp;
            continue;
        }
        if (!rangeReadableCached(address, bytes) || !pages.NoGpuOwnedIn(address, bytes)) continue;
        budget -= bytes;
        const auto before = sleeperSearch.Halves().size();
        sleeperSearch.In(pages, std::span(reinterpret_cast<const std::byte*>(address), static_cast<std::size_t>(bytes)));
        if (sleeperSearch.Halves().size() == before) memo = {address, bytes, stamp, generation, submission};
    }
    for (const auto base : sleeperSearch.Halves()) {
        pages.KeepAwake(base);
        sleepingSpans.emplace_back(base, HalfRegionBytes);
    }
}

inline bool DrawRecorder::copiedIfChanged(const Resolve::ResolvedDraw& operation, const GuestUse& use) {
    if (use.write) return false;
    std::size_t copies = 0;
    if (use.size <= DrawInputs::KnownCopyLimitBytes) {
        for (const auto& stage : operation.stages) {
            copies += static_cast<std::size_t>(std::ranges::count_if(stage.knownBuffers, [&](const auto& known) { return known.address == use.address && known.bytes == use.size && !known.written; }));
        }
    }
    const bool decodes = std::ranges::any_of(operation.layout.bindings, [](const auto& binding) { return binding.source == Bindings::Source::PageTable; });
    if (!decodes) copies += static_cast<std::size_t>(std::ranges::count(operation.decodeReads, std::pair{use.address, use.size}));
    if (copies == 0u) return false;
    const auto same = [&](const GuestUse& other) { return other.address == use.address && other.size == use.size; };
    if (static_cast<std::size_t>(std::ranges::count_if(operation.uses, same)) > copies) return false;
    const auto& pages = MemoryCore::Get().Pages();
    return pages.NoGpuOwnedIn(use.address, use.size) && !pages.GpuWrittenIn(use.address, use.size);
}

inline bool DrawRecorder::pointedFromLeft(const PageTable& pages, const Resolve::ResolvedDraw& operation) {
    const auto left = operation.awake.Left();
    if (left.empty()) return false;
    sleeperSearch.Begin(operation);
    for (const auto& [address, size] : left) {
        if (rangeReadableCached(address, size) && pages.NoGpuOwnedIn(address, size)) sleeperSearch.In(pages, std::span(reinterpret_cast<const std::byte*>(address), static_cast<std::size_t>(size)));
    }
    return !sleeperSearch.Halves().empty();
}

inline bool DrawRecorder::wakeFor(const Resolve::ResolvedDraw& operation) {
    auto& pages = MemoryCore::Get().Pages();
    if (!pages.AnyUnseen()) return false;
    if (operation.awake.HoldsAt(pages.SleepChanges()) && !pointedFromLeft(pages, operation)) {
        ++chainCounts.knownAwake;
        return false;
    }
    ++chainCounts.lookedForSleepers;
    if (operation.sleepersAsked != nullptr) operation.sleepersAsked->store(true, std::memory_order_relaxed);
    sleepingSpans.clear();
    for (const auto& use : operation.uses) {
        if (use.size != 0u && pages.SleepingIn(use.address, use.size) && !copiedIfChanged(operation, use)) sleepingSpans.emplace_back(use.address, use.size);
    }
    if (readsUnknownAddresses(operation)) wakePointed(pages, operation);
    if (sleepingSpans.empty()) return false;
    static_cast<void>(RouteMemory::ConsumeIn(sleepingSpans));
    return true;
}

}

}
