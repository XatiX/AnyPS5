#include "prx/libSceAgcDriver/Unified/include/CommandEncoder.hpp"
#include "prx/libSceAgcDriver/Graphics/include/CommandCheckpoints.hpp"
#include "prx/libSceAgcDriver/Graphics/include/Context.hpp"
#include "prx/libSceAgcDriver/Unified/include/CpuCacheProfile.hpp"
#include "prx/libSceAgcDriver/Execution/include/Driver/Queues/WorkerAffinity.hpp"
#include "prx/libSceAgcDriver/Execution/include/GuestMemory.hpp"
#include "prx/libSceAgcDriver/Unified/include/FastLock.hpp"
#include "prx/libSceAgcDriver/Unified/include/MultiEncoder.hpp"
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
#include <shared_mutex>
#include <thread>
#include <tuple>
#include <type_traits>
#include <unordered_set>
#include <vector>

namespace AgcDriver::Unified::CommandEncoder {

namespace {

bool enabledMode() {
    return RouteOn();
}

bool drainDestroys() {
    static const bool enabled = [] {
        const char* value = std::getenv("APS5_RECODE_ENCODER_DRAIN_DESTROYS");
        return value != nullptr && value[0] == '1' && value[1] == '\0';
    }();
    return enabled;
}

constexpr std::size_t RingBytes = std::size_t{32} << 20;
constexpr std::uint32_t DeferredSubmitLimit = 8u;
constexpr std::uint32_t WrapKind = 0xffffffffu;
constexpr std::uint32_t WorkKind = 0xfffffffeu;
constexpr std::uint64_t PublishBytes = 65536u;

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
    std::uint64_t work;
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
    alignas(64) std::atomic<std::uint64_t> deferred{0};
    std::atomic<std::uint64_t> bytes{0};
    std::atomic<std::uint64_t> destroys{0};
    alignas(64) std::atomic<std::uint64_t> ownerDirect{0};
    std::atomic<std::uint64_t> otherThread{0};
    std::atomic<std::uint64_t> drains{0};
    std::atomic<std::uint64_t> drainWaits{0};
    std::atomic<std::uint64_t> drainNanoseconds{0};
    std::atomic<std::uint64_t> foreignBegins{0};
    std::atomic<std::uint64_t> submitsDeferred{0};
    std::atomic<std::uint64_t> destroysDirect{0};
    std::atomic<std::uint64_t> fusedCommands{0};
    alignas(64) std::atomic<std::uint64_t> replayNanoseconds{0};
};

constinit Stats counted;

Stats& stats() {
    return counted;
}

void countOwn(std::atomic<std::uint64_t>& value, std::uint64_t amount) {
    value.store(value.load(std::memory_order_relaxed) + amount, std::memory_order_relaxed);
}

struct Ring {
    std::unique_ptr<std::byte[]> data{new std::byte[RingBytes]};
    alignas(64) std::atomic<std::uint64_t> head{0};
    alignas(64) std::atomic<std::uint64_t> tail{0};
    alignas(64) Waits::SleepFlag encoder;
    std::atomic<std::uint32_t> draining{0};
    std::atomic<std::uint32_t> waitingRoom{0};
    std::uint64_t pendingHead = 0;
    std::uint32_t batchDepth = 0;
    std::uint64_t reserved = 0;
    std::uint64_t weight = 0;
    SrwMutex wakeMutex;
    SrwCondVar headCv;
    SrwCondVar tailCv;
};

Ring& ring() {
    static auto* value = new Ring();
    return *value;
}

SrwMutex& poolMutex() {
    static auto* value = new SrwMutex();
    return *value;
}

SrwMutex& queueMutex() {
    static auto* value = new SrwMutex();
    return *value;
}

SrwMutex& privateSetMutex() {
    static auto* value = new SrwMutex();
    return *value;
}

alignas(64) constinit std::atomic<std::uint32_t> ownerThread{0};
alignas(64) constinit std::atomic<VkQueue> graphicsQueue{VK_NULL_HANDLE};
alignas(64) constinit std::atomic<std::uint64_t> submitsQueued{0};
alignas(64) constinit std::atomic<std::uint64_t> submitsReplayed{0};
alignas(64) constinit std::atomic<bool> activeFused{false};
alignas(64) constinit std::atomic<std::uint64_t> batchReplayNs{0};
alignas(64) constinit std::atomic<bool> privatePoolReady{false};
alignas(64) constinit std::atomic<bool> independentReady{false};
alignas(64) constinit std::atomic<std::uint64_t> privateGeneration{1};

MultiEncoder::AdaptivePolicy& policy() {
    static auto* value = new MultiEncoder::AdaptivePolicy();
    return *value;
}

struct InlineWorkSlot {
    Work work = nullptr;
    std::vector<std::byte> payload;
};

InlineWorkSlot& inlineWork() {
    thread_local InlineWorkSlot slot;
    return slot;
}

thread_local TickClock::time_point fusedBatchStart{};
thread_local bool fusedBatchTiming = false;
thread_local bool fusedCommandPrivate = true;
thread_local VkCommandBuffer ownerIndependentBuffer = VK_NULL_HANDLE;

PFN_vkGetDeviceProcAddr innerProc = nullptr;
std::unordered_map<VkDevice, PFN_vkGetDeviceProcAddr>* deviceInnerProcs = nullptr;
std::unordered_map<VkDevice, VkCommandPool>* devicePrivatePools = nullptr;
std::atomic<std::uint32_t> installs{0};
VkDevice encoderDevice = VK_NULL_HANDLE;
VkCommandPool privatePool = VK_NULL_HANDLE;
std::unordered_set<VkCommandBuffer>* privateBuffers = nullptr;
std::unordered_set<VkCommandPool>* independentPools = nullptr;
std::unordered_set<VkCommandBuffer>* independentBuffers = nullptr;
DrawCalls directCalls;

bool onOwnerThread() {
    return CurrentThreadIdFast() == ownerThread.load(std::memory_order_relaxed);
}

bool onOwner() {
    return ownerIndependentBuffer == VK_NULL_HANDLE && onOwnerThread();
}

bool fusedInline() {
    return onOwner() && activeFused.load(std::memory_order_relaxed);
}

bool isPrivateBuffer(VkCommandBuffer commands) {
    if (commands == VK_NULL_HANDLE || !privatePoolReady.load(std::memory_order_acquire)) return false;
    std::shared_lock lock(privateSetMutex());
    return privateBuffers != nullptr && privateBuffers->find(commands) != privateBuffers->end();
}

bool isIndependentPool(VkCommandPool pool) {
    if (pool == VK_NULL_HANDLE || !independentReady.load(std::memory_order_acquire)) return false;
    std::shared_lock lock(privateSetMutex());
    return independentPools != nullptr && independentPools->find(pool) != independentPools->end();
}

bool isIndependentBuffer(VkCommandBuffer commands) {
    if (commands == VK_NULL_HANDLE || !independentReady.load(std::memory_order_acquire)) return false;
    std::shared_lock lock(privateSetMutex());
    return independentBuffers != nullptr && independentBuffers->find(commands) != independentBuffers->end();
}

bool submitsWaitOnSemaphore(std::uint32_t count, const VkSubmitInfo* submits) {
    if (submits == nullptr) return false;
    for (std::uint32_t i = 0; i < count; ++i) {
        if (submits[i].waitSemaphoreCount != 0u) return true;
    }
    return false;
}

bool submits2WaitOnSemaphore(std::uint32_t count, const VkSubmitInfo2* submits) {
    if (submits == nullptr) return false;
    for (std::uint32_t i = 0; i < count; ++i) {
        if (submits[i].waitSemaphoreInfoCount != 0u) return true;
    }
    return false;
}

bool submitsAllIndependent(std::uint32_t count, const VkSubmitInfo* submits) {
    if (!independentReady.load(std::memory_order_acquire)) return false;
    if (count == 0u || submits == nullptr) return true;
    std::shared_lock lock(privateSetMutex());
    if (independentBuffers == nullptr) return false;
    for (std::uint32_t i = 0; i < count; ++i) {
        const auto& submit = submits[i];
        for (std::uint32_t c = 0; c < submit.commandBufferCount; ++c) {
            if (submit.pCommandBuffers == nullptr || independentBuffers->find(submit.pCommandBuffers[c]) == independentBuffers->end()) return false;
        }
    }
    return true;
}

bool submits2AllIndependent(std::uint32_t count, const VkSubmitInfo2* submits) {
    if (!independentReady.load(std::memory_order_acquire)) return false;
    if (count == 0u || submits == nullptr) return true;
    std::shared_lock lock(privateSetMutex());
    if (independentBuffers == nullptr) return false;
    for (std::uint32_t i = 0; i < count; ++i) {
        const auto& submit = submits[i];
        for (std::uint32_t c = 0; c < submit.commandBufferInfoCount; ++c) {
            if (submit.pCommandBufferInfos == nullptr || independentBuffers->find(submit.pCommandBufferInfos[c].commandBuffer) == independentBuffers->end()) return false;
        }
    }
    return true;
}

void drainSubmits(std::uint64_t target);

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
    LOCKED(vkCmdSetEvent2) LOCKED(vkCmdSetEvent2KHR) CUSTOM(vkCmdPushDescriptorSetKHR) LOCKED(vkCmdBindShadersEXT) LOCKED(vkCmdTraceRaysKHR) \
    CUSTOM(vkEndCommandBuffer) CUSTOM(vkQueueSubmit) CUSTOM(vkQueuePresentKHR) CUSTOM(vkWaitForFences) CUSTOM(vkWaitSemaphores) CUSTOM(vkWaitSemaphoresKHR) CUSTOM(vkCmdSetCheckpointNV) \
    CUSTOM(vkCmdSetDepthBias2EXT) LOCKED(vkCmdSetBlendConstants) LOCKED(vkCmdSetLineWidth) CUSTOM(vkResetCommandBuffer) \
    LOCKED(vkResetCommandPool) LOCKED(vkTrimCommandPool) LOCKED(vkDestroyCommandPool) \
    LOCKED(vkFreeDescriptorSets) \
    UNLOCKED(vkResetDescriptorPool) CUSTOM(vkAllocateMemory) CUSTOM(vkQueueBindSparse) \
    CUSTOM(vkQueueSubmit2) CUSTOM(vkQueueSubmit2KHR) LOCKED(vkQueueWaitIdle) LOCKED(vkDeviceWaitIdle) CUSTOM(vkDestroyDevice) \
    DESTROY(vkDestroyImageView) DESTROY(vkDestroyBuffer) DESTROY(vkDestroyPipeline) DESTROY(vkDestroyPipelineLayout) DESTROY(vkDestroyDescriptorSetLayout) \
    DESTROY(vkDestroyImage) DESTROY(vkFreeMemory) DESTROY(vkDestroyDescriptorPool) DESTROY(vkDestroyRenderPass) DESTROY(vkDestroyFramebuffer) \
    DESTROY(vkDestroyQueryPool) DESTROY(vkDestroySampler)

#define APS5_ENCODER_KIND(name) K_##name,
enum Kind : std::uint32_t {
    APS5_ENCODER_COMMANDS(APS5_ENCODER_KIND, APS5_ENCODER_KIND, APS5_ENCODER_KIND, APS5_ENCODER_KIND, APS5_ENCODER_KIND)
    KindCount
};
#undef APS5_ENCODER_KIND

#define APS5_ENCODER_NAME(name) #name,
constexpr std::array<const char*, KindCount> kindNames{APS5_ENCODER_COMMANDS(APS5_ENCODER_NAME, APS5_ENCODER_NAME, APS5_ENCODER_NAME, APS5_ENCODER_NAME, APS5_ENCODER_NAME)};
#undef APS5_ENCODER_NAME

constinit std::array<std::atomic<std::uint64_t>, KindCount> stoppedBy{};

void countDirect(std::uint32_t kind) {
    if (!onOwner()) {
        stats().otherThread.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    stats().ownerDirect.fetch_add(1, std::memory_order_relaxed);
    stoppedBy[kind].fetch_add(1, std::memory_order_relaxed);
}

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
        auto* const record = queue.data.get() + (at % RingBytes);
        Header header;
        std::memcpy(&header, record, sizeof(Header));
        if (header.kind == WorkKind) reinterpret_cast<Work>(static_cast<std::uintptr_t>(header.work))(record + sizeof(Header));
        else if (header.kind != WrapKind) replayRecord(header, record + sizeof(Header));
        at += header.size;
        if (++batchCount >= 64u) {
            batchCount = 0;
            queue.tail.store(at, std::memory_order_seq_cst);
            if (queue.waitingRoom.load(std::memory_order_seq_cst) != 0u) {
                if (Waits::Enabled()) Waits::NoteWake(Waits::Kind::EncoderRoom);
                {
                    std::lock_guard lock(queue.wakeMutex);
                }
                queue.tailCv.notify_all();
            }
        }
    }
    queue.tail.store(at, std::memory_order_seq_cst);
    const bool hasRoomWaiter = queue.waitingRoom.load(std::memory_order_seq_cst) != 0u;
    if (hasRoomWaiter || queue.draining.load(std::memory_order_seq_cst) != 0u) {
        if (hasRoomWaiter && Waits::Enabled()) Waits::NoteWake(Waits::Kind::EncoderRoom);
        {
            std::lock_guard lock(queue.wakeMutex);
        }
        queue.tailCv.notify_all();
    }
    const auto elapsedNs = static_cast<std::uint64_t>((TickClock::now() - started).count());
    stats().replayNanoseconds.fetch_add(elapsedNs, std::memory_order_relaxed);
    batchReplayNs.fetch_add(elapsedNs, std::memory_order_relaxed);
}

void notifyEncoder(Ring& queue) {
    queue.encoder.Wake(queue.wakeMutex, queue.headCv, [] {
        if (Waits::Enabled()) Waits::NoteWake(Waits::Kind::Encoder);
    });
}

void publishHead(Ring& queue) {
    queue.weight = 0;
    if (queue.pendingHead == queue.head.load(std::memory_order_relaxed)) return;
    queue.head.store(queue.pendingHead, std::memory_order_seq_cst);
    notifyEncoder(queue);
}

void sleepEncoder(Ring& queue) {
    const auto tail = queue.tail.load(std::memory_order_relaxed);
    if (MultiEncoder::ShouldSpin(CpuCacheProfile::Current())) {
        const auto spinUntil = Waits::Now() + 500000;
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
    } else if (queue.head.load(std::memory_order_acquire) != tail) {
        return;
    }
    const auto sleptAt = Waits::Now();
    {
        std::unique_lock lock(queue.wakeMutex);
        queue.encoder.Wait(lock, queue.headCv, [&] { return queue.head.load(std::memory_order_seq_cst) != tail; });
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
                    queue.encoder.Wait(lock, queue.headCv, [&] { return queue.head.load(std::memory_order_seq_cst) != queue.tail.load(std::memory_order_relaxed); });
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
        std::thread(encoderThread).detach();
    });
}

void waitForRoom(std::uint64_t seen) {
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
        queue.waitingRoom.fetch_add(1, std::memory_order_seq_cst);
        if (queue.encoder.Asleep()) {
            if (Waits::Enabled()) Waits::NoteWake(Waits::Kind::Encoder);
            queue.headCv.notify_all();
        }
        queue.tailCv.wait(lock, [&] { return queue.tail.load(std::memory_order_seq_cst) != seen; });
        queue.waitingRoom.fetch_sub(1, std::memory_order_seq_cst);
    }
    Waits::NoteSleep(Waits::Kind::EncoderRoom, sleptAt);
}

std::byte* reserve(std::size_t payload, std::uint32_t kind, std::uint64_t work = 0u) {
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
    Header header{static_cast<std::uint32_t>(size), kind, work};
    std::memcpy(record, &header, sizeof(Header));
    queue.reserved = size;
    return record + sizeof(Header);
}

void commit() {
    auto& queue = ring();
    queue.pendingHead += queue.reserved;
    countOwn(stats().deferred, 1u);
    countOwn(stats().bytes, queue.reserved);
    if (queue.batchDepth == 0u || queue.pendingHead - queue.head.load(std::memory_order_relaxed) + queue.weight >= PublishBytes) publishHead(queue);
}

template<std::uint32_t Kind, typename Pfn, typename... A>
auto callFused(A... args) {
    countOwn(stats().fusedCommands, 1u);
    if (!fusedCommandPrivate) {
        std::lock_guard lock(poolMutex());
        return real<Pfn>(Kind)(args...);
    }
    return real<Pfn>(Kind)(args...);
}

template<typename Pfn>
struct ValueCommand;

template<typename First, typename... Rest>
struct ValueCommand<void (VKAPI_PTR*)(First, Rest...)> {
    using Pfn = void (VKAPI_PTR*)(First, Rest...);
    using Tuple = std::tuple<First, Rest...>;

    template<std::uint32_t Kind>
    static void VKAPI_CALL thunk(First first, Rest... rest) {
        if (fusedInline()) {
            callFused<Kind, Pfn>(first, rest...);
            return;
        }
        if (!onOwner()) {
            stats().otherThread.fetch_add(1, std::memory_order_relaxed);
            if constexpr (std::is_same_v<First, VkCommandBuffer>) {
                if (isIndependentBuffer(first)) {
                    real<Pfn>(Kind)(first, rest...);
                    return;
                }
            }
            Drain();
            std::lock_guard lock(poolMutex());
            real<Pfn>(Kind)(first, rest...);
            return;
        }
        Out out{reserve(align16(sizeof(First)) + (align16(sizeof(Rest)) + ... + 0u), Kind)};
        out.value(first);
        (out.value(rest), ...);
        commit();
    }

    template<std::uint32_t Kind>
    static void replay(const std::byte* at) {
        In in{at};
        const Tuple values{in.value<First>(), in.value<Rest>()...};
        std::apply(real<Pfn>(Kind), values);
    }
};

template<typename Pfn>
struct DrainedCall;

template<typename R, typename First, typename... Rest>
struct DrainedCall<R (VKAPI_PTR*)(First, Rest...)> {
    using Pfn = R (VKAPI_PTR*)(First, Rest...);

    template<std::uint32_t Kind, bool Locked>
    static R VKAPI_CALL thunk(First first, Rest... rest) {
        countDirect(Kind);
        if constexpr (std::is_same_v<First, VkCommandBuffer>) {
            if (!onOwner() && isIndependentBuffer(first)) return real<Pfn>(Kind)(first, rest...);
        }
        Drain();
        if constexpr (Locked) {
            std::lock_guard lock(poolMutex());
            std::lock_guard qlock(queueMutex());
            return real<Pfn>(Kind)(first, rest...);
        }
        return real<Pfn>(Kind)(first, rest...);
    }
};

template<std::uint32_t Kind, typename Pfn, typename First, typename... Rest>
void direct(First first, Rest... rest) {
    countDirect(Kind);
    if constexpr (std::is_same_v<First, VkCommandBuffer>) {
        if (!onOwner() && isIndependentBuffer(first)) {
            real<Pfn>(Kind)(first, rest...);
            return;
        }
    }
    Drain();
    std::lock_guard lock(poolMutex());
    real<Pfn>(Kind)(first, rest...);
}

void failDeferred(const char* call, VkResult result) {
    std::fprintf(stderr, "[recode-encoder] deferred %s failed: %d\n", call, static_cast<int>(result));
    if (result == VK_ERROR_DEVICE_LOST) Graphics::ReportDeviceLost();
    std::fflush(stderr);
    std::abort();
}

VKAPI_ATTR VkResult VKAPI_CALL beginCommandBuffer(VkCommandBuffer commands, const VkCommandBufferBeginInfo* info) {
    const bool own = onOwnerThread();
    if (isIndependentBuffer(commands)) {
        if (!own) stats().otherThread.fetch_add(1, std::memory_order_relaxed);
        const auto result = real<PFN_vkBeginCommandBuffer>(K_vkBeginCommandBuffer)(commands, info);
        if (own && result == VK_SUCCESS) ownerIndependentBuffer = commands;
        return result;
    }
    if (own) {
        if (!activeFused.load(std::memory_order_relaxed) && policy().Fused()) {
            Drain();
            activeFused.store(true, std::memory_order_release);
        }
        if (activeFused.load(std::memory_order_relaxed)) {
            fusedCommandPrivate = isPrivateBuffer(commands);
            fusedBatchStart = TickClock::now();
            fusedBatchTiming = true;
            return callFused<K_vkBeginCommandBuffer, PFN_vkBeginCommandBuffer>(commands, info);
        }
    }
    if (own && info != nullptr && info->pNext == nullptr && info->pInheritanceInfo == nullptr) {
        Out out{reserve(32u, K_vkBeginCommandBuffer)};
        out.value(commands);
        out.value(info->flags);
        commit();
        return VK_SUCCESS;
    }
    countDirect(K_vkBeginCommandBuffer);
    Drain();
    std::lock_guard lock(poolMutex());
    if (own && !isPrivateBuffer(commands)) stats().foreignBegins.fetch_add(1, std::memory_order_relaxed);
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

VKAPI_ATTR VkResult VKAPI_CALL resetCommandBuffer(VkCommandBuffer commands, VkCommandBufferResetFlags flags) {
    if (isIndependentBuffer(commands)) {
        if (!onOwnerThread()) stats().otherThread.fetch_add(1, std::memory_order_relaxed);
        return real<PFN_vkResetCommandBuffer>(K_vkResetCommandBuffer)(commands, flags);
    }
    if (fusedInline()) {
        fusedCommandPrivate = isPrivateBuffer(commands);
        return callFused<K_vkResetCommandBuffer, PFN_vkResetCommandBuffer>(commands, flags);
    }
    if (onOwner()) {
        Out out{reserve(32u, K_vkResetCommandBuffer)};
        out.value(commands);
        out.value(flags);
        commit();
        return VK_SUCCESS;
    }
    countDirect(K_vkResetCommandBuffer);
    Drain();
    std::lock_guard lock(poolMutex());
    return real<PFN_vkResetCommandBuffer>(K_vkResetCommandBuffer)(commands, flags);
}

void replayResetCommandBuffer(const std::byte* at) {
    In in{at};
    const auto commands = in.value<VkCommandBuffer>();
    const auto flags = in.value<VkCommandBufferResetFlags>();
    const auto result = real<PFN_vkResetCommandBuffer>(K_vkResetCommandBuffer)(commands, flags);
    if (result != VK_SUCCESS) failDeferred("vkResetCommandBuffer", result);
}

VKAPI_ATTR VkResult VKAPI_CALL endCommandBuffer(VkCommandBuffer commands) {
    if (isIndependentBuffer(commands)) {
        if (!onOwnerThread()) stats().otherThread.fetch_add(1, std::memory_order_relaxed);
        if (ownerIndependentBuffer == commands) ownerIndependentBuffer = VK_NULL_HANDLE;
        return real<PFN_vkEndCommandBuffer>(K_vkEndCommandBuffer)(commands);
    }
    if (fusedInline()) return callFused<K_vkEndCommandBuffer, PFN_vkEndCommandBuffer>(commands);
    if (!onOwner()) {
        countDirect(K_vkEndCommandBuffer);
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

void finishFusedSubmit() {
    if (fusedBatchTiming) {
        const auto elapsed = static_cast<std::uint64_t>((TickClock::now() - fusedBatchStart).count());
        fusedBatchTiming = false;
        policy().ObserveBatch(elapsed);
    }
    if (!policy().Fused()) {
        activeFused.store(false, std::memory_order_release);
        startEncoder();
    }
}

VKAPI_ATTR VkResult VKAPI_CALL queueSubmit(VkQueue queue, std::uint32_t count, const VkSubmitInfo* submits, VkFence fence) {
    const bool allIndep = count != 0u && submits != nullptr && submitsAllIndependent(count, submits);
    if (allIndep) {
        if (!onOwnerThread()) stats().otherThread.fetch_add(1, std::memory_order_relaxed);
        const auto gfx = graphicsQueue.load(std::memory_order_acquire);
        if (gfx != VK_NULL_HANDLE && queue != gfx) {
            if (submitsWaitOnSemaphore(count, submits)) {
                const auto queued = submitsQueued.load(std::memory_order_acquire);
                if (submitsReplayed.load(std::memory_order_acquire) < queued) drainSubmits(queued);
            }
            return real<PFN_vkQueueSubmit>(K_vkQueueSubmit)(queue, count, submits, fence);
        }
        const auto queued = submitsQueued.load(std::memory_order_acquire);
        if (submitsReplayed.load(std::memory_order_acquire) < queued) drainSubmits(queued);
        std::lock_guard qlock(queueMutex());
        return real<PFN_vkQueueSubmit>(K_vkQueueSubmit)(queue, count, submits, fence);
    }
    if (queue != VK_NULL_HANDLE) {
        VkQueue expected = VK_NULL_HANDLE;
        graphicsQueue.compare_exchange_strong(expected, queue, std::memory_order_acq_rel, std::memory_order_relaxed);
    }
    if (fusedInline()) {
        std::lock_guard qlock(queueMutex());
        countOwn(stats().fusedCommands, 1u);
        const auto result = real<PFN_vkQueueSubmit>(K_vkQueueSubmit)(queue, count, submits, fence);
        finishFusedSubmit();
        return result;
    }
    if (!onOwner()) {
        countDirect(K_vkQueueSubmit);
        const bool allIndep = submitsAllIndependent(count, submits);
        const auto gfx = graphicsQueue.load(std::memory_order_acquire);
        if (allIndep && gfx != VK_NULL_HANDLE && queue != gfx) {
            if (submitsWaitOnSemaphore(count, submits)) {
                const auto queued = submitsQueued.load(std::memory_order_acquire);
                if (submitsReplayed.load(std::memory_order_acquire) < queued) drainSubmits(queued);
            }
            return real<PFN_vkQueueSubmit>(K_vkQueueSubmit)(queue, count, submits, fence);
        }
        if (allIndep) {
            const auto queued = submitsQueued.load(std::memory_order_acquire);
            if (submitsReplayed.load(std::memory_order_acquire) < queued) drainSubmits(queued);
            std::lock_guard qlock(queueMutex());
            return real<PFN_vkQueueSubmit>(K_vkQueueSubmit)(queue, count, submits, fence);
        }
        Drain();
        std::lock_guard lock(poolMutex());
        std::lock_guard qlock(queueMutex());
        return real<PFN_vkQueueSubmit>(K_vkQueueSubmit)(queue, count, submits, fence);
    }
    if (!deferrableSubmits(count, submits)) {
        countDirect(K_vkQueueSubmit);
        Drain();
        std::lock_guard lock(poolMutex());
        std::lock_guard qlock(queueMutex());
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
        countDirect(K_vkQueueSubmit);
        Drain();
        std::lock_guard lock(poolMutex());
        std::lock_guard qlock(queueMutex());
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
    submitsQueued.fetch_add(1u, std::memory_order_acq_rel);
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
    VkResult result;
    {
        std::shared_lock gate(GuestMemory::SubmitGate());
        std::lock_guard qlock(queueMutex());
        result = real<PFN_vkQueueSubmit>(K_vkQueueSubmit)(queue, count, submits.data(), fence);
    }
    submitsReplayed.fetch_add(1u, std::memory_order_release);
    if (ring().draining.load(std::memory_order_seq_cst) != 0u) {
        {
            std::lock_guard lock(ring().wakeMutex);
        }
        ring().tailCv.notify_all();
    }
    const auto observed = batchReplayNs.exchange(0u, std::memory_order_relaxed);
    if (observed != 0u) policy().ObserveBatch(observed);
    if (result != VK_SUCCESS) failDeferred("vkQueueSubmit", result);
}

bool deferrableSubmits2(std::uint32_t count, const VkSubmitInfo2* submits) {
    if (count > DeferredSubmitLimit || (count != 0u && submits == nullptr)) return false;
    for (std::uint32_t index = 0; index < count; ++index) {
        const auto& submit = submits[index];
        if (submit.pNext != nullptr) return false;
        for (std::uint32_t wait = 0; wait < submit.waitSemaphoreInfoCount; ++wait) {
            if (submit.pWaitSemaphoreInfos == nullptr || submit.pWaitSemaphoreInfos[wait].pNext != nullptr) return false;
        }
        for (std::uint32_t cmd = 0; cmd < submit.commandBufferInfoCount; ++cmd) {
            if (submit.pCommandBufferInfos == nullptr || submit.pCommandBufferInfos[cmd].pNext != nullptr) return false;
        }
        for (std::uint32_t sig = 0; sig < submit.signalSemaphoreInfoCount; ++sig) {
            if (submit.pSignalSemaphoreInfos == nullptr || submit.pSignalSemaphoreInfos[sig].pNext != nullptr) return false;
        }
    }
    return true;
}

template<std::uint32_t Kind>
VKAPI_ATTR VkResult VKAPI_CALL queueSubmit2(VkQueue queue, std::uint32_t count, const VkSubmitInfo2* submits, VkFence fence) {
    const bool allIndep = count != 0u && submits != nullptr && submits2AllIndependent(count, submits);
    if (allIndep) {
        if (!onOwnerThread()) stats().otherThread.fetch_add(1, std::memory_order_relaxed);
        const auto gfx = graphicsQueue.load(std::memory_order_acquire);
        if (gfx != VK_NULL_HANDLE && queue != gfx) {
            if (submits2WaitOnSemaphore(count, submits)) {
                const auto queued = submitsQueued.load(std::memory_order_acquire);
                if (submitsReplayed.load(std::memory_order_acquire) < queued) drainSubmits(queued);
            }
            return real<PFN_vkQueueSubmit2>(Kind)(queue, count, submits, fence);
        }
        const auto queued = submitsQueued.load(std::memory_order_acquire);
        if (submitsReplayed.load(std::memory_order_acquire) < queued) drainSubmits(queued);
        std::lock_guard qlock(queueMutex());
        return real<PFN_vkQueueSubmit2>(Kind)(queue, count, submits, fence);
    }
    if (queue != VK_NULL_HANDLE) {
        VkQueue expected = VK_NULL_HANDLE;
        graphicsQueue.compare_exchange_strong(expected, queue, std::memory_order_acq_rel, std::memory_order_relaxed);
    }
    if (fusedInline()) {
        std::lock_guard qlock(queueMutex());
        countOwn(stats().fusedCommands, 1u);
        const auto result = real<PFN_vkQueueSubmit2>(Kind)(queue, count, submits, fence);
        finishFusedSubmit();
        return result;
    }
    if (!onOwner()) {
        countDirect(Kind);
        const bool allIndep = submits2AllIndependent(count, submits);
        const auto gfx = graphicsQueue.load(std::memory_order_acquire);
        if (allIndep && gfx != VK_NULL_HANDLE && queue != gfx) {
            if (submits2WaitOnSemaphore(count, submits)) {
                const auto queued = submitsQueued.load(std::memory_order_acquire);
                if (submitsReplayed.load(std::memory_order_acquire) < queued) drainSubmits(queued);
            }
            return real<PFN_vkQueueSubmit2>(Kind)(queue, count, submits, fence);
        }
        if (allIndep) {
            const auto queued = submitsQueued.load(std::memory_order_acquire);
            if (submitsReplayed.load(std::memory_order_acquire) < queued) drainSubmits(queued);
            std::lock_guard qlock(queueMutex());
            return real<PFN_vkQueueSubmit2>(Kind)(queue, count, submits, fence);
        }
        Drain();
        std::lock_guard lock(poolMutex());
        std::lock_guard qlock(queueMutex());
        return real<PFN_vkQueueSubmit2>(Kind)(queue, count, submits, fence);
    }
    if (!deferrableSubmits2(count, submits)) {
        countDirect(Kind);
        Drain();
        std::lock_guard lock(poolMutex());
        std::lock_guard qlock(queueMutex());
        return real<PFN_vkQueueSubmit2>(Kind)(queue, count, submits, fence);
    }
    std::size_t bytes = 16u * 3u;
    for (std::uint32_t index = 0; index < count; ++index) {
        const auto& submit = submits[index];
        bytes += 16u * 4u
            + arrayBytes<VkSemaphoreSubmitInfo>(submit.waitSemaphoreInfoCount)
            + arrayBytes<VkCommandBufferSubmitInfo>(submit.commandBufferInfoCount)
            + arrayBytes<VkSemaphoreSubmitInfo>(submit.signalSemaphoreInfoCount);
    }
    if (!fitsInRing(bytes)) {
        countDirect(Kind);
        Drain();
        std::lock_guard lock(poolMutex());
        std::lock_guard qlock(queueMutex());
        return real<PFN_vkQueueSubmit2>(Kind)(queue, count, submits, fence);
    }
    Out out{reserve(bytes, Kind)};
    out.value(queue);
    out.value(fence);
    out.value(count);
    for (std::uint32_t index = 0; index < count; ++index) {
        const auto& submit = submits[index];
        out.value(submit.flags);
        out.value(submit.waitSemaphoreInfoCount);
        out.value(submit.commandBufferInfoCount);
        out.value(submit.signalSemaphoreInfoCount);
        out.array(submit.pWaitSemaphoreInfos, submit.waitSemaphoreInfoCount);
        out.array(submit.pCommandBufferInfos, submit.commandBufferInfoCount);
        out.array(submit.pSignalSemaphoreInfos, submit.signalSemaphoreInfoCount);
    }
    submitsQueued.fetch_add(1u, std::memory_order_acq_rel);
    stats().submitsDeferred.fetch_add(1, std::memory_order_relaxed);
    commit();
    publishHead(ring());
    return VK_SUCCESS;
}

template<std::uint32_t Kind>
void replayQueueSubmit2(const std::byte* at) {
    In in{at};
    const auto queue = in.value<VkQueue>();
    const auto fence = in.value<VkFence>();
    const auto count = in.value<std::uint32_t>();
    std::array<VkSubmitInfo2, DeferredSubmitLimit> submits{};
    for (std::uint32_t index = 0; index < count; ++index) {
        auto& submit = submits[index];
        submit.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO_2;
        submit.pNext = nullptr;
        submit.flags = in.value<VkSubmitFlags>();
        submit.waitSemaphoreInfoCount = in.value<std::uint32_t>();
        submit.commandBufferInfoCount = in.value<std::uint32_t>();
        submit.signalSemaphoreInfoCount = in.value<std::uint32_t>();
        submit.pWaitSemaphoreInfos = in.array<VkSemaphoreSubmitInfo>(submit.waitSemaphoreInfoCount);
        submit.pCommandBufferInfos = in.array<VkCommandBufferSubmitInfo>(submit.commandBufferInfoCount);
        submit.pSignalSemaphoreInfos = in.array<VkSemaphoreSubmitInfo>(submit.signalSemaphoreInfoCount);
    }
    VkResult result;
    {
        std::shared_lock gate(GuestMemory::SubmitGate());
        std::lock_guard qlock(queueMutex());
        result = real<PFN_vkQueueSubmit2>(Kind)(queue, count, submits.data(), fence);
    }
    submitsReplayed.fetch_add(1u, std::memory_order_release);
    if (ring().draining.load(std::memory_order_seq_cst) != 0u) {
        {
            std::lock_guard lock(ring().wakeMutex);
        }
        ring().tailCv.notify_all();
    }
    const auto observed = batchReplayNs.exchange(0u, std::memory_order_relaxed);
    if (observed != 0u) policy().ObserveBatch(observed);
    if (result != VK_SUCCESS) failDeferred("vkQueueSubmit2", result);
}

VKAPI_ATTR VkResult VKAPI_CALL allocateMemory(VkDevice device, const VkMemoryAllocateInfo* info, const VkAllocationCallbacks* allocator, VkDeviceMemory* memory) {
    return real<PFN_vkAllocateMemory>(K_vkAllocateMemory)(device, info, allocator, memory);
}

VKAPI_ATTR VkResult VKAPI_CALL queueBindSparse(VkQueue queue, std::uint32_t count, const VkBindSparseInfo* binds, VkFence fence) {
    const auto gfx = graphicsQueue.load(std::memory_order_acquire);
    if (gfx != VK_NULL_HANDLE && queue != gfx) {
        return real<PFN_vkQueueBindSparse>(K_vkQueueBindSparse)(queue, count, binds, fence);
    }
    countDirect(K_vkQueueBindSparse);
    Drain();
    std::lock_guard qlock(queueMutex());
    return real<PFN_vkQueueBindSparse>(K_vkQueueBindSparse)(queue, count, binds, fence);
}

VKAPI_ATTR VkResult VKAPI_CALL queuePresent(VkQueue queue, const VkPresentInfoKHR* info) {
    const auto queued = submitsQueued.load(std::memory_order_acquire);
    if (submitsReplayed.load(std::memory_order_acquire) < queued) drainSubmits(queued);
    const auto gfx = graphicsQueue.load(std::memory_order_acquire);
    if (gfx != VK_NULL_HANDLE && queue != gfx) {
        return real<PFN_vkQueuePresentKHR>(K_vkQueuePresentKHR)(queue, info);
    }
    std::lock_guard qlock(queueMutex());
    return real<PFN_vkQueuePresentKHR>(K_vkQueuePresentKHR)(queue, info);
}

VKAPI_ATTR VkResult VKAPI_CALL waitForFences(VkDevice device, std::uint32_t count, const VkFence* fences, VkBool32 all, std::uint64_t timeout) {
    if (onOwnerThread()) publishHead(ring());
    if (timeout != 0u) {
        const auto queued = submitsQueued.load(std::memory_order_acquire);
        if (submitsReplayed.load(std::memory_order_acquire) < queued) drainSubmits(queued);
    }
    return real<PFN_vkWaitForFences>(K_vkWaitForFences)(device, count, fences, all, timeout);
}

template<std::uint32_t Kind>
VKAPI_ATTR VkResult VKAPI_CALL waitSemaphores(VkDevice device, const VkSemaphoreWaitInfo* info, std::uint64_t timeout) {
    if (onOwnerThread()) publishHead(ring());
    return real<PFN_vkWaitSemaphores>(Kind)(device, info, timeout);
}

VKAPI_ATTR void VKAPI_CALL bindDescriptorSets(VkCommandBuffer commands, VkPipelineBindPoint point, VkPipelineLayout layout, std::uint32_t first, std::uint32_t count, const VkDescriptorSet* sets, std::uint32_t dynamicCount, const std::uint32_t* dynamicOffsets) {
    if (fusedInline()) return callFused<K_vkCmdBindDescriptorSets, PFN_vkCmdBindDescriptorSets>(commands, point, layout, first, count, sets, dynamicCount, dynamicOffsets);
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

VKAPI_ATTR void VKAPI_CALL pushDescriptorSet(VkCommandBuffer commands, VkPipelineBindPoint point, VkPipelineLayout layout, std::uint32_t set, std::uint32_t writeCount, const VkWriteDescriptorSet* writes) {
    if (fusedInline()) return callFused<K_vkCmdPushDescriptorSetKHR, PFN_vkCmdPushDescriptorSetKHR>(commands, point, layout, set, writeCount, writes);
    constexpr std::uint32_t MaxWrites = 16u;
    if (!onOwner() || writeCount > MaxWrites || (writeCount != 0u && writes == nullptr)) {
        return direct<K_vkCmdPushDescriptorSetKHR, PFN_vkCmdPushDescriptorSetKHR>(commands, point, layout, set, writeCount, writes);
    }
    std::size_t payload = align16(sizeof(commands)) + align16(sizeof(point)) + align16(sizeof(layout)) + 2u * align16(sizeof(std::uint32_t)) + arrayBytes<VkWriteDescriptorSet>(writeCount);
    for (std::uint32_t i = 0; i < writeCount; ++i) {
        const auto& w = writes[i];
        if (w.pNext != nullptr || w.pTexelBufferView != nullptr) {
            return direct<K_vkCmdPushDescriptorSetKHR, PFN_vkCmdPushDescriptorSetKHR>(commands, point, layout, set, writeCount, writes);
        }
        payload += align16(sizeof(std::uint8_t));
        if (w.pBufferInfo != nullptr) payload += arrayBytes<VkDescriptorBufferInfo>(w.descriptorCount);
        else if (w.pImageInfo != nullptr) payload += arrayBytes<VkDescriptorImageInfo>(w.descriptorCount);
    }
    if (!fitsInRing(payload)) {
        return direct<K_vkCmdPushDescriptorSetKHR, PFN_vkCmdPushDescriptorSetKHR>(commands, point, layout, set, writeCount, writes);
    }
    Out out{reserve(payload, K_vkCmdPushDescriptorSetKHR)};
    out.value(commands);
    out.value(point);
    out.value(layout);
    out.value(set);
    out.value(writeCount);
    out.array(writes, writeCount);
    for (std::uint32_t i = 0; i < writeCount; ++i) {
        const auto& w = writes[i];
        if (w.pBufferInfo != nullptr) {
            out.value<std::uint8_t>(1u);
            out.array(w.pBufferInfo, w.descriptorCount);
        } else if (w.pImageInfo != nullptr) {
            out.value<std::uint8_t>(2u);
            out.array(w.pImageInfo, w.descriptorCount);
        } else {
            out.value<std::uint8_t>(0u);
        }
    }
    commit();
}

void replayPushDescriptorSet(const std::byte* at) {
    In in{at};
    const auto commands = in.value<VkCommandBuffer>();
    const auto point = in.value<VkPipelineBindPoint>();
    const auto layout = in.value<VkPipelineLayout>();
    const auto set = in.value<std::uint32_t>();
    const auto writeCount = in.value<std::uint32_t>();
    const auto* rawWrites = in.array<VkWriteDescriptorSet>(writeCount);
    std::array<VkWriteDescriptorSet, 16> writes{};
    for (std::uint32_t i = 0; i < writeCount; ++i) {
        writes[i] = rawWrites[i];
        writes[i].pBufferInfo = nullptr;
        writes[i].pImageInfo = nullptr;
        writes[i].pTexelBufferView = nullptr;
        const auto kind = in.value<std::uint8_t>();
        if (kind == 1u) writes[i].pBufferInfo = in.array<VkDescriptorBufferInfo>(writes[i].descriptorCount);
        else if (kind == 2u) writes[i].pImageInfo = in.array<VkDescriptorImageInfo>(writes[i].descriptorCount);
    }
    real<PFN_vkCmdPushDescriptorSetKHR>(K_vkCmdPushDescriptorSetKHR)(commands, point, layout, set, writeCount, writeCount != 0u ? writes.data() : nullptr);
}

VKAPI_ATTR void VKAPI_CALL pushConstants(VkCommandBuffer commands, VkPipelineLayout layout, VkShaderStageFlags stages, std::uint32_t offset, std::uint32_t size, const void* values) {
    if (fusedInline()) return callFused<K_vkCmdPushConstants, PFN_vkCmdPushConstants>(commands, layout, stages, offset, size, values);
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
    if (fusedInline()) return callFused<K_vkCmdBindVertexBuffers, PFN_vkCmdBindVertexBuffers>(commands, first, count, buffers, offsets);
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

VKAPI_ATTR void VKAPI_CALL setDepthBias2(VkCommandBuffer commands, const VkDepthBiasInfoEXT* info) {
    if (fusedInline()) return callFused<K_vkCmdSetDepthBias2EXT, PFN_vkCmdSetDepthBias2EXT>(commands, info);
    const auto* shape = static_cast<const VkDepthBiasRepresentationInfoEXT*>(info->pNext);
    const bool known = shape == nullptr || (shape->sType == VK_STRUCTURE_TYPE_DEPTH_BIAS_REPRESENTATION_INFO_EXT && shape->pNext == nullptr);
    if (!onOwner() || !known) return direct<K_vkCmdSetDepthBias2EXT, PFN_vkCmdSetDepthBias2EXT>(commands, info);
    Out out{reserve(7u * 16u, K_vkCmdSetDepthBias2EXT)};
    out.value(commands);
    out.value(info->depthBiasConstantFactor);
    out.value(info->depthBiasClamp);
    out.value(info->depthBiasSlopeFactor);
    out.value(shape != nullptr);
    out.value(shape != nullptr ? shape->depthBiasRepresentation : VK_DEPTH_BIAS_REPRESENTATION_LEAST_REPRESENTABLE_VALUE_FORMAT_EXT);
    out.value(shape != nullptr ? shape->depthBiasExact : VkBool32{VK_FALSE});
    commit();
}

void replaySetDepthBias2(const std::byte* at) {
    In in{at};
    const auto commands = in.value<VkCommandBuffer>();
    VkDepthBiasInfoEXT info{VK_STRUCTURE_TYPE_DEPTH_BIAS_INFO_EXT};
    info.depthBiasConstantFactor = in.value<float>();
    info.depthBiasClamp = in.value<float>();
    info.depthBiasSlopeFactor = in.value<float>();
    const auto shaped = in.value<bool>();
    VkDepthBiasRepresentationInfoEXT shape{VK_STRUCTURE_TYPE_DEPTH_BIAS_REPRESENTATION_INFO_EXT};
    shape.depthBiasRepresentation = in.value<VkDepthBiasRepresentationEXT>();
    shape.depthBiasExact = in.value<VkBool32>();
    if (shaped) info.pNext = &shape;
    real<PFN_vkCmdSetDepthBias2EXT>(K_vkCmdSetDepthBias2EXT)(commands, &info);
}

template<std::uint32_t Kind, typename Pfn, typename T>
struct FirstCountArray {
    static void VKAPI_CALL thunk(VkCommandBuffer commands, std::uint32_t first, std::uint32_t count, const T* items) {
        if (fusedInline()) return callFused<Kind, Pfn>(commands, first, count, items);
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
        if (fusedInline()) return callFused<Kind, Pfn>(commands, count, items);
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
    if (fusedInline()) return callFused<K_vkCmdPipelineBarrier, PFN_vkCmdPipelineBarrier>(commands, source, destination, dependency, memoryCount, memory, bufferCount, buffers, imageCount, images);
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
        if (fusedInline()) return callFused<Kind, PFN_vkCmdPipelineBarrier2>(commands, info);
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
    if (fusedInline()) return callFused<K_vkCmdCopyBuffer, PFN_vkCmdCopyBuffer>(commands, source, destination, count, regions);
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
    if (fusedInline()) return callFused<K_vkCmdCopyImage, PFN_vkCmdCopyImage>(commands, source, sourceLayout, destination, destinationLayout, count, regions);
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
    if (fusedInline()) return callFused<K_vkCmdCopyBufferToImage, PFN_vkCmdCopyBufferToImage>(commands, source, destination, layout, count, regions);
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
    if (fusedInline()) return callFused<K_vkCmdCopyImageToBuffer, PFN_vkCmdCopyImageToBuffer>(commands, source, layout, destination, count, regions);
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
    if (fusedInline()) return callFused<K_vkCmdBlitImage, PFN_vkCmdBlitImage>(commands, source, sourceLayout, destination, destinationLayout, count, regions, filter);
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
    if (fusedInline()) return callFused<K_vkCmdResolveImage, PFN_vkCmdResolveImage>(commands, source, sourceLayout, destination, destinationLayout, count, regions);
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
    if (fusedInline()) return callFused<K_vkCmdUpdateBuffer, PFN_vkCmdUpdateBuffer>(commands, buffer, offset, size, data);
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
    if (fusedInline()) return callFused<K_vkCmdClearColorImage, PFN_vkCmdClearColorImage>(commands, image, layout, color, count, ranges);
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
    if (fusedInline()) return callFused<K_vkCmdClearDepthStencilImage, PFN_vkCmdClearDepthStencilImage>(commands, image, layout, value, count, ranges);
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
    if (fusedInline()) return callFused<K_vkCmdClearAttachments, PFN_vkCmdClearAttachments>(commands, count, attachments, rectCount, rects);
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
    if (fusedInline()) return callFused<K_vkCmdBeginRenderPass, PFN_vkCmdBeginRenderPass>(commands, info, contents);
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
        if (fusedInline()) return callFused<Kind, PFN_vkCmdBeginRendering>(commands, info);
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

VKAPI_ATTR void VKAPI_CALL setCheckpointNV(VkCommandBuffer commands, const void* marker) {
    if (fusedInline()) {
        if (CheckpointKindOf(marker) == CheckpointKind::none) {
            const auto token = static_cast<FaultToken>(reinterpret_cast<std::uintptr_t>(marker));
            if (token != 0u) Graphics::NoteRecordedCheckpoint(commands, token);
        }
        return callFused<K_vkCmdSetCheckpointNV, PFN_vkCmdSetCheckpointNV>(commands, marker);
    }
    ValueCommand<PFN_vkCmdSetCheckpointNV>::template thunk<K_vkCmdSetCheckpointNV>(commands, marker);
}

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
    const auto allocate = real<PFN_vkAllocateCommandBuffers>(K_vkAllocateCommandBuffers);
    if (info != nullptr && isIndependentPool(info->commandPool)) {
        const auto result = allocate(device, info, buffers);
        if (result == VK_SUCCESS) {
            std::lock_guard setLock(privateSetMutex());
            if (independentBuffers == nullptr) independentBuffers = new std::unordered_set<VkCommandBuffer>();
            for (std::uint32_t index = 0; index < info->commandBufferCount; ++index) independentBuffers->insert(buffers[index]);
        }
        return result;
    }
    Drain();
    std::lock_guard lock(poolMutex());
    if (!onOwnerThread() || info == nullptr || privatePool == VK_NULL_HANDLE || device != encoderDevice) return allocate(device, info, buffers);
    auto moved = *info;
    moved.commandPool = privatePool;
    const auto result = allocate(device, &moved, buffers);
    if (result == VK_SUCCESS) {
        std::lock_guard setLock(privateSetMutex());
        for (std::uint32_t index = 0; index < info->commandBufferCount; ++index) privateBuffers->insert(buffers[index]);
    }
    return result;
}

VKAPI_ATTR void VKAPI_CALL freeCommandBuffers(VkDevice device, VkCommandPool pool, std::uint32_t count, const VkCommandBuffer* buffers) {
    const auto release = real<PFN_vkFreeCommandBuffers>(K_vkFreeCommandBuffers);
    if (isIndependentPool(pool)) {
        {
            std::lock_guard setLock(privateSetMutex());
            if (independentBuffers != nullptr) {
                for (std::uint32_t index = 0; index < count; ++index) {
                    if (buffers[index] == ownerIndependentBuffer) ownerIndependentBuffer = VK_NULL_HANDLE;
                    independentBuffers->erase(buffers[index]);
                }
            }
        }
        return release(device, pool, count, buffers);
    }
    Drain();
    std::lock_guard lock(poolMutex());
    std::vector<VkCommandBuffer> own;
    std::vector<VkCommandBuffer> other;
    {
        std::lock_guard setLock(privateSetMutex());
        if (independentBuffers != nullptr) {
            for (std::uint32_t index = 0; index < count; ++index) independentBuffers->erase(buffers[index]);
        }
        if (privateBuffers == nullptr || privateBuffers->empty()) return release(device, pool, count, buffers);
        for (std::uint32_t index = 0; index < count; ++index) {
            if (buffers[index] == VK_NULL_HANDLE) continue;
            if (privateBuffers->erase(buffers[index]) != 0u) own.push_back(buffers[index]);
            else other.push_back(buffers[index]);
        }
        if (!own.empty()) privateGeneration.fetch_add(1u, std::memory_order_release);
    }
    if (!own.empty()) release(device, privatePool, static_cast<std::uint32_t>(own.size()), own.data());
    if (!other.empty()) release(device, pool, static_cast<std::uint32_t>(other.size()), other.data());
}

VKAPI_ATTR void VKAPI_CALL destroyDevice(VkDevice device, const VkAllocationCallbacks* allocator) {
    Drain();
    PFN_vkDestroyDevice destroy = nullptr;
    {
        std::lock_guard lock(poolMutex());
        PFN_vkGetDeviceProcAddr devInner = nullptr;
        if (deviceInnerProcs != nullptr) {
            if (const auto found = deviceInnerProcs->find(device); found != deviceInnerProcs->end()) {
                devInner = found->second;
                deviceInnerProcs->erase(found);
            }
        }
        if (devInner == nullptr && device == encoderDevice) devInner = innerProc;
        if (devInner != nullptr) destroy = reinterpret_cast<PFN_vkDestroyDevice>(devInner(device, "vkDestroyDevice"));
        if (destroy == nullptr) destroy = real<PFN_vkDestroyDevice>(K_vkDestroyDevice);

        VkCommandPool devPool = VK_NULL_HANDLE;
        if (devicePrivatePools != nullptr) {
            if (const auto found = devicePrivatePools->find(device); found != devicePrivatePools->end()) {
                devPool = found->second;
                devicePrivatePools->erase(found);
            }
        }
        if (device != VK_NULL_HANDLE && device == encoderDevice) {
            if (devPool == VK_NULL_HANDLE) devPool = privatePool;
            privatePool = VK_NULL_HANDLE;
            privatePoolReady.store(false, std::memory_order_release);
            independentReady.store(false, std::memory_order_release);
            {
                std::lock_guard setLock(privateSetMutex());
                if (privateBuffers != nullptr) privateBuffers->clear();
                if (independentPools != nullptr) independentPools->clear();
                if (independentBuffers != nullptr) independentBuffers->clear();
                privateGeneration.fetch_add(1u, std::memory_order_release);
            }
            encoderDevice = VK_NULL_HANDLE;
            innerProc = nullptr;
        }
        if (devPool != VK_NULL_HANDLE) {
            auto destroyPool = devInner != nullptr ? reinterpret_cast<PFN_vkDestroyCommandPool>(devInner(device, "vkDestroyCommandPool")) : nullptr;
            if (destroyPool == nullptr) destroyPool = real<PFN_vkDestroyCommandPool>(K_vkDestroyCommandPool);
            if (destroyPool != nullptr) destroyPool(device, devPool, nullptr);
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
        if (onOwnerThread() && activeFused.load(std::memory_order_relaxed)) {
            countOwn(stats().destroysDirect, 1u);
            real<Pfn>(Kind)(args...);
            return;
        }
        if (!onOwnerThread()) {
            stats().otherThread.fetch_add(1, std::memory_order_relaxed);
            if (drainDestroys()) {
                Drain();
                std::lock_guard lock(poolMutex());
                real<Pfn>(Kind)(args...);
                return;
            }
            stats().destroysDirect.fetch_add(1, std::memory_order_relaxed);
            real<Pfn>(Kind)(args...);
            return;
        }
        countOwn(stats().destroys, 1u);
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
    case K_vkCmdPushDescriptorSetKHR: replays[kind] = &replayPushDescriptorSet; return reinterpret_cast<PFN_vkVoidFunction>(&pushDescriptorSet);
    case K_vkCmdPushConstants: replays[kind] = &replayPushConstants; return reinterpret_cast<PFN_vkVoidFunction>(&pushConstants);
    case K_vkCmdBindVertexBuffers: replays[kind] = &replayBindVertexBuffers; return reinterpret_cast<PFN_vkVoidFunction>(&bindVertexBuffers);
    case K_vkCmdSetDepthBias2EXT: replays[kind] = &replaySetDepthBias2; return reinterpret_cast<PFN_vkVoidFunction>(&setDepthBias2);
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
    case K_vkResetCommandBuffer: replays[kind] = &replayResetCommandBuffer; return reinterpret_cast<PFN_vkVoidFunction>(&resetCommandBuffer);
    case K_vkEndCommandBuffer: replays[kind] = &replayEndCommandBuffer; return reinterpret_cast<PFN_vkVoidFunction>(&endCommandBuffer);
    case K_vkQueueSubmit: replays[kind] = &replayQueueSubmit; return reinterpret_cast<PFN_vkVoidFunction>(&queueSubmit);
    case K_vkQueueSubmit2: replays[kind] = &replayQueueSubmit2<K_vkQueueSubmit2>; return reinterpret_cast<PFN_vkVoidFunction>(&queueSubmit2<K_vkQueueSubmit2>);
    case K_vkQueueSubmit2KHR: replays[kind] = &replayQueueSubmit2<K_vkQueueSubmit2KHR>; return reinterpret_cast<PFN_vkVoidFunction>(&queueSubmit2<K_vkQueueSubmit2KHR>);
    case K_vkAllocateMemory: return reinterpret_cast<PFN_vkVoidFunction>(&allocateMemory);
    case K_vkQueueBindSparse: return reinterpret_cast<PFN_vkVoidFunction>(&queueBindSparse);
    case K_vkQueuePresentKHR: return reinterpret_cast<PFN_vkVoidFunction>(&queuePresent);
    case K_vkWaitForFences: return reinterpret_cast<PFN_vkVoidFunction>(&waitForFences);
    case K_vkWaitSemaphores: return reinterpret_cast<PFN_vkVoidFunction>(&waitSemaphores<K_vkWaitSemaphores>);
    case K_vkWaitSemaphoresKHR: return reinterpret_cast<PFN_vkVoidFunction>(&waitSemaphores<K_vkWaitSemaphoresKHR>);
    case K_vkCmdSetCheckpointNV: replays[kind] = &replaySetCheckpointNV; return reinterpret_cast<PFN_vkVoidFunction>(&setCheckpointNV);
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

struct KnownName {
    const char* name = nullptr;
    VkDevice device = VK_NULL_HANDLE;
    std::uint32_t install = 0;
    PFN_vkVoidFunction function = nullptr;
    std::array<char, 48> text{};
};

PFN_vkVoidFunction lookUp(VkDevice device, const char* name);

VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL encoderDeviceProc(VkDevice device, const char* name) {
    if (innerProc == nullptr || name == nullptr) return nullptr;
    static FastTls<std::array<KnownName, 256>> knownTls;
    auto& known = knownTls.Get()[static_cast<std::size_t>((reinterpret_cast<std::uintptr_t>(name) * 0x9e3779b97f4a7c15ull) >> 56u)];
    const auto install = installs.load(std::memory_order_acquire);
    if (known.name == name && known.device == device && known.install == install && std::strcmp(known.text.data(), name) == 0) return known.function;
    const auto function = lookUp(device, name);
    const auto length = std::strlen(name);
    if (function == nullptr || length >= known.text.size()) return function;
    known.name = name;
    known.device = device;
    known.install = install;
    known.function = function;
    std::memcpy(known.text.data(), name, length + 1u);
    return function;
}

PFN_vkVoidFunction lookUp(VkDevice device, const char* name) {
    PFN_vkGetDeviceProcAddr resolver = nullptr;
    {
        std::lock_guard lock(poolMutex());
        if (deviceInnerProcs != nullptr) {
            if (const auto found = deviceInnerProcs->find(device); found != deviceInnerProcs->end()) resolver = found->second;
        }
        if (resolver == nullptr) resolver = innerProc;
    }
    if (resolver == nullptr) return nullptr;
    const auto realFunction = resolver(device, name);
    if (realFunction == nullptr) return nullptr;
    if (device != encoderDevice) {
        if (std::strcmp(name, "vkDestroyDevice") == 0) return reinterpret_cast<PFN_vkVoidFunction>(&destroyDevice);
        return realFunction;
    }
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
    if (deviceInnerProcs == nullptr) deviceInnerProcs = new std::unordered_map<VkDevice, PFN_vkGetDeviceProcAddr>();
    if (devicePrivatePools == nullptr) devicePrivatePools = new std::unordered_map<VkDevice, VkCommandPool>();
    (*deviceInnerProcs)[device] = inner;
    innerProc = inner;
    installs.fetch_add(1u, std::memory_order_acq_rel);
    graphicsQueue.store(VK_NULL_HANDLE, std::memory_order_release);
    submitsQueued.store(0u, std::memory_order_release);
    submitsReplayed.store(0u, std::memory_order_release);
    batchReplayNs.store(0u, std::memory_order_release);
    policy().Reset(CpuCacheProfile::Current(), MultiEncoder::Configured());
    activeFused.store(ownerThread.load(std::memory_order_relaxed) != 0u && policy().Fused(), std::memory_order_release);
    if (device != encoderDevice) privatePool = VK_NULL_HANDLE;
    encoderDevice = device;
    if (const auto existing = devicePrivatePools->find(device); existing != devicePrivatePools->end()) privatePool = existing->second;
    independentReady.store(false, std::memory_order_release);
    {
        std::lock_guard setLock(privateSetMutex());
        if (privateBuffers == nullptr) privateBuffers = new std::unordered_set<VkCommandBuffer>();
        if (independentPools == nullptr) independentPools = new std::unordered_set<VkCommandPool>();
        if (independentBuffers == nullptr) independentBuffers = new std::unordered_set<VkCommandBuffer>();
        privateBuffers->clear();
        independentPools->clear();
        independentBuffers->clear();
        privateGeneration.fetch_add(1u, std::memory_order_release);
    }
    const auto find = [&](auto& call, const char* name) { call = reinterpret_cast<std::remove_reference_t<decltype(call)>>(inner(device, name)); };
    find(directCalls.bindDescriptorSets, "vkCmdBindDescriptorSets");
    find(directCalls.pushConstants, "vkCmdPushConstants");
    find(directCalls.bindVertexBuffers, "vkCmdBindVertexBuffers");
    find(directCalls.bindIndexBuffer, "vkCmdBindIndexBuffer");
    find(directCalls.draw, "vkCmdDraw");
    find(directCalls.drawIndexed, "vkCmdDrawIndexed");
    if (privatePool == VK_NULL_HANDLE) {
        const auto create = reinterpret_cast<PFN_vkCreateCommandPool>(inner(device, "vkCreateCommandPool"));
        VkCommandPoolCreateInfo info{};
        info.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
        info.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
        info.queueFamilyIndex = queueFamily;
        if (create == nullptr || create(device, &info, nullptr, &privatePool) != VK_SUCCESS) privatePool = VK_NULL_HANDLE;
    }
    if (privatePool != VK_NULL_HANDLE) (*devicePrivatePools)[device] = privatePool;
    privatePoolReady.store(privatePool != VK_NULL_HANDLE, std::memory_order_release);
    std::fprintf(stderr, "[recode-encoder] installed, private pool %s\n", privatePool != VK_NULL_HANDLE ? "made" : "none");
    return &encoderDeviceProc;
}

void SetGraphicsQueue(VkQueue queue) {
    graphicsQueue.store(queue, std::memory_order_release);
}

void RegisterIndependentPool(VkCommandPool pool) {
    if (pool == VK_NULL_HANDLE) return;
    std::lock_guard setLock(privateSetMutex());
    if (independentPools == nullptr) independentPools = new std::unordered_set<VkCommandPool>();
    independentPools->insert(pool);
    independentReady.store(true, std::memory_order_release);
}

void AttachThisThread() {
    ownerThread.store(CurrentThreadIdFast(), std::memory_order_relaxed);
    const bool startFused = policy().Fused();
    activeFused.store(startFused, std::memory_order_release);
    if (!startFused) startEncoder();
}

bool OnRecordThread() {
    return onOwnerThread();
}

bool IsFused() {
    return activeFused.load(std::memory_order_acquire);
}

std::uint32_t ActiveWorkers() {
    return policy().Workers();
}

void SetModeForTest(const char* modeText) {
    Drain();
    policy().Reset(CpuCacheProfile::Current(), MultiEncoder::ParseConfig(modeText));
    const bool startFused = policy().Fused();
    activeFused.store(startFused, std::memory_order_release);
    if (!startFused) startEncoder();
}

std::byte* BeginWork(Work work, std::size_t bytes) {
    if (fusedInline()) {
        auto& slot = inlineWork();
        slot.work = work;
        slot.payload.resize(bytes);
        return slot.payload.data();
    }
    return reserve(bytes, WorkKind, static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(work)));
}

void EndWork(std::size_t weight) {
    auto& slot = inlineWork();
    if (slot.work != nullptr) {
        const auto fn = slot.work;
        slot.work = nullptr;
        countOwn(stats().fusedCommands, 1u);
        if (!fusedCommandPrivate) {
            std::lock_guard lock(poolMutex());
            fn(slot.payload.data());
            return;
        }
        fn(slot.payload.data());
        return;
    }
    ring().weight += weight;
    commit();
}

const DrawCalls& DirectCalls() {
    return directCalls;
}

void BeginBatch() {
    if (!onOwnerThread()) return;
    ++ring().batchDepth;
}

void EndBatch() {
    if (!onOwnerThread()) return;
    auto& queue = ring();
    if (queue.batchDepth != 0u && --queue.batchDepth == 0u) publishHead(queue);
}

void Flush() {
    if (!onOwnerThread()) return;
    if (ring().batchDepth != 0u) return;
    publishHead(ring());
}

VkResult ResetCompletedDescriptorPool(VkDevice device, VkDescriptorPool pool, VkDescriptorPoolResetFlags flags, PFN_vkResetDescriptorPool fallback) {
    if (enabledMode()) {
        if (const auto fn = real<PFN_vkResetDescriptorPool>(K_vkResetDescriptorPool); fn != nullptr) {
            std::unique_lock lock(poolMutex(), std::defer_lock);
            return fn(device, pool, flags);
        }
    }
    return fallback != nullptr ? fallback(device, pool, flags) : VK_ERROR_INITIALIZATION_FAILED;
}

namespace {

void drainSubmits(std::uint64_t target) {
    auto& queue = ring();
    if (onOwnerThread()) publishHead(queue);
    if (submitsReplayed.load(std::memory_order_acquire) >= target) return;
    stats().drains.fetch_add(1, std::memory_order_relaxed);
    const auto started = TickClock::now();
    if (queue.encoder.Asleep()) notifyEncoder(queue);
    if (MultiEncoder::ShouldSpin(CpuCacheProfile::Current())) {
        if (Waits::SpinUntil(Waits::Now() + 300000, [&] { return submitsReplayed.load(std::memory_order_acquire) >= target; })) {
            stats().drainNanoseconds.fetch_add(static_cast<std::uint64_t>((TickClock::now() - started).count()), std::memory_order_relaxed);
            return;
        }
    }
    {
        std::unique_lock lock(queue.wakeMutex);
        queue.draining.fetch_add(1, std::memory_order_seq_cst);
        while (submitsReplayed.load(std::memory_order_seq_cst) < target) {
            if (queue.encoder.Asleep()) {
                if (Waits::Enabled()) Waits::NoteWake(Waits::Kind::Encoder);
                queue.headCv.notify_all();
            }
            stats().drainWaits.fetch_add(1, std::memory_order_relaxed);
            queue.tailCv.wait(lock, [&] { return submitsReplayed.load(std::memory_order_seq_cst) >= target; });
        }
        queue.draining.fetch_sub(1, std::memory_order_seq_cst);
    }
    stats().drainNanoseconds.fetch_add(static_cast<std::uint64_t>((TickClock::now() - started).count()), std::memory_order_relaxed);
}

}

void Drain() {
    auto& queue = ring();
    if (onOwnerThread()) publishHead(queue);
    const auto head = queue.head.load(std::memory_order_seq_cst);
    if (queue.tail.load(std::memory_order_seq_cst) >= head) return;
    stats().drains.fetch_add(1, std::memory_order_relaxed);
    const auto started = TickClock::now();
    if (queue.encoder.Asleep()) notifyEncoder(queue);
    if (MultiEncoder::ShouldSpin(CpuCacheProfile::Current())) {
        if (Waits::SpinUntil(Waits::Now() + 300000, [&] { return queue.tail.load(std::memory_order_acquire) >= head; })) {
            stats().drainNanoseconds.fetch_add(static_cast<std::uint64_t>((TickClock::now() - started).count()), std::memory_order_relaxed);
            return;
        }
    }
    {
        std::unique_lock lock(queue.wakeMutex);
        queue.draining.fetch_add(1, std::memory_order_seq_cst);
        while (queue.tail.load(std::memory_order_seq_cst) < head) {
            if (queue.encoder.Asleep()) {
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
    std::uint32_t most = 0;
    std::uint64_t times = 0;
    for (std::uint32_t kind = 0; kind < KindCount; ++kind) {
        const auto count = stoppedBy[kind].exchange(0, std::memory_order_relaxed);
        if (count <= times) continue;
        most = kind;
        times = count;
    }
    char text[768];
    std::snprintf(text, sizeof(text), "[recode-encoder] deferred %llu (%.1f MiB), direct on the record thread %llu (most %s %llu), from other threads %llu, drains %llu (%llu waits, %.1f ms), replay %.1f ms, begins on shared-pool buffers %llu, destroys queued %llu (direct %llu), submits queued %llu, multi-encoder %s (%u workers, fused %llu, ewma %.1f ms)",
        static_cast<unsigned long long>(value.deferred.exchange(0)), static_cast<double>(value.bytes.exchange(0)) / 1048576.0,
        static_cast<unsigned long long>(value.ownerDirect.exchange(0)), times != 0u ? kindNames[most] : "none", static_cast<unsigned long long>(times), static_cast<unsigned long long>(value.otherThread.exchange(0)),
        static_cast<unsigned long long>(value.drains.exchange(0)), static_cast<unsigned long long>(value.drainWaits.exchange(0)),
        static_cast<double>(value.drainNanoseconds.exchange(0)) / 1e6, static_cast<double>(value.replayNanoseconds.exchange(0)) / 1e6, static_cast<unsigned long long>(value.foreignBegins.exchange(0)), static_cast<unsigned long long>(value.destroys.exchange(0)), static_cast<unsigned long long>(value.destroysDirect.exchange(0)), static_cast<unsigned long long>(value.submitsDeferred.exchange(0)),
        MultiEncoder::ModeName(policy().ActiveMode()), policy().Workers(), static_cast<unsigned long long>(value.fusedCommands.exchange(0)), static_cast<double>(policy().EwmaNs()) / 1e6);
    return text;
}

}
