#include "prx/libSceAgcDriver/Unified/src/ResidencyService/Shared.hpp"

namespace AgcDriver::Unified {

namespace {

constexpr std::uint64_t UploadTimingKey = 0x7ec0de02;

constexpr std::size_t StagingMinBytes = std::size_t{1} << 20u;
constexpr std::size_t StagingChunkBytes = std::size_t{8} << 20u;
constexpr std::size_t StagingSuballocMaxBytes = std::size_t{4} << 20u;
constexpr std::size_t StagingIdleBytes = std::size_t{64} << 20u;

}

std::shared_ptr<Graphics::Buffer> ResidencyService::staging(std::size_t bytes) {
    const auto rounded = std::bit_ceil(std::max(bytes, StagingMinBytes));
    constexpr std::size_t StagingMaxPoolBytes = 16u * 1024u * 1024u;
    if (rounded > StagingMaxPoolBytes) {
        ++stagingCreated;
        return std::make_shared<Graphics::Buffer>(*context, rounded, VK_BUFFER_USAGE_TRANSFER_SRC_BIT);
    }
    std::shared_ptr<Graphics::Buffer> reused;
    std::size_t idle = 0;
    for (const auto& buffer : stagingPool) {
        if (buffer.use_count() != 1) continue;
        if (reused == nullptr && buffer->Bytes().size() == rounded) {
            reused = buffer;
            continue;
        }
        idle += buffer->Bytes().size();
    }
    const std::size_t needed = reused != nullptr ? 0u : rounded;
    if (idle + needed > StagingIdleBytes) {
        std::erase_if(stagingPool, [&](const std::shared_ptr<Graphics::Buffer>& buffer) {
            if (idle + needed <= StagingIdleBytes || buffer == reused || buffer.use_count() != 1) return false;
            idle -= buffer->Bytes().size();
            return true;
        });
    }
    if (reused != nullptr) {
        ++stagingReused;
        return reused;
    }
    auto created = std::make_shared<Graphics::Buffer>(*context, rounded, VK_BUFFER_USAGE_TRANSFER_SRC_BIT);
    stagingPool.push_back(created);
    ++stagingCreated;
    return created;
}

UploadRoom ResidencyService::openRoom() {
    std::lock_guard lock(rooms.mutex);
    ++rooms.asked;
    for (std::size_t looked = 0; looked < rooms.buffers.size(); ++looked) {
        rooms.next = (rooms.next + 1u) % rooms.buffers.size();
        const auto& buffer = rooms.buffers[rooms.next];
        if (buffer.use_count() != 1) continue;
        return {buffer->Bytes().data(), buffer->Bytes().size(), reinterpret_cast<std::uint64_t>(buffer->Handle()), buffer};
    }
    return {};
}

void ResidencyService::supplyRooms() {
    std::size_t missing = 0;
    {
        std::lock_guard lock(rooms.mutex);
        if (rooms.unusable) return;
        if (++rooms.supplies % RoomPool::Supplies == 0u) rooms.idle = std::max(RoomPool::FewestIdle, rooms.idle * 3u / 4u);
        rooms.idle = std::max(rooms.idle, std::exchange(rooms.asked, 0u) + 1u);
        const auto idle = static_cast<std::size_t>(std::ranges::count_if(rooms.buffers, [](const auto& buffer) { return buffer.use_count() == 1; }));
        missing = std::min(rooms.idle - std::min(rooms.idle, idle), RoomPool::Most - std::min(RoomPool::Most, rooms.buffers.size()));
    }
    for (; missing != 0u; --missing) {
        auto buffer = std::make_shared<Graphics::Buffer>(*context, UploadRooms::RoomBytes, VK_BUFFER_USAGE_TRANSFER_SRC_BIT, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT | VK_MEMORY_PROPERTY_HOST_CACHED_BIT);
        const bool usable = buffer->Mapped() && buffer->HostCached();
        std::lock_guard lock(rooms.mutex);
        rooms.unusable = !usable;
        if (!usable) return;
        rooms.buffers.push_back(std::move(buffer));
    }
}

std::size_t ResidencyService::recordFromRooms(VkCommandBuffer commands, std::vector<std::shared_ptr<void>>& kept) {
    restUploadsScratch.clear();
    copyRegionsScratch.clear();
    const UploadRoom* room = nullptr;
    std::uint64_t target = 0;
    std::size_t recorded = 0;
    const auto copy = [&] {
        if (!copyRegionsScratch.empty()) cmdCopyBufferFn(commands, bufferOf(room->handle), bufferOf(target), static_cast<std::uint32_t>(copyRegionsScratch.size()), copyRegionsScratch.data());
        copyRegionsScratch.clear();
    };
    for (const auto& upload : takenUploadsScratch) {
        const auto* held = room;
        if (held == nullptr || !held->Holds(upload.data)) {
            const auto found = std::ranges::find_if(takenRoomsScratch, [&](const UploadRoom& other) { return other.Holds(upload.data); });
            held = found != takenRoomsScratch.end() ? &*found : nullptr;
        }
        if (held == nullptr || upload.dataSize == 0u) {
            restUploadsScratch.push_back(upload);
            continue;
        }
        if (held != room || upload.handle != target) copy();
        room = held;
        target = upload.handle;
        copyRegionsScratch.push_back(VkBufferCopy{static_cast<VkDeviceSize>(upload.data - held->bytes), upload.offset, upload.dataSize});
        roomBytes += upload.dataSize;
        ++recorded;
    }
    copy();
    roomUploads += recorded;
    for (auto& taken : takenRoomsScratch) kept.push_back(taken.keep);
    return recorded;
}

void ResidencyService::refreshPendingLocked() {
    if (device && device->Blocked()) {
        bindBlocked.store(true, std::memory_order_release);
        if (const auto failure = device->Failure(); failure != VK_SUCCESS) bindFailure.store(failure, std::memory_order_release);
    }
    const bool queuedBinds = device != nullptr && device->Queued();
    bindsQueued.store(queuedBinds, std::memory_order_release);
    pendingWork.store((uploads != nullptr && uploads->Pending()) || queuedBinds, std::memory_order_release);
}

bool ResidencyService::Pending() const {
    return attached.load(std::memory_order_acquire) && pendingWork.load(std::memory_order_acquire);
}

bool ResidencyService::Announced() const {
    return attached.load(std::memory_order_acquire) && (pendingFilter.Any() || bindsQueued.load(std::memory_order_acquire));
}

bool ResidencyService::PendingOverlaps(const std::function<bool(std::uint64_t, std::uint64_t)>& overlaps) const {
    if (!Announced()) return false;
    std::shared_lock lock(mutex);
    if (device != nullptr && device->Queued()) return true;
    return uploads != nullptr && uploads->PendingOverlaps(overlaps);
}

bool ResidencyService::PendingOverlapsRanges(std::span<const std::pair<std::uint64_t, std::uint64_t>> ranges, const std::function<bool(std::uint64_t, std::uint64_t)>& extra, std::uint64_t* probes) const {
    if (!Announced()) return false;
    if (!extra && !bindsQueued.load(std::memory_order_acquire) && !pendingFilter.MayOverlap(ranges)) return false;
    std::shared_lock lock(mutex);
    if (device != nullptr && device->Queued()) return true;
    return uploads != nullptr && uploads->PendingOverlapsRanges(ranges, extra, probes);
}

void ResidencyService::SetBatchedBinds(bool enabled) {
    std::lock_guard lock(mutex);
    batchedBinds = enabled;
    if (device) device->SetBatched(enabled);
    preparesOffRecordMutex.store(context.has_value() && (batchedBinds || (context->sparseQueue != VK_NULL_HANDLE && context->sparseQueueMutex != nullptr)), std::memory_order_release);
}

bool ResidencyService::scattersLocked(std::vector<FlatUpload>& taken, std::vector<MaskedUpload>& masks) {
    if (masks.empty() && taken.size() < UploadScatter::FewestBlocks) return false;
    if (!std::exchange(scatterMade, true)) scatter = UploadScatter::Make(*context);
    if (scatter == nullptr) {
        ResidentUploads::Flatten(taken, masks);
        return false;
    }
    ResidentUploads::Settle(taken, masks);
    if (UploadScatter::KeepNewest(taken)) ++scatterOverlaps;
    return true;
}

ResidencyService::StagingRoom ResidencyService::stagingRoom(std::size_t bytes) {
    if (bytes > StagingSuballocMaxBytes) return {staging(bytes), 0u, false};
    const std::size_t aligned = (activeStagingOffset + 255u) & ~std::size_t{255u};
    const bool renews = activeStaging == nullptr || aligned + bytes > activeStaging->Bytes().size();
    if (renews) activeStaging = staging(StagingChunkBytes);
    const auto offset = renews ? 0u : aligned;
    activeStagingOffset = offset + bytes;
    return {activeStaging, offset, true};
}

std::uint32_t ResidencyService::recordMasks(VkCommandBuffer commands, std::span<const MaskedUpload> masks, std::vector<std::shared_ptr<void>>& kept) {
    std::uint32_t recorded = 0;
    for (std::size_t at = 0; at < masks.size();) {
        std::size_t end = at;
        std::uint32_t blocks = 0;
        for (; end < masks.size(); ++end) {
            const auto more = UploadScatter::BlocksOf(masks[end]);
            if (end != at && UploadScatter::TableOffset((blocks + more) * UploadScatter::MaskedBytes) + (blocks + more) * sizeof(UploadScatter::Block) > StagingSuballocMaxBytes) break;
            blocks += more;
        }
        const auto gathered = blocks * UploadScatter::MaskedBytes;
        const auto table = UploadScatter::TableOffset(gathered);
        auto room = stagingRoom(table + blocks * sizeof(UploadScatter::Block));
        const auto bytes = room.buffer->Bytes().subspan(room.offset);
        static_cast<void>(UploadScatter::Describe(reinterpret_cast<UploadScatter::Block*>(bytes.data() + table), bytes.data(), 0u, masks.subspan(at, end - at)));
        at = end;
        scatter->Record(commands, room.buffer->Handle(), room.offset, gathered, blocks);
        recorded += blocks;
        if (!room.shared || kept.empty() || kept.back() != room.buffer) kept.push_back(std::move(room.buffer));
    }
    return recorded;
}

VkResult ResidencyService::FlushBinds(Graphics::Recorder* recorder, bool required) {
    if (!Attached() || !bindsQueued.load(std::memory_order_acquire)) return VK_SUCCESS;
    BindLock lock(*this, BindLock::Work::Submit);
    if (!Attached() || device == nullptr) return VK_SUCCESS;
    if (BindFailure() != VK_SUCCESS) return BindFailure();
    const auto result = device->Flush(recorder, required);
    refreshPendingLocked();
    return result;
}

std::optional<std::size_t> ResidencyService::Record(VkCommandBuffer commands, std::vector<std::shared_ptr<void>>& kept, bool required) {
    if (!Attached()) return 0;
    BindLock lock(*this, BindLock::Work::Submit);
    if (!Attached()) return 0;
    if (BindFailure() != VK_SUCCESS) return std::nullopt;
    const auto ordered = device->Flush(context->recorder, required);
    if (ordered != VK_SUCCESS) {
        refreshPendingLocked();
        return std::nullopt;
    }
    bindBlocked.store(false, std::memory_order_release);
    uploads->TakeFlat(takenUploadsScratch, takenBytesScratch, takenMasksScratch, takenMaskBytesScratch, &takenRoomsScratch);
    supplyRooms();
    struct InvalidateFailedRecord {
        const std::vector<FlatUpload>& items;
        const std::vector<MaskedUpload>& masks;
        int exceptions = std::uncaught_exceptions();
        ~InvalidateFailedRecord() {
            if (std::uncaught_exceptions() <= exceptions) return;
            for (const auto& item : items) MemoryCore::Get().ForgetBusy(item.guest, item.dataSize);
            for (const auto& entry : masks) MemoryCore::Get().ForgetBusy(entry.guest, PageBytes);
        }
    } invalidateFailedRecord{takenUploadsScratch, takenMasksScratch};
    const auto& taken = takenUploadsScratch;
    const auto& masks = takenMasksScratch;
    refreshPendingLocked();
    if (taken.empty() && masks.empty()) return 0;
    const bool scatters = scattersLocked(takenUploadsScratch, takenMasksScratch);
    std::vector<GuestSpan> spans;
    spans.reserve(taken.size() + masks.size());
    for (const auto& upload : taken) spans.push_back({upload.guest, upload.dataSize});
    for (const auto& entry : masks) spans.push_back({entry.guest, PageBytes});
    auto invalidate = [ranges = std::move(spans)] {
        for (const auto& range : ranges) MemoryCore::Get().ForgetBusy(range.address, range.size);
    };
    if (context->recorder != nullptr && context->recorder->RecordingInto(commands)) context->recorder->OnDiscard(std::move(invalidate));
    else invalidate();
    std::size_t uploadBytes = 0;
    for (const auto& upload : taken) uploadBytes += upload.dataSize;
    uploadBytes += masks.size() * PageBytes;
    if (Downgrades::Watching()) {
        for (const auto& upload : taken) {
            Downgrades::WatchTouch("an upload recorded into the mirror", upload.guest, upload.dataSize);
            Downgrades::WatchWords("that upload", upload.guest, std::span<const std::byte>(upload.data, upload.dataSize));
        }
        for (const auto& entry : masks) Downgrades::WatchTouch("changed words of a page recorded into the mirror", entry.guest, PageBytes);
    }
    auto* const recorder = context->recorder != nullptr && context->recorder->RecordingInto(commands) ? context->recorder : nullptr;
    const auto timing = recorder != nullptr ? recorder->BeginGpuTiming(UploadTimingKey) : Graphics::Recorder::NoTiming;
    Graphics::RecordMemoryBarrier(*context, commands, ResidentStages, VK_PIPELINE_STAGE_TRANSFER_BIT | (scatters ? VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT : 0u), ResidentAccess, VK_ACCESS_TRANSFER_WRITE_BIT | (scatters ? (VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT) : 0u));
    if (cmdCopyBufferFn == nullptr) cmdCopyBufferFn = context->Function<PFN_vkCmdCopyBuffer>("vkCmdCopyBuffer");
    bool scattered = false;
    const bool direct = scatters && !takenRoomsScratch.empty();
    if (direct) static_cast<void>(recordFromRooms(commands, kept));
    const std::span<const FlatUpload> rest = direct ? restUploadsScratch : takenUploadsScratch;
    if (scatters) scatter->Begin();
    std::uint32_t maskBlocks = 0;
    for (const auto& entry : masks) maskBlocks += UploadScatter::BlocksOf(entry);
    const auto maskBytes = maskBlocks * UploadScatter::MaskedBytes;
    std::span<const MaskedUpload> open = masks;
    for (std::size_t chunkStart = 0; chunkStart < rest.size();) {
        std::size_t chunkEnd = chunkStart;
        std::size_t chunkBytes = 0;
        while (chunkEnd < rest.size()) {
            const auto nextSize = rest[chunkEnd].dataSize;
            if (chunkEnd > chunkStart && chunkBytes + nextSize > StagingChunkBytes) break;
            chunkBytes += nextSize;
            ++chunkEnd;
            if (chunkBytes >= StagingChunkBytes) break;
        }
        std::size_t gathered = 0;
        std::uint32_t blocks = 0;
        for (std::size_t idx = chunkStart; scatters && idx < chunkEnd; ++idx) {
            if (!UploadScatter::Fits(rest[idx])) continue;
            gathered += rest[idx].dataSize;
            blocks += UploadScatter::BlocksOf(rest[idx]);
        }
        const bool joined = !open.empty() && UploadScatter::Holds(gathered + maskBytes, blocks + maskBlocks);
        if (!joined && !UploadScatter::Holds(gathered, blocks)) {
            gathered = 0;
            blocks = 0;
        }
        const auto pieceBytes = gathered;
        if (joined) {
            gathered += maskBytes;
            blocks += maskBlocks;
            chunkBytes += maskBytes;
        }
        const auto table = UploadScatter::TableOffset(gathered);
        const auto alone = table + blocks * sizeof(UploadScatter::Block);
        chunkBytes += alone - gathered;
        auto room = stagingRoom(chunkBytes);
        auto& staging = room.buffer;
        const auto baseOffset = room.offset;
        const bool suballoc = room.shared;
        const auto bytes = staging->Bytes().subspan(baseOffset);
        auto* block = reinterpret_cast<UploadScatter::Block*>(bytes.data() + table);
        std::size_t packed = 0;
        std::size_t at = alone;
        copyRegionsScratch.clear();
        std::uint64_t batchHandle = 0;
        const auto copyAlone = [&] {
            if (copyRegionsScratch.empty()) return;
            cmdCopyBufferFn(commands, staging->Handle(), bufferOf(batchHandle), static_cast<std::uint32_t>(copyRegionsScratch.size()), copyRegionsScratch.data());
            copyRegionsScratch.clear();
        };
        for (std::size_t idx = chunkStart; idx < chunkEnd; ++idx) {
            const auto& upload = rest[idx];
            if (upload.dataSize == 0u) continue;
            if (blocks != 0u && UploadScatter::Fits(upload)) {
                CpuCacheProfile::CopyNonTemporal(bytes.data() + packed, upload.data, upload.dataSize);
                block = UploadScatter::Describe(block, packed, upload);
                packed += upload.dataSize;
                continue;
            }
            CpuCacheProfile::CopyNonTemporal(bytes.data() + at, upload.data, upload.dataSize);
            if (upload.handle != batchHandle) {
                copyAlone();
                batchHandle = upload.handle;
            } else if (!copyRegionsScratch.empty()) {
                const auto dstBegin = upload.offset;
                const auto dstEnd = dstBegin + upload.dataSize;
                const bool overlaps = std::ranges::any_of(copyRegionsScratch, [&](const VkBufferCopy& prev) {
                    return prev.dstOffset < dstEnd && dstBegin < prev.dstOffset + prev.size;
                });
                if (overlaps) {
                    copyAlone();
                    Graphics::RecordMemoryBarrier(*context, commands, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_TRANSFER_WRITE_BIT);
                }
            }
            copyRegionsScratch.push_back(VkBufferCopy{baseOffset + at, upload.offset, upload.dataSize});
            at += upload.dataSize;
        }
        copyAlone();
        if (joined) {
            block = UploadScatter::Describe(block, bytes.data(), pieceBytes, open);
            open = {};
        }
        if (blocks != 0u) {
            scatter->Record(commands, staging->Handle(), baseOffset, gathered, blocks);
            scattered = true;
            scatterBlocks += blocks;
        }
        if (!suballoc || kept.empty() || kept.back() != staging) kept.push_back(std::move(staging));
        chunkStart = chunkEnd;
    }
    if (!open.empty()) {
        scatterBlocks += recordMasks(commands, open, kept);
        scattered = true;
    }
    scatterMasks += masks.size();
    if (scattered) {
        kept.push_back(scatter);
        ++scatterJobs;
    }
    Graphics::RecordMemoryBarrier(*context, commands, VK_PIPELINE_STAGE_TRANSFER_BIT | (scattered ? VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT : 0u), ResidentStages, VK_ACCESS_TRANSFER_WRITE_BIT | (scattered ? VK_ACCESS_SHADER_WRITE_BIT : 0u), ResidentAccess);
    if (recorder != nullptr) {
        recorder->EndGpuTiming(timing, uploadBytes);
        recorder->MarkCovered(ResidentAccess, ResidentStages);
    }
    takenRoomsScratch.clear();
    recordedUploads += taken.size() + masks.size();
    recordedBytes += uploadBytes;
    return taken.size() + masks.size();
}

}
