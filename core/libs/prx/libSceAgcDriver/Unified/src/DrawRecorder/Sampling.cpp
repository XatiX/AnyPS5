#include "prx/libSceAgcDriver/Unified/src/DrawRecorder/Recorder.hpp"

namespace AgcDriver::Unified::Record {

namespace {

inline void DrawRecorder::noteStaleRecordRead(const Resolve::ResolvedStage& stage, const Heap::DeferredImage& deferred) {
    auto* table = Resolve::Surfaces();
    if (table == nullptr) return;
    try {
        const auto resource = Graphics::DecodeTextureResource(deferred.request.words);
        const auto bytes = Graphics::SurfaceGuestBytes(resource);
        for (const auto& record : table->StaleOverlapping(resource.baseAddress, bytes)) {
            char detail[160];
            const auto& held = record->key;
            std::snprintf(detail, sizeof(detail), "existing cache reads 0x%llx %ux%u fmt %u over record 0x%llx+0x%llx %ux%u fmt %u", static_cast<unsigned long long>(resource.baseAddress), resource.width, resource.height, resource.format, static_cast<unsigned long long>(held.address), static_cast<unsigned long long>(held.bytes), held.width, held.height, held.format);
            Downgrades::Note(stage.program.codeAddress, Downgrades::Kind::SampledStaleRecord, deferred.index, detail);
            break;
        }
    } catch (const std::exception&) {
    }
}

inline const Resolve::StageProgram* DrawRecorder::gpuImagesProgram(const Resolve::ResolvedDraw& work) {
    if (GpuImages::Installed() == nullptr) return nullptr;
    for (const auto& stage : work.stages) {
        if (stage.program.result != nullptr && stage.program.result->bindlessHeap) return &stage.program;
    }
    return nullptr;
}

inline bool DrawRecorder::readsClearedDepth(const std::array<std::uint32_t, 8>& words) {
    if (Images::MetadataAccessOf(words) != Images::MetadataAccess::Compressed || !Images::Depths().ClearsToZero()) return false;
    std::string why;
    const auto key = Images::KeyOf(words, why);
    if (!key.has_value()) return false;
    const auto& surface = key->surface;
    if (surface.tileMode != static_cast<std::uint32_t>(Graphics::TextureTileMode::kZ64KBX) || surface.samples > 1u || key->view.lastArray != 0u) return false;
    const auto format = Graphics::ResolveTextureFormat(surface.format);
    if (format != VK_FORMAT_R16_UNORM && format != VK_FORMAT_R32_SFLOAT) return false;
    const auto tiles = (static_cast<std::uint64_t>(words[7]) << 16u) | (static_cast<std::uint64_t>(words[6] >> 24u) << 8u);
    return Images::Depths().HtileFilled(tiles, Images::HtileBlockBytes(surface.width, surface.height));
}

inline bool DrawRecorder::bindGpuImage(const Context& context, const Resolve::StageProgram& program, const GpuImages::KeyRequests& requests, GpuImages::Bound& out, std::string& refusal, const SampledHoist* hoist) {
    if (!requests.samplerOnly && (requests.image.flags & Heap::RequestFlag::Inactive) == 0u) {
        std::shared_ptr<const void> owner;
        std::shared_ptr<Images::Surface> record;
        std::shared_ptr<Images::DepthRecord> depthRecord;
        bool depthStencil = false;
        const Heap::DeferredImage deferred{0u, requests.image};
        const bool cleared = requests.creates && readsClearedDepth(requests.image.words);
        if (!ownedSampledSlot(context, program, deferred, out.slot, &owner, &record, hoist, requests.creates && !cleared, true, nullptr, &depthRecord, 0, 0, &depthStencil)) {
            refusal = cleared ? GpuImages::ClearedDepth : "no record";
            return false;
        }
        out.owner = std::move(owner);
        if (record != nullptr) {
            out.slotOwner = record->SlotOwner();
            const auto generation = record->generation;
            out.current = [held = std::weak_ptr<Images::Surface>(record), generation, heap = Resolve::HeapDevice()] {
                const auto surface = held.lock();
                return surface != nullptr && Images::Current(*surface, generation) && Resolve::HeapDevice() == heap;
            };
            out.refresh = [held = std::weak_ptr<Images::Surface>(record)] {
                const auto surface = held.lock();
                auto* surfaces = Resolve::Surfaces();
                if (surface == nullptr || surfaces == nullptr || surface->retired || surface->gpuNewer || surface->mirrorStale) return false;
                return surfaces->RefreshIfChanged(surface);
            };
            out.source = record.get();
            out.address = record->key.address;
            out.bytes = record->key.bytes;
            if (record->gpuNewer) out.kind = GpuImages::ImageKind::Color;
            out.format = record->key.format;
            out.width = record->key.width;
            out.height = record->key.height;
        } else if (depthRecord != nullptr) {
            out.current = [held = std::weak_ptr<Images::DepthRecord>(depthRecord), heap = Resolve::HeapDevice()] {
                const auto live = held.lock();
                return live != nullptr && !live->Retired() && Resolve::HeapDevice() == heap;
            };
            if (depthStencil && depthRecord->Key().stencilAddress != 0u && depthRecord->StencilBytes() != 0u) {
                out.address = depthRecord->Key().stencilAddress;
                out.bytes = depthRecord->StencilBytes();
            } else {
                out.address = depthRecord->Key().address;
                out.bytes = depthRecord->PlaneBytes();
                if (depthRecord->Key().slice == 0u && depthRecord->Key().samples <= 1u) out.kind = GpuImages::ImageKind::Depth;
                out.format = static_cast<std::uint32_t>(depthRecord->Key().format);
                out.width = depthRecord->Key().width;
                out.height = depthRecord->Key().height;
            }
        } else {
            const auto depthGeneration = Images::Depths().Generation();
            out.current = [depthGeneration, heap = Resolve::HeapDevice()] {
                return Images::Depths().Generation() == depthGeneration && Resolve::HeapDevice() == heap;
            };
        }
    }
    if (requests.sampled && !Resolve::BindSamplerSlot(requests.sampler, out.samplerSlot, out.samplerOwner)) {
        refusal = "sampler";
        return false;
    }
    return true;
}

inline bool DrawRecorder::prepareGpuImages(const Context& context, const Resolve::ResolvedDraw& work, std::string& reason) {
    const auto* program = gpuImagesProgram(work);
    if (program == nullptr || context.recorder == nullptr) return true;
    auto* table = GpuImages::Installed();
    if (planned.tape) flushRunNotes(RecordPlans::Flush::Images);
    SampledHoist hoist;
    hoist.table = Resolve::Surfaces();
    hoist.memoizes = !Downgrades::Watching();
    hoist.refreshes = true;
    hoist.hasSampledHooks = nanCensus().draws != 0u || frameCapture().ops != 0u;
    hoist.anyMetadataClears = metadataClears != nullptr && metadataClears->AnyPending();
    hoist.depthGeneration = Images::Depths().Generation();
    hoist.currentFrame = ResidencyService::Get().Frame();
    hoist.latestShared = Events::Shared().Serial();
    hoist.currentShared = Events::Shared().SettledSerial();
    hoist.currentHeap = Resolve::HeapDevice();
    hoist.batchSerial = context.recorder->OpenBatchSerial();
    hoist.deferDrain = false;
    hoist.colorOptimalLayout = true;
    const SampledHoist* hoistPtr = &hoist;
    GpuImages::PrepareNotes notes;
    const GpuImages::Directory::Binder binder = [&](const GpuImages::KeyRequests& requests, GpuImages::Bound& out, std::string& refusal) { return bindGpuImage(context, *program, requests, out, refusal, hoistPtr); };
    std::array<GpuImages::OrderedKeys, 8> ordered{};
    std::size_t orderedCount = 0;
    for (const auto& stage : work.stages) {
        if (stage.program.gpuKeys == nullptr || stage.program.result == nullptr || !stage.program.result->bindlessHeap) continue;
        if (orderedCount >= ordered.size()) break;
        ordered[orderedCount++] = {stage.program.gpuKeys.get(), [&, served = &stage.program](const GpuImages::KeyRequests& requests, GpuImages::Bound& out, std::string& refusal) { return bindGpuImage(context, *served, requests, out, refusal, hoistPtr); }};
    }
    bool overflowed = false;
    const auto changed = Images::HasChangedSurfaces() ? Images::TakeChangedSurfaces(overflowed) : std::vector<const void*>{};
    std::vector<GpuImages::ReadyImage> ready;
    if (Images::HasReadyImages()) {
        for (const auto& image : Images::TakeReadyImages()) ready.push_back({image.address, image.depth ? GpuImages::ImageKind::Depth : GpuImages::ImageKind::Color, image.format, image.width, image.height});
    }
    if (!table->Prepare(*context.recorder, binder, std::span<const GpuImages::OrderedKeys>(ordered.data(), orderedCount), changed, overflowed, notes, reason, hoist.depthGeneration, static_cast<const void*>(hoist.currentHeap), ready)) return false;
    if (notes.refreshed != 0u) drainSurfaces(context, *context.recorder);
    table->Served();
    if (notes.refused != 0u) Downgrades::Note(program->codeAddress, Downgrades::Kind::GpuImageRefused, 0u, "a T# the GPU table cannot bind samples zero");
    if (notes.unbound != 0u) Downgrades::Note(program->codeAddress, Downgrades::Kind::GpuImageUnbound, 0u, "a missed T# stays a miss until it binds");
    if (notes.full != 0u) Downgrades::Note(program->codeAddress, Downgrades::Kind::GpuImageTableFull, 0u, "the GPU image table is full");
    return true;
}

inline bool DrawRecorder::bindOwnedSampled(const Context& context, const Resolve::ResolvedStage& stage, std::vector<std::uint32_t>& slots, const Heap::DeferredImage& deferred, const SampledHoist* hoist, std::uint64_t feedbackDepthAddress, std::uint64_t feedbackStencilAddress) {
    std::uint32_t slot = 0;
    if (!ownedSampledSlot(context, stage.program, deferred, slot, nullptr, nullptr, hoist, true, true, nullptr, nullptr, feedbackDepthAddress, feedbackStencilAddress)) return false;
    slots[deferred.index] = slot;
    return true;
}

inline bool DrawRecorder::depthSampleCompatible(const Images::DepthKey& depth, const Images::SurfaceKey& surface, bool stencilPlane) {
    if (surface.width != depth.width || surface.height != depth.height || surface.samples != depth.samples) return false;
    if (surface.samples > 1u) {
        if (surface.dimension != static_cast<std::uint32_t>(Graphics::TextureDimension::k2DMsaa)) return false;
    } else if (surface.dimension != static_cast<std::uint32_t>(Graphics::TextureDimension::k2D) && surface.dimension != static_cast<std::uint32_t>(Graphics::TextureDimension::k2DArray)) return false;
    const auto sampled = Graphics::ResolveTextureFormat(surface.format);
    if (stencilPlane) return sampled == VK_FORMAT_R8_UINT || sampled == VK_FORMAT_R8_UNORM;
    if (depth.format == VK_FORMAT_D16_UNORM || depth.format == VK_FORMAT_D16_UNORM_S8_UINT) return sampled == VK_FORMAT_R16_UNORM || sampled == VK_FORMAT_R16_UINT || sampled == VK_FORMAT_R16_SFLOAT;
    if (depth.format == VK_FORMAT_D32_SFLOAT || depth.format == VK_FORMAT_D32_SFLOAT_S8_UINT) return sampled == VK_FORMAT_R32_SFLOAT || sampled == VK_FORMAT_R32_UINT;
    if (depth.format == VK_FORMAT_D24_UNORM_S8_UINT) return sampled == VK_FORMAT_D24_UNORM_S8_UINT || sampled == VK_FORMAT_R32_SFLOAT || sampled == VK_FORMAT_R32_UINT;
    return false;
}

inline std::shared_ptr<Images::Surface> DrawRecorder::heldRecord(const Context& context, Images::SurfaceTable& table, const Images::SurfaceKey& key, std::uint32_t& layer) {
    auto& overlapping = heldOverlapScratch;
    struct OverlapGuard {
        std::vector<std::shared_ptr<Images::Surface>>& v;
        ~OverlapGuard() { v.clear(); }
    } overlapGuard{overlapping};
    table.OverlappingInto(key.address, key.bytes, overlapping);
    for (const auto& record : overlapping) {
        if (!record->seeded || record->retired || !Images::SameBacking(record->key, key)) continue;
        table.Touch(*record);
        if (table.RefreshIfChanged(record)) {
            totals.recordsRefreshed++;
            if (context.recorder != nullptr) drainSurfaces(context, *context.recorder);
        }
        return record;
    }
    auto containing = layersOfRecord(overlapping, key, layer);
    if (containing != nullptr) table.Touch(*containing);
    return containing;
}

inline bool DrawRecorder::trySampledMemoHit(const Context& context, const Resolve::StageProgram& program, const Heap::DeferredImage& deferred, std::uint32_t& boundSlot, std::shared_ptr<const void>* bound, std::shared_ptr<Images::Surface>* boundRecord, const SampledHoist* hoist, std::shared_ptr<Images::DepthRecord>* boundDepth, std::uint64_t feedbackDepthAddress, std::uint64_t feedbackStencilAddress, bool* boundDepthStencil) {
    const bool memoizes = hoist != nullptr ? hoist->memoizes : !Downgrades::Watching();
    if (!memoizes) return false;
    auto* table = hoist != nullptr ? hoist->table : Resolve::Surfaces();
    if (table == nullptr) return false;
    const auto codeAddress = program.codeAddress;
    const SampledMemoKey memoKey{deferred.request.kind, deferred.request.words};
    const auto depthGeneration = hoist != nullptr ? hoist->depthGeneration : (Images::Depths().Generation());
    const std::size_t fastSlot = sampledPlace(memoKey);
    SampledMemo* memoEntry = nullptr;
    if (sampledFast[fastSlot].memo != nullptr && sampledFast[fastSlot].key == memoKey) {
        memoEntry = sampledFast[fastSlot].memo;
    } else if (const auto found = sampledMemos.find(memoKey); found != sampledMemos.end()) {
        memoEntry = &found->second;
        sampledFast[fastSlot] = {memoKey, memoEntry};
    }
    if (memoEntry == nullptr) return false;
    if (memoEntry->gathered) {
        const auto array = memoEntry->array.lock();
        if (array != nullptr && memoEntry->depths == depthGeneration && memoEntry->slot != Heap::NoSlot && memoEntry->heap == (hoist != nullptr ? hoist->currentHeap : Resolve::HeapDevice())) {
            boundSlot = memoEntry->slot;
            if (bound != nullptr) *bound = array;
            if (boundRecord != nullptr) boundRecord->reset();
            if (context.recorder != nullptr) keepArray(*context.recorder, *memoEntry, array);
            totals.sampledMemoHits++;
            return true;
        }
        sampledFast[fastSlot].memo = nullptr;
        sampledMemos.erase(memoKey);
        return false;
    }
    if (memoEntry->depthAddress != 0u) {
        const auto depthRecord = memoEntry->depth.lock();
        bool depthOk = memoEntry->depths == depthGeneration;
        if (!depthOk && depthRecord != nullptr) {
            bool stencilPlane = false;
            if (Images::Depths().At(memoEntry->depthAddress, stencilPlane) == depthRecord && stencilPlane == memoEntry->stencil) {
                memoEntry->depths = depthGeneration;
                depthOk = true;
            }
        }
        if (depthRecord != nullptr && depthOk) {
            if ((feedbackDepthAddress != 0u && memoEntry->depthAddress == feedbackDepthAddress) || (feedbackStencilAddress != 0u && memoEntry->depthAddress == feedbackStencilAddress)) return false;
            if (depthRecord->PendingClear() && context.recorder != nullptr) {
                const auto clearCmd = context.recorder->Commands();
                depthRecord->FlushPendingClear(clearCmd);
                depthRecord->EnsureLayout(clearCmd, depthRecord->Settled(VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL));
            }
            if (depthRecord->CurrentLayout() != VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL) {
                noteDepthInAttachmentLayout(depthRecord);
            }
            const auto* currentHeap = hoist != nullptr ? hoist->currentHeap : Resolve::HeapDevice();
            std::uint32_t slot = memoEntry->slot;
            bool boundSlotOk = false;
            const VkImageLayout depthSampleLayout = depthRecord->Settled(VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL);
            if (slot != Heap::NoSlot && memoEntry->heap == currentHeap) {
                boundSlotOk = true;
            } else if (Resolve::BindViewSlot(deferred.request, memoEntry->view, depthSampleLayout, depthRecord, slot, depthRecord)) {
                memoEntry->slot = slot;
                memoEntry->heap = currentHeap;
                boundSlotOk = true;
            }
            if (boundSlotOk) {
                boundSlot = slot;
                if (bound != nullptr) *bound = depthRecord;
                if (boundRecord != nullptr) boundRecord->reset();
                if (boundDepth != nullptr) *boundDepth = depthRecord;
                if (boundDepthStencil != nullptr) *boundDepthStencil = depthRecord->Key().stencilAddress != 0u && memoEntry->depthAddress == depthRecord->Key().stencilAddress;
                if (context.recorder != nullptr) {
                    const auto batchSerial = context.recorder->OpenBatchSerial();
                    if (batchSerial == 0u || memoEntry->keptSerial != batchSerial) {
                        context.recorder->Keep(depthRecord);
                        memoEntry->keptSerial = batchSerial;
                    }
                }
                totals.depthRecordsSampled++;
                totals.sampledMemoHits++;
                return true;
            }
        }
        sampledFast[fastSlot].memo = nullptr;
        sampledMemos.erase(memoKey);
    } else {
        auto record = memoEntry->record.lock();
        bool depthOk = memoEntry->depths == depthGeneration;
        if (!depthOk && record != nullptr) {
            if (!Images::Depths().Overlaps(record->key.address, record->key.bytes)) {
                memoEntry->depths = depthGeneration;
                depthOk = true;
            }
        }
        if (record != nullptr && record->seeded && !record->retired && record->device != nullptr && memoEntry->surfaceGeneration == record->generation && depthOk) {
            const auto currentFrame = hoist != nullptr ? hoist->currentFrame : ResidencyService::Get().Frame();
            if (memoEntry->touchedFrame != currentFrame) {
                table->Touch(*record);
                memoEntry->touchedFrame = currentFrame;
            }
            const auto latestShared = hoist != nullptr ? hoist->latestShared : Events::Shared().Serial();
            const auto currentShared = hoist != nullptr ? hoist->currentShared : Events::Shared().SettledSerial();
            const bool refreshes = hoist != nullptr ? hoist->refreshes : true;
            if (refreshes && !record->gpuNewer && !record->mirrorStale && memoEntry->sharedStamp != latestShared) {
                if (memoEntry->cleanStamp != 0u && !Events::Shared().RecordChangedSince(record->key.address, record->key.bytes, memoEntry->cleanStamp, Images::OwnerOf(*record))) {
                    memoEntry->cleanStamp = currentShared;
                } else if (table->RefreshIfChanged(record)) {
                    totals.recordsRefreshed++;
                    if (context.recorder != nullptr && (hoist == nullptr || !hoist->deferDrain)) drainSurfaces(context, *context.recorder);
                    memoEntry->cleanStamp = currentShared;
                } else {
                    memoEntry->cleanStamp = currentShared;
                }
            } else if (record->gpuNewer || record->mirrorStale) {
                memoEntry->cleanStamp = 0u;
            }
            memoEntry->sharedStamp = currentShared;
            const auto genBefore = record->generation;
            if (noteMetadataPlace(record, deferred.request.words) || hoist == nullptr || hoist->anyMetadataClears) applyMetadataClear(context, record, codeAddress, Images::MetadataAccessOf(deferred.request.words));
            if (record->generation != genBefore) return false;
            const auto* devicePtr = record->device.get();
            if (memoEntry->cachedDevice != devicePtr) {
                memoEntry->cachedDevice = devicePtr;
                memoEntry->vulkan = devicePtr != nullptr ? dynamic_cast<Images::VulkanSurface*>(record->device.get()) : nullptr;
            }
            auto* vulkan = memoEntry->vulkan;
            if (vulkan != nullptr && vulkan->PendingClear() && context.recorder != nullptr) {
                vulkan->FlushPendingClear(context.recorder->Commands());
            }
            const auto* currentHeap = hoist != nullptr ? hoist->currentHeap : Resolve::HeapDevice();
            std::uint32_t slot = memoEntry->slot;
            std::shared_ptr<void> slotOwner;
            bool boundSlotOk = false;
            if (!record->retired && record->device != nullptr) {
                if (slot != Heap::NoSlot && memoEntry->heap == currentHeap) {
                    boundSlotOk = true;
                } else {
                    slotOwner = record->SlotOwner();
                    if (slotOwner != nullptr && Resolve::BindViewSlot(deferred.request, memoEntry->view, record->device->Layout(), slotOwner, slot, record->device)) {
                        memoEntry->slot = slot;
                        memoEntry->heap = currentHeap;
                        boundSlotOk = true;
                    }
                }
            }
            if (boundSlotOk) {
                if (record->device.get() != memoEntry->cachedDevice) {
                    memoEntry->cachedDevice = record->device.get();
                    memoEntry->vulkan = memoEntry->cachedDevice != nullptr ? dynamic_cast<Images::VulkanSurface*>(record->device.get()) : nullptr;
                    vulkan = memoEntry->vulkan;
                }
                const bool colorOptimal = hoist != nullptr ? hoist->colorOptimalLayout : true;
                if (colorOptimal && vulkan != nullptr && vulkan->OptimalLayout() && vulkan->CurrentLayout() != VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL) {
                    noteColorInAttachmentLayout(record);
                }
                const bool hasHooks = hoist != nullptr ? hoist->hasSampledHooks : (nanCensus().draws != 0u || frameCapture().ops != 0u);
                if (hasHooks) {
                    if (context.recorder != nullptr && nanCensus().draws != 0u && censusReadsOf(Downgrades::ProgramHash(codeAddress))) censusRecord(context, *context.recorder, record, Downgrades::ProgramHash(codeAddress), true);
                    if (context.recorder != nullptr && frameCapture().ops != 0u) captureRecord(context, *context.recorder, record, Downgrades::ProgramHash(codeAddress), true);
                }
                boundSlot = slot;
                if (context.recorder != nullptr) {
                    const auto batchSerial = context.recorder->OpenBatchSerial();
                    if (batchSerial == 0u || memoEntry->keptSerial != batchSerial) {
                        context.recorder->Keep(record->device);
                        if (slotOwner == nullptr) slotOwner = record->SlotOwner();
                        if (slotOwner != nullptr) context.recorder->Keep(std::move(slotOwner));
                        memoEntry->keptSerial = batchSerial;
                    }
                }
                if (bound != nullptr && bound->get() != record->device.get()) *bound = record->device;
                if (boundRecord != nullptr && boundRecord->get() != record.get()) *boundRecord = std::move(record);
                totals.recordSampled++;
                totals.sampledMemoHits++;
                return true;
            }
        }
        sampledFast[fastSlot].memo = nullptr;
        sampledMemos.erase(memoKey);
    }
    return false;
}

inline bool DrawRecorder::ownedSampledSlot(const Context& context, const Resolve::StageProgram& program, const Heap::DeferredImage& deferred, std::uint32_t& boundSlot, std::shared_ptr<const void>* bound, std::shared_ptr<Images::Surface>* boundRecord, const SampledHoist* hoist, bool creates, bool checkMemo, const Images::ImageKey* predecoded, std::shared_ptr<Images::DepthRecord>* boundDepth, std::uint64_t feedbackDepthAddress, std::uint64_t feedbackStencilAddress, bool* boundDepthStencil) {
    const auto codeAddress = program.codeAddress;
    auto* table = hoist != nullptr ? hoist->table : Resolve::Surfaces();
    if (table == nullptr) return false;
    if (checkMemo && trySampledMemoHit(context, program, deferred, boundSlot, bound, boundRecord, hoist, boundDepth, feedbackDepthAddress, feedbackStencilAddress, boundDepthStencil)) return true;
    const bool memoizes = hoist != nullptr ? hoist->memoizes : !Downgrades::Watching();
    const SampledMemoKey memoKey{deferred.request.kind, deferred.request.words};
    const auto depthGeneration = hoist != nullptr ? hoist->depthGeneration : (Images::Depths().Generation());
    const std::size_t fastSlot = sampledPlace(memoKey);
    std::string why;
    std::optional<Images::ImageKey> decoded;
    const Images::ImageKey* key = predecoded;
    if (key == nullptr) {
        decoded = Images::KeyOf(deferred.request.words, why);
        if (!decoded.has_value()) {
            noteRefusedImage("sampled: " + why);
            return false;
        }
        key = &*decoded;
    }
    const auto& surface = key->surface;
    {
        const auto layers = key->view.lastArray + 1u;
        if (creates && layers > 1u && key->view.baseArray == 0u && surface.bytes != 0u && surface.bytes % layers == 0u && surface.tileMode == static_cast<std::uint32_t>(Graphics::TextureTileMode::kZ64KBX) && (surface.format == 7u || surface.format == 20u || surface.format == 22u)) {
            std::vector<std::shared_ptr<Images::DepthRecord>> sources;
            if (auto array = Images::Depths().ArrayAt(context, surface.address, layers, surface.width, surface.height, surface.bytes / layers, sources)) {
                std::uint32_t arraySlot = 0;
                if (Resolve::BindViewSlot(deferred.request, reinterpret_cast<std::uint64_t>(array->View()), VK_IMAGE_LAYOUT_GENERAL, array, arraySlot)) {
                    boundSlot = arraySlot;
                    if (bound != nullptr) *bound = array;
                    if (boundRecord != nullptr) boundRecord->reset();
                    if (context.recorder != nullptr) context.recorder->Keep(array);
                    if (memoizes) rememberArray(memoKey, fastSlot, array, arraySlot, depthGeneration);
                    totals.depthRecordsSampled++;
                    totals.depthArraysSampled++;
                    return true;
                }
            }
        }
        bool stencilPlane = false;
        if (auto depth = Images::Depths().At(surface.address, stencilPlane); depth != nullptr && depthSampleCompatible(depth->Key(), surface, stencilPlane)) {
            if (depthSampledLines < 64u && seen.insert("depth sampled " + std::to_string(surface.address) + "/" + std::to_string(key->view.baseArray) + "-" + std::to_string(layers) + " by " + std::to_string(Downgrades::ProgramHash(codeAddress))).second && ++depthSampledLines != 0u) std::fprintf(stderr, "[recode-depth] sampled read of record 0x%llx by %016llx: view layers %u-%u, surface 0x%llx bytes %ux%u depth %u dimension %u format %u, stencil %d\n", static_cast<unsigned long long>(depth->Key().address), static_cast<unsigned long long>(Downgrades::ProgramHash(codeAddress)), key->view.baseArray, key->view.lastArray, static_cast<unsigned long long>(surface.bytes), surface.width, surface.height, surface.depth, surface.dimension, surface.format, stencilPlane ? 1 : 0);
            const auto shape = (deferred.request.kind - ShaderRecompiler::RuntimeAbi::FirstImageBinding) % 7u;
            if ((shape == 4u || shape == 5u) != (surface.samples > 1u)) return false;
            const bool arrayKind = shape == 3u || shape == 5u;
            if (creates && !stencilPlane && layers > 1u && key->view.baseArray == 0u) {
                std::vector<std::shared_ptr<Images::DepthRecord>> sources;
                if (auto array = Images::Depths().ArrayAt(context, surface.address, layers, sources)) {
                    std::uint32_t arraySlot = 0;
                    if (Resolve::BindViewSlot(deferred.request, reinterpret_cast<std::uint64_t>(array->View()), VK_IMAGE_LAYOUT_GENERAL, array, arraySlot)) {
                        boundSlot = arraySlot;
                        if (bound != nullptr) *bound = array;
                        if (boundRecord != nullptr) boundRecord->reset();
                        if (context.recorder != nullptr) context.recorder->Keep(array);
                        if (memoizes) rememberArray(memoKey, fastSlot, array, arraySlot, depthGeneration);
                        totals.depthRecordsSampled++;
                        totals.depthArraysSampled++;
                        return true;
                    }
                }
            }
            if (!stencilPlane && key->view.baseArray != 0u && key->view.baseArray == key->view.lastArray) {
                auto layer = Images::Depths().LayerAt(surface.address, key->view.baseArray);
                if (seen.insert("depth layer " + std::to_string(surface.address) + "/" + std::to_string(key->view.baseArray)).second) std::fprintf(stderr, "[recode-depth] layer %u of 0x%llx: %s\n", key->view.baseArray, static_cast<unsigned long long>(surface.address), layer != nullptr ? "record found" : "no record");
                if (layer != nullptr) {
                    depth = std::move(layer);
                    totals.depthLayersSampled++;
                }
            }
            const auto depthAt = key->view.baseArray == 0u ? surface.address : !stencilPlane && key->view.baseArray == key->view.lastArray && depth->Key().address != surface.address ? depth->Key().address : std::uint64_t{0};
            const bool depthFeedback = (feedbackDepthAddress != 0u && surface.address == feedbackDepthAddress) || (feedbackStencilAddress != 0u && surface.address == feedbackStencilAddress);
            if (depth->PendingClear() && context.recorder != nullptr) {
                const auto clearCmd = context.recorder->Commands();
                depth->FlushPendingClear(clearCmd);
                if (!depthFeedback) depth->EnsureLayout(clearCmd, depth->Settled(VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL));
            }
            const auto depthView = !stencilPlane && arrayKind ? depth->SampledArrayView() : depth->SampledView(stencilPlane);
            const VkImageLayout depthSampleLayout = !depthFeedback ? depth->Settled(VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL) : VK_IMAGE_LAYOUT_GENERAL;
            if (depthSampleLayout == VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL && depth->CurrentLayout() != VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL) {
                noteDepthInAttachmentLayout(depth);
            }
            std::uint32_t depthSlot = 0;
            if (depthView != VK_NULL_HANDLE && Resolve::BindViewSlot(deferred.request, reinterpret_cast<std::uint64_t>(depthView), depthSampleLayout, depth, depthSlot, depth)) {
                if (memoizes && !depthFeedback && depthAt != 0u) {
                    if (sampledMemos.size() >= SampledMemosKept) {
                        forgetSampled();
                    }
                    SampledMemo memo;
                    memo.depth = depth;
                    memo.depthAddress = depthAt;
                    memo.view = reinterpret_cast<std::uint64_t>(depthView);
                    memo.depths = depthGeneration;
                    memo.stencil = stencilPlane;
                    memo.slot = depthSlot;
                    memo.heap = Resolve::HeapDevice();
                    auto& stored = (sampledMemos[memoKey] = std::move(memo));
                    sampledFast[fastSlot] = {memoKey, &stored};
                }
                boundSlot = depthSlot;
                if (bound != nullptr) *bound = depth;
                if (boundRecord != nullptr) boundRecord->reset();
                if (boundDepth != nullptr) *boundDepth = depth;
                if (boundDepthStencil != nullptr) *boundDepthStencil = stencilPlane;
                if (context.recorder != nullptr) context.recorder->Keep(depth);
                totals.depthRecordsSampled++;
                return true;
            }
        }
    }
    std::uint32_t layer = 0;
    Absorbed absorbed;
    askOrigin = "sampled";
    bool skippedGpuNewer = false;
    std::uint64_t skippedStamp = 0;
    auto record = creates ? ownedRecord(context, *table, surface, &layer, &absorbed, nullptr, hoist != nullptr && hoist->deferDrain, &skippedGpuNewer, false, &skippedStamp) : heldRecord(context, *table, surface, layer);
    if (record == nullptr && !creates) return false;
    if (record == nullptr && why.empty()) {
        layer = 0;
        const bool overGpu = Events::GpuWrites().ChangedSince(surface.address, surface.bytes, 0u);
        const bool sampledDirectStorage = overGpu && context.oneImageLayout && !Graphics::IsBlockCompressed(surface.format) && surface.samples <= 1u &&
            surface.dimension != static_cast<std::uint32_t>(Graphics::TextureDimension::k3D) &&
            surface.dimension != static_cast<std::uint32_t>(Graphics::TextureDimension::k1D) &&
            surface.dimension != static_cast<std::uint32_t>(Graphics::TextureDimension::k1DArray) &&
            Graphics::TextureDetiler::ImageElementFormat(Graphics::BytesPerElement(surface.format)) != VK_FORMAT_UNDEFINED;
        record = table->Create(surface, deferred.request.words, why, sampledDirectStorage);
        if (skippedGpuNewer && record != nullptr && context.recorder != nullptr) {
            const auto* vulkan = dynamic_cast<const Images::VulkanSurface*>(record->device.get());
            if (vulkan != nullptr && !vulkan->Compressed() && isFloatingSurfaceFormat(vulkan->Format()) && !Events::Shared().ChangedByCpuSince(surface.address, surface.bytes, skippedStamp)) {
                startCleared(context, *context.recorder, *table, *record, false, false);
            }
        }
        record = table->Seed(record);
        if (record != nullptr) {
            if (context.recorder != nullptr && (hoist == nullptr || !hoist->deferDrain || !absorbed.empty())) drainSurfaces(context, *context.recorder);
            absorbLayers(context, *table, record, absorbed);
            totals.sampledRecordsCreated++;
            const bool fromTable = hoist != nullptr && hoist->deferDrain;
            totals.sampledCreatedBy[(fromTable ? 2u : 0u) + (overGpu ? 1u : 0u)]++;
            if (Downgrades::Active()) {
                char shape[200];
                std::snprintf(shape, sizeof(shape), "0x%llx+0x%llx %ux%u depth %u mips %u format %u dimension %u tile %u pitch %u xor %u by %016llx", static_cast<unsigned long long>(surface.address), static_cast<unsigned long long>(surface.bytes), surface.width, surface.height, surface.depth, surface.mips, surface.format, surface.dimension, surface.tileMode, surface.pitch, surface.pipeBankXor, static_cast<unsigned long long>(Downgrades::ProgramHash(codeAddress)));
                totals.sampledCreations[shape]++;
            }
            if (!overGpu && surface.bytes <= (256ull << 10u)) MemoryCore::Get().OpenWhole(surface.address, surface.bytes);
            Downgrades::WatchTouch("a record made from memory for a sampled read", surface.address, surface.bytes);
        }
    }
    if (Downgrades::Watching()) Downgrades::WatchProgramRead(codeAddress, surface.address, surface.bytes);
    static_cast<void>(noteMetadataPlace(record, deferred.request.words));
    applyMetadataClear(context, record, codeAddress, Images::MetadataAccessOf(deferred.request.words));
    flushPendingSurfaceClear(context, record);
    auto viewKey = key->view;
    viewKey.baseArray += layer;
    viewKey.lastArray += layer;
    auto view = record != nullptr ? record->device->View(viewKey, deferred.request.kind, why) : std::uint64_t{0};
    if (view == 0u && record != nullptr) {
        if (auto* vulkan = dynamic_cast<Images::VulkanSurface*>(record->device.get()); vulkan != nullptr && !vulkan->AllowsAllFormats()) {
            promoteSurfaceToStorage(context, record, 4u);
            why.clear();
            view = record->device->View(viewKey, deferred.request.kind, why);
        }
    }
    std::uint32_t slot = 0;
    auto slotOwner = record != nullptr ? record->SlotOwner() : nullptr;
    const bool hasView = view != 0u && record != nullptr && record->device != nullptr && slotOwner != nullptr;
    if (!hasView || !Resolve::BindViewSlot(deferred.request, view, record->device->Layout(), slotOwner, slot, record->device)) {
        noteRefusedImage("sampled: " + (!why.empty() ? why : std::string(hasView ? "no free slot in the descriptor heap" : "another shape of a recode record")));
        return false;
    }
    if (auto* vulkan = dynamic_cast<Images::VulkanSurface*>(record->device.get()); vulkan != nullptr && vulkan->OptimalLayout() && vulkan->CurrentLayout() != VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL) {
        noteColorInAttachmentLayout(record);
    }
    boundSlot = slot;
    if (memoizes && record->seeded && !record->retired) {
        if (sampledMemos.size() >= SampledMemosKept) {
            forgetSampled();
        }
        const auto sharedNow = hoist != nullptr ? hoist->currentShared : Events::Shared().SettledSerial();
        const auto cleanNow = (!record->gpuNewer && !record->mirrorStale) ? sharedNow : 0u;
        auto& stored = (sampledMemos[memoKey] = SampledMemo{record, view, depthGeneration, 0u, sharedNow, ResidencyService::Get().Frame(), slot, Resolve::HeapDevice(), {}, 0, false, 0u, VK_NULL_HANDLE, cleanNow, record->generation});
        sampledFast[fastSlot] = {memoKey, &stored};
    }
    if (bound != nullptr) *bound = record->device;
    if (boundRecord != nullptr) *boundRecord = record;
    if (context.recorder != nullptr) {
        context.recorder->Keep(record->device);
        context.recorder->Keep(std::move(slotOwner));
    }
    if (context.recorder != nullptr && nanCensus().draws != 0u && censusReadsOf(Downgrades::ProgramHash(codeAddress))) censusRecord(context, *context.recorder, record, Downgrades::ProgramHash(codeAddress), true);
    if (context.recorder != nullptr && frameCapture().ops != 0u) captureRecord(context, *context.recorder, record, Downgrades::ProgramHash(codeAddress), true);
    totals.recordSampled++;
    return true;
}

}

}
