#include "prx/libSceAgcDriver/Unified/include/ResidentUploads.hpp"
#include "prx/libSceAgcDriver/Unified/include/MemoryCore.hpp"
#include <algorithm>
#include <cstring>
#include <utility>

namespace AgcDriver::Unified {

ResidentUploads::ResidentUploads(Residency& residency, Committed committed) : residency(residency), committed(committed) {}

void ResidentUploads::SetView(View next) {
    std::lock_guard lock(mutex);
    view = next;
}

void ResidentUploads::SetAccessible(Accessible next) {
    std::lock_guard lock(mutex);
    accessible = next;
}

void ResidentUploads::SetReader(Reader next) {
    std::lock_guard lock(mutex);
    reader = next;
}

void ResidentUploads::copy(std::byte* destination, std::uint64_t address, std::size_t bytes) const {
    if (view != nullptr) {
        if (const auto* alias = view(address, bytes); alias != nullptr && (reader == nullptr || alias != reinterpret_cast<const std::byte*>(address))) {
            std::memcpy(destination, alias, bytes);
            return;
        }
    }
    if (reader != nullptr) reader(address, std::span<std::byte>(destination, bytes));
    else std::memcpy(destination, reinterpret_cast<const std::byte*>(address), bytes);
}

void ResidentUploads::snapshot(std::uint64_t address, std::uint64_t size, bool full) {
    std::uint64_t covered = 0;
    for (const auto& piece : residency.ResidentPieces(address, size)) {
        const auto cursor = piece.guest;
        const auto stop = piece.guest + piece.device.bytes;
        const auto len = static_cast<std::size_t>(stop - cursor);
        if (full) {
            covered += piece.device.bytes;
            const std::size_t dataOffset = pendingBytes.Size();
            auto* dst = pendingBytes.Allocate(len);
            const bool complete = committed == nullptr || (accessible != nullptr && accessible(reinterpret_cast<const void*>(cursor), len, false));
            if (complete) {
                copy(dst, cursor, len);
            } else {
                std::memset(dst, 0, len);
                for (const auto& [from, to] : committed(cursor, len, false)) {
                    copy(dst + (from - cursor), from, static_cast<std::size_t>(to - from));
                }
            }
            ++counts.fullUploads;
            counts.fullBytes += len;
            pending.push_back(FlatUpload{piece.device.handle, piece.device.offset, cursor, dataOffset, len});
            if (busy && complete) busy->StageBusy(cursor, {dst, len});
            else if (busy) busy->ForgetBusy(cursor, len);
            continue;
        }
        if (committed == nullptr || (accessible != nullptr && accessible(reinterpret_cast<const void*>(cursor), len, false))) {
            covered += len;
            const std::size_t dataOffset = pendingBytes.Size();
            auto* dst = pendingBytes.Allocate(len);
            copy(dst, cursor, len);
            ++counts.dirtyUploads;
            counts.dirtyBytes += len;
            pending.push_back(FlatUpload{piece.device.handle, piece.device.offset, cursor, dataOffset, len});
            if (busy) busy->StageBusy(cursor, {dst, len});
        } else {
            const auto readable = committed(cursor, len, false);
            for (const auto& [from, to] : readable) {
                const auto subLen = static_cast<std::size_t>(to - from);
                covered += subLen;
                const std::size_t dataOffset = pendingBytes.Size();
                auto* dst = pendingBytes.Allocate(subLen);
                copy(dst, from, subLen);
                ++counts.dirtyUploads;
                counts.dirtyBytes += subLen;
                pending.push_back(FlatUpload{piece.device.handle, piece.device.offset + (from - cursor), from, dataOffset, subLen});
                if (busy) busy->StageBusy(from, {dst, subLen});
            }
        }
    }
    counts.skippedBytes += size - covered;
}

void ResidentUploads::NoteDirty(std::span<const DirtyRange> ranges) {
    std::lock_guard lock(mutex);
    for (const auto& range : ranges) {
        if (range.size != 0) snapshot(range.address, range.size, false);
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
    return taken;
}

void ResidentUploads::TakeFlat(std::vector<FlatUpload>& outUploads, UploadByteSlab& outBytes) {
    outUploads.clear();
    outBytes.Clear();
    std::lock_guard lock(mutex);
    outUploads.swap(pending);
    std::swap(outBytes, pendingBytes);
}

std::vector<GuestSpan> ResidentUploads::PendingPages() const {
    std::lock_guard lock(mutex);
    std::vector<GuestSpan> ranges;
    ranges.reserve(pending.size());
    for (const auto& upload : pending) ranges.push_back({upload.guest, upload.dataSize});
    return ranges;
}

bool ResidentUploads::Pending() const {
    std::lock_guard lock(mutex);
    return !pending.empty();
}

bool ResidentUploads::PendingOverlaps(const std::function<bool(std::uint64_t, std::uint64_t)>& overlaps) const {
    std::lock_guard lock(mutex);
    for (const auto& item : pending) {
        if (item.dataSize != 0u && overlaps(item.guest, item.guest + item.dataSize)) return true;
    }
    return false;
}

void ResidentUploads::retainResidentUploads() {
    if (pending.empty()) return;
    std::vector<FlatUpload> retained;
    retained.reserve(pending.size());
    for (const auto& upload : pending) {
        for (const auto& piece : residency.ResidentPieces(upload.guest, upload.dataSize)) {
            const auto skip = static_cast<std::size_t>(piece.guest - upload.guest);
            retained.push_back({upload.handle, upload.offset + skip, piece.guest, upload.dataOffset + skip, static_cast<std::size_t>(piece.device.bytes)});
        }
    }
    pending.swap(retained);
    if (pending.empty()) pendingBytes.Clear();
}

std::vector<GuestSpan> ResidentUploads::Evict(std::uint64_t frame) {
    std::lock_guard lock(mutex);
    auto evicted = residency.Evict(frame);
    counts.evictedRanges += evicted.size();
    if (!evicted.empty()) retainResidentUploads();
    if (busy) {
        for (const auto& span : evicted) busy->ForgetBusy(span.address, span.size);
    }
    return evicted;
}

std::vector<GuestSpan> ResidentUploads::Release(const std::vector<GuestSpan>& spans, const std::vector<GuestSpan>& excluded) {
    std::lock_guard lock(mutex);
    auto released = residency.ReleaseChunks(spans, excluded);
    if (!released.empty()) retainResidentUploads();
    if (busy) {
        for (const auto& span : released) busy->ForgetBusy(span.address, span.size);
    }
    return released;
}

UploadCounts ResidentUploads::Counts() const {
    std::lock_guard lock(mutex);
    return counts;
}

}
