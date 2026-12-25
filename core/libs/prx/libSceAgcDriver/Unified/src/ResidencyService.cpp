#include "prx/libSceAgcDriver/Unified/include/ResidencyService.hpp"
#include "prx/libSceAgcDriver/Unified/include/CpuCacheProfile.hpp"
#include "prx/libSceAgcDriver/Unified/include/MemoryCore.hpp"
#include "prx/libSceAgcDriver/Unified/include/Downgrades.hpp"
#include "prx/libSceAgcDriver/Unified/include/RecordLoop.hpp"
#include "prx/libSceAgcDriver/Unified/include/RouteDefaults.hpp"
#include "prx/libSceAgcDriver/Execution/include/GuestMemory.hpp"
#include "prx/libSceAgcDriver/Graphics/include/Recorder.hpp"
#include "prx/libSceAgcDriver/Graphics/include/Resources.hpp"
#include "BdaAbi.hpp"
#include <algorithm>
#include <array>
#include <bit>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <stdexcept>
#include <string>

namespace AgcDriver::Unified {

namespace {

constexpr VkAccessFlags ResidentAccess = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_UNIFORM_READ_BIT | VK_ACCESS_INDEX_READ_BIT | VK_ACCESS_VERTEX_ATTRIBUTE_READ_BIT | VK_ACCESS_INDIRECT_COMMAND_READ_BIT | VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT;
constexpr VkPipelineStageFlags ResidentStages = VK_PIPELINE_STAGE_DRAW_INDIRECT_BIT | VK_PIPELINE_STAGE_VERTEX_INPUT_BIT | VK_PIPELINE_STAGE_ALL_GRAPHICS_BIT | VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT;

VkBuffer bufferOf(std::uint64_t handle) {
    return reinterpret_cast<VkBuffer>(static_cast<std::uintptr_t>(handle));
}

bool lockFreeMapped() {
    static const bool on = std::getenv("APS5_RECODE_LOCKED_MAPPED") == nullptr;
    return on;
}

bool evictsMirrorOnBudget() {
    static const bool enabled = [] {
        const char* value = std::getenv("APS5_RECODE_MIRROR_EVICT");
        return value != nullptr && *value != '\0' && std::strcmp(value, "0") != 0;
    }();
    return enabled;
}

namespace Abi = ShaderRecompiler::BdaAbi;

constexpr unsigned UseGranuleShift = 21;
constexpr std::size_t StagingMinBytes = std::size_t{1} << 20u;
constexpr std::size_t StagingChunkBytes = std::size_t{8} << 20u;
constexpr std::size_t StagingSuballocMaxBytes = std::size_t{4} << 20u;
constexpr std::size_t StagingIdleBytes = std::size_t{64} << 20u;

}

struct ResidencyService::BindLock {
    enum class Work { Prepare, Submit };
    std::unique_lock<Loop::RecordMutexType> recorder{Loop::RecordMutex(), std::defer_lock};
    std::unique_lock<SrwMutex> residency;

    BindLock(ResidencyService& service, Work work) : residency(service.mutex) {
        if (!service.context || (work == Work::Prepare && service.batchedBinds)) return;
        if (service.context->sparseQueue != VK_NULL_HANDLE && service.context->sparseQueueMutex != nullptr) return;
        if (GuestMemory::GpuMutex().HeldByThisThread() || Loop::RecordMutex().HeldByThisThread()) return;
        if (recorder.try_lock()) return;
        residency.unlock();
        recorder.lock();
        residency.lock();
    }
};

ResidencyService& ResidencyService::Get() {
    static ResidencyService& service = *new ResidencyService();
    return service;
}

bool ResidencyService::Enabled() {
    static const bool enabled = RouteValue("APS5_RECODE_MEMORY") != nullptr && std::getenv("APS5_RECODE_NO_RESIDENCY") == nullptr;
    return enabled;
}

bool ResidencyService::MirrorAddressing() {
    static const bool enabled = Enabled();
    return enabled;
}

VkMemoryPropertyFlags ResidencyService::ShaderReadMemory(const Graphics::Context& context, VkDeviceSize bytes) {
    constexpr VkMemoryPropertyFlags host = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
    constexpr VkMemoryPropertyFlags device = host | VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT;
    static const bool hostOnly = std::getenv("APS5_RECODE_HOST_SHADER_DATA") != nullptr;
    if (hostOnly) return host;
    for (std::uint32_t i = 0; i < context.memory.memoryTypeCount; ++i) {
        const auto& type = context.memory.memoryTypes[i];
        const auto& heap = context.memory.memoryHeaps[type.heapIndex];
        if ((type.propertyFlags & device) == device && (heap.flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT) != 0 && heap.size >= bytes * 4u) return device;
    }
    return host;
}

bool ResidencyService::Attach(const Graphics::Context& graphics) {
    if (attached.load(std::memory_order_acquire)) return true;
    if (refused.load(std::memory_order_acquire) || !Enabled()) return false;
    std::lock_guard lock(mutex);
    if (attached.load(std::memory_order_relaxed)) return true;
    if (!VulkanResidency::Supported(graphics)) {
        refused.store(true, std::memory_order_release);
        std::fputs("[recode-residency] the device has no sparse residency buffers or device addresses; residency off\n", stderr);
        return false;
    }
    bindBlocked.store(false, std::memory_order_release);
    bindFailure.store(VK_SUCCESS, std::memory_order_release);
    context.emplace(graphics);
    device = std::make_unique<VulkanResidency>(*context);
    device->SetBatched(batchedBinds);
    ledger = std::make_unique<Residency>(*device, 0);
    ledger->SetKeep(keep);
    uploads = std::make_unique<ResidentUploads>(*ledger, GuestMemory::CommittedRanges, &MemoryCore::Get().Written());
    if (useStamps == nullptr) {
        const auto granules = static_cast<std::size_t>(MirrorWindow() >> UseGranuleShift);
        useStamps = std::make_unique<std::atomic<std::uint32_t>[]>(granules);
        useGranules = granules;
    }
    uploads->SetAccessible(GuestMemory::Accessible);
    uploads->SetView([](std::uint64_t address, std::size_t bytes) { return static_cast<const std::byte*>(GuestMemory::OwnStoreTarget(address, bytes)); });
    if (MirrorAddressing()) {
        constexpr auto tableBytes = Abi::MirrorTableWords * sizeof(std::uint32_t);
        mirrorTable = std::make_shared<Graphics::Buffer>(*context, tableBytes, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, ShaderReadMemory(*context, tableBytes));
        auto bytes = mirrorTable->Bytes();
        std::memset(bytes.data(), 0, bytes.size());
        const auto window = ledger->OpenWindow();
        const Abi::Header mirror{Abi::MirrorVersion, 0, sizeof(std::uint64_t), 0};
        const std::uint64_t limit = MirrorWindowEnd();
        const std::uint64_t base = window - MirrorGuestBase();
        std::memcpy(bytes.data(), &mirror, sizeof(mirror));
        std::memcpy(bytes.data() + Abi::MirrorBaseWord * sizeof(std::uint32_t), &base, sizeof(base));
        std::memcpy(bytes.data() + Abi::MirrorLimitWord * sizeof(std::uint32_t), &limit, sizeof(limit));
        std::fprintf(stderr, "[recode-residency] mirror addressing: guest 0x%llx+0x%llx at device 0x%llx\n", static_cast<unsigned long long>(MirrorGuestBase()), static_cast<unsigned long long>(MirrorWindow()), static_cast<unsigned long long>(window));
        if (window == 0u) throw std::runtime_error("the mirror window could not be created");
    }
    for (const auto& [address, size] : queued) ledger->Add(address, size);
    queued.clear();
    queued.shrink_to_fit();
    clearMappedCache();
    MemoryCore::Get().SetStagedHashes(true);
    uploads->TrackBusy(MemoryCore::Get());
    preparesOffRecordMutex.store(batchedBinds || (context->sparseQueue != VK_NULL_HANDLE && context->sparseQueueMutex != nullptr), std::memory_order_release);
    attached.store(true, std::memory_order_release);
    return true;
}

void ResidencyService::Detach() {
    BindLock lock(*this, BindLock::Work::Submit);
    if (!attached.load(std::memory_order_acquire)) return;
    if (ledger != nullptr) {
        for (const auto& span : ledger->Covering(MirrorGuestBase(), MirrorWindow())) queued.emplace_back(span.address, span.size);
    }
    clearMappedCache();
    MemoryCore::Get().SetStagedHashes(false);
    uploads.reset();
    ledger.reset();
    device.reset();
    refreshPendingLocked();
    mirrorTable.reset();
    served.clear();
    imageServed.clear();
    ++servedVersion;
    cmdCopyBufferFn = nullptr;
    activeStaging.reset();
    activeStagingOffset = 0;
    stagingPool.clear();
    {
        std::lock_guard poolLock(readBackStagingMutex);
        readBackStagingPool.clear();
    }
    if (context.has_value()) {
        auto cleanSlots = [&] {
            for (auto& slot : asyncReadBackSlots) {
                if (slot.inUse && slot.fence != VK_NULL_HANDLE && settleWaitForFencesFn != nullptr) {
                    settleWaitForFencesFn(context->device, 1, &slot.fence, VK_TRUE, UINT64_MAX);
                }
                if (slot.commands != VK_NULL_HANDLE && settleFreeCmdFn != nullptr) {
                    settleFreeCmdFn(context->device, context->settlePool, 1, &slot.commands);
                }
                if (slot.fence != VK_NULL_HANDLE && settleDestroyFenceFn != nullptr) {
                    settleDestroyFenceFn(context->device, slot.fence, nullptr);
                }
                slot.inUse = false;
                slot.fence = VK_NULL_HANDLE;
                slot.commands = VK_NULL_HANDLE;
                slot.staging.reset();
            }
        };
        if (context->settleQueueMutex != nullptr) {
            std::lock_guard queueLock(*context->settleQueueMutex);
            cleanSlots();
        } else {
            cleanSlots();
        }
    }
    if ((!settleFreeFences.empty() || !settleFreeCmds.empty()) && context.has_value()) {
        auto cleanPooled = [&] {
            if (settleDestroyFenceFn != nullptr) {
                for (const VkFence fence : settleFreeFences) {
                    if (fence != VK_NULL_HANDLE) settleDestroyFenceFn(context->device, fence, nullptr);
                }
            }
            settleFreeFences.clear();
            if (settleFreeCmdFn != nullptr && !settleFreeCmds.empty() && context->settlePool != VK_NULL_HANDLE) {
                settleFreeCmdFn(context->device, context->settlePool, static_cast<std::uint32_t>(settleFreeCmds.size()), settleFreeCmds.data());
            }
            settleFreeCmds.clear();
        };
        if (context->settleQueueMutex != nullptr) {
            std::lock_guard queueLock(*context->settleQueueMutex);
            cleanPooled();
        } else {
            cleanPooled();
        }
    }
    settleAllocateFn = nullptr;
    settleBeginFn = nullptr;
    settleCopyFn = nullptr;
    settleEndFn = nullptr;
    settleCreateFenceFn = nullptr;
    settleDestroyFenceFn = nullptr;
    settleResetFencesFn = nullptr;
    settleQueueSubmitFn = nullptr;
    settleWaitForFencesFn = nullptr;
    settleGetFenceStatusFn = nullptr;
    settleFreeCmdFn = nullptr;
    copyRegionsScratch.clear();
    takenUploadsScratch.clear();
    takenBytesScratch.Clear(0);
    context.reset();
    windowDevice.store(0, std::memory_order_release);
    detaches.fetch_add(1, std::memory_order_relaxed);
    preparesOffRecordMutex.store(false, std::memory_order_release);
    attached.store(false, std::memory_order_release);
    std::fprintf(stderr, "[recode-residency] detached from the replaced device; %zu ranges queued for the next device\n", queued.size());
}

bool ResidencyService::Attached() const {
    return attached.load(std::memory_order_acquire);
}

void ResidencyService::Add(std::uint64_t address, std::uint64_t size) {
    if (!Enabled() || size == 0) return;
    std::lock_guard lock(mutex);
    if (ledger) ledger->Add(address, size);
    else if (!refused.load(std::memory_order_relaxed)) queued.emplace_back(address, size);
}

void ResidencyService::prepareServedLocked(std::span<const DirtyRange> ranges, std::uint64_t now) {
    std::uint64_t preparedPage = ~std::uint64_t{0};
    std::uint64_t preparedEnd = 0;
    for (const auto& range : ranges) {
        if (range.address / PageBytes == preparedPage && range.address + range.size <= preparedEnd) continue;
        auto it = served.upper_bound(range.address);
        if (it == served.begin()) continue;
        --it;
        if (range.address >= it->second) continue;
        const auto bytes = std::min(range.size, it->second - range.address);
        if (!uploads->Prepare(range.address, bytes, now)) continue;
        const auto resident = ledger->Translate(range.address, std::min(PageBytes - range.address % PageBytes, it->second - range.address));
        if (!resident) continue;
        preparedPage = range.address / PageBytes;
        preparedEnd = range.address + resident->bytes;
    }
}

void ResidencyService::NoteDirty(std::span<const DirtyRange> ranges) {
    if (!Attached() || ranges.empty()) return;
    if (Downgrades::Watching()) {
        for (const auto& range : ranges) Downgrades::WatchTouch("any range queued for upload", range.address, range.size);
    }
    BindLock lock(*this, BindLock::Work::Prepare);
    if (!Attached()) return;
    const MemoryCore::OpensOwnedReads opens;
    uploads->NoteDirty(ranges);
    if (served.empty() || bindBlocked.load(std::memory_order_acquire)) {
        refreshPendingLocked();
        return;
    }
    const auto now = frame.load(std::memory_order_relaxed);
    prepareServedLocked(ranges, now);
    refreshPendingLocked();
}

void ResidencyService::NoteDirtyUnlessWrittenAfter(std::span<const DirtyRange> ranges, std::uint64_t writtenSeq) {
    if (!Attached() || ranges.empty()) return;
    if (Downgrades::Watching()) {
        for (const auto& range : ranges) Downgrades::WatchTouch("any range queued for upload", range.address, range.size);
    }
    BindLock lock(*this, BindLock::Work::Prepare);
    if (!Attached()) return;
    const MemoryCore::OpensOwnedReads opens;
    uploads->NoteDirtyUnlessWrittenAfter(ranges, writtenSeq);
    if (served.empty() || bindBlocked.load(std::memory_order_acquire)) {
        refreshPendingLocked();
        return;
    }
    const auto now = frame.load(std::memory_order_relaxed);
    prepareServedLocked(ranges, now);
    refreshPendingLocked();
}

std::optional<DeviceSpan> ResidencyService::Serve(std::uint64_t address, std::uint64_t size, std::span<const std::pair<std::uint64_t, std::uint64_t>> committed, std::uint64_t owner, std::uint64_t ownerSize) {
    if (!Attached() || size == 0) return std::nullopt;
    BindLock lock(*this, BindLock::Work::Prepare);
    if (!Attached()) return std::nullopt;
    if (bindBlocked.load(std::memory_order_acquire)) return std::nullopt;
    struct PendingSync {
        ResidencyService& service;
        ~PendingSync() { service.refreshPendingLocked(); }
    } sync{*this};
    const MemoryCore::OpensOwnedReads opens;
    const auto end = address + size;
    NoteUse(address, size);
    if (!ledger->Owns(address, size)) {
        if (ownerSize != 0 && owner <= address && end - owner <= ownerSize) {
            ledger->RemoveUnboundInside(owner, ownerSize);
            if (ledger->Add(owner, ownerSize)) ++ownerRanges;
        }
        if (!claim(address, size, ownerSize != 0 ? "owned" : "mirror")) {
            ++serveRefusals;
            noteRefusal("the ledger takes no range there", address, size);
            return std::nullopt;
        }
    }
    if (auto [at, added] = served.try_emplace(address, end); !added) at->second = std::max(at->second, end);
    if (Residency::ImageBinds::Active()) {
        if (auto [at, added] = imageServed.try_emplace(address, end); !added) at->second = std::max(at->second, end);
    }
    const auto now = frame.load(std::memory_order_relaxed);
    ledger->MarkServed(address, now);
    for (const auto& [from, to] : committed) {
        const auto first = std::max(from, address);
        const auto last = std::min(to, end);
        if (first < last && !uploads->Prepare(first, last - first, now)) {
            ++serveRefusals;
            noteRefusal("a committed part could not be made resident", first, last - first);
            return std::nullopt;
        }
    }
    if (auto whole = ledger->Translate(address, size)) return whole;
    auto base = ledger->Base(address);
    if (base) base->bytes = std::min(base->bytes, size);
    return base;
}

bool ResidencyService::ServeFaultPage(std::uint64_t page, std::uint64_t allocation, std::uint64_t allocationBytes, std::span<const std::pair<std::uint64_t, std::uint64_t>> committed) {
    if (!Attached()) return false;
    BindLock lock(*this, BindLock::Work::Prepare);
    if (!Attached()) return false;
    if (bindBlocked.load(std::memory_order_acquire)) return false;
    struct PendingSync {
        ResidencyService& service;
        ~PendingSync() { service.refreshPendingLocked(); }
    } sync{*this};
    const MemoryCore::OpensOwnedReads opens;
    const auto end = page + ChunkBytes;
    NoteUse(page, ChunkBytes);
    if (ledger->Translate(page, ChunkBytes)) {
        ++faultPagesMapped;
        return true;
    }
    if (!ledger->Owns(page, ChunkBytes)) {
        bool added = false;
        if (allocationBytes != 0 && allocation <= page && end - allocation <= allocationBytes) {
            ledger->RemoveUnboundInside(allocation, allocationBytes);
            added = ledger->Add(allocation, allocationBytes);
        }
        if (!added) added = claim(page, ChunkBytes, "page");
        if (!added) {
            ++faultPagesRefused;
            return false;
        }
    }
    const auto now = frame.load(std::memory_order_relaxed);
    for (const auto& [from, to] : committed) {
        const auto first = std::max(from, page);
        const auto last = std::min(to, end);
        if (first < last && !uploads->Prepare(first, last - first, now)) {
            ++faultPagesRefused;
            return false;
        }
    }
    if (served.try_emplace(page, end).second) ledger->MarkServed(page, now);
    ++faultPagesServed;
    return true;
}

void ResidencyService::MapImports(std::uint64_t serial, std::shared_ptr<const std::vector<Abi::Range>> ranges) {
    if (!Attached() || ranges == nullptr) return;
    std::vector<SpaceCommit> commits;
    commits.reserve(ranges->size());
    for (const auto& range : *ranges) {
        if (range.end > range.begin) commits.push_back({range.begin, range.end - range.begin, GuestMemory::CommittedRanges(range.begin, static_cast<std::size_t>(range.end - range.begin))});
    }
    BindLock lock(*this, BindLock::Work::Prepare);
    if (!Attached()) return;
    if (bindBlocked.load(std::memory_order_acquire)) return;
    const auto now = frame.load(std::memory_order_relaxed);
    if (std::find(importStamps.begin(), importStamps.end(), std::pair(serial, now)) == importStamps.end()) {
        importStamps[importStampNext++ % importStamps.size()] = {serial, now};
        for (const auto& commit : commits) NoteUse(commit.address, commit.size);
    }
    if (serial == importSerial) return;
    serveSpaces(commits);
    importSerial = serial;
    ++importMaps;
}

std::vector<std::uint64_t> ResidencyService::UnmappedPages(std::uint64_t address, std::uint64_t size) const {
    std::vector<std::uint64_t> missing;
    if (!Attached() || size == 0) return missing;
    std::shared_lock lock(mutex);
    if (ledger == nullptr) return missing;
    for (auto page = address & ~(ChunkBytes - 1); page < address + size; page += ChunkBytes) {
        if (bindBlocked.load(std::memory_order_acquire) || !ledger->Translate(page, ChunkBytes)) missing.push_back(page);
    }
    return missing;
}

void ResidencyService::clearMappedCache() const {
    for (auto& slot : mappedChunkCache) slot.store(0, std::memory_order_relaxed);
}

std::vector<std::uint64_t> ResidencyService::UnmappedPagesIn(std::span<const std::pair<std::uint64_t, std::uint64_t>> ranges) const {
    std::vector<std::uint64_t> missing;
    if (!Attached() || ranges.empty()) return missing;
    const auto unbinds = Residency::Unbinds();
    const auto detachGen = detaches.load(std::memory_order_acquire);
    if (unbinds == mappedCacheUnbinds.load(std::memory_order_acquire) && detachGen == mappedCacheDetaches.load(std::memory_order_acquire)) {
        bool allHit = true;
        for (const auto& [address, size] : ranges) {
            if (address == 0 || size == 0) continue;
            for (auto page = address & ~(ChunkBytes - 1); page < address + size; page += ChunkBytes) {
                const auto slot = (page / ChunkBytes) & (mappedChunkCache.size() - 1u);
                if (mappedChunkCache[slot].load(std::memory_order_acquire) != (page | 1u)) {
                    allHit = false;
                    break;
                }
            }
            if (!allHit) break;
        }
        if (allHit && !bindBlocked.load(std::memory_order_acquire)) return missing;
    }
    std::lock_guard lock(mutex);
    if (ledger == nullptr) return missing;
    const auto curUnbinds = Residency::Unbinds();
    const auto curDetaches = detaches.load(std::memory_order_acquire);
    if (curUnbinds != mappedCacheUnbinds.load(std::memory_order_relaxed) || curDetaches != mappedCacheDetaches.load(std::memory_order_relaxed)) {
        clearMappedCache();
        mappedCacheUnbinds.store(curUnbinds, std::memory_order_release);
        mappedCacheDetaches.store(curDetaches, std::memory_order_release);
    }
    for (const auto& [address, size] : ranges) {
        if (address == 0 || size == 0) continue;
        for (auto page = address & ~(ChunkBytes - 1); page < address + size; page += ChunkBytes) {
            const auto slot = (page / ChunkBytes) & (mappedChunkCache.size() - 1u);
            if (bindBlocked.load(std::memory_order_acquire)) {
                if (std::ranges::find(missing, page) == missing.end()) missing.push_back(page);
                continue;
            }
            if (mappedChunkCache[slot].load(std::memory_order_relaxed) == (page | 1u)) continue;
            if (ledger->Translate(page, ChunkBytes)) {
                mappedChunkCache[slot].store(page | 1u, std::memory_order_release);
            } else if (std::ranges::find(missing, page) == missing.end()) {
                missing.push_back(page);
            }
        }
    }
    return missing;
}

std::shared_ptr<Graphics::Buffer> ResidencyService::MirrorTable() const {
    if (!Attached()) return nullptr;
    std::shared_lock lock(mutex);
    if (bindBlocked.load(std::memory_order_acquire)) return nullptr;
    return mirrorTable;
}

std::unique_ptr<Graphics::Buffer> ResidencyService::acquireReadBackStaging(std::size_t total) {
    static const bool poolEnabled = std::getenv("APS5_RECODE_NO_READBACK_POOL") == nullptr;
    std::unique_ptr<Graphics::Buffer> staging;
    if (poolEnabled) {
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
        const auto allocBytes = poolEnabled ? std::bit_ceil(std::max<std::size_t>(total, std::size_t{65536})) : total;
        staging = std::make_unique<Graphics::Buffer>(*context, allocBytes, VK_BUFFER_USAGE_TRANSFER_DST_BIT);
    }
    return staging;
}

void ResidencyService::releaseReadBackStaging(std::unique_ptr<Graphics::Buffer> buffer) {
    static const bool poolEnabled = std::getenv("APS5_RECODE_NO_READBACK_POOL") == nullptr;
    if (poolEnabled && buffer != nullptr && buffer->Size() <= (std::size_t{16} << 20u) && attached.load(std::memory_order_acquire)) {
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
    if (bindBlocked.load(std::memory_order_acquire)) return std::nullopt;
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
    lock.unlock();
    auto staging = acquireReadBackStaging(total);
    const auto& c = *context;
    std::uint32_t slotIndex = MaxAsyncReadBacks;
    bool ok = false;
    {
        std::shared_lock gate(GuestMemory::SubmitGate());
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
                Graphics::RecordMemoryBarrier(c, slot.commands, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, ResidentAccess, VK_ACCESS_TRANSFER_READ_BIT);
                recordReadBackCopies(slot.commands, settleCopyFn, pieces, staging->Handle());
                Graphics::RecordMemoryBarrier(c, slot.commands, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT, VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_HOST_READ_BIT);
                ok = settleEndFn(slot.commands) == VK_SUCCESS;
            }
            if (ok) {
                VkSubmitInfo submit{VK_STRUCTURE_TYPE_SUBMIT_INFO};
                submit.commandBufferCount = 1;
                submit.pCommandBuffers = &slot.commands;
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
    if (bindBlocked.load(std::memory_order_acquire)) return pieces;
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
    static const bool stagingLocked = std::getenv("APS5_RECODE_READBACK_STAGING_LOCKED") != nullptr;
    if (!stagingLocked && ReadsOffGpuMutex()) {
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
    if (ReadsOffGpuMutex()) {
        lock.unlock();
        const bool read = readOnSettleQueue(pieces, staging.Handle());
        lock.lock();
        if (!read) {
            ++readBackFailures;
            return {};
        }
        ++settleReadBacks;
    } else {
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
    {
        std::lock_guard lock(mutex);
        if (bindBlocked.load(std::memory_order_acquire)) return std::nullopt;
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
    }
    if (pieces.empty()) return InlineReadBack{};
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
    std::shared_lock gate(GuestMemory::SubmitGate());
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
        Graphics::RecordMemoryBarrier(c, commands, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, ResidentAccess, VK_ACCESS_TRANSFER_READ_BIT);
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
        submitted = settleQueueSubmitFn(c.settleQueue, 1, &submit, fence) == VK_SUCCESS;
        done = submitted;
    }
    if (submitted) {
        queueLock.unlock();
        gate.unlock();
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

bool ResidencyService::Prepare(std::uint64_t address, std::uint64_t size) {
    if (!Attached()) return false;
    BindLock lock(*this, BindLock::Work::Prepare);
    if (!Attached()) return false;
    if (bindBlocked.load(std::memory_order_acquire)) return false;
    const MemoryCore::OpensOwnedReads opens;
    const bool ready = uploads->Prepare(address, size, frame.load(std::memory_order_relaxed));
    refreshPendingLocked();
    return ready;
}

void ResidencyService::NoteUse(std::uint64_t address, std::uint64_t size) const {
    const auto start = MirrorGuestBase();
    if (useGranules == 0u || size == 0u || address < start) return;
    const auto now = static_cast<std::uint32_t>(frame.load(std::memory_order_relaxed));
    const auto last = std::min<std::uint64_t>((address + size - 1u - start) >> UseGranuleShift, useGranules - 1u);
    for (auto granule = (address - start) >> UseGranuleShift; granule <= last; ++granule) {
        if (useStamps[granule].load(std::memory_order_relaxed) != now) useStamps[granule].store(now, std::memory_order_relaxed);
    }
}

std::vector<GuestSpan> ResidencyService::UseSpans(std::uint64_t idleFrames, bool never) const {
    std::vector<GuestSpan> spans;
    const auto start = MirrorGuestBase();
    const auto now = frame.load(std::memory_order_relaxed);
    const auto bytes = std::uint64_t{1} << UseGranuleShift;
    for (std::size_t granule = 0; granule < useGranules; ++granule) {
        const std::uint64_t stamp = useStamps[granule].load(std::memory_order_relaxed);
        if (never ? stamp != 0u : stamp == 0u || stamp + idleFrames >= now) continue;
        const auto address = start + (static_cast<std::uint64_t>(granule) << UseGranuleShift);
        if (!spans.empty() && spans.back().address + spans.back().size == address) spans.back().size += bytes;
        else spans.push_back({address, bytes});
    }
    return spans;
}

std::uint64_t ResidencyService::ReleaseIdle(std::uint64_t idleFrames, std::vector<GuestSpan> excluded, const std::function<bool(std::uint64_t, std::uint64_t)>& keeps) {
    if (!Attached() || idleFrames == 0u || useGranules == 0u) return 0;
    const auto start = MirrorGuestBase();
    const auto bytes = std::uint64_t{1} << UseGranuleShift;
    std::sort(excluded.begin(), excluded.end(), [](const GuestSpan& left, const GuestSpan& right) { return left.address < right.address; });
    std::vector<GuestSpan> merged;
    for (const auto& span : excluded) {
        if (!merged.empty() && span.address <= merged.back().address + merged.back().size) merged.back().size = std::max(merged.back().size, span.address + span.size - merged.back().address);
        else merged.push_back(span);
    }
    const auto now = frame.load(std::memory_order_relaxed);
    std::vector<std::pair<std::size_t, std::uint32_t>> found;
    for (std::size_t granule = 0; granule < useGranules; ++granule) {
        const auto stamp = useStamps[granule].load(std::memory_order_relaxed);
        if (stamp == 0u || stamp + idleFrames >= now) continue;
        if (!keeps(start + (static_cast<std::uint64_t>(granule) << UseGranuleShift), bytes)) found.emplace_back(granule, stamp);
    }
    if (found.empty()) return 0;
    BindLock lock(*this, BindLock::Work::Submit);
    if (!Attached()) return 0;
    if (bindBlocked.load(std::memory_order_acquire)) return 0;
    std::vector<GuestSpan> idle;
    for (auto [granule, stamp] : found) {
        if (!useStamps[granule].compare_exchange_strong(stamp, 0u, std::memory_order_relaxed)) continue;
        const auto address = start + (static_cast<std::uint64_t>(granule) << UseGranuleShift);
        if (!idle.empty() && idle.back().address + idle.back().size == address) idle.back().size += bytes;
        else idle.push_back({address, bytes});
    }
    if (idle.empty()) return 0;
    const auto released = uploads->Release(idle, merged);
    if (released.empty()) {
        refreshPendingLocked();
        return 0;
    }
    std::uint64_t total = 0;
    for (const auto& span : released) total += span.size;
    ++idleReleases;
    idleReleasedBytes += total;
    refreshPendingLocked();
    return total;
}

std::optional<DeviceSpan> ResidencyService::Translate(std::uint64_t address, std::uint64_t size) const {
    if (!Attached()) return std::nullopt;
    NoteUse(address, size);
    std::shared_lock lock(mutex);
    if (ledger == nullptr || bindBlocked.load(std::memory_order_acquire)) return std::nullopt;
    return ledger->Translate(address, size);
}

std::uint64_t ResidencyService::TranslateMapped(std::uint64_t address, std::uint64_t size) const {
    const auto [device, length] = MappedPrefix(address, size);
    return length == size ? device : 0u;
}

std::pair<std::uint64_t, std::uint64_t> ResidencyService::MappedPrefix(std::uint64_t address, std::uint64_t size) const {
    if (!Attached() || size == 0) return {0u, 0u};
    const auto windowStart = MirrorGuestBase();
    if (address < windowStart || address + size > MirrorWindowEnd()) return {0u, 0u};
    if (lockFreeMapped() && !bindBlocked.load(std::memory_order_acquire)) {
        const auto unbinds = Residency::Unbinds();
        const auto detachGen = detaches.load(std::memory_order_acquire);
        const auto device = windowDevice.load(std::memory_order_acquire);
        if (device != 0u && unbinds == mappedCacheUnbinds.load(std::memory_order_acquire) && detachGen == mappedCacheDetaches.load(std::memory_order_acquire)) {
            bool allHit = true;
            for (auto page = address & ~(ChunkBytes - 1); page < address + size; page += ChunkBytes) {
                const auto slot = (page / ChunkBytes) & (mappedChunkCache.size() - 1u);
                if (mappedChunkCache[slot].load(std::memory_order_acquire) != (page | 1u)) {
                    allHit = false;
                    break;
                }
            }
            if (allHit && Residency::Unbinds() == unbinds && !bindBlocked.load(std::memory_order_acquire)) {
                NoteUse(address, size);
                return {device + (address - windowStart), size};
            }
        }
    }
    std::lock_guard lock(mutex);
    if (bindBlocked.load(std::memory_order_acquire)) return {0u, 0u};
    NoteUse(address, size);
    const auto held = ledger->HeldPrefix(address, size);
    if (held == 0u) return {0u, 0u};
    const auto mirror = ledger->MirrorAddress(address);
    if (lockFreeMapped() && held == size && mirror != 0u) {
        const auto curUnbinds = Residency::Unbinds();
        const auto curDetaches = detaches.load(std::memory_order_acquire);
        if (curUnbinds != mappedCacheUnbinds.load(std::memory_order_relaxed) || curDetaches != mappedCacheDetaches.load(std::memory_order_relaxed)) {
            clearMappedCache();
            mappedCacheUnbinds.store(curUnbinds, std::memory_order_release);
            mappedCacheDetaches.store(curDetaches, std::memory_order_release);
        }
        windowDevice.store(mirror - (address - windowStart), std::memory_order_release);
        for (auto page = address & ~(ChunkBytes - 1); page < address + size; page += ChunkBytes) {
            const auto slot = (page / ChunkBytes) & (mappedChunkCache.size() - 1u);
            if (mappedChunkCache[slot].load(std::memory_order_relaxed) == (page | 1u)) continue;
            if (ledger->Translate(page, ChunkBytes)) mappedChunkCache[slot].store(page | 1u, std::memory_order_release);
        }
    }
    return {mirror, held};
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

void ResidencyService::refreshPendingLocked() {
    if (device && device->Blocked()) {
        bindBlocked.store(true, std::memory_order_release);
        if (const auto failure = device->Failure(); failure != VK_SUCCESS) bindFailure.store(failure, std::memory_order_release);
    }
    pendingWork.store((uploads != nullptr && uploads->Pending()) || (device != nullptr && device->Queued()), std::memory_order_release);
}

bool ResidencyService::Pending() const {
    return attached.load(std::memory_order_acquire) && pendingWork.load(std::memory_order_acquire);
}

bool ResidencyService::PendingOverlaps(const std::function<bool(std::uint64_t, std::uint64_t)>& overlaps) const {
    if (!Pending()) return false;
    std::shared_lock lock(mutex);
    if (device != nullptr && device->Queued()) return true;
    return uploads != nullptr && uploads->PendingOverlaps(overlaps);
}

bool ResidencyService::PendingOverlapsRanges(std::span<const std::pair<std::uint64_t, std::uint64_t>> ranges, const std::function<bool(std::uint64_t, std::uint64_t)>& extra, std::uint64_t* probes) const {
    if (!Pending()) return false;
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
    const auto now = frame.load(std::memory_order_relaxed);
    if (touchedFrame != now) {
        ledger->TouchAll(served, now, servedVersion);
        touchedFrame = now;
    }
    uploads->TakeFlat(takenUploadsScratch, takenBytesScratch);
    struct InvalidateFailedRecord {
        const std::vector<FlatUpload>& items;
        int exceptions = std::uncaught_exceptions();
        ~InvalidateFailedRecord() {
            if (std::uncaught_exceptions() <= exceptions) return;
            for (const auto& item : items) MemoryCore::Get().ForgetBusy(item.guest, item.dataSize);
        }
    } invalidateFailedRecord{takenUploadsScratch};
    const auto& taken = takenUploadsScratch;
    const auto* takenData = takenBytesScratch.Data();
    refreshPendingLocked();
    if (taken.empty()) return 0;
    std::vector<GuestSpan> spans;
    spans.reserve(taken.size());
    for (const auto& upload : taken) spans.push_back({upload.guest, upload.dataSize});
    auto invalidate = [ranges = std::move(spans)] {
        for (const auto& range : ranges) MemoryCore::Get().ForgetBusy(range.address, range.size);
    };
    if (context->recorder != nullptr && context->recorder->RecordingInto(commands)) context->recorder->OnDiscard(std::move(invalidate));
    else invalidate();
    std::size_t uploadBytes = 0;
    for (const auto& upload : taken) uploadBytes += upload.dataSize;
    if (Downgrades::Watching()) {
        for (const auto& upload : taken) {
            Downgrades::WatchTouch("an upload recorded into the mirror", upload.guest, upload.dataSize);
            Downgrades::WatchWords("that upload", upload.guest, std::span<const std::byte>(takenData + upload.dataOffset, upload.dataSize));
        }
    }
    Graphics::RecordMemoryBarrier(*context, commands, ResidentStages, VK_PIPELINE_STAGE_TRANSFER_BIT, ResidentAccess, VK_ACCESS_TRANSFER_WRITE_BIT);
    if (cmdCopyBufferFn == nullptr) cmdCopyBufferFn = context->Function<PFN_vkCmdCopyBuffer>("vkCmdCopyBuffer");
    for (std::size_t chunkStart = 0; chunkStart < taken.size();) {
        std::size_t chunkEnd = chunkStart;
        std::size_t chunkBytes = 0;
        while (chunkEnd < taken.size()) {
            const auto nextSize = taken[chunkEnd].dataSize;
            if (chunkEnd > chunkStart && chunkBytes + nextSize > StagingChunkBytes) break;
            chunkBytes += nextSize;
            ++chunkEnd;
            if (chunkBytes >= StagingChunkBytes) break;
        }
        std::shared_ptr<Graphics::Buffer> staging;
        std::size_t baseOffset = 0;
        const bool suballoc = chunkBytes <= StagingSuballocMaxBytes;
        if (suballoc) {
            const std::size_t alignedOffset = (activeStagingOffset + 255u) & ~std::size_t{255u};
            if (activeStaging == nullptr || alignedOffset + chunkBytes > activeStaging->Bytes().size()) {
                activeStaging = this->staging(StagingChunkBytes);
                activeStagingOffset = 0;
                baseOffset = 0;
            } else {
                baseOffset = alignedOffset;
            }
            activeStagingOffset = baseOffset + chunkBytes;
            staging = activeStaging;
        } else {
            staging = this->staging(chunkBytes);
        }
        auto bytes = staging->Bytes();
        std::size_t at = baseOffset;
        for (std::size_t idx = chunkStart; idx < chunkEnd; ++idx) {
            const auto& upload = taken[idx];
            if (upload.dataSize != 0u) CpuCacheProfile::CopyNonTemporal(bytes.data() + at, takenData + upload.dataOffset, upload.dataSize);
            at += upload.dataSize;
        }
        at = baseOffset;
        copyRegionsScratch.clear();
        std::uint64_t batchHandle = 0;
        for (std::size_t idx = chunkStart; idx < chunkEnd; ++idx) {
            const auto& upload = taken[idx];
            if (!copyRegionsScratch.empty() && upload.handle != batchHandle) {
                cmdCopyBufferFn(commands, staging->Handle(), bufferOf(batchHandle), static_cast<std::uint32_t>(copyRegionsScratch.size()), copyRegionsScratch.data());
                copyRegionsScratch.clear();
            }
            batchHandle = upload.handle;
            copyRegionsScratch.push_back(VkBufferCopy{at, upload.offset, upload.dataSize});
            at += upload.dataSize;
        }
        if (!copyRegionsScratch.empty()) {
            cmdCopyBufferFn(commands, staging->Handle(), bufferOf(batchHandle), static_cast<std::uint32_t>(copyRegionsScratch.size()), copyRegionsScratch.data());
            copyRegionsScratch.clear();
        }
        if (!suballoc || kept.empty() || kept.back() != staging) kept.push_back(std::move(staging));
        chunkStart = chunkEnd;
    }
    Graphics::RecordMemoryBarrier(*context, commands, VK_PIPELINE_STAGE_TRANSFER_BIT, ResidentStages, VK_ACCESS_TRANSFER_WRITE_BIT, ResidentAccess);
    if (context->recorder != nullptr && context->recorder->RecordingInto(commands)) context->recorder->MarkCovered(ResidentAccess);
    recordedUploads += taken.size();
    recordedBytes += uploadBytes;
    return taken.size();
}

void ResidencyService::AdvanceFrame() {
    const auto now = frame.fetch_add(1, std::memory_order_relaxed) + 1;
    if (!Attached()) return;
    BindLock lock(*this, BindLock::Work::Submit);
    if (!Attached()) return;
    if (bindBlocked.load(std::memory_order_acquire)) return;
    ledger->SetBudget(device->BudgetBytes());
    if (!MirrorAddressing() || evictsMirrorOnBudget()) uploads->Evict(now);
    else uploads->PromoteDeferred();
    refreshPendingLocked();
}

std::optional<DeviceSpan> ResidencyService::MirrorSpan(std::uint64_t address, std::uint64_t size) {
    if (!Attached() || size == 0) return std::nullopt;
    if (auto span = Translate(address, size)) return span;
    const auto committed = GuestMemory::CommittedRanges(address, static_cast<std::size_t>(size));
    if (!Serve(address, size, committed)) return std::nullopt;
    return Translate(address, size);
}

bool ResidencyService::claim(std::uint64_t address, std::uint64_t size, const char* user) {
    if (ledger->Owns(address, size) || !ledger->Covering(address, size).empty()) return true;
    ledger->RemoveUnboundInside(address, size);
    if (ledger->Add(address, size)) return true;
    static const char* const chosen = std::getenv("APS5_RECODE_COVER");
    static const std::string covered = chosen != nullptr ? chosen : "all";
    if (covered != "all" && covered.find(user) == std::string::npos) return false;
    std::vector<GuestSpan> gaps;
    if (!ledger->Cover(address, size, &gaps)) return false;
    if (++coveredSpans <= 16) {
        std::string line = "[recode-residency] span covered across ranges (" + std::string(user) + "): ";
        char text[64];
        std::snprintf(text, sizeof(text), "0x%llx+0x%llx; gaps", static_cast<unsigned long long>(address), static_cast<unsigned long long>(size));
        line += text;
        for (const auto& gap : gaps) {
            std::snprintf(text, sizeof(text), " 0x%llx+0x%llx", static_cast<unsigned long long>(gap.address), static_cast<unsigned long long>(gap.size));
            line += text;
        }
        std::fprintf(stderr, "%s\n", line.c_str());
    }
    return true;
}

void ResidencyService::noteRefusal(const char* why, std::uint64_t address, std::uint64_t size) {
    if (refusalLines >= 8) return;
    ++refusalLines;
    std::fprintf(stderr, "[recode-residency] serve refused, %s: 0x%llx+0x%llx\n", why, static_cast<unsigned long long>(address), static_cast<unsigned long long>(size));
}

void ResidencyService::serveSpaces(std::span<const SpaceCommit> commits) {
    const auto now = frame.load(std::memory_order_relaxed);
    for (const auto& commit : commits) {
        const auto size = commit.size;
        if (!claim(commit.address, size, "space")) {
            ++spacesRefused;
            noteRefusal("the ledger takes no range for a space there", commit.address, size);
            continue;
        }
        bool served = true;
        for (const auto& [from, to] : commit.committed) {
            if (to <= from || uploads->Prepare(from, to - from, now)) continue;
            served = false;
            noteRefusal("a committed part of a space could not be made resident", from, to - from);
        }
        if (served) {
            ++spacesServed;
            spaceBytes += size;
        } else {
            ++spacesRefused;
        }
    }
    refreshPendingLocked();
}

void ResidencyService::SetKeep(Residency::Keep next) {
    std::lock_guard lock(mutex);
    keep = next;
    if (ledger) ledger->SetKeep(next);
}

std::uint64_t ResidencyService::Removals() const {
    return (detaches.load(std::memory_order_relaxed) << 40u) + Residency::Unbinds();
}

std::uint64_t ResidencyService::ReadBackBytes() const {
    std::shared_lock lock(mutex);
    return readBackBytes;
}

std::uint64_t ResidencyService::BoundBytes() const {
    if (!Attached()) return 0;
    std::shared_lock lock(mutex);
    return ledger != nullptr ? ledger->Counts().boundBytes : 0u;
}

std::uint64_t ResidencyService::IdleBytes(std::uint64_t since) const {
    if (!Attached()) return 0;
    std::shared_lock lock(mutex);
    return ledger != nullptr ? ledger->IdleBytes(since) : 0u;
}

std::uint64_t ResidencyService::ReleaseUnderImages(std::vector<GuestSpan> quiet, std::vector<GuestSpan> excluded) {
    if (!Attached() || quiet.empty()) return 0;
    const auto hull = [](GuestSpan span) {
        const auto first = span.address & ~(ChunkBytes - 1);
        return GuestSpan{first, ((span.address + span.size + ChunkBytes - 1) & ~(ChunkBytes - 1)) - first};
    };
    const auto merge = [](std::vector<GuestSpan>& spans) {
        std::sort(spans.begin(), spans.end(), [](const GuestSpan& left, const GuestSpan& right) { return left.address < right.address; });
        std::vector<GuestSpan> merged;
        for (const auto& span : spans) {
            if (!merged.empty() && span.address <= merged.back().address + merged.back().size) merged.back().size = std::max(merged.back().size, span.address + span.size - merged.back().address);
            else merged.push_back(span);
        }
        spans = std::move(merged);
    };
    const auto within = [](const std::vector<GuestSpan>& merged, std::uint64_t address, std::uint64_t end) {
        const auto after = std::upper_bound(merged.begin(), merged.end(), address, [](std::uint64_t value, const GuestSpan& span) { return value < span.address; });
        return after != merged.begin() && end - std::prev(after)->address <= std::prev(after)->size;
    };
    merge(quiet);
    std::vector<GuestSpan> hulls;
    hulls.reserve(quiet.size());
    for (const auto& span : quiet) hulls.push_back(hull(span));
    merge(hulls);
    BindLock lock(*this, BindLock::Work::Submit);
    if (!Attached()) return 0;
    if (bindBlocked.load(std::memory_order_acquire)) return 0;
    const auto forImages = [&](std::uint64_t address, std::uint64_t end) {
        const auto found = imageServed.find(address);
        return found != imageServed.end() && end <= found->second;
    };
    for (const auto& [address, end] : served) {
        if (!forImages(address, end)) excluded.push_back({address, end - address});
    }
    merge(excluded);
    const auto released = uploads->Release(quiet, excluded);
    if (released.empty()) {
        refreshPendingLocked();
        return 0;
    }
    if (std::erase_if(served, [&](const auto& entry) { return forImages(entry.first, entry.second) && within(hulls, entry.first, entry.second); }) != 0u) ++servedVersion;
    std::erase_if(imageServed, [&](const auto& entry) { return !served.contains(entry.first); });
    std::uint64_t bytes = 0;
    for (const auto& span : released) bytes += span.size;
    ++imageReleases;
    imageReleasedBytes += bytes;
    refreshPendingLocked();
    return bytes;
}

std::uint64_t ResidencyService::BoundWithin(std::vector<GuestSpan> spans) const {
    if (!Attached() || spans.empty()) return 0;
    std::sort(spans.begin(), spans.end(), [](const GuestSpan& left, const GuestSpan& right) { return left.address < right.address; });
    std::vector<GuestSpan> merged;
    for (const auto& span : spans) {
        if (!merged.empty() && span.address <= merged.back().address + merged.back().size) merged.back().size = std::max(merged.back().size, span.address + span.size - merged.back().address);
        else merged.push_back(span);
    }
    std::lock_guard lock(mutex);
    return ledger->BoundWithin(merged);
}

std::string ResidencyService::Line() const {
    if (!Attached()) return {};
    std::lock_guard lock(mutex);
    const auto ledgerCounts = ledger->Counts();
    const auto uploadCounts = uploads->Counts();
    std::uint64_t stagingHeld = 0;
    for (const auto& buffer : stagingPool) stagingHeld += buffer->Bytes().size();
    char line[768];
    std::snprintf(line, sizeof(line), "[recode-residency] ranges %llu, pools %llu, bound %llu MiB of %llu MiB budget, chunks bound %llu, evicted %llu, refused %llu; uploads dirty %llu (%llu MiB) full %llu (%llu MiB) not resident %llu MiB; recorded %llu (%llu MiB); staging %llu created, %llu reused, %llu held (%llu MiB); served %llu, serves refused %llu, allocation ranges %llu, spans covered across ranges %llu (%llu gap ranges), ranges removed %llu\n",
        static_cast<unsigned long long>(ledgerCounts.ranges), static_cast<unsigned long long>(ledgerCounts.pools), static_cast<unsigned long long>(ledgerCounts.boundBytes >> 20), static_cast<unsigned long long>(ledgerCounts.budget >> 20),
        static_cast<unsigned long long>(ledgerCounts.bound), static_cast<unsigned long long>(ledgerCounts.evicted), static_cast<unsigned long long>(ledgerCounts.refused),
        static_cast<unsigned long long>(uploadCounts.dirtyUploads), static_cast<unsigned long long>(uploadCounts.dirtyBytes >> 20), static_cast<unsigned long long>(uploadCounts.fullUploads), static_cast<unsigned long long>(uploadCounts.fullBytes >> 20), static_cast<unsigned long long>(uploadCounts.skippedBytes >> 20),
        static_cast<unsigned long long>(recordedUploads), static_cast<unsigned long long>(recordedBytes >> 20), static_cast<unsigned long long>(stagingCreated), static_cast<unsigned long long>(stagingReused), static_cast<unsigned long long>(stagingPool.size()), static_cast<unsigned long long>(stagingHeld >> 20), static_cast<unsigned long long>(served.size()), static_cast<unsigned long long>(serveRefusals), static_cast<unsigned long long>(ownerRanges), static_cast<unsigned long long>(coveredSpans), static_cast<unsigned long long>(ledgerCounts.gapRanges), static_cast<unsigned long long>(ledgerCounts.removals));
    if (!mirrorTable) return line;
    char table[512];
    std::snprintf(table, sizeof(table), "[recode-mirror] window 0x%llx bytes, import spaces %llu; fault pages served %llu, already bound %llu, refused %llu; read backs %llu (%llu KiB), not resident %llu KiB\n", static_cast<unsigned long long>(MirrorWindow()),
        static_cast<unsigned long long>(importMaps), static_cast<unsigned long long>(faultPagesServed), static_cast<unsigned long long>(faultPagesMapped), static_cast<unsigned long long>(faultPagesRefused), static_cast<unsigned long long>(readBacks), static_cast<unsigned long long>(readBackBytes >> 10), static_cast<unsigned long long>(readBackMissedBytes >> 10));
    std::string spaces;
    const auto binds = device->TakeCounts();
    if (binds.calls != 0 || binds.queued != 0) {
        char text[224];
        std::snprintf(text, sizeof(text), "[recode-binds] %s: %llu vkQueueBindSparse calls (%llu waited on a fence), %llu chunks, %llu queued, %.1f ms in the calls\n", batchedBinds ? "batched" : "one call per bind", static_cast<unsigned long long>(binds.calls), static_cast<unsigned long long>(binds.syncCalls), static_cast<unsigned long long>(binds.chunks), static_cast<unsigned long long>(binds.queued), static_cast<double>(binds.nanoseconds) / 1e6);
        spaces += text;
    }
    if (settleReadBacks != 0 || readBackFailures != 0) {
        char text[160];
        std::snprintf(text, sizeof(text), "[recode-readback] %llu read-backs on the settle queue, %llu failed\n", static_cast<unsigned long long>(settleReadBacks), static_cast<unsigned long long>(readBackFailures));
        spaces += text;
    }
    {
        char text[192];
        std::snprintf(text, sizeof(text), "[recode-mirror-spaces] served %llu, refused %llu, %llu MiB\n", static_cast<unsigned long long>(spacesServed), static_cast<unsigned long long>(spacesRefused), static_cast<unsigned long long>(spaceBytes >> 20));
        spaces += text;
    }
    if (ledger != nullptr) {
        const auto use = ledger->Pools();
        char text[320];
        std::snprintf(text, sizeof(text), "[recode-mirror-pools] image pools %llu with %llu MiB free (by quarter filled %llu %llu %llu %llu), other pools %llu with %llu MiB free (%llu %llu %llu %llu)\n", static_cast<unsigned long long>(use.pools[1]), static_cast<unsigned long long>(use.freeChunks[1] * ChunkBytes >> 20), static_cast<unsigned long long>(use.byFill[1][0]), static_cast<unsigned long long>(use.byFill[1][1]), static_cast<unsigned long long>(use.byFill[1][2]), static_cast<unsigned long long>(use.byFill[1][3]), static_cast<unsigned long long>(use.pools[0]), static_cast<unsigned long long>(use.freeChunks[0] * ChunkBytes >> 20), static_cast<unsigned long long>(use.byFill[0][0]), static_cast<unsigned long long>(use.byFill[0][1]), static_cast<unsigned long long>(use.byFill[0][2]), static_cast<unsigned long long>(use.byFill[0][3]));
        spaces += text;
    }
    if (idleReleases != 0) {
        char text[160];
        std::snprintf(text, sizeof(text), "[recode-mirror-idle] %llu MiB released in pieces not used for the idle span, %llu sweeps\n", static_cast<unsigned long long>(idleReleasedBytes >> 20), static_cast<unsigned long long>(idleReleases));
        spaces += text;
    }
    if (imageReleases != 0) {
        char text[160];
        std::snprintf(text, sizeof(text), "[recode-mirror-release] %llu MiB released under decoded image records in %llu sweeps\n", static_cast<unsigned long long>(imageReleasedBytes >> 20), static_cast<unsigned long long>(imageReleases));
        spaces += text;
    }
    return std::string(line) + table + spaces;
}

}
