#include "prx/libSceAgcDriver/Unified/src/DrawRecorder/Recorder.hpp"

namespace AgcDriver::Unified::Record {

namespace {

void noteDetileWork(std::uint64_t records, std::uint64_t pixels, std::uint64_t address) {
    auto& marks = hangMarks();
    std::lock_guard lock(marks.mutex);
    marks.detileRecords = records;
    marks.detilePixels = pixels;
    marks.detileAddress = address;
}

void noteDetileKey(const char* key) {
    auto& marks = hangMarks();
    std::lock_guard lock(marks.mutex);
    marks.detileKey = key;
}

std::mutex shapeNoteMutex;
std::set<std::string> shapeNotePairs;

bool firstShapePair(const Images::SurfaceKey& asked, const Images::SurfaceKey& held) {
    char pair[160];
    std::snprintf(pair, sizeof(pair), "%ux%u/%u/%u/%u/%u-%ux%u/%u/%u/%u/%u", asked.width, asked.height, asked.depth, asked.mips, asked.format, asked.dimension, held.width, held.height, held.depth, held.mips, held.format, held.dimension);
    std::lock_guard lock(shapeNoteMutex);
    if (shapeNotePairs.size() >= 64u) return false;
    return shapeNotePairs.insert(pair).second;
}

inline void DrawRecorder::drainSurfaces(const Context& context, Graphics::Recorder& recorder) {
    for (auto& pending : Images::Depths().Gathers(drawingDepth)) {
        if (!pending.array->NeedsGather(pending.sources)) continue;
        if (!pending.array->Gather(recorder.Commands(), pending.sources)) continue;
        totals.depthArrayGathers++;
        recorder.Keep(pending.array);
        for (auto& source : pending.sources) {
            if (source != nullptr) {
                if (source->CurrentLayout() != VK_IMAGE_LAYOUT_UNDEFINED && source->CurrentLayout() != VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL) {
                    noteDepthInAttachmentLayout(source);
                }
                recorder.Keep(std::move(source));
            }
        }
    }
    auto* table = Resolve::Surfaces();
    if (table == nullptr) return;
    if (table->HasEvicted()) {
        auto evicted = table->TakeEvicted();
        if (!evicted.empty()) {
            TableReaper::RetiredBatch batch;
            batch.records = std::move(evicted);
            retireTableBatch(&recorder, std::move(batch));
        }
    }
    if (!table->HasWork()) return;
    auto work = table->TakeWork();
    if (work.empty()) return;
    main.chain->later = true;
    if (!pendingGhosts.empty()) {
        std::vector<std::pair<std::uint64_t, std::uint64_t>> seeded;
        seeded.reserve(work.size());
        for (const auto& surface : work) seeded.emplace_back(surface->key.address, surface->key.bytes);
        flushPendingGhostsIn(context, recorder, seeded, 3u);
    }
    std::erase_if(work, [&](const std::shared_ptr<Images::Surface>& surface) {
        if (surface->key.samples <= 1u) return false;
        zeroRecord(context, recorder, *table, *surface);
        recorder.Keep(surface);
        return true;
    });
    if (work.empty()) return;
    if (surfaceDetiler == nullptr) surfaceDetiler = std::make_unique<Images::SurfaceDetiler>(context);
    markHangPhase(context, recorder, 7u);
    if (hangMarking() && RouteMemory::UploadsPending()) {
        std::vector<std::shared_ptr<void>> kept;
        static_cast<void>(RouteMemory::RecordUploads(recorder.Commands(), kept));
        for (auto& object : kept) recorder.Keep(std::move(object));
        markHangPhase(context, recorder, 9u);
    }
    surfaceDetiler->Record(recorder, *table, work, [&](const std::string& why) {
        auto key = "surface: " + why.substr(0, 50);
        if (seen.insert(key).second) std::fprintf(stderr, "[recode-record] first surface failure: %s\n", why.c_str());
        if (totals.reasons.size() < 24u || totals.reasons.contains(key)) totals.reasons[key]++;
    });
    markHangPhase(context, recorder, 8u);
    if (hangMarking()) {
        std::uint64_t pixels = 0;
        for (const auto& surface : work) pixels += static_cast<std::uint64_t>(surface->key.width) * surface->key.height;
        noteDetileWork(work.size(), pixels, work.empty() ? 0u : work.front()->key.address);
        if (!work.empty()) {
            const auto& key = work.front()->key;
            char text[200];
            std::snprintf(text, sizeof(text), "+0x%llx %ux%ux%u format %u tile %u dimension %u mips %u pitch %u xor %u", static_cast<unsigned long long>(key.bytes), key.width, key.height, key.depth, key.format, key.tileMode, key.dimension, key.mips, key.pitch, key.pipeBankXor);
            noteDetileKey(text);
        }
    }
}

inline bool DrawRecorder::writtenByCard(const Images::SurfaceKey& key) const {
    if (runNotes.Pending() && runNotes.Touches(key.address, key.bytes)) return false;
    if (Events::Shared().LatestHasOwnerlessWrite(key.address, key.bytes)) return false;
    return Events::GpuWrites().ChangedSincePrecise(key.address, key.bytes, 0u, Events::TargetOwner);
}

inline void DrawRecorder::forgetDrawnTargets() {
    std::erase_if(drawnLinearTargets, [](const auto& held) {
        const auto record = held.record.lock();
        if (record != nullptr && !record->retired) return false;
        MemoryCore::Get().ClearDrawn(held.address, held.bytes);
        return true;
    });
}

inline void DrawRecorder::takeTargetWrites(const Context& context, Graphics::Recorder& recorder, Images::SurfaceTable& table, const std::shared_ptr<Images::Surface>& record) {
    const auto& key = record->key;
    if (key.tileMode != static_cast<std::uint32_t>(Graphics::TextureTileMode::kLinear) || key.samples > 1u || key.bytes == 0u || record->retired || !record->seeded) return;
    if (std::ranges::none_of(drawnLinearTargets, [&](const auto& held) { return held.record.lock() == record; })) drawnLinearTargets.push_back({record, key.address, key.bytes});
    MemoryCore::Get().MarkDrawn(key.address, key.bytes);
    if (!chainClean(key.address, key.bytes)) static_cast<void>(RouteMemory::TakeCpuWritesIn(key.address, key.bytes));
    if (!record->gpuNewer || !table.ChangedSinceWrite(*record) || !table.ChangedOnlyByCpuSinceWrite(*record)) return;
    const auto owner = Images::OwnerOf(*record);
    const auto end = key.address + key.bytes;
    std::vector<std::pair<std::uint64_t, std::uint64_t>> kept;
    std::uint64_t taken = 0;
    for (auto begin = key.address; begin < end;) {
        const auto next = std::min(end, (begin / Events::BucketBytes + 1u) * Events::BucketBytes);
        if (Events::Shared().ChangedByCpuSince(begin, next - begin, record->stamp) && Events::Shared().ChangedSincePrecise(begin, next - begin, record->stamp, owner)) taken += next - begin;
        else if (!kept.empty() && kept.back().second == begin) kept.back().second = next;
        else kept.emplace_back(begin, next);
        begin = next;
    }
    if (taken == 0u) return;
    flushPendingSurfaceClear(context, record);
    if (!kept.empty()) {
        writeBackOlderFirst(context, table, record);
        if (surfaceDetiler == nullptr) surfaceDetiler = std::make_unique<Images::SurfaceDetiler>(context);
        std::string reason;
        if (!surfaceDetiler->WriteBackRanges(recorder, record, kept, reason)) {
            totals.targetWritesRefused++;
            if (seen.insert("target writes: " + reason).second) std::fprintf(stderr, "[recode-images] first CPU write over a drawn target not taken: %s\n", reason.c_str());
            return;
        }
        const auto writtenAt = record->stamp;
        for (const auto& [begin, last] : kept) noteWrittenBack(begin, last - begin, false, "target write-backs beside CPU writes");
        restampAfterWriteBack(table, record, writtenAt, false);
    }
    table.ClearGpuNewer(*record);
    if (!table.RefreshIfChanged(record)) return;
    totals.targetWritesTaken++;
    totals.targetWriteBytes += taken;
    drainSurfaces(context, recorder);
}

inline std::shared_ptr<Images::Surface> DrawRecorder::targetRecord(const Context& context, const Graphics::ColorTarget& color, VkImageView& view) {
    const auto refuse = [&](const std::string& why) {
        lastTargetRefusal = why;
        totals.recordTargetRefusals++;
        if (recordTargetReasons.size() < 24u || recordTargetReasons.contains(why)) {
            if (recordTargetReasons[why]++ == 0u) std::fprintf(stderr, "[recode-record] first target record refusal: %s\n", why.c_str());
        }
        return std::shared_ptr<Images::Surface>{};
    };
    auto* table = Resolve::Surfaces();
    if (table == nullptr) return refuse("no surface table");
    if (!supportedTargetSamples(color)) return refuse("multisampled target");
    if (color.staged) return refuse("staged target");
    std::string ownedWhy;
    const auto ownedResource = targetSurfaceResource(color);
    const auto ownedKey = Images::KeyOf(ownedResource, ownedWhy);
    if (!ownedKey.has_value()) return refuse("target key: " + ownedWhy);
    std::uint32_t containingLayer = 0;
    Absorbed absorbed;
    bool replaced = false;
    askOrigin = "target";
    auto owned = ownedRecord(context, *table, ownedKey->surface, &containingLayer, &absorbed, &replaced);
    if (owned == nullptr && ownedWhy.empty()) {
        const bool targetDirectStorage = context.oneImageLayout && !Graphics::IsBlockCompressed(ownedKey->surface.format) && ownedResource.samples <= 1u && ownedResource.dimension != Graphics::TextureDimension::k3D && Graphics::TextureDetiler::ImageElementFormat(Graphics::BytesPerElement(ownedResource.format)) != VK_FORMAT_UNDEFINED;
        auto adopted = table->CreateResource(ownedKey->surface, ownedResource, ownedWhy, targetDirectStorage);
        if ((replaced || (!holdsBlockTexels(ownedKey->surface) && writtenByCard(ownedKey->surface))) && adopted != nullptr && context.recorder != nullptr) startCleared(context, *context.recorder, *table, *adopted, true);
        owned = table->Seed(adopted);
        absorbLayers(context, *table, owned, absorbed);
    }
    if (owned == nullptr) return refuse("target surface: " + ownedWhy);
    if (context.recorder != nullptr) takeTargetWrites(context, *context.recorder, *table, owned);
    applyMetadataClear(context, owned, recordingProgram, Images::MetadataAccess::Target);
    auto* ownedVulkan = dynamic_cast<Images::VulkanSurface*>(owned->device.get());
    if (ownedVulkan == nullptr) return refuse("target surface without a Vulkan image");
    if (!ownedVulkan->AllowsFormat(color.format)) {
        promoteSurfaceToStorage(context, owned, 2u);
        ownedVulkan = dynamic_cast<Images::VulkanSurface*>(owned->device.get());
        if (ownedVulkan == nullptr) return refuse("target surface without a Vulkan image");
    }
    const auto baseLayer = containingLayer + ownedResource.baseArray + (color.volume || color.depth > 1u ? color.depthSlice : color.arraySlice);
    view = ownedVulkan->AttachmentView(color.format, color.mip, baseLayer, std::max(color.layers, 1u), ownedWhy);
    if (view == VK_NULL_HANDLE) return refuse(ownedWhy);
    return owned;
}

inline std::shared_ptr<Images::Surface> DrawRecorder::layersOfRecord(std::span<const std::shared_ptr<Images::Surface>> overlapping, const Images::SurfaceKey& key, std::uint32_t& layer) {
    if (!layered(key.dimension) || key.bytes == 0u || key.samples > 1u) return nullptr;
    for (const auto& record : overlapping) {
        if (!record->seeded || record->retired) continue;
        const auto& held = record->key;
        if (!layered(held.dimension) || held.samples != key.samples || held.format != key.format || held.tileMode != key.tileMode || held.width != key.width || held.height != key.height || held.mips != key.mips || held.pitch != key.pitch) continue;
        auto* vulkan = dynamic_cast<Images::VulkanSurface*>(record->device.get());
        if (vulkan == nullptr) continue;
        const auto layers = std::max(vulkan->Geometry().imageLayers, 1u);
        if (layers < 2u || held.bytes % layers != 0u) continue;
        const auto stride = held.bytes / layers;
        if (key.address < held.address || (key.address - held.address) % stride != 0u) continue;
        const auto first = (key.address - held.address) / stride;
        const auto asked = (key.bytes + stride - 1u) / stride;
        if (first + asked > layers) continue;
        layer = static_cast<std::uint32_t>(first);
        return record;
    }
    return nullptr;
}

inline std::uint64_t DrawRecorder::shapeHash(const Images::SurfaceKey& key) {
    std::uint64_t hash = key.address * 0x9e3779b97f4a7c15ull;
    const std::uint64_t parts[] = {key.bytes, std::uint64_t{key.width} | (std::uint64_t{key.height} << 20u) | (std::uint64_t{key.depth} << 40u), std::uint64_t{key.format} | (std::uint64_t{key.mips} << 16u) | (std::uint64_t{key.tileMode} << 32u) | (std::uint64_t{key.dimension} << 48u), std::uint64_t{key.pitch} | (std::uint64_t{key.pipeBankXor} << 32u)};
    for (const auto part : parts) hash = (hash ^ part) * 0x100000001b3ull;
    return hash;
}

inline bool DrawRecorder::memoryRevives(std::uint64_t address, std::uint64_t bytes, std::uint64_t overwritten) {
    const auto stamp = overwritten & ~BuriedMark;
    return (overwritten & BuriedMark) != 0u ? Events::Shared().ChangedSince(address, bytes, stamp) : Events::Shared().ChangedByCpuSince(address, bytes, stamp);
}

inline void DrawRecorder::giveUpBuried() {
    const auto frame = ResidencyService::Get().Frame();
    if (frame == lastBurialFrame) return;
    lastBurialFrame = frame;
    forgetDrawnTargets();
    auto* table = Resolve::Surfaces();
    if (table == nullptr) return;
    constexpr std::size_t ExaminedPerFrame = 64;
    const auto now = std::chrono::steady_clock::now();
    static_cast<void>(table->ExamineRegistrations(ExaminedPerFrame, now));
    const auto pressure = Images::CurrentVideoPressure();
    if (pressure == Images::VideoPressure::None) return;
    constexpr std::uint64_t StepBytes = std::uint64_t{8} << 20u;
    for (const auto& surface : table->TakeBuried(pressure == Images::VideoPressure::High ? 4u * StepBytes : StepBytes, now)) {
        surface->handedToWrite = true;
        surface->handedToWriteSerial = std::max<std::uint64_t>(Events::Shared().Serial(), 1u) | BuriedMark;
        noteOverwrittenShape(surface->key, surface->handedToWriteSerial);
        table->GiveUp(surface);
    }
}

inline std::uint64_t DrawRecorder::markHandedToWrite(Images::Surface& record) {
    const auto serial = std::max<std::uint64_t>(Events::Shared().Serial(), 1u);
    record.handedToWrite = true;
    record.handedToWriteSerial = serial;
    return serial;
}

inline void DrawRecorder::noteOverwrittenShape(const Images::SurfaceKey& key, std::uint64_t serial) {
    if (overwrittenShapes.size() >= 65536u) overwrittenShapes.clear();
    overwrittenShapes[shapeHash(key)] = serial;
}

inline bool DrawRecorder::overwrittenShapeKept(const Heap::SlotRequest& request, Images::SurfaceTable* table, Images::SurfaceKey& shape, std::uint64_t& serial, const Images::ImageKey* predecoded, bool isNew) {
    if (overwrittenShapes.empty() || table == nullptr) return false;
    std::string why;
    std::optional<Images::ImageKey> decoded;
    const Images::ImageKey* keyPtr = predecoded;
    if (keyPtr == nullptr) {
        decoded = Images::KeyOf(request.words, why);
        if (!decoded.has_value()) return false;
        keyPtr = &*decoded;
    }
    const auto& key = *keyPtr;
    if (key.surface.bytes == 0u) return false;
    const auto found = overwrittenShapes.find(shapeHash(key.surface));
    if (found == overwrittenShapes.end()) return false;
    if (isNew && (found->second & BuriedMark) != 0u) {
        overwrittenShapes.erase(found);
        return false;
    }
    const bool seeded = table->HoldsSeededBacking(key.surface);
    if (seeded || memoryRevives(key.surface.address, key.surface.bytes, found->second)) {
        const auto* source = seeded ? "a record of the shape" : Events::Shared().SourceWithoutOwner(key.surface.address, key.surface.bytes, found->second & ~BuriedMark);
        totals.overwrittenDropSources[source != nullptr ? source : "untracked"]++;
        overwrittenShapes.erase(found);
        totals.overwrittenShapesDropped++;
        return false;
    }
    shape = key.surface;
    serial = std::max<std::uint64_t>(found->second, 1u);
    totals.overwrittenShapesKept++;
    return true;
}

inline void DrawRecorder::followTable(TableImages& held, const TableImages& from, TableReaper::RetiredBatch& retired) {
    held.rows.Follow(from.rows, retired.owners);
    held.index.Follow(from.index, retired.owners);
    held.owners.Follow(from.owners, retired.owners);
    held.records.Follow(from.records, retired.owners);
    held.ownerRuns.Follow(from.ownerRuns, retired.owners);
    held.tail = from.tail;
    held.tailBase = from.tailBase;
    held.lineage = from.lineage;
    held.base = from.base;
    held.basePtr = from.basePtr;
    held.baseId = from.baseId;
    held.unbound = from.unbound;
    held.unboundKnown = from.unboundKnown;
    held.depths = from.depths;
    held.sharedStamp = from.sharedStamp;
    held.imagesStamp = from.imagesStamp;
    held.sharedNoted = from.sharedNoted;
    held.imagesNoted = from.imagesNoted;
    held.comparedStamp = from.comparedStamp;
    held.retirements = from.retirements;
    held.elements = from.elements;
    held.anyOverwritten = from.anyOverwritten;
    held.storagePositions = from.storagePositions;
    held.reportsStores = from.reportsStores;
    held.depthPositions = from.depthPositions;
    held.feedbackDepth = from.feedbackDepth;
    held.feedbackStencil = from.feedbackStencil;
    held.hasUnowned = from.hasUnowned;
    held.holder = from.holder;
    held.retiredPositions = from.retiredPositions;
    held.retiredScanAll = from.retiredScanAll;
    return;
}

inline bool DrawRecorder::keepsOverwritten(const Heap::SlotRequest& request, Images::SurfaceTable* table, std::uint64_t& stamp, Images::SurfaceKey& shape) {
    if (table == nullptr) return false;
    std::string why;
    const auto key = Images::KeyOf(request.words, why);
    if (!key.has_value() || key->surface.bytes == 0u) {
        stamp = 0u;
        return false;
    }
    if (table->HoldsSeededBacking(key->surface) || memoryRevives(key->surface.address, key->surface.bytes, stamp)) {
        stamp = 0u;
        totals.tableOverwrittenRevived++;
        return false;
    }
    shape = key->surface;
    return true;
}

inline bool DrawRecorder::staysOverwritten(const Images::SurfaceKey& created, const WaitingElement& waiting) const {
    return !Images::MayServe(created, waiting.key) && overwrittenShapes.contains(waiting.shape);
}

inline void DrawRecorder::waitForShape(WaitingElement&& waiting) {
    constexpr std::size_t MostAddresses = 262144;
    constexpr std::size_t MostAtOneAddress = 1024;
    if (overwrittenWaiting.size() >= MostAddresses) forgetWaitingElements();
    auto& list = overwrittenWaiting[waiting.key.address];
    if (std::ranges::any_of(list, [&](const WaitingElement& held) { return held.SamePlace(waiting); })) return;
    if (list.size() >= MostAtOneAddress) forgetWaitingElements();
    overwrittenWaiting[waiting.key.address].push_back(std::move(waiting));
}

inline void DrawRecorder::wakeWaiting(const Images::SurfaceTable& surfaces) {
    createdScratch.clear();
    if (!surfaces.CreatedSince(createdCursor, createdScratch)) {
        forgetWaitingElements();
        return;
    }
    for (const auto& created : createdScratch) {
        const auto found = overwrittenWaiting.find(created.address);
        if (found == overwrittenWaiting.end()) continue;
        std::erase_if(found->second, [&](const WaitingElement& waiting) {
            if (staysOverwritten(created, waiting)) return false;
            const auto family = tableFamilies.find(waiting.group);
            if (family == tableFamilies.end()) return true;
            for (const auto& member : family->second.members) {
                auto& held = *member.table;
                if (held.holder != waiting.holder || held.Overwritten(waiting.position) == 0u) continue;
                if (!held.retiredScanAll) held.retiredPositions.push_back(waiting.position);
                held.SetOverwritten(waiting.position, 0u);
                totals.tableOverwrittenWoken++;
            }
            return true;
        });
        if (found->second.empty()) overwrittenWaiting.erase(found);
    }
}

inline bool DrawRecorder::layerRunIn(const Images::Surface& record, const Images::SurfaceKey& key, std::uint32_t& first) {
    const auto& held = record.key;
    if (!layered(key.dimension) || !layered(held.dimension) || held.format != key.format || held.tileMode != key.tileMode || held.width != key.width || held.height != key.height || held.mips != key.mips || held.pitch != key.pitch) return false;
    auto* vulkan = dynamic_cast<Images::VulkanSurface*>(record.device.get());
    if (vulkan == nullptr) return false;
    const auto layers = std::max(vulkan->Geometry().imageLayers, 1u);
    if (held.bytes % layers != 0u || held.address < key.address || held.address + held.bytes > key.address + key.bytes) return false;
    const auto stride = held.bytes / layers;
    if ((held.address - key.address) % stride != 0u) return false;
    first = static_cast<std::uint32_t>((held.address - key.address) / stride);
    return true;
}

inline void DrawRecorder::absorbLayers(const Context& context, Images::SurfaceTable& table, const std::shared_ptr<Images::Surface>& record, const Absorbed& absorbed) {
    if (absorbed.empty() || record == nullptr) return;
    auto* target = dynamic_cast<Images::VulkanSurface*>(record->device.get());
    bool copied = false;
    if (target != nullptr && context.recorder != nullptr) {
        drainSurfaces(context, *context.recorder);
        const auto targetLevels = static_cast<std::uint32_t>(std::max<std::size_t>(target->Geometry().mips.size(), 1u));
        const auto targetLayers = std::max(target->Geometry().imageLayers, 1u);
        for (const auto& [held, first] : absorbed) {
            auto* source = dynamic_cast<Images::VulkanSurface*>(held->device.get());
            if (!held->gpuNewer || source == nullptr) continue;
            const auto layers = std::max(source->Geometry().imageLayers, 1u);
            if (first + layers > targetLayers) continue;
            const auto commands = context.recorder->Commands();
            const auto levels = std::min(targetLevels, static_cast<std::uint32_t>(std::max<std::size_t>(source->Geometry().mips.size(), 1u)));
            Images::CopySurfaceContent(context, commands, *source, *target, levels, layers, first);
            context.recorder->Keep(held);
            context.recorder->Keep(record->device);
            if (table.ChangedSinceWrite(*held)) totals.layersAbsorbedOverChanges++;
            totals.layersAbsorbed++;
            record->contentClock = std::max(record->contentClock, held->contentClock);
            copied = true;
        }
    }
    for (const auto& [held, first] : absorbed) {
        keepRetiredSurfaceBytes(context.recorder, held);
        table.Retire(held, "absorbed as a layer");
    }
    if (copied) markRecordWritten(*context.recorder, table, *record);
}

inline std::uint8_t DrawRecorder::replacesWrittenShapes(Images::SurfaceTable& table, const std::vector<std::shared_ptr<Images::Surface>>& overlapping, const Images::SurfaceKey& key) {
    bool any = false;
    bool allContained = true;
    const auto keyEnd = key.address + key.bytes;
    for (const auto& record : overlapping) {
        if (!record->seeded || record->retired) continue;
        std::uint32_t first = 0;
        if (layerRunIn(*record, key, first)) {
            totals.shapesKeptForLayers++;
            return 0u;
        }
        if (!record->gpuNewer) {
            totals.shapesKeptCpuContent++;
            return 0u;
        }
        if (table.ChangedWithoutOwnerSinceWrite(*record)) {
            totals.shapesKeptChanged++;
            return 0u;
        }
        if (record->key.address < key.address || record->key.address + record->key.bytes > keyEnd) {
            allContained = false;
        }
        any = true;
    }
    if (!any) return 0u;
    if (allContained) return 1u;
    if (key.bytes != 0u) {
        std::vector<std::pair<std::uint64_t, std::uint64_t>> spans;
        spans.reserve(overlapping.size());
        for (const auto& record : overlapping) {
            if (!record->seeded || record->retired) continue;
            const auto lo = std::max(record->key.address, key.address);
            const auto hi = std::min(record->key.address + record->key.bytes, keyEnd);
            if (lo < hi) spans.emplace_back(lo, hi);
        }
        if (spans.size() > 1u) std::ranges::sort(spans);
        std::uint64_t reach = key.address;
        for (const auto& [lo, hi] : spans) {
            if (lo > reach) break;
            if (hi > reach) reach = hi;
        }
        if (reach >= keyEnd) return 2u;
    }
    totals.shapesKeptPartial++;
    return 0u;
}

inline bool DrawRecorder::keepsBlockTexels(const std::vector<std::shared_ptr<Images::Surface>>& overlapping, const Images::SurfaceKey& key) {
    for (const auto& record : overlapping) {
        if (!record->seeded || record->retired || !Images::SameBlockTexels(record->key, key)) continue;
        const auto& texels = Graphics::IsBlockCompressed(key.format) ? record->key : key;
        if (blockTexelPlaces.size() >= BlockTexelPlaceLimit) blockTexelPlaces.clear();
        blockTexelPlaces.insert({texels.address, texels.bytes, texels.width, texels.height});
        totals.blockTexelViews++;
        return true;
    }
    return holdsBlockTexels(key);
}

inline std::shared_ptr<Images::Surface> DrawRecorder::ownedRecord(const Context& context, Images::SurfaceTable& table, const Images::SurfaceKey& key, std::uint32_t* layer, Absorbed* absorbed, bool* replaced, bool deferDrain, bool* skippedGpuNewer, bool keepOverlapping, std::uint64_t* skippedStamp, std::optional<Images::StorageShape> blockStorageShape, bool provenOverwrite) {
    auto ownedMark = TickClock::now();
    auto& overlapping = ownedOverlapScratch;
    struct OverlapGuard {
        std::vector<std::shared_ptr<Images::Surface>>& v;
        ~OverlapGuard() { v.clear(); }
    } overlapGuard{overlapping};
    table.OverlappingInto(key.address, key.bytes, overlapping);
    totals.ownedSplit[0] += elapsed(ownedMark);
    totals.ownedCounts[0] += overlapping.size();
    ownedMark = TickClock::now();
    const auto noteOwned = [&](std::size_t part) {
        totals.ownedSplit[part] += elapsed(ownedMark);
        totals.ownedCounts[part]++;
    };
    askWrites = replaced != nullptr;
    const auto blockTexelMatch = [&](const Images::Surface& record) {
        if (!blockStorageShape.has_value() || !Graphics::IsBlockCompressed(record.key.format) || Graphics::IsBlockCompressed(key.format)) return false;
        if (!Images::SameBlockTexels(record.key, key) || record.key.tileMode != key.tileMode || record.key.pipeBankXor != key.pipeBankXor) return false;
        const auto flat = [](std::uint32_t dim) { return dim == static_cast<std::uint32_t>(Graphics::TextureDimension::k2D) || dim == static_cast<std::uint32_t>(Graphics::TextureDimension::k2DArray); };
        if (record.key.dimension != key.dimension && !(flat(record.key.dimension) && flat(key.dimension) && record.key.depth == key.depth)) return false;
        if (record.key.dimension == key.dimension && record.key.depth != key.depth) return false;
        const auto* vulkan = dynamic_cast<const Images::VulkanSurface*>(record.device.get());
        return vulkan != nullptr && vulkan->AcceptsBlockTexelStorage(key.format, *blockStorageShape);
    };
    for (const auto& record : overlapping) {
        if (!record->seeded || record->retired || (!Images::SameBacking(record->key, key) && !blockTexelMatch(*record))) continue;
        table.Touch(*record);
        if (table.RefreshIfChanged(record)) {
            totals.recordsRefreshed++;
            if (context.recorder != nullptr && !deferDrain) drainSurfaces(context, *context.recorder);
        }
        noteOwned(1);
        return record;
    }
    if (layer != nullptr) {
        if (auto containing = layersOfRecord(overlapping, key, *layer)) {
            table.Touch(*containing);
            if (replaced == nullptr) {
                if (table.RefreshIfChanged(containing)) {
                    totals.recordsRefreshed++;
                    if (context.recorder != nullptr && !deferDrain) drainSurfaces(context, *context.recorder);
                }
            }
            totals.layerTargets++;
            noteOwned(2);
            return containing;
        }
    }
    if (replaced == nullptr) totals.shapesReadFirst++;
    const bool blockTexels = keepsBlockTexels(overlapping, key);
    const std::uint8_t replaceMode = (replaced != nullptr && !blockTexels) ? replacesWrittenShapes(table, overlapping, key) : 0u;
    if (replaceMode == 1u) {
        if (!pendingGhosts.empty()) {
            const std::pair<std::uint64_t, std::uint64_t> clobber{key.address, key.bytes};
            clobberPendingGhosts(std::span<const std::pair<std::uint64_t, std::uint64_t>>(&clobber, 1u));
        }
        for (const auto& record : overlapping) {
            if (!record->seeded || record->retired) continue;
            markHandedToWrite(*record);
            keepRetiredSurfaceBytes(context.recorder, record);
            table.Retire(record, "replaced by another shape");
            totals.shapesReplaced++;
        }
        *replaced = true;
        noteOwned(3);
        return nullptr;
    }
    const bool willStartCleared = provenOverwrite || replaceMode == 2u || (replaced != nullptr && !blockTexels && writtenByCard(key));
    if (willStartCleared && !pendingGhosts.empty()) {
        const std::pair<std::uint64_t, std::uint64_t> clobber{key.address, key.bytes};
        clobberPendingGhosts(std::span<const std::pair<std::uint64_t, std::uint64_t>>(&clobber, 1u));
    }
    if (overlapping.size() > 1u && context.recorder != nullptr && surfaceDetiler == nullptr) surfaceDetiler = std::make_unique<Images::SurfaceDetiler>(context);
    Images::SurfaceDetiler::WriteBackScope wbScope(overlapping.size() > 1u ? surfaceDetiler.get() : nullptr, context.recorder);
    for (const auto& record : overlapping) {
        if (!record->seeded || record->retired) continue;
        std::uint32_t first = 0;
        if (absorbed != nullptr && layerRunIn(*record, key, first)) {
            absorbed->emplace_back(record, first);
            continue;
        }
        if (replaced == nullptr && keepOverlapping && record->gpuNewer) {
            if (skippedGpuNewer != nullptr) *skippedGpuNewer = true;
            if (skippedStamp != nullptr && record->stamp > *skippedStamp) *skippedStamp = record->stamp;
            continue;
        }
        if (willStartCleared && (record->gpuNewer || provenOverwrite) && record->key.address >= key.address && record->key.address + record->key.bytes <= key.address + key.bytes) {
            markHandedToWrite(*record);
            keepRetiredSurfaceBytes(context.recorder, record);
            table.Retire(record, "replaced by cleared shape");
            *replaced = true;
            totals.shapesReplaced++;
            continue;
        }
        if (willStartCleared && record->gpuNewer && record->mirrorStale && context.recorder != nullptr) {
            const std::pair<std::uint64_t, std::uint64_t> clobber{key.address, key.bytes};
            if (deferGhost(context, table, record, std::span<const std::pair<std::uint64_t, std::uint64_t>>(&clobber, 1u))) {
                *replaced = true;
                continue;
            }
        }
        if (!record->gpuNewer && Graphics::IsBlockCompressed(key.format) && Graphics::IsBlockCompressed(record->key.format)) {
            totals.compressedAliases++;
            continue;
        }
        if (replaced == nullptr && !record->gpuNewer && !record->mirrorStale) {
            totals.readShapesKept++;
            continue;
        }
        if (replaced == nullptr && record->gpuNewer && record->key.width != key.width && record->key.height != key.height && !Images::SameBlockTexels(record->key, key)) {
            totals.readSizesKeptOverWrites++;
            if (skippedGpuNewer != nullptr) *skippedGpuNewer = true;
            if (skippedStamp != nullptr && record->stamp > *skippedStamp) *skippedStamp = record->stamp;
            continue;
        }
        if (replaced == nullptr && record->gpuNewer && unrelatedPlacement(record->key, key)) {
            totals.readOffsetsKeptOverWrites++;
            if (skippedGpuNewer != nullptr) *skippedGpuNewer = true;
            if (skippedStamp != nullptr && record->stamp > *skippedStamp) *skippedStamp = record->stamp;
            continue;
        }
        if (replaced == nullptr && record->gpuNewer && overlapsDrawTargets(*record)) {
            totals.targetsKeptForReads++;
            if (skippedGpuNewer != nullptr) *skippedGpuNewer = true;
            if (skippedStamp != nullptr && record->stamp > *skippedStamp) *skippedStamp = record->stamp;
            continue;
        }
        if (Downgrades::Active() && firstShapePair(key, record->key)) {
            const auto& held = record->key;
            std::fprintf(stderr, "[recode-images] another shape: asked 0x%llx+0x%llx %ux%u depth %u mips %u format %u tile %u dimension %u pitch %u xor %u; record 0x%llx+0x%llx %ux%u depth %u mips %u format %u tile %u dimension %u pitch %u xor %u layers %u%s\n", static_cast<unsigned long long>(key.address), static_cast<unsigned long long>(key.bytes), key.width, key.height, key.depth, key.mips, key.format, key.tileMode, key.dimension, key.pitch, key.pipeBankXor, static_cast<unsigned long long>(held.address), static_cast<unsigned long long>(held.bytes), held.width, held.height, held.depth, held.mips, held.format, held.tileMode, held.dimension, held.pitch, held.pipeBankXor, record->device != nullptr && dynamic_cast<Images::VulkanSurface*>(record->device.get()) != nullptr ? dynamic_cast<Images::VulkanSurface*>(record->device.get())->Geometry().imageLayers : 0u, record->gpuNewer ? " (GPU-written: written back)" : "");
        }
        if (Downgrades::Active()) {
            const auto& held = record->key;
            ShapeHandOverKey handOverKey;
            handOverKey.origin = askOrigin;
            handOverKey.programHash = Downgrades::ProgramHash(recordingProgram);
            handOverKey.width = key.width;
            handOverKey.height = key.height;
            handOverKey.depth = key.depth;
            handOverKey.mips = key.mips;
            handOverKey.format = key.format;
            handOverKey.dimension = key.dimension;
            handOverKey.heldWidth = held.width;
            handOverKey.heldHeight = held.height;
            handOverKey.heldDepth = held.depth;
            handOverKey.heldMips = held.mips;
            handOverKey.heldFormat = held.format;
            handOverKey.heldDimension = held.dimension;
            handOverKey.sameShape = key.width == held.width && key.height == held.height && key.format == held.format && key.mips == held.mips;
            if (handOverKey.sameShape) {
                handOverKey.delta = static_cast<std::int64_t>(key.address) - static_cast<std::int64_t>(held.address);
                handOverKey.bytes = key.bytes;
                handOverKey.heldBytes = held.bytes;
                handOverKey.tileMode = key.tileMode;
                handOverKey.heldTileMode = held.tileMode;
                handOverKey.pitch = key.pitch;
                handOverKey.heldPitch = held.pitch;
                handOverKey.pipeBankXor = key.pipeBankXor;
                handOverKey.heldPipeBankXor = held.pipeBankXor;
            }
            totals.shapeHandOvers[handOverKey]++;
        }
        if (Images::WatchesRecords()) {
            char asked[200];
            std::snprintf(asked, sizeof(asked), "%s 0x%llx+0x%llx %ux%u mips %u format %u tile %u by %016llx", askOrigin, static_cast<unsigned long long>(key.address), static_cast<unsigned long long>(key.bytes), key.width, key.height, key.mips, key.format, key.tileMode, static_cast<unsigned long long>(Downgrades::ProgramHash(recordingProgram)));
            handOverAsk = asked;
        }
        askKey = &key;
        const bool handed = handOverShape(context, table, record);
        askKey = nullptr;
        if (!handed) {
            noteOwned(4);
            return nullptr;
        }
    }
    noteOwned(5);
    return nullptr;
}

inline std::string DrawRecorder::writeBacksByAskText() const {
    struct Entry {
        std::uint64_t bytes = 0;
        std::uint64_t count = 0;
        const WriteBackAskKey* key = nullptr;
    };
    std::vector<Entry> top;
    top.reserve(totals.writeBacksByAsk.size());
    for (const auto& [ask, tally] : totals.writeBacksByAsk) top.push_back({tally.second, tally.first, &ask});
    std::ranges::sort(top, [](const Entry& a, const Entry& b) {
        return a.bytes != b.bytes ? a.bytes > b.bytes : a.count > b.count;
    });
    std::string text = "largest by ask:";
    for (std::size_t index = 0; index < top.size() && index < 40u; ++index) {
        const auto& key = *top[index].key;
        char askBuf[256];
        if (!key.hasAsk) {
            std::snprintf(askBuf, sizeof(askBuf), "%s %s of %ux%u mips %u format %u by %016llx", key.origin != nullptr ? key.origin : "", key.writes ? "write" : "read", key.recWidth, key.recHeight, key.recMips, key.recFormat, static_cast<unsigned long long>(key.programHash));
        } else {
            std::snprintf(askBuf, sizeof(askBuf), "%s %s of %ux%u mips %u format %u asked %ux%u mips %u format %u at +%lld bytes %llu/%llu by %016llx", key.origin != nullptr ? key.origin : "", key.writes ? "write" : "read", key.recWidth, key.recHeight, key.recMips, key.recFormat, key.askWidth, key.askHeight, key.askMips, key.askFormat, static_cast<long long>(key.delta), static_cast<unsigned long long>(key.askBytes), static_cast<unsigned long long>(key.recBytes), static_cast<unsigned long long>(key.programHash));
        }
        text += " [" + std::string(askBuf) + " x" + std::to_string(top[index].count) + " " + std::to_string(top[index].bytes >> 20u) + " MiB]";
    }
    return text;
}

inline bool DrawRecorder::overlapsDrawTargets(const Images::Surface& record) const {
    const auto begin = record.key.address;
    const auto end = begin + record.key.bytes;
    return std::ranges::any_of(drawTargets, [&](const auto& range) { return range.first < end && range.second > begin; });
}

inline void DrawRecorder::noteDrawTargets(const Resolve::ResolvedDraw& work) {
    drawTargets.clear();
    for (std::size_t index = work.targetBegin; index < work.targetEnd && index < work.uses.size(); ++index) {
        const auto& use = work.uses[index];
        if (use.size != 0u) drawTargets.emplace_back(use.address, use.address + use.size);
    }
}

inline bool DrawRecorder::unrelatedPlacement(const Images::SurfaceKey& held, const Images::SurfaceKey& asked) {
    if (held.address == asked.address) return false;
    if (held.width == asked.width && held.height == asked.height && held.mips == asked.mips) return true;
    const auto heldEnd = held.address + held.bytes;
    const auto askedEnd = asked.address + asked.bytes;
    return (held.address < asked.address && heldEnd < askedEnd) || (held.address > asked.address && heldEnd > askedEnd);
}

inline bool DrawRecorder::handOverShape(const Context& context, Images::SurfaceTable& table, const std::shared_ptr<Images::Surface>& record) {
    Images::RaiseGeneration(*record);
    applyMetadataClear(context, record, recordingProgram);
    const bool changed = record->gpuNewer && table.ChangedSinceWrite(*record);
    const bool writesBackAnyway = changed && table.ChangedOnlyByLiveRecords(*record);
    if (writesBackAnyway) totals.writtenBackUnderLive++;
    if (censusWatched().any.load(std::memory_order_acquire)) watchRecordEvent(changed && !writesBackAnyway ? "dropped at hand-over" : record->gpuNewer ? "written back at hand-over" : "retired at hand-over", *record, Downgrades::ProgramHash(recordingProgram), changed ? table.ChangeOf(*record) : std::string());
    const bool watches = Images::WatchesRecords();
    std::string outcome;
    if (watches) outcome = std::string("handed over to another shape for a ") + askOrigin + (askWrites ? " write" : " read");
    if (changed && !writesBackAnyway) {
        if (watches) outcome += ", dropped (" + table.ChangeOf(*record) + ")";
        if (Downgrades::Active() && totals.staleShapes < 16u) {
            const auto& held = record->key;
            std::fprintf(stderr, "[recode-images] not written back: record 0x%llx+0x%llx %ux%u depth %u mips %u format %u dimension %u; %s\n", static_cast<unsigned long long>(held.address), static_cast<unsigned long long>(held.bytes), held.width, held.height, held.depth, held.mips, held.format, held.dimension, table.ChangeOf(*record).c_str());
        }
        totals.staleShapes++;
        if (const auto* source = Events::Shared().SourceWithoutOwner(record->key.address, record->key.bytes, record->stamp); source != nullptr) totals.dropSources[source]++;
        if (Downgrades::Watching()) Downgrades::WatchTouch(("a GPU-written record dropped at a hand-over, " + table.ChangeOf(*record)).c_str(), record->key.address, record->key.bytes);
    } else if (record->gpuNewer) {
        std::string reason = "no recorder";
        if (context.recorder != nullptr) {
            writeBackOlderFirst(context, table, record);
            if (surfaceDetiler == nullptr) surfaceDetiler = std::make_unique<Images::SurfaceDetiler>(context);
            if (surfaceDetiler->WriteBack(*context.recorder, record, reason)) reason.clear();
        }
        if (Images::WatchesRecords()) outcome += reason.empty() ? ", written back" : ", unwritten (" + reason + ")";
        if (!reason.empty()) {
            totals.writeBacksUnserved++;
            if (seen.insert("unwritten hand-over: " + reason).second) std::fprintf(stderr, "[recode-images] first record retired unwritten at a hand-over: %s\n", reason.c_str());
            if (Downgrades::Watching()) Downgrades::WatchTouch(("a GPU-written record retired unwritten at a hand-over, " + reason).c_str(), record->key.address, record->key.bytes);
        } else {
            const auto writtenAt = record->stamp;
            noteWrittenBack(record->key.address, record->key.bytes, writesBackAnyway, "hand-over write-backs");
            restampAfterWriteBack(table, record, writtenAt, false);
            totals.writeBacks++;
            totals.writeBackBytes += record->key.bytes;
            if (Downgrades::Active()) {
                WriteBackAskKey askKeyData;
                askKeyData.origin = askOrigin;
                askKeyData.writes = askWrites;
                askKeyData.programHash = Downgrades::ProgramHash(recordingProgram);
                askKeyData.recWidth = record->key.width;
                askKeyData.recHeight = record->key.height;
                askKeyData.recMips = record->key.mips;
                askKeyData.recFormat = record->key.format;
                if (askKey != nullptr) {
                    askKeyData.hasAsk = true;
                    askKeyData.askWidth = askKey->width;
                    askKeyData.askHeight = askKey->height;
                    askKeyData.askMips = askKey->mips;
                    askKeyData.askFormat = askKey->format;
                    askKeyData.delta = static_cast<std::int64_t>(askKey->address) - static_cast<std::int64_t>(record->key.address);
                    askKeyData.askBytes = askKey->bytes;
                    askKeyData.recBytes = record->key.bytes;
                }
                auto& tally = totals.writeBacksByAsk[askKeyData];
                tally.first++;
                tally.second += record->key.bytes;
            }
        }
    }
    if (watches) {
        outcome += ", asked " + handOverAsk;
        handOverAsk.clear();
    }
    if (askWrites) {
        noteOverwrittenShape(record->key, markHandedToWrite(*record));
    }
    keepRetiredSurfaceBytes(context.recorder, record);
    table.Retire(record, watches ? outcome.c_str() : "handed over to another shape");
    totals.shapesHandedOver++;
    return true;
}

inline bool DrawRecorder::writeBackOlderFirst(const Context& context, Images::SurfaceTable& table, const std::shared_ptr<Images::Surface>& record) {
    if (context.recorder == nullptr) return true;
    bool complete = true;
    for (const auto& other : table.Overlapping(record->key.address, record->key.bytes)) {
        if (other.get() == record.get() || other->retired || !other->gpuNewer || !other->mirrorStale || other->stamp >= record->stamp) continue;
        if (table.ChangedSinceWrite(*other)) continue;
        if (surfaceDetiler == nullptr) surfaceDetiler = std::make_unique<Images::SurfaceDetiler>(context);
        std::string reason;
        if (!surfaceDetiler->WriteBack(*context.recorder, other, reason)) {
            complete = false;
            continue;
        }
        const auto writtenAt = other->stamp;
        noteWrittenBack(other->key.address, other->key.bytes, false, "older-first write-backs");
        restampAfterWriteBack(table, other, writtenAt, true);
        table.MarkWrittenBack(*other);
        totals.olderWrittenBackFirst++;
    }
    return complete;
}

inline void DrawRecorder::keepColourOver(std::uint64_t begin, std::uint64_t size) {
    auto* table = Resolve::Surfaces();
    if (table == nullptr || size == 0u) return;
    for (const auto& record : table->Overlapping(begin, size)) {
        if (record->retired || !record->gpuNewer || !record->mirrorStale) continue;
        table->MarkGpuWritten(*record);
        totals.colourKeptOverDepth++;
    }
}

inline void DrawRecorder::restampAfterWriteBack(Images::SurfaceTable& table, const std::shared_ptr<Images::Surface>& record, std::uint64_t writtenAt, bool stays) {
    if (stays && !record->retired && record->gpuNewer) {
        table.MarkGpuWritten(*record);
        totals.writeBackSelfRestamps++;
    }
    for (const auto& other : table.Overlapping(record->key.address, record->key.bytes)) {
        if (other.get() == record.get() || other->retired || !other->gpuNewer || other->stamp <= writtenAt) continue;
        table.MarkGpuWritten(*other);
        totals.writeBackNewerRestamps++;
    }
}

inline void DrawRecorder::noteWrittenBack(std::uint64_t address, std::uint64_t bytes, bool beneathLive, const char* source) {
    MemoryCore::Get().NoteMirrorAhead(address, bytes);
    Downgrades::WatchTouch(beneathLive ? "a record written back beneath a live newer record" : "a record written back", address, bytes);
    if (beneathLive) return;
    const std::array written{std::pair{address, address + bytes}};
    Events::NoteRanges(written, 0, source);
}

inline std::string& DrawRecorder::lastRefusedImage() {
    static FastTls<std::string> why;
    return why.Get();
}

inline void DrawRecorder::noteRefusedImage(std::string_view why) {
    lastRefusedImage() = why;
    if (auto* table = Resolve::Surfaces(); table != nullptr) table->NoteRefused(why);
}

inline void DrawRecorder::reclaimStorageSlots(const Context& context, const TableImages* activeTable, bool allowSync) {
    storageMemos.clear();
    storageFastPtrs.fill(nullptr);
    std::vector<std::pair<const Images::Surface*, std::shared_ptr<void>>> preserved;
    if (activeTable != nullptr && !activeTable->storagePositions.empty()) {
        preserved.reserve(activeTable->storagePositions.size());
        for (const auto pos : activeTable->storagePositions) {
            if (pos >= activeTable->records.size() || activeTable->records[pos] == nullptr) continue;
            if (auto lease = activeTable->records[pos]->PeekStorageSlotOwner()) {
                preserved.emplace_back(activeTable->records[pos].get(), std::move(lease));
            }
        }
    }
    const auto completed = context.recorder != nullptr ? context.recorder->CompletedThrough() : ~std::uint64_t{0};
    TableReaper::RetiredBatch retiredBatch;
    for (auto& [key, held] : tableImages) {
        if (&held == activeTable || held.storagePositions.empty()) continue;
        const bool inFlight = context.recorder != nullptr && held.lastBatchSerial > completed;
        bool released = false;
        for (const auto pos : held.storagePositions) {
            if (pos < held.rows.size() && held.rows[pos].slot != 0u) {
                held.SetSlot(pos, 0u);
                held.tail.reset();
                released = true;
            }
            if (pos < held.records.size() && held.records[pos] != nullptr) {
                if (inFlight) retiredBatch.records.push_back(held.records.Take(pos));
                else held.records.Clear(pos);
                released = true;
            }
            if (pos < held.owners.size() && held.owners[pos] != nullptr) {
                if (inFlight) retiredBatch.owners.push_back(held.owners.Take(pos));
                else held.owners.Clear(pos);
                released = true;
            }
            if (auto block = held.ownerRuns.Take(pos)) {
                if (inFlight) retiredBatch.owners.push_back(std::move(block));
                released = true;
            }
            held.SetIndexed(pos, nullptr);
        }
        if (!released) continue;
        held.retiredPositions.clear();
        held.retiredScanAll = true;
        if (held.bound != nullptr) {
            retireMapId(held.bound->id);
            if (inFlight) retiredBatch.bounds.push_back(std::move(held.bound));
            else held.bound.reset();
        }
    }
    if (!retiredBatch.records.empty() || !retiredBatch.owners.empty() || !retiredBatch.bounds.empty()) {
        retireTableBatch(context.recorder, std::move(retiredBatch));
    }
    if (auto* surfaces = Resolve::Surfaces(); surfaces != nullptr) surfaces->ReleaseAllStorageSlotOwners();
    for (auto& [surface, lease] : preserved) surface->RestoreStorageSlotOwner(std::move(lease));
    preserved.clear();
    if (context.recorder != nullptr) {
        static_cast<void>(context.recorder->Reap());
        context.recorder->DrainDeferredReleases();
    }
    tableReaper().Flush();
    static_cast<void>(Resolve::SweepStorageHeap());
    if (allowSync && Resolve::StorageHeapPressure() && context.recorder != nullptr) {
        flushRunNotes(RecordPlans::Flush::Fallback);
        recordTargetMemo = {};
        crossPassTargets = {};
        context.recorder->Sync();
        context.recorder->DrainDeferredReleases(true);
        tableReaper().Flush();
        static_cast<void>(Resolve::SweepStorageHeap());
    }
}

}

}
