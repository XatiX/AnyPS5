#include "prx/libSceAgcDriver/Unified/include/VulkanResidency.hpp"
#include "prx/libSceAgcDriver/Unified/include/CommandEncoder.hpp"
#include "prx/libSceAgcDriver/Graphics/include/MemoryAccounting.hpp"
#include "prx/libSceAgcDriver/Execution/include/GuestMemory.hpp"
#include "prx/libSceAgcDriver/Unified/include/RecordLoop.hpp"
#include "prx/libSceAgcDriver/Graphics/include/QueueSubmitter.hpp"
#include "prx/libSceAgcDriver/Graphics/include/Recorder.hpp"
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <array>
#include <chrono>

namespace AgcDriver::Unified {

namespace {

constexpr VkDeviceSize HeadroomBytes = VkDeviceSize{2048} << 20u;

VkBuffer bufferOf(std::uint64_t handle) {
    return reinterpret_cast<VkBuffer>(static_cast<std::uintptr_t>(handle));
}

}

VulkanResidency::VulkanResidency(const Graphics::Context& context) : context(context) {}

VulkanResidency::~VulkanResidency() {
    if (unresolved != VK_NULL_HANDLE || (outstanding && failure != VK_ERROR_DEVICE_LOST)) return;
    if (bindTimeline != VK_NULL_HANDLE) context.Function<PFN_vkDestroySemaphore>("vkDestroySemaphore")(context.device, bindTimeline, nullptr);
    for (const auto memory : poolMemory) {
        if (memory != VK_NULL_HANDLE) Graphics::MemoryAccounting::Free(context, memory);
    }
}

bool VulkanResidency::Supported(const Graphics::Context& context) {
    return context.sparseBinding && context.sparseResidencyBuffer && context.bufferDeviceAddress;
}

bool VulkanResidency::CreatePool(std::uint32_t pool) {
    std::lock_guard lock(mutex);
    if (failure != VK_SUCCESS || !type) return false;
    const VkMemoryAllocateFlagsInfo flags{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_FLAGS_INFO, nullptr, VK_MEMORY_ALLOCATE_DEVICE_ADDRESS_BIT, 0};
    VkMemoryAllocateInfo info{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, &flags};
    info.allocationSize = PoolBytes;
    info.memoryTypeIndex = *type;
    VkDeviceMemory memory = VK_NULL_HANDLE;
    if (Graphics::MemoryAccounting::Allocate(context, info, "recode residency", &memory) != VK_SUCCESS) return false;
    if (poolMemory.size() <= pool) poolMemory.resize(pool + 1, VK_NULL_HANDLE);
    poolMemory[pool] = memory;
    return true;
}

void VulkanResidency::DestroyPool(std::uint32_t pool) {
    std::lock_guard lock(mutex);
    if (unresolved != VK_NULL_HANDLE || (outstanding && failure != VK_ERROR_DEVICE_LOST) || pool >= poolMemory.size() || poolMemory[pool] == VK_NULL_HANDLE) return;
    Graphics::MemoryAccounting::Free(context, poolMemory[pool]);
    poolMemory[pool] = VK_NULL_HANDLE;
}

std::optional<DeviceBuffer> VulkanResidency::CreateBuffer(std::uint64_t bytes) {
    VkBufferCreateInfo info{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
    info.flags = VK_BUFFER_CREATE_SPARSE_BINDING_BIT | VK_BUFFER_CREATE_SPARSE_RESIDENCY_BIT;
    info.size = bytes;
    info.usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT | VK_BUFFER_USAGE_INDEX_BUFFER_BIT | VK_BUFFER_USAGE_VERTEX_BUFFER_BIT | VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT;
    std::vector<std::uint32_t> families{context.queueFamily};
    if (context.sparseQueue != VK_NULL_HANDLE && std::ranges::find(families, context.sparseFamily) == families.end()) families.push_back(context.sparseFamily);
    if (context.settleQueue != VK_NULL_HANDLE && std::ranges::find(families, context.settleFamily) == families.end()) families.push_back(context.settleFamily);
    if (families.size() > 1) {
        info.sharingMode = VK_SHARING_MODE_CONCURRENT;
        info.queueFamilyIndexCount = static_cast<std::uint32_t>(families.size());
        info.pQueueFamilyIndices = families.data();
    }
    VkBuffer buffer = VK_NULL_HANDLE;
    if (const auto created = context.Function<PFN_vkCreateBuffer>("vkCreateBuffer")(context.device, &info, nullptr, &buffer); created != VK_SUCCESS) {
        std::fprintf(stderr, "[recode-residency] mirror buffer of 0x%llx bytes not created: vkCreateBuffer result %d\n", static_cast<unsigned long long>(bytes), static_cast<int>(created));
        return std::nullopt;
    }
    VkMemoryRequirements requirements{};
    context.Function<PFN_vkGetBufferMemoryRequirements>("vkGetBufferMemoryRequirements")(context.device, buffer, &requirements);
    const bool aligned = requirements.alignment != 0 && requirements.alignment <= ChunkBytes && ChunkBytes % requirements.alignment == 0;
    {
        std::lock_guard lock(mutex);
        if (aligned && !type) type = context.DeviceMemoryType(requirements.memoryTypeBits, PoolBytes, "a recode residency pool");
        if (!aligned || (requirements.memoryTypeBits & (1u << *type)) == 0) {
            std::fprintf(stderr, "[recode-residency] mirror buffer of 0x%llx bytes refused: alignment 0x%llx, memory types 0x%x\n", static_cast<unsigned long long>(bytes), static_cast<unsigned long long>(requirements.alignment), requirements.memoryTypeBits);
            context.Function<PFN_vkDestroyBuffer>("vkDestroyBuffer")(context.device, buffer, nullptr);
            return std::nullopt;
        }
    }
    const VkBufferDeviceAddressInfo addressInfo{VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_INFO, nullptr, buffer};
    const auto address = context.Function<PFN_vkGetBufferDeviceAddressKHR>("vkGetBufferDeviceAddressKHR")(context.device, &addressInfo);
    if (address == 0) {
        std::fprintf(stderr, "[recode-residency] mirror buffer of 0x%llx bytes has no device address\n", static_cast<unsigned long long>(bytes));
        context.Function<PFN_vkDestroyBuffer>("vkDestroyBuffer")(context.device, buffer, nullptr);
        return std::nullopt;
    }
    return DeviceBuffer{static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(buffer)), address};
}

void VulkanResidency::DestroyBuffer(std::uint64_t handle) {
    if (unresolved == VK_NULL_HANDLE && (!outstanding || failure == VK_ERROR_DEVICE_LOST) && handle != 0) context.Function<PFN_vkDestroyBuffer>("vkDestroyBuffer")(context.device, bufferOf(handle), nullptr);
}

bool VulkanResidency::Bind(std::uint64_t handle, std::span<const ChunkBind> binds) {
    if (binds.empty()) return true;
    std::vector<VkSparseMemoryBind> sparse;
    sparse.reserve(binds.size());
    std::lock_guard lock(mutex);
    if (failure != VK_SUCCESS) return false;
    for (const auto& bind : binds) {
        if (bind.bound && (bind.chunk.pool >= poolMemory.size() || poolMemory[bind.chunk.pool] == VK_NULL_HANDLE)) return false;
        const auto memory = bind.bound ? poolMemory[bind.chunk.pool] : VK_NULL_HANDLE;
        sparse.push_back({bind.offset, ChunkBytes, memory, bind.bound ? bind.chunk.index * ChunkBytes : 0, 0});
    }
    const bool allBound = std::ranges::all_of(binds, &ChunkBind::bound);
    if (batched && allBound) {
        auto& list = queued[handle];
        list.insert(list.end(), sparse.begin(), sparse.end());
        counts.queued += sparse.size();
        return true;
    }
    blocked = flush(nullptr) != VK_SUCCESS;
    if (blocked) return false;
    if (!allBound) {
        CommandEncoder::Drain();
        if (const auto waitIdle = context.Function<PFN_vkQueueWaitIdle>("vkQueueWaitIdle"); waitIdle != nullptr) {
            if (context.queue != VK_NULL_HANDLE) {
                const Graphics::QueueAccess queueAccess(context.queue);
                const auto idle = waitIdle(context.queue);
                if (idle == VK_ERROR_DEVICE_LOST) {
                    stop(idle);
                    return false;
                }
            }
            if (context.settleQueue != VK_NULL_HANDLE) {
                std::unique_lock<std::mutex> settleLock;
                if (context.settleQueueMutex != nullptr) settleLock = std::unique_lock(*context.settleQueueMutex);
                const auto idle = waitIdle(context.settleQueue);
                if (idle == VK_ERROR_DEVICE_LOST) {
                    stop(idle);
                    return false;
                }
            }
        }
    }
    const VkSparseBufferMemoryBindInfo bufferBinds{bufferOf(handle), static_cast<std::uint32_t>(sparse.size()), sparse.data()};
    VkBindSparseInfo bind{VK_STRUCTURE_TYPE_BIND_SPARSE_INFO};
    bind.bufferBindCount = 1;
    bind.pBufferBinds = &bufferBinds;
    VkTimelineSemaphoreSubmitInfo waitInfo{VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO};
    if (recorderSignal) {
        waitInfo.waitSemaphoreValueCount = 1;
        waitInfo.pWaitSemaphoreValues = &bindValue;
        bind.waitSemaphoreCount = 1;
        bind.pWaitSemaphores = &bindTimeline;
        bind.pNext = &waitInfo;
    }
    const VkFenceCreateInfo fenceInfo{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
    VkFence fence = VK_NULL_HANDLE;
    const auto created = context.Function<PFN_vkCreateFence>("vkCreateFence")(context.device, &fenceInfo, nullptr, &fence);
    if (created != VK_SUCCESS) {
        if (created == VK_ERROR_DEVICE_LOST) stop(created);
        return false;
    }
    const auto waitFence = context.Function<PFN_vkWaitForFences>("vkWaitForFences");
    const bool ownQueue = context.sparseQueue != VK_NULL_HANDLE && context.sparseQueueMutex != nullptr;
    VkResult submitted = VK_SUCCESS;
    VkResult waited = VK_SUCCESS;
    const auto start = std::chrono::steady_clock::now();
    {
        std::unique_lock<std::mutex> queueLock;
        std::unique_lock<Loop::RecordMutexType> recordLock(Loop::RecordMutex(), std::defer_lock);
        if (ownQueue) queueLock = std::unique_lock(*context.sparseQueueMutex);
        else if (!GuestMemory::GpuMutex().HeldByThisThread() && !Loop::RecordMutex().HeldByThisThread()) recordLock.lock();
        const Graphics::QueueAccess queueAccess(ownQueue ? VK_NULL_HANDLE : context.queue);
        submitted = [&] {
            std::shared_lock gate(GuestMemory::SubmitGate());
            return context.Function<PFN_vkQueueBindSparse>("vkQueueBindSparse")(ownQueue ? context.sparseQueue : context.queue, 1, &bind, fence);
        }();
        if (submitted == VK_SUCCESS) {
            waited = waitFence(context.device, 1, &fence, VK_TRUE, UINT64_MAX);
            if (waited != VK_SUCCESS && waited != VK_ERROR_DEVICE_LOST) waited = waitFence(context.device, 1, &fence, VK_TRUE, UINT64_MAX);
        }
    }
    ++counts.syncCalls;
    ++counts.calls;
    counts.chunks += sparse.size();
    counts.nanoseconds += static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - start).count());
    if (waited != VK_SUCCESS && waited != VK_ERROR_DEVICE_LOST) unresolved = fence;
    else context.Function<PFN_vkDestroyFence>("vkDestroyFence")(context.device, fence, nullptr);
    if (submitted == VK_ERROR_DEVICE_LOST) stop(submitted);
    if (waited != VK_SUCCESS) stop(waited);
    if (submitted == VK_SUCCESS && waited == VK_SUCCESS) recorderSignal = false;
    return submitted == VK_SUCCESS && waited == VK_SUCCESS;
}

VkResult VulkanResidency::stop(VkResult result) {
    failure = result;
    if (result == VK_ERROR_DEVICE_LOST) Graphics::ReportDeviceLost();
    return result;
}

bool VulkanResidency::Blocked() const {
    std::lock_guard lock(mutex);
    return blocked || failure != VK_SUCCESS;
}

VkResult VulkanResidency::Failure() const {
    std::lock_guard lock(mutex);
    return failure;
}

void VulkanResidency::SetBatched(bool enabled) {
    std::lock_guard lock(mutex);
    batched = enabled;
}

bool VulkanResidency::Queued() const {
    std::lock_guard lock(mutex);
    return !queued.empty() || outstanding.has_value();
}

VkResult VulkanResidency::timeline() {
    if (bindTimeline != VK_NULL_HANDLE) return VK_SUCCESS;
    VkSemaphoreTypeCreateInfo typeInfo{VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO};
    typeInfo.semaphoreType = VK_SEMAPHORE_TYPE_TIMELINE;
    typeInfo.initialValue = 0;
    const VkSemaphoreCreateInfo info{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO, &typeInfo};
    const auto result = context.Function<PFN_vkCreateSemaphore>("vkCreateSemaphore")(context.device, &info, nullptr, &bindTimeline);
    if (result != VK_SUCCESS) bindTimeline = VK_NULL_HANDLE;
    return result;
}

VkResult VulkanResidency::Flush(Graphics::Recorder* recorder, bool required) {
    std::lock_guard lock(mutex);
    auto result = flush(recorder);
    if (required && result != VK_SUCCESS && failure == VK_SUCCESS) {
        result = flush(recorder);
        if (result != VK_SUCCESS && failure == VK_SUCCESS) stop(result);
    }
    blocked = result != VK_SUCCESS;
    return result;
}

VkResult VulkanResidency::flush(Graphics::Recorder* recorder) {
    if (failure != VK_SUCCESS) return failure;
    if (!queued.empty() && !outstanding) {
        const auto created = timeline();
        if (created != VK_SUCCESS) return created == VK_ERROR_DEVICE_LOST ? stop(created) : created;
        std::vector<VkSparseBufferMemoryBindInfo> buffers;
        std::size_t chunks = 0;
        for (const auto& [handle, list] : queued) {
            buffers.push_back({bufferOf(handle), static_cast<std::uint32_t>(list.size()), list.data()});
            chunks += list.size();
        }
        const auto start = std::chrono::steady_clock::now();
        const auto sent = submit(buffers, bindTimeline, bindValue + 1);
        ++counts.calls;
        counts.chunks += chunks;
        counts.nanoseconds += static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - start).count());
        if (sent != VK_SUCCESS) return sent == VK_ERROR_DEVICE_LOST ? stop(sent) : sent;
        queued.clear();
        outstanding.emplace(bindTimeline, ++bindValue);
    }
    if (!outstanding) return VK_SUCCESS;
    const auto& [signal, value] = *outstanding;
    if (recorder != nullptr) {
        recorder->HoldNextSubmit(signal, value);
    } else {
        const VkSemaphoreWaitInfo wait{VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO, nullptr, 0, 1, &signal, &value};
        const auto waited = context.Function<PFN_vkWaitSemaphoresKHR>("vkWaitSemaphoresKHR")(context.device, &wait, UINT64_MAX);
        if (waited != VK_SUCCESS) return waited == VK_ERROR_DEVICE_LOST ? stop(waited) : waited;
    }
    recorderSignal = recorder != nullptr;
    outstanding.reset();
    return queued.empty() ? VK_SUCCESS : flush(recorder);
}

VkResult VulkanResidency::submit(std::span<const VkSparseBufferMemoryBindInfo> buffers, VkSemaphore signal, std::uint64_t value) {
    VkBindSparseInfo bind{VK_STRUCTURE_TYPE_BIND_SPARSE_INFO};
    bind.bufferBindCount = static_cast<std::uint32_t>(buffers.size());
    bind.pBufferBinds = buffers.data();
    VkTimelineSemaphoreSubmitInfo signalInfo{VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO};
    if (bindValue != 0) {
        signalInfo.waitSemaphoreValueCount = 1;
        signalInfo.pWaitSemaphoreValues = &bindValue;
        bind.waitSemaphoreCount = 1;
        bind.pWaitSemaphores = &signal;
    }
    signalInfo.signalSemaphoreValueCount = 1;
    signalInfo.pSignalSemaphoreValues = &value;
    bind.signalSemaphoreCount = 1;
    bind.pSignalSemaphores = &signal;
    bind.pNext = &signalInfo;
    const bool ownQueue = context.sparseQueue != VK_NULL_HANDLE && context.sparseQueueMutex != nullptr;
    std::unique_lock<std::mutex> queueLock;
    std::unique_lock<Loop::RecordMutexType> recordLock(Loop::RecordMutex(), std::defer_lock);
    if (ownQueue) queueLock = std::unique_lock(*context.sparseQueueMutex);
    else if (!GuestMemory::GpuMutex().HeldByThisThread() && !Loop::RecordMutex().HeldByThisThread()) recordLock.lock();
    const Graphics::QueueAccess queueAccess(ownQueue ? VK_NULL_HANDLE : context.queue);
    std::shared_lock gate(GuestMemory::SubmitGate());
    return context.Function<PFN_vkQueueBindSparse>("vkQueueBindSparse")(ownQueue ? context.sparseQueue : context.queue, 1, &bind, VK_NULL_HANDLE);
}

BindCounts VulkanResidency::TakeCounts() {
    std::lock_guard lock(mutex);
    return std::exchange(counts, BindCounts{});
}

std::uint64_t VulkanResidency::BudgetBytes() const {
    std::uint32_t known = 0;
    std::uint64_t owned = 0;
    {
        std::lock_guard lock(mutex);
        if (!type) return 0;
        known = *type;
        for (const auto memory : poolMemory) owned += memory != VK_NULL_HANDLE ? PoolBytes : 0;
    }
    const auto report = context.ReportedHeap(context.memory.memoryTypes[known].heapIndex);
    if (report.budget == 0) return 0;
    const auto spare = report.usage < report.budget ? report.budget - report.usage : 0;
    const auto room = owned + spare;
    return std::max(room > HeadroomBytes ? room - HeadroomBytes : MinimumBudgetBytes, MinimumBudgetBytes);
}

}
