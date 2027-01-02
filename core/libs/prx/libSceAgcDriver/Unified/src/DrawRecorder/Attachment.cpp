#include "prx/libSceAgcDriver/Unified/src/DrawRecorder/Recorder.hpp"
#include "prx/libSceAgcDriver/Unified/include/GdsMemory.hpp"
#include "prx/libSceAgcDriver/Unified/include/MirrorHost.hpp"

namespace AgcDriver::Unified::Record {

namespace {

constexpr std::uint64_t RingZeroBytes = 65536u;
constexpr std::uint64_t PackArenaBytes = 64ull << 20u;

inline void DrawRecorder::Detach(const Context& context) {
    const VkDevice replaced = context.device;
    std::array<std::unique_lock<SrwMutex>, AheadMutexShards> aheadLocks;
    for (std::size_t shard = 0; shard < AheadMutexShards; ++shard) aheadLocks[shard] = std::unique_lock(aheadMutexes[shard].mutex);
    detaching.store(true, std::memory_order_release);
    struct ClearDetaching {
        std::atomic<bool>& flag;
        ~ClearDetaching() { flag.store(false, std::memory_order_release); }
    } clearDetaching{detaching};
    if (attachedDevice.load(std::memory_order_acquire) == replaced) {
        attachedDevice.store(VK_NULL_HANDLE, std::memory_order_release);
        attachedOwner.store(nullptr, std::memory_order_release);
    }
    RecordAhead::Detachments().fetch_add(1u, std::memory_order_acq_rel);
    {
        auto& builds = drawPipelineBuilds();
        std::unique_lock buildLock(builds.mutex);
        builds.queue.clear();
        builds.pending.clear();
        builds.built.clear();
        builds.unsavedNanoseconds = 0;
        builds.drain.wait(buildLock, [&] { return builds.activeWorkers == 0u; });
    }
    {
        std::unique_lock jobs(pipelineMutex);
        ++framesWaiting;
        jobsReady.notify_all();
        pipelinesDone.wait(jobs, [&] { return pipelineJobs.empty() && buildingPipelines.empty(); });
        --framesWaiting;
    }
    helperMerges.Drop();
    std::lock_guard lock(mutex);
    if (device != replaced && device != VK_NULL_HANDLE) return;
    if (CommandEncoder::Enabled()) CommandEncoder::Drain();
    const bool destroyHandles = device == replaced && device != VK_NULL_HANDLE;
    const auto destroyLayout = destroyHandles ? context.Function<PFN_vkDestroyDescriptorSetLayout>("vkDestroyDescriptorSetLayout") : nullptr;
    const auto destroyPool = destroyHandles ? context.Function<PFN_vkDestroyDescriptorPool>("vkDestroyDescriptorPool") : nullptr;
    device = VK_NULL_HANDLE;
    allocateDescriptorSetsFn = nullptr;
    updateDescriptorSetsFn = nullptr;
    cachedSets.clear();
    cachedSetSerial = 0;
    cmdPushConstantsFn = nullptr;
    cmdCopyBufferFn = nullptr;
    cmdBindDescriptorSetsFn = nullptr;
    cmdPushDescriptorSetFn = nullptr;
    cmdDispatchFn = nullptr;
    cmdDispatchIndirectFn = nullptr;
    attachedDevice.store(VK_NULL_HANDLE, std::memory_order_release);
    attachedOwner.store(nullptr, std::memory_order_release);
    ring.reset();
    workgroupMemory.reset();
    ringAddress = 0;
    prepatchedArguments.clear();
    prepatchedSerial = 0;
    cachedMirrorTable.reset();
    cachedMirrorDetaches = ~std::uint64_t{0};
    space.reset();
    faults.clear();
    spareFaults.clear();
    knownWrites.clear();
    registeredWrites.ranges.clear();
    writtenRecords.clear();
    stageStorageImages.clear();
    forgetSampled();
    storageMemos.clear();
    storageFastPtrs.fill(nullptr);
    depthPrimaryGeneration = ~std::uint64_t{0};
    depthPrimaryAddresses.clear();
    groupReads.reset();
    argumentReads.reset();
    gpuWatchBuffer.reset();
    hangArguments.reset();
    {
        std::lock_guard layoutLock(layoutMutex);
        if (destroyLayout != nullptr) {
            for (const auto& [key, handle] : layouts) {
                if (handle != VK_NULL_HANDLE) destroyLayout(replaced, handle, nullptr);
            }
            if (emptyLayout != VK_NULL_HANDLE) destroyLayout(replaced, emptyLayout, nullptr);
            if (workgroupLayout != VK_NULL_HANDLE) destroyLayout(replaced, workgroupLayout, nullptr);
        }
        layouts.clear();
        for (auto& entry : layoutFastCache) {
            entry.key.clear();
            entry.layout = VK_NULL_HANDLE;
            entry.valid = false;
        }
        emptyLayout = VK_NULL_HANDLE;
        workgroupLayout = VK_NULL_HANDLE;
    }
    if (destroyPool != nullptr) {
        for (const auto& [pool, serial] : pools) {
            if (pool != VK_NULL_HANDLE) destroyPool(replaced, pool, nullptr);
        }
        for (const auto pool : spare) {
            if (pool != VK_NULL_HANDLE) destroyPool(replaced, pool, nullptr);
        }
        for (const auto pool : staticPools) {
            if (pool != VK_NULL_HANDLE) destroyPool(replaced, pool, nullptr);
        }
        for (const auto pool : tableMapStaticPools) {
            if (pool != VK_NULL_HANDLE) destroyPool(replaced, pool, nullptr);
        }
        for (const auto& [pool, serial] : retiredTableMapPools) {
            if (pool != VK_NULL_HANDLE) destroyPool(replaced, pool, nullptr);
        }
        for (const auto pool : spareTableMapPools) {
            if (pool != VK_NULL_HANDLE) destroyPool(replaced, pool, nullptr);
        }
    }
    pools.clear();
    spare.clear();
    staticPools.clear();
    tableMapStaticPools.clear();
    retiredTableMapPools.clear();
    spareTableMapPools.clear();
    cachedStaticSets.clear();
    cachedTableMapSets.clear();
    staticSetsAllocated = 0;
    tableMapStaticSets = 0;
    tableMapPoolEpoch = 0;
    tableMapStaticEpoch = 1;
    mapRetireEpoch = 0;
    maps.clear();
    retiredMaps.clear();
    Tables::Uploads::Get().Detach();
    DrawPacks::Arena::Get().Detach();
    packArena = 0;
    for (auto& held : main.packUses) held.id = 0;
    mapUploadScratch.clear();
    keptMirrorTable.reset();
    keptTableMap = nullptr;
    lastMapId = 0;
    lastMapHandle = VK_NULL_HANDLE;
    lastMapEntry = nullptr;
    mapUseClock = 0;
    mapBytes = 0;
    copiedKnownCache.fill({});
    readableRangeCache.fill({});
    mappedKnownCache.fill({});
    ownedKnownCache.fill({});
    mirrorSpanCache.fill({});
    storesThroughAddrCache.fill({});
    hasBdaPagetableCache.fill({});
    unattributedBdaCache.fill({});
    staticSetCache.clear();
    staticSetVictim.clear();
    tableImages.clear();
    recordTables.clear();
    tableFamilies.clear();
    tableImagesSweepAt = TableImagesExpiredSweepMin;
    lastTableLineage = 0;
    lastTableEntry = nullptr;
    colorPromoteCreations = ~std::uint64_t{0};
    colorPromoteMetaGen = ~std::uint64_t{0};
    colorPromoteCount = 0;
    depthPrimaryGeneration = ~std::uint64_t{0};
    surfaceDetiler.reset();
    depthsInAttachmentLayout.clear();
    colorsInAttachmentLayout.clear();
    if (auto* table = Resolve::Surfaces(); table != nullptr) table->ClearStorageShapes();
    pendingGhosts.clear();
    pendingGhostBytes = 0;
    pendingGhostCount.store(0u, std::memory_order_release);
    metadataClears.reset();
    htileClears.reset();
    {
        std::lock_guard jobs(pipelineMutex);
        computePipelines.clear();
        failedPipelines.clear();
        for (auto& entry : computePipelineFastCache) {
            entry.key.clear();
            entry.pipeline.reset();
        }
    }
    landing.clear();
    landingSerials.clear();
    pendingDiffs.clear();
    recordTargetMemo = {};
    lastNotedPassGen = 0;
    lastNotedDepthRecord = nullptr;
    lastNotedDepthAspects = 0;
    crossPassTargets = {};
    restartTables.clear();
    restartTableBytes = 0;
    crossPassTargetNext = 0;
    wordsRingCache = {};
    dropBase();
    for (auto& set : computeSetups) {
        for (auto& place : set) place = {};
    }
    computeSetupNext = {};
    for (auto& set : chainPrepCache) set = {};
    chainPrepNext = {};
    batchPipelines = {};
    keptOwners = {};
    keptMirrorTableSerial = 0;
    keptMirrorTableHandle = VK_NULL_HANDLE;
    compute.chain = nullptr;
    compute.chainScope = {};
    clearChainRanges(compute);
    main.chains.assign(DrawChain::MaxHeld, Chain{});
    main.chainShapes = {};
    main.chainOpenMask = {};
    main.chainsUsed = 0;
    clearChainShapeIndex(main);
    main.chain = main.chains.data();
    ghostAttention.Clear();
    main.chainNext = 0;
    main.chainScope = {};
    clearChainRanges(main);
    tapePass.Close();
    ++recordEpoch;
    flushRunNotes(RecordPlans::Flush::Frame);
    RecordPlans::BumpTapeEpoch();
    tapeRun = {};
    planned = {};
    RecordPlans::Shared().Clear();
    std::fprintf(stderr, "[recode-record] detached from the replaced device; the next recorded work attaches to the new one\n");
}

inline bool DrawRecorder::attach(const Context& context, std::string& reason) {
    if (device == context.device && ring != nullptr) return true;
    if (device != VK_NULL_HANDLE) {
        reason = "a second device";
        return false;
    }
    if (!ResidencyService::Get().Attach(context)) {
        reason = "residency service did not attach";
        return false;
    }
    device = context.device;
    allocateDescriptorSetsFn = context.Function<PFN_vkAllocateDescriptorSets>("vkAllocateDescriptorSets");
    updateDescriptorSetsFn = context.Resolved(&Graphics::DeviceFunctions::updateDescriptorSets, "vkUpdateDescriptorSets");
    cmdPushConstantsFn = context.Function<PFN_vkCmdPushConstants>("vkCmdPushConstants");
    cmdCopyBufferFn = context.Function<PFN_vkCmdCopyBuffer>("vkCmdCopyBuffer");
    cmdBindDescriptorSetsFn = context.Resolved(&Graphics::DeviceFunctions::cmdBindDescriptorSets, "vkCmdBindDescriptorSets");
    cmdPushDescriptorSetFn = context.functions != nullptr && context.functions->cmdPushDescriptorSet != nullptr ? context.functions->cmdPushDescriptorSet : context.Function<PFN_vkCmdPushDescriptorSetKHR>("vkCmdPushDescriptorSetKHR");
    cmdDispatchFn = context.Resolved(&Graphics::DeviceFunctions::cmdDispatch, "vkCmdDispatch");
    cmdDispatchIndirectFn = context.Resolved(&Graphics::DeviceFunctions::cmdDispatchIndirect, "vkCmdDispatchIndirect");
    alignment = std::max<std::uint64_t>(context.limits.minStorageBufferOffsetAlignment, 16u);
    const auto packBytes = DrawPacks::Chosen() != DrawChain::Mode::Off && context.bufferDeviceAddress ? PackArenaBytes : 0u;
    const auto ringMemory = ResidencyService::ShaderReadMemory(context, RingBytes + packBytes);
    const VkBufferUsageFlags addressable = context.bufferDeviceAddress ? VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT : 0u;
    ring = std::make_shared<Graphics::Buffer>(context, RingBytes + RingZeroBytes + packBytes, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT | VK_BUFFER_USAGE_VERTEX_BUFFER_BIT | VK_BUFFER_USAGE_INDEX_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT | addressable, ringMemory);
    std::memset(ring->Bytes().data() + RingBytes, 0, RingZeroBytes);
    ringAddress = addressable != 0u ? ring->DeviceAddress() : 0u;
    space.emplace(RingBytes, alignment);
    if (packBytes != 0u && ringAddress != 0u) {
        DrawPacks::Arena::Get().Attach(ring, ring->Bytes().subspan(RingBytes + RingZeroBytes, packBytes), ringAddress + RingBytes + RingZeroBytes, alignment, ringAddress + RingBytes);
        packArena = DrawPacks::Arena::Get().Generation();
    }
    Tables::Uploads::Get().Attach([context](std::size_t bytes) -> Tables::UploadBlock {
        auto buffer = makeMap(context, bytes);
        const auto view = buffer->Bytes();
        return {std::move(buffer), view};
    });
    attachedDevice.store(device, std::memory_order_release);
    std::fprintf(stderr, "[recode-record] ring %llu MiB, alignment %llu, %s memory\n", static_cast<unsigned long long>(RingBytes >> 20u), static_cast<unsigned long long>(alignment), (ringMemory & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT) != 0 ? "device" : "host");
    return true;
}

}

void DeviceReplaced(const Context& context, Graphics::Recorder& recorder) {
    if (!RecordActive()) {
        shared().Detach(context);
        Images::Depths().Clear();
        Gds::Reset();
        Mirror::ResetForDevice();
        ResidencyService::Get().Detach();
        return;
    }
    const auto written = shared().WriteBackAll(context, recorder);
    recorder.Sync();
    DrainHostCopies();
    shared().LandWrittenBack();
    auto& core = MemoryCore::Get();
    std::uint64_t landed = 0;
    for (const auto& piece : core.Written().In(0, MirrorCoverageEnd())) {
        core.FlushGpuWrites(piece.begin, piece.end - piece.begin);
        landed += piece.end - piece.begin;
    }
    shared().Detach(context);
    Images::Depths().Clear();
    Gds::Reset();
    Mirror::ResetForDevice();
    ResidencyService::Get().Detach();
    std::fprintf(stderr, "[recode-device] replaced: %llu records written back, %llu GPU-written bytes landed\n", static_cast<unsigned long long>(written), static_cast<unsigned long long>(landed));
}

}
