#include "prx/libSceAgcDriver/Unified/include/CommandEncoder.hpp"
#include "prx/libSceAgcDriver/Unified/include/MultiEncoder.hpp"
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <set>
#include <string>
#include <thread>
#include <vector>

using namespace AgcDriver::Unified;

namespace {

int failures = 0;

void Expect(bool condition, const char* what) {
    if (condition) return;
    std::fprintf(stderr, "FAIL: %s\n", what);
    ++failures;
}

struct Bias {
    float constant = 0.0f;
    float clamp = 0.0f;
    float slope = 0.0f;
    VkDepthBiasRepresentationEXT representation = VK_DEPTH_BIAS_REPRESENTATION_MAX_ENUM_EXT;
    VkBool32 exact = VK_FALSE;
    bool shaped = false;
    std::thread::id thread;
    VkCommandBuffer commands = VK_NULL_HANDLE;
};

std::vector<Bias> seen;

VKAPI_ATTR void VKAPI_CALL takeBias(VkCommandBuffer commands, const VkDepthBiasInfoEXT* info) {
    Bias bias{info->depthBiasConstantFactor, info->depthBiasClamp, info->depthBiasSlopeFactor};
    bias.commands = commands;
    bias.thread = std::this_thread::get_id();
    if (const auto* shape = static_cast<const VkDepthBiasRepresentationInfoEXT*>(info->pNext); shape != nullptr && shape->sType == VK_STRUCTURE_TYPE_DEPTH_BIAS_REPRESENTATION_INFO_EXT) {
        bias.shaped = true;
        bias.representation = shape->depthBiasRepresentation;
        bias.exact = shape->depthBiasExact;
    }
    seen.push_back(bias);
}

VKAPI_ATTR void VKAPI_CALL takeWidth(VkCommandBuffer, float) {
}

VKAPI_ATTR VkResult VKAPI_CALL makePool(VkDevice, const VkCommandPoolCreateInfo*, const VkAllocationCallbacks*, VkCommandPool* pool) {
    *pool = reinterpret_cast<VkCommandPool>(std::uintptr_t{0x10});
    return VK_SUCCESS;
}

struct Submit2Seen {
    VkQueue queue = VK_NULL_HANDLE;
    VkFence fence = VK_NULL_HANDLE;
    VkCommandBuffer command = VK_NULL_HANDLE;
    std::uint64_t waitValue = 0;
    std::uint64_t signalValue = 0;
    std::thread::id thread;
};

std::vector<Submit2Seen> submits2;
struct PushSeen {
    VkCommandBuffer commands = VK_NULL_HANDLE;
    VkPipelineLayout layout = VK_NULL_HANDLE;
    std::uint32_t set = 0;
    std::uint32_t binding = 0;
    VkBuffer buffer = VK_NULL_HANDLE;
    VkDeviceSize offset = 0;
    VkDeviceSize range = 0;
    std::thread::id thread;
};
std::vector<PushSeen> pushesSeen;
std::atomic<std::uint32_t> allocCalls{0};
std::atomic<std::uint32_t> sparseCalls{0};
std::atomic<std::uint32_t> fenceWaits{0};
std::atomic<std::uint32_t> destroyCalls{0};
std::atomic<std::uint32_t> presentCalls{0};
std::atomic<std::uint32_t> submitCalls{0};
std::atomic<std::uint32_t> foreignRecordCalls{0};
std::atomic<bool> blockWork{false};
std::atomic<bool> workEntered{false};

VKAPI_ATTR VkResult VKAPI_CALL takeSubmit2(VkQueue queue, std::uint32_t count, const VkSubmitInfo2* submits, VkFence fence) {
    for (std::uint32_t i = 0; i < count; ++i) {
        Submit2Seen entry;
        entry.queue = queue;
        entry.fence = fence;
        entry.thread = std::this_thread::get_id();
        if (submits[i].commandBufferInfoCount != 0u) entry.command = submits[i].pCommandBufferInfos[0].commandBuffer;
        if (submits[i].waitSemaphoreInfoCount != 0u) entry.waitValue = submits[i].pWaitSemaphoreInfos[0].value;
        if (submits[i].signalSemaphoreInfoCount != 0u) entry.signalValue = submits[i].pSignalSemaphoreInfos[0].value;
        submits2.push_back(entry);
    }
    return VK_SUCCESS;
}

VKAPI_ATTR VkResult VKAPI_CALL takeAlloc(VkDevice, const VkMemoryAllocateInfo*, const VkAllocationCallbacks*, VkDeviceMemory* memory) {
    allocCalls.fetch_add(1u, std::memory_order_acq_rel);
    *memory = reinterpret_cast<VkDeviceMemory>(std::uintptr_t{0x99});
    return VK_SUCCESS;
}

VKAPI_ATTR VkResult VKAPI_CALL takeSparse(VkQueue, std::uint32_t, const VkBindSparseInfo*, VkFence) {
    sparseCalls.fetch_add(1u, std::memory_order_acq_rel);
    return VK_SUCCESS;
}

VKAPI_ATTR VkResult VKAPI_CALL takeWaitFences(VkDevice, std::uint32_t, const VkFence*, VkBool32, std::uint64_t) {
    fenceWaits.fetch_add(1u, std::memory_order_acq_rel);
    return VK_SUCCESS;
}

VKAPI_ATTR void VKAPI_CALL takeDestroyBuffer(VkDevice, VkBuffer, const VkAllocationCallbacks*) {
    destroyCalls.fetch_add(1u, std::memory_order_acq_rel);
}

VKAPI_ATTR VkResult VKAPI_CALL takePresent(VkQueue, const VkPresentInfoKHR*) {
    presentCalls.fetch_add(1u, std::memory_order_acq_rel);
    return VK_SUCCESS;
}

VKAPI_ATTR VkResult VKAPI_CALL takeSubmit(VkQueue, std::uint32_t, const VkSubmitInfo*, VkFence) {
    submitCalls.fetch_add(1u, std::memory_order_acq_rel);
    return VK_SUCCESS;
}

VKAPI_ATTR VkResult VKAPI_CALL takeResetCmd(VkCommandBuffer, VkCommandBufferResetFlags) {
    foreignRecordCalls.fetch_add(1u, std::memory_order_acq_rel);
    return VK_SUCCESS;
}

VKAPI_ATTR VkResult VKAPI_CALL takeBeginCmd(VkCommandBuffer, const VkCommandBufferBeginInfo*) {
    foreignRecordCalls.fetch_add(1u, std::memory_order_acq_rel);
    return VK_SUCCESS;
}

VKAPI_ATTR VkResult VKAPI_CALL takeEndCmd(VkCommandBuffer) {
    foreignRecordCalls.fetch_add(1u, std::memory_order_acq_rel);
    return VK_SUCCESS;
}

VKAPI_ATTR VkResult VKAPI_CALL takeAllocCmd(VkDevice, const VkCommandBufferAllocateInfo* info, VkCommandBuffer* out) {
    for (std::uint32_t i = 0; i < info->commandBufferCount; ++i) {
        out[i] = reinterpret_cast<VkCommandBuffer>(std::uintptr_t{0x31} + i);
    }
    return VK_SUCCESS;
}

VKAPI_ATTR void VKAPI_CALL takeDraw(VkCommandBuffer, std::uint32_t, std::uint32_t, std::uint32_t, std::uint32_t) {
    foreignRecordCalls.fetch_add(1u, std::memory_order_acq_rel);
}

VKAPI_ATTR void VKAPI_CALL takePushDescriptorSet(VkCommandBuffer commands, VkPipelineBindPoint, VkPipelineLayout layout, std::uint32_t set, std::uint32_t count, const VkWriteDescriptorSet* writes) {
    for (std::uint32_t i = 0; i < count; ++i) {
        PushSeen entry;
        entry.commands = commands;
        entry.layout = layout;
        entry.set = set;
        entry.binding = writes[i].dstBinding;
        if (writes[i].pBufferInfo != nullptr) {
            entry.buffer = writes[i].pBufferInfo->buffer;
            entry.offset = writes[i].pBufferInfo->offset;
            entry.range = writes[i].pBufferInfo->range;
        }
        entry.thread = std::this_thread::get_id();
        pushesSeen.push_back(entry);
    }
}

void blockingWork(std::byte*) {
    workEntered.store(true, std::memory_order_release);
    while (blockWork.load(std::memory_order_acquire)) std::this_thread::yield();
}

VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL deviceProc(VkDevice, const char* name) {
    if (std::strcmp(name, "vkCmdSetDepthBias2EXT") == 0) return reinterpret_cast<PFN_vkVoidFunction>(&takeBias);
    if (std::strcmp(name, "vkCmdSetLineWidth") == 0) return reinterpret_cast<PFN_vkVoidFunction>(&takeWidth);
    if (std::strcmp(name, "vkCreateCommandPool") == 0) return reinterpret_cast<PFN_vkVoidFunction>(&makePool);
    if (std::strcmp(name, "vkQueueSubmit2") == 0 || std::strcmp(name, "vkQueueSubmit2KHR") == 0) return reinterpret_cast<PFN_vkVoidFunction>(&takeSubmit2);
    if (std::strcmp(name, "vkAllocateMemory") == 0) return reinterpret_cast<PFN_vkVoidFunction>(&takeAlloc);
    if (std::strcmp(name, "vkQueueBindSparse") == 0) return reinterpret_cast<PFN_vkVoidFunction>(&takeSparse);
    if (std::strcmp(name, "vkWaitForFences") == 0) return reinterpret_cast<PFN_vkVoidFunction>(&takeWaitFences);
    if (std::strcmp(name, "vkDestroyBuffer") == 0) return reinterpret_cast<PFN_vkVoidFunction>(&takeDestroyBuffer);
    if (std::strcmp(name, "vkCmdPushDescriptorSetKHR") == 0) return reinterpret_cast<PFN_vkVoidFunction>(&takePushDescriptorSet);
    if (std::strcmp(name, "vkQueuePresentKHR") == 0) return reinterpret_cast<PFN_vkVoidFunction>(&takePresent);
    if (std::strcmp(name, "vkQueueSubmit") == 0) return reinterpret_cast<PFN_vkVoidFunction>(&takeSubmit);
    if (std::strcmp(name, "vkResetCommandBuffer") == 0) return reinterpret_cast<PFN_vkVoidFunction>(&takeResetCmd);
    if (std::strcmp(name, "vkAllocateCommandBuffers") == 0) return reinterpret_cast<PFN_vkVoidFunction>(&takeAllocCmd);
    if (std::strcmp(name, "vkBeginCommandBuffer") == 0) return reinterpret_cast<PFN_vkVoidFunction>(&takeBeginCmd);
    if (std::strcmp(name, "vkEndCommandBuffer") == 0) return reinterpret_cast<PFN_vkVoidFunction>(&takeEndCmd);
    if (std::strcmp(name, "vkCmdDraw") == 0) return reinterpret_cast<PFN_vkVoidFunction>(&takeDraw);
    return nullptr;
}

struct Noted {
    std::uint32_t value = 0;
    std::size_t before = 0;
    std::thread::id thread;
};

std::vector<Noted> noted;

void takeWork(std::byte* payload) {
    Noted note;
    std::memcpy(&note.value, payload, sizeof(note.value));
    note.before = seen.size();
    note.thread = std::this_thread::get_id();
    noted.push_back(note);
}

std::atomic<std::uint64_t> chunkPoolSeq{0x100u};
std::atomic<std::uint64_t> chunkCmdSeq{0x1000u};
std::atomic<std::uint32_t> chunkPoolResets{0u};
std::atomic<std::uint32_t> chunkPoolDestroys{0u};
std::atomic<std::uint32_t> chunkAllocs{0u};

VKAPI_ATTR VkResult VKAPI_CALL makeChunkPool(VkDevice, const VkCommandPoolCreateInfo*, const VkAllocationCallbacks*, VkCommandPool* pool) {
    *pool = reinterpret_cast<VkCommandPool>(static_cast<std::uintptr_t>(chunkPoolSeq.fetch_add(1u, std::memory_order_relaxed)));
    return VK_SUCCESS;
}

VKAPI_ATTR void VKAPI_CALL destroyChunkPool(VkDevice, VkCommandPool, const VkAllocationCallbacks*) {
    chunkPoolDestroys.fetch_add(1u, std::memory_order_relaxed);
}

VKAPI_ATTR VkResult VKAPI_CALL resetChunkPool(VkDevice, VkCommandPool, VkCommandPoolResetFlags) {
    chunkPoolResets.fetch_add(1u, std::memory_order_relaxed);
    return VK_SUCCESS;
}

VKAPI_ATTR VkResult VKAPI_CALL allocChunkBuffers(VkDevice, const VkCommandBufferAllocateInfo* info, VkCommandBuffer* out) {
    chunkAllocs.fetch_add(info->commandBufferCount, std::memory_order_relaxed);
    for (std::uint32_t i = 0; i < info->commandBufferCount; ++i) {
        out[i] = reinterpret_cast<VkCommandBuffer>(static_cast<std::uintptr_t>(chunkCmdSeq.fetch_add(1u, std::memory_order_relaxed)));
    }
    return VK_SUCCESS;
}

VKAPI_ATTR VkResult VKAPI_CALL beginChunkBuffer(VkCommandBuffer, const VkCommandBufferBeginInfo*) {
    return VK_SUCCESS;
}

VKAPI_ATTR VkResult VKAPI_CALL endChunkBuffer(VkCommandBuffer) {
    return VK_SUCCESS;
}

void testAdaptivePolicyAndChunkPool() {
    {
        Expect(MultiEncoder::ParseConfig(nullptr).mode == MultiEncoder::Mode::Auto, "unset config is auto");
        Expect(MultiEncoder::ParseConfig("0").mode == MultiEncoder::Mode::Off, "0 disables multi-encoder");
        Expect(MultiEncoder::ParseConfig("off").mode == MultiEncoder::Mode::Off, "off disables multi-encoder");
        Expect(MultiEncoder::ParseConfig("fuse").mode == MultiEncoder::Mode::Fuse, "fuse forces fused mode");
        const auto clamped = MultiEncoder::ParseConfig("99");
        Expect(clamped.mode == MultiEncoder::Mode::Fixed && clamped.fixedWorkers == MultiEncoder::MaxWorkers, "fixed worker count clamps to max");
    }
    {
        CpuCacheProfile::Profile compact{};
        compact.tier = CpuCacheProfile::CpuTier::Compact;
        compact.pCoreCount = 6u;
        compact.fuseEncoderByDefault = true;
        Expect(!MultiEncoder::ShouldSpin(compact), "compact 6C skips 80 us encoder spin");
        MultiEncoder::AdaptivePolicy p(compact, MultiEncoder::ParseConfig("auto"));
        Expect(p.Fused() && p.Workers() == 0u, "compact tier starts fused");
        for (int i = 0; i < 16; ++i) p.ObserveBatch(5'000'000ull);
        Expect(p.Fused(), "compact stays fused under 12 ms");
        for (int i = 0; i < 32; ++i) p.ObserveBatch(15'000'000ull);
        Expect(p.Workers() == 1u && !p.Fused(), "compact splits to 1 worker when encode >= 12 ms");
        for (int i = 0; i < 48; ++i) p.ObserveBatch(4'000'000ull);
        Expect(p.Fused() && p.Workers() == 0u, "compact returns to fused under 8 ms");
    }
    {
        CpuCacheProfile::Profile hybrid{};
        hybrid.tier = CpuCacheProfile::CpuTier::Hybrid;
        hybrid.pCoreCount = 6u;
        hybrid.fuseEncoderByDefault = false;
        Expect(!MultiEncoder::ShouldSpin(hybrid), "6P hybrid skips 80 us encoder spin");
        Expect(MultiEncoder::MaxWorkersFor(hybrid) == 1u, "6P hybrid caps encoder workers at 1");
    }
    {
        CpuCacheProfile::Profile highL3{};
        highL3.tier = CpuCacheProfile::CpuTier::HighL3;
        highL3.pCoreCount = 8u;
        highL3.fuseEncoderByDefault = false;
        Expect(MultiEncoder::ShouldSpin(highL3), "8C high-L3 keeps encoder spin");
        MultiEncoder::AdaptivePolicy p(highL3, MultiEncoder::ParseConfig("auto"));
        Expect(p.Workers() == 1u && !p.Fused(), "8C starts at 1 worker");
        for (int i = 0; i < 32; ++i) p.ObserveBatch(14'000'000ull);
        Expect(p.Workers() == 2u, "8C scales to 2 workers above 12 ms");
        for (int i = 0; i < 48; ++i) p.ObserveBatch(25'000'000ull);
        Expect(p.Workers() == 3u, "8C scales to 3 workers above 20 ms");
        for (int i = 0; i < 48; ++i) p.ObserveBatch(12'000'000ull);
        Expect(p.Workers() == 2u, "8C steps down to 2 workers below 15 ms");
        for (int i = 0; i < 64; ++i) p.ObserveBatch(4'000'000ull);
        Expect(p.Workers() == 1u, "8C steps back to 1 worker below 8 ms");
    }
    {
        MultiEncoder::ChunkFunctions funcs{
            &makeChunkPool,
            &destroyChunkPool,
            &resetChunkPool,
            &allocChunkBuffers,
            &beginChunkBuffer,
            &endChunkBuffer,
        };
        MultiEncoder::ParallelChunkPool pool;
        const auto mockDevice = reinterpret_cast<VkDevice>(std::uintptr_t{0x21});
        Expect(pool.Init(mockDevice, 0u, funcs, 3u) && pool.WorkerCount() == 3u, "parallel chunk pool initializes 3 workers");

        std::array<std::atomic<std::uint32_t>, 9> recordedBy{};
        std::array<VkCommandBuffer, 9> recordedCmd{};
        std::vector<MultiEncoder::ChunkJob> jobs(9u);
        for (std::uint32_t i = 0; i < 9u; ++i) {
            jobs[i].record = [&, i](VkCommandBuffer cmd, std::uint32_t workerIdx) {
                recordedBy[i].store(workerIdx + 1u, std::memory_order_release);
                recordedCmd[i] = cmd;
            };
        }
        std::vector<VkCommandBufferSubmitInfo> submitInfos;
        const auto results = pool.RecordChunks(jobs, 3u, submitInfos);
        Expect(results.size() == 3u && submitInfos.size() == 3u, "3 workers produce 3 ordered submit infos");
        std::set<VkCommandPool> uniquePools;
        std::set<VkCommandBuffer> uniqueCmds;
        std::set<std::thread::id> uniqueThreads;
        for (std::uint32_t w = 0; w < 3u; ++w) {
            Expect(results[w].status == VK_SUCCESS, "chunk worker succeeded");
            Expect(submitInfos[w].commandBuffer == results[w].commandBuffer, "submit info preserves worker chunk order");
            uniquePools.insert(results[w].pool);
            uniqueCmds.insert(results[w].commandBuffer);
            uniqueThreads.insert(results[w].threadId);
        }
        Expect(uniquePools.size() == 3u && uniqueCmds.size() == 3u && uniqueThreads.size() == 3u, "each chunk worker uses its own pool, command buffer, and thread");
        bool allPartitioned = true;
        for (std::uint32_t i = 0; i < 9u; ++i) {
            const auto expectedWorker = i / 3u;
            if (recordedBy[i].load(std::memory_order_acquire) != expectedWorker + 1u || recordedCmd[i] != results[expectedWorker].commandBuffer) allPartitioned = false;
        }
        Expect(allPartitioned, "all 9 chunk jobs partitioned contiguously in exact submission order");

        const auto allocsBefore = chunkAllocs.load(std::memory_order_relaxed);
        Expect(pool.ResetGeneration() == VK_SUCCESS && chunkPoolResets.load(std::memory_order_relaxed) == 3u, "generation reset resets all 3 private pools");
        const auto reused = pool.RecordChunks(jobs, 3u, submitInfos);
        Expect(reused.size() == 3u && chunkAllocs.load(std::memory_order_relaxed) == allocsBefore, "second generation recycles worker command buffers without reallocation");
        pool.Shutdown();
        Expect(chunkPoolDestroys.load(std::memory_order_relaxed) == 3u, "shutdown destroys all 3 private pools");
    }
}

bool says(const std::string& line, const char* text) {
    return line.find(text) != std::string::npos;
}

}

int main() {
    const auto device = reinterpret_cast<VkDevice>(std::uintptr_t{0x20});
    const auto commands = reinterpret_cast<VkCommandBuffer>(std::uintptr_t{0x30});
    if (!CommandEncoder::Enabled()) {
        std::puts("skipped, the command encoder is off");
        return 77;
    }
    const auto encoded = CommandEncoder::Install(device, &deviceProc, 0u);
    CommandEncoder::AttachThisThread();
    CommandEncoder::SetModeForTest("1");
    static_cast<void>(CommandEncoder::Line());
    const auto setBias = reinterpret_cast<PFN_vkCmdSetDepthBias2EXT>(encoded(device, "vkCmdSetDepthBias2EXT"));
    {
        const VkDepthBiasRepresentationInfoEXT shape{VK_STRUCTURE_TYPE_DEPTH_BIAS_REPRESENTATION_INFO_EXT, nullptr, VK_DEPTH_BIAS_REPRESENTATION_LEAST_REPRESENTABLE_VALUE_FORCE_UNORM_EXT, VK_TRUE};
        const VkDepthBiasInfoEXT info{VK_STRUCTURE_TYPE_DEPTH_BIAS_INFO_EXT, &shape, 1.5f, 0.25f, -2.0f};
        setBias(commands, &info);
    }
    {
        const VkDepthBiasInfoEXT info{VK_STRUCTURE_TYPE_DEPTH_BIAS_INFO_EXT, nullptr, 3.0f, 0.0f, 4.0f};
        setBias(commands, &info);
    }
    CommandEncoder::Flush();
    CommandEncoder::Drain();
    Expect(seen.size() == 2u, "both depth biases arrive");
    if (seen.size() == 2u) {
        const auto& first = seen[0];
        const auto& second = seen[1];
        Expect(first.commands == commands && first.constant == 1.5f && first.clamp == 0.25f && first.slope == -2.0f, "a depth bias keeps its factors");
        Expect(first.shaped && first.representation == VK_DEPTH_BIAS_REPRESENTATION_LEAST_REPRESENTABLE_VALUE_FORCE_UNORM_EXT && first.exact == VK_TRUE, "a depth bias keeps its representation");
        Expect(!second.shaped && second.constant == 3.0f && second.slope == 4.0f, "a depth bias without a representation gets none");
        Expect(first.thread != std::this_thread::get_id() && second.thread == first.thread, "a depth bias is made on the encoder thread");
    }
    Expect(says(CommandEncoder::Line(), "direct on the record thread 0 (most none 0)"), "a depth bias does not stop the record thread");
    {
        const VkDepthBiasInfoEXT info{VK_STRUCTURE_TYPE_DEPTH_BIAS_INFO_EXT, nullptr, 7.0f, 0.0f, 8.0f};
        Expect(CommandEncoder::OnRecordThread(), "the attached thread is the record thread");
        for (std::uint32_t value = 1; value <= 300000u; ++value) {
            if (value == 150000u) setBias(commands, &info);
            std::memcpy(CommandEncoder::BeginWork(&takeWork, 100u), &value, sizeof(value));
            CommandEncoder::EndWork(64u);
        }
        CommandEncoder::Drain();
        bool ordered = noted.size() == 300000u && seen.size() == 3u;
        for (std::size_t index = 0; index < noted.size() && ordered; ++index) ordered = noted[index].value == index + 1u && noted[index].thread == seen.front().thread && noted[index].before == (index + 1u < 150000u ? 2u : 3u);
        Expect(ordered, "work for the encoder thread keeps its place among the commands");
    }
    const auto setWidth = reinterpret_cast<PFN_vkCmdSetLineWidth>(encoded(device, "vkCmdSetLineWidth"));
    setWidth(commands, 1.0f);
    setWidth(commands, 2.0f);
    Expect(says(CommandEncoder::Line(), "direct on the record thread 2 (most vkCmdSetLineWidth 2)"), "a command that stops the record thread is named");
    {
        const auto gfxQueue = reinterpret_cast<VkQueue>(std::uintptr_t{0x40});
        const auto sparseQueue = reinterpret_cast<VkQueue>(std::uintptr_t{0x41});
        const auto fence = reinterpret_cast<VkFence>(std::uintptr_t{0x50});
        const auto sem = reinterpret_cast<VkSemaphore>(std::uintptr_t{0x60});
        const auto buffer = reinterpret_cast<VkBuffer>(std::uintptr_t{0x70});
        CommandEncoder::SetGraphicsQueue(gfxQueue);
        const auto submit2Fn = reinterpret_cast<PFN_vkQueueSubmit2>(encoded(device, "vkQueueSubmit2"));
        const auto allocFn = reinterpret_cast<PFN_vkAllocateMemory>(encoded(device, "vkAllocateMemory"));
        const auto sparseFn = reinterpret_cast<PFN_vkQueueBindSparse>(encoded(device, "vkQueueBindSparse"));
        const auto waitFencesFn = reinterpret_cast<PFN_vkWaitForFences>(encoded(device, "vkWaitForFences"));
        const auto destroyBufFn = reinterpret_cast<PFN_vkDestroyBuffer>(encoded(device, "vkDestroyBuffer"));
        const auto presentFn = reinterpret_cast<PFN_vkQueuePresentKHR>(encoded(device, "vkQueuePresentKHR"));
        const auto submitFn = reinterpret_cast<PFN_vkQueueSubmit>(encoded(device, "vkQueueSubmit"));
        const auto resetCmdFn = reinterpret_cast<PFN_vkResetCommandBuffer>(encoded(device, "vkResetCommandBuffer"));
        const auto allocCmdFn = reinterpret_cast<PFN_vkAllocateCommandBuffers>(encoded(device, "vkAllocateCommandBuffers"));
        const auto beginCmdFn = reinterpret_cast<PFN_vkBeginCommandBuffer>(encoded(device, "vkBeginCommandBuffer"));
        const auto endCmdFn = reinterpret_cast<PFN_vkEndCommandBuffer>(encoded(device, "vkEndCommandBuffer"));
        const auto drawFn = reinterpret_cast<PFN_vkCmdDraw>(encoded(device, "vkCmdDraw"));
        const auto presentQueue = reinterpret_cast<VkQueue>(std::uintptr_t{0x42});
        const auto settleQueue = reinterpret_cast<VkQueue>(std::uintptr_t{0x43});
        const auto indepPool = reinterpret_cast<VkCommandPool>(std::uintptr_t{0x11});
        CommandEncoder::RegisterIndependentPool(indepPool);
        VkCommandBuffer foreignCmd = VK_NULL_HANDLE;
        VkCommandBufferAllocateInfo cmdAlloc{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
        cmdAlloc.commandPool = indepPool;
        cmdAlloc.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
        cmdAlloc.commandBufferCount = 1u;
        Expect(allocCmdFn(device, &cmdAlloc, &foreignCmd) == VK_SUCCESS && foreignCmd != VK_NULL_HANDLE, "independent pool allocates command buffer");
        VkSemaphoreSubmitInfo waitInfo{VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO, nullptr, sem, 11u, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, 0u};
        VkCommandBufferSubmitInfo cmdInfo{VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO, nullptr, commands, 0u};
        VkSemaphoreSubmitInfo signalInfo{VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO, nullptr, sem, 22u, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, 0u};
        VkSubmitInfo2 submit{VK_STRUCTURE_TYPE_SUBMIT_INFO_2, nullptr, 0u, 1u, &waitInfo, 1u, &cmdInfo, 1u, &signalInfo};
        Expect(submit2Fn(gfxQueue, 1u, &submit, fence) == VK_SUCCESS, "vkQueueSubmit2 succeeds");
        Expect(waitFencesFn(device, 1u, &fence, VK_TRUE, 1000u) == VK_SUCCESS, "vkWaitForFences drains deferred vkQueueSubmit2");
        Expect(submits2.size() == 1u && submits2[0].queue == gfxQueue && submits2[0].fence == fence && submits2[0].command == commands && submits2[0].waitValue == 11u && submits2[0].signalValue == 22u && submits2[0].thread != std::this_thread::get_id(), "vkQueueSubmit2 replays on encoder thread with all fields");
        static_cast<void>(CommandEncoder::Line());
        blockWork.store(true, std::memory_order_release);
        workEntered.store(false, std::memory_order_release);
        static_cast<void>(CommandEncoder::BeginWork(&blockingWork, 16u));
        CommandEncoder::EndWork();
        CommandEncoder::Flush();
        while (!workEntered.load(std::memory_order_acquire)) std::this_thread::yield();
        VkDeviceMemory mem = VK_NULL_HANDLE;
        VkMemoryAllocateInfo allocInfo{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
        VkBindSparseInfo bindInfo{VK_STRUCTURE_TYPE_BIND_SPARSE_INFO};
        VkCommandBufferBeginInfo beginInfo{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
        VkSubmitInfo foreignSubmit{VK_STRUCTURE_TYPE_SUBMIT_INFO};
        foreignSubmit.commandBufferCount = 1u;
        foreignSubmit.pCommandBuffers = &foreignCmd;
        VkPresentInfoKHR presentInfo{VK_STRUCTURE_TYPE_PRESENT_INFO_KHR};
        std::thread other([&] {
            Expect(allocFn(device, &allocInfo, nullptr, &mem) == VK_SUCCESS, "vkAllocateMemory runs without draining");
            Expect(sparseFn(sparseQueue, 1u, &bindInfo, VK_NULL_HANDLE) == VK_SUCCESS, "dedicated sparse queue runs without draining");
            Expect(waitFencesFn(device, 1u, &fence, VK_TRUE, 1000u) == VK_SUCCESS, "vkWaitForFences does not drain when no submit is queued");
            destroyBufFn(device, buffer, nullptr);
            Expect(resetCmdFn(foreignCmd, 0u) == VK_SUCCESS, "foreign vkResetCommandBuffer runs without draining");
            Expect(beginCmdFn(foreignCmd, &beginInfo) == VK_SUCCESS, "foreign vkBeginCommandBuffer runs without draining");
            drawFn(foreignCmd, 3u, 1u, 0u, 0u);
            Expect(endCmdFn(foreignCmd) == VK_SUCCESS, "foreign vkEndCommandBuffer runs without draining");
            Expect(submitFn(settleQueue, 1u, &foreignSubmit, VK_NULL_HANDLE) == VK_SUCCESS, "dedicated settle queue submit runs without draining");
            Expect(submitFn(gfxQueue, 1u, &foreignSubmit, VK_NULL_HANDLE) == VK_SUCCESS, "foreign buffer graphics queue submit runs without draining when no deferred submit is pending");
            Expect(presentFn(presentQueue, &presentInfo) == VK_SUCCESS, "dedicated present queue runs without draining");
        });
        other.join();
        Expect(allocCalls.load() == 1u && sparseCalls.load() == 1u && destroyCalls.load() == 1u && presentCalls.load() == 1u && submitCalls.load() == 2u && foreignRecordCalls.load() == 4u, "non-draining calls all executed while encoder was busy");
        Expect(resetCmdFn(foreignCmd, 0u) == VK_SUCCESS, "owner thread independent vkResetCommandBuffer runs directly");
        Expect(beginCmdFn(foreignCmd, &beginInfo) == VK_SUCCESS, "owner thread independent vkBeginCommandBuffer runs directly");
        drawFn(foreignCmd, 3u, 1u, 0u, 0u);
        Expect(endCmdFn(foreignCmd) == VK_SUCCESS, "owner thread independent vkEndCommandBuffer runs directly");
        Expect(submitFn(settleQueue, 1u, &foreignSubmit, VK_NULL_HANDLE) == VK_SUCCESS, "owner thread independent settle queue submit runs directly");
        Expect(submitCalls.load() == 3u && foreignRecordCalls.load() == 8u, "owner thread independent recording and submit bypassed the blocked encoder ring");
        const auto summary = CommandEncoder::Line();
        Expect(says(summary, "drains 0") && says(summary, "direct 1"), "cross-thread and owner-thread independent recording, present, settle submit, alloc, sparse bind, fence wait, and destroy never drained the encoder");
        blockWork.store(false, std::memory_order_release);
        CommandEncoder::Drain();
        {
            const auto beforeSubmits = submits2.size();
            const auto beforePresents = presentCalls.load();
            Expect(submit2Fn(gfxQueue, 1u, &submit, fence) == VK_SUCCESS, "deferred vkQueueSubmit2 queues before separate-queue present");
            std::thread presenter([&] {
                Expect(presentFn(presentQueue, &presentInfo) == VK_SUCCESS, "separate-queue present drains pending deferred graphics submit");
                Expect(submits2.size() == beforeSubmits + 1u, "deferred graphics submit replayed before vkQueuePresentKHR on separate queue");
            });
            presenter.join();
            Expect(presentCalls.load() == beforePresents + 1u, "separate-queue present completed");
        }
        static_cast<void>(CommandEncoder::Line());
        const auto pushFn = reinterpret_cast<PFN_vkCmdPushDescriptorSetKHR>(encoded(device, "vkCmdPushDescriptorSetKHR"));
        const auto layout = reinterpret_cast<VkPipelineLayout>(std::uintptr_t{0x88});
        const VkDescriptorBufferInfo bufInfo{buffer, 128u, 4096u};
        VkWriteDescriptorSet write{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
        write.dstBinding = 61u;
        write.descriptorCount = 1u;
        write.descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
        write.pBufferInfo = &bufInfo;
        pushFn(commands, VK_PIPELINE_BIND_POINT_COMPUTE, layout, 0u, 1u, &write);
        CommandEncoder::Flush();
        CommandEncoder::Drain();
        Expect(pushesSeen.size() == 1u && pushesSeen[0].commands == commands && pushesSeen[0].layout == layout && pushesSeen[0].binding == 61u && pushesSeen[0].buffer == buffer && pushesSeen[0].offset == 128u && pushesSeen[0].range == 4096u && pushesSeen[0].thread != std::this_thread::get_id(), "vkCmdPushDescriptorSetKHR defers and replays on encoder thread");
        Expect(says(CommandEncoder::Line(), "direct on the record thread 0 (most none 0)"), "vkCmdPushDescriptorSetKHR does not drain the record thread");
    }
    {
        CommandEncoder::SetModeForTest("fuse");
        Expect(CommandEncoder::IsFused() && CommandEncoder::ActiveWorkers() == 0u, "fuse mode runs with 0 encoder workers");
        seen.clear();
        noted.clear();
        const VkDepthBiasInfoEXT info{VK_STRUCTURE_TYPE_DEPTH_BIAS_INFO_EXT, nullptr, 2.5f, 0.0f, 1.0f};
        setBias(commands, &info);
        const std::uint32_t tag = 42u;
        std::memcpy(CommandEncoder::BeginWork(&takeWork, sizeof(tag)), &tag, sizeof(tag));
        CommandEncoder::EndWork(64u);
        Expect(seen.size() == 1u && seen[0].thread == std::this_thread::get_id() && seen[0].constant == 2.5f, "fused mode executes vkCmd inline on record thread");
        Expect(noted.size() == 1u && noted[0].value == 42u && noted[0].thread == std::this_thread::get_id(), "fused mode executes BeginWork/EndWork inline on record thread");
        Expect(says(CommandEncoder::Line(), "multi-encoder fuse (0 workers, fused 2"), "encoder line reports fused command stats");
        CommandEncoder::SetModeForTest("auto");
    }
    testAdaptivePolicyAndChunkPool();
    if (failures == 0) std::puts("unified command encoder: all checks passed");
    return failures == 0 ? 0 : 1;
}
