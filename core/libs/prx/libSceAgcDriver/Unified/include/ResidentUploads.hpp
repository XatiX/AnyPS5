#ifndef CORE_LIBS_PRX_LIBSCEAGCDRIVER_UNIFIED_INCLUDE_RESIDENTUPLOADS_HPP
#define CORE_LIBS_PRX_LIBSCEAGCDRIVER_UNIFIED_INCLUDE_RESIDENTUPLOADS_HPP

#include "prx/libSceAgcDriver/Unified/include/FastLock.hpp"
#include "prx/libSceAgcDriver/Unified/include/PageTable.hpp"
#include "prx/libSceAgcDriver/Unified/include/Residency.hpp"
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
    std::size_t dataOffset = 0;
    std::size_t dataSize = 0;
};

class UploadByteSlab {
public:
    std::byte* Allocate(std::size_t bytes) {
        const std::size_t start = used;
        const std::size_t needed = start + bytes;
        if (needed > cap) {
            std::size_t nextCap = cap == 0u ? std::size_t{65536} : cap;
            while (nextCap < needed) nextCap *= 2u;
            auto next = std::make_unique_for_overwrite<std::byte[]>(nextCap);
            if (used != 0u) std::memcpy(next.get(), storage.get(), used);
            storage = std::move(next);
            cap = nextCap;
        }
        used = needed;
        return storage.get() + start;
    }

    void Truncate(std::size_t size) {
        if (size < used) used = size;
    }

    void Clear(std::size_t maxRetain = std::size_t{16} << 20u) {
        used = 0;
        if (cap > maxRetain) {
            storage.reset();
            cap = 0;
        }
    }

    [[nodiscard]] const std::byte* Data() const { return storage.get(); }
    [[nodiscard]] std::size_t Size() const { return used; }

private:
    std::unique_ptr<std::byte[]> storage;
    std::size_t used = 0;
    std::size_t cap = 0;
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

    explicit ResidentUploads(Residency& residency, Committed committed = nullptr, const GpuWritten* written = nullptr);

    void TrackBusy(MemoryCore& core) { busy = &core; }
    void SetView(View next);
    void SetAccessible(Accessible next);
    void NoteDirty(std::span<const DirtyRange> ranges);
    void NoteDirtyUnlessWrittenAfter(std::span<const DirtyRange> ranges, std::uint64_t writtenSeq);
    bool Prepare(std::uint64_t address, std::uint64_t size, std::uint64_t frame);
    bool PrepareFilled(std::uint64_t address, std::uint64_t size, std::uint64_t frame);
    std::vector<PendingUpload> Take();
    void TakeFlat(std::vector<FlatUpload>& outUploads, UploadByteSlab& outBytes);
    [[nodiscard]] bool Pending() const;
    [[nodiscard]] bool PendingOverlaps(const std::function<bool(std::uint64_t, std::uint64_t)>& overlaps) const;
    [[nodiscard]] bool PendingOverlapsRanges(std::span<const std::pair<std::uint64_t, std::uint64_t>> ranges, const std::function<bool(std::uint64_t, std::uint64_t)>& extra = {}, std::uint64_t* probes = nullptr) const;
    std::vector<GuestSpan> Evict(std::uint64_t frame);
    void PromoteDeferred();
    std::vector<GuestSpan> Release(const std::vector<GuestSpan>& spans, const std::vector<GuestSpan>& excluded);
    [[nodiscard]] UploadCounts Counts() const;

private:
    void snapshot(std::uint64_t address, std::uint64_t size, bool full, bool retry = false);
    [[nodiscard]] bool snapshotRuns(std::span<const DirtyRange> runs);
    void retryDue();
    void promoteDeferredLocked();
    void trim(const std::vector<GuestSpan>& released);
    void invalidateIntervalsLocked() const;
    void ensureIntervalsLocked() const;
    [[nodiscard]] bool pendingOverlapsLocked(const std::function<bool(std::uint64_t, std::uint64_t)>& overlaps) const;
    [[nodiscard]] bool pendingOverlapsRangesLocked(std::span<const std::pair<std::uint64_t, std::uint64_t>> ranges, const std::function<bool(std::uint64_t, std::uint64_t)>& extra, std::uint64_t* probes) const;

    MemoryCore* busy = nullptr;
    Residency& residency;
    Committed committed;
    View view = nullptr;
    Accessible accessible = nullptr;
    const GpuWritten* written;
    std::map<std::uint64_t, std::uint64_t> due;
    std::map<std::uint64_t, std::uint64_t> deferred;
    bool copy(std::byte* destination, std::uint64_t address, std::size_t bytes) const;
    mutable SrwMutex mutex;
    std::vector<FlatUpload> pending;
    UploadByteSlab pendingBytes;
    mutable std::vector<std::pair<std::uint64_t, std::uint64_t>> pendingIntervals;
    mutable std::size_t pendingIndexed = 0;
    mutable bool pendingIntervalsDirty = false;
    UploadCounts counts;
};

}

#endif
