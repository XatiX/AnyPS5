#include "prx/libSceAgcDriver/Unified/include/ImagePool.hpp"
#include "prx/libSceAgcDriver/Execution/include/Driver/Queues/WorkerAffinity.hpp"
#include "prx/libSceAgcDriver/Execution/include/GuestMemory.hpp"
#include "prx/libSceAgcDriver/Graphics/include/BufferPool.hpp"
#include "prx/libSceAgcDriver/Graphics/include/MemoryAccounting.hpp"
#include "prx/libSceAgcDriver/Graphics/include/ShaderResources.hpp"
#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <cstdlib>
#include <cstdio>
#include <deque>
#include <map>
#include <string>
#include <thread>
#include <tuple>
#include <unordered_map>

namespace AgcDriver::Unified::Images {

namespace {

std::atomic<std::uint64_t> pendingSurfaceRelief{0};

}

std::uint64_t TakePressureReliefBytes() {
    if (pendingSurfaceRelief.load(std::memory_order_relaxed) == 0u) return 0u;
    return pendingSurfaceRelief.exchange(0u, std::memory_order_acq_rel);
}

ImagePool::ImagePool(const Graphics::Context& context) : device(context.device), allocateMemory(context.Function<PFN_vkAllocateMemory>("vkAllocateMemory")), freeMemory(context.Function<PFN_vkFreeMemory>("vkFreeMemory")) {
    if (Graphics::MemoryAccounting::Enabled()) accountingContext = std::make_shared<const Graphics::Context>(context);
    if (std::getenv("APS5_RECODE_POOL_NO_BUFFER_RECLAIM") == nullptr) buffers = context.bufferPool;
    if (buffers != nullptr && std::getenv("APS5_RECODE_POOL_NO_PRESSURE_RELIEF") == nullptr) budgetContext = std::make_shared<const Graphics::Context>(context);
    if (const char* value = std::getenv("APS5_RECODE_POOL_BLOCK_MB"); value != nullptr) {
        const auto megabytes = std::strtoull(value, nullptr, 10);
        if (megabytes >= 16u && megabytes <= 256u) blockBytes = static_cast<VkDeviceSize>(megabytes) << 20u;
    }
    if (const char* value = std::getenv("APS5_RECODE_POOL_SPARE_BLOCKS"); value != nullptr) spareLimit = std::min<std::uint64_t>(std::strtoull(value, nullptr, 10), 64u);
    if (const char* value = std::getenv("APS5_RECODE_POOL_DEDICATED_SPARE_MB"); value != nullptr) {
        const auto megabytes = std::min<std::uint64_t>(std::strtoull(value, nullptr, 10), 1024u);
        dedicatedSpareLimit = static_cast<VkDeviceSize>(megabytes) << 20u;
    }
}

ImagePool::~ImagePool() {
    std::lock_guard lock(mutex);
    for (auto& block : blocks) {
        if (block != nullptr && block->memory != VK_NULL_HANDLE) freeMemory(device, block->memory, nullptr);
    }
    for (const auto& spare : spareDedicated) {
        if (spare.memory != VK_NULL_HANDLE) freeMemory(device, spare.memory, nullptr);
    }
}

bool ImagePool::take(Block& block, VkDeviceSize size, VkDeviceSize alignment, VkDeviceSize& offset) {
    VkDeviceSize largest = 0;
    for (auto at = block.free.begin(); at != block.free.end(); ++at) {
        const auto begin = at->first;
        const auto end = begin + at->second;
        const auto aligned = (begin + alignment - 1u) / alignment * alignment;
        largest = std::max(largest, at->second);
        if (aligned + size > end) continue;
        block.free.erase(at);
        if (aligned > begin) block.free.emplace(begin, aligned - begin);
        if (aligned + size < end) block.free.emplace(aligned + size, end - aligned - size);
        block.used += size;
        offset = aligned;
        return true;
    }
    block.largestFree = largest;
    return false;
}

void ImagePool::giveBack(Block& block, VkDeviceSize offset, VkDeviceSize size) {
    block.used -= size;
    auto [at, inserted] = block.free.emplace(offset, size);
    if (!inserted) return;
    if (const auto next = std::next(at); next != block.free.end() && at->first + at->second == next->first) {
        at->second += next->second;
        block.free.erase(next);
    }
    if (at != block.free.begin()) {
        const auto previous = std::prev(at);
        if (previous->first + previous->second == at->first) {
            previous->second += at->second;
            block.free.erase(at);
            at = previous;
        }
    }
    block.largestFree = std::max(block.largestFree, at->second);
}

void ImagePool::account(VkDeviceMemory memory, const VkMemoryAllocateInfo& allocation, const char* category) {
    if (accountingContext == nullptr) return;
    Graphics::MemoryAccounting::Record(device, memory, allocation, accountingContext->memory, category);
}

bool ImagePool::reclaimIdle(VkDeviceSize bytes) {
    if (buffers == nullptr) return false;
    const auto reclaimed = buffers->ReclaimIdleDevice(std::max<VkDeviceSize>(bytes, VkDeviceSize{256} << 20u), std::chrono::steady_clock::now());
    if (reclaimed == 0u) return false;
    counts.bufferBytesReclaimed += reclaimed;
    return true;
}

void ImagePool::reportMemory() {
    if (accountingContext == nullptr || accountingContext->memoryProperties2 == nullptr) return;
    VkPhysicalDeviceMemoryBudgetPropertiesEXT reported{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MEMORY_BUDGET_PROPERTIES_EXT};
    VkPhysicalDeviceMemoryProperties2 properties{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MEMORY_PROPERTIES_2};
    properties.pNext = &reported;
    accountingContext->memoryProperties2(accountingContext->physical, &properties);
    Graphics::MemoryAccounting::Report(*accountingContext, reported, Graphics::StorageTextureBudgetSnapshot{});
    std::map<std::tuple<std::uint32_t, std::string, VkDeviceSize>, std::pair<std::uint64_t, VkDeviceSize>> sizes;
    for (const auto& allocation : Graphics::MemoryAccounting::Read(accountingContext->device).allocations) {
        auto& entry = sizes[{allocation.heap, allocation.category, allocation.bytes}];
        entry.first++;
        entry.second += allocation.retained;
    }
    for (const auto& [key, entry] : sizes) {
        const auto total = std::get<2>(key) * entry.first;
        if (total < (VkDeviceSize{32} << 20u) || std::get<1>(key).starts_with("recode ") || std::get<1>(key).starts_with("guest memory")) continue;
        std::fprintf(stderr, "[gpu-memory] heap=%u category=\"%s\" %llu allocations of %llu KiB, %llu MiB, retained %llu MiB\n", std::get<0>(key), std::get<1>(key).c_str(), static_cast<unsigned long long>(entry.first), static_cast<unsigned long long>(std::get<2>(key) >> 10u), static_cast<unsigned long long>(total >> 20u), static_cast<unsigned long long>(entry.second >> 20u));
    }
}

void ImagePool::relieve(std::uint32_t memoryType) {
    if (budgetContext == nullptr || budgetContext->memoryProperties2 == nullptr || memoryType >= budgetContext->memory.memoryTypeCount) return;
    const auto now = std::chrono::steady_clock::now();
    {
        std::lock_guard lock(mutex);
        if (now - lastRelief < std::chrono::seconds(2)) return;
        lastRelief = now;
    }
    VkPhysicalDeviceMemoryBudgetPropertiesEXT reported{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MEMORY_BUDGET_PROPERTIES_EXT};
    VkPhysicalDeviceMemoryProperties2 properties{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MEMORY_PROPERTIES_2};
    properties.pNext = &reported;
    budgetContext->memoryProperties2(budgetContext->physical, &properties);
    const auto heap = budgetContext->memory.memoryTypes[memoryType].heapIndex;
    const auto budget = reported.heapBudget[heap];
    const auto usage = reported.heapUsage[heap];
    if (budget == 0u || usage < budget / 100u * 92u) return;
    const auto target = budget / 100u * 85u;
    const auto needed = usage > target ? usage - target : VkDeviceSize{0};
    std::uint64_t releasedBytes = 0;
    {
        std::lock_guard lock(mutex);
        releasedBytes = releaseSpares();
    }
    const auto reclaimed = buffers != nullptr ? buffers->ReclaimIdleDevice(needed, now) : VkDeviceSize{0};
    const auto freed = releasedBytes + reclaimed;
    if (needed > freed) pendingSurfaceRelief.store(needed - freed, std::memory_order_release);
    std::lock_guard lock(mutex);
    counts.pressureReliefs++;
    counts.bufferBytesReclaimed += reclaimed;
}

VkResult ImagePool::Allocate(const VkMemoryRequirements& requirements, std::uint32_t memoryType, PooledMemory& out, VkDeviceSize pooledLimit) {
    out = {};
    reportMemory();
    relieve(memoryType);
    const auto alignment = std::max<VkDeviceSize>(requirements.alignment, 1u);
    if (requirements.size > std::min(pooledLimit, blockBytes)) {
        {
            std::lock_guard lock(mutex);
            for (std::size_t index = spareDedicated.size(); index-- > 0;) {
                const auto& spare = spareDedicated[index];
                if (spare.memoryType != memoryType || spare.size != requirements.size) continue;
                out = {spare.memory, 0u, spare.size, 0u, true, memoryType};
                spareDedicated.erase(spareDedicated.begin() + static_cast<std::ptrdiff_t>(index));
                if (counts.spareDedicated != 0u) counts.spareDedicated--;
                counts.spareDedicatedBytes -= out.size;
                counts.dedicated++;
                counts.dedicatedBytes += out.size;
                counts.dedicatedReused++;
                return VK_SUCCESS;
            }
        }
        VkMemoryAllocateInfo allocation{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
        allocation.allocationSize = requirements.size;
        allocation.memoryTypeIndex = memoryType;
        auto result = allocateMemory(device, &allocation, nullptr, &out.memory);
        if (result == VK_ERROR_OUT_OF_DEVICE_MEMORY) {
            std::unique_lock lock(mutex);
            const auto releasedBytes = releaseSpares(true);
            const bool reclaimed = reclaimIdle(requirements.size);
            lock.unlock();
            if (releasedBytes != 0u || reclaimed) result = allocateMemory(device, &allocation, nullptr, &out.memory);
        }
        if (result != VK_SUCCESS) return result;
        account(out.memory, allocation, "recode dedicated image");
        out.size = requirements.size;
        out.dedicated = true;
        out.memoryType = memoryType;
        std::lock_guard lock(mutex);
        counts.dedicated++;
        counts.dedicatedBytes += requirements.size;
        counts.dedicatedAllocated++;
        return VK_SUCCESS;
    }
    std::lock_guard lock(mutex);
    static const bool firstFit = std::getenv("APS5_RECODE_POOL_FIRST_FIT") != nullptr;
    thread_local std::vector<std::size_t> candidates;
    candidates.clear();
    for (std::size_t index = 0; index < blocks.size(); ++index) {
        const auto& block = blocks[index];
        if (block == nullptr || block->memoryType != memoryType || block->largestFree < requirements.size) continue;
        candidates.push_back(index);
    }
    if (!firstFit) std::ranges::stable_sort(candidates, [&](std::size_t left, std::size_t right) { return blocks[left]->used > blocks[right]->used; });
    for (const auto index : candidates) {
        auto& block = blocks[index];
        VkDeviceSize offset = 0;
        const bool wasSpare = block->used == 0u;
        if (!take(*block, requirements.size, alignment, offset)) continue;
        if (wasSpare && counts.spareBlocks != 0u) counts.spareBlocks--;
        out = {block->memory, offset, requirements.size, static_cast<std::uint32_t>(index), false};
        counts.pooled++;
        counts.pooledBytes += requirements.size;
        return VK_SUCCESS;
    }
    auto block = std::make_unique<Block>();
    VkMemoryAllocateInfo allocation{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    allocation.allocationSize = blockBytes;
    allocation.memoryTypeIndex = memoryType;
    auto result = allocateMemory(device, &allocation, nullptr, &block->memory);
    if (result == VK_ERROR_OUT_OF_DEVICE_MEMORY) {
        const auto releasedBytes = releaseSpares(true);
        if (releasedBytes != 0u || reclaimIdle(blockBytes)) result = allocateMemory(device, &allocation, nullptr, &block->memory);
    }
    if (result != VK_SUCCESS) return result;
    account(block->memory, allocation, "recode image pool block");
    block->memoryType = memoryType;
    block->largestFree = blockBytes;
    block->free.emplace(0u, blockBytes);
    VkDeviceSize offset = 0;
    static_cast<void>(take(*block, requirements.size, alignment, offset));
    auto slot = std::find(blocks.begin(), blocks.end(), nullptr);
    if (slot == blocks.end()) slot = blocks.insert(blocks.end(), nullptr);
    out = {block->memory, offset, requirements.size, static_cast<std::uint32_t>(slot - blocks.begin()), false};
    *slot = std::move(block);
    counts.blocks++;
    counts.blockBytes += blockBytes;
    counts.blocksAllocated++;
    counts.pooled++;
    counts.pooledBytes += requirements.size;
    return VK_SUCCESS;
}

namespace {

struct DeferredFrees {
    std::mutex mutex;
    std::condition_variable queued;
    std::deque<std::tuple<VkDevice, VkDeviceMemory, PFN_vkFreeMemory>> pending;
    std::atomic<std::uint64_t> freed{0};
    bool started = false;
};

DeferredFrees& deferredFrees() {
    static auto& shared = *new DeferredFrees();
    return shared;
}

bool freesInline() {
    static const bool inlineFrees = std::getenv("APS5_RECODE_IMAGE_FREES_INLINE") != nullptr;
    return inlineFrees;
}

void runDeferredFrees() {
    AgcDriver::DriverDetail::NameDriverThread("rc image frees");
    auto& shared = deferredFrees();
    for (;;) {
        std::tuple<VkDevice, VkDeviceMemory, PFN_vkFreeMemory> next;
        {
            std::unique_lock lock(shared.mutex);
            shared.queued.wait(lock, [&] { return !shared.pending.empty(); });
            next = shared.pending.front();
            shared.pending.pop_front();
        }
        const auto& [device, memory, free] = next;
        static const bool unserialized = std::getenv("APS5_RECODE_IMAGE_FREES_UNSERIALIZED") != nullptr;
        static const bool underGpuMutex = std::getenv("APS5_RECODE_FREES_UNDER_GPU_MUTEX") != nullptr;
        if (unserialized) {
            free(device, memory, nullptr);
        } else if (underGpuMutex) {
            std::lock_guard gpu(GuestMemory::GpuMutex());
            free(device, memory, nullptr);
        } else {
            std::unique_lock gate(GuestMemory::SubmitGate());
            free(device, memory, nullptr);
        }
        shared.freed.fetch_add(1, std::memory_order_relaxed);
    }
}

void releaseMemory(VkDevice device, VkDeviceMemory memory, PFN_vkFreeMemory free, bool synchronous = false) {
    if (Graphics::MemoryAccounting::Enabled()) {
        Graphics::MemoryAccounting::Free(free, device, memory, nullptr);
        return;
    }
    if (synchronous || freesInline()) {
        free(device, memory, nullptr);
        return;
    }
    auto& shared = deferredFrees();
    {
        std::lock_guard lock(shared.mutex);
        shared.pending.emplace_back(device, memory, free);
        if (!shared.started) {
            shared.started = true;
            std::thread(runDeferredFrees).detach();
        }
    }
    shared.queued.notify_one();
}

}

VkDeviceSize ImagePool::releaseSpares(bool synchronous) {
    VkDeviceSize releasedBytes = 0;
    std::uint64_t releasedCount = 0;
    for (auto& block : blocks) {
        if (block == nullptr || block->used != 0u) continue;
        releaseMemory(device, block->memory, freeMemory, synchronous);
        block.reset();
        counts.blocks--;
        counts.blockBytes -= blockBytes;
        releasedBytes += blockBytes;
        ++releasedCount;
    }
    counts.spareBlocks = 0;
    for (const auto& spare : spareDedicated) {
        releaseMemory(device, spare.memory, freeMemory, synchronous);
        releasedBytes += spare.size;
        ++releasedCount;
    }
    spareDedicated.clear();
    counts.spareDedicated = 0;
    counts.spareDedicatedBytes = 0;
    counts.sparesReleased += releasedCount;
    return releasedBytes;
}

std::uint64_t ImagePool::ReleaseSpares() {
    std::unique_lock lock(mutex, std::try_to_lock);
    if (!lock.owns_lock()) return 0u;
    return releaseSpares();
}

void ImagePool::Free(const PooledMemory& allocation) {
    if (allocation.memory == VK_NULL_HANDLE) return;
    if (allocation.dedicated) {
        std::vector<VkDeviceMemory> evicted;
        bool kept = false;
        {
            std::lock_guard lock(mutex);
            if (counts.dedicated != 0u) counts.dedicated--;
            counts.dedicatedBytes -= allocation.size;
            if (dedicatedSpareLimit != 0u && allocation.size <= dedicatedSpareLimit) {
                while (!spareDedicated.empty() && counts.spareDedicatedBytes + allocation.size > dedicatedSpareLimit) {
                    const auto oldest = spareDedicated.front();
                    spareDedicated.erase(spareDedicated.begin());
                    if (counts.spareDedicated != 0u) counts.spareDedicated--;
                    counts.spareDedicatedBytes -= oldest.size;
                    evicted.push_back(oldest.memory);
                }
                spareDedicated.push_back({allocation.memory, allocation.memoryType, allocation.size});
                counts.spareDedicated++;
                counts.spareDedicatedBytes += allocation.size;
                kept = true;
            }
        }
        for (const auto memory : evicted) releaseMemory(device, memory, freeMemory);
        if (!kept) releaseMemory(device, allocation.memory, freeMemory);
        return;
    }
    std::lock_guard lock(mutex);
    if (allocation.block >= blocks.size() || blocks[allocation.block] == nullptr || blocks[allocation.block]->memory != allocation.memory) return;
    auto& block = blocks[allocation.block];
    giveBack(*block, allocation.offset, allocation.size);
    counts.pooled--;
    counts.pooledBytes -= allocation.size;
    if (block->used != 0u) return;
    if (counts.spareBlocks < spareLimit) {
        counts.spareBlocks++;
        return;
    }
    releaseMemory(device, block->memory, freeMemory);
    block.reset();
    counts.blocks--;
    counts.blockBytes -= blockBytes;
}

PoolCounts ImagePool::Counts() const {
    std::lock_guard lock(mutex);
    return counts;
}

namespace {

struct PoolRegistry {
    std::mutex mutex;
    std::unordered_map<VkDevice, std::weak_ptr<ImagePool>> pools;
};

PoolRegistry& poolRegistry() {
    static auto* registry = new PoolRegistry;
    return *registry;
}

}

PoolCounts TotalPoolCounts() {
    auto& registry = poolRegistry();
    std::vector<std::shared_ptr<ImagePool>> live;
    {
        std::lock_guard lock(registry.mutex);
        for (const auto& [device, held] : registry.pools) {
            if (auto pool = held.lock()) live.push_back(std::move(pool));
        }
    }
    PoolCounts total;
    for (const auto& pool : live) {
        const auto counts = pool->Counts();
        total.blocks += counts.blocks;
        total.blockBytes += counts.blockBytes;
        total.pooled += counts.pooled;
        total.pooledBytes += counts.pooledBytes;
        total.dedicated += counts.dedicated;
        total.dedicatedBytes += counts.dedicatedBytes;
        total.spareBlocks += counts.spareBlocks;
        total.spareDedicated += counts.spareDedicated;
        total.spareDedicatedBytes += counts.spareDedicatedBytes;
        total.blocksAllocated += counts.blocksAllocated;
        total.dedicatedAllocated += counts.dedicatedAllocated;
        total.dedicatedReused += counts.dedicatedReused;
        total.sparesReleased += counts.sparesReleased;
        total.bufferBytesReclaimed += counts.bufferBytesReclaimed;
        total.pressureReliefs += counts.pressureReliefs;
    }
    return total;
}

std::shared_ptr<ImagePool> PoolFor(const Graphics::Context& context) {
    auto& registry = poolRegistry();
    auto& poolsMutex = registry.mutex;
    auto& pools = registry.pools;
    std::lock_guard lock(poolsMutex);
    auto& held = pools[context.device];
    if (auto pool = held.lock()) return pool;
    std::erase_if(pools, [](const auto& entry) { return entry.second.expired(); });
    auto pool = std::make_shared<ImagePool>(context);
    pools[context.device] = pool;
    return pool;
}

bool PoolsImages() {
    static const bool pooled = std::getenv("APS5_RECODE_NO_IMAGE_POOL") == nullptr;
    return pooled;
}

std::uint64_t ReleaseAllSpares() {
    auto& registry = poolRegistry();
    std::vector<std::shared_ptr<ImagePool>> live;
    {
        std::unique_lock lock(registry.mutex, std::try_to_lock);
        if (!lock.owns_lock()) return 0u;
        for (const auto& [device, held] : registry.pools) {
            if (auto pool = held.lock()) live.push_back(std::move(pool));
        }
    }
    std::uint64_t freed = 0;
    for (const auto& pool : live) freed += pool->ReleaseSpares();
    return freed;
}

}
