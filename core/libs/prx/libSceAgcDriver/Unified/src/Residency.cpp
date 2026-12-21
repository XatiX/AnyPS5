#include "prx/libSceAgcDriver/Unified/include/Residency.hpp"
#include "prx/libSceAgcDriver/Unified/include/FastLock.hpp"
#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <iterator>
#include <limits>
#include <shared_mutex>

namespace AgcDriver::Unified {

namespace {

std::uint64_t firstMirrorWindow() {
    const char* value = std::getenv("APS5_RECODE_MIRROR_WINDOW_GIB");
    const auto asked = value != nullptr ? std::strtoull(value, nullptr, 0) : 0ull;
    const auto steps = (asked << 30u) / MirrorWindowStep;
    return steps != 0u && steps * MirrorWindowStep < MirrorWindowBytes ? steps * MirrorWindowStep : MirrorWindowBytes;
}

std::atomic<std::uint64_t> mirrorWindow{firstMirrorWindow()};

std::uint64_t segmentBase(std::uint64_t address) {
    return MirrorSegmentBase(address);
}

std::atomic<std::uint64_t> unbinds{0};

constexpr std::uint64_t chunkBase(std::uint64_t address) {
    return address & ~(ChunkBytes - 1);
}

}

std::uint64_t Residency::OpenWindow() {
    std::lock_guard lock(mutex);
    const auto start = MirrorGuestBase();
    const auto* window = segments.empty() ? segmentFor(start) : segmentOf(start);
    return window != nullptr ? window->address : 0u;
}

std::uint64_t MirrorWindow() {
    return mirrorWindow.load(std::memory_order_acquire);
}

std::uint64_t MirrorGuestBase() {
    static const std::uint64_t base = [] {
        const char* value = std::getenv("APS5_RECODE_MIRROR_GUEST_BASE");
        return value != nullptr ? std::strtoull(value, nullptr, 0) & ~(ChunkBytes - 1) : std::uint64_t{0};
    }();
    return base;
}

void SetMirrorWindow(std::uint64_t bytes) {
    mirrorWindow.store(bytes, std::memory_order_release);
}

Residency::Residency(ResidencyDevice& device, std::uint64_t budget) : device(device), budget(budget) {}

Residency::~Residency() {
    std::lock_guard lock(mutex);
    for (auto& [base, range] : ranges) release(range);
    ranges.clear();
    cachedTouchedRanges.clear();
    ++rangesVersion;
    cachedRangesVersion = 0;
    for (const auto& [base, buffer] : segments) device.DestroyBuffer(buffer.handle);
    segments.clear();
    for (std::uint32_t pool = 0; pool < pools; ++pool) device.DestroyPool(pool);
}

Residency::Ranges::iterator Residency::rangeOf(std::uint64_t address) {
    auto it = ranges.upper_bound(address);
    if (it == ranges.begin()) return ranges.end();
    --it;
    return address < it->second.end ? it : ranges.end();
}

Residency::Ranges::const_iterator Residency::rangeOf(std::uint64_t address) const {
    auto it = ranges.upper_bound(address);
    if (it == ranges.begin()) return ranges.end();
    --it;
    return address < it->second.end ? it : ranges.end();
}

const DeviceBuffer* Residency::segmentOf(std::uint64_t address) const {
    const auto found = segments.find(segmentBase(address));
    return found != segments.end() ? &found->second : nullptr;
}

const DeviceBuffer* Residency::segmentFor(std::uint64_t address) {
    const auto base = segmentBase(address);
    if (const auto found = segments.find(base); found != segments.end()) return &found->second;
    auto buffer = device.CreateBuffer(MirrorSegmentSize(base));
    while (!buffer && base == MirrorGuestBase() && segments.empty() && MirrorWindow() > MirrorWindowStep) {
        SetMirrorWindow(MirrorWindow() - MirrorWindowStep);
        buffer = device.CreateBuffer(MirrorWindow());
    }
    if (!buffer) return nullptr;
    std::fprintf(stderr, "[recode-residency] mirror segment for guest 0x%llx+0x%llx at device 0x%llx\n", static_cast<unsigned long long>(base), static_cast<unsigned long long>(MirrorSegmentSize(base)), static_cast<unsigned long long>(buffer->address));
    return &segments.emplace(base, *buffer).first->second;
}

bool Residency::Add(std::uint64_t address, std::uint64_t size) {
    if (size == 0 || address > std::numeric_limits<std::uint64_t>::max() - size) return false;
    std::lock_guard lock(mutex);
    return add(address, size);
}

bool Residency::Cover(std::uint64_t address, std::uint64_t size, std::vector<GuestSpan>* gaps) {
    if (size == 0 || address > std::numeric_limits<std::uint64_t>::max() - size) return false;
    std::lock_guard lock(mutex);
    const auto end = address + size;
    auto it = rangeOf(address);
    if (it == ranges.end()) it = ranges.lower_bound(address);
    for (auto cursor = address; cursor < end;) {
        if (it != ranges.end() && it->first <= cursor) {
            cursor = it->second.end;
            ++it;
            continue;
        }
        const auto stop = it != ranges.end() ? std::min(end, it->first) : end;
        if (!add(cursor, stop - cursor)) return false;
        if (gaps != nullptr) gaps->push_back({cursor, stop - cursor});
        ++gapRanges;
        cursor = stop;
    }
    return true;
}

std::vector<GuestSpan> Residency::Covering(std::uint64_t address, std::uint64_t size) const {
    std::vector<GuestSpan> pieces;
    if (size == 0 || address > std::numeric_limits<std::uint64_t>::max() - size) return pieces;
    std::shared_lock lock(mutex);
    const auto end = address + size;
    auto it = rangeOf(address);
    for (auto cursor = address; cursor < end; ++it) {
        if (it == ranges.end() || it->first > cursor) return {};
        const auto stop = std::min(end, it->second.end);
        pieces.push_back({cursor, stop - cursor});
        cursor = stop;
    }
    return pieces;
}

bool Residency::add(std::uint64_t address, std::uint64_t size) {
    const auto end = address + size;
    const auto next = ranges.lower_bound(address);
    if (next != ranges.end() && next->first < end) return false;
    if (next != ranges.begin() && std::prev(next)->second.end > address) return false;
    const auto origin = chunkBase(address);
    if (end - 1 > std::numeric_limits<std::uint64_t>::max() - ChunkBytes) return false;
    const auto bytes = chunkBase(end + ChunkBytes - 1) - origin;
    if (segmentBase(origin) != segmentBase(origin + bytes - 1) || segmentFor(origin) == nullptr) {
        ++refusedCount;
        return false;
    }
    Range range;
    range.end = end;
    range.origin = origin;
    range.held.resize(static_cast<std::size_t>(bytes / ChunkBytes));
    ranges.emplace(address, std::move(range));
    ++rangesVersion;
    return true;
}

void Residency::Remove(std::uint64_t address) {
    std::lock_guard lock(mutex);
    const auto it = rangeOf(address);
    if (it == ranges.end()) return;
    if (!release(it->second)) return;
    ++removals;
    unbinds.fetch_add(1, std::memory_order_acq_rel);
    ranges.erase(it);
    cachedTouchedRanges.clear();
    ++rangesVersion;
    cachedRangesVersion = 0;
}

std::uint64_t Residency::Removals() const {
    std::lock_guard lock(mutex);
    return removals;
}

std::uint64_t Residency::Unbinds() {
    return unbinds.load(std::memory_order_acquire);
}

bool Residency::Owns(std::uint64_t address, std::uint64_t size) const {
    std::shared_lock lock(mutex);
    const auto it = rangeOf(address);
    return it != ranges.end() && size <= it->second.end - address;
}

FastTlsScalar imageBindDepthTls;
FastTlsScalar imageBindFirstTls;
FastTlsScalar imageBindEndTls;

Residency::ImageBinds::ImageBinds(std::uint64_t address, std::uint64_t bytes) {
    ++imageBindDepthTls.Get();
    imageBindFirstTls.Get() = address;
    imageBindEndTls.Get() = address + bytes;
}

Residency::ImageBinds::~ImageBinds() {
    --imageBindDepthTls.Get();
}

bool Residency::ImageBinds::Active() {
    return imageBindDepthTls.Get() != 0u;
}

std::optional<Chunk> Residency::take(std::uint64_t address) {
    std::optional<std::uint32_t> pick;
    std::size_t fewest = std::numeric_limits<std::size_t>::max();
    const std::uint8_t images = imageBindDepthTls.Get() != 0u && address >= imageBindFirstTls.Get() && address + ChunkBytes <= imageBindEndTls.Get() ? 1u : 0u;
    for (std::uint32_t pool = 0; pool < poolFree.size(); ++pool) {
        const auto available = poolFree[pool].size();
        if (available != 0u && available < fewest && poolImages[pool] == images) {
            fewest = available;
            pick = pool;
        }
    }
    if (!pick) {
        const bool reuses = !retiredPools.empty();
        const auto pool = reuses ? retiredPools.back() : pools;
        if ((!reuses && pools == std::numeric_limits<std::uint32_t>::max()) || !device.CreatePool(pool)) return std::nullopt;
        if (reuses) retiredPools.pop_back();
        else ++pools;
        if (poolFree.size() <= pool) poolFree.resize(pool + 1u);
        if (poolImages.size() < poolFree.size()) poolImages.resize(poolFree.size(), 0u);
        poolImages[pool] = images;
        poolFree[pool].reserve(PoolChunks);
        for (auto index = PoolChunks; index-- > 0;) poolFree[pool].push_back(index);
        ++livePools;
        pick = pool;
    }
    auto& available = poolFree[*pick];
    const Chunk chunk{*pick, available.back()};
    available.pop_back();
    return chunk;
}

void Residency::put(Chunk chunk) {
    if (poolFree.size() <= chunk.pool) poolFree.resize(chunk.pool + 1u);
    if (poolImages.size() < poolFree.size()) poolImages.resize(poolFree.size(), 0u);
    poolFree[chunk.pool].push_back(chunk.index);
}

void Residency::trimPools() {
    static const bool keeps = std::getenv("APS5_RECODE_RESIDENCY_KEEP_POOLS") != nullptr;
    if (keeps) return;
    bool spareKept = false;
    for (std::uint32_t pool = 0; pool < poolFree.size(); ++pool) {
        if (poolFree[pool].size() != PoolChunks) continue;
        if (!spareKept) {
            spareKept = true;
            continue;
        }
        device.DestroyPool(pool);
        poolFree[pool].clear();
        poolFree[pool].shrink_to_fit();
        retiredPools.push_back(pool);
        --livePools;
        ++poolsReleased;
    }
}

bool Residency::release(Range& range) {
    if (range.heldChunks == 0) return true;
    const auto* segment = segmentOf(range.origin);
    if (segment == nullptr) return false;
    std::vector<ChunkBind> binds;
    for (std::size_t index = 0; index < range.held.size(); ++index) {
        if (!range.held[index]) continue;
        const auto chunk = range.origin + index * ChunkBytes;
        const auto found = bound.find(chunk);
        if (found == bound.end()) return false;
        if (found->second.holders == 1u) binds.push_back({chunk - segmentBase(chunk), found->second.chunk, false});
    }
    if (!binds.empty() && !device.Bind(segment->handle, binds)) return false;
    for (std::size_t index = 0; index < range.held.size(); ++index) {
        if (!range.held[index]) continue;
        range.held[index] = false;
        const auto found = bound.find(range.origin + index * ChunkBytes);
        if (--found->second.holders != 0) continue;
        put(found->second.chunk);
        bound.erase(found);
    }
    if (!binds.empty()) trimPools();
    boundBytes -= binds.size() * ChunkBytes;
    range.heldChunks = 0;
    return true;
}

std::vector<GuestSpan> Residency::MakeResident(std::uint64_t address, std::uint64_t size, std::uint64_t frame) {
    std::vector<GuestSpan> made;
    if (size == 0) return made;
    std::lock_guard lock(mutex);
    const auto it = rangeOf(address);
    if (it == ranges.end()) return made;
    const auto base = it->first;
    auto& range = it->second;
    range.lastUse = std::max(range.lastUse, frame);
    const auto* segment = segmentFor(range.origin);
    if (segment == nullptr) {
        ++refusedCount;
        return made;
    }
    const auto end = std::min(range.end, size > std::numeric_limits<std::uint64_t>::max() - address ? range.end : address + size);
    const auto first = static_cast<std::size_t>((address - range.origin) / ChunkBytes);
    const auto last = static_cast<std::size_t>((end - 1 - range.origin) / ChunkBytes);
    std::vector<ChunkBind> binds;
    std::vector<std::size_t> fresh;
    std::vector<std::size_t> joined;
    for (auto index = first; index <= last; ++index) {
        if (range.held[index]) continue;
        const auto chunk = range.origin + index * ChunkBytes;
        if (bound.contains(chunk)) {
            joined.push_back(index);
            continue;
        }
        const auto taken = take(chunk);
        if (!taken) {
            ++refusedCount;
            break;
        }
        binds.push_back({chunk - segmentBase(chunk), *taken, true});
        fresh.push_back(index);
    }
    if (binds.empty() && joined.empty()) return made;
    if (!binds.empty() && !device.Bind(segment->handle, binds)) {
        for (const auto& bind : binds) put(bind.chunk);
        ++refusedCount;
        return made;
    }
    for (std::size_t at = 0; at < fresh.size(); ++at) {
        const auto chunk = range.origin + fresh[at] * ChunkBytes;
        bound.emplace(chunk, Held{binds[at].chunk, 1u});
        range.held[fresh[at]] = true;
    }
    for (const auto index : joined) {
        ++bound.find(range.origin + index * ChunkBytes)->second.holders;
        range.held[index] = true;
        ++sharedChunks;
    }
    std::vector<std::size_t> taken;
    taken.reserve(fresh.size() + joined.size());
    std::merge(fresh.begin(), fresh.end(), joined.begin(), joined.end(), std::back_inserter(taken));
    for (const auto index : taken) {
        const auto from = std::max(base, range.origin + index * ChunkBytes);
        const auto to = std::min(range.end, range.origin + (index + 1) * ChunkBytes);
        if (!made.empty() && made.back().address + made.back().size == from) made.back().size += to - from;
        else made.push_back({from, to - from});
    }
    range.heldChunks += taken.size();
    boundBytes += fresh.size() * ChunkBytes;
    boundCount += fresh.size();
    return made;
}

std::optional<DeviceSpan> Residency::Translate(std::uint64_t address, std::uint64_t size) const {
    std::shared_lock lock(mutex);
    auto it = rangeOf(address);
    if (it == ranges.end() || size == 0 || address > std::numeric_limits<std::uint64_t>::max() - size) return std::nullopt;
    const auto end = address + size;
    if (segmentBase(address) != segmentBase(end - 1)) return std::nullopt;
    const auto* segment = segmentOf(address);
    if (segment == nullptr) return std::nullopt;
    for (auto cursor = address;;) {
        const auto& range = it->second;
        const auto stop = std::min(end, range.end);
        const auto first = static_cast<std::size_t>((cursor - range.origin) / ChunkBytes);
        const auto last = static_cast<std::size_t>((stop - 1 - range.origin) / ChunkBytes);
        for (auto index = first; range.heldChunks != range.held.size() && index <= last; ++index) {
            if (!range.held[index]) return std::nullopt;
        }
        if (stop == end) break;
        const auto next = std::next(it);
        if (next == ranges.end() || next->first != range.end) return std::nullopt;
        it = next;
        cursor = stop;
    }
    const auto offset = address - segmentBase(address);
    return DeviceSpan{segment->handle, offset, segment->address + offset, size};
}

std::uint64_t Residency::HeldPrefix(std::uint64_t address, std::uint64_t size) const {
    if (size == 0 || address > std::numeric_limits<std::uint64_t>::max() - size) return 0;
    const auto end = address + size;
    std::shared_lock lock(mutex);
    auto it = rangeOf(address);
    auto cursor = address;
    std::uint64_t segment = ~std::uint64_t{0};
    while (cursor < end && it != ranges.end()) {
        const auto& range = it->second;
        if (segmentBase(cursor) != segment) {
            if (segmentOf(cursor) == nullptr) break;
            segment = segmentBase(cursor);
        }
        const auto stop = std::min(end, range.end);
        if (range.heldChunks == range.held.size() && segmentBase(stop - 1) == segment) {
            cursor = stop;
        } else {
            const auto index = static_cast<std::size_t>((cursor - range.origin) / ChunkBytes);
            if (!range.held[index]) break;
            cursor = std::min({end, range.end, range.origin + (index + 1) * ChunkBytes});
        }
        if (cursor < range.end) continue;
        const auto next = std::next(it);
        it = next != ranges.end() && next->first == range.end ? next : ranges.end();
    }
    return cursor - address;
}

std::vector<ResidentPiece> Residency::ResidentPieces(std::uint64_t address, std::uint64_t size) const {
    std::vector<ResidentPiece> pieces;
    if (size == 0 || address > std::numeric_limits<std::uint64_t>::max() - size) return pieces;
    const auto end = address + size;
    std::shared_lock lock(mutex);
    auto it = ranges.upper_bound(address);
    if (it != ranges.begin() && std::prev(it)->second.end > address) --it;
    for (; it != ranges.end() && it->first < end; ++it) {
        const auto& range = it->second;
        const auto* segment = segmentOf(range.origin);
        if (segment == nullptr) continue;
        const auto stop = std::min(end, range.end);
        for (auto cursor = std::max(address, it->first); cursor < stop;) {
            const auto index = static_cast<std::size_t>((cursor - range.origin) / ChunkBytes);
            const auto chunkEnd = std::min(stop, range.origin + (index + 1) * ChunkBytes);
            if (range.held[index]) {
                const bool extends = !pieces.empty() && pieces.back().device.handle == segment->handle && pieces.back().guest + pieces.back().device.bytes == cursor;
                if (extends) {
                    pieces.back().device.bytes += chunkEnd - cursor;
                } else {
                    const auto offset = cursor - segmentBase(cursor);
                    pieces.push_back({cursor, {segment->handle, offset, segment->address + offset, chunkEnd - cursor}});
                }
            }
            cursor = chunkEnd;
        }
    }
    return pieces;
}

std::optional<DeviceSpan> Residency::Base(std::uint64_t address) const {
    std::shared_lock lock(mutex);
    const auto it = rangeOf(address);
    if (it == ranges.end()) return std::nullopt;
    const auto* segment = segmentOf(address);
    if (segment == nullptr) return std::nullopt;
    const auto offset = address - segmentBase(address);
    return DeviceSpan{segment->handle, offset, segment->address + offset, it->second.end - address};
}

std::uint64_t Residency::MirrorAddress(std::uint64_t address) const {
    std::shared_lock lock(mutex);
    const auto* segment = segmentOf(address);
    return segment != nullptr ? segment->address + (address - segmentBase(address)) : 0u;
}

void Residency::Touch(std::uint64_t address, std::uint64_t frame) {
    std::lock_guard lock(mutex);
    const auto it = rangeOf(address);
    if (it != ranges.end()) it->second.lastUse = std::max(it->second.lastUse, frame);
}

void Residency::MarkServed(std::uint64_t address, std::uint64_t frame) {
    std::lock_guard lock(mutex);
    const auto it = rangeOf(address);
    if (it == ranges.end()) return;
    it->second.lastUse = std::max(it->second.lastUse, frame);
    if (cachedRangesVersion == rangesVersion && !it->second.servedCached) {
        it->second.servedCached = true;
        cachedTouchedRanges.push_back(&it->second);
    }
}

void Residency::TouchAll(const std::map<std::uint64_t, std::uint64_t>& starts, std::uint64_t frame, std::uint64_t startsVersion) {
    std::lock_guard lock(mutex);
    if (startsVersion != 0u && startsVersion == cachedStartsVersion && rangesVersion == cachedRangesVersion) {
        for (auto* range : cachedTouchedRanges) {
            if (range->lastUse < frame) range->lastUse = frame;
        }
        return;
    }
    for (auto& [_, range] : ranges) range.servedCached = false;
    cachedTouchedRanges.clear();
    auto it = ranges.begin();
    for (const auto& [address, end] : starts) {
        while (it != ranges.end() && it->second.end <= address) ++it;
        if (it == ranges.end()) break;
        if (it->first <= address) {
            it->second.lastUse = std::max(it->second.lastUse, frame);
            if (!it->second.servedCached) {
                it->second.servedCached = true;
                cachedTouchedRanges.push_back(&it->second);
            }
        }
    }
    cachedRangesVersion = rangesVersion;
    cachedStartsVersion = startsVersion;
}

std::size_t Residency::RemoveUnboundInside(std::uint64_t address, std::uint64_t size) {
    static const bool countsUnbinds = std::getenv("APS5_RECODE_UNBOUND_REMOVALS_UNBIND") != nullptr;
    std::lock_guard lock(mutex);
    const auto end = size > std::numeric_limits<std::uint64_t>::max() - address ? std::numeric_limits<std::uint64_t>::max() : address + size;
    std::size_t removed = 0;
    for (auto it = ranges.lower_bound(address); it != ranges.end() && it->first < end;) {
        if (it->second.end > end || it->second.heldChunks != 0) {
            ++it;
            continue;
        }
        ++removals;
        if (countsUnbinds) unbinds.fetch_add(1, std::memory_order_acq_rel);
        it = ranges.erase(it);
        ++removed;
    }
    if (removed != 0) {
        cachedTouchedRanges.clear();
        ++rangesVersion;
        cachedRangesVersion = 0;
    }
    return removed;
}

std::vector<GuestSpan> Residency::Evict(std::uint64_t frame) {
    std::vector<GuestSpan> evicted;
    std::lock_guard lock(mutex);
    while (budget != 0 && boundBytes > budget) {
        auto oldest = ranges.end();
        for (auto it = ranges.begin(); it != ranges.end(); ++it) {
            if (it->second.heldChunks == 0 || it->second.lastUse >= frame) continue;
            if (keep != nullptr && keep(it->first, it->second.end - it->first)) continue;
            if (oldest == ranges.end() || it->second.lastUse < oldest->second.lastUse) oldest = it;
        }
        if (oldest == ranges.end()) break;
        if (!release(oldest->second)) break;
        ++evictedCount;
        unbinds.fetch_add(1, std::memory_order_acq_rel);
        evicted.push_back({oldest->first, oldest->second.end - oldest->first});
    }
    return evicted;
}

Residency::PoolUse Residency::Pools() const {
    std::lock_guard lock(mutex);
    PoolUse use;
    for (std::uint32_t pool = 0; pool < poolFree.size(); ++pool) {
        if (poolFree[pool].capacity() == 0u) continue;
        const auto kind = pool < poolImages.size() && poolImages[pool] != 0u ? 1u : 0u;
        const auto available = poolFree[pool].size();
        use.pools[kind]++;
        use.freeChunks[kind] += available;
        use.byFill[kind][std::min<std::size_t>((PoolChunks - available) * 4u / PoolChunks, 3u)]++;
    }
    return use;
}

std::uint64_t Residency::IdleBytes(std::uint64_t frame) const {
    std::lock_guard lock(mutex);
    std::uint64_t bytes = 0;
    for (const auto& [origin, range] : ranges) {
        if (range.lastUse < frame) bytes += range.heldChunks * ChunkBytes;
    }
    return bytes;
}

std::uint64_t Residency::BoundWithin(const std::vector<GuestSpan>& merged) const {
    std::lock_guard lock(mutex);
    std::uint64_t bytes = 0;
    for (const auto& [chunk, held] : bound) {
        const auto after = std::upper_bound(merged.begin(), merged.end(), chunk, [](std::uint64_t address, const GuestSpan& span) { return address < span.address; });
        if (after != merged.begin() && chunk - std::prev(after)->address < std::prev(after)->size) bytes += ChunkBytes;
    }
    return bytes;
}

std::vector<GuestSpan> Residency::ReleaseChunks(const std::vector<GuestSpan>& spans, const std::vector<GuestSpan>& excluded) {
    std::vector<GuestSpan> released;
    std::lock_guard lock(mutex);
    const auto kept = [&](std::uint64_t chunk) {
        const auto after = std::upper_bound(excluded.begin(), excluded.end(), chunk, [](std::uint64_t address, const GuestSpan& span) { return address < span.address; });
        if (after != excluded.end() && after->address < chunk + ChunkBytes) return true;
        return after != excluded.begin() && chunk - std::prev(after)->address < std::prev(after)->size;
    };
    for (const auto& span : spans) {
        if (span.size < ChunkBytes || span.address > std::numeric_limits<std::uint64_t>::max() - span.size) continue;
        const auto end = span.address + span.size;
        auto it = ranges.upper_bound(span.address);
        if (it != ranges.begin() && std::prev(it)->second.end > span.address) --it;
        for (; it != ranges.end() && it->first < end; ++it) {
            auto& range = it->second;
            const auto from = std::max(span.address, it->first);
            const auto to = std::min(end, range.end);
            if (range.heldChunks == 0 || to <= from) continue;
            const auto first = static_cast<std::size_t>((from - range.origin + ChunkBytes - 1) / ChunkBytes);
            const auto last = std::min(static_cast<std::size_t>((to - range.origin) / ChunkBytes), range.held.size());
            std::vector<ChunkBind> binds;
            for (auto index = first; index < last; ++index) {
                if (!range.held[index]) continue;
                const auto chunk = range.origin + index * ChunkBytes;
                if (kept(chunk)) continue;
                const auto found = bound.find(chunk);
                if (found == bound.end() || found->second.holders != 1u) continue;
                binds.push_back({chunk - segmentBase(chunk), found->second.chunk, false});
            }
            if (binds.empty()) continue;
            const auto* segment = segmentOf(range.origin);
            if (segment == nullptr || !device.Bind(segment->handle, binds)) {
                if (!released.empty()) {
                    trimPools();
                    unbinds.fetch_add(1, std::memory_order_acq_rel);
                }
                return released;
            }
            for (const auto& bind : binds) {
                const auto chunk = segmentBase(range.origin) + bind.offset;
                range.held[(chunk - range.origin) / ChunkBytes] = false;
                --range.heldChunks;
                put(bind.chunk);
                bound.erase(chunk);
                if (!released.empty() && released.back().address + released.back().size == chunk) released.back().size += ChunkBytes;
                else released.push_back({chunk, ChunkBytes});
            }
            boundBytes -= binds.size() * ChunkBytes;
        }
    }
    if (!released.empty()) {
        trimPools();
        unbinds.fetch_add(1, std::memory_order_acq_rel);
    }
    return released;
}

void Residency::SetBudget(std::uint64_t bytes) {
    std::lock_guard lock(mutex);
    budget = bytes;
}

void Residency::SetKeep(Keep next) {
    std::lock_guard lock(mutex);
    keep = next;
}

ResidencyCounts Residency::Counts() const {
    std::shared_lock lock(mutex);
    return {ranges.size(), livePools, boundBytes, budget, boundCount, evictedCount, refusedCount, sharedPages, segments.size(), removals, sharedChunks, gapRanges};
}

}
