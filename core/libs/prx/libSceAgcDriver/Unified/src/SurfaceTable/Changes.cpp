#include "prx/libSceAgcDriver/Unified/src/SurfaceTable/Shared.hpp"

namespace AgcDriver::Unified::Images {

void SurfaceTable::MarkGpuWritten(Surface& surface) {
    std::lock_guard lock(mutex);
    if (!surface.gpuNewer) {
        if (const auto found = surfaces.find(surface.key); found != surfaces.end() && found->second.get() == &surface) {
            newer.push_back(found->second);
            newerFlatDirty = true;
            newerFilter.InvalidateLocked();
            newerCount.store(newer.size(), std::memory_order_release);
        }
        watchLife("GPU write", surface);
    }
    surface.state = State::Ready;
    surface.refreshing = false;
    surface.gpuNewer = true;
    surface.speculative = false;
    surface.stamp = shared.Serial();
    surface.imageStamp = gpuWrites.Serial();
    counts.ownWrites++;
    if (surface.readyGeneration != surface.generation) {
        surface.readyGeneration = surface.generation;
        NoteReadyImage({surface.key.address, false, surface.key.format, surface.key.width, surface.key.height});
    }
    if (surface.mirrorStale) return;
    if (const auto found = surfaces.find(surface.key); found != surfaces.end() && found->second.get() == &surface) {
        surface.mirrorStale = true;
        std::lock_guard staleLock(staleMutex);
        stale.emplace(surface.key.address, found->second);
        staleFlatDirty = true;
        staleFilter.InvalidateLocked();
        staleSpan = std::max(staleSpan, surface.key.bytes);
        staleCount.store(stale.size(), std::memory_order_release);
    }
}

void SurfaceTable::ClearGpuNewer(Surface& surface) {
    std::lock_guard lock(mutex);
    if (surface.gpuNewer) {
        watchLife("GPU-newer cleared", surface);
        newerFlatDirty = true;
        newerFilter.InvalidateLocked();
    }
    surface.gpuNewer = false;
    dropStale(surface);
}

void SurfaceTable::MarkWrittenBack(Surface& surface) {
    std::lock_guard lock(mutex);
    dropStale(surface);
}

void SurfaceTable::dropStale(Surface& surface) {
    if (!surface.mirrorStale) return;
    surface.mirrorStale = false;
    std::lock_guard staleLock(staleMutex);
    const auto [begin, end] = stale.equal_range(surface.key.address);
    for (auto it = begin; it != end; ++it) {
        if (it->second.get() == &surface) {
            stale.erase(it);
            staleFlatDirty = true;
            staleFilter.InvalidateLocked();
            break;
        }
    }
    staleCount.store(stale.size(), std::memory_order_release);
}

std::vector<std::shared_ptr<Surface>> SurfaceTable::StaleOverlapping(std::uint64_t address, std::uint64_t bytes) const {
    std::vector<std::shared_ptr<Surface>> found;
    if (staleCount.load(std::memory_order_acquire) == 0u || bytes == 0u) return found;
    std::lock_guard staleLock(staleMutex);
    if (stale.empty()) return found;
    const auto end = address + bytes;
    for (auto at = stale.lower_bound(address > staleSpan ? address - staleSpan : 0u); at != stale.end() && at->first < end; ++at) {
        const auto& surface = at->second;
        if (surface->key.address + surface->key.bytes > address) found.push_back(surface);
    }
    return found;
}

void SurfaceTable::rebuildStaleFlatLocked() const {
    if (!staleFlatDirty) return;
    staleFlat.clear();
    staleFlat.reserve(stale.size());
    std::uint64_t maxEnd = 0u;
    for (const auto& [addr, surface] : stale) {
        const auto sEnd = addr <= std::numeric_limits<std::uint64_t>::max() - surface->key.bytes ? addr + surface->key.bytes : std::numeric_limits<std::uint64_t>::max();
        maxEnd = std::max(maxEnd, sEnd);
        staleFlat.push_back({addr, sEnd, maxEnd, &surface});
    }
    staleFlatDirty = false;
    staleFilter.PublishLocked(staleFlat);
}

void SurfaceTable::rebuildNewerFlatLocked() const {
    if (!newerFlatDirty) return;
    newerFlat.clear();
    newerFlat.reserve(newer.size());
    for (const auto& surface : newer) {
        if (surface == nullptr || !surface->seeded || surface->retired || !surface->gpuNewer) continue;
        const auto sBegin = surface->key.address;
        const auto sEnd = sBegin <= std::numeric_limits<std::uint64_t>::max() - surface->key.bytes ? sBegin + surface->key.bytes : std::numeric_limits<std::uint64_t>::max();
        newerFlat.push_back({sBegin, sEnd, 0u, &surface});
    }
    std::sort(newerFlat.begin(), newerFlat.end(), [](const StaleSpan& a, const StaleSpan& b) { return a.begin < b.begin; });
    std::uint64_t maxEnd = 0u;
    for (auto& span : newerFlat) {
        maxEnd = std::max(maxEnd, span.end);
        span.prefixMaxEnd = maxEnd;
    }
    newerFlatDirty = false;
    newerFilter.PublishLocked(newerFlat);
}

std::vector<std::shared_ptr<Surface>> SurfaceTable::StaleOverlappingIn(std::span<const std::pair<std::uint64_t, std::uint64_t>> ranges) const {
    std::vector<std::shared_ptr<Surface>> found;
    if (staleCount.load(std::memory_order_acquire) == 0u || ranges.empty()) return found;
    if (staleFilter.DefinitivelyEmptyFor(ranges)) return found;
    std::lock_guard staleLock(staleMutex);
    rebuildStaleFlatLocked();
    if (staleFlat.empty()) return found;
    const std::uint64_t staleMin = staleFlat.front().begin;
    const std::uint64_t staleMaxEnd = staleFlat.back().prefixMaxEnd;
    const bool smallFlat = staleFlat.size() <= 32u;
    for (const auto& [address, bytes] : ranges) {
        if (bytes == 0u) continue;
        const auto end = address <= std::numeric_limits<std::uint64_t>::max() - bytes ? address + bytes : std::numeric_limits<std::uint64_t>::max();
        if (end <= staleMin || address >= staleMaxEnd) continue;
        auto it = smallFlat
            ? staleFlat.begin()
            : std::upper_bound(staleFlat.begin(), staleFlat.end(), address, [](std::uint64_t value, const StaleSpan& span) { return value < span.prefixMaxEnd; });
        for (; it != staleFlat.end() && it->begin < end; ++it) {
            if (it->end > address && std::ranges::none_of(found, [&](const auto& held) { return held == *it->surface; })) found.push_back(*it->surface);
        }
    }
    return found;
}

std::vector<std::shared_ptr<Surface>> SurfaceTable::GpuNewerOverlappingIn(std::span<const std::pair<std::uint64_t, std::uint64_t>> ranges) const {
    std::vector<std::shared_ptr<Surface>> found;
    if (newerCount.load(std::memory_order_acquire) == 0u || ranges.empty()) return found;
    if (newerFilter.DefinitivelyEmptyFor(ranges)) return found;
    std::lock_guard lock(mutex);
    if (newer.empty()) return found;
    rebuildNewerFlatLocked();
    if (newerFlat.empty()) return found;
    const std::uint64_t newerMin = newerFlat.front().begin;
    const std::uint64_t newerMaxEnd = newerFlat.back().prefixMaxEnd;
    const bool smallFlat = newerFlat.size() <= 32u;
    const bool multiRange = ranges.size() > 1u;
    for (const auto& [address, bytes] : ranges) {
        if (bytes == 0u) continue;
        const auto end = address <= std::numeric_limits<std::uint64_t>::max() - bytes ? address + bytes : std::numeric_limits<std::uint64_t>::max();
        if (end <= newerMin || address >= newerMaxEnd) continue;
        auto it = smallFlat
            ? newerFlat.begin()
            : std::upper_bound(newerFlat.begin(), newerFlat.end(), address, [](std::uint64_t value, const StaleSpan& span) { return value < span.prefixMaxEnd; });
        while (it != newerFlat.end() && it->begin < end) {
            if (const auto& surface = *it->surface; it->end > address && surface->seeded && !surface->retired && surface->gpuNewer) {
                if (!multiRange || std::ranges::find(found, surface) == found.end()) found.push_back(surface);
            }
            ++it;
        }
    }
    return found;
}

bool SurfaceTable::HasStaleOverlapping(std::span<const std::pair<std::uint64_t, std::uint64_t>> ranges) const {
    if (staleCount.load(std::memory_order_acquire) == 0u || ranges.empty()) return false;
    const auto verdict = staleFilter.Query(ranges);
    if (verdict != SpanBloomFilter::Verdict::Unknown) return verdict == SpanBloomFilter::Verdict::Hit;
    std::lock_guard staleLock(staleMutex);
    rebuildStaleFlatLocked();
    if (staleFlat.empty()) return false;
    const std::uint64_t staleMin = staleFlat.front().begin;
    const std::uint64_t staleMaxEnd = staleFlat.back().prefixMaxEnd;
    const bool smallFlat = staleFlat.size() <= 32u;
    for (const auto& [address, bytes] : ranges) {
        if (bytes == 0u) continue;
        const auto end = address <= std::numeric_limits<std::uint64_t>::max() - bytes ? address + bytes : std::numeric_limits<std::uint64_t>::max();
        if (end <= staleMin || address >= staleMaxEnd) continue;
        auto it = smallFlat
            ? staleFlat.begin()
            : std::upper_bound(staleFlat.begin(), staleFlat.end(), address, [](std::uint64_t value, const StaleSpan& span) { return value < span.prefixMaxEnd; });
        for (; it != staleFlat.end() && it->begin < end; ++it) {
            if (it->end > address) return true;
        }
    }
    return false;
}

bool SurfaceTable::HasGpuNewerOverlapping(std::span<const std::pair<std::uint64_t, std::uint64_t>> ranges) const {
    if (newerCount.load(std::memory_order_acquire) == 0u || ranges.empty()) return false;
    const auto verdict = newerFilter.Query(ranges);
    if (verdict != SpanBloomFilter::Verdict::Unknown) return verdict == SpanBloomFilter::Verdict::Hit;
    std::lock_guard lock(mutex);
    if (newer.empty()) return false;
    rebuildNewerFlatLocked();
    if (newerFlat.empty()) return false;
    const std::uint64_t newerMin = newerFlat.front().begin;
    const std::uint64_t newerMaxEnd = newerFlat.back().prefixMaxEnd;
    const bool smallFlat = newerFlat.size() <= 32u;
    for (const auto& [address, bytes] : ranges) {
        if (bytes == 0u) continue;
        const auto end = address <= std::numeric_limits<std::uint64_t>::max() - bytes ? address + bytes : std::numeric_limits<std::uint64_t>::max();
        if (end <= newerMin || address >= newerMaxEnd) continue;
        auto it = smallFlat
            ? newerFlat.begin()
            : std::upper_bound(newerFlat.begin(), newerFlat.end(), address, [](std::uint64_t value, const StaleSpan& span) { return value < span.prefixMaxEnd; });
        for (; it != newerFlat.end() && it->begin < end; ++it) {
            if (const auto& surface = *it->surface; it->end > address && surface->seeded && !surface->retired && surface->gpuNewer) return true;
        }
    }
    return false;
}

bool SurfaceTable::ChangedSinceWrite(const Surface& surface) const {
    std::lock_guard lock(mutex);
    const auto owner = OwnerOf(surface);
    if (shared.ChangedSincePrecise(surface.key.address, surface.key.bytes, surface.stamp, owner)) return true;
    std::uintptr_t writer = 0;
    if (!gpuWrites.ChangedSincePrecise(surface.key.address, surface.key.bytes, surface.imageStamp, owner, &writer)) return false;
    return writer != Events::TargetOwner;
}

bool SurfaceTable::ChangedOnlyByCpuSinceWrite(const Surface& surface) const {
    std::lock_guard lock(mutex);
    const auto owner = OwnerOf(surface);
    std::uintptr_t writer = 0;
    if (shared.ChangedSincePrecise(surface.key.address, surface.key.bytes, surface.stamp, owner, &writer) && writer != 0u && writer != owner) return false;
    writer = 0;
    return !gpuWrites.ChangedSincePrecise(surface.key.address, surface.key.bytes, surface.imageStamp, owner, &writer) || writer == Events::TargetOwner;
}

bool SurfaceTable::ChangedOnlyByLiveRecords(const Surface& surface) const {
    std::lock_guard lock(mutex);
    if (shared.ChangedWithoutOwnerSince(surface.key.address, surface.key.bytes, surface.stamp) || gpuWrites.ChangedWithoutOwnerSince(surface.key.address, surface.key.bytes, surface.imageStamp)) return false;
    const auto own = OwnerOf(surface);
    const auto live = [&](std::uintptr_t owner) {
        if (owner == 0u || owner == own) return owner == own;
        for (const auto& [key, other] : surfaces) {
            if (OwnerOf(*other) == owner) return !other->retired && other->gpuNewer;
        }
        return false;
    };
    const auto sharedOwner = shared.ChangedOwner(surface.key.address, surface.key.bytes, surface.stamp);
    const auto writeOwner = gpuWrites.ChangedOwner(surface.key.address, surface.key.bytes, surface.imageStamp);
    return (sharedOwner == 0u || live(sharedOwner)) && (writeOwner == 0u || writeOwner == Events::TargetOwner || live(writeOwner));
}

bool SurfaceTable::ChangedWithoutOwnerSinceWrite(const Surface& surface) const {
    std::lock_guard lock(mutex);
    return shared.ChangedWithoutOwnerSince(surface.key.address, surface.key.bytes, surface.stamp) || gpuWrites.ChangedWithoutOwnerSince(surface.key.address, surface.key.bytes, surface.imageStamp);
}

void SurfaceTable::Touch(Surface& surface) {
    std::lock_guard lock(mutex);
    surface.used = ++clock;
}

bool SurfaceTable::RefreshIfChanged(const std::shared_ptr<Surface>& surface) {
    if (surface == nullptr) return false;
    {
        std::shared_lock lock(mutex);
        if (surface->retired || surface->gpuNewer || surface->mirrorStale || surface->state != State::Ready) return false;
        if (!shared.ChangedSince(surface->key.address, surface->key.bytes, surface->stamp, OwnerOf(*surface))) return false;
    }
    std::lock_guard lock(mutex);
    if (surface->retired || surface->gpuNewer || surface->mirrorStale || surface->state != State::Ready) return false;
    const auto serial = shared.SettledSerial();
    if (!shared.ChangedSince(surface->key.address, surface->key.bytes, surface->stamp, OwnerOf(*surface))) return false;
    if (surface->speculative && !shared.ChangedByCpuSince(surface->key.address, surface->key.bytes, surface->stamp)) {
        surface->stamp = serial;
        return false;
    }
    if (!shared.ChangedSincePrecise(surface->key.address, surface->key.bytes, surface->stamp, OwnerOf(*surface))) {
        surface->stamp = serial;
        return false;
    }
    if (watchesLife()) watchLife("refresh refills from memory", *surface, changeOf(*surface));
    surface->state = State::Pending;
    surface->refreshing = true;
    queueWorkLocked(surface);
    counts.stale++;
    return true;
}

std::string SurfaceTable::ChangeOf(const Surface& surface) const {
    std::lock_guard lock(mutex);
    return changeOf(surface);
}

std::string SurfaceTable::changeOf(const Surface& surface) const {
    const auto own = OwnerOf(surface);
    const auto describe = [&](const char* log, std::uintptr_t owner) {
        std::string text = std::string(log) + " owner " + (owner == 0u ? std::string("none (CPU or untracked)") : std::to_string(owner));
        for (const auto& [key, other] : surfaces) {
            if (OwnerOf(*other) != owner || owner == 0u) continue;
            char held[160];
            std::snprintf(held, sizeof(held), ": record 0x%llx+0x%llx %ux%u depth %u mips %u format %u dimension %u%s", static_cast<unsigned long long>(key.address), static_cast<unsigned long long>(key.bytes), key.width, key.height, key.depth, key.mips, key.format, key.dimension, other->retired ? " (retired)" : "");
            return text + held;
        }
        return text + (owner == own ? ": itself" : ": not a live record");
    };
    if (shared.ChangedSince(surface.key.address, surface.key.bytes, surface.stamp, own)) {
        auto text = describe("shared", shared.ChangedOwner(surface.key.address, surface.key.bytes, surface.stamp));
        if (const auto* source = shared.SourceWithoutOwner(surface.key.address, surface.key.bytes, surface.stamp); source != nullptr) text += std::string("; ownerless change by ") + source;
        return text;
    }
    if (gpuWrites.ChangedSince(surface.key.address, surface.key.bytes, surface.imageStamp, own)) return describe("gpu writes", gpuWrites.ChangedOwner(surface.key.address, surface.key.bytes, surface.imageStamp));
    return "unchanged";
}

}
