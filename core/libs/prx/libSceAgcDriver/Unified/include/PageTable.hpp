#ifndef CORE_LIBS_PRX_LIBSCEAGCDRIVER_UNIFIED_INCLUDE_PAGETABLE_HPP
#define CORE_LIBS_PRX_LIBSCEAGCDRIVER_UNIFIED_INCLUDE_PAGETABLE_HPP

#include <array>
#include <atomic>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <span>
#include <unordered_map>
#include <utility>
#include <vector>
#include "prx/libSceAgcDriver/Unified/include/FastLock.hpp"

namespace AgcDriver::Unified {

inline constexpr std::uint64_t PageBytes = 0x1000;
inline constexpr std::uint64_t RegionBytes = 0x400000;
inline constexpr std::size_t RegionPages = RegionBytes / PageBytes;

enum class PageState : std::uint8_t { Untracked, CpuClean, CpuDirty, GpuOwned, Reserved, Arming };

enum class Protection : std::uint8_t { ReadWrite, ReadOnly, NoAccess };

struct ProtectionChange {
    std::uint64_t address = 0;
    std::uint64_t size = 0;
    Protection protection = Protection::ReadWrite;

    bool operator==(const ProtectionChange&) const = default;
};

struct DirtyRange {
    std::uint64_t address = 0;
    std::uint64_t size = 0;

    bool operator==(const DirtyRange&) const = default;
};

[[nodiscard]] inline std::size_t SamePageRuns(std::span<const DirtyRange> ranges) {
    if (ranges.empty() || ranges[0].size == 0u) return ranges.empty() ? 0u : 1u;
    const auto page = ranges[0].address / PageBytes;
    auto end = ranges[0].address + ranges[0].size;
    if ((end - 1u) / PageBytes != page) return 1u;
    std::size_t count = 1;
    for (; count < ranges.size(); ++count) {
        const auto& next = ranges[count];
        if (next.size == 0u || next.address < end || (next.address + next.size - 1u) / PageBytes != page) break;
        end = next.address + next.size;
    }
    return count;
}

struct PageTableCounts {
    std::uint64_t writeFaults = 0;
    std::uint64_t gpuFaults = 0;
    std::uint64_t consumes = 0;
    std::uint64_t consumedPages = 0;
    std::uint64_t rangedConsumes = 0;
    std::uint64_t rangedPages = 0;
    std::uint64_t keptBusy = 0;
    std::uint64_t rangedBusy = 0;
    std::uint64_t rearmed = 0;
    std::uint64_t unchangedBusy = 0;
    std::uint64_t busyLeftForFrame = 0;
    std::uint64_t gpuOwnedPages = 0;
    std::uint64_t gpuWrittenPages = 0;
    std::uint64_t adjacentFaults = 0;
    std::uint64_t chunkFirstFaults = 0;
    std::uint64_t grownFaults = 0;
    std::uint64_t grownPages = 0;
    std::uint64_t wholeFaults = 0;
    std::uint64_t unprovenUnchanged = 0;
    std::uint64_t unprovenChanged = 0;
    std::uint64_t sameFrameWrites = 0;
    std::array<std::uint64_t, 9> writesByHistory{};
};

struct UnprovenPage {
    std::uint64_t page = 0;
    std::uint64_t hash = 0;
};

inline constexpr std::uint64_t StreamRegionBytes = 0x200000;

enum class StreamReason : std::uint8_t { Promoted, GpuWrite, GpuOwned, DriverStore, Unmapped, MirrorRead, ComputedAddress, BufferRead, CopyRefused, TableRead, MirrorArguments, MirrorCopy, LargeCopy, Idle, Count };

struct StreamEvent {
    std::uint64_t region = 0;
    StreamReason reason = StreamReason::Promoted;
    std::uint64_t program = 0;
    bool stream = true;
};

struct StreamCensusCounts {
    std::uint64_t candidatesCreated = 0;
    std::uint64_t candidatesRecreated = 0;
    std::uint64_t promoted = 0;
    std::uint64_t droppedStale = 0;
    std::uint64_t droppedShort = 0;
    std::array<std::uint64_t, static_cast<std::size_t>(StreamReason::Count)> blockedByReason{};
    std::uint64_t windowBytes = 0;
};

std::uint64_t& StreamProgram();

struct GpuTake {
    std::vector<ProtectionChange> changes;
    std::vector<DirtyRange> owned;
    std::vector<DirtyRange> dirty;
    std::vector<DirtyRange> open;
};

struct TakeNotice {
    void* context = nullptr;
    void (*takes)(void* context, std::span<const std::uint64_t> pages) = nullptr;
};

class PageTable {
public:
    static constexpr std::uint32_t MaxGapPages = 3;
    static constexpr std::uint8_t BusyAfterWrites = 3;
    static constexpr std::uint32_t BusyConsumes = 256;
    static constexpr std::uint32_t QuietEpochs = 2;
    static constexpr std::uint32_t HistoryFrames = 8;

    std::vector<ProtectionChange> Register(std::uint64_t address, std::uint64_t size);
    void Reserve(std::uint64_t address, std::uint64_t size);
    std::vector<ProtectionChange> MakeResident(std::uint64_t address, std::uint64_t size);
    [[nodiscard]] bool NeedsReserve(std::uint64_t address, std::uint64_t size) const;
    [[nodiscard]] bool HasReserved(std::uint64_t address, std::uint64_t size) const;
    std::vector<ProtectionChange> Unregister(std::uint64_t address, std::uint64_t size);
    [[nodiscard]] bool OwnedBy(std::uint64_t address, std::uint64_t size) const;
    [[nodiscard]] std::vector<std::uint64_t> BusyPages() const;
    [[nodiscard]] bool BusyHashDue() const;
    bool HandleWrite(std::uint64_t address, std::vector<ProtectionChange>& changes);
    using WriteCheck = std::function<bool(std::uint64_t page, bool proven)>;
    struct ConsumeCallbacks {
        void* context = nullptr;
        bool (*written)(void* context, std::uint64_t page, bool proven, std::size_t pageIndex) = nullptr;
        void (*prepare)(void* context, std::span<const std::uint64_t> pages, std::span<const std::uint8_t> checkMask) = nullptr;
        std::uint64_t skipBusyEpoch = 0u;
        std::uint64_t busyFloor = 0u;
        bool* lastUnreadable = nullptr;
        std::vector<std::uint64_t>* unchanged = nullptr;
        void (*onLoopBegin)(void* context) = nullptr;
        void (*onLoopEnd)(void* context) = nullptr;
    };
    std::vector<DirtyRange> ConsumeDirty(std::vector<ProtectionChange>& changes, const WriteCheck& written = {}, const TakeNotice& notice = {});
    std::vector<DirtyRange> ConsumeDirtyIn(std::span<const std::pair<std::uint64_t, std::uint64_t>> spans, std::vector<ProtectionChange>& changes, const WriteCheck& written = {}, const std::function<void(std::span<const std::uint64_t>, std::span<const std::uint8_t>)>& prepare = {}, std::size_t* pageCursor = nullptr);
    std::vector<DirtyRange> ConsumeDirtyIn(std::span<const std::pair<std::uint64_t, std::uint64_t>> spans, std::vector<ProtectionChange>& changes, const ConsumeCallbacks& callbacks);
    void AdvanceFrame();
    std::vector<ProtectionChange> MarkGpuOwned(std::uint64_t address, std::uint64_t size);
    void MarkUnchangedOpen(std::uint64_t page);
    bool ClearUnchangedOpen(std::uint64_t address, std::uint64_t size);
    [[nodiscard]] bool UnchangedOpenIn(std::uint64_t address, std::uint64_t size) const;
    [[nodiscard]] bool TryOwnPlanes(std::span<const DirtyRange> planes, const std::function<bool(std::span<const ProtectionChange>)>& arm);
    GpuTake TakeForGpu(std::uint64_t address, std::uint64_t size, bool takeDirty = true);
    std::vector<ProtectionChange> MarkDeviceWritten(std::uint64_t address, std::uint64_t size, std::vector<std::uint64_t>* settledDirty = nullptr);
    std::vector<DirtyRange> GpuOwnedIn(std::uint64_t address, std::uint64_t size) const;
    [[nodiscard]] bool NoGpuOwnedIn(std::uint64_t address, std::uint64_t bytes) const;
    [[nodiscard]] bool CpuDirtyTrackedIn(std::uint64_t address, std::uint64_t bytes) const;
    [[nodiscard]] bool CleanIn(std::uint64_t address, std::uint64_t size) const;
    void NoteGpuWritten(std::uint64_t address, std::uint64_t size);
    [[nodiscard]] bool GpuWrittenIn(std::uint64_t address, std::uint64_t size) const;
    [[nodiscard]] std::uint64_t GpuWrittenEpoch() const { return gpuWrittenEpoch.load(std::memory_order_acquire); }
    std::vector<ProtectionChange> Reclaim(std::uint64_t address, std::uint64_t size, bool forWrite);
    [[nodiscard]] PageState StateOf(std::uint64_t address) const;
    [[nodiscard]] bool Covers(std::uint64_t address, std::uint64_t size) const;
    using WrittenRun = void (*)(void* context, std::uintptr_t begin, std::uintptr_t end);
    void Collect(std::uint64_t address, std::uint64_t size, WrittenRun written, void* context, const WriteCheck& changed = {});
    [[nodiscard]] bool RegionDirty(std::uint64_t address) const;
    [[nodiscard]] bool QuietIn(std::uint64_t address, std::uint64_t bytes) const;
    void DirtyRangesIn(std::span<const std::pair<std::uint64_t, std::uint64_t>> ranges, bool quietFirst, std::vector<std::pair<std::uint64_t, std::uint64_t>>& dirty, std::uint64_t& quietCount, std::uint64_t& lockedCount, std::uint64_t busyFloor = 0u, bool* skippedBusy = nullptr) const;
    [[nodiscard]] bool GpuOwnedQuiet(std::uint64_t address, std::uint64_t bytes) const;
    [[nodiscard]] bool NoDirtyIn(std::span<const std::pair<std::uint64_t, std::uint64_t>> spans, std::uint64_t pageLimit) const;
    [[nodiscard]] bool AlreadyCheckedIn(std::span<const std::pair<std::uint64_t, std::uint64_t>> spans, std::uint64_t busyFloor, std::uint64_t pageLimit = 262144u) const;
    [[nodiscard]] bool NoFaultsIn(std::uint64_t address, std::uint64_t size, std::uint64_t pageLimit = 32768u) const;
    [[nodiscard]] bool NoFreshDirtyIn(std::uint64_t address, std::uint64_t size, std::uint64_t pageLimit = 262144u, bool includeWatched = true) const;
    [[nodiscard]] bool HasBusyIn(std::uint64_t address, std::uint64_t size) const;
    [[nodiscard]] bool HasBusyCheckedIn(std::uint64_t address, std::uint64_t size) const;
    [[nodiscard]] std::uint64_t DirtyMutationEpoch() const noexcept { return dirtyMutationEpoch.load(std::memory_order_acquire); }
    void MarkWatched(std::uint64_t address, std::uint64_t size, std::uint64_t frame);
    void ClearWatched(std::uint64_t address, std::uint64_t size);
    void NoteWatchedWrite(std::uint64_t page, std::uint64_t frame);
    [[nodiscard]] bool AnyWatched() const { return totalWatchedPages.load(std::memory_order_acquire) != 0u; }
    [[nodiscard]] bool HasWatchedIn(std::uint64_t address, std::uint64_t size) const;
    [[nodiscard]] std::vector<DirtyRange> WatchedRuns() const;
    [[nodiscard]] std::vector<DirtyRange> WatchedRunsIn(std::span<const std::pair<std::uint64_t, std::uint64_t>> spans) const;
    std::vector<ProtectionChange> DemoteIdleWatched(std::uint64_t frame, std::uint64_t idleFrames);
    [[nodiscard]] std::size_t DirtyPages() const;
    [[nodiscard]] bool HasOpeningFaults() const { return openingFaults.load(std::memory_order_acquire) != 0u; }
    [[nodiscard]] bool HasPendingFaults() const { return pendingFaults.load(std::memory_order_acquire) != 0u || openingFaults.load(std::memory_order_acquire) != 0u; }
    [[nodiscard]] PageTableCounts Counts() const;
    [[nodiscard]] bool BeginWriteFault(std::uint64_t address);
    void EndWriteFault(std::uint64_t address, bool opened = true);
    [[nodiscard]] bool OpeningForWrite(std::uint64_t address) const;
    [[nodiscard]] bool WaitOpening(std::uint64_t address) const;
    using Hasher = bool (*)(std::uint64_t page, std::uint64_t& hash);
    void SetHasher(Hasher next) { hasher = next; }
    void SetWindowed(bool next) { windowed = next; }
    [[nodiscard]] std::vector<DirtyRange> GrowWriteFault(std::uint64_t address);
    void StoreHash(std::uint64_t page, std::uint64_t hash);
    void EndGrow(std::span<const DirtyRange> runs);
    void OpenWhole(std::uint64_t address, std::uint64_t size);
    void ClearWhole(std::uint64_t address, std::uint64_t size);
    void ClearBusyChecked(std::uint64_t address, std::uint64_t size);
    void ClearAllBusyChecked();
    [[nodiscard]] std::vector<UnprovenPage> TakeRearmedUnproven();
    static constexpr std::size_t GrowChunkPages = 16;
    static constexpr std::size_t WholeLimitPages = 64;
    static constexpr std::size_t StreamPages = StreamRegionBytes / PageBytes;
    static constexpr std::uint32_t StreamWrites = 6;
    static constexpr std::uint32_t StreamIdleFrames = 32;
    static constexpr std::uint64_t StreamIdleMinBytes = 4u * 1024u * 1024u;
    void SetStreamMemory(bool next, bool promote = true) {
        streams = next;
        streamPromote = promote;
    }
    void SetStreamFinalRefusal(bool enabled) { streamFinalRefusal = enabled; }
    void SetStreamIdleDemote(bool enabled) { streamIdleDemote = enabled; }
    [[nodiscard]] std::pair<std::uint64_t, std::uint64_t> StreamWindow() const { return {streamLow.load(std::memory_order_relaxed), streamHigh.load(std::memory_order_relaxed)}; }
    [[nodiscard]] StreamCensusCounts StreamCounts() const;
    [[nodiscard]] bool StreamsPromote() const { return streams && streamPromote; }
    [[nodiscard]] bool StreamsOn() const { return streams; }
    [[nodiscard]] bool AnyStream() const { return streamHalves.load(std::memory_order_acquire) != 0u; }
    [[nodiscard]] bool AnyStreamOrCandidate() const { return streamHalves.load(std::memory_order_acquire) != 0u || candidateHalves.load(std::memory_order_acquire) != 0u; }
    [[nodiscard]] bool StreamIn(std::uint64_t address, std::uint64_t bytes) const;
    [[nodiscard]] bool StreamOrCandidateAt(std::uint64_t address) const;
    [[nodiscard]] bool StreamOrCandidateIn(std::uint64_t address, std::uint64_t bytes) const;
    std::vector<ProtectionChange> PromoteStream();
    void DemoteStream(std::uint64_t address, std::uint64_t bytes, StreamReason reason);
    [[nodiscard]] bool StreamDemotedPending() const { return demotedPending.load(std::memory_order_acquire); }
    [[nodiscard]] std::vector<DirtyRange> TakeStreamDemoted();
    [[nodiscard]] std::vector<StreamEvent> TakeStreamEvents();
    [[nodiscard]] std::vector<DirtyRange> StreamRegions() const;
    void NoteStreamCopy(std::uint64_t address, std::uint64_t bytes);
    [[nodiscard]] std::vector<std::pair<std::uint64_t, std::uint64_t>> TakeStreamCopied();
    [[nodiscard]] std::uint64_t StreamBlockedCandidates() const { return blockedCandidates.load(std::memory_order_relaxed); }
    [[nodiscard]] std::uint64_t StreamGeneration() const { return streamGeneration.load(std::memory_order_acquire); }

private:
    static constexpr std::size_t LeafBits = 13;
    static constexpr std::size_t LeafRegions = std::size_t{1} << LeafBits;
    static constexpr std::size_t LeafCount = std::size_t{1} << 13;

    struct Region {
        std::uint64_t regionIndex = 0;
        std::atomic<std::uint32_t> openingPages{0};
        std::atomic<std::uint32_t> faultedPages{0};
        std::atomic<std::uint32_t> dirtyPages{0};
        std::atomic<std::uint32_t> watchedPages{0};
        std::array<std::atomic<PageState>, RegionPages> states{};
        std::array<std::atomic<std::uint64_t>, RegionPages / 64> faulted{};
        std::array<std::atomic<std::uint64_t>, RegionPages / 64> opening{};
        std::array<std::atomic<std::uint64_t>, RegionPages / 64> failedOpen{};
        std::atomic<bool> hasFaults{false};
        std::array<std::atomic<std::uint64_t>, RegionPages / 64> unproven{};
        std::array<std::atomic<std::uint64_t>, RegionPages / 64> whole{};
        std::array<std::atomic<std::uint64_t>, RegionPages / 64> hashed{};
        std::array<std::uint64_t, RegionPages> openHash{};
        std::array<std::uint8_t, RegionPages> streak{};
        std::array<std::uint8_t, RegionPages> history{};
        std::array<std::uint8_t, RegionPages> sameFrameCount{};
        std::array<std::uint32_t, RegionPages> busyUntil{};
        std::array<std::uint32_t, RegionPages> lastConsume{};
        std::array<std::atomic<std::uint64_t>, RegionPages / 64> listed{};
        std::array<std::atomic<std::uint64_t>, RegionPages / 64> busy{};
        std::atomic<std::uint64_t> busyCheckedEpoch{0};
        std::array<std::atomic<std::uint64_t>, RegionPages / 64> busyChecked{};
        std::array<std::uint64_t, RegionPages / 64> busyChangedInEpoch{};
        std::array<std::atomic<std::uint64_t>, RegionPages / 64> watched{};
        std::array<std::atomic<std::uint64_t>, RegionPages / 64> unchangedOpen{};
        std::array<std::uint64_t, RegionPages> watchedLastWrite{};
        std::array<std::uint64_t, RegionPages / 64> unreported{};
        std::array<std::uint64_t, RegionPages / 64> written{};
        std::array<std::uint64_t, RegionPages / 64> device{};
        std::array<std::atomic<std::uint64_t>, RegionPages / 64> gpuWritten{};
        std::uint32_t trackedPages = 0;
        std::uint32_t writablePages = 0;
        std::atomic<std::uint32_t> untrackedPages{RegionPages};
        std::atomic<std::uint32_t> reservedPages{0};
        std::uint32_t unreportedPages = 0;
        std::atomic<std::uint32_t> gpuWrittenPages{0};
        std::atomic<std::uint32_t> gpuOwnedPages{0};
        std::atomic<std::uint8_t> stream{0};
        std::atomic<std::uint8_t> candidate{0};
        std::uint8_t blocked = 0;
        std::uint8_t seenCandidate = 0;
        std::array<std::uint8_t, 2> streamHistory{};
        std::array<std::uint8_t, 2> droppedCount{};
        std::array<std::uint32_t, 2> streamFrame{};
        std::array<std::uint32_t, 2> streamLastCopyFrame{};
        std::array<std::atomic<std::uint64_t>, 2> streamIdleBytes{};
        std::array<std::atomic<std::uint64_t>, 2> streamCopied{};
    };

    friend struct PageTableScanTest;

    struct DirtyScan {
        enum class Mode { All, Fresh, Faults };

        DirtyScan(const Region& source, Mode mode, bool includeWatched = true, bool checkFaults = false);
        [[nodiscard]] bool any(std::size_t slot, std::size_t stop) const;

        const Region& region;
        bool opening;
        bool faulted;
        bool listed;
        bool watched;
        bool maskBusy;
    };

    struct Leaf {
        std::array<std::atomic<Region*>, LeafRegions> regions{};
        std::array<std::atomic<std::uint64_t>, LeafRegions / 64> present{};
        std::array<std::atomic<std::uint64_t>, LeafRegions / 64> dirty{};
    };

    void markRegionDirty(std::uint64_t regionIndex) noexcept {
        if (regionIndex >= LeafCount * LeafRegions) return;
        auto* leaf = leaves[regionIndex >> LeafBits].load(std::memory_order_acquire);
        if (leaf == nullptr) return;
        const auto regInLeaf = regionIndex & (LeafRegions - 1u);
        const auto bit = std::uint64_t{1} << (regInLeaf % 64u);
        auto& word = leaf->dirty[regInLeaf / 64u];
        if ((word.load(std::memory_order_seq_cst) & bit) == 0u) word.fetch_or(bit, std::memory_order_seq_cst);
    }

    void maybeClearRegionDirtyLocked(const Region& region) noexcept {
        if (region.regionIndex >= LeafCount * LeafRegions) return;
        if (region.dirtyPages.load(std::memory_order_relaxed) != 0u ||
            region.watchedPages.load(std::memory_order_relaxed) != 0u ||
            region.faultedPages.load(std::memory_order_acquire) != 0u ||
            region.openingPages.load(std::memory_order_acquire) != 0u) return;
        auto* leaf = leaves[region.regionIndex >> LeafBits].load(std::memory_order_acquire);
        if (leaf == nullptr) return;
        const auto regInLeaf = region.regionIndex & (LeafRegions - 1u);
        const auto bit = std::uint64_t{1} << (regInLeaf % 64u);
        auto& word = leaf->dirty[regInLeaf / 64u];
        if ((word.load(std::memory_order_relaxed) & bit) == 0u) return;
        const auto seq = regionDirtyClearSeq.load(std::memory_order_relaxed);
        regionDirtyClearSeq.store(seq + 1u, std::memory_order_seq_cst);
        word.fetch_and(~bit, std::memory_order_seq_cst);
        if (region.openingPages.load(std::memory_order_seq_cst) != 0u ||
            region.faultedPages.load(std::memory_order_seq_cst) != 0u ||
            region.dirtyPages.load(std::memory_order_relaxed) != 0u ||
            region.watchedPages.load(std::memory_order_relaxed) != 0u) {
            word.fetch_or(bit, std::memory_order_seq_cst);
        }
        regionDirtyClearSeq.store(seq + 2u, std::memory_order_release);
    }

    Region* regionOf(std::uint64_t page, bool create);
    const Region* regionOf(std::uint64_t page) const;
    Region* tracked(std::uint64_t page) const;
    [[nodiscard]] bool cleanLocked(std::uint64_t address, std::uint64_t size) const;
    [[nodiscard]] bool needsConsumeLocked(std::uint64_t address, std::uint64_t size) const;
    [[nodiscard]] bool quietForConsume(std::uint64_t address, std::uint64_t bytes, bool checkFaults) const;
    PageState setState(std::uint64_t page, PageState next);
    void account(Region& region, std::size_t slot, PageState state, PageState next);
    void settle(Region& region, std::uint64_t page, bool listed);
    bool beginOpening(Region& region, std::size_t slot, bool requireHash);
    static void clearBusyChecked(Region& region, std::size_t slot) {
        const auto mask = ~(std::uint64_t{1} << (slot % 64u));
        region.busyChecked[slot / 64u].fetch_and(mask, std::memory_order_acq_rel);
        region.busyChangedInEpoch[slot / 64u] &= mask;
    }
    static void resetBusyChecked(Region& region, std::uint64_t epoch) {
        region.busyCheckedEpoch.store(0u, std::memory_order_release);
        std::atomic_thread_fence(std::memory_order_seq_cst);
        for (auto& word : region.busyChecked) word.store(0u, std::memory_order_relaxed);
        region.busyChangedInEpoch.fill(0u);
        region.busyCheckedEpoch.store(epoch, std::memory_order_release);
    }
    static void markBusyChecked(Region& region, std::size_t slot, std::uint64_t epoch, std::uint64_t floor) {
        if (region.busyCheckedEpoch.load(std::memory_order_relaxed) < floor) {
            resetBusyChecked(region, epoch);
        }
        const auto bit = std::uint64_t{1} << (slot % 64u);
        if ((region.busyChangedInEpoch[slot / 64u] & bit) == 0u) region.busyChecked[slot / 64u].fetch_or(bit, std::memory_order_release);
    }
    static void markBusyChanged(Region& region, std::size_t slot, std::uint64_t epoch, std::uint64_t floor) {
        if (region.busyCheckedEpoch.load(std::memory_order_relaxed) < floor) {
            resetBusyChecked(region, epoch);
        }
        const auto bit = std::uint64_t{1} << (slot % 64u);
        region.busyChecked[slot / 64u].fetch_and(~bit, std::memory_order_release);
        region.busyChangedInEpoch[slot / 64u] |= bit;
    }
    std::uint8_t noteWritten(Region& region, std::uint64_t page, std::uint32_t epoch);
    static void forget(Region& region, std::size_t slot);
    static bool streamPage(const Region& region, std::size_t slot) { return ((region.stream.load(std::memory_order_acquire) >> (slot / StreamPages)) & 1u) != 0u; }
    static bool unchangedOpenPage(const Region& region, std::size_t slot) { return ((region.unchangedOpen[slot / 64].load(std::memory_order_acquire) >> (slot % 64)) & 1u) != 0u; }
    void noteStreamWrite(Region& region, std::uint64_t page);
    void blockStream(std::uint64_t address, std::uint64_t bytes, StreamReason reason);
    void demoteHalf(Region& region, std::uint64_t base, std::size_t half, StreamReason reason);
    void recomputeStreamWindow();
    void drainFaults();
    void list(std::uint64_t page);
    void unlist(std::uint64_t page);
    void setBusy(Region& region, std::size_t slot, std::uint32_t until);
    static Protection protectionOf(PageState state);
    static void appendChange(std::vector<ProtectionChange>& changes, std::uint64_t page, Protection protection);

    template <typename Fn>
    void forEachTrackedRegion(std::uint64_t firstRegion, std::uint64_t endRegion, Fn&& fn) const {
        if (firstRegion >= endRegion) return;
        const auto firstLeaf = firstRegion >> LeafBits;
        const auto lastLeaf = (endRegion - 1u) >> LeafBits;
        const auto firstLeafWord = firstLeaf / 64u;
        const auto lastLeafWord = lastLeaf / 64u;
        for (auto leafWord = firstLeafWord; leafWord <= lastLeafWord; ++leafWord) {
            auto leafBits = leafPresent[leafWord].load(std::memory_order_acquire);
            if (leafWord == firstLeafWord) leafBits &= ~std::uint64_t{0} << (firstLeaf % 64u);
            if (leafWord == lastLeafWord) leafBits &= ~std::uint64_t{0} >> (63u - (lastLeaf % 64u));
            while (leafBits != 0u) {
                const auto leafIndex = leafWord * 64u + static_cast<std::size_t>(std::countr_zero(leafBits));
                leafBits &= leafBits - 1u;
                const auto* leaf = leaves[leafIndex].load(std::memory_order_acquire);
                if (leaf == nullptr) continue;
                const auto regStart = leafIndex == firstLeaf ? (firstRegion & (LeafRegions - 1u)) : 0u;
                const auto regLast = leafIndex == lastLeaf ? ((endRegion - 1u) & (LeafRegions - 1u)) : (LeafRegions - 1u);
                const auto firstRegWord = regStart / 64u;
                const auto lastRegWord = regLast / 64u;
                for (auto regWord = firstRegWord; regWord <= lastRegWord; ++regWord) {
                    auto regBits = leaf->present[regWord].load(std::memory_order_acquire);
                    if (regWord == firstRegWord) regBits &= ~std::uint64_t{0} << (regStart % 64u);
                    if (regWord == lastRegWord) regBits &= ~std::uint64_t{0} >> (63u - (regLast % 64u));
                    while (regBits != 0u) {
                        const auto regInLeaf = regWord * 64u + static_cast<std::size_t>(std::countr_zero(regBits));
                        regBits &= regBits - 1u;
                        const auto* region = leaf->regions[regInLeaf].load(std::memory_order_acquire);
                        if (region != nullptr) fn((static_cast<std::uint64_t>(leafIndex) << LeafBits) | regInLeaf, *region);
                    }
                }
            }
        }
    }

    template <typename Fn>
    bool forEachDirtyRegion(std::uint64_t firstRegion, std::uint64_t endRegion, Fn&& fn) const {
        if (firstRegion >= endRegion) return false;
        const auto firstLeaf = firstRegion >> LeafBits;
        const auto lastLeaf = (endRegion - 1u) >> LeafBits;
        const auto firstLeafWord = firstLeaf / 64u;
        const auto lastLeafWord = lastLeaf / 64u;
        for (auto leafWord = firstLeafWord; leafWord <= lastLeafWord; ++leafWord) {
            auto leafBits = leafPresent[leafWord].load(std::memory_order_acquire);
            if (leafWord == firstLeafWord) leafBits &= ~std::uint64_t{0} << (firstLeaf % 64u);
            if (leafWord == lastLeafWord) leafBits &= ~std::uint64_t{0} >> (63u - (lastLeaf % 64u));
            while (leafBits != 0u) {
                const auto leafIndex = leafWord * 64u + static_cast<std::size_t>(std::countr_zero(leafBits));
                leafBits &= leafBits - 1u;
                const auto* leaf = leaves[leafIndex].load(std::memory_order_acquire);
                if (leaf == nullptr) continue;
                const auto regStart = leafIndex == firstLeaf ? (firstRegion & (LeafRegions - 1u)) : 0u;
                const auto regLast = leafIndex == lastLeaf ? ((endRegion - 1u) & (LeafRegions - 1u)) : (LeafRegions - 1u);
                const auto firstRegWord = regStart / 64u;
                const auto lastRegWord = regLast / 64u;
                for (auto regWord = firstRegWord; regWord <= lastRegWord; ++regWord) {
                    const auto seq1 = regionDirtyClearSeq.load(std::memory_order_acquire);
                    std::uint64_t regBits = 0u;
                    if ((seq1 & 1u) != 0u) {
                        regBits = leaf->present[regWord].load(std::memory_order_acquire);
                    } else {
                        regBits = leaf->dirty[regWord].load(std::memory_order_acquire);
                        std::atomic_thread_fence(std::memory_order_acquire);
                        if (regionDirtyClearSeq.load(std::memory_order_relaxed) != seq1) {
                            regBits = leaf->present[regWord].load(std::memory_order_acquire);
                        }
                    }
                    if (regWord == firstRegWord) regBits &= ~std::uint64_t{0} << (regStart % 64u);
                    if (regWord == lastRegWord) regBits &= ~std::uint64_t{0} >> (63u - (regLast % 64u));
                    while (regBits != 0u) {
                        const auto regInLeaf = regWord * 64u + static_cast<std::size_t>(std::countr_zero(regBits));
                        regBits &= regBits - 1u;
                        const auto* region = leaf->regions[regInLeaf].load(std::memory_order_acquire);
                        if (region != nullptr && fn((static_cast<std::uint64_t>(leafIndex) << LeafBits) | regInLeaf, *region)) return true;
                    }
                }
            }
        }
        return false;
    }

    mutable SrwMutex mutex;
    std::atomic<std::uint64_t> regionDirtyClearSeq{0};
    std::array<std::atomic<Leaf*>, LeafCount> leaves{};
    std::array<std::atomic<std::uint64_t>, LeafCount / 64> leafPresent{};
    std::vector<std::unique_ptr<Leaf>> ownedLeaves;
    std::vector<std::pair<std::uint64_t, std::unique_ptr<Region>>> regions;
    std::unordered_map<std::uint64_t, Region*> farRegions;
    std::atomic<std::uint64_t> pendingFaults{0};
    std::atomic<std::uint64_t> openingFaults{0};
    std::atomic<std::uint64_t> dirtyMutationEpoch{1};
    std::atomic<std::uint64_t> totalWatchedPages{0};
    mutable std::vector<std::uint64_t> watchedRegions;
    std::atomic<std::uint64_t> gpuOwnedCount{0};
    std::atomic<bool> anyGpuWritten{false};
    std::atomic<std::uint64_t> gpuWrittenEpoch{1};
    Hasher hasher = nullptr;
    std::atomic<std::uint64_t> grownFaults{0};
    std::atomic<std::uint64_t> grownPages{0};
    std::atomic<std::uint64_t> wholeFaults{0};
    std::vector<UnprovenPage> rearmedUnproven;
    std::vector<std::pair<std::uint64_t, std::uint64_t>> consumeSpansScratch;
    std::vector<std::uint64_t> consumePagesScratch;
    std::vector<Region*> consumeRegionsScratch;
    std::vector<std::uint16_t> consumeSlotsScratch;
    std::vector<std::uint8_t> consumeCheckScratch;
    std::atomic<std::uint64_t> adjacentFaults{0};
    std::atomic<std::uint64_t> chunkFirstFaults{0};
    std::vector<std::uint64_t> dirty;
    std::vector<std::uint64_t> parkedBusy;
    static bool parksBusy();
    std::uint32_t consumeEpoch = 0;
    std::uint32_t frameEpoch = 0;
    std::uint32_t busyHashedEpoch = 0;
    bool busyHashedOnce = false;
    bool framePaced = false;
    bool windowed = false;
    bool streams = false;
    bool streamPromote = true;
    bool streamFinalRefusal = true;
    bool streamIdleDemote = true;
    std::atomic<std::uint32_t> streamHalves{0};
    std::atomic<std::uint32_t> candidateHalves{0};
    std::atomic<std::uint64_t> streamLow{~std::uint64_t{0}};
    std::atomic<std::uint64_t> streamHigh{0};
    std::atomic<bool> demotedPending{false};
    std::atomic<std::uint64_t> blockedCandidates{0};
    std::atomic<std::uint64_t> streamGeneration{0};
    std::vector<std::uint64_t> streamCandidates;
    std::vector<std::uint64_t> activeStreamBases;
    std::vector<DirtyRange> streamDemoted;
    std::vector<StreamEvent> streamEvents;
    StreamCensusCounts streamCensus;
    PageTableCounts counts;
};

}

#endif
