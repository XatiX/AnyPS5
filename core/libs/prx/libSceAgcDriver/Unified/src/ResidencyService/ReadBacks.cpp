#include "prx/libSceAgcDriver/Unified/src/ResidencyService/Shared.hpp"

namespace AgcDriver::Unified {

std::unique_ptr<Graphics::Buffer> ResidencyService::acquireReadBackStaging(std::size_t total) {
    std::unique_ptr<Graphics::Buffer> staging;
    {
        std::lock_guard poolLock(readBackStagingMutex);
        std::size_t bestIndex = readBackStagingPool.size();
        for (std::size_t i = 0; i < readBackStagingPool.size(); ++i) {
            if (readBackStagingPool[i]->Size() >= total && (bestIndex == readBackStagingPool.size() || readBackStagingPool[i]->Size() < readBackStagingPool[bestIndex]->Size())) {
                bestIndex = i;
            }
        }
        if (bestIndex < readBackStagingPool.size()) {
            staging = std::move(readBackStagingPool[bestIndex]);
            readBackStagingPool[bestIndex] = std::move(readBackStagingPool.back());
            readBackStagingPool.pop_back();
        }
    }
    if (staging == nullptr) {
        const auto allocBytes = std::bit_ceil(std::max<std::size_t>(total, std::size_t{65536}));
        staging = std::make_unique<Graphics::Buffer>(*context, allocBytes, VK_BUFFER_USAGE_TRANSFER_DST_BIT);
    }
    return staging;
}

void ResidencyService::releaseReadBackStaging(std::unique_ptr<Graphics::Buffer> buffer) {
    if (buffer != nullptr && buffer->Size() <= (std::size_t{16} << 20u) && attached.load(std::memory_order_acquire)) {
        std::lock_guard poolLock(readBackStagingMutex);
        if (readBackStagingPool.size() < 8u) readBackStagingPool.push_back(std::move(buffer));
    }
}

void ResidencyService::ensureSettleFunctions(const Graphics::Context& c) {
    if (settleAllocateFn != nullptr) return;
    settleAllocateFn = c.Function<PFN_vkAllocateCommandBuffers>("vkAllocateCommandBuffers");
    settleBeginFn = c.Function<PFN_vkBeginCommandBuffer>("vkBeginCommandBuffer");
    settleCopyFn = c.Function<PFN_vkCmdCopyBuffer>("vkCmdCopyBuffer");
    settleEndFn = c.Function<PFN_vkEndCommandBuffer>("vkEndCommandBuffer");
    settleCreateFenceFn = c.Function<PFN_vkCreateFence>("vkCreateFence");
    settleDestroyFenceFn = c.Function<PFN_vkDestroyFence>("vkDestroyFence");
    settleResetFencesFn = c.Function<PFN_vkResetFences>("vkResetFences");
    settleQueueSubmitFn = c.Function<PFN_vkQueueSubmit>("vkQueueSubmit");
    settleWaitForFencesFn = c.Function<PFN_vkWaitForFences>("vkWaitForFences");
    settleGetFenceStatusFn = c.Function<PFN_vkGetFenceStatus>("vkGetFenceStatus");
    settleFreeCmdFn = c.Function<PFN_vkFreeCommandBuffers>("vkFreeCommandBuffers");
}

std::optional<ResidencyService::AsyncReadBack> ResidencyService::SubmitReadBack(std::span<const std::pair<std::uint64_t, std::uint64_t>> ranges) {
    if (!Attached() || ranges.empty() || !ReadsOffGpuMutex()) return std::nullopt;
    std::unique_lock lock(mutex);
    if (!attached.load(std::memory_order_acquire) || detaching.load(std::memory_order_acquire) || !ReadsOffGpuMutex() || bindBlocked.load(std::memory_order_acquire)) return std::nullopt;
    if (device != nullptr && device->Queued()) {
        const auto flushed = device->Flush(nullptr, true);
        refreshPendingLocked();
        if (flushed != VK_SUCCESS) return std::nullopt;
    }
    std::vector<PendingUpload> pieces;
    std::size_t total = 0;
    for (const auto& [address, bytes] : ranges) {
        const auto end = address + bytes;
        for (auto at = address; at < end;) {
            const auto next = std::min(end, (at & ~(ChunkBytes - 1)) + ChunkBytes);
            const auto span = ledger->Translate(at, next - at);
            if (!span) {
                readBackMissedBytes += next - at;
            } else if (!pieces.empty() && pieces.back().handle == span->handle && pieces.back().offset + pieces.back().bytes.size() == span->offset && pieces.back().guest + pieces.back().bytes.size() == at) {
                pieces.back().bytes.resize(pieces.back().bytes.size() + (next - at));
                total += next - at;
            } else {
                pieces.push_back({span->handle, span->offset, at, std::vector<std::byte>(next - at)});
                total += next - at;
            }
            at = next;
        }
    }
    if (pieces.empty()) return AsyncReadBack{~std::uint32_t{0}, {}, 0};
    const ReadBackGuard readBackGuard(*this);
    lock.unlock();
    auto staging = acquireReadBackStaging(total);
    const auto& c = *context;
    std::uint32_t slotIndex = MaxAsyncReadBacks;
    bool ok = false;
    {
        std::lock_guard queueLock(*c.settleQueueMutex);
        for (std::uint32_t i = 0; i < MaxAsyncReadBacks; ++i) {
            if (!asyncReadBackSlots[i].inUse) {
                slotIndex = i;
                break;
            }
        }
        if (slotIndex < MaxAsyncReadBacks) {
            ensureSettleFunctions(c);
            auto& slot = asyncReadBackSlots[slotIndex];
            if (slot.fence == VK_NULL_HANDLE) {
                const VkFenceCreateInfo fenceInfo{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
                ok = settleCreateFenceFn(c.device, &fenceInfo, nullptr, &slot.fence) == VK_SUCCESS;
                if (!ok) slot.fence = VK_NULL_HANDLE;
            } else {
                ok = settleResetFencesFn(c.device, 1, &slot.fence) == VK_SUCCESS;
                if (!ok) {
                    settleDestroyFenceFn(c.device, slot.fence, nullptr);
                    slot.fence = VK_NULL_HANDLE;
                }
            }
            if (ok && slot.commands == VK_NULL_HANDLE) {
                VkCommandBufferAllocateInfo allocate{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
                allocate.commandPool = c.settlePool;
                allocate.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
                allocate.commandBufferCount = 1;
                ok = settleAllocateFn(c.device, &allocate, &slot.commands) == VK_SUCCESS;
                if (!ok) slot.commands = VK_NULL_HANDLE;
            }
            if (ok) {
                const VkCommandBufferBeginInfo begin{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, nullptr, VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT};
                ok = settleBeginFn(slot.commands, &begin) == VK_SUCCESS;
            }
            if (ok) {
                Graphics::RecordMemoryBarrier(c, slot.commands, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, ResidentWrites, VK_ACCESS_TRANSFER_READ_BIT);
                recordReadBackCopies(slot.commands, settleCopyFn, pieces, staging->Handle());
                Graphics::RecordMemoryBarrier(c, slot.commands, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT, VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_HOST_READ_BIT);
                ok = settleEndFn(slot.commands) == VK_SUCCESS;
            }
            if (ok) {
                VkSubmitInfo submit{VK_STRUCTURE_TYPE_SUBMIT_INFO};
                submit.commandBufferCount = 1;
                submit.pCommandBuffers = &slot.commands;
                std::shared_lock gate(GuestMemory::SubmitGate());
                ok = settleQueueSubmitFn(c.settleQueue, 1, &submit, slot.fence) == VK_SUCCESS;
            }
            if (ok) {
                slot.inUse = true;
                slot.staging = std::move(staging);
            } else {
                if (slot.commands != VK_NULL_HANDLE) {
                    settleFreeCmdFn(c.device, c.settlePool, 1, &slot.commands);
                    slot.commands = VK_NULL_HANDLE;
                }
                if (slot.fence != VK_NULL_HANDLE) {
                    settleDestroyFenceFn(c.device, slot.fence, nullptr);
                    slot.fence = VK_NULL_HANDLE;
                }
            }
        }
    }
    if (!ok) {
        releaseReadBackStaging(std::move(staging));
        if (slotIndex < MaxAsyncReadBacks) {
            std::lock_guard guard(mutex);
            ++readBackFailures;
        }
        return std::nullopt;
    }
    return AsyncReadBack{slotIndex, std::move(pieces), total};
}

bool ResidencyService::PollReadBack(AsyncReadBack& ticket, bool wait) {
    if (ticket.slot >= MaxAsyncReadBacks || !Attached()) return true;
    std::optional<ReadBackGuard> readBackGuard;
    {
        std::shared_lock lock(mutex);
        if (!attached.load(std::memory_order_acquire) || detaching.load(std::memory_order_acquire) || !context.has_value() || context->settleQueueMutex == nullptr) {
            ticket.pieces.clear();
            ticket.slot = ~std::uint32_t{0};
            return true;
        }
        readBackGuard.emplace(*this);
    }
    const auto& c = *context;
    std::unique_ptr<Graphics::Buffer> staging;
    {
        std::unique_lock queueLock(*c.settleQueueMutex);
        if (!asyncReadBackSlots[ticket.slot].inUse) {
            ticket.slot = ~std::uint32_t{0};
            return true;
        }
        const VkFence fence = asyncReadBackSlots[ticket.slot].fence;
        VkResult status = VK_NOT_READY;
        if (wait) {
            queueLock.unlock();
            status = settleWaitForFencesFn(c.device, 1, &fence, VK_TRUE, UINT64_MAX);
            queueLock.lock();
        } else {
            status = settleGetFenceStatusFn(c.device, fence);
            if (status == VK_NOT_READY) return false;
        }
        auto& slot = asyncReadBackSlots[ticket.slot];
        staging = std::move(slot.staging);
        slot.inUse = false;
        if (status != VK_SUCCESS) {
            if (slot.commands != VK_NULL_HANDLE) {
                settleFreeCmdFn(c.device, c.settlePool, 1, &slot.commands);
                slot.commands = VK_NULL_HANDLE;
            }
            if (slot.fence != VK_NULL_HANDLE) {
                settleDestroyFenceFn(c.device, slot.fence, nullptr);
                slot.fence = VK_NULL_HANDLE;
            }
            queueLock.unlock();
            releaseReadBackStaging(std::move(staging));
            ticket.pieces.clear();
            ticket.slot = ~std::uint32_t{0};
            std::lock_guard guard(mutex);
            ++readBackFailures;
            return true;
        }
    }
    staging->Invalidate();
    const auto bytes = staging->Bytes();
    std::size_t at = 0;
    for (auto& piece : ticket.pieces) {
        std::memcpy(piece.bytes.data(), bytes.data() + at, piece.bytes.size());
        at += piece.bytes.size();
    }
    releaseReadBackStaging(std::move(staging));
    {
        std::lock_guard guard(mutex);
        ++settleReadBacks;
        ++readBacks;
        readBackBytes += ticket.totalBytes;
    }
    ticket.slot = ~std::uint32_t{0};
    return true;
}

std::vector<PendingUpload> ResidencyService::ReadBack(std::span<const std::pair<std::uint64_t, std::uint64_t>> ranges) {
    std::vector<PendingUpload> pieces;
    if (!Attached() || ranges.empty()) return pieces;
    std::unique_lock lock(mutex);
    if (!attached.load(std::memory_order_acquire) || detaching.load(std::memory_order_acquire) || !context.has_value() || bindBlocked.load(std::memory_order_acquire)) return pieces;
    if (device != nullptr && device->Queued()) {
        const auto flushed = device->Flush(nullptr, true);
        refreshPendingLocked();
        if (flushed != VK_SUCCESS) return pieces;
    }
    std::size_t total = 0;
    for (const auto& [address, bytes] : ranges) {
        const auto end = address + bytes;
        for (auto at = address; at < end;) {
            const auto next = std::min(end, (at & ~(ChunkBytes - 1)) + ChunkBytes);
            const auto span = ledger->Translate(at, next - at);
            if (!span) {
                readBackMissedBytes += next - at;
            } else if (!pieces.empty() && pieces.back().handle == span->handle && pieces.back().offset + pieces.back().bytes.size() == span->offset && pieces.back().guest + pieces.back().bytes.size() == at) {
                pieces.back().bytes.resize(pieces.back().bytes.size() + (next - at));
                total += next - at;
            } else {
                pieces.push_back({span->handle, span->offset, at, std::vector<std::byte>(next - at)});
                total += next - at;
            }
            at = next;
        }
    }
    if (pieces.empty()) return pieces;
    const ReadBackGuard readBackGuard(*this);
    const bool offGpu = context->settleQueue != VK_NULL_HANDLE && context->settleQueueMutex != nullptr && context->settlePool != VK_NULL_HANDLE;
    if (offGpu) {
        lock.unlock();
        auto staging = acquireReadBackStaging(total);
        bool read = readOnSettleQueue(pieces, staging->Handle());
        if (read) {
            staging->Invalidate();
            const auto bytes = staging->Bytes();
            std::size_t at = 0;
            for (auto& piece : pieces) {
                std::memcpy(piece.bytes.data(), bytes.data() + at, piece.bytes.size());
                at += piece.bytes.size();
            }
        }
        releaseReadBackStaging(std::move(staging));
        lock.lock();
        if (!read) {
            ++readBackFailures;
            return {};
        }
        ++settleReadBacks;
        ++readBacks;
        readBackBytes += total;
        return pieces;
    }
    Graphics::Buffer staging(*context, total, VK_BUFFER_USAGE_TRANSFER_DST_BIT);
    {
        lock.unlock();
        Graphics::CommandBatch batch(*context);
        Graphics::RecordMemoryBarrier(*context, batch.Handle(), VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, ResidentAccess, VK_ACCESS_TRANSFER_READ_BIT);
        const auto copy = context->Function<PFN_vkCmdCopyBuffer>("vkCmdCopyBuffer");
        std::size_t at = 0;
        for (const auto& piece : pieces) {
            const VkBufferCopy region{piece.offset, at, piece.bytes.size()};
            copy(batch.Handle(), bufferOf(piece.handle), staging.Handle(), 1, &region);
            at += piece.bytes.size();
        }
        Graphics::RecordMemoryBarrier(*context, batch.Handle(), VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT, VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_HOST_READ_BIT);
        batch.SubmitAndWait();
        lock.lock();
    }
    staging.Invalidate();
    const auto bytes = staging.Bytes();
    std::size_t at = 0;
    for (auto& piece : pieces) {
        std::memcpy(piece.bytes.data(), bytes.data() + at, piece.bytes.size());
        at += piece.bytes.size();
    }
    ++readBacks;
    readBackBytes += total;
    return pieces;
}

bool ResidencyService::ReadsOffGpuMutex() const {
    return Attached() && context->settleQueue != VK_NULL_HANDLE && context->settleQueueMutex != nullptr && context->settlePool != VK_NULL_HANDLE;
}

void ResidencyService::recordReadBackCopies(VkCommandBuffer commands, PFN_vkCmdCopyBuffer copyFn, std::span<const PendingUpload> pieces, VkBuffer staging) {
    thread_local std::vector<VkBufferCopy> regions;
    std::size_t at = 0;
    for (std::size_t i = 0; i < pieces.size();) {
        const auto handle = pieces[i].handle;
        regions.clear();
        while (i < pieces.size() && pieces[i].handle == handle) {
            regions.push_back({pieces[i].offset, at, pieces[i].bytes.size()});
            at += pieces[i].bytes.size();
            ++i;
        }
        copyFn(commands, bufferOf(handle), staging, static_cast<std::uint32_t>(regions.size()), regions.data());
    }
    regions.clear();
}

std::optional<ResidencyService::InlineReadBack> ResidencyService::RecordInlineReadBack(const Graphics::Context& ctx, VkCommandBuffer commands, std::span<const std::pair<std::uint64_t, std::uint64_t>> ranges) {
    if (!Attached() || ranges.empty()) return std::nullopt;
    std::vector<InlinePiece> pieces;
    std::size_t total = 0;
    std::optional<ReadBackGuard> readBackGuard;
    {
        std::lock_guard lock(mutex);
        if (!attached.load(std::memory_order_acquire) || detaching.load(std::memory_order_acquire) || !context.has_value() || bindBlocked.load(std::memory_order_acquire)) return std::nullopt;
        if (device != nullptr && device->Queued()) {
            auto* const rec = context->recorder != nullptr && context->recorder->RecordingInto(commands) ? context->recorder : nullptr;
            const auto flushed = device->Flush(rec, true);
            refreshPendingLocked();
            if (flushed != VK_SUCCESS) return std::nullopt;
        }
        for (const auto& [address, bytes] : ranges) {
            const auto end = address + bytes;
            for (auto at = address; at < end;) {
                const auto next = std::min(end, (at & ~(ChunkBytes - 1)) + ChunkBytes);
                const auto span = ledger->Translate(at, next - at);
                if (!span) {
                    readBackMissedBytes += next - at;
                } else if (!pieces.empty() && pieces.back().handle == span->handle && pieces.back().offset + pieces.back().size == span->offset && pieces.back().guest + pieces.back().size == at) {
                    pieces.back().size += next - at;
                    total += next - at;
                } else {
                    pieces.push_back({span->handle, span->offset, at, static_cast<std::size_t>(next - at), total});
                    total += next - at;
                }
                at = next;
            }
        }
        if (pieces.empty()) return InlineReadBack{};
        readBackGuard.emplace(*this);
    }
    auto staging = acquireReadBackStaging(total);
    if (staging == nullptr) return std::nullopt;
    const auto copyFn = ctx.Function<PFN_vkCmdCopyBuffer>("vkCmdCopyBuffer");
    if (copyFn == nullptr) {
        releaseReadBackStaging(std::move(staging));
        return std::nullopt;
    }
    Graphics::RecordMemoryBarrier(ctx, commands, ResidentStages, VK_PIPELINE_STAGE_TRANSFER_BIT, ResidentAccess, VK_ACCESS_TRANSFER_READ_BIT);
    thread_local std::vector<VkBufferCopy> regions;
    for (std::size_t i = 0; i < pieces.size();) {
        const auto handle = pieces[i].handle;
        regions.clear();
        while (i < pieces.size() && pieces[i].handle == handle) {
            regions.push_back({pieces[i].offset, pieces[i].stagingOffset, pieces[i].size});
            ++i;
        }
        copyFn(commands, bufferOf(handle), staging->Handle(), static_cast<std::uint32_t>(regions.size()), regions.data());
    }
    regions.clear();
    Graphics::RecordMemoryBarrier(ctx, commands, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT, VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_HOST_READ_BIT);
    return InlineReadBack{std::move(staging), std::move(pieces), total};
}

void ResidencyService::CompleteInlineReadBack(InlineReadBack& readBack) {
    if (readBack.staging == nullptr) return;
    readBack.staging->Invalidate();
}

void ResidencyService::ReleaseInlineReadBack(InlineReadBack& readBack) {
    if (readBack.staging == nullptr) return;
    releaseReadBackStaging(std::move(readBack.staging));
    std::lock_guard lock(mutex);
    ++readBacks;
    readBackBytes += readBack.totalBytes;
}

bool ResidencyService::readOnSettleQueue(std::span<const PendingUpload> pieces, VkBuffer staging) {
    const auto& c = *context;
    std::unique_lock queueLock(*c.settleQueueMutex);
    ensureSettleFunctions(c);
    VkCommandBuffer commands = VK_NULL_HANDLE;
    if (!settleFreeCmds.empty()) {
        commands = settleFreeCmds.back();
        settleFreeCmds.pop_back();
    } else {
        VkCommandBufferAllocateInfo allocate{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
        allocate.commandPool = c.settlePool;
        allocate.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
        allocate.commandBufferCount = 1;
        if (settleAllocateFn(c.device, &allocate, &commands) != VK_SUCCESS) return false;
    }
    const VkCommandBufferBeginInfo begin{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, nullptr, VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT};
    bool done = settleBeginFn(commands, &begin) == VK_SUCCESS;
    if (done) {
        Graphics::RecordMemoryBarrier(c, commands, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, ResidentWrites, VK_ACCESS_TRANSFER_READ_BIT);
        recordReadBackCopies(commands, settleCopyFn, pieces, staging);
        Graphics::RecordMemoryBarrier(c, commands, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT, VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_HOST_READ_BIT);
        done = settleEndFn(commands) == VK_SUCCESS;
    }
    VkFence fence = VK_NULL_HANDLE;
    if (done && !settleFreeFences.empty()) {
        fence = settleFreeFences.back();
        settleFreeFences.pop_back();
        if (settleResetFencesFn(c.device, 1, &fence) != VK_SUCCESS) {
            settleDestroyFenceFn(c.device, fence, nullptr);
            fence = VK_NULL_HANDLE;
        }
    }
    if (done && fence == VK_NULL_HANDLE) {
        const VkFenceCreateInfo fenceInfo{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
        if (settleCreateFenceFn(c.device, &fenceInfo, nullptr, &fence) != VK_SUCCESS) {
            fence = VK_NULL_HANDLE;
            done = false;
        }
    }
    bool submitted = false;
    if (done) {
        VkSubmitInfo submit{VK_STRUCTURE_TYPE_SUBMIT_INFO};
        submit.commandBufferCount = 1;
        submit.pCommandBuffers = &commands;
        std::shared_lock gate(GuestMemory::SubmitGate());
        submitted = settleQueueSubmitFn(c.settleQueue, 1, &submit, fence) == VK_SUCCESS;
        done = submitted;
    }
    if (submitted) {
        queueLock.unlock();
        const bool waited = settleWaitForFencesFn(c.device, 1, &fence, VK_TRUE, UINT64_MAX) == VK_SUCCESS;
        queueLock.lock();
        if (waited) {
            settleFreeFences.push_back(fence);
            settleFreeCmds.push_back(commands);
        } else {
            settleDestroyFenceFn(c.device, fence, nullptr);
            settleFreeCmdFn(c.device, c.settlePool, 1, &commands);
            done = false;
        }
    } else {
        if (fence != VK_NULL_HANDLE) settleDestroyFenceFn(c.device, fence, nullptr);
        settleFreeCmdFn(c.device, c.settlePool, 1, &commands);
    }
    return done;
}

}
