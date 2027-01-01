#include "prx/libSceAgcDriver/Unified/src/DrawRecorder/Recorder.hpp"

namespace AgcDriver::Unified::Record {

namespace {

inline void DrawRecorder::zeroRecord(const Context& context, Graphics::Recorder& recorder, Images::SurfaceTable& table, Images::Surface& record) {
    auto* vulkan = dynamic_cast<Images::VulkanSurface*>(record.device.get());
    if (vulkan == nullptr) return;
    clearRecord(context, recorder, *vulkan, VkClearColorValue{});
    recorder.Keep(record.device);
    table.MarkReady(record, Events::Shared().Serial(), Events::GpuWrites().Serial());
    totals.zeroedChains++;
}

inline void DrawRecorder::flushPendingSurfaceClear(const Context& context, const std::shared_ptr<Images::Surface>& record) {
    if (record == nullptr || context.recorder == nullptr) return;
    if (auto* vulkan = dynamic_cast<Images::VulkanSurface*>(record->device.get()); vulkan != nullptr && vulkan->PendingClear()) {
        vulkan->FlushPendingClear(context.recorder->Commands());
        context.recorder->Keep(record->device);
    }
}

inline void DrawRecorder::startCleared(const Context& context, Graphics::Recorder& recorder, Images::SurfaceTable& table, Images::Surface& record, bool deferAttachmentClear, bool clobberGhosts) {
    auto* vulkan = dynamic_cast<Images::VulkanSurface*>(record.device.get());
    if (vulkan == nullptr || vulkan->Compressed() || record.state == Images::State::Ready) return;
    const std::array range{std::pair{record.key.address, record.key.bytes}};
    RouteMemory::StartGpuContent(range);
    if (deferAttachmentClear && context.graphicsPipelineLibrary && record.key.mips == 1u && vulkan->Slices(0u) == 1u) {
        vulkan->SetPendingClear(VkClearColorValue{});
    } else {
        clearRecord(context, recorder, *vulkan, VkClearColorValue{});
        recorder.Keep(record.device);
    }
    if (!clobberGhosts) record.speculative = true;
    table.MarkReady(record, Events::Shared().Serial(), Events::GpuWrites().Serial());
    if (clobberGhosts && !pendingGhosts.empty()) {
        const std::pair<std::uint64_t, std::uint64_t> cleared{record.key.address, record.key.bytes};
        clobberPendingGhosts(std::span<const std::pair<std::uint64_t, std::uint64_t>>(&cleared, 1u));
    }
    totals.recordsStartedCleared++;
}

inline void DrawRecorder::clearRecord(const Context& context, Graphics::Recorder& recorder, Images::VulkanSurface& surface, const VkClearColorValue& value) {
    auto* vulkan = &surface;
    const auto commands = recorder.Commands();
    const bool reused = vulkan->TakeRecycled() || vulkan->Initialized();
    const bool optimal = vulkan->OptimalLayout();
    const VkImageLayout clearLayout = optimal ? VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL : VK_IMAGE_LAYOUT_GENERAL;
    const VkImageLayout finalLayout = optimal ? VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL : VK_IMAGE_LAYOUT_GENERAL;
    constexpr VkPipelineStageFlags2 ClearSurfaceStages = VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_2_ALL_GRAPHICS_BIT | VK_PIPELINE_STAGE_2_TRANSFER_BIT;
    VkImageMemoryBarrier2 barrier{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2};
    barrier.srcStageMask = reused ? VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT : VK_PIPELINE_STAGE_2_TOP_OF_PIPE_BIT;
    barrier.srcAccessMask = reused ? (VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT) : 0u;
    barrier.dstStageMask = VK_PIPELINE_STAGE_2_TRANSFER_BIT;
    barrier.dstAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT;
    barrier.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    barrier.newLayout = clearLayout;
    barrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    barrier.image = vulkan->Image();
    barrier.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0u, VK_REMAINING_MIP_LEVELS, 0u, VK_REMAINING_ARRAY_LAYERS};
    Sync2::RecordImageBarrier(context, commands, barrier);
    context.Function<PFN_vkCmdClearColorImage>("vkCmdClearColorImage")(commands, vulkan->Image(), clearLayout, &value, 1, &barrier.subresourceRange);
    barrier.srcStageMask = VK_PIPELINE_STAGE_2_TRANSFER_BIT;
    barrier.srcAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT;
    barrier.dstStageMask = optimal ? (VK_PIPELINE_STAGE_2_ALL_GRAPHICS_BIT | VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_2_TRANSFER_BIT) : ClearSurfaceStages;
    barrier.dstAccessMask = optimal ? (VK_ACCESS_2_SHADER_READ_BIT | VK_ACCESS_2_TRANSFER_READ_BIT) : (VK_ACCESS_2_SHADER_READ_BIT | VK_ACCESS_2_SHADER_WRITE_BIT | VK_ACCESS_2_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_2_TRANSFER_READ_BIT | VK_ACCESS_2_TRANSFER_WRITE_BIT);
    barrier.oldLayout = clearLayout;
    barrier.newLayout = finalLayout;
    Sync2::RecordImageBarrier(context, commands, barrier);
    vulkan->SetLayout(finalLayout);
    vulkan->SetInitialized();
}

inline std::shared_ptr<Images::Surface> DrawRecorder::ownedStorage(const Context& context, const Heap::SlotRequest& request, std::uint32_t& slot, std::uint64_t program, VkImage* imageOut, bool* keptOut, const SampledHoist* hoist, bool speculativeTable, const TableImages* activeTable, bool* reclaimedForTable) {
    auto* table = hoist != nullptr ? hoist->table : Resolve::Surfaces();
    if (table == nullptr) return nullptr;
    const bool wide = (request.flags & Heap::RequestFlag::Atomic64) != 0u;
    if (wide && (request.resource == Heap::NoSlot || context.recorder == nullptr || Images::Atomic64StorageFormat(context) == VK_FORMAT_UNDEFINED)) {
        noteRefusedImage("unsupported 64-bit storage atomic");
        return nullptr;
    }
    const bool memoizes = !wide && (hoist != nullptr ? hoist->memoizes : !Downgrades::Watching());
    const SampledMemoKey memoKey{request.kind, request.words, request.flags};
    const bool writesRaw = !speculativeTable && (request.flags & Heap::RequestFlag::Written) != 0u && Images::MetadataAccessOf(request.words) == Images::MetadataAccess::Raw;
    const std::size_t fastSlot = static_cast<std::size_t>((SampledMemoHash{}(memoKey) * 11400714819323198485ull) >> 53u) & (storageFastPtrs.size() - 1u);
    if (memoizes) {
        SampledMemo* memoEntry = nullptr;
        if (storageFastPtrs[fastSlot] != nullptr && storageFastKeys[fastSlot] == memoKey) {
            memoEntry = storageFastPtrs[fastSlot];
        } else if (const auto found = storageMemos.find(memoKey); found != storageMemos.end()) {
            memoEntry = &found->second;
            storageFastKeys[fastSlot] = memoKey;
            storageFastPtrs[fastSlot] = memoEntry;
        }
        if (memoEntry == nullptr) totals.storageMemoMisses[0]++;
        if (memoEntry != nullptr) {
            auto held = memoEntry->record.lock();
            const auto heldLayer = memoEntry->layer;
            if (held == nullptr) totals.storageMemoMisses[1]++;
            else if (held->retired) totals.storageMemoMisses[2]++;
            else if (!held->seeded) totals.storageMemoMisses[3]++;
            else if (held->device == nullptr) totals.storageMemoMisses[4]++;
            if (held != nullptr && held->seeded && !held->retired && held->device != nullptr && held->device->SupportsStorage() && memoEntry->surfaceGeneration == held->generation) {
                const auto currentFrame = hoist != nullptr ? hoist->currentFrame : ResidencyService::Get().Frame();
                if (memoEntry->touchedFrame != currentFrame) {
                    table->Touch(*held);
                    memoEntry->touchedFrame = currentFrame;
                }
                const auto latestShared = hoist != nullptr ? hoist->latestShared : Events::Shared().Serial();
                const auto currentShared = hoist != nullptr ? hoist->currentShared : Events::Shared().SettledSerial();
                const bool refreshes = hoist != nullptr ? hoist->refreshes : true;
                if (refreshes && !held->gpuNewer && !held->mirrorStale && memoEntry->sharedStamp != latestShared) {
                    if (memoEntry->cleanStamp != 0u && !Events::Shared().RecordChangedSince(held->key.address, held->key.bytes, memoEntry->cleanStamp, Images::OwnerOf(*held))) {
                        memoEntry->cleanStamp = currentShared;
                    } else if (table->RefreshIfChanged(held)) {
                        totals.recordsRefreshed++;
                        if (context.recorder != nullptr) drainSurfaces(context, *context.recorder);
                        memoEntry->cleanStamp = currentShared;
                    } else {
                        memoEntry->cleanStamp = currentShared;
                    }
                } else if (held->gpuNewer || held->mirrorStale) {
                    memoEntry->cleanStamp = 0u;
                }
                memoEntry->sharedStamp = currentShared;
                const auto genBefore = held->generation;
                if (noteMetadataPlace(held, request.words) || hoist == nullptr || hoist->anyMetadataClears) applyMetadataClear(context, held, program, Images::MetadataAccessOf(request.words));
                if (held->generation != genBefore) {
                    memoEntry = nullptr;
                } else {
                    if (writesRaw) held->rawWritten = true;
                    flushPendingSurfaceClear(context, held);
                    if (!held->retired) {
                        const auto* currentHeap = hoist != nullptr ? hoist->currentHeap : Resolve::HeapDevice();
                        const auto setOutputs = [&]() {
                            if (imageOut != nullptr) *imageOut = memoEntry->image;
                            if (keptOut != nullptr && context.recorder != nullptr) {
                                const auto batchSerial = context.recorder->OpenBatchSerial();
                                if (batchSerial != 0u && memoEntry->keptSerial == batchSerial) {
                                    *keptOut = true;
                                } else {
                                    memoEntry->keptSerial = batchSerial;
                                    *keptOut = false;
                                }
                            }
                        };
                        if (memoEntry->slot != Heap::NoSlot && memoEntry->heap == currentHeap) {
                            slot = memoEntry->slot;
                            totals.storageMemoHits++;
                            setOutputs();
                            return held;
                        }
                        bool heapFull = false;
                        const std::uint32_t reserveSlots = speculativeTable ? 256u : 0u;
                        auto bound = Resolve::BindRecordSlot(request, held, slot, heldLayer, reserveSlots, &heapFull);
                        if (bound == nullptr && heapFull) {
                            const bool canReclaim = !speculativeTable || reclaimedForTable == nullptr || !*reclaimedForTable;
                            if (canReclaim) {
                                if (reclaimedForTable != nullptr) *reclaimedForTable = true;
                                reclaimStorageSlots(context, activeTable, false);
                                bound = Resolve::BindRecordSlot(request, held, slot, heldLayer, reserveSlots, &heapFull);
                            }
                            if (bound != nullptr) {
                                if (imageOut != nullptr) *imageOut = held->device != nullptr ? reinterpret_cast<VkImage>(held->device->NativeImageHandle()) : VK_NULL_HANDLE;
                                if (keptOut != nullptr) *keptOut = false;
                                totals.storageMemoHits++;
                                return bound;
                            }
                            if (heapFull && !speculativeTable) Resolve::NoteStorageHeapFull();
                            noteRefusedImage("storage: image heap full");
                            return nullptr;
                        }
                        if (bound != nullptr) {
                            memoEntry->slot = slot;
                            memoEntry->heap = currentHeap;
                            totals.storageMemoHits++;
                            setOutputs();
                            return bound;
                        }
                        totals.storageMemoMisses[6]++;
                    } else {
                        totals.storageMemoMisses[5]++;
                    }
                }
            }
            if (memoEntry != nullptr) {
                storageFastPtrs[fastSlot] = nullptr;
                storageMemos.erase(memoKey);
            }
        }
    }
    auto missMark = TickClock::now();
    std::string why;
    const auto key = Images::KeyOf(request.words, why);
    if (!key.has_value()) {
        noteRefusedImage("storage: " + why);
        return nullptr;
    }
    const auto& surface = key->surface;
    if (!Resolve::StorageRecordShape(request)) {
        noteRefusedImage("storage with a typed view, atomics or another shape");
        return nullptr;
    }
    std::uint32_t layer = 0;
    Absorbed absorbed;
    bool replaced = false;
    const bool directWrite = !wide && !speculativeTable && (request.flags & Heap::RequestFlag::Written) != 0u;
    bool skippedGpuNewer = false;
    askOrigin = "storage";
    totals.storageSplit[0] += elapsed(missMark);
    missMark = TickClock::now();
    if (wide) {
        for (const auto& held : table->Overlapping(surface.address, surface.bytes)) {
            if (!held->retired && (held->key != surface || (held->gpuNewer && table->ChangedSinceWrite(*held)))) {
                noteRefusedImage("ambiguous prior content for 64-bit storage atomic");
                return nullptr;
            }
        }
    }
    std::optional<Images::StorageShape> blockStorageShape;
    if (!wide && (request.flags & Heap::RequestFlag::Atomic) == 0u && request.kind > Heap::LastSampledKind) {
        const auto shape = (request.kind - Heap::LastSampledKind - 1u) % 7u;
        if (shape == 2u) blockStorageShape = Images::StorageShape::Flat;
        else if (shape == 3u) blockStorageShape = Images::StorageShape::Array;
    }
    auto record = ownedRecord(context, *table, surface, &layer, &absorbed, directWrite ? &replaced : nullptr, false, &skippedGpuNewer, speculativeTable, nullptr, blockStorageShape);
    totals.storageSplit[1] += elapsed(missMark);
    missMark = TickClock::now();
    bool created = false;
    if (record == nullptr && why.empty()) {
        layer = 0;
        record = table->Create(surface, request.words, why, true);
        created = record != nullptr;
        const bool clearNew = !wide && (replaced || (directWrite && !holdsBlockTexels(surface) && writtenByCard(surface)) || (speculativeTable && skippedGpuNewer));
        if (clearNew && record != nullptr && context.recorder != nullptr) startCleared(context, *context.recorder, *table, *record, false, !speculativeTable);
        record = table->Seed(record);
        if (record != nullptr) {
            if (context.recorder != nullptr) {
                drainSurfaces(context, *context.recorder);
                totals.storageRecordsSeeded++;
            }
            absorbLayers(context, *table, record, absorbed);
        }
    }
    if (wide && record != nullptr) {
        if (record->key != surface || layer != 0u || record->retired || !record->seeded) return nullptr;
        if (!record->gpuNewer) static_cast<void>(table->RefreshIfChanged(record));
        if (table->HasWork()) drainSurfaces(context, *context.recorder);
        const auto* original = dynamic_cast<const Images::VulkanSurface*>(record->device.get());
        if (record->state != Images::State::Ready || original == nullptr || original->DeviceContext().device != context.device ||
            (!original->Initialized() && !original->PendingClear())) {
            noteRefusedImage("unavailable prior content for 64-bit storage atomic");
            return nullptr;
        }
    }
    if (!wide && speculativeTable && record != nullptr && !record->gpuNewer) record->speculative = true;
    if (record != nullptr && record->device != nullptr && !record->device->SupportsStorage()) {
        promoteSurfaceToStorage(context, record, 3u);
    }
    static_cast<void>(noteMetadataPlace(record, request.words));
    applyMetadataClear(context, record, program, Images::MetadataAccessOf(request.words));
    if (writesRaw && record != nullptr) record->rawWritten = true;
    flushPendingSurfaceClear(context, record);
    if (created && !speculativeTable && (request.flags & Heap::RequestFlag::Written) != 0u && metadataClears != nullptr) metadataClears->Forget(surface.address);
    const std::weak_ptr<Images::Surface> asked = record;
    totals.storageSplit[2] += elapsed(missMark);
    missMark = TickClock::now();
    if (record != nullptr) {
        bool heapFull = false;
        const std::uint32_t reserveSlots = speculativeTable ? 256u : 0u;
        auto bound = Resolve::BindRecordSlot(request, record, slot, layer, reserveSlots, &heapFull);
        if (bound == nullptr && heapFull) {
            const bool canReclaim = !speculativeTable || reclaimedForTable == nullptr || !*reclaimedForTable;
            if (canReclaim) {
                if (reclaimedForTable != nullptr) *reclaimedForTable = true;
                reclaimStorageSlots(context, activeTable, false);
                bound = Resolve::BindRecordSlot(request, record, slot, layer, reserveSlots, &heapFull);
            }
            if (bound == nullptr && heapFull) {
                if (!speculativeTable) Resolve::NoteStorageHeapFull();
                if (why.empty()) why = "image heap full";
            }
        }
        record = std::move(bound);
    }
    totals.storageSplit[3] += elapsed(missMark);
    missMark = TickClock::now();
    if (record == nullptr) {
        noteRefusedImage("storage: " + (why.empty() ? std::string("no view") : why));
        return nullptr;
    }
    if (memoizes && !(record == asked.lock() && record->seeded && !record->retired)) totals.storageMemoMisses[7]++;
    if (memoizes && record == asked.lock() && record->seeded && !record->retired) {
        if (storageMemos.size() >= SampledMemosKept) {
            totals.storageMemoMisses[8]++;
            storageMemos.clear();
            storageFastPtrs.fill(nullptr);
        }
        VkImage cachedImage = VK_NULL_HANDLE;
        if (record->device != nullptr) cachedImage = reinterpret_cast<VkImage>(record->device->NativeImageHandle());
        const auto batchSerial = (keptOut != nullptr && context.recorder != nullptr) ? context.recorder->OpenBatchSerial() : 0u;
        const auto sharedNow = hoist != nullptr ? hoist->currentShared : Events::Shared().SettledSerial();
        const auto cleanNow = (!record->gpuNewer && !record->mirrorStale) ? sharedNow : 0u;
        auto [inserted, _] = storageMemos.insert_or_assign(memoKey, SampledMemo{record, 0, 0, layer, sharedNow, ResidencyService::Get().Frame(), slot, Resolve::HeapDevice(), {}, 0, false, batchSerial, cachedImage, cleanNow, record->generation});
        storageFastKeys[fastSlot] = memoKey;
        storageFastPtrs[fastSlot] = &inserted->second;
        if (imageOut != nullptr) *imageOut = cachedImage;
    }
    totals.storageSplit[4] += elapsed(missMark);
    return record;
}

}

}
