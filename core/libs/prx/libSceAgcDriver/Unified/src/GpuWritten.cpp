#include "prx/libSceAgcDriver/Unified/include/GpuWritten.hpp"
#include <algorithm>
#include <limits>
#include <shared_mutex>

namespace AgcDriver::Unified {

namespace {

constexpr std::uint64_t Never = std::numeric_limits<std::uint64_t>::max();

std::uint64_t endOf(std::uint64_t address, std::uint64_t size) {
    return size > Never - address ? Never : address + size;
}

}

GpuWritten::Pieces::iterator GpuWritten::firstOverlapping(std::uint64_t begin) {
    auto it = pieces.upper_bound(begin);
    if (it != pieces.begin() && std::prev(it)->second.end > begin) --it;
    return it;
}

GpuWritten::Pieces::const_iterator GpuWritten::firstOverlapping(std::uint64_t begin) const {
    auto it = pieces.upper_bound(begin);
    if (it != pieces.begin() && std::prev(it)->second.end > begin) --it;
    return it;
}

void GpuWritten::markRange(std::uint64_t begin, std::uint64_t end, std::int32_t delta) {
    if (end <= begin) return;
    const auto first = begin >> RegionShift;
    const auto last = (end - 1) >> RegionShift;
    if (last - first >= RegionBuckets) {
        if (delta > 0) {
            widePieces.fetch_add(1, std::memory_order_acq_rel);
        } else {
            widePieces.fetch_sub(1, std::memory_order_acq_rel);
        }
        return;
    }
    for (auto b = first; b <= last; ++b) {
        const auto bucket = static_cast<std::size_t>(b & (RegionBuckets - 1));
        const auto word = bucket >> 6;
        const auto mask = std::uint64_t{1} << (bucket & 63u);
        if (delta > 0) {
            if (regionCounts[bucket]++ == 0) {
                regionBits[word].fetch_or(mask, std::memory_order_release);
            }
        } else {
            if (--regionCounts[bucket] == 0) {
                regionBits[word].fetch_and(~mask, std::memory_order_release);
            }
        }
    }
}

bool GpuWritten::mayOverlap(std::uint64_t address, std::uint64_t end) const {
    if (end <= address) return false;
    if (widePieces.load(std::memory_order_acquire) != 0) return true;
    const auto first = address >> RegionShift;
    const auto last = (end - 1) >> RegionShift;
    if (last - first >= RegionBuckets) return true;
    for (auto b = first; b <= last; ++b) {
        const auto bucket = static_cast<std::size_t>(b & (RegionBuckets - 1));
        const auto word = bucket >> 6;
        const auto mask = std::uint64_t{1} << (bucket & 63u);
        if ((regionBits[word].load(std::memory_order_acquire) & mask) != 0) return true;
    }
    return false;
}

std::uint64_t GpuWritten::carve(std::uint64_t begin, std::uint64_t end, std::uint64_t completed, std::vector<WrittenRange>* removed, std::uint64_t onlySequence, std::uint64_t through) {
    std::uint64_t bytes = 0;
    for (auto it = firstOverlapping(begin); it != pieces.end() && it->first < end;) {
        const auto pieceBegin = it->first;
        const auto piece = it->second;
        if (piece.serial > completed || piece.lastNote > through || (onlySequence != 0 && piece.sequence != onlySequence)) {
            ++it;
            continue;
        }
        const auto from = std::max(pieceBegin, begin);
        const auto to = std::min(piece.end, end);
        it = pieces.erase(it);
        if (pieceBegin < from) {
            pieces.emplace(pieceBegin, Piece{from, piece.serial, piece.lastNote, piece.sequence, piece.policy});
            markRange(pieceBegin, from, 1);
        }
        if (to < piece.end) {
            it = pieces.emplace(to, Piece{piece.end, piece.serial, piece.lastNote, piece.sequence, piece.policy}).first;
            markRange(to, piece.end, 1);
        }
        markRange(pieceBegin, piece.end, -1);
        if (removed != nullptr) removed->push_back({from, to, piece.serial});
        bytes += to - from;
    }
    heldBytes -= bytes;
    return bytes;
}

std::uint64_t GpuWritten::Note(std::uint64_t address, std::uint64_t size, std::uint64_t serial, WritePolicy policy, bool* hadEarlierWrite) {
    if (size == 0) {
        if (hadEarlierWrite != nullptr) *hadEarlierWrite = false;
        return 0;
    }
    const auto end = endOf(address, size);
    std::lock_guard lock(mutex);
    if (policy == WritePolicy::SettleBeforeHostWrite) tracksHostWrites.store(true, std::memory_order_release);
    auto sequence = ++nextSequence;
    if (const auto exact = pieces.find(address); exact != pieces.end() && exact->second.end == end) {
        if (hadEarlierWrite != nullptr) *hadEarlierWrite = true;
        exact->second.serial = serial;
        exact->second.sequence = sequence;
        exact->second.lastNote = sequence;
        exact->second.policy = policy;
        ++counts.noted;
        counts.notedBytes += size;
        return sequence;
    }
    markRange(address, end, 1);
    const auto carved = carve(address, end, Never, nullptr);
    if (hadEarlierWrite != nullptr) *hadEarlierWrite = carved != 0u;
    auto begin = address;
    auto last = end;
    bool hasPrev = false;
    std::uint64_t prevBegin = 0;
    std::uint64_t prevEnd = 0;
    bool hasNext = false;
    std::uint64_t nextBegin = 0;
    std::uint64_t nextEnd = 0;
    auto next = pieces.lower_bound(begin);
    if (next != pieces.begin()) {
        const auto previous = std::prev(next);
        if (previous->second.end == begin && previous->second.serial == serial && previous->second.policy == policy) {
            hasPrev = true;
            prevBegin = previous->first;
            prevEnd = previous->second.end;
            begin = prevBegin;
            pieces.erase(previous);
            sequence = 0;
        }
    }
    if (next != pieces.end() && next->first == last && next->second.serial == serial && next->second.policy == policy) {
        hasNext = true;
        nextBegin = next->first;
        nextEnd = next->second.end;
        last = nextEnd;
        pieces.erase(next);
        sequence = 0;
    }
    pieces.emplace(begin, Piece{last, serial, nextSequence, sequence, policy});
    markRange(begin, last, 1);
    hasPieces.store(true, std::memory_order_release);
    if (hasPrev) markRange(prevBegin, prevEnd, -1);
    if (hasNext) markRange(nextBegin, nextEnd, -1);
    markRange(address, end, -1);
    heldBytes += end - address;
    ++counts.noted;
    counts.notedBytes += end - address;
    return sequence;
}

std::uint64_t GpuWritten::TakeNoted(std::uint64_t address, std::uint64_t size, std::uint64_t sequence) {
    if (size == 0 || sequence == 0) return 0;
    std::lock_guard lock(mutex);
    const auto bytes = carve(address, endOf(address, size), Never, nullptr, sequence);
    hasPieces.store(!pieces.empty(), std::memory_order_release);
    ++counts.taken;
    counts.takenBytes += bytes;
    return bytes;
}

GpuWritten::Snapshot GpuWritten::Capture(std::uint64_t completed) const {
    std::shared_lock lock(mutex);
    return {completed, nextSequence};
}

std::unique_lock<SrwMutex> GpuWritten::TakeForRead(std::uint64_t address, std::uint64_t size, Snapshot snapshot) {
    std::unique_lock lock(mutex);
    const auto end = endOf(address, size);
    for (auto it = firstOverlapping(address); it != pieces.end() && it->first < end; ++it) {
        if (it->second.serial > snapshot.completed || it->second.lastNote > snapshot.sequence) return {};
    }
    std::vector<WrittenRange> taken;
    counts.takenBytes += carve(address, end, snapshot.completed, &taken);
    counts.taken += taken.size();
    hasPieces.store(!pieces.empty(), std::memory_order_release);
    return lock;
}

std::uint64_t GpuWritten::Pending(std::uint64_t address, std::uint64_t size) const {
    if (size == 0 || !hasPieces.load(std::memory_order_acquire)) return 0;
    const auto end = endOf(address, size);
    if (!mayOverlap(address, end)) return 0;
    std::shared_lock lock(mutex);
    std::uint64_t serial = 0;
    for (auto it = firstOverlapping(address); it != pieces.end() && it->first < end; ++it) serial = std::max(serial, it->second.serial);
    return serial;
}

bool GpuWritten::Any(std::uint64_t address, std::uint64_t size) const {
    if (size == 0 || !hasPieces.load(std::memory_order_acquire)) return false;
    const auto end = endOf(address, size);
    if (!mayOverlap(address, end)) return false;
    std::shared_lock lock(mutex);
    const auto it = firstOverlapping(address);
    return it != pieces.end() && it->first < end;
}

std::vector<WrittenRange> GpuWritten::In(std::uint64_t address, std::uint64_t size) const {
    std::vector<WrittenRange> ranges;
    if (size == 0 || !hasPieces.load(std::memory_order_acquire)) return ranges;
    const auto end = endOf(address, size);
    if (!mayOverlap(address, end)) return ranges;
    std::shared_lock lock(mutex);
    for (auto it = firstOverlapping(address); it != pieces.end() && it->first < end; ++it) ranges.push_back({std::max(it->first, address), std::min(it->second.end, end), it->second.serial});
    return ranges;
}

std::vector<WrittenRange> GpuWritten::InAfter(std::uint64_t address, std::uint64_t size, std::uint64_t afterSequence) const {
    std::vector<WrittenRange> ranges;
    if (size == 0 || !hasPieces.load(std::memory_order_acquire)) return ranges;
    const auto end = endOf(address, size);
    if (!mayOverlap(address, end)) return ranges;
    std::shared_lock lock(mutex);
    for (auto it = firstOverlapping(address); it != pieces.end() && it->first < end; ++it) {
        if (it->second.lastNote > afterSequence) ranges.push_back({std::max(it->first, address), std::min(it->second.end, end), it->second.serial});
    }
    return ranges;
}

std::vector<WrittenRange> GpuWritten::Take(std::uint64_t address, std::uint64_t size, std::uint64_t completed) {
    std::vector<WrittenRange> taken;
    if (size == 0) return taken;
    std::lock_guard lock(mutex);
    const auto bytes = carve(address, endOf(address, size), completed, &taken);
    hasPieces.store(!pieces.empty(), std::memory_order_release);
    counts.taken += taken.size();
    counts.takenBytes += bytes;
    return taken;
}

std::unique_lock<SrwMutex> GpuWritten::TakeOpen(std::uint64_t address, std::uint64_t size, Snapshot snapshot, std::vector<WrittenRange>& taken) {
    std::unique_lock lock(mutex);
    taken.clear();
    counts.takenBytes += carve(address, endOf(address, size), snapshot.completed, &taken, 0, snapshot.sequence);
    counts.taken += taken.size();
    hasPieces.store(!pieces.empty(), std::memory_order_release);
    return lock;
}

bool GpuWritten::MayNeedHostSettle(std::uint64_t address, std::uint64_t size) const {
    return tracksHostWrites.load(std::memory_order_acquire) && size != 0 && !Empty() && mayOverlap(address, endOf(address, size));
}

bool GpuWritten::NeedsHostSettle(std::uint64_t address, std::uint64_t size) const {
    if (!MayNeedHostSettle(address, size)) return false;
    const auto end = endOf(address, size);
    std::shared_lock lock(mutex);
    for (auto it = firstOverlapping(address); it != pieces.end() && it->first < end; ++it) {
        if (it->second.policy == WritePolicy::SettleBeforeHostWrite) return true;
    }
    return false;
}

std::uint64_t GpuWritten::Discard(std::uint64_t address, std::uint64_t size) {
    if (size == 0) return 0;
    std::lock_guard lock(mutex);
    const auto bytes = carve(address, endOf(address, size), Never, nullptr);
    hasPieces.store(!pieces.empty(), std::memory_order_release);
    counts.discardedBytes += bytes;
    return bytes;
}

GpuWrittenCounts GpuWritten::Counts() const {
    std::shared_lock lock(mutex);
    auto result = counts;
    result.pieces = pieces.size();
    result.bytes = heldBytes;
    return result;
}

}
