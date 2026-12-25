#include "prx/libSceAgcDriver/Unified/include/ResidentUploads.hpp"
#include "prx/libSceAgcDriver/Unified/include/GpuWritten.hpp"
#include "prx/libSceAgcDriver/Unified/include/MemoryCore.hpp"
#include "prx/libSceAgcDriver/Execution/include/GuestMemory.hpp"
#include "prx/libc/include/GuestAllocations.hpp"
#if defined(__linux__)
#include <sys/uio.h>
#include <unistd.h>
#endif
#include <algorithm>
#include <array>
#include <cstring>
#include <iterator>
#include <thread>
#include <utility>

namespace AgcDriver::Unified {

ResidentUploads::ResidentUploads(Residency& residency, Committed committed, const GpuWritten* written) : residency(residency), committed(committed), written(written) {}

void ResidentUploads::SetView(View next) {
    std::lock_guard lock(mutex);
    view = next;
}

void ResidentUploads::SetAccessible(Accessible next) {
    std::lock_guard lock(mutex);
    accessible = next;
}

namespace {

using Intervals = std::map<std::uint64_t, std::uint64_t>;

void subtract(Intervals& ranges, std::uint64_t begin, std::uint64_t end) {
    auto it = ranges.lower_bound(begin);
    if (it != ranges.begin() && std::prev(it)->second > begin) --it;
    while (it != ranges.end() && it->first < end) {
        const auto [first, last] = *it;
        it = ranges.erase(it);
        if (first < begin) ranges.emplace(first, begin);
        if (last > end) ranges.emplace(end, last);
    }
}

void includeRange(Intervals& ranges, std::uint64_t begin, std::uint64_t end) {
    auto it = ranges.lower_bound(begin);
    if (it != ranges.begin() && std::prev(it)->second >= begin) --it;
    while (it != ranges.end() && it->first <= end) {
        begin = std::min(begin, it->first);
        end = std::max(end, it->second);
        it = ranges.erase(it);
    }
    ranges.emplace_hint(it, begin, end);
}

bool overlapsAny(const Intervals& ranges, std::uint64_t begin, std::uint64_t end) {
    if (ranges.empty()) return false;
    const auto it = ranges.lower_bound(begin);
    if (it != ranges.end() && it->first < end) return true;
    return it != ranges.begin() && std::prev(it)->second > begin;
}

void removeDeferred(std::vector<FlatUpload>& pending, const Intervals& deferred) {
    std::vector<FlatUpload> kept;
    kept.reserve(pending.size());
    for (const auto& item : pending) {
        auto cursor = item.guest;
        const auto stop = cursor + item.dataSize;
        auto it = deferred.lower_bound(cursor);
        if (it != deferred.begin() && std::prev(it)->second > cursor) --it;
        const auto keep = [&](std::uint64_t end) {
            if (cursor >= end) return;
            const auto offset = cursor - item.guest;
            kept.push_back({item.handle, item.offset + offset, cursor, item.dataOffset + offset, end - cursor});
        };
        for (; it != deferred.end() && it->first < stop; ++it) {
            keep(it->first);
            cursor = it->second;
        }
        keep(stop);
    }
    pending.swap(kept);
}

bool readBytes(std::byte* destination, const std::byte* source, std::size_t bytes) {
#ifdef _WIN32
    return MemoryCore::TryCopyGuest(reinterpret_cast<std::uintptr_t>(source), destination, bytes);
#elif defined(__linux__)
    iovec local{destination, bytes};
    iovec remote{const_cast<std::byte*>(source), bytes};
    return ::process_vm_readv(::getpid(), &local, 1, &remote, 1, 0) == static_cast<ssize_t>(bytes);
#else
    std::memcpy(destination, source, bytes);
    return true;
#endif
}

bool allocationsUnchanged(std::uint64_t address, std::size_t bytes, std::uint64_t generation, std::uint64_t genAfter, std::uint64_t mapping, std::uint64_t mapAfter) {
    if (mapping != mapAfter && !GuestAllocations::GuestAllocationsMappingUnchanged_nid_no_patch(address, bytes, mapping, mapAfter)) return false;
    if (generation == genAfter) return true;
    thread_local std::vector<std::pair<std::uint64_t, std::uint64_t>> spans;
    spans.clear();
    std::uint64_t observed = genAfter;
    if (!GuestAllocations::GuestAllocationsChangesSince_nid_no_patch(generation, spans, observed)) return false;
    const auto end = address + bytes;
    for (const auto& [begin, stop] : spans) {
        if (begin < end && stop > address) return false;
    }
    return true;
}

}

bool ResidentUploads::copy(std::byte* destination, std::uint64_t address, std::size_t bytes) const {
    GuestMemory::GuardRead(address, bytes);
    const auto resolve = [&] { return view ? view(address, bytes) : reinterpret_cast<const std::byte*>(address); };
    constexpr int MaxAttempts = 4;
    for (int attempt = 0; attempt < MaxAttempts; ++attempt) {
        const auto generation = GuestAllocations::GuestAllocationsGeneration_nid_postfix();
        const auto mapping = GuestAllocations::GuestAllocationsMapGeneration_nid_postfix();
        const auto* source = resolve();
        if (source == nullptr || !readBytes(destination, source, bytes)) return false;
        const auto* sourceAfter = resolve();
        if (source != sourceAfter) return false;
        const auto genAfter = GuestAllocations::GuestAllocationsGeneration_nid_postfix();
        const auto mapAfter = GuestAllocations::GuestAllocationsMapGeneration_nid_postfix();
        if (allocationsUnchanged(address, bytes, generation, genAfter, mapping, mapAfter)) return true;
        if (attempt + 1 < MaxAttempts) std::this_thread::yield();
    }
    return false;
}

void ResidentUploads::snapshot(std::uint64_t address, std::uint64_t size, bool full, bool retry) {
    std::uint64_t covered = 0;
    bool failed = false;
    for (const auto& piece : residency.ResidentPieces(address, size)) {
        const auto cursor = piece.guest;
        const auto stop = cursor + piece.device.bytes;
        const auto len = static_cast<std::size_t>(stop - cursor);
        const bool whole = !committed || (accessible && accessible(reinterpret_cast<const void*>(cursor), len, false));
        auto dataOffset = pendingBytes.Size();
        auto base = cursor;
        auto* dst = full || whole ? pendingBytes.Allocate(len) : nullptr;
        auto run = cursor;
        const auto stage = [&](std::uint64_t first, std::uint64_t end) {
            if (first == end) return;
            const auto bytes = static_cast<std::size_t>(end - first);
            const auto offset = first - cursor;
            pending.push_back({piece.device.handle, piece.device.offset + offset, first, dataOffset + (first - base), bytes});
            if (busy && full && !whole) busy->ForgetBusy(first, bytes);
            else if (busy) busy->StageBusy(first, {dst + (first - base), bytes});
            if (full) {
                ++counts.fullUploads;
                counts.fullBytes += bytes;
            } else {
                ++counts.dirtyUploads;
                counts.dirtyBytes += bytes;
            }
            covered += bytes;
        };
        const auto append = [&](std::uint64_t end) {
            auto at = run;
            if (retry && written && at < end) {
                for (const auto& gpu : written->In(at, end - at)) {
                    stage(at, gpu.begin);
                    at = gpu.end;
                }
            }
            stage(at, end);
        };
        const auto gap = [&](std::uint64_t first, std::uint64_t last, bool owed) {
            if (first == last) return;
            if (full && !owed) {
                std::memset(dst + (first - cursor), 0, last - first);
                return;
            }
            append(first);
            run = last;
            if (owed) {
                if (busy) busy->ForgetBusy(first, last - first);
                failed = true;
                includeRange(deferred, first, last);
            }
        };
        const auto read = [&](std::uint64_t first, std::uint64_t last) {
            if (!whole && !full) {
                base = first;
                dataOffset = pendingBytes.Size();
                dst = pendingBytes.Allocate(last - first);
            }
            if (!due.empty()) {
                subtract(due, first, last);
                invalidateIntervalsLocked();
            }
            if (!deferred.empty()) subtract(deferred, first, last);
            if (copy(dst + (first - base), first, last - first)) return;
            for (auto at = first; at < last;) {
                const auto next = at + std::min(last - at, PageBytes - at % PageBytes);
                if ((at == first && next == last) || !copy(dst + (at - base), at, next - at)) gap(at, next, true);
                at = next;
            }
        };
        if (whole) {
            read(cursor, stop);
        } else {
            auto at = cursor;
            for (const auto& [from, to] : committed(cursor, len, false)) {
                gap(at, from, retry);
                read(from, to);
                if (!full) {
                    append(to);
                    run = to;
                }
                at = to;
            }
            gap(at, stop, retry);
        }
        append(stop);
    }
    counts.skippedBytes += size - covered;
    if (failed && !retry && !pending.empty()) {
        removeDeferred(pending, deferred);
        invalidateIntervalsLocked();
    }
    if (pending.empty()) pendingBytes.Clear();
    else pendingBytes.Truncate(pending.back().dataOffset + pending.back().dataSize);
}

bool ResidentUploads::snapshotRuns(std::span<const DirtyRange> runs) {
    const auto begin = runs.front().address;
    const auto end = runs.back().address + runs.back().size;
    const auto bytes = static_cast<std::size_t>(end - begin);
    if (overlapsAny(due, begin, end) || overlapsAny(deferred, begin, end)) return false;
    const auto pieces = residency.ResidentPieces(begin, bytes);
    if (pieces.empty()) {
        for (const auto& run : runs) counts.skippedBytes += run.size;
        return true;
    }
    if (pieces.size() != 1u || pieces[0].guest != begin || pieces[0].device.bytes != bytes) return false;
    if (committed && !(accessible && accessible(reinterpret_cast<const void*>(begin), bytes, false))) return false;
    alignas(64) std::array<std::byte, PageBytes> page;
    if (!copy(page.data(), begin, bytes)) return false;
    for (const auto& run : runs) {
        const auto offset = run.address - begin;
        const auto size = static_cast<std::size_t>(run.size);
        const auto dataOffset = pendingBytes.Size();
        std::memcpy(pendingBytes.Allocate(size), page.data() + offset, size);
        pending.push_back({pieces[0].device.handle, pieces[0].device.offset + offset, run.address, dataOffset, size});
        counts.dirtyBytes += size;
    }
    counts.dirtyUploads += runs.size();
    if (busy) busy->StageBusy(begin, {page.data(), static_cast<std::size_t>(runs.front().size)});
    return true;
}

void ResidentUploads::retryDue() {
    if (due.empty()) return;
    Intervals ranges;
    ranges.swap(due);
    invalidateIntervalsLocked();
    for (const auto& [first, last] : ranges) {
        auto at = first;
        if (written) {
            for (const auto& gpu : written->In(first, last - first)) {
                if (at < gpu.begin) snapshot(at, gpu.begin - at, false, true);
                at = gpu.end;
            }
        }
        if (at < last) snapshot(at, last - at, false, true);
    }
}

void ResidentUploads::NoteDirty(std::span<const DirtyRange> ranges) {
    std::lock_guard lock(mutex);
    for (std::size_t at = 0; at < ranges.size();) {
        const auto runs = ranges.subspan(at, SamePageRuns(ranges.subspan(at)));
        at += runs.size();
        if (runs.size() > 1u && snapshotRuns(runs)) continue;
        for (const auto& range : runs) {
            if (range.size != 0) snapshot(range.address, range.size, false);
        }
    }
}

void ResidentUploads::NoteDirtyUnlessWrittenAfter(std::span<const DirtyRange> ranges, std::uint64_t writtenSeq) {
    std::lock_guard lock(mutex);
    std::size_t single = 0;
    for (std::size_t at = 0; at < ranges.size(); ++at) {
        if (at >= single) {
            const auto runs = ranges.subspan(at, SamePageRuns(ranges.subspan(at)));
            const auto begin = runs.front().address;
            const auto bytes = runs.back().address + runs.back().size - begin;
            if (runs.size() > 1u && (written == nullptr || written->InAfter(begin, bytes, writtenSeq).empty()) && snapshotRuns(runs)) {
                at += runs.size() - 1u;
                continue;
            }
            single = at + runs.size();
        }
        const auto& range = ranges[at];
        if (range.size == 0) continue;
        if (written == nullptr) {
            snapshot(range.address, range.size, false);
            continue;
        }
        const auto newer = written->InAfter(range.address, range.size, writtenSeq);
        if (newer.empty()) {
            snapshot(range.address, range.size, false);
            continue;
        }
        auto cursor = range.address;
        const auto stop = range.address + range.size;
        for (const auto& gpu : newer) {
            if (gpu.begin > cursor) snapshot(cursor, gpu.begin - cursor, false);
            cursor = std::max(cursor, gpu.end);
        }
        if (cursor < stop) snapshot(cursor, stop - cursor, false);
    }
}

bool ResidentUploads::Prepare(std::uint64_t address, std::uint64_t size, std::uint64_t frame) {
    if (size == 0) return true;
    std::lock_guard lock(mutex);
    const auto pieces = residency.Covering(address, size);
    if (pieces.empty()) return false;
    for (const auto& piece : pieces) {
        for (const auto& span : residency.MakeResident(piece.address, piece.size, frame)) snapshot(span.address, span.size, true);
    }
    return residency.Translate(address, size).has_value();
}

bool ResidentUploads::PrepareFilled(std::uint64_t address, std::uint64_t size, std::uint64_t frame) {
    if (size == 0) return true;
    std::lock_guard lock(mutex);
    const auto pieces = residency.Covering(address, size);
    if (pieces.empty()) return false;
    for (const auto& piece : pieces) static_cast<void>(residency.MakeResident(piece.address, piece.size, frame));
    return residency.Translate(address, size).has_value();
}

std::vector<PendingUpload> ResidentUploads::Take() {
    std::lock_guard lock(mutex);
    retryDue();
    std::vector<PendingUpload> taken;
    taken.reserve(pending.size());
    const auto* data = pendingBytes.Data();
    for (const auto& item : pending) {
        std::vector<std::byte> bytes(item.dataSize);
        if (item.dataSize != 0u) std::memcpy(bytes.data(), data + item.dataOffset, item.dataSize);
        taken.push_back(PendingUpload{item.handle, item.offset, item.guest, std::move(bytes)});
    }
    pending.clear();
    pendingBytes.Clear();
    invalidateIntervalsLocked();
    return taken;
}

void ResidentUploads::TakeFlat(std::vector<FlatUpload>& outUploads, UploadByteSlab& outBytes) {
    outUploads.clear();
    outBytes.Clear();
    std::lock_guard lock(mutex);
    retryDue();
    outUploads.swap(pending);
    std::swap(outBytes, pendingBytes);
    invalidateIntervalsLocked();
}

void ResidentUploads::invalidateIntervalsLocked() const {
    pendingIntervalsDirty = true;
    pendingIndexed = 0;
}

void ResidentUploads::ensureIntervalsLocked() const {
    if (!pendingIntervalsDirty && pendingIndexed == pending.size()) return;
    if (pendingIntervalsDirty) {
        pendingIntervals.clear();
        pendingIntervals.reserve(due.size() + pending.size());
        for (const auto& [first, last] : due) {
            if (last > first) pendingIntervals.emplace_back(first, last);
        }
        for (const auto& item : pending) {
            if (item.dataSize != 0u) pendingIntervals.emplace_back(item.guest, item.guest + item.dataSize);
        }
        pendingIntervalsDirty = false;
    } else {
        for (std::size_t i = pendingIndexed; i < pending.size(); ++i) {
            const auto& item = pending[i];
            if (item.dataSize != 0u) pendingIntervals.emplace_back(item.guest, item.guest + item.dataSize);
        }
    }
    pendingIndexed = pending.size();
    if (pendingIntervals.size() > 1u) {
        std::sort(pendingIntervals.begin(), pendingIntervals.end());
        std::size_t out = 0;
        for (const auto& span : pendingIntervals) {
            if (out != 0u && span.first <= pendingIntervals[out - 1u].second) {
                pendingIntervals[out - 1u].second = std::max(pendingIntervals[out - 1u].second, span.second);
            } else {
                pendingIntervals[out++] = span;
            }
        }
        pendingIntervals.resize(out);
    }
}

bool ResidentUploads::pendingOverlapsLocked(const std::function<bool(std::uint64_t, std::uint64_t)>& overlaps) const {
    for (const auto& [first, last] : pendingIntervals) {
        if (overlaps(first, last)) return true;
    }
    return false;
}

bool ResidentUploads::pendingOverlapsRangesLocked(std::span<const std::pair<std::uint64_t, std::uint64_t>> ranges, const std::function<bool(std::uint64_t, std::uint64_t)>& extra, std::uint64_t* probes) const {
    if (pendingIntervals.empty()) return false;
    const auto minBegin = pendingIntervals.front().first;
    const auto maxEnd = pendingIntervals.back().second;
    for (const auto& [begin, end] : ranges) {
        if (end <= begin) continue;
        if (probes != nullptr) ++(*probes);
        if (end <= minBegin || begin >= maxEnd) continue;
        const auto it = std::lower_bound(pendingIntervals.begin(), pendingIntervals.end(), begin, [](const auto& span, std::uint64_t target) { return span.second <= target; });
        if (it != pendingIntervals.end() && it->first < end) return true;
    }
    if (extra) {
        for (const auto& [first, last] : pendingIntervals) {
            if (probes != nullptr) ++(*probes);
            if (extra(first, last)) return true;
        }
    }
    return false;
}

bool ResidentUploads::Pending() const {
    std::shared_lock lock(mutex);
    return !pending.empty() || !due.empty();
}

bool ResidentUploads::PendingOverlaps(const std::function<bool(std::uint64_t, std::uint64_t)>& overlaps) const {
    {
        std::shared_lock lock(mutex);
        if (!pendingIntervalsDirty && pendingIndexed == pending.size()) return pendingOverlapsLocked(overlaps);
    }
    std::lock_guard lock(mutex);
    ensureIntervalsLocked();
    return pendingOverlapsLocked(overlaps);
}

bool ResidentUploads::PendingOverlapsRanges(std::span<const std::pair<std::uint64_t, std::uint64_t>> ranges, const std::function<bool(std::uint64_t, std::uint64_t)>& extra, std::uint64_t* probes) const {
    {
        std::shared_lock lock(mutex);
        if (!pendingIntervalsDirty && pendingIndexed == pending.size()) return pendingOverlapsRangesLocked(ranges, extra, probes);
    }
    std::lock_guard lock(mutex);
    ensureIntervalsLocked();
    return pendingOverlapsRangesLocked(ranges, extra, probes);
}

void ResidentUploads::trim(const std::vector<GuestSpan>& released) {
    if (released.empty()) return;
    for (const auto& span : released) {
        if (busy) busy->ForgetBusy(span.address, span.size);
        subtract(due, span.address, span.address + span.size);
        subtract(deferred, span.address, span.address + span.size);
    }
    invalidateIntervalsLocked();
    if (pending.empty()) return;
    std::vector<FlatUpload> kept;
    kept.reserve(pending.size());
    for (const auto& upload : pending) {
        for (const auto& piece : residency.ResidentPieces(upload.guest, upload.dataSize)) {
            kept.push_back({piece.device.handle, piece.device.offset, piece.guest, upload.dataOffset + (piece.guest - upload.guest), piece.device.bytes});
        }
    }
    pending.swap(kept);
    if (pending.empty()) pendingBytes.Clear();
}

void ResidentUploads::promoteDeferredLocked() {
    if (deferred.empty()) return;
    if (due.empty()) {
        due.swap(deferred);
    } else {
        for (const auto& [first, last] : deferred) includeRange(due, first, last);
        deferred.clear();
    }
    invalidateIntervalsLocked();
}

void ResidentUploads::PromoteDeferred() {
    std::lock_guard lock(mutex);
    promoteDeferredLocked();
}

std::vector<GuestSpan> ResidentUploads::Evict(std::uint64_t frame) {
    std::lock_guard lock(mutex);
    auto evicted = residency.Evict(frame);
    counts.evictedRanges += evicted.size();
    trim(evicted);
    promoteDeferredLocked();
    return evicted;
}

std::vector<GuestSpan> ResidentUploads::Release(const std::vector<GuestSpan>& spans, const std::vector<GuestSpan>& excluded) {
    std::lock_guard lock(mutex);
    auto released = residency.ReleaseChunks(spans, excluded);
    trim(released);
    return released;
}

UploadCounts ResidentUploads::Counts() const {
    std::lock_guard lock(mutex);
    return counts;
}

}
