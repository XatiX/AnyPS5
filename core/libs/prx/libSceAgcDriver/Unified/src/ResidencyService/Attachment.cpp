#include "prx/libSceAgcDriver/Unified/src/ResidencyService/Shared.hpp"

namespace AgcDriver::Unified {

ResidencyService& ResidencyService::Get() {
    static ResidencyService& service = *new ResidencyService();
    return service;
}

bool ResidencyService::Enabled() {
    return RouteOn();
}

bool ResidencyService::MirrorAddressing() {
    static const bool enabled = Enabled();
    return enabled;
}

VkMemoryPropertyFlags ResidencyService::ShaderReadMemory(const Graphics::Context& context, VkDeviceSize bytes) {
    constexpr VkMemoryPropertyFlags host = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
    constexpr VkMemoryPropertyFlags device = host | VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT;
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
    ledger->SetOnSegment([this](std::uint64_t base, std::uint64_t bytes, const DeviceBuffer& buffer) { publishSegment(base, bytes, buffer); });
    uploads = std::make_unique<ResidentUploads>(*ledger, GuestMemory::CommittedRanges, &MemoryCore::Get().Written());
    uploads->SetAccessible(ResidentUploads::GuestAccessible);
    uploads->SetRooms([this] { return openRoom(); });
    uploads->SetView([](std::uint64_t address, std::size_t bytes) { return static_cast<const std::byte*>(GuestMemory::OwnStoreTarget(address, bytes)); });
    if (MirrorAddressing()) {
        constexpr auto tableBytes = Abi::MirrorTableWords * sizeof(std::uint32_t);
        mirrorTable = std::make_shared<Graphics::Buffer>(*context, tableBytes, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, ShaderReadMemory(*context, tableBytes));
        auto bytes = mirrorTable->Bytes();
        std::memset(bytes.data(), 0, bytes.size());
        const auto window = ledger->OpenWindow();
        const Abi::Header mirror{Abi::MirrorVersion, Abi::MirrorSegmentSlots, sizeof(std::uint64_t), 0};
        const std::uint64_t limit = MirrorWindowEnd();
        const std::uint64_t base = window - MirrorGuestBase();
        std::memcpy(bytes.data(), &mirror, sizeof(mirror));
        std::memcpy(bytes.data() + Abi::MirrorBaseWord * sizeof(std::uint32_t), &base, sizeof(base));
        std::memcpy(bytes.data() + Abi::MirrorLimitWord * sizeof(std::uint32_t), &limit, sizeof(limit));
        std::fprintf(stderr, "[recode-residency] mirror addressing: guest 0x%llx+0x%llx at device 0x%llx\n", static_cast<unsigned long long>(MirrorGuestBase()), static_cast<unsigned long long>(MirrorWindow()), static_cast<unsigned long long>(window));
        if (window == 0u) throw std::runtime_error("the mirror window could not be created");
    }
    const auto coverageEnd = std::max(MirrorWindowEnd(), MirrorCoverageEnd());
    const auto coverageBytes = coverageEnd > MirrorGuestBase() ? coverageEnd - MirrorGuestBase() : MirrorWindow();
    const auto granules = static_cast<std::size_t>(coverageBytes >> UseGranuleShift);
    if (useStamps == nullptr || useGranules != granules) {
        useStamps = std::make_unique<std::atomic<std::uint32_t>[]>(granules);
        useGranules = granules;
    }
    for (const auto& [address, size] : queued) ledger->Add(address, size);
    queued.clear();
    queued.shrink_to_fit();
    mappedPages.Open(MirrorGuestBase(), coverageBytes);
    MemoryCore::Get().SetStagedHashes(true);
    uploads->TrackBusy(MemoryCore::Get());
    uploads->TrackPending(pendingFilter);
    uploads->TrackMapped(mappedPages);
    preparesOffRecordMutex.store(batchedBinds || (context->sparseQueue != VK_NULL_HANDLE && context->sparseQueueMutex != nullptr), std::memory_order_release);
    attached.store(true, std::memory_order_release);
    return true;
}

void ResidencyService::Detach() {
    {
        BindLock lock(*this, BindLock::Work::Submit);
        if (!attached.load(std::memory_order_acquire)) return;
        detaching.store(true, std::memory_order_release);
        attached.store(false, std::memory_order_release);
    }
    {
        std::unique_lock drainLock(readBackDrainMutex);
        readBackDrainCv.wait(drainLock, [&] { return activeReadBacks.load(std::memory_order_acquire) == 0u; });
    }
    BindLock lock(*this, BindLock::Work::Submit);
    if (ledger != nullptr) {
        for (const auto& span : ledger->Covering(MirrorGuestBase(), MirrorWindow())) queued.emplace_back(span.address, span.size);
    }
    mappedPages.Clear();
    MemoryCore::Get().SetStagedHashes(false);
    uploads.reset();
    ledger.reset();
    device.reset();
    refreshPendingLocked();
    mirrorTable.reset();
    served.clear();
    imageServed.clear();
    cmdCopyBufferFn = nullptr;
    activeStaging.reset();
    activeStagingOffset = 0;
    stagingPool.clear();
    takenRoomsScratch.clear();
    {
        std::lock_guard roomLock(rooms.mutex);
        rooms.buffers.clear();
        rooms.next = 0;
        rooms.unusable = false;
    }
    scatter.reset();
    scatterMade = false;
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
    takenMasksScratch.clear();
    takenMaskBytesScratch.Clear(0);
    context.reset();
    windowHandle.store(0, std::memory_order_release);
    windowDevice.store(0, std::memory_order_release);
    for (auto& device : segmentDevices) device.store(0, std::memory_order_release);
    for (auto& handle : segmentHandles) handle.store(0, std::memory_order_relaxed);
    for (auto& offset : segmentOffsets) offset.store(0, std::memory_order_relaxed);
    detaches.fetch_add(1, std::memory_order_relaxed);
    preparesOffRecordMutex.store(false, std::memory_order_release);
    detaching.store(false, std::memory_order_release);
    std::fprintf(stderr, "[recode-residency] detached from the replaced device; %zu ranges queued for the next device\n", queued.size());
}

bool ResidencyService::Attached() const {
    return attached.load(std::memory_order_acquire);
}

void ResidencyService::publishSegment(std::uint64_t base, std::uint64_t bytes, const DeviceBuffer& buffer) {
    if (bytes < MirrorSegmentBytes || buffer.address == 0u) return;
    const auto end = base + bytes;
    const auto first = (base + MirrorSegmentBytes - 1u) & ~(MirrorSegmentBytes - 1u);
    for (auto at = first; at + MirrorSegmentBytes <= end; at += MirrorSegmentBytes) {
        const auto slot = static_cast<std::size_t>(at >> MirrorSegmentBits);
        if (slot >= Abi::MirrorSegmentSlots) break;
        const auto offset = at - base;
        const auto slotDevice = buffer.address + offset;
        segmentHandles[slot].store(buffer.handle, std::memory_order_relaxed);
        segmentOffsets[slot].store(offset, std::memory_order_relaxed);
        segmentDevices[slot].store(slotDevice, std::memory_order_release);
        if (mirrorTable != nullptr) {
            auto tableBytes = mirrorTable->Bytes();
            const auto byteOffset = (Abi::MirrorSegmentsWord + slot * 2u) * sizeof(std::uint32_t);
            if (byteOffset + sizeof(slotDevice) <= tableBytes.size()) {
                std::atomic_ref<std::uint64_t>(*reinterpret_cast<std::uint64_t*>(tableBytes.data() + byteOffset)).store(slotDevice, std::memory_order_release);
            }
        }
    }
}

}
