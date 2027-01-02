#ifndef CORE_LIBS_PRX_LIBSCEAGCDRIVER_UNIFIED_INCLUDE_RESIDENTUPLOADS_HPP
#define CORE_LIBS_PRX_LIBSCEAGCDRIVER_UNIFIED_INCLUDE_RESIDENTUPLOADS_HPP

#include "prx/libSceAgcDriver/Unified/include/FastLock.hpp"
#include "prx/libSceAgcDriver/Unified/include/PageTable.hpp"
#include "prx/libSceAgcDriver/Unified/include/MappedPages.hpp"
#include "prx/libSceAgcDriver/Unified/include/PendingFilter.hpp"
#include "prx/libSceAgcDriver/Unified/include/Residency.hpp"
#include "prx/libSceAgcDriver/Unified/include/UploadRooms.hpp"
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <shared_mutex>
#include <span>
#include <utility>
#include <vector>

namespace AgcDriver::Unified {

struct PendingUpload {
    std::uint64_t handle = 0;
    std::uint64_t offset = 0;
    std::uint64_t guest = 0;
    std::vector<std::byte> bytes;
};

struct FlatUpload {
    std::uint64_t handle = 0;
    std::uint64_t offset = 0;
    std::uint64_t guest = 0;
    const std::byte* data = nullptr;
    std::size_t dataSize = 0;
    std::uint64_t device = 0;
    std::uint64_t order = 0;
};

struct MaskedUpload {
    static constexpr std::size_t Words = PageBytes / sizeof(std::uint32_t);

    std::uint64_t handle = 0;
    std::uint64_t offset = 0;
    std::uint64_t guest = 0;
    std::byte* data = nullptr;
    std::uint64_t device = 0;
    std::uint64_t order = 0;
    std::uint64_t begin = 0;
    std::uint64_t end = 0;
    std::array<std::uint32_t, Words / 32u> mask{};

    void Mark(std::uint64_t address, std::uint64_t bytes);
    void Unmark(std::uint64_t address, std::uint64_t bytes);
    [[nodiscard]] bool Any() const;
};

class UploadByteSlab {
public:
    static constexpr std::size_t BlockBytes = std::size_t{4} << 20u;
    static constexpr std::size_t RetainedBytes = std::size_t{64} << 20u;
    static constexpr std::uint32_t RetainedClears = 1u << 16u;

    struct Place {
        std::size_t block = 0;
        std::size_t used = 0;
    };

    std::byte* Allocate(std::size_t bytes);
    void TruncateAfter(const std::byte* end);
    [[nodiscard]] Place Here() const { return blocks.empty() ? Place{} : Place{current, blocks[current].used}; }
    void ReturnTo(Place place);
    void Clear(std::size_t maxRetain = RetainedBytes);
    [[nodiscard]] std::size_t Held() const;

private:
    struct Block {
        std::unique_ptr<std::byte[]> bytes;
        std::size_t size = 0;
        std::size_t used = 0;
    };

    void open(std::size_t bytes);
    void retain(std::size_t bytes);

    std::vector<Block> blocks;
    std::size_t current = 0;
    std::size_t peak = 0;
    std::uint32_t clears = 0;
};

struct UploadCounts {
    std::uint64_t dirtyUploads = 0;
    std::uint64_t dirtyBytes = 0;
    std::uint64_t fullUploads = 0;
    std::uint64_t fullBytes = 0;
    std::uint64_t skippedBytes = 0;
    std::uint64_t evictedRanges = 0;
};

class MemoryCore;
class GpuWritten;

class ResidentUploads {
public:
    using Committed = std::vector<std::pair<std::uint64_t, std::uint64_t>> (*)(std::uint64_t address, std::size_t bytes, bool writable);

    using View = const std::byte* (*)(std::uint64_t address, std::size_t bytes);
    using Accessible = bool (*)(const void* pointer, std::size_t bytes, bool writable);
    static bool GuestAccessible(const void* pointer, std::size_t bytes, bool writable);

    explicit ResidentUploads(Residency& residency, Committed committed = nullptr, const GpuWritten* written = nullptr);

    void TrackBusy(MemoryCore& core) { busy = &core; }
    void TrackPending(PendingFilter& next);
    void TrackMapped(MappedPages& pages) { mapped = &pages; }
    void SetView(View next);
    void SetAccessible(Accessible next);
    void SetRooms(UploadRooms::Open source);
    void NoteDirty(std::span<const DirtyRange> ranges);
    void NoteDirtyUnlessWrittenAfter(std::span<const DirtyRange> ranges, std::uint64_t writtenSeq);
    bool Prepare(std::uint64_t address, std::uint64_t size, std::uint64_t frame, bool knownAccessible = false);
    bool PrepareFilled(std::uint64_t address, std::uint64_t size, std::uint64_t frame);
    std::vector<PendingUpload> Take();
    void TakeFlat(std::vector<FlatUpload>& outUploads, UploadByteSlab& outBytes);
    void TakeFlat(std::vector<FlatUpload>& outUploads, UploadByteSlab& outBytes, std::vector<MaskedUpload>& outMasks, UploadByteSlab& outMaskBytes, std::vector<UploadRoom>* outRooms = nullptr);
    static void Flatten(std::vector<FlatUpload>& uploads, std::vector<MaskedUpload>& masks);
    static void Settle(std::vector<FlatUpload>& uploads, std::vector<MaskedUpload>& masks);
    [[nodiscard]] bool Pending() const;
    [[nodiscard]] bool PendingOverlaps(const std::function<bool(std::uint64_t, std::uint64_t)>& overlaps) const;
    [[nodiscard]] bool PendingOverlapsRanges(std::span<const std::pair<std::uint64_t, std::uint64_t>> ranges, const std::function<bool(std::uint64_t, std::uint64_t)>& extra = {}, std::uint64_t* probes = nullptr) const;
    std::vector<GuestSpan> Evict(std::uint64_t frame);
    void PromoteDeferred();
    void Discard(std::uint64_t address, std::uint64_t size);
    std::vector<GuestSpan> Release(const std::vector<GuestSpan>& spans, const std::vector<GuestSpan>& excluded);
    [[nodiscard]] UploadCounts Counts() const;

private:
    void snapshot(std::uint64_t address, std::uint64_t size, bool full, bool retry = false, bool knownAccessible = false);
    [[nodiscard]] bool isAccessibleLocked(std::uint64_t address, std::size_t bytes);
    [[nodiscard]] bool snapshotRuns(std::span<const DirtyRange> runs);
    [[nodiscard]] std::span<const ResidentPiece> piecesOf(std::uint64_t address, std::uint64_t size);
    [[nodiscard]] std::span<const ResidentPiece> inRoomSizes(std::span<const ResidentPiece> pieces);
    [[nodiscard]] bool maskRuns(std::span<const DirtyRange> runs);
    [[nodiscard]] std::size_t findMaskLocked(std::uint64_t page) const;
    void insertMaskLocked(std::uint64_t page, std::size_t index);
    void clearMaskIndexLocked();
    void rebuildMaskIndexLocked();
    void announce(std::span<const DirtyRange> ranges);
    void clearFilterLocked();
    void retryDue();
    void promoteDeferredLocked();
    void trim(const std::vector<GuestSpan>& released);
    void invalidateIntervalsLocked() const;
    void ensureIntervalsLocked() const;
    [[nodiscard]] bool pendingOverlapsLocked(const std::function<bool(std::uint64_t, std::uint64_t)>& overlaps) const;
    [[nodiscard]] bool pendingOverlapsRangesLocked(std::span<const std::pair<std::uint64_t, std::uint64_t>> ranges, const std::function<bool(std::uint64_t, std::uint64_t)>& extra, std::uint64_t* probes) const;

    MemoryCore* busy = nullptr;
    PendingFilter* filter = nullptr;
    Residency& residency;
    Committed committed;
    View view = nullptr;
    Accessible accessible = nullptr;
    const GpuWritten* written;
    std::map<std::uint64_t, std::uint64_t> due;
    std::map<std::uint64_t, std::uint64_t> deferred;
    bool copy(std::byte* destination, std::uint64_t address, std::size_t bytes) const;
    mutable SrwMutex mutex;
    static constexpr std::size_t FewestMasked = 4;
    std::vector<FlatUpload> pending;
    UploadByteSlab pendingBytes;
    UploadRooms pendingRooms;
    std::uint64_t queued = 0;
    struct MaskSlot {
        std::uint64_t page = 0;
        std::uint32_t index = 0;
        std::uint32_t generation = 0;
    };
    std::vector<MaskedUpload> masks;
    std::vector<MaskSlot> maskSlots;
    std::uint32_t maskGeneration = 1;
    UploadByteSlab maskBytes;
    std::vector<std::pair<std::uint64_t, std::uint64_t>> maskHulls;
    mutable std::vector<std::pair<std::uint64_t, std::uint64_t>> pendingIntervals;
    mutable std::size_t pendingIndexed = 0;
    mutable std::size_t hullsIndexed = 0;
    mutable bool pendingIntervalsDirty = false;
    UploadCounts counts;
    MappedPages* mapped = nullptr;
    std::vector<ResidentPiece> piecesScratch;
    std::vector<ResidentPiece> partsScratch;
    std::uint64_t windowHandle = 0;
    std::uint64_t windowDevice = 0;
    struct SegmentCache {
        std::uint64_t handle = 0;
        std::uint64_t segBase = 0;
        std::uint64_t baseOffset = 0;
        std::uint64_t baseDevice = 0;
    };
    static constexpr std::size_t SegmentCacheSlots = 32;
    std::array<SegmentCache, SegmentCacheSlots> segmentCache{};
    struct AccessiblePageEntry {
        std::uint64_t page = 0;
        std::uint64_t allocations = 0;
        std::uint64_t forgets = 0;
    };
    static constexpr std::size_t AccessibleCacheSlots = 1024;
    std::array<AccessiblePageEntry, AccessibleCacheSlots> accessibleCache{};
    std::uint64_t segmentCacheUnbinds = ~std::uint64_t{0};
};

}

#endif
