#ifndef CORE_LIBS_PRX_LIBSCEAGCDRIVER_TESTS_UNIFIEDSPARSEMOCK_HPP
#define CORE_LIBS_PRX_LIBSCEAGCDRIVER_TESTS_UNIFIEDSPARSEMOCK_HPP

#include "prx/libSceAgcDriver/Unified/include/RecordLoop.hpp"
#include "prx/libSceAgcDriver/Unified/include/ResidencyService.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <exception>
#include <map>
#include <stdexcept>
#include <string_view>
#include <utility>
#include <vector>

namespace {
using namespace AgcDriver::Unified;
namespace Graphics = AgcDriver::Graphics;

alignas(ChunkBytes) std::array<std::byte, ChunkBytes> guest;
std::array<std::byte, ChunkBytes> expected;
struct Buffer {
    VkDeviceSize size{};
    VkDeviceMemory memory{};
    VkDeviceSize offset{};
};
struct Probe {
    std::uintptr_t next = 0x1000;
    std::map<VkBuffer, Buffer> buffers;
    std::map<VkDeviceMemory, std::vector<std::byte>> memory;
    VkResult createResult = VK_SUCCESS;
    VkResult waitResult = VK_SUCCESS;
    VkResult bindResult = VK_SUCCESS;
    VkBuffer target{};
    VkDeviceSize offset{};
    VkSemaphore timeline{};
    std::pair<VkSemaphore, std::uint64_t> accepted{}, waited{};
    unsigned creates{}, attempts{}, waits{}, copies{}, ordered{}, exact{}, reports{};
    bool teardown{};
    VkQueue queue{};
    VkFence fence{};
    VkResult syncResult = VK_SUCCESS;
    VkResult fenceResult = VK_SUCCESS;
    unsigned graphics{};
    unsigned syncBinds{}, unbinds{}, fenceWaits{}, destroyed{};
    VkBuffer source{};
    VkDeviceSize sourceOffset{};
    bool wrongOwner{}, dedicated{}, transientFence{}, transientBind{};
} probe;

template<class T> T handle() { return reinterpret_cast<T>(probe.next++); }

void require(bool ok, const char* message) {
    if (!ok) throw std::runtime_error(message);
}

VkResult createBuffer(VkDevice, const VkBufferCreateInfo* info, const VkAllocationCallbacks*, VkBuffer* out) {
    *out = handle<VkBuffer>();
    if (info->flags & VK_BUFFER_CREATE_SPARSE_BINDING_BIT) probe.target = *out;
    probe.buffers[*out].size = info->size;
    return VK_SUCCESS;
}
void requirements(VkDevice, VkBuffer buffer, VkMemoryRequirements* out) {
    *out = {probe.buffers.at(buffer).size, ChunkBytes, 1u};
}
VkResult allocate(VkDevice, const VkMemoryAllocateInfo* info, const VkAllocationCallbacks*, VkDeviceMemory* out) {
    *out = handle<VkDeviceMemory>();
    require(info->allocationSize <= 64u * 1024u * 1024u, "unexpected host allocation");
    probe.memory[*out].resize(info->allocationSize);
    return VK_SUCCESS;
}
VkResult bindMemory(VkDevice, VkBuffer buffer, VkDeviceMemory memory, VkDeviceSize offset) {
    auto& entry = probe.buffers.at(buffer);
    entry.memory = memory;
    entry.offset = offset;
    return VK_SUCCESS;
}
VkResult mapMemory(VkDevice, VkDeviceMemory memory, VkDeviceSize offset, VkDeviceSize, VkMemoryMapFlags, void** out) {
    *out = &probe.memory.at(memory).at(offset);
    return VK_SUCCESS;
}
VkResult createTimeline(VkDevice, const VkSemaphoreCreateInfo* info, const VkAllocationCallbacks*, VkSemaphore* out) {
    const auto* type = static_cast<const VkSemaphoreTypeCreateInfo*>(info->pNext);
    require(type && type->semaphoreType == VK_SEMAPHORE_TYPE_TIMELINE, "expected timeline");
    ++probe.creates;
    if (probe.createResult != VK_SUCCESS) return probe.createResult;
    *out = probe.timeline = handle<VkSemaphore>();
    return VK_SUCCESS;
}
VkResult bindSparse(VkQueue queue, std::uint32_t count, const VkBindSparseInfo* info, VkFence fence) {
    if (probe.teardown) return VK_SUCCESS;
    if (queue != probe.queue || (!probe.dedicated && !Loop::RecordMutex().HeldByThisThread())) probe.wrongOwner = true;
    if (fence) {
        require(count == 1 && info->bufferBindCount == 1 && info->pBufferBinds->bindCount == 1, "expected one synchronous bind");
        if (info->pBufferBinds->pBinds->memory) ++probe.syncBinds;
        else ++probe.unbinds;
        if (probe.syncResult == VK_SUCCESS) probe.fence = fence;
        return probe.syncResult;
    }
    require(count == 1 && info->bufferBindCount == 1, "expected deferred bind");
    const auto& buffer = info->pBufferBinds[0];
    require(buffer.buffer == probe.target && buffer.bindCount == 1, "wrong sparse buffer");
    const auto& bind = buffer.pBinds[0];
    require(bind.resourceOffset == probe.offset && bind.size == ChunkBytes && bind.memory, "wrong sparse range");
    const auto* signal = static_cast<const VkTimelineSemaphoreSubmitInfo*>(info->pNext);
    require(signal && signal->signalSemaphoreValueCount == 1 && info->signalSemaphoreCount == 1 &&
            info->pSignalSemaphores[0] == probe.timeline, "missing bind signal");
    ++probe.attempts;
    if (probe.transientBind && probe.attempts == 2) probe.bindResult = VK_SUCCESS;
    if (probe.bindResult == VK_SUCCESS) {
        require(signal->pSignalSemaphoreValues[0] != 0, "zero signal value");
        probe.accepted = {info->pSignalSemaphores[0], signal->pSignalSemaphoreValues[0]};
    }
    return probe.bindResult;
}
VkResult waitTimeline(VkDevice, const VkSemaphoreWaitInfo* wait, std::uint64_t) {
    require(wait->semaphoreCount == 1, "expected one sparse wait");
    const auto requested = std::pair{wait->pSemaphores[0], wait->pValues[0]};
    require(probe.accepted.first && requested == probe.accepted, "wait without accepted bind");
    ++probe.waits;
    if (probe.waitResult != VK_SUCCESS) return probe.waitResult;
    probe.waited = requested;
    return VK_SUCCESS;
}
void copyBuffer(VkCommandBuffer, VkBuffer src, VkBuffer dst, std::uint32_t count, const VkBufferCopy* regions) {
    const auto& staging = probe.buffers.at(src);
    const auto& bytes = probe.memory.at(staging.memory);
    for (std::uint32_t i = 0; i < count; ++i) {
        const auto& region = regions[i];
        const auto start = staging.offset + region.srcOffset;
        require(dst == probe.target && region.dstOffset == probe.offset && region.size == guest.size(), "wrong copy range");
        require(start <= bytes.size() && region.size <= bytes.size() - start, "staging bounds");
        probe.source = src;
        probe.sourceOffset = start;
        ++probe.copies;
        if (probe.accepted.first && probe.waited == probe.accepted) ++probe.ordered;
        if (std::memcmp(bytes.data() + start, expected.data(), expected.size()) == 0) ++probe.exact;
    }
}

PFN_vkVoidFunction resolve(VkDevice, const char* name) {
    const std::string_view key(name);
#define ENTRY(symbol, fn) if (key == #symbol) return reinterpret_cast<PFN_vkVoidFunction>(static_cast<PFN_##symbol>(fn))
    ENTRY(vkAllocateCommandBuffers, [](VkDevice, const VkCommandBufferAllocateInfo*, VkCommandBuffer* out) {
        *out = handle<VkCommandBuffer>();
        return VK_SUCCESS;
    });
    ENTRY(vkFreeCommandBuffers, [](VkDevice, VkCommandPool, std::uint32_t, const VkCommandBuffer*) {});
    ENTRY(vkBeginCommandBuffer, [](VkCommandBuffer, const VkCommandBufferBeginInfo*) { return VK_SUCCESS; });
    ENTRY(vkEndCommandBuffer, [](VkCommandBuffer) { return VK_SUCCESS; });
    ENTRY(vkResetFences, [](VkDevice, std::uint32_t, const VkFence*) { return VK_SUCCESS; });
    ENTRY(vkQueueSubmit, [](VkQueue, std::uint32_t, const VkSubmitInfo*, VkFence) {
        ++probe.graphics;
        return VK_ERROR_OUT_OF_HOST_MEMORY;
    });
    ENTRY(vkCreateBuffer, createBuffer);
    ENTRY(vkGetBufferMemoryRequirements, requirements);
    ENTRY(vkAllocateMemory, allocate);
    ENTRY(vkBindBufferMemory, bindMemory);
    ENTRY(vkMapMemory, mapMemory);
    ENTRY(vkCreateSemaphore, createTimeline);
    ENTRY(vkQueueBindSparse, bindSparse);
    ENTRY(vkWaitSemaphoresKHR, waitTimeline);
    ENTRY(vkCmdCopyBuffer, copyBuffer);
    ENTRY(vkGetBufferDeviceAddressKHR, [](VkDevice, const VkBufferDeviceAddressInfo* info) -> VkDeviceAddress {
        return reinterpret_cast<std::uintptr_t>(info->buffer) << 40u;
    });
    ENTRY(vkCmdPipelineBarrier, [](VkCommandBuffer, VkPipelineStageFlags, VkPipelineStageFlags, VkDependencyFlags,
          std::uint32_t, const VkMemoryBarrier*, std::uint32_t, const VkBufferMemoryBarrier*, std::uint32_t, const VkImageMemoryBarrier*) {});
    ENTRY(vkUnmapMemory, [](VkDevice, VkDeviceMemory) {});
    ENTRY(vkFreeMemory, [](VkDevice, VkDeviceMemory memory, const VkAllocationCallbacks*) { probe.memory.erase(memory); });
    ENTRY(vkDestroyBuffer, [](VkDevice, VkBuffer buffer, const VkAllocationCallbacks*) { probe.buffers.erase(buffer); });
    ENTRY(vkDestroySemaphore, [](VkDevice, VkSemaphore, const VkAllocationCallbacks*) {});
    ENTRY(vkCreateFence, [](VkDevice, const VkFenceCreateInfo*, const VkAllocationCallbacks*, VkFence* out) {
        *out = handle<VkFence>();
        return VK_SUCCESS;
    });
    ENTRY(vkWaitForFences, [](VkDevice, std::uint32_t count, const VkFence* fences, VkBool32, std::uint64_t) {
        if (!probe.teardown) {
            require(count == 1 && fences[0] == probe.fence, "wait on wrong fence");
            ++probe.fenceWaits;
        }
        if (probe.transientFence && probe.fenceWaits == 1) return VK_ERROR_OUT_OF_HOST_MEMORY;
        return probe.fenceResult;
    });
    ENTRY(vkDestroyFence, [](VkDevice, VkFence, const VkAllocationCallbacks*) { ++probe.destroyed; });
#undef ENTRY
    return nullptr;
}

Graphics::Context mockContext() {
    Graphics::Context context{};
    context.deviceProc = resolve;
    context.device = handle<VkDevice>();
    context.queue = handle<VkQueue>();
    context.sparseBinding = context.sparseResidencyBuffer = context.bufferDeviceAddress = true;
    context.limits.maxMemoryAllocationCount = 4096;
    context.limits.sparseAddressSpaceSize = 1ull << 42;
    context.memory.memoryTypeCount = context.memory.memoryHeapCount = 1;
    context.memory.memoryTypes[0].propertyFlags = VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT |
        VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT | VK_MEMORY_PROPERTY_HOST_CACHED_BIT;
    context.memory.memoryHeaps[0].size = 1ull << 36;
    context.memory.memoryHeaps[0].flags = VK_MEMORY_HEAP_DEVICE_LOCAL_BIT;
    probe.queue = context.queue;
    const auto address = reinterpret_cast<std::uintptr_t>(guest.data());
    probe.offset = address - MirrorSegmentBase(address);
    return context;
}

}

#endif
