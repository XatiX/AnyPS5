#include "prx/libSceAgcDriver/Unified/include/CommandEncoder.hpp"
#include "prx/libSceAgcDriver/Graphics/include/CommandCheckpoints.hpp"
#include "prx/libSceAgcDriver/Graphics/include/Context.hpp"
#include "prx/libSceAgcDriver/Unified/include/CpuCacheProfile.hpp"
#include "prx/libSceAgcDriver/Execution/include/Driver/Queues/WorkerAffinity.hpp"
#include "prx/libSceAgcDriver/Unified/include/RouteDefaults.hpp"
#include "prx/libSceAgcDriver/Unified/include/TickClock.hpp"
#include "prx/libSceAgcDriver/Unified/include/Waits.hpp"

#include <array>
#include <atomic>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <mutex>
#include <new>
#include <thread>
#include <tuple>
#include <unordered_set>
#include <vector>

namespace AgcDriver::Unified::CommandEncoder {

namespace {

const char* modeValue() {
    static const char* const value = RouteValue("APS5_RECODE_ENCODER");
    return value;
}

bool enabledMode() {
    static const bool on = modeValue() != nullptr && *modeValue() != '\0' && std::strcmp(modeValue(), "0") != 0;
    return on;
}

bool batchMode() {
    static const bool on = enabledMode() && std::strcmp(modeValue(), "batch") == 0;
    return on;
}

bool syncMode() {
    static const bool on = enabledMode() && std::strcmp(modeValue(), "sync") == 0;
    return on;
}

bool deferSubmits() {
    static const bool on = [] {
        if (!enabledMode() || syncMode() || batchMode()) return false;
        const char* const value = std::getenv("APS5_RECODE_ENCODER_SUBMIT");
        return value == nullptr || *value == '\0' || std::strcmp(value, "0") != 0;
    }();
    return on;
}

constexpr std::size_t RingBytes = std::size_t{16} << 20;
constexpr std::uint32_t DeferredSubmitLimit = 8u;
constexpr std::uint32_t WrapKind = 0xffffffffu;

constexpr std::size_t align16(std::size_t value) {
    return (value + 15u) & ~std::size_t{15};
}

template<typename T>
constexpr std::size_t arrayBytes(std::uint32_t count) {
    return align16(static_cast<std::size_t>(count) * sizeof(T));
}

struct Header {
    std::uint32_t size;
    std::uint32_t kind;
    std::uint64_t pad;
};

constexpr bool fitsInRing(std::size_t payload) {
    return payload <= RingBytes - sizeof(Header) - 16u;
}

struct Out {
    std::byte* at;
    template<typename T>
    void value(const T& item) {
        std::memcpy(at, &item, sizeof(T));
        at += align16(sizeof(T));
    }
    template<typename T>
    void array(const T* items, std::uint32_t count) {
        if (count != 0u && items != nullptr) std::memcpy(at, items, static_cast<std::size_t>(count) * sizeof(T));
        at += arrayBytes<T>(count);
    }
};

struct In {
    const std::byte* at;
    template<typename T>
    T value() {
        T item;
        std::memcpy(&item, at, sizeof(T));
        at += align16(sizeof(T));
        return item;
    }
    template<typename T>
    const T* array(std::uint32_t count) {
        const auto* items = reinterpret_cast<const T*>(at);
        at += arrayBytes<T>(count);
        return count != 0u ? items : nullptr;
    }
};

struct Stats {
    std::atomic<std::uint64_t> deferred{0};
    std::atomic<std::uint64_t> ownerDirect{0};
    std::atomic<std::uint64_t> otherThread{0};
    std::atomic<std::uint64_t> drains{0};
    std::atomic<std::uint64_t> drainWaits{0};
    std::atomic<std::uint64_t> drainNanoseconds{0};
    std::atomic<std::uint64_t> replayNanoseconds{0};
    std::atomic<std::uint64_t> bytes{0};
    std::atomic<std::uint64_t> foreignBegins{0};
    std::atomic<std::uint64_t> destroys{0};
    std::atomic<std::uint64_t> submitsDeferred{0};
};

Stats& stats() {
    static auto* value = new Stats();
    return *value;
}

struct Ring {
    std::unique_ptr<std::byte[]> data{new std::byte[RingBytes]};
    alignas(64) std::atomic<std::uint64_t> head{0};
    alignas(64) std::atomic<std::uint64_t> tail{0};
    alignas(64) std::atomic<bool> sleeping{false};
    std::atomic<std::uint32_t> draining{0};
    std::uint64_t pendingHead = 0;
    std::uint32_t batchDepth = 0;
    std::uint64_t reserved = 0;
    std::mutex wakeMutex;
    std::condition_variable headCv;
    std::condition_variable tailCv;
};

Ring& ring() {
    static auto* value = new Ring();
    return *value;
}

std::mutex& poolMutex() {
    static auto* value = new std::mutex();
    return *value;
}

std::atomic<std::thread::id>& owner() {
    static auto* value = new std::atomic<std::thread::id>();
    return *value;
}

PFN_vkGetDeviceProcAddr innerProc = nullptr;
VkDevice encoderDevice = VK_NULL_HANDLE;
std::uint32_t encoderFamily = 0;
VkCommandPool privatePool = VK_NULL_HANDLE;
std::unordered_set<VkCommandBuffer>* privateBuffers = nullptr;

bool onOwner() {
    return std::this_thread::get_id() == owner().load(std::memory_order_relaxed);
}

#define APS5_ENCODER_COMMANDS(VALUE, CUSTOM, LOCKED, UNLOCKED, DESTROY) \
    VALUE(vkCmdDraw) VALUE(vkCmdDrawIndexed) VALUE(vkCmdDrawIndirect) VALUE(vkCmdDrawIndexedIndirect) \
    VALUE(vkCmdDrawIndirectCount) VALUE(vkCmdDrawIndexedIndirectCount) VALUE(vkCmdDrawIndirectCountKHR) VALUE(vkCmdDrawIndexedIndirectCountKHR) \
    VALUE(vkCmdDrawMeshTasksEXT) VALUE(vkCmdDrawMeshTasksIndirectEXT) VALUE(vkCmdDispatch) VALUE(vkCmdDispatchBase) VALUE(vkCmdDispatchIndirect) \
    VALUE(vkCmdBindPipeline) VALUE(vkCmdBindIndexBuffer) VALUE(vkCmdFillBuffer) VALUE(vkCmdEndRenderPass) VALUE(vkCmdEndRendering) \
    VALUE(vkCmdEndRenderingKHR) VALUE(vkCmdNextSubpass) VALUE(vkCmdBeginQuery) VALUE(vkCmdEndQuery) VALUE(vkCmdResetQueryPool) \
    VALUE(vkCmdWriteTimestamp) VALUE(vkCmdCopyQueryPoolResults) VALUE(vkCmdSetEvent) VALUE(vkCmdResetEvent) VALUE(vkCmdResetEvent2) \
    VALUE(vkCmdResetEvent2KHR) VALUE(vkCmdWriteBufferMarkerAMD) VALUE(vkCmdWriteBufferMarker2AMD) \
    VALUE(vkCmdSetDepthBias) VALUE(vkCmdSetDepthBounds) VALUE(vkCmdSetStencilCompareMask) VALUE(vkCmdSetStencilWriteMask) \
    VALUE(vkCmdSetStencilReference) VALUE(vkCmdSetCullMode) VALUE(vkCmdSetCullModeEXT) VALUE(vkCmdSetFrontFace) VALUE(vkCmdSetFrontFaceEXT) \
    VALUE(vkCmdSetDepthTestEnable) VALUE(vkCmdSetDepthTestEnableEXT) VALUE(vkCmdSetDepthWriteEnable) VALUE(vkCmdSetDepthWriteEnableEXT) \
    VALUE(vkCmdSetDepthCompareOp) VALUE(vkCmdSetDepthCompareOpEXT) VALUE(vkCmdSetDepthBoundsTestEnable) VALUE(vkCmdSetDepthBoundsTestEnableEXT) \
    VALUE(vkCmdSetStencilTestEnable) VALUE(vkCmdSetStencilTestEnableEXT) VALUE(vkCmdSetStencilOp) VALUE(vkCmdSetStencilOpEXT) \
    VALUE(vkCmdSetDepthBiasEnableEXT) \
    CUSTOM(vkCmdBindDescriptorSets) CUSTOM(vkCmdPushConstants) CUSTOM(vkCmdBindVertexBuffers) CUSTOM(vkCmdSetViewport) CUSTOM(vkCmdSetScissor) \
    CUSTOM(vkCmdSetColorWriteMaskEXT) CUSTOM(vkCmdSetViewportWithCount) CUSTOM(vkCmdSetViewportWithCountEXT) CUSTOM(vkCmdSetScissorWithCount) \
    CUSTOM(vkCmdSetScissorWithCountEXT) CUSTOM(vkCmdExecuteCommands) CUSTOM(vkCmdPipelineBarrier) CUSTOM(vkCmdCopyBuffer) CUSTOM(vkCmdCopyImage) \
    CUSTOM(vkCmdCopyBufferToImage) CUSTOM(vkCmdCopyImageToBuffer) CUSTOM(vkCmdBlitImage) CUSTOM(vkCmdResolveImage) CUSTOM(vkCmdUpdateBuffer) \
    CUSTOM(vkCmdClearColorImage) CUSTOM(vkCmdClearDepthStencilImage) CUSTOM(vkCmdClearAttachments) CUSTOM(vkCmdBeginRenderPass) \
    CUSTOM(vkCmdBeginRendering) CUSTOM(vkCmdBeginRenderingKHR) CUSTOM(vkAllocateCommandBuffers) CUSTOM(vkFreeCommandBuffers) CUSTOM(vkBeginCommandBuffer) \
    CUSTOM(vkCmdPipelineBarrier2) CUSTOM(vkCmdPipelineBarrier2KHR) LOCKED(vkCmdWaitEvents) LOCKED(vkCmdWaitEvents2) LOCKED(vkCmdWaitEvents2KHR) \
    LOCKED(vkCmdSetEvent2) LOCKED(vkCmdSetEvent2KHR) LOCKED(vkCmdPushDescriptorSetKHR) LOCKED(vkCmdBindShadersEXT) LOCKED(vkCmdTraceRaysKHR) \
    CUSTOM(vkEndCommandBuffer) CUSTOM(vkQueueSubmit) CUSTOM(vkQueuePresentKHR) CUSTOM(vkWaitForFences) CUSTOM(vkWaitSemaphores) CUSTOM(vkWaitSemaphoresKHR) CUSTOM(vkCmdSetCheckpointNV) \
    LOCKED(vkCmdSetDepthBias2EXT) LOCKED(vkCmdSetBlendConstants) LOCKED(vkCmdSetLineWidth) LOCKED(vkResetCommandBuffer) \
    LOCKED(vkResetCommandPool) LOCKED(vkTrimCommandPool) LOCKED(vkDestroyCommandPool) \
    LOCKED(vkFreeDescriptorSets) \
    UNLOCKED(vkResetDescriptorPool) UNLOCKED(vkAllocateMemory) UNLOCKED(vkQueueBindSparse) \
    UNLOCKED(vkQueueSubmit2) UNLOCKED(vkQueueSubmit2KHR) UNLOCKED(vkQueueWaitIdle) UNLOCKED(vkDeviceWaitIdle) CUSTOM(vkDestroyDevice) \
    DESTROY(vkDestroyImageView) DESTROY(vkDestroyBuffer) DESTROY(vkDestroyPipeline) DESTROY(vkDestroyPipelineLayout) DESTROY(vkDestroyDescriptorSetLayout) \
    DESTROY(vkDestroyImage) DESTROY(vkFreeMemory) DESTROY(vkDestroyDescriptorPool) DESTROY(vkDestroyRenderPass) DESTROY(vkDestroyFramebuffer) \
    DESTROY(vkDestroyQueryPool) DESTROY(vkDestroySampler)

#define APS5_ENCODER_KIND(name) K_##name,
enum Kind : std::uint32_t {
    APS5_ENCODER_COMMANDS(APS5_ENCODER_KIND, APS5_ENCODER_KIND, APS5_ENCODER_KIND, APS5_ENCODER_KIND, APS5_ENCODER_KIND)
    KindCount
};
#undef APS5_ENCODER_KIND

std::array<PFN_vkVoidFunction, KindCount> reals{};
std::array<void (*)(const std::byte*), KindCount> replays{};

template<typename Pfn>
Pfn real(std::uint32_t kind) {
    return reinterpret_cast<Pfn>(reals[kind]);
}

void replayRecord(const Header& header, const std::byte* payload) {
    replays[header.kind](payload);
}

void runRecords(std::uint64_t until) {
    auto& queue = ring();
    auto at = queue.tail.load(std::memory_order_relaxed);
    const auto started = TickClock::now();
    std::uint32_t batchCount = 0;
    while (at != until) {
        const auto* record = queue.data.get() + (at % RingBytes);
        Header header;
        std::memcpy(&header, record, sizeof(Header));
        if (header.kind != WrapKind) replayRecord(header, record + sizeof(Header));
        at += header.size;
        if (++batchCount >= 64u) {
            batchCount = 0;
            queue.tail.store(at, std::memory_order_seq_cst);
            if (queue.draining.load(std::memory_order_seq_cst) != 0u) {
                if (Waits::Enabled()) Waits::NoteWake(Waits::Kind::EncoderRoom);
                {
                    std::lock_guard lock(queue.wakeMutex);
                }
                queue.tailCv.notify_all();
            }
        }
    }
    queue.tail.store(at, std::memory_order_seq_cst);
    if (queue.draining.load(std::memory_order_seq_cst) != 0u) {
        if (Waits::Enabled()) Waits::NoteWake(Waits::Kind::EncoderRoom);
        {
            std::lock_guard lock(queue.wakeMutex);
        }
        queue.tailCv.notify_all();
    }
    stats().replayNanoseconds.fetch_add(static_cast<std::uint64_t>((TickClock::now() - started).count()), std::memory_order_relaxed);
}

void notifyEncoder(Ring& queue) {
    if (!queue.sleeping.load(std::memory_order_seq_cst)) return;
    if (Waits::Enabled()) Waits::NoteWake(Waits::Kind::Encoder);
    {
        std::lock_guard lock(queue.wakeMutex);
    }
    queue.headCv.notify_all();
}

void publishHead(Ring& queue) {
    if (queue.pendingHead == queue.head.load(std::memory_order_relaxed)) return;
    queue.head.store(queue.pendingHead, std::memory_order_seq_cst);
    notifyEncoder(queue);
}

void sleepEncoder(Ring& queue) {
    const auto tail = queue.tail.load(std::memory_order_relaxed);
    const auto spinUntil = Waits::Now() + 80000;
    for (;;) {
        for (int round = 0; round < 16; ++round) {
            if (queue.head.load(std::memory_order_acquire) != tail) {
                Waits::NoteSpinHit(Waits::Kind::Encoder);
                return;
            }
            Waits::Pause();
        }
        if (Waits::Now() >= spinUntil) break;
    }
    const auto sleptAt = Waits::Now();
    {
        std::unique_lock lock(queue.wakeMutex);
        queue.sleeping.store(true, std::memory_order_seq_cst);
        queue.headCv.wait(lock, [&] { return queue.head.load(std::memory_order_seq_cst) != tail; });
        queue.sleeping.store(false, std::memory_order_seq_cst);
    }
    Waits::NoteSleep(Waits::Kind::Encoder, sleptAt);
}

void encoderThread() {
    AgcDriver::DriverDetail::NameDriverThread("rc encoder");
    CpuCacheProfile::PinStageThread(CpuCacheProfile::StageThread::Encoder, "rc encoder");
    auto& queue = ring();
    const bool blocks = Waits::Enabled();
    for (;;) {
        auto head = queue.head.load(std::memory_order_acquire);
        if (head == queue.tail.load(std::memory_order_relaxed)) {
            if (blocks) {
                sleepEncoder(queue);
                continue;
            }
            for (int spin = 0; spin < 2000 && head == queue.tail.load(std::memory_order_relaxed); ++spin) {
                std::this_thread::yield();
                head = queue.head.load(std::memory_order_acquire);
            }
            if (head == queue.tail.load(std::memory_order_relaxed)) {
                {
                    std::unique_lock lock(queue.wakeMutex);
                    queue.sleeping.store(true, std::memory_order_seq_cst);
                    queue.headCv.wait(lock, [&] { return queue.head.load(std::memory_order_seq_cst) != queue.tail.load(std::memory_order_relaxed); });
                    queue.sleeping.store(false, std::memory_order_seq_cst);
                }
                continue;
            }
        }
        std::lock_guard lock(poolMutex());
        for (;;) {
            runRecords(head);
            head = queue.head.load(std::memory_order_acquire);
            if (head == queue.tail.load(std::memory_order_relaxed)) break;
        }
    }
}

void startEncoder() {
    static std::once_flag started;
    std::call_once(started, [] {
        if (!syncMode() && !batchMode()) std::thread(encoderThread).detach();
    });
}

void waitForRoom(std::uint64_t seen) {
    if (batchMode()) {
        publishHead(ring());
        std::lock_guard lock(poolMutex());
        runRecords(ring().head.load(std::memory_order_seq_cst));
        return;
    }
    publishHead(ring());
    if (!Waits::Enabled()) {
        std::this_thread::yield();
        return;
    }
    auto& queue = ring();
    if (Waits::Spin(Waits::Kind::EncoderRoom, [&] { return queue.tail.load(std::memory_order_acquire) != seen; })) return;
    const auto sleptAt = Waits::Now();
    {
        std::unique_lock lock(queue.wakeMutex);
        queue.draining.fetch_add(1, std::memory_order_seq_cst);
        if (queue.sleeping.load(std::memory_order_seq_cst)) {
            if (Waits::Enabled()) Waits::NoteWake(Waits::Kind::Encoder);
            queue.headCv.notify_all();
        }
        queue.tailCv.wait(lock, [&] { return queue.tail.load(std::memory_order_seq_cst) != seen; });
        queue.draining.fetch_sub(1, std::memory_order_seq_cst);
    }
    Waits::NoteSleep(Waits::Kind::EncoderRoom, sleptAt);
}

std::byte* reserve(std::size_t payload, std::uint32_t kind) {
    auto& queue = ring();
    const auto size = sizeof(Header) + align16(payload);
    auto head = queue.pendingHead;
    const auto offset = head % RingBytes;
    if (offset + size > RingBytes) {
        const auto rest = RingBytes - offset;
        for (auto tail = queue.tail.load(std::memory_order_acquire); head + rest - tail > RingBytes; tail = queue.tail.load(std::memory_order_acquire)) waitForRoom(tail);
        Header wrap{static_cast<std::uint32_t>(rest), WrapKind, 0};
        std::memcpy(queue.data.get() + offset, &wrap, sizeof(Header));
        head += rest;
        queue.pendingHead = head;
        publishHead(queue);
    }
    for (auto tail = queue.tail.load(std::memory_order_acquire); head + size - tail > RingBytes; tail = queue.tail.load(std::memory_order_acquire)) waitForRoom(tail);
    auto* record = queue.data.get() + (head % RingBytes);
    Header header{static_cast<std::uint32_t>(size), kind, 0};
    std::memcpy(record, &header, sizeof(Header));
    queue.reserved = size;
    return record + sizeof(Header);
}

void commit() {
    auto& queue = ring();
    queue.pendingHead += queue.reserved;
    stats().deferred.fetch_add(1, std::memory_order_relaxed);
    stats().bytes.fetch_add(queue.reserved, std::memory_order_relaxed);
    if (syncMode()) {
        std::lock_guard lock(poolMutex());
        queue.head.store(queue.pendingHead, std::memory_order_seq_cst);
        runRecords(queue.pendingHead);
        return;
    }
    if (queue.batchDepth == 0u || queue.pendingHead - queue.head.load(std::memory_order_relaxed) >= 262144u) publishHead(queue);
}

template<typename Pfn>
struct ValueCommand;

template<typename... A>
struct ValueCommand<void (VKAPI_PTR*)(A...)> {
    using Pfn = void (VKAPI_PTR*)(A...);
    using Tuple = std::tuple<A...>;

    template<std::uint32_t Kind>
    static void VKAPI_CALL thunk(A... args) {
        if (!onOwner()) {
            stats().otherThread.fetch_add(1, std::memory_order_relaxed);
            Drain();
            std::lock_guard lock(poolMutex());
            real<Pfn>(Kind)(args...);
            return;
        }
        Out out{reserve((align16(sizeof(A)) + ... + 0u), Kind)};
        (out.value(args), ...);
        commit();
    }

    template<std::uint32_t Kind>
    static void replay(const std::byte* at) {
        In in{at};
        const Tuple values{in.value<A>()...};
        std::apply(real<Pfn>(Kind), values);
    }
};

template<typename Pfn>
struct DrainedCall;

template<typename R, typename... A>
struct DrainedCall<R (VKAPI_PTR*)(A...)> {
    using Pfn = R (VKAPI_PTR*)(A...);

    template<std::uint32_t Kind, bool Locked>
    static R VKAPI_CALL thunk(A... args) {
        if (onOwner()) stats().ownerDirect.fetch_add(1, std::memory_order_relaxed);
        else stats().otherThread.fetch_add(1, std::memory_order_relaxed);
        Drain();
        if (Locked || deferSubmits()) {
            std::lock_guard lock(poolMutex());
            return real<Pfn>(Kind)(args...);
        }
        return real<Pfn>(Kind)(args...);
    }
};

template<std::uint32_t Kind, typename Pfn, typename... A>
void direct(A... args) {
    if (onOwner()) stats().ownerDirect.fetch_add(1, std::memory_order_relaxed);
    else stats().otherThread.fetch_add(1, std::memory_order_relaxed);
    Drain();
    std::lock_guard lock(poolMutex());
    real<Pfn>(Kind)(args...);
}

void failDeferred(const char* call, VkResult result) {
    std::fprintf(stderr, "[recode-encoder] deferred %s failed: %d\n", call, static_cast<int>(result));
    if (result == VK_ERROR_DEVICE_LOST) Graphics::ReportDeviceLost();
    std::fflush(stderr);
    std::abort();
}

VKAPI_ATTR VkResult VKAPI_CALL beginCommandBuffer(VkCommandBuffer commands, const VkCommandBufferBeginInfo* info) {
    const bool own = onOwner();
    if (own && deferSubmits() && info != nullptr && info->pNext == nullptr && info->pInheritanceInfo == nullptr) {
        Out out{reserve(32u, K_vkBeginCommandBuffer)};
        out.value(commands);
        out.value(info->flags);
        commit();
        return VK_SUCCESS;
    }
    if (own) stats().ownerDirect.fetch_add(1, std::memory_order_relaxed);
    else stats().otherThread.fetch_add(1, std::memory_order_relaxed);
    Drain();
    std::lock_guard lock(poolMutex());
    if (own && !syncMode() && privateBuffers != nullptr && privateBuffers->find(commands) == privateBuffers->end()) stats().foreignBegins.fetch_add(1, std::memory_order_relaxed);
    return real<PFN_vkBeginCommandBuffer>(K_vkBeginCommandBuffer)(commands, info);
}

void replayBeginCommandBuffer(const std::byte* at) {
    In in{at};
    const auto commands = in.value<VkCommandBuffer>();
    VkCommandBufferBeginInfo info{};
    info.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
    info.flags = in.value<VkCommandBufferUsageFlags>();
    const auto result = real<PFN_vkBeginCommandBuffer>(K_vkBeginCommandBuffer)(commands, &info);
    if (result != VK_SUCCESS) failDeferred("vkBeginCommandBuffer", result);
}

VKAPI_ATTR VkResult VKAPI_CALL endCommandBuffer(VkCommandBuffer commands) {
    if (!deferSubmits() || !onOwner()) {
        if (onOwner()) stats().ownerDirect.fetch_add(1, std::memory_order_relaxed);
        else stats().otherThread.fetch_add(1, std::memory_order_relaxed);
        Drain();
        std::lock_guard lock(poolMutex());
        return real<PFN_vkEndCommandBuffer>(K_vkEndCommandBuffer)(commands);
    }
    Out out{reserve(16u, K_vkEndCommandBuffer)};
    out.value(commands);
    commit();
    publishHead(ring());
    return VK_SUCCESS;
}

void replayEndCommandBuffer(const std::byte* at) {
    In in{at};
    const auto commands = in.value<VkCommandBuffer>();
    const auto result = real<PFN_vkEndCommandBuffer>(K_vkEndCommandBuffer)(commands);
    if (result != VK_SUCCESS) failDeferred("vkEndCommandBuffer", result);
}

bool deferrableSubmits(std::uint32_t count, const VkSubmitInfo* submits) {
    if (count > DeferredSubmitLimit || (count != 0u && submits == nullptr)) return false;
    for (std::uint32_t index = 0; index < count; ++index) {
        const auto* next = static_cast<const VkBaseInStructure*>(submits[index].pNext);
        if (next == nullptr) continue;
        if (next->sType != VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO || next->pNext != nullptr) return false;
    }
    return true;
}

VKAPI_ATTR VkResult VKAPI_CALL queueSubmit(VkQueue queue, std::uint32_t count, const VkSubmitInfo* submits, VkFence fence) {
    if (!deferSubmits() || !onOwner() || !deferrableSubmits(count, submits)) {
        if (onOwner()) stats().ownerDirect.fetch_add(1, std::memory_order_relaxed);
        else stats().otherThread.fetch_add(1, std::memory_order_relaxed);
        Drain();
        if (deferSubmits()) {
            std::lock_guard lock(poolMutex());
            return real<PFN_vkQueueSubmit>(K_vkQueueSubmit)(queue, count, submits, fence);
        }
        return real<PFN_vkQueueSubmit>(K_vkQueueSubmit)(queue, count, submits, fence);
    }
    std::size_t bytes = 16u * 3u;
    for (std::uint32_t index = 0; index < count; ++index) {
        const auto& submit = submits[index];
        const auto* timeline = static_cast<const VkTimelineSemaphoreSubmitInfo*>(submit.pNext);
        bytes += 16u * 6u + arrayBytes<VkSemaphore>(submit.waitSemaphoreCount) + arrayBytes<VkPipelineStageFlags>(submit.waitSemaphoreCount) + arrayBytes<VkCommandBuffer>(submit.commandBufferCount) + arrayBytes<VkSemaphore>(submit.signalSemaphoreCount);
        if (timeline != nullptr) bytes += arrayBytes<std::uint64_t>(timeline->waitSemaphoreValueCount) + arrayBytes<std::uint64_t>(timeline->signalSemaphoreValueCount);
    }
    if (!fitsInRing(bytes)) {
        stats().ownerDirect.fetch_add(1, std::memory_order_relaxed);
        Drain();
        std::lock_guard lock(poolMutex());
        return real<PFN_vkQueueSubmit>(K_vkQueueSubmit)(queue, count, submits, fence);
    }
    Out out{reserve(bytes, K_vkQueueSubmit)};
    out.value(queue);
    out.value(fence);
    out.value(count);
    for (std::uint32_t index = 0; index < count; ++index) {
        const auto& submit = submits[index];
        const auto* timeline = static_cast<const VkTimelineSemaphoreSubmitInfo*>(submit.pNext);
        const std::uint32_t hasTimeline = timeline != nullptr ? 1u : 0u;
        const std::uint32_t waitValues = timeline != nullptr ? timeline->waitSemaphoreValueCount : 0u;
        const std::uint32_t signalValues = timeline != nullptr ? timeline->signalSemaphoreValueCount : 0u;
        out.value(submit.waitSemaphoreCount);
        out.value(submit.commandBufferCount);
        out.value(submit.signalSemaphoreCount);
        out.value(hasTimeline);
        out.value(waitValues);
        out.value(signalValues);
        out.array(submit.pWaitSemaphores, submit.waitSemaphoreCount);
        out.array(submit.pWaitDstStageMask, submit.waitSemaphoreCount);
        out.array(submit.pCommandBuffers, submit.commandBufferCount);
        out.array(submit.pSignalSemaphores, submit.signalSemaphoreCount);
        out.array(timeline != nullptr ? timeline->pWaitSemaphoreValues : nullptr, waitValues);
        out.array(timeline != nullptr ? timeline->pSignalSemaphoreValues : nullptr, signalValues);
    }
    stats().submitsDeferred.fetch_add(1, std::memory_order_relaxed);
    commit();
    publishHead(ring());
    return VK_SUCCESS;
}

void replayQueueSubmit(const std::byte* at) {
    In in{at};
    const auto queue = in.value<VkQueue>();
    const auto fence = in.value<VkFence>();
    const auto count = in.value<std::uint32_t>();
    std::array<VkSubmitInfo, DeferredSubmitLimit> submits{};
    std::array<VkTimelineSemaphoreSubmitInfo, DeferredSubmitLimit> timelines{};
    for (std::uint32_t index = 0; index < count; ++index) {
        auto& submit = submits[index];
        submit.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
        submit.waitSemaphoreCount = in.value<std::uint32_t>();
        submit.commandBufferCount = in.value<std::uint32_t>();
        submit.signalSemaphoreCount = in.value<std::uint32_t>();
        const auto hasTimeline = in.value<std::uint32_t>();
        const auto waitValues = in.value<std::uint32_t>();
        const auto signalValues = in.value<std::uint32_t>();
        submit.pWaitSemaphores = in.array<VkSemaphore>(submit.waitSemaphoreCount);
        submit.pWaitDstStageMask = in.array<VkPipelineStageFlags>(submit.waitSemaphoreCount);
        submit.pCommandBuffers = in.array<VkCommandBuffer>(submit.commandBufferCount);
        submit.pSignalSemaphores = in.array<VkSemaphore>(submit.signalSemaphoreCount);
        const auto* waitData = in.array<std::uint64_t>(waitValues);
        const auto* signalData = in.array<std::uint64_t>(signalValues);
        if (hasTimeline != 0u) {
            auto& timeline = timelines[index];
            timeline.sType = VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO;
            timeline.waitSemaphoreValueCount = waitValues;
            timeline.pWaitSemaphoreValues = waitData;
            timeline.signalSemaphoreValueCount = signalValues;
            timeline.pSignalSemaphoreValues = signalData;
            submit.pNext = &timeline;
        }
    }
    const auto result = real<PFN_vkQueueSubmit>(K_vkQueueSubmit)(queue, count, submits.data(), fence);
    if (result != VK_SUCCESS) failDeferred("vkQueueSubmit", result);
}

VKAPI_ATTR VkResult VKAPI_CALL queuePresent(VkQueue queue, const VkPresentInfoKHR* info) {
    if (!deferSubmits()) return real<PFN_vkQueuePresentKHR>(K_vkQueuePresentKHR)(queue, info);
    Drain();
    std::lock_guard lock(poolMutex());
    return real<PFN_vkQueuePresentKHR>(K_vkQueuePresentKHR)(queue, info);
}

VKAPI_ATTR VkResult VKAPI_CALL waitForFences(VkDevice device, std::uint32_t count, const VkFence* fences, VkBool32 all, std::uint64_t timeout) {
    if (deferSubmits()) Drain();
    return real<PFN_vkWaitForFences>(K_vkWaitForFences)(device, count, fences, all, timeout);
}

template<std::uint32_t Kind>
VKAPI_ATTR VkResult VKAPI_CALL waitSemaphores(VkDevice device, const VkSemaphoreWaitInfo* info, std::uint64_t timeout) {
    if (deferSubmits()) {
        if (batchMode()) Drain();
        else if (onOwner()) publishHead(ring());
    }
    return real<PFN_vkWaitSemaphores>(Kind)(device, info, timeout);
}

VKAPI_ATTR void VKAPI_CALL bindDescriptorSets(VkCommandBuffer commands, VkPipelineBindPoint point, VkPipelineLayout layout, std::uint32_t first, std::uint32_t count, const VkDescriptorSet* sets, std::uint32_t dynamicCount, const std::uint32_t* dynamicOffsets) {
    const auto payload = align16(sizeof(commands)) + align16(sizeof(point)) + align16(sizeof(layout)) + 3u * align16(sizeof(std::uint32_t)) + arrayBytes<VkDescriptorSet>(count) + arrayBytes<std::uint32_t>(dynamicCount);
    if (!onOwner() || !fitsInRing(payload)) return direct<K_vkCmdBindDescriptorSets, PFN_vkCmdBindDescriptorSets>(commands, point, layout, first, count, sets, dynamicCount, dynamicOffsets);
    Out out{reserve(payload, K_vkCmdBindDescriptorSets)};
    out.value(commands);
    out.value(point);
    out.value(layout);
    out.value(first);
    out.value(count);
    out.value(dynamicCount);
    out.array(sets, count);
    out.array(dynamicOffsets, dynamicCount);
    commit();
}

void replayBindDescriptorSets(const std::byte* at) {
    In in{at};
    const auto commands = in.value<VkCommandBuffer>();
    const auto point = in.value<VkPipelineBindPoint>();
    const auto layout = in.value<VkPipelineLayout>();
    const auto first = in.value<std::uint32_t>();
    const auto count = in.value<std::uint32_t>();
    const auto dynamicCount = in.value<std::uint32_t>();
    const auto* sets = in.array<VkDescriptorSet>(count);
    const auto* offsets = in.array<std::uint32_t>(dynamicCount);
    real<PFN_vkCmdBindDescriptorSets>(K_vkCmdBindDescriptorSets)(commands, point, layout, first, count, sets, dynamicCount, offsets);
}

VKAPI_ATTR void VKAPI_CALL pushConstants(VkCommandBuffer commands, VkPipelineLayout layout, VkShaderStageFlags stages, std::uint32_t offset, std::uint32_t size, const void* values) {
    const auto payload = align16(sizeof(commands)) + align16(sizeof(layout)) + 3u * 16u + arrayBytes<std::byte>(size);
    if (!onOwner() || !fitsInRing(payload)) return direct<K_vkCmdPushConstants, PFN_vkCmdPushConstants>(commands, layout, stages, offset, size, values);
    Out out{reserve(payload, K_vkCmdPushConstants)};
    out.value(commands);
    out.value(layout);
    out.value(stages);
    out.value(offset);
    out.value(size);
    out.array(static_cast<const std::byte*>(values), size);
    commit();
}

void replayPushConstants(const std::byte* at) {
    In in{at};
    const auto commands = in.value<VkCommandBuffer>();
    const auto layout = in.value<VkPipelineLayout>();
    const auto stages = in.value<VkShaderStageFlags>();
    const auto offset = in.value<std::uint32_t>();
    const auto size = in.value<std::uint32_t>();
    const auto* values = in.array<std::byte>(size);
    real<PFN_vkCmdPushConstants>(K_vkCmdPushConstants)(commands, layout, stages, offset, size, values);
}

VKAPI_ATTR void VKAPI_CALL bindVertexBuffers(VkCommandBuffer commands, std::uint32_t first, std::uint32_t count, const VkBuffer* buffers, const VkDeviceSize* offsets) {
    const auto payload = 16u * 3u + arrayBytes<VkBuffer>(count) + arrayBytes<VkDeviceSize>(count);
    if (!onOwner() || !fitsInRing(payload)) return direct<K_vkCmdBindVertexBuffers, PFN_vkCmdBindVertexBuffers>(commands, first, count, buffers, offsets);
    Out out{reserve(payload, K_vkCmdBindVertexBuffers)};
    out.value(commands);
    out.value(first);
    out.value(count);
    out.array(buffers, count);
    out.array(offsets, count);
    commit();
}

void replayBindVertexBuffers(const std::byte* at) {
    In in{at};
    const auto commands = in.value<VkCommandBuffer>();
    const auto first = in.value<std::uint32_t>();
    const auto count = in.value<std::uint32_t>();
    const auto* buffers = in.array<VkBuffer>(count);
    const auto* offsets = in.array<VkDeviceSize>(count);
    real<PFN_vkCmdBindVertexBuffers>(K_vkCmdBindVertexBuffers)(commands, first, count, buffers, offsets);
}

template<std::uint32_t Kind, typename Pfn, typename T>
struct FirstCountArray {
    static void VKAPI_CALL thunk(VkCommandBuffer commands, std::uint32_t first, std::uint32_t count, const T* items) {
        const auto payload = 16u * 3u + arrayBytes<T>(count);
        if (!onOwner() || !fitsInRing(payload)) return direct<Kind, Pfn>(commands, first, count, items);
        Out out{reserve(payload, Kind)};
        out.value(commands);
        out.value(first);
        out.value(count);
        out.array(items, count);
        commit();
    }
    static void replay(const std::byte* at) {
        In in{at};
        const auto commands = in.value<VkCommandBuffer>();
        const auto first = in.value<std::uint32_t>();
        const auto count = in.value<std::uint32_t>();
        const auto* items = in.array<T>(count);
        real<Pfn>(Kind)(commands, first, count, items);
    }
};

template<std::uint32_t Kind, typename Pfn, typename T>
struct CountArray {
    static void VKAPI_CALL thunk(VkCommandBuffer commands, std::uint32_t count, const T* items) {
        const auto payload = 16u * 2u + arrayBytes<T>(count);
        if (!onOwner() || !fitsInRing(payload)) return direct<Kind, Pfn>(commands, count, items);
        Out out{reserve(payload, Kind)};
        out.value(commands);
        out.value(count);
        out.array(items, count);
        commit();
    }
    static void replay(const std::byte* at) {
        In in{at};
        const auto commands = in.value<VkCommandBuffer>();
        const auto count = in.value<std::uint32_t>();
        const auto* items = in.array<T>(count);
        real<Pfn>(Kind)(commands, count, items);
    }
};

template<typename T>
bool chainFree(const T* items, std::uint32_t count) {
    for (std::uint32_t index = 0; index < count; ++index) {
        if (items[index].pNext != nullptr) return false;
    }
    return true;
}

VKAPI_ATTR void VKAPI_CALL pipelineBarrier(VkCommandBuffer commands, VkPipelineStageFlags source, VkPipelineStageFlags destination, VkDependencyFlags dependency, std::uint32_t memoryCount, const VkMemoryBarrier* memory, std::uint32_t bufferCount, const VkBufferMemoryBarrier* buffers, std::uint32_t imageCount, const VkImageMemoryBarrier* images) {
    const auto payload = 16u * 7u + arrayBytes<VkMemoryBarrier>(memoryCount) + arrayBytes<VkBufferMemoryBarrier>(bufferCount) + arrayBytes<VkImageMemoryBarrier>(imageCount);
    if (!onOwner() || !fitsInRing(payload) || !chainFree(memory, memoryCount) || !chainFree(buffers, bufferCount) || !chainFree(images, imageCount)) return direct<K_vkCmdPipelineBarrier, PFN_vkCmdPipelineBarrier>(commands, source, destination, dependency, memoryCount, memory, bufferCount, buffers, imageCount, images);
    Out out{reserve(payload, K_vkCmdPipelineBarrier)};
    out.value(commands);
    out.value(source);
    out.value(destination);
    out.value(dependency);
    out.value(memoryCount);
    out.value(bufferCount);
    out.value(imageCount);
    out.array(memory, memoryCount);
    out.array(buffers, bufferCount);
    out.array(images, imageCount);
    commit();
}

void replayPipelineBarrier(const std::byte* at) {
    In in{at};
    const auto commands = in.value<VkCommandBuffer>();
    const auto source = in.value<VkPipelineStageFlags>();
    const auto destination = in.value<VkPipelineStageFlags>();
    const auto dependency = in.value<VkDependencyFlags>();
    const auto memoryCount = in.value<std::uint32_t>();
    const auto bufferCount = in.value<std::uint32_t>();
    const auto imageCount = in.value<std::uint32_t>();
    const auto* memory = in.array<VkMemoryBarrier>(memoryCount);
    const auto* buffers = in.array<VkBufferMemoryBarrier>(bufferCount);
    const auto* images = in.array<VkImageMemoryBarrier>(imageCount);
    real<PFN_vkCmdPipelineBarrier>(K_vkCmdPipelineBarrier)(commands, source, destination, dependency, memoryCount, memory, bufferCount, buffers, imageCount, images);
}

template<std::uint32_t Kind>
struct PipelineBarrier2 {
    static void VKAPI_CALL thunk(VkCommandBuffer commands, const VkDependencyInfo* info) {
        if (info == nullptr) return direct<Kind, PFN_vkCmdPipelineBarrier2>(commands, info);
        const auto payload = 16u * 5u + arrayBytes<VkMemoryBarrier2>(info->memoryBarrierCount) + arrayBytes<VkBufferMemoryBarrier2>(info->bufferMemoryBarrierCount) + arrayBytes<VkImageMemoryBarrier2>(info->imageMemoryBarrierCount);
        if (!onOwner() || !fitsInRing(payload) || info->pNext != nullptr || !chainFree(info->pMemoryBarriers, info->memoryBarrierCount) || !chainFree(info->pBufferMemoryBarriers, info->bufferMemoryBarrierCount) || !chainFree(info->pImageMemoryBarriers, info->imageMemoryBarrierCount)) {
            return direct<Kind, PFN_vkCmdPipelineBarrier2>(commands, info);
        }
        Out out{reserve(payload, Kind)};
        out.value(commands);
        out.value(info->dependencyFlags);
        out.value(info->memoryBarrierCount);
        out.value(info->bufferMemoryBarrierCount);
        out.value(info->imageMemoryBarrierCount);
        out.array(info->pMemoryBarriers, info->memoryBarrierCount);
        out.array(info->pBufferMemoryBarriers, info->bufferMemoryBarrierCount);
        out.array(info->pImageMemoryBarriers, info->imageMemoryBarrierCount);
        commit();
    }
    static void replay(const std::byte* at) {
        In in{at};
        const auto commands = in.value<VkCommandBuffer>();
        VkDependencyInfo info{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
        info.dependencyFlags = in.value<VkDependencyFlags>();
        info.memoryBarrierCount = in.value<std::uint32_t>();
        info.bufferMemoryBarrierCount = in.value<std::uint32_t>();
        info.imageMemoryBarrierCount = in.value<std::uint32_t>();
        info.pMemoryBarriers = in.array<VkMemoryBarrier2>(info.memoryBarrierCount);
        info.pBufferMemoryBarriers = in.array<VkBufferMemoryBarrier2>(info.bufferMemoryBarrierCount);
        info.pImageMemoryBarriers = in.array<VkImageMemoryBarrier2>(info.imageMemoryBarrierCount);
        real<PFN_vkCmdPipelineBarrier2>(Kind)(commands, &info);
    }
};

VKAPI_ATTR void VKAPI_CALL copyBuffer(VkCommandBuffer commands, VkBuffer source, VkBuffer destination, std::uint32_t count, const VkBufferCopy* regions) {
    const auto payload = 16u * 4u + arrayBytes<VkBufferCopy>(count);
    if (!onOwner() || !fitsInRing(payload)) return direct<K_vkCmdCopyBuffer, PFN_vkCmdCopyBuffer>(commands, source, destination, count, regions);
    Out out{reserve(payload, K_vkCmdCopyBuffer)};
    out.value(commands);
    out.value(source);
    out.value(destination);
    out.value(count);
    out.array(regions, count);
    commit();
}

void replayCopyBuffer(const std::byte* at) {
    In in{at};
    const auto commands = in.value<VkCommandBuffer>();
    const auto source = in.value<VkBuffer>();
    const auto destination = in.value<VkBuffer>();
    const auto count = in.value<std::uint32_t>();
    const auto* regions = in.array<VkBufferCopy>(count);
    real<PFN_vkCmdCopyBuffer>(K_vkCmdCopyBuffer)(commands, source, destination, count, regions);
}

VKAPI_ATTR void VKAPI_CALL copyImage(VkCommandBuffer commands, VkImage source, VkImageLayout sourceLayout, VkImage destination, VkImageLayout destinationLayout, std::uint32_t count, const VkImageCopy* regions) {
    const auto payload = 16u * 6u + arrayBytes<VkImageCopy>(count);
    if (!onOwner() || !fitsInRing(payload)) return direct<K_vkCmdCopyImage, PFN_vkCmdCopyImage>(commands, source, sourceLayout, destination, destinationLayout, count, regions);
    Out out{reserve(payload, K_vkCmdCopyImage)};
    out.value(commands);
    out.value(source);
    out.value(sourceLayout);
    out.value(destination);
    out.value(destinationLayout);
    out.value(count);
    out.array(regions, count);
    commit();
}

void replayCopyImage(const std::byte* at) {
    In in{at};
    const auto commands = in.value<VkCommandBuffer>();
    const auto source = in.value<VkImage>();
    const auto sourceLayout = in.value<VkImageLayout>();
    const auto destination = in.value<VkImage>();
    const auto destinationLayout = in.value<VkImageLayout>();
    const auto count = in.value<std::uint32_t>();
    const auto* regions = in.array<VkImageCopy>(count);
    real<PFN_vkCmdCopyImage>(K_vkCmdCopyImage)(commands, source, sourceLayout, destination, destinationLayout, count, regions);
}

VKAPI_ATTR void VKAPI_CALL copyBufferToImage(VkCommandBuffer commands, VkBuffer source, VkImage destination, VkImageLayout layout, std::uint32_t count, const VkBufferImageCopy* regions) {
    const auto payload = 16u * 5u + arrayBytes<VkBufferImageCopy>(count);
    if (!onOwner() || !fitsInRing(payload)) return direct<K_vkCmdCopyBufferToImage, PFN_vkCmdCopyBufferToImage>(commands, source, destination, layout, count, regions);
    Out out{reserve(payload, K_vkCmdCopyBufferToImage)};
    out.value(commands);
    out.value(source);
    out.value(destination);
    out.value(layout);
    out.value(count);
    out.array(regions, count);
    commit();
}

void replayCopyBufferToImage(const std::byte* at) {
    In in{at};
    const auto commands = in.value<VkCommandBuffer>();
    const auto source = in.value<VkBuffer>();
    const auto destination = in.value<VkImage>();
    const auto layout = in.value<VkImageLayout>();
    const auto count = in.value<std::uint32_t>();
    const auto* regions = in.array<VkBufferImageCopy>(count);
    real<PFN_vkCmdCopyBufferToImage>(K_vkCmdCopyBufferToImage)(commands, source, destination, layout, count, regions);
}

VKAPI_ATTR void VKAPI_CALL copyImageToBuffer(VkCommandBuffer commands, VkImage source, VkImageLayout layout, VkBuffer destination, std::uint32_t count, const VkBufferImageCopy* regions) {
    const auto payload = 16u * 5u + arrayBytes<VkBufferImageCopy>(count);
    if (!onOwner() || !fitsInRing(payload)) return direct<K_vkCmdCopyImageToBuffer, PFN_vkCmdCopyImageToBuffer>(commands, source, layout, destination, count, regions);
    Out out{reserve(payload, K_vkCmdCopyImageToBuffer)};
    out.value(commands);
    out.value(source);
    out.value(layout);
    out.value(destination);
    out.value(count);
    out.array(regions, count);
    commit();
}

void replayCopyImageToBuffer(const std::byte* at) {
    In in{at};
    const auto commands = in.value<VkCommandBuffer>();
    const auto source = in.value<VkImage>();
    const auto layout = in.value<VkImageLayout>();
    const auto destination = in.value<VkBuffer>();
    const auto count = in.value<std::uint32_t>();
    const auto* regions = in.array<VkBufferImageCopy>(count);
    real<PFN_vkCmdCopyImageToBuffer>(K_vkCmdCopyImageToBuffer)(commands, source, layout, destination, count, regions);
}

VKAPI_ATTR void VKAPI_CALL blitImage(VkCommandBuffer commands, VkImage source, VkImageLayout sourceLayout, VkImage destination, VkImageLayout destinationLayout, std::uint32_t count, const VkImageBlit* regions, VkFilter filter) {
    const auto payload = 16u * 7u + arrayBytes<VkImageBlit>(count);
    if (!onOwner() || !fitsInRing(payload)) return direct<K_vkCmdBlitImage, PFN_vkCmdBlitImage>(commands, source, sourceLayout, destination, destinationLayout, count, regions, filter);
    Out out{reserve(payload, K_vkCmdBlitImage)};
    out.value(commands);
    out.value(source);
    out.value(sourceLayout);
    out.value(destination);
    out.value(destinationLayout);
    out.value(count);
    out.value(filter);
    out.array(regions, count);
    commit();
}

void replayBlitImage(const std::byte* at) {
    In in{at};
    const auto commands = in.value<VkCommandBuffer>();
    const auto source = in.value<VkImage>();
    const auto sourceLayout = in.value<VkImageLayout>();
    const auto destination = in.value<VkImage>();
    const auto destinationLayout = in.value<VkImageLayout>();
    const auto count = in.value<std::uint32_t>();
    const auto filter = in.value<VkFilter>();
    const auto* regions = in.array<VkImageBlit>(count);
    real<PFN_vkCmdBlitImage>(K_vkCmdBlitImage)(commands, source, sourceLayout, destination, destinationLayout, count, regions, filter);
}

VKAPI_ATTR void VKAPI_CALL resolveImage(VkCommandBuffer commands, VkImage source, VkImageLayout sourceLayout, VkImage destination, VkImageLayout destinationLayout, std::uint32_t count, const VkImageResolve* regions) {
    const auto payload = 16u * 6u + arrayBytes<VkImageResolve>(count);
    if (!onOwner() || !fitsInRing(payload)) return direct<K_vkCmdResolveImage, PFN_vkCmdResolveImage>(commands, source, sourceLayout, destination, destinationLayout, count, regions);
    Out out{reserve(payload, K_vkCmdResolveImage)};
    out.value(commands);
    out.value(source);
    out.value(sourceLayout);
    out.value(destination);
    out.value(destinationLayout);
    out.value(count);
    out.array(regions, count);
    commit();
}

void replayResolveImage(const std::byte* at) {
    In in{at};
    const auto commands = in.value<VkCommandBuffer>();
    const auto source = in.value<VkImage>();
    const auto sourceLayout = in.value<VkImageLayout>();
    const auto destination = in.value<VkImage>();
    const auto destinationLayout = in.value<VkImageLayout>();
    const auto count = in.value<std::uint32_t>();
    const auto* regions = in.array<VkImageResolve>(count);
    real<PFN_vkCmdResolveImage>(K_vkCmdResolveImage)(commands, source, sourceLayout, destination, destinationLayout, count, regions);
}

VKAPI_ATTR void VKAPI_CALL updateBuffer(VkCommandBuffer commands, VkBuffer buffer, VkDeviceSize offset, VkDeviceSize size, const void* data) {
    if (!onOwner() || size > 65536u) return direct<K_vkCmdUpdateBuffer, PFN_vkCmdUpdateBuffer>(commands, buffer, offset, size, data);
    const auto bytes = static_cast<std::uint32_t>(size);
    Out out{reserve(16u * 4u + arrayBytes<std::byte>(bytes), K_vkCmdUpdateBuffer)};
    out.value(commands);
    out.value(buffer);
    out.value(offset);
    out.value(size);
    out.array(static_cast<const std::byte*>(data), bytes);
    commit();
}

void replayUpdateBuffer(const std::byte* at) {
    In in{at};
    const auto commands = in.value<VkCommandBuffer>();
    const auto buffer = in.value<VkBuffer>();
    const auto offset = in.value<VkDeviceSize>();
    const auto size = in.value<VkDeviceSize>();
    const auto* data = in.array<std::byte>(static_cast<std::uint32_t>(size));
    real<PFN_vkCmdUpdateBuffer>(K_vkCmdUpdateBuffer)(commands, buffer, offset, size, data);
}

VKAPI_ATTR void VKAPI_CALL clearColorImage(VkCommandBuffer commands, VkImage image, VkImageLayout layout, const VkClearColorValue* color, std::uint32_t count, const VkImageSubresourceRange* ranges) {
    const auto payload = 16u * 4u + align16(sizeof(VkClearColorValue)) + arrayBytes<VkImageSubresourceRange>(count);
    if (!onOwner() || color == nullptr || !fitsInRing(payload)) return direct<K_vkCmdClearColorImage, PFN_vkCmdClearColorImage>(commands, image, layout, color, count, ranges);
    Out out{reserve(payload, K_vkCmdClearColorImage)};
    out.value(commands);
    out.value(image);
    out.value(layout);
    out.value(*color);
    out.value(count);
    out.array(ranges, count);
    commit();
}

void replayClearColorImage(const std::byte* at) {
    In in{at};
    const auto commands = in.value<VkCommandBuffer>();
    const auto image = in.value<VkImage>();
    const auto layout = in.value<VkImageLayout>();
    const auto color = in.value<VkClearColorValue>();
    const auto count = in.value<std::uint32_t>();
    const auto* ranges = in.array<VkImageSubresourceRange>(count);
    real<PFN_vkCmdClearColorImage>(K_vkCmdClearColorImage)(commands, image, layout, &color, count, ranges);
}

VKAPI_ATTR void VKAPI_CALL clearDepthStencilImage(VkCommandBuffer commands, VkImage image, VkImageLayout layout, const VkClearDepthStencilValue* value, std::uint32_t count, const VkImageSubresourceRange* ranges) {
    const auto payload = 16u * 4u + align16(sizeof(VkClearDepthStencilValue)) + arrayBytes<VkImageSubresourceRange>(count);
    if (!onOwner() || value == nullptr || !fitsInRing(payload)) return direct<K_vkCmdClearDepthStencilImage, PFN_vkCmdClearDepthStencilImage>(commands, image, layout, value, count, ranges);
    Out out{reserve(payload, K_vkCmdClearDepthStencilImage)};
    out.value(commands);
    out.value(image);
    out.value(layout);
    out.value(*value);
    out.value(count);
    out.array(ranges, count);
    commit();
}

void replayClearDepthStencilImage(const std::byte* at) {
    In in{at};
    const auto commands = in.value<VkCommandBuffer>();
    const auto image = in.value<VkImage>();
    const auto layout = in.value<VkImageLayout>();
    const auto value = in.value<VkClearDepthStencilValue>();
    const auto count = in.value<std::uint32_t>();
    const auto* ranges = in.array<VkImageSubresourceRange>(count);
    real<PFN_vkCmdClearDepthStencilImage>(K_vkCmdClearDepthStencilImage)(commands, image, layout, &value, count, ranges);
}

VKAPI_ATTR void VKAPI_CALL clearAttachments(VkCommandBuffer commands, std::uint32_t count, const VkClearAttachment* attachments, std::uint32_t rectCount, const VkClearRect* rects) {
    const auto payload = 16u * 3u + arrayBytes<VkClearAttachment>(count) + arrayBytes<VkClearRect>(rectCount);
    if (!onOwner() || !fitsInRing(payload)) return direct<K_vkCmdClearAttachments, PFN_vkCmdClearAttachments>(commands, count, attachments, rectCount, rects);
    Out out{reserve(payload, K_vkCmdClearAttachments)};
    out.value(commands);
    out.value(count);
    out.value(rectCount);
    out.array(attachments, count);
    out.array(rects, rectCount);
    commit();
}

void replayClearAttachments(const std::byte* at) {
    In in{at};
    const auto commands = in.value<VkCommandBuffer>();
    const auto count = in.value<std::uint32_t>();
    const auto rectCount = in.value<std::uint32_t>();
    const auto* attachments = in.array<VkClearAttachment>(count);
    const auto* rects = in.array<VkClearRect>(rectCount);
    real<PFN_vkCmdClearAttachments>(K_vkCmdClearAttachments)(commands, count, attachments, rectCount, rects);
}

VKAPI_ATTR void VKAPI_CALL beginRenderPass(VkCommandBuffer commands, const VkRenderPassBeginInfo* info, VkSubpassContents contents) {
    if (!onOwner() || info == nullptr || info->pNext != nullptr) return direct<K_vkCmdBeginRenderPass, PFN_vkCmdBeginRenderPass>(commands, info, contents);
    const auto payload = 16u * 2u + align16(sizeof(VkRenderPassBeginInfo)) + arrayBytes<VkClearValue>(info->clearValueCount);
    if (!fitsInRing(payload)) return direct<K_vkCmdBeginRenderPass, PFN_vkCmdBeginRenderPass>(commands, info, contents);
    Out out{reserve(payload, K_vkCmdBeginRenderPass)};
    out.value(commands);
    out.value(contents);
    out.value(*info);
    out.array(info->pClearValues, info->clearValueCount);
    commit();
}

void replayBeginRenderPass(const std::byte* at) {
    In in{at};
    const auto commands = in.value<VkCommandBuffer>();
    const auto contents = in.value<VkSubpassContents>();
    auto info = in.value<VkRenderPassBeginInfo>();
    info.pClearValues = in.array<VkClearValue>(info.clearValueCount);
    real<PFN_vkCmdBeginRenderPass>(K_vkCmdBeginRenderPass)(commands, &info, contents);
}

template<std::uint32_t Kind>
struct BeginRendering {
    static bool plain(const VkRenderingInfo* info) {
        if (info == nullptr || info->pNext != nullptr) return false;
        if (!chainFree(info->pColorAttachments, info->colorAttachmentCount)) return false;
        if (info->pDepthAttachment != nullptr && info->pDepthAttachment->pNext != nullptr) return false;
        return info->pStencilAttachment == nullptr || info->pStencilAttachment->pNext == nullptr;
    }
    static void VKAPI_CALL thunk(VkCommandBuffer commands, const VkRenderingInfo* info) {
        if (!onOwner() || !plain(info)) return direct<Kind, PFN_vkCmdBeginRendering>(commands, info);
        const std::uint32_t depth = info->pDepthAttachment != nullptr ? 1u : 0u;
        const std::uint32_t stencil = info->pStencilAttachment != nullptr ? 1u : 0u;
        const auto payload = 16u * 3u + align16(sizeof(VkRenderingInfo)) + arrayBytes<VkRenderingAttachmentInfo>(info->colorAttachmentCount) + arrayBytes<VkRenderingAttachmentInfo>(depth) + arrayBytes<VkRenderingAttachmentInfo>(stencil);
        if (!fitsInRing(payload)) return direct<Kind, PFN_vkCmdBeginRendering>(commands, info);
        Out out{reserve(payload, Kind)};
        out.value(commands);
        out.value(depth);
        out.value(stencil);
        out.value(*info);
        out.array(info->pColorAttachments, info->colorAttachmentCount);
        out.array(info->pDepthAttachment, depth);
        out.array(info->pStencilAttachment, stencil);
        commit();
    }
    static void replay(const std::byte* at) {
        In in{at};
        const auto commands = in.value<VkCommandBuffer>();
        const auto depth = in.value<std::uint32_t>();
        const auto stencil = in.value<std::uint32_t>();
        auto info = in.value<VkRenderingInfo>();
        info.pColorAttachments = in.array<VkRenderingAttachmentInfo>(info.colorAttachmentCount);
        info.pDepthAttachment = in.array<VkRenderingAttachmentInfo>(depth);
        info.pStencilAttachment = in.array<VkRenderingAttachmentInfo>(stencil);
        real<PFN_vkCmdBeginRendering>(Kind)(commands, &info);
    }
};

void replaySetCheckpointNV(const std::byte* at) {
    In in{at};
    const auto commands = in.value<VkCommandBuffer>();
    const auto marker = in.value<const void*>();
    if (CheckpointKindOf(marker) == CheckpointKind::none) {
        const auto token = static_cast<FaultToken>(reinterpret_cast<std::uintptr_t>(marker));
        if (token != 0u) Graphics::NoteRecordedCheckpoint(commands, token);
    }
    real<PFN_vkCmdSetCheckpointNV>(K_vkCmdSetCheckpointNV)(commands, marker);
}

VKAPI_ATTR VkResult VKAPI_CALL allocateCommandBuffers(VkDevice device, const VkCommandBufferAllocateInfo* info, VkCommandBuffer* buffers) {
    Drain();
    std::lock_guard lock(poolMutex());
    const auto allocate = real<PFN_vkAllocateCommandBuffers>(K_vkAllocateCommandBuffers);
    if (!onOwner() || syncMode() || info == nullptr || privatePool == VK_NULL_HANDLE || device != encoderDevice) return allocate(device, info, buffers);
    auto moved = *info;
    moved.commandPool = privatePool;
    const auto result = allocate(device, &moved, buffers);
    if (result == VK_SUCCESS) {
        for (std::uint32_t index = 0; index < info->commandBufferCount; ++index) privateBuffers->insert(buffers[index]);
    }
    return result;
}

VKAPI_ATTR void VKAPI_CALL freeCommandBuffers(VkDevice device, VkCommandPool pool, std::uint32_t count, const VkCommandBuffer* buffers) {
    Drain();
    std::lock_guard lock(poolMutex());
    const auto release = real<PFN_vkFreeCommandBuffers>(K_vkFreeCommandBuffers);
    if (privateBuffers == nullptr || privateBuffers->empty()) return release(device, pool, count, buffers);
    std::vector<VkCommandBuffer> own;
    std::vector<VkCommandBuffer> other;
    for (std::uint32_t index = 0; index < count; ++index) {
        if (buffers[index] == VK_NULL_HANDLE) continue;
        if (privateBuffers->erase(buffers[index]) != 0u) own.push_back(buffers[index]);
        else other.push_back(buffers[index]);
    }
    if (!own.empty()) release(device, privatePool, static_cast<std::uint32_t>(own.size()), own.data());
    if (!other.empty()) release(device, pool, static_cast<std::uint32_t>(other.size()), other.data());
}

VKAPI_ATTR void VKAPI_CALL destroyDevice(VkDevice device, const VkAllocationCallbacks* allocator) {
    Drain();
    const auto destroy = real<PFN_vkDestroyDevice>(K_vkDestroyDevice);
    {
        std::lock_guard lock(poolMutex());
        if (device != VK_NULL_HANDLE && device == encoderDevice) {
            if (privatePool != VK_NULL_HANDLE) {
                auto destroyPool = innerProc != nullptr ? reinterpret_cast<PFN_vkDestroyCommandPool>(innerProc(device, "vkDestroyCommandPool")) : nullptr;
                if (destroyPool == nullptr) destroyPool = real<PFN_vkDestroyCommandPool>(K_vkDestroyCommandPool);
                if (destroyPool != nullptr) destroyPool(device, privatePool, nullptr);
                privatePool = VK_NULL_HANDLE;
            }
            if (privateBuffers != nullptr) privateBuffers->clear();
            encoderDevice = VK_NULL_HANDLE;
            innerProc = nullptr;
        }
    }
    if (destroy != nullptr) destroy(device, allocator);
}

template<typename Pfn>
struct DestroyCall;

template<typename... A>
struct DestroyCall<void (VKAPI_PTR*)(A...)> {
    using Pfn = void (VKAPI_PTR*)(A...);

    template<std::uint32_t Kind>
    static void VKAPI_CALL thunk(A... args) {
        if (!onOwner()) {
            stats().otherThread.fetch_add(1, std::memory_order_relaxed);
            Drain();
            if (deferSubmits()) {
                std::lock_guard lock(poolMutex());
                real<Pfn>(Kind)(args...);
                return;
            }
            real<Pfn>(Kind)(args...);
            return;
        }
        stats().destroys.fetch_add(1, std::memory_order_relaxed);
        Out out{reserve((align16(sizeof(A)) + ... + 0u), Kind)};
        (out.value(args), ...);
        commit();
    }
};

template<std::uint32_t Kind, typename Pfn>
PFN_vkVoidFunction destroyThunk() {
    replays[Kind] = &ValueCommand<Pfn>::template replay<Kind>;
    return reinterpret_cast<PFN_vkVoidFunction>(&DestroyCall<Pfn>::template thunk<Kind>);
}

template<std::uint32_t Kind, typename Pfn>
PFN_vkVoidFunction valueThunk() {
    replays[Kind] = &ValueCommand<Pfn>::template replay<Kind>;
    return reinterpret_cast<PFN_vkVoidFunction>(&ValueCommand<Pfn>::template thunk<Kind>);
}

template<std::uint32_t Kind, typename Pfn, bool Locked>
PFN_vkVoidFunction drainedThunk() {
    return reinterpret_cast<PFN_vkVoidFunction>(&DrainedCall<Pfn>::template thunk<Kind, Locked>);
}

PFN_vkVoidFunction customThunk(std::uint32_t kind) {
    switch (kind) {
    case K_vkCmdBindDescriptorSets: replays[kind] = &replayBindDescriptorSets; return reinterpret_cast<PFN_vkVoidFunction>(&bindDescriptorSets);
    case K_vkCmdPushConstants: replays[kind] = &replayPushConstants; return reinterpret_cast<PFN_vkVoidFunction>(&pushConstants);
    case K_vkCmdBindVertexBuffers: replays[kind] = &replayBindVertexBuffers; return reinterpret_cast<PFN_vkVoidFunction>(&bindVertexBuffers);
    case K_vkCmdSetViewport: replays[kind] = &FirstCountArray<K_vkCmdSetViewport, PFN_vkCmdSetViewport, VkViewport>::replay; return reinterpret_cast<PFN_vkVoidFunction>(&FirstCountArray<K_vkCmdSetViewport, PFN_vkCmdSetViewport, VkViewport>::thunk);
    case K_vkCmdSetScissor: replays[kind] = &FirstCountArray<K_vkCmdSetScissor, PFN_vkCmdSetScissor, VkRect2D>::replay; return reinterpret_cast<PFN_vkVoidFunction>(&FirstCountArray<K_vkCmdSetScissor, PFN_vkCmdSetScissor, VkRect2D>::thunk);
    case K_vkCmdSetColorWriteMaskEXT: replays[kind] = &FirstCountArray<K_vkCmdSetColorWriteMaskEXT, PFN_vkCmdSetColorWriteMaskEXT, VkColorComponentFlags>::replay; return reinterpret_cast<PFN_vkVoidFunction>(&FirstCountArray<K_vkCmdSetColorWriteMaskEXT, PFN_vkCmdSetColorWriteMaskEXT, VkColorComponentFlags>::thunk);
    case K_vkCmdSetViewportWithCount: replays[kind] = &CountArray<K_vkCmdSetViewportWithCount, PFN_vkCmdSetViewportWithCount, VkViewport>::replay; return reinterpret_cast<PFN_vkVoidFunction>(&CountArray<K_vkCmdSetViewportWithCount, PFN_vkCmdSetViewportWithCount, VkViewport>::thunk);
    case K_vkCmdSetViewportWithCountEXT: replays[kind] = &CountArray<K_vkCmdSetViewportWithCountEXT, PFN_vkCmdSetViewportWithCount, VkViewport>::replay; return reinterpret_cast<PFN_vkVoidFunction>(&CountArray<K_vkCmdSetViewportWithCountEXT, PFN_vkCmdSetViewportWithCount, VkViewport>::thunk);
    case K_vkCmdSetScissorWithCount: replays[kind] = &CountArray<K_vkCmdSetScissorWithCount, PFN_vkCmdSetScissorWithCount, VkRect2D>::replay; return reinterpret_cast<PFN_vkVoidFunction>(&CountArray<K_vkCmdSetScissorWithCount, PFN_vkCmdSetScissorWithCount, VkRect2D>::thunk);
    case K_vkCmdSetScissorWithCountEXT: replays[kind] = &CountArray<K_vkCmdSetScissorWithCountEXT, PFN_vkCmdSetScissorWithCount, VkRect2D>::replay; return reinterpret_cast<PFN_vkVoidFunction>(&CountArray<K_vkCmdSetScissorWithCountEXT, PFN_vkCmdSetScissorWithCount, VkRect2D>::thunk);
    case K_vkCmdExecuteCommands: replays[kind] = &CountArray<K_vkCmdExecuteCommands, PFN_vkCmdExecuteCommands, VkCommandBuffer>::replay; return reinterpret_cast<PFN_vkVoidFunction>(&CountArray<K_vkCmdExecuteCommands, PFN_vkCmdExecuteCommands, VkCommandBuffer>::thunk);
    case K_vkCmdPipelineBarrier: replays[kind] = &replayPipelineBarrier; return reinterpret_cast<PFN_vkVoidFunction>(&pipelineBarrier);
    case K_vkCmdPipelineBarrier2: replays[kind] = &PipelineBarrier2<K_vkCmdPipelineBarrier2>::replay; return reinterpret_cast<PFN_vkVoidFunction>(&PipelineBarrier2<K_vkCmdPipelineBarrier2>::thunk);
    case K_vkCmdPipelineBarrier2KHR: replays[kind] = &PipelineBarrier2<K_vkCmdPipelineBarrier2KHR>::replay; return reinterpret_cast<PFN_vkVoidFunction>(&PipelineBarrier2<K_vkCmdPipelineBarrier2KHR>::thunk);
    case K_vkCmdCopyBuffer: replays[kind] = &replayCopyBuffer; return reinterpret_cast<PFN_vkVoidFunction>(&copyBuffer);
    case K_vkCmdCopyImage: replays[kind] = &replayCopyImage; return reinterpret_cast<PFN_vkVoidFunction>(&copyImage);
    case K_vkCmdCopyBufferToImage: replays[kind] = &replayCopyBufferToImage; return reinterpret_cast<PFN_vkVoidFunction>(&copyBufferToImage);
    case K_vkCmdCopyImageToBuffer: replays[kind] = &replayCopyImageToBuffer; return reinterpret_cast<PFN_vkVoidFunction>(&copyImageToBuffer);
    case K_vkCmdBlitImage: replays[kind] = &replayBlitImage; return reinterpret_cast<PFN_vkVoidFunction>(&blitImage);
    case K_vkCmdResolveImage: replays[kind] = &replayResolveImage; return reinterpret_cast<PFN_vkVoidFunction>(&resolveImage);
    case K_vkCmdUpdateBuffer: replays[kind] = &replayUpdateBuffer; return reinterpret_cast<PFN_vkVoidFunction>(&updateBuffer);
    case K_vkCmdClearColorImage: replays[kind] = &replayClearColorImage; return reinterpret_cast<PFN_vkVoidFunction>(&clearColorImage);
    case K_vkCmdClearDepthStencilImage: replays[kind] = &replayClearDepthStencilImage; return reinterpret_cast<PFN_vkVoidFunction>(&clearDepthStencilImage);
    case K_vkCmdClearAttachments: replays[kind] = &replayClearAttachments; return reinterpret_cast<PFN_vkVoidFunction>(&clearAttachments);
    case K_vkCmdBeginRenderPass: replays[kind] = &replayBeginRenderPass; return reinterpret_cast<PFN_vkVoidFunction>(&beginRenderPass);
    case K_vkCmdBeginRendering: replays[kind] = &BeginRendering<K_vkCmdBeginRendering>::replay; return reinterpret_cast<PFN_vkVoidFunction>(&BeginRendering<K_vkCmdBeginRendering>::thunk);
    case K_vkCmdBeginRenderingKHR: replays[kind] = &BeginRendering<K_vkCmdBeginRenderingKHR>::replay; return reinterpret_cast<PFN_vkVoidFunction>(&BeginRendering<K_vkCmdBeginRenderingKHR>::thunk);
    case K_vkAllocateCommandBuffers: return reinterpret_cast<PFN_vkVoidFunction>(&allocateCommandBuffers);
    case K_vkFreeCommandBuffers: return reinterpret_cast<PFN_vkVoidFunction>(&freeCommandBuffers);
    case K_vkBeginCommandBuffer: replays[kind] = &replayBeginCommandBuffer; return reinterpret_cast<PFN_vkVoidFunction>(&beginCommandBuffer);
    case K_vkEndCommandBuffer: replays[kind] = &replayEndCommandBuffer; return reinterpret_cast<PFN_vkVoidFunction>(&endCommandBuffer);
    case K_vkQueueSubmit: replays[kind] = &replayQueueSubmit; return reinterpret_cast<PFN_vkVoidFunction>(&queueSubmit);
    case K_vkQueuePresentKHR: return reinterpret_cast<PFN_vkVoidFunction>(&queuePresent);
    case K_vkWaitForFences: return reinterpret_cast<PFN_vkVoidFunction>(&waitForFences);
    case K_vkWaitSemaphores: return reinterpret_cast<PFN_vkVoidFunction>(&waitSemaphores<K_vkWaitSemaphores>);
    case K_vkWaitSemaphoresKHR: return reinterpret_cast<PFN_vkVoidFunction>(&waitSemaphores<K_vkWaitSemaphoresKHR>);
    case K_vkCmdSetCheckpointNV: replays[kind] = &replaySetCheckpointNV; return reinterpret_cast<PFN_vkVoidFunction>(&ValueCommand<PFN_vkCmdSetCheckpointNV>::template thunk<K_vkCmdSetCheckpointNV>);
    case K_vkDestroyDevice: return reinterpret_cast<PFN_vkVoidFunction>(&destroyDevice);
    default: return nullptr;
    }
}

struct Entry {
    const char* name;
    std::uint32_t kind;
    PFN_vkVoidFunction (*make)();
};

template<std::uint32_t Kind>
PFN_vkVoidFunction customMaker() {
    return customThunk(Kind);
}

const std::vector<Entry>& entries() {
#define APS5_ENCODER_VALUE(name) {#name, K_##name, &valueThunk<K_##name, PFN_##name>},
#define APS5_ENCODER_CUSTOM(name) {#name, K_##name, &customMaker<K_##name>},
#define APS5_ENCODER_LOCKED(name) {#name, K_##name, &drainedThunk<K_##name, PFN_##name, true>},
#define APS5_ENCODER_UNLOCKED(name) {#name, K_##name, &drainedThunk<K_##name, PFN_##name, false>},
#define APS5_ENCODER_DESTROY(name) {#name, K_##name, &destroyThunk<K_##name, PFN_##name>},
    static const std::vector<Entry> table = {
        APS5_ENCODER_COMMANDS(APS5_ENCODER_VALUE, APS5_ENCODER_CUSTOM, APS5_ENCODER_LOCKED, APS5_ENCODER_UNLOCKED, APS5_ENCODER_DESTROY)
    };
#undef APS5_ENCODER_DESTROY
#undef APS5_ENCODER_UNLOCKED
#undef APS5_ENCODER_LOCKED
#undef APS5_ENCODER_CUSTOM
#undef APS5_ENCODER_VALUE
    return table;
}

VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL encoderDeviceProc(VkDevice device, const char* name) {
    if (innerProc == nullptr || name == nullptr) return nullptr;
    const auto realFunction = innerProc(device, name);
    if (realFunction == nullptr) return nullptr;
    for (const auto& entry : entries()) {
        if (std::strcmp(entry.name, name) != 0) continue;
        reals[entry.kind] = realFunction;
        return entry.make();
    }
    if (std::strncmp(name, "vkCmd", 5) == 0) {
        std::fprintf(stderr, "[recode-encoder] %s is not known to the command encoder; calls to it are not ordered with deferred commands\n", name);
    }
    return realFunction;
}

}

bool Enabled() {
    return enabledMode();
}

PFN_vkGetDeviceProcAddr Install(VkDevice device, PFN_vkGetDeviceProcAddr inner, std::uint32_t queueFamily) {
    if (!enabledMode() || device == VK_NULL_HANDLE || inner == nullptr) return inner;
    Drain();
    std::lock_guard lock(poolMutex());
    innerProc = inner;
    if (device != encoderDevice) privatePool = VK_NULL_HANDLE;
    encoderDevice = device;
    encoderFamily = queueFamily;
    if (privateBuffers == nullptr) privateBuffers = new std::unordered_set<VkCommandBuffer>();
    privateBuffers->clear();
    if (!syncMode() && privatePool == VK_NULL_HANDLE) {
        const auto create = reinterpret_cast<PFN_vkCreateCommandPool>(inner(device, "vkCreateCommandPool"));
        VkCommandPoolCreateInfo info{};
        info.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
        info.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
        info.queueFamilyIndex = queueFamily;
        if (create == nullptr || create(device, &info, nullptr, &privatePool) != VK_SUCCESS) privatePool = VK_NULL_HANDLE;
    }
    std::fprintf(stderr, "[recode-encoder] installed (%s), private pool %s\n", syncMode() ? "sync" : batchMode() ? "batch" : "thread", privatePool != VK_NULL_HANDLE ? "made" : "none");
    return &encoderDeviceProc;
}

void AttachThisThread() {
    if (!enabledMode()) return;
    owner().store(std::this_thread::get_id(), std::memory_order_relaxed);
    startEncoder();
}

void BeginBatch() {
    if (!enabledMode() || syncMode() || !onOwner()) return;
    ++ring().batchDepth;
}

void EndBatch() {
    if (!enabledMode() || syncMode() || !onOwner()) return;
    auto& queue = ring();
    if (queue.batchDepth != 0u && --queue.batchDepth == 0u) publishHead(queue);
}

void Flush() {
    if (!enabledMode() || syncMode() || !onOwner()) return;
    if (ring().batchDepth != 0u) return;
    publishHead(ring());
}

VkResult ResetCompletedDescriptorPool(VkDevice device, VkDescriptorPool pool, VkDescriptorPoolResetFlags flags, PFN_vkResetDescriptorPool fallback) {
    if (enabledMode()) {
        if (const auto fn = real<PFN_vkResetDescriptorPool>(K_vkResetDescriptorPool); fn != nullptr) {
            std::lock_guard lock(poolMutex());
            return fn(device, pool, flags);
        }
    }
    return fallback != nullptr ? fallback(device, pool, flags) : VK_ERROR_INITIALIZATION_FAILED;
}

void Drain() {
    if (!enabledMode() || syncMode()) return;
    auto& queue = ring();
    if (onOwner()) publishHead(queue);
    if (batchMode()) {
        std::lock_guard lock(poolMutex());
        const auto until = queue.head.load(std::memory_order_seq_cst);
        if (queue.tail.load(std::memory_order_seq_cst) >= until) return;
        stats().drains.fetch_add(1, std::memory_order_relaxed);
        runRecords(until);
        return;
    }
    const auto head = queue.head.load(std::memory_order_seq_cst);
    if (queue.tail.load(std::memory_order_seq_cst) >= head) return;
    stats().drains.fetch_add(1, std::memory_order_relaxed);
    const auto started = TickClock::now();
    {
        std::unique_lock lock(queue.wakeMutex);
        queue.draining.fetch_add(1, std::memory_order_seq_cst);
        while (queue.tail.load(std::memory_order_seq_cst) < head) {
            if (queue.sleeping.load(std::memory_order_seq_cst)) {
                if (Waits::Enabled()) Waits::NoteWake(Waits::Kind::Encoder);
                queue.headCv.notify_all();
            }
            stats().drainWaits.fetch_add(1, std::memory_order_relaxed);
            queue.tailCv.wait(lock, [&] { return queue.tail.load(std::memory_order_seq_cst) >= head; });
        }
        queue.draining.fetch_sub(1, std::memory_order_seq_cst);
    }
    stats().drainNanoseconds.fetch_add(static_cast<std::uint64_t>((TickClock::now() - started).count()), std::memory_order_relaxed);
}

std::string Line() {
    auto& value = stats();
    char text[512];
    std::snprintf(text, sizeof(text), "[recode-encoder] deferred %llu (%.1f MiB), direct on the record thread %llu, from other threads %llu, drains %llu (%llu waits, %.1f ms), replay %.1f ms, begins on shared-pool buffers %llu, destroys queued %llu, submits queued %llu",
        static_cast<unsigned long long>(value.deferred.exchange(0)), static_cast<double>(value.bytes.exchange(0)) / 1048576.0,
        static_cast<unsigned long long>(value.ownerDirect.exchange(0)), static_cast<unsigned long long>(value.otherThread.exchange(0)),
        static_cast<unsigned long long>(value.drains.exchange(0)), static_cast<unsigned long long>(value.drainWaits.exchange(0)),
        static_cast<double>(value.drainNanoseconds.exchange(0)) / 1e6, static_cast<double>(value.replayNanoseconds.exchange(0)) / 1e6, static_cast<unsigned long long>(value.foreignBegins.exchange(0)), static_cast<unsigned long long>(value.destroys.exchange(0)), static_cast<unsigned long long>(value.submitsDeferred.exchange(0)));
    return text;
}

}
