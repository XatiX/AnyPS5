#include "prx/libSceAgcDriver/Unified/include/Events.hpp"
#include "prx/libSceAgcDriver/Execution/include/GuestMemory.hpp"
#include "prx/libSceAgcDriver/Unified/include/Downgrades.hpp"
#include "prx/libSceAgcDriver/Unified/include/RouteMemory.hpp"
#include <algorithm>
#include <cstdlib>

namespace AgcDriver::Unified::Events {

namespace {

FastTlsScalar threadNotesTls;

bool fastChangelogEnabled() {
    static const bool on = [] {
        const char* value = std::getenv("APS5_RECODE_FAST_CHANGELOG");
        return value == nullptr || *value == '\0' || std::strcmp(value, "0") != 0;
    }();
    return on;
}

}

std::uint64_t ThreadNotes() {
    return threadNotesTls.Get();
}

std::uint64_t StripedCount::Sum() const noexcept {
    std::uint64_t total = 0;
    for (const auto& slot : slots) total += slot.value.load(std::memory_order_relaxed);
    return total;
}

ChangeLog::ChangeLog() : buckets(new Bucket[BucketCount]), blocks(new Bucket[BlockCount]), regions(new std::atomic<std::uint64_t>[RegionCount]) {
    for (std::size_t region = 0; region < RegionCount; ++region) regions[region].store(0, std::memory_order_relaxed);
    static const bool precise = std::getenv("APS5_RECODE_COARSE_CHANGES") == nullptr;
    if (precise) recent.reset(new Recent[RecentCount]);
    static const bool tracksSources = std::getenv("APS5_RECODE_NOTE_SOURCES") != nullptr;
    if (tracksSources) {
        sources.reset(new std::atomic<const char*>[BucketCount]);
        for (std::size_t bucket = 0; bucket < BucketCount; ++bucket) sources[bucket].store(nullptr, std::memory_order_relaxed);
    }
}

bool ChangeLog::ChangedSincePrecise(std::uint64_t address, std::uint64_t bytes, std::uint64_t stamp, std::uintptr_t owner, std::uintptr_t* changedOwner) const {
    if (!ChangedSince(address, bytes, stamp, owner)) return false;
    const auto coarse = [&] {
        if (changedOwner != nullptr) *changedOwner = ChangedOwner(address, bytes, stamp);
        return true;
    };
    if (!recent) return coarse();
    const auto end = address + bytes;
    const auto next = recentNext.load(std::memory_order_acquire);
    const auto count = std::min<std::uint64_t>(next, RecentCount);
    std::uint32_t older = 0;
    RecentEntry entry;
    for (std::uint64_t step = 1; step <= count; ++step) {
        const auto read = readRecent(next - step, entry);
        if (read == RecentRead::Busy) continue;
        if (read == RecentRead::Overwritten) return coarse();
        if (entry.epoch <= stamp) {
            if (++older == (fastChangelogEnabled() ? 16u : 64u)) return false;
            continue;
        }
        older = 0;
        if (entry.begin >= end || entry.end <= address || (owner != 0u && entry.owner == owner)) continue;
        if (changedOwner != nullptr) *changedOwner = entry.owner;
        return true;
    }
    if (next <= RecentCount) return false;
    return coarse();
}

bool ChangeLog::ChangedRangesSince(std::uint64_t address, std::uint64_t bytes, std::uint64_t stamp, std::uintptr_t owner, std::vector<std::pair<std::uint64_t, std::uint64_t>>& ranges) const {
    if (!recent || bytes == 0u) return false;
    const auto end = address + bytes;
    const auto next = recentNext.load(std::memory_order_acquire);
    const auto count = std::min<std::uint64_t>(next, RecentCount);
    std::uint32_t older = 0;
    RecentEntry entry;
    for (std::uint64_t step = 1; step <= count; ++step) {
        const auto read = readRecent(next - step, entry);
        if (read == RecentRead::Busy) continue;
        if (read == RecentRead::Overwritten) return false;
        if (entry.epoch <= stamp) {
            if (++older == (fastChangelogEnabled() ? 16u : 64u)) return true;
            continue;
        }
        older = 0;
        if (entry.begin >= end || entry.end <= address || (owner != 0u && entry.owner == owner)) continue;
        ranges.emplace_back(std::max(entry.begin, address), std::min(entry.end, end));
    }
    return next <= RecentCount;
}

const char* ChangeLog::SourceWithoutOwner(std::uint64_t address, std::uint64_t bytes, std::uint64_t stamp) const {
    if (!sources || bytes == 0) return nullptr;
    const auto first = address / BucketBytes;
    const auto last = std::min<std::uint64_t>((address + bytes - 1) / BucketBytes, first + BucketCount - 1);
    for (auto index = first; index <= last; ++index) {
        const auto bucket = bucketOf(index * BucketBytes);
        if (buckets[bucket].epochWithoutOwner.load(std::memory_order_acquire) > stamp || blocks[blockOf(index)].epochWithoutOwner.load(std::memory_order_acquire) > stamp) {
            const auto* source = sources[bucket].load(std::memory_order_relaxed);
            return source != nullptr ? source : "untagged";
        }
    }
    return nullptr;
}

void ChangeLog::noteBucket(Bucket& bucket, std::uint64_t epoch, std::uintptr_t owner) {
    if (fastChangelogEnabled()) {
        const auto version = bucket.version.load(std::memory_order_relaxed);
        bucket.version.store(version + 1u, std::memory_order_relaxed);
        std::atomic_thread_fence(std::memory_order_release);
        const auto previousOwner = bucket.owner.load(std::memory_order_relaxed);
        if (previousOwner != owner) {
            bucket.epochByOthers.store(bucket.epoch.load(std::memory_order_relaxed), std::memory_order_relaxed);
            bucket.owner.store(owner, std::memory_order_relaxed);
        }
        bucket.epoch.store(epoch, std::memory_order_relaxed);
        if (owner == 0) bucket.epochWithoutOwner.store(epoch, std::memory_order_relaxed);
        bucket.version.store(version + 2u, std::memory_order_release);
        return;
    }
    bucket.version.fetch_add(1, std::memory_order_acq_rel);
    const auto previousOwner = bucket.owner.load(std::memory_order_relaxed);
    if (previousOwner != owner) {
        bucket.epochByOthers.store(bucket.epoch.load(std::memory_order_relaxed), std::memory_order_relaxed);
        bucket.owner.store(owner, std::memory_order_relaxed);
    }
    bucket.epoch.store(epoch, std::memory_order_relaxed);
    if (owner == 0) bucket.epochWithoutOwner.store(epoch, std::memory_order_relaxed);
    bucket.version.fetch_add(1, std::memory_order_release);
}

bool ChangeLog::moved(const Seen& seen, std::uint64_t stamp, std::uintptr_t owner, bool& exempted) {
    if (seen.epoch <= stamp) return false;
    if (owner != 0 && seen.owner == owner && seen.epochByOthers <= stamp) {
        exempted = true;
        return false;
    }
    return true;
}

std::uint64_t ChangeLog::Note(std::uint64_t address, std::uint64_t bytes, std::uintptr_t owner, const char* source) {
    if (bytes == 0) return Serial();
    const auto epoch = serial.fetch_add(1, std::memory_order_acq_rel) + 1;
    notes.Add();
    ++threadNotesTls.Get();
    const auto first = address / BucketBytes;
    const auto last = (address + bytes - 1) / BucketBytes;
    const auto end = first + std::min<std::uint64_t>(last - first + 1, BucketCount);
    if (sources && owner == 0u) {
        for (auto index = first; index < end; ++index) sources[bucketOf(index * BucketBytes)].store(source != nullptr ? source : "untagged", std::memory_order_relaxed);
    }
    if (recent) {
        const auto index = recentNext.fetch_add(1, std::memory_order_acq_rel);
        auto& entry = recent[index & (RecentCount - 1)];
        entry.sequence.store(index * 2u + 1u, std::memory_order_relaxed);
        std::atomic_thread_fence(std::memory_order_release);
        entry.begin.store(address, std::memory_order_relaxed);
        entry.end.store(address + bytes, std::memory_order_relaxed);
        entry.epoch.store(epoch, std::memory_order_relaxed);
        entry.owner.store(owner, std::memory_order_relaxed);
        entry.sequence.store(index * 2u + 2u, std::memory_order_release);
    }
    for (auto index = first; index < end;) {
        if (index % BucketsPerBlock == 0 && end - index >= BucketsPerBlock) {
            const auto block = blockOf(index);
            std::lock_guard lock(blockStripes[block % WriterStripes]);
            noteBucket(blocks[block], epoch, owner);
            index += BucketsPerBlock;
            continue;
        }
        const auto bucket = bucketOf(index * BucketBytes);
        std::lock_guard lock(stripes[bucket % WriterStripes]);
        noteBucket(buckets[bucket], epoch, owner);
        ++index;
    }
    const auto firstRegion = address / RegionBytes;
    const auto lastRegion = (address + bytes - 1) / RegionBytes;
    const auto regionSpan = std::min<std::uint64_t>(lastRegion - firstRegion + 1, RegionCount);
    for (std::uint64_t step = 0; step < regionSpan; ++step) {
        auto& region = regions[regionOf((firstRegion + step) * RegionBytes)];
        auto seen = region.load(std::memory_order_relaxed);
        while (seen < epoch && !region.compare_exchange_weak(seen, epoch, std::memory_order_release, std::memory_order_relaxed)) {
        }
    }
    return epoch;
}

ChangeLog::RecentRead ChangeLog::readRecent(std::uint64_t index, RecentEntry& out) const {
    const auto& entry = recent[index & (RecentCount - 1)];
    const auto expected = index * 2u + 2u;
    const auto before = entry.sequence.load(std::memory_order_acquire);
    if (before > expected) return RecentRead::Overwritten;
    if (before != expected) return RecentRead::Busy;
    out = {entry.begin.load(std::memory_order_relaxed), entry.end.load(std::memory_order_relaxed), entry.epoch.load(std::memory_order_relaxed), entry.owner.load(std::memory_order_relaxed)};
    std::atomic_thread_fence(std::memory_order_acquire);
    const auto after = entry.sequence.load(std::memory_order_relaxed);
    if (after == expected) return RecentRead::Read;
    return after > expected ? RecentRead::Overwritten : RecentRead::Busy;
}

ChangeLog::Seen ChangeLog::read(const Bucket& bucket) const {
    for (;;) {
        const auto before = bucket.version.load(std::memory_order_acquire);
        if ((before & 1u) != 0) continue;
        Seen seen{bucket.epoch.load(std::memory_order_relaxed), bucket.owner.load(std::memory_order_relaxed), bucket.epochByOthers.load(std::memory_order_relaxed)};
        std::atomic_thread_fence(std::memory_order_acquire);
        if (bucket.version.load(std::memory_order_relaxed) == before) return seen;
    }
}

bool ChangeLog::ChangedSince(std::uint64_t address, std::uint64_t bytes, std::uint64_t stamp, std::uintptr_t owner, bool* exemptedOut) const {
    if (bytes == 0) return false;
    const auto stripe = StripedCount::Stripe();
    if (stamp >= serial.load(std::memory_order_acquire)) {
        queries.Add(stripe);
        regionSkips.Add(stripe);
        if (exemptedOut != nullptr) *exemptedOut = false;
        return false;
    }
    queries.Add(stripe);
    const auto firstRegion = address / RegionBytes;
    const auto lastRegion = (address + bytes - 1) / RegionBytes;
    bool regionMoved = lastRegion - firstRegion + 1 >= RegionCount;
    for (auto region = firstRegion; !regionMoved && region <= lastRegion; ++region) regionMoved = regions[regionOf(region * RegionBytes)].load(std::memory_order_acquire) > stamp;
    if (!regionMoved) {
        regionSkips.Add(stripe);
        return false;
    }
    const auto first = address / BucketBytes;
    const auto last = (address + bytes - 1) / BucketBytes;
    if (last - first + 1 >= BucketCount) {
        changed.Add(stripe);
        return true;
    }
    if (owner == 0u) {
        for (auto index = first; index <= last; ++index) {
            if (index == first || index % BucketsPerBlock == 0) {
                if (blocks[blockOf(index)].epoch.load(std::memory_order_acquire) > stamp) {
                    changed.Add(stripe);
                    return true;
                }
            }
            if (buckets[bucketOf(index * BucketBytes)].epoch.load(std::memory_order_acquire) > stamp) {
                changed.Add(stripe);
                return true;
            }
        }
        return false;
    }
    bool exempted = false;
    for (auto index = first; index <= last; ++index) {
        if (index == first || index % BucketsPerBlock == 0) {
            const auto& blk = blocks[blockOf(index)];
            if (blk.epoch.load(std::memory_order_acquire) > stamp && moved(read(blk), stamp, owner, exempted)) {
                changed.Add(stripe);
                return true;
            }
        }
        const auto& bkt = buckets[bucketOf(index * BucketBytes)];
        if (bkt.epoch.load(std::memory_order_acquire) <= stamp || !moved(read(bkt), stamp, owner, exempted)) continue;
        changed.Add(stripe);
        return true;
    }
    if (exempted) {
        ownerExempt.Add(stripe);
        if (exemptedOut != nullptr) *exemptedOut = true;
    }
    return false;
}

std::uintptr_t ChangeLog::ChangedOwner(std::uint64_t address, std::uint64_t bytes, std::uint64_t stamp) const {
    if (bytes == 0) return 0;
    const auto first = address / BucketBytes;
    const auto last = std::min<std::uint64_t>((address + bytes - 1) / BucketBytes, first + BucketCount - 1);
    for (auto index = first; index <= last; ++index) {
        const auto seen = read(buckets[bucketOf(index * BucketBytes)]);
        const auto block = read(blocks[blockOf(index)]);
        const auto& latest = block.epoch > seen.epoch ? block : seen;
        if (latest.epoch > stamp) return latest.owner;
    }
    return 0;
}

bool ChangeLog::ChangedWithoutOwnerSince(std::uint64_t address, std::uint64_t bytes, std::uint64_t stamp) const {
    if (bytes == 0) return false;
    const auto first = address / BucketBytes;
    const auto last = (address + bytes - 1) / BucketBytes;
    if (last - first + 1 >= BucketCount) return true;
    for (auto index = first; index <= last; ++index) {
        if (blocks[blockOf(index)].epochWithoutOwner.load(std::memory_order_acquire) > stamp) return true;
        if (buckets[bucketOf(index * BucketBytes)].epochWithoutOwner.load(std::memory_order_acquire) > stamp) return true;
    }
    return false;
}

std::uint64_t ChangeLog::NoteCpu(std::uint64_t address, std::uint64_t bytes, const char* source) {
    const auto epoch = Note(address, bytes, 0, source);
    if (bytes == 0) return epoch;
    const auto first = address / BucketBytes;
    const auto last = (address + bytes - 1) / BucketBytes;
    const auto end = first + std::min<std::uint64_t>(last - first + 1, BucketCount);
    for (auto index = first; index < end;) {
        if (index % BucketsPerBlock == 0 && end - index >= BucketsPerBlock) {
            blocks[blockOf(index)].epochCpu.store(epoch, std::memory_order_release);
            index += BucketsPerBlock;
            continue;
        }
        buckets[bucketOf(index * BucketBytes)].epochCpu.store(epoch, std::memory_order_release);
        ++index;
    }
    return epoch;
}

bool ChangeLog::ChangedByCpuSince(std::uint64_t address, std::uint64_t bytes, std::uint64_t stamp) const {
    if (bytes == 0) return false;
    const auto first = address / BucketBytes;
    const auto last = (address + bytes - 1) / BucketBytes;
    if (last - first + 1 >= BucketCount) return true;
    for (auto index = first; index <= last; ++index) {
        if (blocks[blockOf(index)].epochCpu.load(std::memory_order_acquire) > stamp) return true;
        if (buckets[bucketOf(index * BucketBytes)].epochCpu.load(std::memory_order_acquire) > stamp) return true;
    }
    return false;
}

bool ChangeLog::RegionsChangedSince(std::span<const std::uint32_t> regionIndices, std::uint64_t stamp) const {
    return std::ranges::any_of(regionIndices, [&](std::uint32_t region) { return regions[region].load(std::memory_order_acquire) > stamp; });
}

bool ChangeLog::RecentRangesSince(std::uint64_t stamp, std::span<std::pair<std::uint64_t, std::uint64_t>> out, std::size_t& outCount, std::size_t maxSteps) const {
    if (!recent) return false;
    const auto curSerial = serial.load(std::memory_order_acquire);
    if (stamp >= curSerial) return true;
    const auto expected = curSerial - stamp;
    if (expected > maxSteps) return false;
    const auto next = recentNext.load(std::memory_order_acquire);
    const auto limit = std::min<std::uint64_t>(next, static_cast<std::uint64_t>(maxSteps) * 2u + 8u);
    std::uint64_t foundInWindow = 0;
    std::uint32_t older = 0;
    RecentEntry entry;
    const auto baseCount = outCount;
    for (std::uint64_t step = 1; step <= limit; ++step) {
        const auto status = readRecent(next - step, entry);
        if (status != RecentRead::Read) {
            outCount = baseCount;
            return false;
        }
        if (entry.epoch <= stamp) {
            if (++older >= 16u || foundInWindow >= expected) break;
            continue;
        }
        older = 0;
        if (entry.epoch <= curSerial) ++foundInWindow;
        if (entry.end > entry.begin) {
            if (outCount >= out.size()) {
                outCount = baseCount;
                return false;
            }
            out[outCount++] = {entry.begin, entry.end};
        }
    }
    if (foundInWindow < expected) {
        outCount = baseCount;
        return false;
    }
    return true;
}

void ChangeLog::AppendRegions(std::uint64_t address, std::uint64_t bytes, std::vector<std::uint32_t>& regionIndices) {
    if (bytes == 0) return;
    const auto firstRegion = address / RegionBytes;
    const auto lastRegion = (address + bytes - 1) / RegionBytes;
    const auto span = std::min<std::uint64_t>(lastRegion - firstRegion + 1, RegionCount);
    for (std::uint64_t step = 0; step < span; ++step) regionIndices.push_back(static_cast<std::uint32_t>(regionOf((firstRegion + step) * RegionBytes)));
}

ChangeLogCounts ChangeLog::Counts() const {
    return {notes.Sum(), queries.Sum(), regionSkips.Sum(), changed.Sum(), ownerExempt.Sum()};
}

namespace {

FastTlsScalar storeOwnerTls;

void noteStore(std::uint64_t address, std::uint64_t bytes) {
    const auto owner = static_cast<std::uintptr_t>(storeOwnerTls.Get());
    if (owner == 0u) Downgrades::WatchTouch("a guest store", address, bytes);
    Shared().Note(address, bytes, owner, "guest store");
}

}

StoreOwner::StoreOwner(std::uintptr_t owner) : previous(static_cast<std::uintptr_t>(storeOwnerTls.Get())) {
    storeOwnerTls.Get() = static_cast<std::uint64_t>(owner);
}

StoreOwner::~StoreOwner() {
    storeOwnerTls.Get() = static_cast<std::uint64_t>(previous);
}

ChangeLog& Shared() {
    static ChangeLog& log = []() -> ChangeLog& {
        auto& created = *new ChangeLog();
        GuestMemory::SetStoreHook(noteStore);
        return created;
    }();
    return log;
}

ChangeLog& Images() {
    static ChangeLog& log = *new ChangeLog();
    return log;
}

ChangeLog& GpuWrites() {
    static ChangeLog& log = *new ChangeLog();
    return log;
}

void NoteImage(std::uint64_t address, std::uint64_t bytes, std::uintptr_t owner) {
    if (owner == 0u) Downgrades::WatchTouch("an existing-cache image note", address, bytes);
    Shared().Note(address, bytes, owner, "existing-cache image");
    Images().Note(address, bytes, owner);
    if (owner != ImageSetOwner) GpuWrites().Note(address, bytes, owner);
}

void NoteRanges(std::span<const std::pair<std::uint64_t, std::uint64_t>> ranges, std::uintptr_t owner, const char* source) {
    for (const auto& [begin, end] : ranges) {
        if (end > begin) Shared().Note(begin, end - begin, owner, source);
    }
    RouteMemory::NoteGpuWrites(ranges);
}

}
