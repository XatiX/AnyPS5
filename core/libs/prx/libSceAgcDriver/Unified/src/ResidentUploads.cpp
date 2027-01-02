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
#include <ranges>
#include <thread>
#include <utility>

namespace AgcDriver::Unified {

ResidentUploads::ResidentUploads(Residency& residency, Committed committed, const GpuWritten* written) : residency(residency), committed(committed), written(written) {}

std::byte* UploadByteSlab::Allocate(std::size_t bytes) {
    constexpr std::size_t PageSpan = 4096;
    constexpr std::size_t LineMask = 63;
    if (blocks.empty()) open(bytes);
    auto* block = &blocks[current];
    auto start = bytes >= PageSpan ? (block->used + LineMask) & ~LineMask : block->used;
    if (start > block->size || block->size - start < bytes) {
        open(bytes);
        block = &blocks[current];
        start = 0;
    }
    block->used = start + bytes;
    return block->bytes.get() + start;
}

void UploadByteSlab::open(std::size_t bytes) {
    const auto at = blocks.empty() || blocks[current].used == 0u ? current : current + 1u;
    auto fits = at;
    while (fits < blocks.size() && blocks[fits].size < bytes) ++fits;
    if (fits == blocks.size()) {
        Block block;
        block.size = std::max(bytes, BlockBytes);
        block.bytes = std::make_unique_for_overwrite<std::byte[]>(block.size);
        blocks.push_back(std::move(block));
    }
    if (fits != at) std::swap(blocks[fits], blocks[at]);
    current = at;
}

void UploadByteSlab::TruncateAfter(const std::byte* end) {
    if (blocks.empty()) return;
    const auto address = reinterpret_cast<std::uintptr_t>(end);
    for (;; --current) {
        auto& block = blocks[current];
        const auto begin = reinterpret_cast<std::uintptr_t>(block.bytes.get());
        if (address > begin && address <= begin + block.used) {
            block.used = address - begin;
            return;
        }
        block.used = 0;
        if (current == 0u) return;
    }
}

void UploadByteSlab::ReturnTo(Place place) {
    if (blocks.empty()) return;
    for (; current > place.block; --current) blocks[current].used = 0;
    blocks[current].used = place.used;
}

void UploadByteSlab::retain(std::size_t bytes) {
    std::size_t held = 0;
    std::erase_if(blocks, [&](const Block& block) {
        if (held + block.size > bytes) return true;
        held += block.size;
        return false;
    });
}

void UploadByteSlab::Clear(std::size_t maxRetain) {
    std::size_t reached = 0;
    for (std::size_t at = 0; at < blocks.size() && at <= current; ++at) {
        if (blocks[at].used != 0u) reached += blocks[at].size;
        blocks[at].used = 0;
    }
    current = 0;
    peak = std::max(peak, reached);
    const bool idle = ++clears >= RetainedClears;
    if (idle || Held() > maxRetain) retain(std::min(idle ? peak : maxRetain, maxRetain));
    if (!idle) return;
    clears = 0;
    peak = 0;
}

std::size_t UploadByteSlab::Held() const {
    std::size_t held = 0;
    for (const auto& block : blocks) held += block.size;
    return held;
}

void MaskedUpload::Mark(std::uint64_t address, std::uint64_t bytes) {
    for (auto word = (address - guest) / sizeof(std::uint32_t), end = (address + bytes - guest) / sizeof(std::uint32_t); word < end;) {
        const auto bit = static_cast<std::uint32_t>(word % 32u);
        const auto count = static_cast<std::uint32_t>(std::min<std::uint64_t>(32u - bit, end - word));
        mask[word / 32u] |= (count == 32u ? ~std::uint32_t{0} : (std::uint32_t{1} << count) - 1u) << bit;
        word += count;
    }
}

void MaskedUpload::Unmark(std::uint64_t address, std::uint64_t bytes) {
    const auto first = std::max(address, guest);
    const auto last = std::min(address + bytes, guest + PageBytes);
    for (auto word = (first - std::min(first, guest)) / sizeof(std::uint32_t); first < last && guest + word * sizeof(std::uint32_t) < last; ++word) mask[word / 32u] &= ~(std::uint32_t{1} << (word % 32u));
}

bool MaskedUpload::Any() const {
    return std::ranges::any_of(mask, [](std::uint32_t bits) { return bits != 0u; });
}

void ResidentUploads::SetView(View next) {
    std::lock_guard lock(mutex);
    view = next;
}

void ResidentUploads::TrackPending(PendingFilter& next) {
    std::lock_guard lock(mutex);
    filter = &next;
    filter->Clear();
    for (const auto& [first, last] : due) filter->Add(first, last);
    for (const auto& item : pending) filter->Add(item.guest, item.guest + item.dataSize);
    for (const auto& [first, last] : maskHulls) filter->Add(first, last);
}

void ResidentUploads::announce(std::span<const DirtyRange> ranges) {
    if (filter == nullptr) return;
    for (std::size_t at = 0; at < ranges.size();) {
        const auto runs = ranges.subspan(at, SamePageRuns(ranges.subspan(at)));
        filter->Add(runs.front().address, runs.back().address + runs.back().size);
        at += runs.size();
    }
    std::atomic_thread_fence(std::memory_order_seq_cst);
}

void ResidentUploads::clearFilterLocked() {
    if (filter != nullptr && pending.empty() && due.empty() && masks.empty()) filter->Clear();
}

void ResidentUploads::SetAccessible(Accessible next) {
    std::lock_guard lock(mutex);
    accessible = next;
}

void ResidentUploads::SetRooms(UploadRooms::Open source) {
    std::lock_guard lock(mutex);
    pendingRooms.SetSource(std::move(source));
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
            kept.push_back({item.handle, item.offset + offset, cursor, item.data + offset, end - cursor, item.device + offset, item.order});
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
    if (busy != nullptr && busy->TakeCompared(address, {destination, bytes})) return true;
    const auto resolve = [&] { return view ? view(address, bytes) : reinterpret_cast<const std::byte*>(address); };
    constexpr int MaxAttempts = 4;
    for (int attempt = 0; attempt < MaxAttempts; ++attempt) {
        const auto generation = GuestAllocations::GuestAllocationsGeneration_nid_postfix();
        const auto mapping = GuestAllocations::GuestAllocationsMapGeneration_nid_postfix();
        const auto stamp = busy != nullptr ? busy->UploadReadStamp(address, bytes) : 0u;
        const auto* source = resolve();
        if (source == nullptr || !readBytes(destination, source, bytes)) return false;
        const auto* sourceAfter = resolve();
        if (source != sourceAfter) return false;
        const auto genAfter = GuestAllocations::GuestAllocationsGeneration_nid_postfix();
        const auto mapAfter = GuestAllocations::GuestAllocationsMapGeneration_nid_postfix();
        if (allocationsUnchanged(address, bytes, generation, genAfter, mapping, mapAfter)) {
            if (busy != nullptr) busy->SettleUploadRead(address, {destination, bytes}, stamp);
            return true;
        }
        if (attempt + 1 < MaxAttempts) std::this_thread::yield();
    }
    return false;
}

std::span<const ResidentPiece> ResidentUploads::piecesOf(std::uint64_t address, std::uint64_t size) {
    const auto unbinds = Residency::Unbinds();
    const bool current = mapped != nullptr && mapped->LearnedAt() == unbinds;
    if (segmentCacheUnbinds != unbinds) {
        segmentCache = {};
        segmentCacheUnbinds = unbinds;
    }
    if (current && size != 0u && address >= MirrorGuestBase() && size <= MirrorCoverageEnd() - address) {
        if (address + size <= MirrorWindowEnd()) {
            if (windowHandle != 0u && mapped->Holds(address, size)) {
                const auto offset = address - MirrorGuestBase();
                piecesScratch.assign(1u, {address, {windowHandle, offset, windowDevice + offset, size}});
                return piecesScratch;
            }
        } else {
            const auto slot = static_cast<std::size_t>(address >> MirrorSegmentBits);
            if (slot < SegmentCacheSlots && slot == static_cast<std::size_t>((address + size - 1u) >> MirrorSegmentBits)) {
                const auto& cached = segmentCache[slot];
                if (cached.handle != 0u && address >= cached.segBase && mapped->Holds(address, size)) {
                    const auto inSeg = address - cached.segBase;
                    piecesScratch.assign(1u, {address, {cached.handle, cached.baseOffset + inSeg, cached.baseDevice + inSeg, size}});
                    return piecesScratch;
                }
            }
        }
    }
    piecesScratch = residency.ResidentPieces(address, size);
    if (piecesScratch.size() != 1u || piecesScratch[0].device.address == 0u) return piecesScratch;
    const auto pieceGuest = piecesScratch[0].guest;
    const auto pieceBytes = piecesScratch[0].device.bytes;
    if (pieceGuest >= MirrorGuestBase() && pieceGuest + pieceBytes <= MirrorWindowEnd() && piecesScratch[0].device.offset == pieceGuest - MirrorGuestBase()) {
        windowHandle = piecesScratch[0].device.handle;
        windowDevice = piecesScratch[0].device.address - piecesScratch[0].device.offset;
        if (current) static_cast<void>(mapped->Learn(address, [&](std::uint64_t at, std::uint64_t bytes) { return residency.HeldPrefix(at, bytes); }));
    } else if (pieceGuest >= MirrorWindowEnd() && pieceGuest + pieceBytes <= MirrorCoverageEnd()) {
        const auto slot = static_cast<std::size_t>(pieceGuest >> MirrorSegmentBits);
        if (slot < SegmentCacheSlots && slot == static_cast<std::size_t>((pieceGuest + pieceBytes - 1u) >> MirrorSegmentBits)) {
            const auto segBase = MirrorSegmentBase(pieceGuest);
            const auto inSeg = pieceGuest - segBase;
            if (piecesScratch[0].device.offset >= inSeg && piecesScratch[0].device.address >= inSeg) {
                segmentCache[slot] = {piecesScratch[0].device.handle, segBase, piecesScratch[0].device.offset - inSeg, piecesScratch[0].device.address - inSeg};
                if (current) static_cast<void>(mapped->Learn(address, [&](std::uint64_t at, std::uint64_t bytes) { return residency.HeldPrefix(at, bytes); }));
            }
        }
    }
    return piecesScratch;
}

std::span<const ResidentPiece> ResidentUploads::inRoomSizes(std::span<const ResidentPiece> pieces) {
    if (std::ranges::all_of(pieces, [](const ResidentPiece& piece) { return piece.device.bytes <= UploadRooms::RoomBytes; })) return pieces;
    partsScratch.clear();
    for (auto piece : pieces) {
        while (piece.device.bytes != 0u) {
            const auto end = piece.device.bytes <= UploadRooms::RoomBytes ? piece.guest + piece.device.bytes : (piece.guest + UploadRooms::RoomBytes) & ~(PageBytes - 1u);
            const auto bytes = end - piece.guest;
            partsScratch.push_back({piece.guest, {piece.device.handle, piece.device.offset, piece.device.address, bytes}});
            piece = {end, {piece.device.handle, piece.device.offset + bytes, piece.device.address + bytes, piece.device.bytes - bytes}};
        }
    }
    return partsScratch;
}

bool ResidentUploads::GuestAccessible(const void* pointer, std::size_t bytes, bool writable) {
    return GuestMemory::Accessible(pointer, bytes, writable);
}

bool ResidentUploads::isAccessibleLocked(std::uint64_t address, std::size_t bytes) {
    if (!accessible) return false;
    if (bytes == 0u) return true;
    if (accessible != &GuestAccessible) return accessible(reinterpret_cast<const void*>(address), bytes, false);
    const auto first = address & ~(PageBytes - 1u);
    const auto last = (address + bytes + PageBytes - 1u) & ~(PageBytes - 1u);
    if (last - first > 4u * PageBytes) return accessible(reinterpret_cast<const void*>(address), bytes, false);
    const auto forgets = GuestMemory::ForgetSerial();
    if ((forgets & 1u) != 0u) return accessible(reinterpret_cast<const void*>(address), bytes, false);
    const auto allocations = GuestAllocations::GuestAllocationsGeneration_nid_postfix();
    bool allCached = true;
    for (auto page = first; page < last; page += PageBytes) {
        const auto& entry = accessibleCache[static_cast<std::size_t>((page * 0x9e3779b97f4a7c15ull) >> 54u)];
        if (entry.page != page || entry.allocations != allocations || entry.forgets != forgets) {
            allCached = false;
            break;
        }
    }
    if (allCached) return true;
    if (!accessible(reinterpret_cast<const void*>(address), bytes, false)) return false;
    if (GuestMemory::ForgetSerial() == forgets && GuestAllocations::GuestAllocationsGeneration_nid_postfix() == allocations) {
        for (auto page = first; page < last; page += PageBytes) {
            accessibleCache[static_cast<std::size_t>((page * 0x9e3779b97f4a7c15ull) >> 54u)] = {page, allocations, forgets};
        }
    }
    return true;
}

void ResidentUploads::snapshot(std::uint64_t address, std::uint64_t size, bool full, bool retry, bool knownAccessible) {
    if (filter != nullptr) filter->Add(address, address + size);
    std::uint64_t covered = 0;
    std::uint64_t mirroredTo = address;
    bool failed = false;
    const auto held = pendingBytes.Here();
    const std::byte* heldTo = nullptr;
    bool inRoom = false;
    const auto allocate = [&](std::size_t bytes) {
        auto* const room = pendingRooms.Allocate(bytes);
        inRoom = room != nullptr;
        return inRoom ? room : pendingBytes.Allocate(bytes);
    };
    const auto unmirrored = [&](std::uint64_t until) {
        if (busy != nullptr && !full && !retry && mirroredTo < until) busy->SettleUnmirrored(mirroredTo, until - mirroredTo);
    };
    for (const auto& piece : inRoomSizes(piecesOf(address, size))) {
        const auto cursor = piece.guest;
        unmirrored(cursor);
        mirroredTo = cursor + piece.device.bytes;
        const auto stop = cursor + piece.device.bytes;
        const auto len = static_cast<std::size_t>(stop - cursor);
        const bool whole = knownAccessible || !committed || isAccessibleLocked(cursor, len);
        auto base = cursor;
        auto* dst = full || whole ? allocate(len) : nullptr;
        auto run = cursor;
        const auto stage = [&](std::uint64_t first, std::uint64_t end) {
            if (first == end) return;
            const auto bytes = static_cast<std::size_t>(end - first);
            const auto offset = first - cursor;
            pending.push_back({piece.device.handle, piece.device.offset + offset, first, dst + (first - base), bytes, piece.device.address + offset, ++queued});
            if (!inRoom) heldTo = dst + (first - base) + bytes;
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
                dst = allocate(last - first);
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
    unmirrored(address + size);
    counts.skippedBytes += size - covered;
    if (failed && !retry && !pending.empty()) {
        removeDeferred(pending, deferred);
        invalidateIntervalsLocked();
    }
    if (failed && !retry) {
        for (auto& entry : masks) {
            for (const auto& [first, last] : deferred) entry.Unmark(first, last - first);
        }
    }
    if (pending.empty()) pendingBytes.Clear();
    else if (heldTo != nullptr) pendingBytes.TruncateAfter(heldTo);
    else pendingBytes.ReturnTo(held);
}

std::size_t ResidentUploads::findMaskLocked(std::uint64_t page) const {
    if (maskSlots.empty()) return masks.size();
    const auto mask = maskSlots.size() - 1u;
    for (auto at = static_cast<std::size_t>(((page >> 12u) * 0x9e3779b97f4a7c15ull) >> 32u) & mask;; at = (at + 1u) & mask) {
        const auto& slot = maskSlots[at];
        if (slot.generation != maskGeneration) return masks.size();
        if (slot.page == page) return slot.index;
    }
}

void ResidentUploads::insertMaskLocked(std::uint64_t page, std::size_t index) {
    if (maskSlots.empty() || (masks.size() + 1u) * 2u > maskSlots.size()) {
        std::size_t nextSize = std::max<std::size_t>(64u, maskSlots.size() * 2u);
        while (nextSize < (masks.size() + 1u) * 2u) nextSize *= 2u;
        maskSlots.assign(nextSize, {});
        maskGeneration = 1u;
        const auto mask = nextSize - 1u;
        for (std::size_t i = 0; i < masks.size(); ++i) {
            const auto existing = masks[i].guest;
            for (auto at = static_cast<std::size_t>(((existing >> 12u) * 0x9e3779b97f4a7c15ull) >> 32u) & mask;; at = (at + 1u) & mask) {
                if (maskSlots[at].generation != maskGeneration) {
                    maskSlots[at] = {existing, static_cast<std::uint32_t>(i), maskGeneration};
                    break;
                }
            }
        }
    }
    const auto mask = maskSlots.size() - 1u;
    for (auto at = static_cast<std::size_t>(((page >> 12u) * 0x9e3779b97f4a7c15ull) >> 32u) & mask;; at = (at + 1u) & mask) {
        if (maskSlots[at].generation != maskGeneration || maskSlots[at].page == page) {
            maskSlots[at] = {page, static_cast<std::uint32_t>(index), maskGeneration};
            return;
        }
    }
}

void ResidentUploads::clearMaskIndexLocked() {
    if (++maskGeneration == 0u) {
        maskSlots.clear();
        maskGeneration = 1u;
    }
}

void ResidentUploads::rebuildMaskIndexLocked() {
    clearMaskIndexLocked();
    for (std::size_t i = 0; i < masks.size(); ++i) insertMaskLocked(masks[i].guest, i);
}

bool ResidentUploads::maskRuns(std::span<const DirtyRange> runs) {
    constexpr auto Word = sizeof(std::uint32_t);
    const auto begin = runs.front().address;
    const auto end = runs.back().address + runs.back().size;
    const auto page = begin & ~(PageBytes - 1u);
    const auto place = findMaskLocked(page);
    const bool known = place != masks.size();
    if ((!known && runs.size() < FewestMasked) || std::ranges::any_of(runs, [](const DirtyRange& run) { return (run.address | run.size) % Word != 0u; })) return false;
    const auto resident = piecesOf(page, PageBytes);
    if (resident.size() != 1u || resident[0].guest != page || resident[0].device.bytes != PageBytes || resident[0].device.address == 0u) return false;
    const auto from = known ? std::min(masks[place].begin, begin) : begin;
    const auto to = known ? std::max(masks[place].end, end) : end;
    const auto bytes = static_cast<std::size_t>(to - from);
    if (committed && !isAccessibleLocked(from, bytes)) return false;
    if (!known) {
        const auto saved = maskBytes.Here();
        auto* const target = maskBytes.Allocate(PageBytes);
        if (!copy(target + (from - page), from, bytes)) {
            maskBytes.ReturnTo(saved);
            return false;
        }
        const auto& device = resident[0].device;
        masks.push_back({device.handle, device.offset, page, target, device.address, 0u, from, to, {}});
        insertMaskLocked(page, place);
    } else {
        alignas(64) std::array<std::byte, PageBytes> held;
        if (!copy(held.data(), from, bytes)) return false;
        std::memcpy(masks[place].data + (from - page), held.data(), bytes);
    }
    auto& entry = masks[place];
    entry.order = ++queued;
    entry.begin = from;
    entry.end = to;
    for (const auto& run : runs) {
        entry.Mark(run.address, run.size);
        counts.dirtyBytes += run.size;
    }
    counts.dirtyUploads += runs.size();
    maskHulls.emplace_back(begin, end);
    if (busy) busy->StageBusy(begin, {entry.data + (begin - page), static_cast<std::size_t>(runs.front().size)});
    return true;
}

bool ResidentUploads::snapshotRuns(std::span<const DirtyRange> runs) {
    const auto begin = runs.front().address;
    const auto end = runs.back().address + runs.back().size;
    const auto bytes = static_cast<std::size_t>(end - begin);
    if (overlapsAny(due, begin, end) || overlapsAny(deferred, begin, end)) return false;
    if (maskRuns(runs)) return true;
    const auto resident = piecesOf(begin, bytes);
    if (resident.empty()) {
        for (const auto& run : runs) counts.skippedBytes += run.size;
        return true;
    }
    if (resident.size() != 1u || resident[0].guest != begin || resident[0].device.bytes != bytes) return false;
    if (committed && !isAccessibleLocked(begin, bytes)) return false;
    alignas(64) std::array<std::byte, PageBytes> page;
    if (!copy(page.data(), begin, bytes)) return false;
    for (const auto& run : runs) {
        const auto offset = run.address - begin;
        const auto size = static_cast<std::size_t>(run.size);
        auto* held = pendingBytes.Allocate(size);
        std::memcpy(held, page.data() + offset, size);
        pending.push_back({resident[0].device.handle, resident[0].device.offset + offset, run.address, held, size, resident[0].device.address + offset, ++queued});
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
    announce(ranges);
    for (std::size_t at = 0; at < ranges.size();) {
        const auto runs = ranges.subspan(at, SamePageRuns(ranges.subspan(at)));
        at += runs.size();
        if (runs.size() > 1u && snapshotRuns(runs)) continue;
        for (const auto& range : runs) {
            if (range.size != 0) snapshot(range.address, range.size, false);
        }
    }
    clearFilterLocked();
}

void ResidentUploads::NoteDirtyUnlessWrittenAfter(std::span<const DirtyRange> ranges, std::uint64_t writtenSeq) {
    std::lock_guard lock(mutex);
    announce(ranges);
    std::size_t single = 0;
    for (std::size_t at = 0; at < ranges.size(); ++at) {
        const bool hasNewerWrites = written != nullptr && written->Sequence() > writtenSeq;
        if (at >= single) {
            const auto runs = ranges.subspan(at, SamePageRuns(ranges.subspan(at)));
            const auto begin = runs.front().address;
            const auto bytes = runs.back().address + runs.back().size - begin;
            if (runs.size() > 1u && (!hasNewerWrites || !written->AnyAfter(begin, bytes, writtenSeq)) && snapshotRuns(runs)) {
                at += runs.size() - 1u;
                continue;
            }
            single = at + runs.size();
        }
        const auto& range = ranges[at];
        if (range.size == 0) continue;
        if (!hasNewerWrites || !written->AnyAfter(range.address, range.size, writtenSeq)) {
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
    clearFilterLocked();
}

bool ResidentUploads::Prepare(std::uint64_t address, std::uint64_t size, std::uint64_t frame, bool knownAccessible) {
    if (size == 0) return true;
    std::lock_guard lock(mutex);
    const auto pieces = residency.Covering(address, size);
    if (pieces.empty()) return false;
    const auto end = address + size;
    for (const auto& piece : pieces) {
        for (const auto& span : residency.MakeResident(piece.address, piece.size, frame)) {
            const bool spanAccessible = knownAccessible && span.address >= address && span.address + span.size <= end;
            snapshot(span.address, span.size, true, false, spanAccessible);
        }
    }
    clearFilterLocked();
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

void ResidentUploads::Flatten(std::vector<FlatUpload>& uploads, std::vector<MaskedUpload>& masks) {
    constexpr auto Word = sizeof(std::uint32_t);
    if (masks.empty()) return;
    std::ranges::sort(masks, {}, &MaskedUpload::order);
    std::vector<FlatUpload> all;
    all.reserve(uploads.size() + masks.size() * 32u);
    std::size_t at = 0;
    for (const auto& entry : masks) {
        for (; at < uploads.size() && uploads[at].order < entry.order; ++at) all.push_back(uploads[at]);
        for (std::size_t word = 0; word < MaskedUpload::Words;) {
            const auto marked = [&](std::size_t index) { return (entry.mask[index / 32u] >> (index % 32u) & 1u) != 0u; };
            if (!marked(word)) {
                ++word;
                continue;
            }
            auto end = word + 1u;
            while (end < MaskedUpload::Words && marked(end)) ++end;
            const auto from = word * Word;
            all.push_back({entry.handle, entry.offset + from, entry.guest + from, entry.data + from, (end - word) * Word, entry.device + from, entry.order});
            word = end;
        }
    }
    for (; at < uploads.size(); ++at) all.push_back(uploads[at]);
    uploads.swap(all);
    masks.clear();
}

void ResidentUploads::Settle(std::vector<FlatUpload>& uploads, std::vector<MaskedUpload>& masks) {
    constexpr auto Word = sizeof(std::uint32_t);
    if (uploads.empty() || masks.empty()) return;
    struct Meeting {
        std::uint32_t upload = 0;
        std::uint32_t mask = 0;
    };
    struct Scratch {
        std::vector<std::pair<std::uint64_t, std::uint32_t>> pages;
        std::vector<Meeting> meetings;
        std::vector<char> apart;
    };
    static FastTls<Scratch> scratchTls;
    auto& scratch = scratchTls.Get();
    auto& pages = scratch.pages;
    auto& meetings = scratch.meetings;
    auto& apart = scratch.apart;
    pages.clear();
    meetings.clear();
    apart.assign(masks.size(), 0);
    for (std::uint32_t index = 0; index < masks.size(); ++index) pages.emplace_back(masks[index].device, index);
    std::ranges::sort(pages);
    bool anyApart = false;
    for (std::uint32_t index = 0; index < uploads.size(); ++index) {
        const auto& upload = uploads[index];
        const auto end = upload.device + upload.dataSize;
        const bool whole = (upload.device | upload.dataSize) % Word == 0u;
        for (auto next = std::ranges::upper_bound(pages, upload.device, {}, [](const auto& page) { return page.first + PageBytes; }); next != pages.end() && next->first < end; ++next) {
            if (whole) meetings.push_back({index, next->second});
            else apart[next->second] = 1;
            anyApart = anyApart || !whole;
        }
    }
    if (anyApart) std::erase_if(meetings, [&](const Meeting& meeting) { return apart[meeting.mask] != 0; });
    const auto shared = [&](const Meeting& meeting) {
        const auto& upload = uploads[meeting.upload];
        const auto& entry = masks[meeting.mask];
        return std::pair{std::max(upload.device, entry.device) - entry.device, std::min(upload.device + upload.dataSize, entry.device + PageBytes) - entry.device};
    };
    for (const auto& meeting : meetings | std::views::reverse) {
        const auto& upload = uploads[meeting.upload];
        auto& entry = masks[meeting.mask];
        if (upload.order > entry.order) continue;
        const auto [first, last] = shared(meeting);
        for (auto at = first; at < last; at += Word) {
            auto& bits = entry.mask[at / Word / 32u];
            const auto bit = std::uint32_t{1} << (at / Word % 32u);
            if ((bits & bit) != 0u) continue;
            std::memcpy(entry.data + at, upload.data + (entry.device + at - upload.device), Word);
            bits |= bit;
        }
    }
    for (const auto& meeting : meetings) {
        const auto& upload = uploads[meeting.upload];
        auto& entry = masks[meeting.mask];
        if (upload.order < entry.order) continue;
        const auto [first, last] = shared(meeting);
        std::memcpy(entry.data + first, upload.data + (entry.device + first - upload.device), last - first);
        entry.Mark(entry.guest + first, last - first);
    }
    if (!meetings.empty()) {
        std::vector<FlatUpload> kept;
        kept.reserve(uploads.size());
        auto meeting = meetings.begin();
        for (std::uint32_t index = 0; index < uploads.size(); ++index) {
            const auto& upload = uploads[index];
            const auto end = upload.device + upload.dataSize;
            auto cursor = upload.device;
            const auto keep = [&](std::uint64_t until) {
                if (cursor >= until) return;
                const auto offset = cursor - upload.device;
                kept.push_back({upload.handle, upload.offset + offset, upload.guest + offset, upload.data + offset, static_cast<std::size_t>(until - cursor), cursor, upload.order});
            };
            for (; meeting != meetings.end() && meeting->upload == index; ++meeting) {
                const auto page = masks[meeting->mask].device;
                keep(page);
                cursor = std::max(cursor, page + PageBytes);
            }
            keep(end);
        }
        uploads.swap(kept);
    }
    if (!anyApart) return;
    std::vector<MaskedUpload> loose;
    std::vector<MaskedUpload> settled;
    for (std::size_t index = 0; index < masks.size(); ++index) (apart[index] != 0 ? loose : settled).push_back(masks[index]);
    masks.swap(settled);
    Flatten(uploads, loose);
}

std::vector<PendingUpload> ResidentUploads::Take() {
    std::lock_guard lock(mutex);
    retryDue();
    Flatten(pending, masks);
    clearMaskIndexLocked();
    std::vector<PendingUpload> taken;
    taken.reserve(pending.size());
    for (const auto& item : pending) {
        std::vector<std::byte> bytes(item.dataSize);
        if (item.dataSize != 0u) std::memcpy(bytes.data(), item.data, item.dataSize);
        taken.push_back(PendingUpload{item.handle, item.offset, item.guest, std::move(bytes)});
    }
    pending.clear();
    pendingBytes.Clear();
    pendingRooms.Clear();
    maskBytes.Clear();
    maskHulls.clear();
    invalidateIntervalsLocked();
    clearFilterLocked();
    return taken;
}

void ResidentUploads::TakeFlat(std::vector<FlatUpload>& outUploads, UploadByteSlab& outBytes) {
    std::vector<MaskedUpload> taken;
    UploadByteSlab bytes;
    std::vector<UploadRoom> rooms;
    TakeFlat(outUploads, outBytes, taken, bytes, &rooms);
    for (auto& upload : outUploads) {
        if (std::ranges::none_of(rooms, [&](const UploadRoom& room) { return room.Holds(upload.data); })) continue;
        auto* const kept = outBytes.Allocate(upload.dataSize);
        std::memcpy(kept, upload.data, upload.dataSize);
        upload.data = kept;
    }
    for (auto& entry : taken) {
        auto* const kept = outBytes.Allocate(PageBytes);
        std::memcpy(kept, entry.data, PageBytes);
        entry.data = kept;
    }
    Flatten(outUploads, taken);
}

void ResidentUploads::TakeFlat(std::vector<FlatUpload>& outUploads, UploadByteSlab& outBytes, std::vector<MaskedUpload>& outMasks, UploadByteSlab& outMaskBytes, std::vector<UploadRoom>* outRooms) {
    outUploads.clear();
    outBytes.Clear();
    outMasks.clear();
    outMaskBytes.Clear();
    std::lock_guard lock(mutex);
    retryDue();
    outUploads.swap(pending);
    std::swap(outBytes, pendingBytes);
    if (outRooms != nullptr) pendingRooms.Take(*outRooms);
    std::erase_if(masks, [](const MaskedUpload& entry) { return !entry.Any(); });
    outMasks.swap(masks);
    clearMaskIndexLocked();
    std::swap(outMaskBytes, maskBytes);
    maskHulls.clear();
    invalidateIntervalsLocked();
    clearFilterLocked();
}

void ResidentUploads::invalidateIntervalsLocked() const {
    pendingIntervalsDirty = true;
    pendingIndexed = 0;
    hullsIndexed = 0;
}

void ResidentUploads::ensureIntervalsLocked() const {
    if (!pendingIntervalsDirty && pendingIndexed == pending.size() && hullsIndexed == maskHulls.size()) return;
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
    pendingIntervals.insert(pendingIntervals.end(), maskHulls.begin() + static_cast<std::ptrdiff_t>(hullsIndexed), maskHulls.end());
    hullsIndexed = maskHulls.size();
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
    return !pending.empty() || !due.empty() || !masks.empty();
}

bool ResidentUploads::PendingOverlaps(const std::function<bool(std::uint64_t, std::uint64_t)>& overlaps) const {
    {
        std::shared_lock lock(mutex);
        if (!pendingIntervalsDirty && pendingIndexed == pending.size() && hullsIndexed == maskHulls.size()) return pendingOverlapsLocked(overlaps);
    }
    std::lock_guard lock(mutex);
    ensureIntervalsLocked();
    return pendingOverlapsLocked(overlaps);
}

bool ResidentUploads::PendingOverlapsRanges(std::span<const std::pair<std::uint64_t, std::uint64_t>> ranges, const std::function<bool(std::uint64_t, std::uint64_t)>& extra, std::uint64_t* probes) const {
    {
        std::shared_lock lock(mutex);
        if (!pendingIntervalsDirty && pendingIndexed == pending.size() && hullsIndexed == maskHulls.size()) return pendingOverlapsRangesLocked(ranges, extra, probes);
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
    std::erase_if(masks, [&](MaskedUpload& entry) {
        const auto pieces = residency.ResidentPieces(entry.guest, PageBytes);
        if (pieces.size() != 1u || pieces[0].guest != entry.guest || pieces[0].device.bytes != PageBytes) return true;
        entry.handle = pieces[0].device.handle;
        entry.offset = pieces[0].device.offset;
        entry.device = pieces[0].device.address;
        return false;
    });
    rebuildMaskIndexLocked();
    if (pending.empty()) return;
    std::vector<FlatUpload> kept;
    kept.reserve(pending.size());
    for (const auto& upload : pending) {
        for (const auto& piece : residency.ResidentPieces(upload.guest, upload.dataSize)) {
            kept.push_back({piece.device.handle, piece.device.offset, piece.guest, upload.data + (piece.guest - upload.guest), piece.device.bytes, piece.device.address, upload.order});
        }
    }
    pending.swap(kept);
    if (pending.empty()) pendingBytes.Clear();
}

void ResidentUploads::promoteDeferredLocked() {
    if (deferred.empty()) return;
    if (filter != nullptr) {
        for (const auto& [first, last] : deferred) filter->Add(first, last);
    }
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

void ResidentUploads::Discard(std::uint64_t address, std::uint64_t size) {
    if (size == 0u) return;
    std::lock_guard lock(mutex);
    const auto end = address + std::min(size, std::numeric_limits<std::uint64_t>::max() - address);
    bool changed = false;
    if (!due.empty() && overlapsAny(due, address, end)) {
        subtract(due, address, end);
        changed = true;
    }
    if (!deferred.empty() && overlapsAny(deferred, address, end)) {
        subtract(deferred, address, end);
        changed = true;
    }
    if (!masks.empty()) {
        bool maskChanged = false;
        for (auto& entry : masks) {
            if (entry.guest < end && entry.guest + PageBytes > address) {
                entry.Unmark(address, end - address);
                maskChanged = true;
            }
        }
        if (maskChanged) {
            std::erase_if(masks, [](const MaskedUpload& entry) { return !entry.Any(); });
            rebuildMaskIndexLocked();
            std::erase_if(maskHulls, [&](const auto& hull) { return hull.first < end && hull.second > address; });
            changed = true;
        }
    }
    if (!pending.empty()) {
        std::vector<FlatUpload> kept;
        kept.reserve(pending.size());
        bool trimmed = false;
        for (const auto& item : pending) {
            const auto itemEnd = item.guest + item.dataSize;
            if (itemEnd <= address || item.guest >= end) {
                kept.push_back(item);
                continue;
            }
            trimmed = true;
            if (item.guest < address) {
                const auto prefix = static_cast<std::size_t>(address - item.guest);
                kept.push_back({item.handle, item.offset, item.guest, item.data, prefix, item.device, item.order});
            }
            if (itemEnd > end) {
                const auto skip = static_cast<std::size_t>(end - item.guest);
                kept.push_back({item.handle, item.offset + skip, end, item.data + skip, static_cast<std::size_t>(itemEnd - end), item.device + skip, item.order});
            }
        }
        if (trimmed) {
            pending.swap(kept);
            if (pending.empty()) pendingBytes.Clear();
            changed = true;
        }
    }
    if (changed) {
        invalidateIntervalsLocked();
        clearFilterLocked();
    }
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
