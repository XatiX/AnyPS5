#include "prx/libSceAgcDriver/Unified/src/MemoryCore/Shared.hpp"

namespace AgcDriver::Unified {

bool MemoryCore::OpenCleanForImport(std::uint64_t address, std::uint64_t size) {
    if (size == 0) return false;
    MemoryCoreHold lock(mutex);
    std::vector<ProtectionChange> changes;
    const auto end = address + size;
    for (auto page = address & ~(PageBytes - 1); page < end; page += PageBytes) {
        if (pages.StateOf(page) != PageState::CpuClean) continue;
        static_cast<void>(pages.HandleWrite(page, changes));
    }
    if (changes.empty()) return false;
    if (anySharedPage()) {
        for (const auto& change : changes) {
            for (auto at = change.address; at < change.address + change.size; at += PageBytes) keepSharedPreImage(at);
        }
    }
    consumeEpoch.fetch_add(1, std::memory_order_release);
    writeFaultEpoch.fetch_add(1, std::memory_order_release);
    protector.Apply(changes);
    consumeEpoch.fetch_add(1, std::memory_order_release);
    writeFaultEpoch.fetch_add(1, std::memory_order_release);
    return true;
}

void MemoryCore::LandGpuWrite(std::uint64_t address, std::span<const std::byte> bytes, void* view, std::uint64_t serial) {
    if (bytes.empty()) return;
    Downgrades::WatchTouch("a GPU write landed from residency", address, bytes.size());
    auto* current = host.load(std::memory_order_acquire);
    const auto mappingBefore = current != nullptr ? current->CurrentMapping() : MemoryHost::Mapping{};
    const bool resolvedHere = view == nullptr;
    if (view == nullptr && current != nullptr) view = current->PatientView(address, bytes.size());
    if (view != nullptr && view != reinterpret_cast<void*>(address)) {
        const auto generation = GuestAllocations::GuestAllocationsGeneration_nid_postfix();
        MemoryCoreHold lock(mutex);
        if (resolvedHere && current != nullptr && current->CurrentMapping() != mappingBefore) return;
        landGpuWriteThrough(address, static_cast<std::byte*>(view), bytes, serial, generation);
        landedBytes.fetch_add(bytes.size(), std::memory_order_relaxed);
        return;
    }
    MemoryCoreHold lock(mutex);
    std::vector<ProtectionChange> open;
    std::vector<ProtectionChange> close;
    const auto end = address + bytes.size();
    for (auto page = address & ~(PageBytes - 1); page < end; page += PageBytes) {
        const auto state = pages.StateOf(page);
        if (state == PageState::Untracked || state == PageState::Reserved) continue;
        open.push_back({page, PageBytes, Protection::ReadWrite});
        if (state == PageState::CpuClean || state == PageState::GpuOwned) {
            close.push_back({page, PageBytes, state == PageState::CpuClean ? Protection::ReadOnly : Protection::NoAccess});
        }
    }
    protector.Apply(open);
    landingCount.fetch_add(1u, std::memory_order_relaxed);
    landing = true;
    std::atomic_signal_fence(std::memory_order_seq_cst);
    static_cast<void>(tryStoreGuest(address, bytes.data(), bytes.size()));
    std::atomic_signal_fence(std::memory_order_seq_cst);
    landing = false;
    landingCount.fetch_sub(1u, std::memory_order_relaxed);
    protector.Apply(close);
    landedBytes.fetch_add(bytes.size(), std::memory_order_relaxed);
}

void MemoryCore::CollectWrites(std::uint64_t address, std::uint64_t size, PageTable::WrittenRun written, void* context) {
    std::lock_guard lock(collectMutex);
#ifdef _WIN32
    if (pages.HasWatchedIn(address, size)) {
        std::vector<DirtyRange> watchedRuns;
        {
            MemoryCoreHold memLock(mutex);
            const std::array<std::pair<std::uint64_t, std::uint64_t>, 1> span{{{address, size}}};
            watchedRuns = pages.WatchedRunsIn(span);
        }
        static FastTls<std::vector<void*>> pageBufTls;
        auto& pageBuf = pageBufTls.Get();
        for (const auto& run : watchedRuns) {
            const auto maxPages = static_cast<std::size_t>(run.size / PageBytes);
            if (maxPages == 0u) continue;
            if (pageBuf.size() < maxPages) pageBuf.resize(maxPages);
            std::size_t count = maxPages;
            if (!GuestArena::GuestArenaCoreWatchPoll_nid_no_patch(run.address, run.size, pageBuf.data(), &count, false)) {
                written(context, static_cast<std::uintptr_t>(run.address), static_cast<std::uintptr_t>(run.address + run.size));
                continue;
            }
            if (count == 0u) continue;
            std::sort(pageBuf.begin(), pageBuf.begin() + static_cast<std::ptrdiff_t>(count));
            std::uint64_t runBegin = 0;
            std::uint64_t runEnd = 0;
            for (std::size_t index = 0; index < count; ++index) {
                const auto pageAddr = reinterpret_cast<std::uintptr_t>(pageBuf[index]) & ~(PageBytes - 1u);
                if (runEnd == 0u) {
                    runBegin = pageAddr;
                    runEnd = pageAddr + PageBytes;
                } else if (pageAddr == runEnd) {
                    runEnd += PageBytes;
                } else if (pageAddr > runEnd) {
                    written(context, static_cast<std::uintptr_t>(runBegin), static_cast<std::uintptr_t>(runEnd));
                    runBegin = pageAddr;
                    runEnd = pageAddr + PageBytes;
                }
            }
            if (runEnd > runBegin) written(context, static_cast<std::uintptr_t>(runBegin), static_cast<std::uintptr_t>(runEnd));
        }
    }
#endif
    pages.Collect(address, size, written, context, [this](std::uint64_t page, bool proven) {
        std::uint64_t hash = 0;
        if (!Protector::Readable(page * PageBytes) || !tryPageHash(page, hash)) {
            unreadableHashes.fetch_add(1, std::memory_order_relaxed);
            return proven;
        }
        auto [entry, inserted] = collectHashes.try_emplace(page, hash);
        if (proven || (!inserted && entry->second != hash)) {
            entry->second = hash;
            return true;
        }
        return false;
    });
}

std::vector<DirtyRange> MemoryCore::NoteDriverWrite(std::uint64_t address, std::uint64_t size, std::uint64_t storedAddress, std::uint64_t storedSize) {
    std::vector<DirtyRange> cpuBytes;
    if (size == 0) return cpuBytes;
    std::vector<std::uint64_t> settledDirty;
    std::vector<std::uint64_t> reopened;
    std::vector<std::pair<std::uint64_t, std::uint64_t>> notCpu;
    if (storedSize != 0) notCpu.emplace_back(storedAddress, storedAddress + storedSize);
    MemoryCoreHold lock(mutex);
    const CleaningScope cleaning(*this);
    std::vector<DirtyRange> watchedRanges;
    std::vector<ProtectionChange> fallbackRearm;
    if (pages.HasWatchedIn(address, size)) {
        const std::array<std::pair<std::uint64_t, std::uint64_t>, 1> span{{{address, size}}};
        pollWatchedRuns(pages.WatchedRunsIn(span), watchedRanges, fallbackRearm);
    }
    if (written.Any(address, size)) {
        for (const auto& range : written.In(address, size)) notCpu.emplace_back(range.begin, range.end);
        written.Discard(address, size);
        for (auto page = address & ~(PageBytes - 1); page < address + size; page += PageBytes) {
            if (pages.StateOf(page) != PageState::GpuOwned) continue;
            openWithPreImage(page);
            reopened.push_back(page / PageBytes);
        }
    }
    auto deviceChanges = pages.MarkDeviceWritten(address, size, &settledDirty);
    tryPromoteToWatch(deviceChanges);
    if (!fallbackRearm.empty()) {
        for (const auto& change : fallbackRearm) {
            const auto stop = change.address + change.size;
            for (auto page = change.address & ~(PageBytes - 1u); page < stop; page += PageBytes) {
                if (pages.StateOf(page) == PageState::CpuClean) deviceChanges.push_back({page, PageBytes, change.protection});
            }
        }
    }
    closePages(deviceChanges);
    driverPagesSettled.fetch_add((size + PageBytes - 1) / PageBytes, std::memory_order_relaxed);
    if (!watchedRanges.empty()) {
        for (const auto& range : watchedRanges) {
            const auto stop = range.address + range.size;
            for (auto page = range.address & ~(PageBytes - 1u); page < stop; page += PageBytes) {
                settledDirty.push_back(page / PageBytes);
            }
        }
        std::ranges::sort(settledDirty);
        settledDirty.erase(std::unique(settledDirty.begin(), settledDirty.end()), settledDirty.end());
    }
    if (settledDirty.empty()) return cpuBytes;
    std::vector<DirtyRange> settled;
    for (const auto page : settledDirty) {
        if (std::ranges::find(reopened, page) != reopened.end()) continue;
        driverDirtyPages.fetch_add(1, std::memory_order_relaxed);
        settled.push_back({page * PageBytes, PageBytes});
    }
    std::ranges::sort(notCpu);
    for (const auto& range : narrowShared(std::move(settled))) {
        auto cursor = range.address;
        const auto end = range.address + range.size;
        for (const auto& [from, to] : notCpu) {
            if (to <= cursor || from >= end) continue;
            if (from > cursor) cpuBytes.push_back({cursor, from - cursor});
            cursor = std::max(cursor, to);
            if (cursor >= end) break;
        }
        if (cursor < end) cpuBytes.push_back({cursor, end - cursor});
    }
    return cpuBytes;
}

MemoryCoreCounts MemoryCore::Counts() const {
    MemoryCoreCounts counts;
    counts.writesOpened = writesOpened.load(std::memory_order_relaxed);
    counts.hostWritesOpened = hostWritesOpened.load(std::memory_order_relaxed);
    counts.mirrorAheadUploads = mirrorAheadUploads.load(std::memory_order_relaxed);
    counts.hostWritesLanded = hostWritesLanded.load(std::memory_order_relaxed);
    counts.gpuOwnedFaults = gpuOwnedFaults.load(std::memory_order_relaxed);
    counts.foreignFaults = foreignFaults.load(std::memory_order_relaxed);
    counts.staleFaults = staleFaults.load(std::memory_order_relaxed);
    counts.faultCalls = faultCalls.load(std::memory_order_relaxed);
    counts.faultNanoseconds = faultNanoseconds.load(std::memory_order_relaxed);
    counts.faultLockNanoseconds = faultLockNanoseconds.load(std::memory_order_relaxed);
    counts.faultTableNanoseconds = faultTableNanoseconds.load(std::memory_order_relaxed);
    counts.faultProtectNanoseconds = faultProtectNanoseconds.load(std::memory_order_relaxed);
    counts.lockFreeWrites = lockFreeWrites.load(std::memory_order_relaxed);
    counts.aheadLandedPages = aheadLandedPages.load(std::memory_order_relaxed);
    counts.aheadReowned = aheadReowned.load(std::memory_order_relaxed);
    counts.quietRetakes = quietRetakes.load(std::memory_order_relaxed);
    counts.landedBytes = landedBytes.load(std::memory_order_relaxed);
    counts.driverPagesSettled = driverPagesSettled.load(std::memory_order_relaxed);
    counts.driverDirtyPages = driverDirtyPages.load(std::memory_order_relaxed);
    counts.rearmedChanged = rearmedChanged.load(std::memory_order_relaxed);
    counts.ownedPages = ownedPages.load(std::memory_order_relaxed);
    counts.openBytes = openBytes.load(std::memory_order_relaxed);
    counts.faultsParked = faultsParked.load(std::memory_order_relaxed);
    counts.faultsBypassed = faultsBypassed.load(std::memory_order_relaxed);
    counts.faultsResolved = faultsResolved.load(std::memory_order_relaxed);
    counts.faultsOpenedStale = faultsOpenedStale.load(std::memory_order_relaxed);
    counts.readAheadPages = readAheadPages.load(std::memory_order_relaxed);
    counts.ownedLandedBytes = ownedLandedBytes.load(std::memory_order_relaxed);
    counts.parkNanoseconds = parkNanoseconds.load(std::memory_order_relaxed);
    counts.resolveWaits = resolveWaits.load(std::memory_order_relaxed);
    counts.resolveWaitNanoseconds = resolveWaitNanoseconds.load(std::memory_order_relaxed);
    counts.resolveReadNanoseconds = resolveReadNanoseconds.load(std::memory_order_relaxed);
    counts.resolveReadPages = resolveReadPages.load(std::memory_order_relaxed);
    counts.diffLandedBytes = diffLandedBytes.load(std::memory_order_relaxed);
    counts.diffUnchangedBytes = diffUnchangedBytes.load(std::memory_order_relaxed);
    counts.flushes = flushes.load(std::memory_order_relaxed);
    counts.flushPendingBytes = flushPendingBytes.load(std::memory_order_relaxed);
    counts.hotLandedPages = hotLandedPages.load(std::memory_order_relaxed);
    counts.preImages = preImageCount.load(std::memory_order_relaxed);
    counts.unviewedBytes = unviewedBytes.load(std::memory_order_relaxed);
    counts.unreadableHashes = unreadableHashes.load(std::memory_order_relaxed);
    counts.gpuOnlyBytes = gpuOnlyBytes.load(std::memory_order_relaxed);
    counts.bypassLanded = bypassLanded.load(std::memory_order_relaxed);
    counts.smallReads = smallReads.load(std::memory_order_relaxed);
    counts.imageFaults = imageFaults.load(std::memory_order_relaxed);
    counts.imageWriteFaults = imageWriteFaults.load(std::memory_order_relaxed);
    counts.smallReadBytes = smallReadBytes.load(std::memory_order_relaxed);
    counts.pieceWrites = pieceWrites.load(std::memory_order_relaxed);
    counts.quietOwnedTakes = quietOwnedTakes.load(std::memory_order_relaxed);
    counts.openTakes = openTakeCount.load(std::memory_order_relaxed);
    counts.openTakesCompared = openTakesCompared.load(std::memory_order_relaxed);
    counts.openTakesDiffered = openTakesDiffered.load(std::memory_order_relaxed);
    counts.quietConsumes = quietConsumes.load(std::memory_order_relaxed);
    counts.ownedUnviewedBytes = ownedUnviewedBytes.load(std::memory_order_relaxed);
    counts.diffChainedBytes = diffChainedBytes.load(std::memory_order_relaxed);
    counts.diffForeignBytes = diffForeignBytes.load(std::memory_order_relaxed);
    counts.unchangedFaults = unchangedFaults.load(std::memory_order_relaxed);
    counts.unchangedOpenPromotions = unchangedOpenPromotions.load(std::memory_order_relaxed);
    counts.unchangedOpenRevocations = unchangedOpenRevocations.load(std::memory_order_relaxed);
    counts.unwrittenOwnedReads = unwrittenOwnedReads.load(std::memory_order_relaxed);
    return counts;
}

}
