#ifndef CORE_LIBS_PRX_LIBSCEAGCDRIVER_UNIFIED_INCLUDE_PAGETABLE_HPP
#define CORE_LIBS_PRX_LIBSCEAGCDRIVER_UNIFIED_INCLUDE_PAGETABLE_HPP

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <chrono>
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
    std::uint64_t consumes = 0;
    std::uint64_t keptBusy = 0;
    std::uint64_t rangedBusy = 0;
    std::uint64_t sharedKeptOpen = 0;
    std::uint64_t rearmed = 0;
    std::uint64_t unchangedBusy = 0;
    std::uint64_t busyLeftForFrame = 0;
    std::uint64_t notLeftAsked = 0;
    std::uint64_t notLeftNearPointers = 0;
    std::uint64_t fellAsleep = 0;
    std::uint64_t woken = 0;
    std::uint64_t leftAsleep = 0;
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

inline constexpr std::uint64_t HalfRegionBytes = 0x200000;

struct GpuTake {
    std::vector<ProtectionChange> changes;
    std::vector<DirtyRange> owned;
    std::vector<DirtyRange> dirty;
    std::vector<DirtyRange> open;
};

enum class EarlyCheck : std::uint8_t { Unknown, Same, Changed };

struct EarlyChecks {
    std::vector<std::uint64_t> pages;
    std::vector<EarlyCheck> results;

    [[nodiscard]] EarlyCheck Of(std::uint64_t page, std::size_t& at) const {
        while (at < pages.size() && pages[at] < page) ++at;
        return at < pages.size() && pages[at] == page ? results[at] : EarlyCheck::Unknown;
    }
};

struct ConsumeSlice {
    std::size_t most = 0;
    std::uint64_t walk = 0;
    bool more = false;
    const EarlyChecks* early = nullptr;
    std::size_t earlyAt = 0;
    std::uint64_t checkedEpoch = 0;
    bool* lastUnreadable = nullptr;
};

struct TakeNotice {
    void* context = nullptr;
    void (*takes)(void* context, std::span<const std::uint64_t> pages) = nullptr;
};

struct SleepRules {
    std::uint32_t restlessFrames = 2048;
    std::uint32_t wokenFrames = 128;
    std::uint32_t worthwhilePages = 0;
    int afterWrites = 3;
};

class SleepFilter {
public:
    void Mark(std::uint64_t address) {
        const auto raw = address >> Shift;
        for (auto cur = minBlock.load(std::memory_order_relaxed); raw < cur && !minBlock.compare_exchange_weak(cur, raw, std::memory_order_acq_rel, std::memory_order_relaxed);) {}
        for (auto cur = maxBlock.load(std::memory_order_relaxed); raw > cur && !maxBlock.compare_exchange_weak(cur, raw, std::memory_order_acq_rel, std::memory_order_relaxed);) {}
        const auto block = static_cast<std::size_t>(raw) & (Blocks - 1u);
        if (counts[block]++ == 0u) bits[block / 64u].fetch_or(std::uint64_t{1} << (block % 64u), std::memory_order_seq_cst);
    }
    void Unmark(std::uint64_t address) {
        const auto block = blockOf(address);
        if (--counts[block] == 0u) bits[block / 64u].fetch_and(~(std::uint64_t{1} << (block % 64u)), std::memory_order_seq_cst);
    }
    [[nodiscard]] std::pair<std::uint64_t, std::uint64_t> BlockBounds() const noexcept {
        return {minBlock.load(std::memory_order_acquire), maxBlock.load(std::memory_order_acquire)};
    }
    [[nodiscard]] bool MayHold(std::uint64_t address) const noexcept {
        const auto raw = address >> Shift;
        if (raw < minBlock.load(std::memory_order_acquire) || raw > maxBlock.load(std::memory_order_acquire)) return false;
        const auto block = static_cast<std::size_t>(raw) & (Blocks - 1u);
        return (bits[block / 64u].load(std::memory_order_acquire) >> (block % 64u) & 1u) != 0u;
    }
    [[nodiscard]] bool MayOverlap(std::uint64_t address, std::uint64_t size) const noexcept {
        const auto last = (address + size - 1u) >> Shift;
        auto at = address >> Shift;
        if (last - at >= Blocks) return true;
        while (at <= last) {
            const auto bit = at % 64u;
            const auto many = std::min<std::uint64_t>(64u - bit, last - at + 1u);
            const auto mask = (many == 64u ? ~std::uint64_t{0} : (std::uint64_t{1} << many) - 1u) << bit;
            if ((bits[at / 64u % (Blocks / 64u)].load(std::memory_order_acquire) & mask) != 0u) return true;
            at += many;
        }
        return false;
    }

private:
    static constexpr std::uint32_t Shift = 21;
    static constexpr std::size_t Blocks = 4096;

    [[nodiscard]] static std::size_t blockOf(std::uint64_t address) noexcept { return static_cast<std::size_t>(address >> Shift) & (Blocks - 1u); }

    std::atomic<std::uint64_t> minBlock{~std::uint64_t{0}};
    std::atomic<std::uint64_t> maxBlock{0};
    std::array<std::atomic<std::uint64_t>, Blocks / 64> bits{};
    std::array<std::uint32_t, Blocks> counts{};
};

class PageTable {
public:
    static constexpr std::uint32_t MaxGapPages = 3;
    static constexpr std::uint8_t BusyAfterWrites = 3;
    static constexpr std::uint32_t BusyConsumes = 256;
    static constexpr std::uint32_t QuietEpochs = 2;
    static constexpr std::uint32_t HistoryFrames = 8;
    static constexpr std::uint32_t UnreadFrames = 8;
    static constexpr std::uint32_t PoorSleepRounds = 16;
    static constexpr std::uint32_t RestFrames = 2048;
    static constexpr std::chrono::milliseconds OpeningPatience{100};

    std::vector<ProtectionChange> Register(std::uint64_t address, std::uint64_t size);
    void Reserve(std::uint64_t address, std::uint64_t size);
    std::vector<ProtectionChange> MakeResident(std::uint64_t address, std::uint64_t size);
    [[nodiscard]] bool NeedsReserve(std::uint64_t address, std::uint64_t size) const;
    [[nodiscard]] bool HasReserved(std::uint64_t address, std::uint64_t size) const;
    std::vector<ProtectionChange> Unregister(std::uint64_t address, std::uint64_t size);
    [[nodiscard]] bool OwnedBy(std::uint64_t address, std::uint64_t size) const;
    [[nodiscard]] std::vector<std::uint64_t> BusyPages(bool onlyRead = false) const;
    [[nodiscard]] bool BusyHashDue() const;
    void SetSleeping(bool enabled, SleepRules rules = {}) {
        sleeps = enabled;
        sleepRules = rules;
    }
    class WakesAhead {
    public:
        WakesAhead() noexcept;
        ~WakesAhead() noexcept;
        WakesAhead(const WakesAhead&) = delete;
        WakesAhead& operator=(const WakesAhead&) = delete;

    private:
        std::uint64_t before;
    };
    [[nodiscard]] bool AnySleeping() const noexcept { return sleepingPages.load(std::memory_order_acquire) != 0u; }
    [[nodiscard]] std::uint64_t SleepingCount() const noexcept { return sleepingPages.load(std::memory_order_acquire); }
    [[nodiscard]] bool SleepingIn(std::uint64_t address, std::uint64_t size, std::uint64_t busyFloor = 0) const noexcept;
    [[nodiscard]] bool AnyUnseen() const noexcept { return AnySleeping() || leavingHalfCount.load(std::memory_order_acquire) != 0u; }
    [[nodiscard]] std::pair<std::uint64_t, std::uint64_t> UnseenBlockBounds() const noexcept {
        const auto s = sleepFilter.BlockBounds();
        const auto l = leavingFilter.BlockBounds();
        return {std::min(s.first, l.first), std::max(s.second, l.second)};
    }
    [[nodiscard]] std::uint64_t UnseenHalf(std::uint64_t address) const noexcept { return sleepFilter.MayHold(address) || leavingFilter.MayHold(address) ? unseenHalf(address) : 0u; }
    [[nodiscard]] bool LeftIn(std::uint64_t address, std::uint64_t size) const noexcept;
    void ForgetLeft();
    [[nodiscard]] std::uint64_t SleepGeneration() const noexcept { return sleepGeneration.load(std::memory_order_acquire); }
    [[nodiscard]] std::uint64_t SleepChanges() const noexcept { return sleepChanges.load(std::memory_order_acquire); }
    [[nodiscard]] bool AskedAsleep(std::uint64_t address, std::uint64_t size) const noexcept;
    void AppendSleeping(std::uint64_t address, std::uint64_t size, std::vector<std::pair<std::uint64_t, std::uint64_t>>& ranges) const;
    void KeepAwake(std::uint64_t address);
    void Watch(std::uint64_t address, std::uint64_t size) const noexcept;
    void SetWakeNote(std::function<void(std::uint64_t)> note) { wakeNote = std::move(note); }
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
    std::vector<DirtyRange> ConsumeDirty(std::vector<ProtectionChange>& changes, const WriteCheck& written = {}, const TakeNotice& notice = {}, ConsumeSlice* slice = nullptr);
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
    [[nodiscard]] bool NoGpuOwnedOrWrittenIn(std::uint64_t address, std::uint64_t bytes) const;
    [[nodiscard]] bool CpuDirtyTrackedIn(std::uint64_t address, std::uint64_t bytes) const;
    [[nodiscard]] bool CleanIn(std::uint64_t address, std::uint64_t size) const;
    void NoteGpuWritten(std::uint64_t address, std::uint64_t size);
    [[nodiscard]] bool GpuWrittenIn(std::uint64_t address, std::uint64_t size) const;
    std::size_t MarkShared(std::uint64_t address, std::uint64_t size);
    [[nodiscard]] bool SharedPage(std::uint64_t address) const;
    [[nodiscard]] bool OpenSharedIn(std::uint64_t address, std::uint64_t size) const;
    void NoteWriteProof(std::uint64_t address);
    [[nodiscard]] bool TakeWriteProof(std::uint64_t address);
    [[nodiscard]] bool OpenedAsNeighbour(std::uint64_t address) const;
    void NoteWrittenNeighbour(std::uint64_t address);
    void NoteChanged(std::span<const std::uint64_t> addresses);
    void NoteMirrorAhead(std::uint64_t address, std::uint64_t size);
    [[nodiscard]] bool MirrorAhead(std::uint64_t address) const;
    [[nodiscard]] bool TakeMirrorAhead(std::uint64_t page);
    [[nodiscard]] std::uint64_t GpuWrittenEpoch() const { return gpuWrittenEpoch.load(std::memory_order_acquire); }
    std::vector<ProtectionChange> Reclaim(std::uint64_t address, std::uint64_t size, bool forWrite);
    [[nodiscard]] PageState StateOf(std::uint64_t address) const;
    [[nodiscard]] bool Covers(std::uint64_t address, std::uint64_t size) const;
    using WrittenRun = void (*)(void* context, std::uintptr_t begin, std::uintptr_t end);
    void Collect(std::uint64_t address, std::uint64_t size, WrittenRun written, void* context, const WriteCheck& changed = {});
    [[nodiscard]] bool RegionDirty(std::uint64_t address) const;
    [[nodiscard]] bool QuietIn(std::uint64_t address, std::uint64_t bytes) const;
    [[nodiscard]] bool RegisteredIn(std::uint64_t address, std::uint64_t bytes) const;
    void DirtyRangesIn(std::span<const std::pair<std::uint64_t, std::uint64_t>> ranges, bool quietFirst, std::vector<std::pair<std::uint64_t, std::uint64_t>>& dirty, std::uint64_t& quietCount, std::uint64_t& lockedCount, std::uint64_t busyFloor = 0u, bool* skippedBusy = nullptr) const;
    [[nodiscard]] bool GpuOwnedQuiet(std::uint64_t address, std::uint64_t bytes) const;
    [[nodiscard]] bool OpenForGpu(std::uint64_t address, std::uint64_t bytes) const;
    [[nodiscard]] bool NoDirtyIn(std::span<const std::pair<std::uint64_t, std::uint64_t>> spans, std::uint64_t pageLimit) const;
    [[nodiscard]] bool AlreadyCheckedIn(std::span<const std::pair<std::uint64_t, std::uint64_t>> spans, std::uint64_t busyFloor, std::uint64_t pageLimit = 262144u, bool skipsLaterWrites = true, bool reads = true) const;
    void NoteHostWrite(std::uint64_t address, std::uint64_t size, std::uint64_t epoch);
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
    [[nodiscard]] bool BeginWriteFault(std::uint64_t address, std::uint64_t epoch = 0);
    void EndWriteFault(std::uint64_t address, bool opened = true);
    [[nodiscard]] bool OpeningForWrite(std::uint64_t address) const;
    [[nodiscard]] bool WaitOpening(std::uint64_t address) const;
    void AwaitOpenings(std::uint64_t address, std::uint64_t size) const;
    using Hasher = bool (*)(std::uint64_t page, std::uint64_t& hash);
    void SetHasher(Hasher next) { hasher = next; }
    void SetWindowed(bool next) { windowed = next; }
    [[nodiscard]] std::vector<DirtyRange> GrowWriteFault(std::uint64_t address, std::uint64_t epoch = 0);
    void StoreHash(std::uint64_t page, std::uint64_t hash);
    void EndGrow(std::span<const DirtyRange> runs);
    void OpenWhole(std::uint64_t address, std::uint64_t size);
    void ClearWhole(std::uint64_t address, std::uint64_t size);
    bool MarkDrawn(std::uint64_t address, std::uint64_t size);
    void ClearDrawn(std::uint64_t address, std::uint64_t size);
    void ClearBusyChecked(std::uint64_t address, std::uint64_t size);
    void ClearAllBusyChecked();
    [[nodiscard]] std::vector<UnprovenPage> TakeRearmedUnproven();
    static constexpr std::size_t GrowChunkPages = 16;
    static constexpr std::size_t WholeLimitPages = 64;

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
        std::array<std::atomic<std::uint64_t>, RegionPages> openHash{};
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
        std::array<std::atomic<std::uint64_t>, RegionPages> firstWriteEpoch{};
        std::array<std::atomic<std::uint64_t>, RegionPages / 64> hostWriteEpoch{};
        std::array<std::atomic<std::uint64_t>, RegionPages / 64> watched{};
        std::array<std::atomic<std::uint64_t>, RegionPages / 64> unchangedOpen{};
        std::array<std::uint64_t, RegionPages> watchedLastWrite{};
        std::array<std::uint64_t, RegionPages / 64> unreported{};
        std::array<std::uint64_t, RegionPages / 64> written{};
        std::array<std::uint64_t, RegionPages / 64> device{};
        std::array<std::atomic<std::uint64_t>, RegionPages / 64> gpuWritten{};
        std::array<std::atomic<std::uint64_t>, RegionPages / 64> shared{};
        std::array<std::atomic<std::uint64_t>, RegionPages / 64> mirrorAhead{};
        std::array<std::atomic<std::uint64_t>, RegionPages / 64> drawn{};
        std::array<std::atomic<std::uint64_t>, RegionPages / 64> writeProof{};
        std::array<std::atomic<std::uint64_t>, RegionPages / 64> asleep{};
        mutable std::array<std::atomic<std::uint64_t>, RegionPages / 64> readNow{};
        std::array<std::atomic<std::uint64_t>, RegionPages / 64> readBefore{};
        mutable std::array<std::atomic<std::uint64_t>, RegionPages / 64> askedNow{};
        std::array<std::atomic<std::uint64_t>, RegionPages / 64> askedBefore{};
        std::array<std::array<std::atomic<std::uint64_t>, RegionPages / 64>, 2> left{};
        std::atomic<std::uint8_t> holdsLeft{0};
        std::atomic<std::uint8_t> leavingHalves{0};
        mutable std::array<std::atomic<std::uint64_t>, RegionPages / 64> watchedReads{};
        std::array<std::uint64_t, RegionPages / 64> restless{};
        std::array<std::uint64_t, RegionPages / 64> wokenNow{};
        std::array<std::uint64_t, RegionPages / 64> wokenBefore{};
        std::atomic<std::uint32_t> asleepPages{0};
        std::atomic<std::uint8_t> awakeHalves{0};
        std::uint32_t trackedPages = 0;
        std::uint32_t writablePages = 0;
        std::atomic<std::uint32_t> untrackedPages{RegionPages};
        std::atomic<std::uint32_t> reservedPages{0};
        std::uint32_t unreportedPages = 0;
        std::atomic<std::uint32_t> gpuWrittenPages{0};
        std::atomic<std::uint32_t> gpuOwnedPages{0};
    };

    [[nodiscard]] static bool writtenLater(const Region& region, std::size_t slot, std::uint64_t floor);
    [[nodiscard]] static bool anyWrittenBefore(const Region& region, std::size_t word, std::uint64_t bits, std::uint64_t floor);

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

    static void noteRead(const Region& region, std::size_t word, std::uint64_t mask) noexcept;
    template <typename Visit>
    void eachWordIn(std::uint64_t address, std::uint64_t size, Visit&& visit) const noexcept;
    void putToSleep(std::vector<std::uint64_t>& found);
    void takeSleeping(std::vector<std::uint64_t>& found);
    [[nodiscard]] static bool halfSleeps(const Region& region, std::size_t slot) noexcept;
    static void noteWoken(Region& region, std::size_t word, std::uint64_t bits) noexcept;
    [[nodiscard]] std::uint64_t unseenHalf(std::uint64_t address) const noexcept;
    [[nodiscard]] bool mayLeave(Region& region, std::size_t slot);
    void markLeft(Region& region, std::size_t slot);
    [[nodiscard]] static std::uint64_t leftBits(const Region& region, std::size_t word) noexcept { return region.left[0][word].load(std::memory_order_acquire) | region.left[1][word].load(std::memory_order_acquire); }
    void wake(Region& region, std::uint64_t page);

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

    enum class Fate : std::uint8_t { Taken, LeftForFrame, LeftChecked, Unchanged };
    static constexpr std::size_t LooksPerTaken = 64;

    [[nodiscard]] Fate fateOf(Region& region, std::uint64_t page, ConsumeSlice* slice);
    Region* regionOf(std::uint64_t page, bool create);
    const Region* regionOf(std::uint64_t page) const;
    Region* tracked(std::uint64_t page) const;
    [[nodiscard]] bool cleanLocked(std::uint64_t address, std::uint64_t size) const;
    [[nodiscard]] bool needsConsumeLocked(std::uint64_t address, std::uint64_t size) const;
    PageState setState(std::uint64_t page, PageState next);
    void account(Region& region, std::size_t slot, PageState state, PageState next);
    void settle(Region& region, std::uint64_t page, bool listed);
    bool beginOpening(Region& region, std::size_t slot, bool requireHash);
    [[nodiscard]] static bool openingEnds(const Region& region, std::size_t slot, std::chrono::steady_clock::time_point latest);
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
    static void markCollected(Region& region, std::size_t slot, std::uint64_t epoch) {
        if (epoch == 0u || region.busyCheckedEpoch.load(std::memory_order_relaxed) > epoch) return;
        markBusyChecked(region, slot, epoch, epoch);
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
    [[nodiscard]] bool staysOpen(const Region& region, std::size_t slot) const;
    [[nodiscard]] static bool drawnPage(const Region& region, std::size_t slot) { return ((region.drawn[slot / 64].load(std::memory_order_acquire) >> (slot % 64)) & 1u) != 0u; }
    void arm(Region& region, std::uint64_t page, std::vector<ProtectionChange>& changes);
    static void forget(Region& region, std::size_t slot);
    static bool unchangedOpenPage(const Region& region, std::size_t slot) { return ((region.unchangedOpen[slot / 64].load(std::memory_order_acquire) >> (slot % 64)) & 1u) != 0u; }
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
    std::vector<Fate> consumeFatesScratch;
    std::vector<std::uint64_t> consumeTakenScratch;
    std::vector<Region*> consumeRegionsScratch;
    std::vector<std::uint16_t> consumeSlotsScratch;
    std::vector<std::uint8_t> consumeCheckScratch;
    std::atomic<std::uint64_t> adjacentFaults{0};
    std::atomic<std::uint64_t> chunkFirstFaults{0};
    std::vector<std::uint64_t> dirty;
    std::vector<std::uint64_t> parkedBusy;
    std::function<void(std::uint64_t)> wakeNote;
    std::atomic<std::uint64_t> sleepingPages{0};
    std::atomic<std::uint64_t> sleepGeneration{0};
    std::atomic<std::uint64_t> sleepChanges{1};
    SleepFilter sleepFilter;
    SleepFilter leavingFilter;
    std::atomic<std::uint32_t> leavingHalfCount{0};
    std::array<std::vector<Region*>, 2> leftRegions;
    SleepRules sleepRules;
    std::uint32_t poorRounds = 0;
    std::uint32_t restsUntil = 0;
    bool endsSleep = false;
    bool sleeps = false;
    [[nodiscard]] std::span<const std::uint64_t> walkRest() const noexcept { return std::span(walkPages).subspan(walkNext); }
    std::vector<std::uint64_t> walkPages;
    std::size_t walkNext = 0;
    std::uint64_t walkSerial = 0;
    bool walkLeavesBusy = false;
    std::uint32_t walkFrame = 0;
    std::uint32_t consumeEpoch = 0;
    std::uint32_t frameEpoch = 0;
    std::uint32_t busyHashedEpoch = 0;
    bool busyHashedOnce = false;
    bool framePaced = false;
    bool windowed = false;
    PageTableCounts counts;
};

}

#endif
