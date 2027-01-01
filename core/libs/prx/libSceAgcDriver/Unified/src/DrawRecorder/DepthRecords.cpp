#include "prx/libSceAgcDriver/Unified/src/DrawRecorder/Recorder.hpp"

namespace AgcDriver::Unified::Record {

namespace {

inline std::uint32_t DrawRecorder::fragmentOutputs(std::span<const Graphics::CompiledShader> shaders) {
    std::uint32_t mask = 0;
    for (const auto& shader : shaders) {
        if (shader.stage != ShaderRecompiler::ShaderStage::Fragment) continue;
        const auto hash = shader.program->spirv.ContentHash();
        const std::pair key{hash.low, hash.high};
        auto found = outputs.find(key);
        if (found == outputs.end()) found = outputs.emplace(key, Bindings::OutputLocations(shader.program->spirv.Words())).first;
        mask |= found->second;
    }
    return mask;
}

inline void DrawRecorder::prepareDepth(const Context& context, Graphics::Recorder& recorder, const std::shared_ptr<Images::DepthRecord>& record, const Graphics::DepthTarget& target, std::uint64_t program) {
    startDepth(context, recorder, record, target, program);
    if (record != nullptr && record->CurrentLayout() != VK_IMAGE_LAYOUT_UNDEFINED && record->CurrentLayout() != VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL) {
        noteDepthInAttachmentLayout(record);
    }
    if (target.htileAddress == 0u) return;
    const bool gpuWritten = record->TakeGpuHtileWrite();
    if (!gpuWritten && !record->HtileSaysCleared()) return;
    const auto bytes = record->HtileBytes();
    RouteMemory::OwnedSpan span;
    const bool served = RouteMemory::ServeOwned(context, target.htileAddress, bytes, &span) && span.handle != 0u && target.htileAddress >= span.origin;
    std::string reason = served ? "" : "HTILE memory not resident";
    if (served) {
        const auto commands = recorder.Commands();
        std::vector<std::shared_ptr<void>> kept;
        const std::array<std::pair<std::uint64_t, std::uint64_t>, 1> tiles{{{target.htileAddress, target.htileAddress + bytes}}};
        RouteMemory::AwaitPublishesOver(tiles);
        if (RouteMemory::RecordPendingUploads(commands, kept) != 0u) {
            for (auto& object : kept) recorder.Keep(std::move(object));
        }
    }
    const auto buffer = reinterpret_cast<VkBuffer>(static_cast<std::uintptr_t>(span.handle));
    if (gpuWritten && served) {
        if (htileClears == nullptr) htileClears = std::make_unique<Images::HtileClears>(context);
        const Images::HtileClear clear{buffer, target.htileAddress - span.origin, bytes, target.htileStencil, target.clearDepth, target.clearStencil};
        if (htileClears->Apply(recorder, record, clear, reason)) {
            totals.depthGpuHtileClears++;
            if (seen.insert("htile clear checked").second) std::fprintf(stderr, "[recode-depth] first GPU write over HTILE checked for a clear: record 0x%llx htile 0x%llx+0x%llx stencil in tiles %d clear %g/%u\n", static_cast<unsigned long long>(record->Key().address), static_cast<unsigned long long>(target.htileAddress), static_cast<unsigned long long>(bytes), target.htileStencil ? 1 : 0, static_cast<double>(target.clearDepth), static_cast<unsigned>(target.clearStencil));
            record->SetHtileSaysCleared(true);
            noteDepthInAttachmentLayout(record);
        }
    }
    if (!reason.empty()) {
        record->BlockExpand();
        if (gpuWritten) totals.depthGpuHtileRefusals++;
        else totals.depthHtileExpandRefusals++;
        if (seen.insert("htile clear: " + reason).second) std::fprintf(stderr, "[recode-depth] first refused HTILE %s: %s (record 0x%llx htile 0x%llx+0x%llx)\n", gpuWritten ? "clear" : "expansion", reason.c_str(), static_cast<unsigned long long>(record->Key().address), static_cast<unsigned long long>(target.htileAddress), static_cast<unsigned long long>(bytes));
        if (gpuWritten && Downgrades::Active() && program != 0u) {
            char detail[160];
            std::snprintf(detail, sizeof(detail), "GPU write over HTILE 0x%llx not applied to its depth record: %s", static_cast<unsigned long long>(target.htileAddress), reason.c_str());
            Downgrades::Note(program, Downgrades::Kind::HtileClearRefused, 8u, detail);
        }
    }
    if (!served || !record->HtileSaysCleared()) return;
    const auto commands = recorder.Commands();
    context.Resolved(&Graphics::DeviceFunctions::cmdFillBuffer, "vkCmdFillBuffer")(commands, buffer, target.htileAddress - span.origin, bytes, Images::ExpandedHtileWord(target.htileStencil));
    Graphics::RecordMemoryBarrier(context, commands, VK_PIPELINE_STAGE_TRANSFER_BIT, GuestShaderStages(context) | VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT);
    noteWrittenBack(target.htileAddress, bytes, false, "HTILE write-backs");
    record->SetHtileSaysCleared(false);
    totals.depthHtileExpanded++;
}

inline bool DrawRecorder::seedFromPredecessors(const Context& context, Graphics::Recorder& recorder, const std::shared_ptr<Images::DepthRecord>& record) {
    const auto predecessors = record->TakePredecessors();
    if (predecessors.empty()) return false;
    if (surfaceDetiler == nullptr) surfaceDetiler = std::make_unique<Images::SurfaceDetiler>(context);
    std::string reason;
    for (const auto& previous : predecessors) {
        const auto unsaved = previous->TakeDrawnIn(unsavedPlanes(*previous, previous->Aspects()));
        if (unsaved == 0u) continue;
        std::vector<std::pair<std::uint64_t, std::uint64_t>> written;
        if (!surfaceDetiler->WriteBackDepth(recorder, previous, written, reason, unsaved)) {
            reason = "writing back the superseded record: " + reason;
            break;
        }
        for (const auto& [begin, size] : written) {
            noteWrittenBack(begin, size, false, "depth write-backs for readers");
            keepColourOver(begin, size);
        }
    }
    if (reason.empty() && surfaceDetiler->SeedDepth(recorder, record, reason)) {
        if (totals.depthSupersedeSeeds++ == 0u) std::fprintf(stderr, "[recode-depth] first record seeded from the record it superseded: 0x%llx from %zu records\n", static_cast<unsigned long long>(record->Key().address), predecessors.size());
        static_cast<void>(record->TakeHtileWrite());
        static_cast<void>(record->TakePlaneWrite());
        record->SetHtileSaysCleared(false);
        return true;
    }
    record->BlockExpand();
    totals.depthSeedRefusals++;
    if (seen.insert("supersede seed: " + reason).second) std::fprintf(stderr, "[recode-depth] first refused seed from a superseded record: %s (record 0x%llx)\n", reason.c_str(), static_cast<unsigned long long>(record->Key().address));
    return false;
}

inline void DrawRecorder::writeBackStaleForDepth(const Context& context, Images::DepthRecord& record, VkImageAspectFlags aspectMask) {
    auto* table = Resolve::Surfaces();
    if (table == nullptr || context.recorder == nullptr) return;
    std::vector<std::pair<std::uint64_t, std::uint64_t>> planeRanges;
    if ((aspectMask & VK_IMAGE_ASPECT_DEPTH_BIT) != 0u && (record.Aspects() & VK_IMAGE_ASPECT_DEPTH_BIT) != 0u && record.PlaneBytes() != 0u) {
        planeRanges.emplace_back(record.Key().address, record.PlaneBytes());
    }
    if ((aspectMask & VK_IMAGE_ASPECT_STENCIL_BIT) != 0u && (record.Aspects() & VK_IMAGE_ASPECT_STENCIL_BIT) != 0u && record.Key().stencilAddress != 0u && record.StencilBytes() != 0u) {
        planeRanges.emplace_back(record.Key().stencilAddress, record.StencilBytes());
    }
    if (planeRanges.empty()) return;
    const StartingDepth starting(startingDepth, record);
    if (!pendingGhosts.empty()) flushPendingGhostsIn(context, *context.recorder, planeRanges, 3u);
    for (const auto& surface : table->StaleOverlappingIn(planeRanges)) {
        if (surface->retired) continue;
        if (table->ChangedSinceWrite(*surface)) {
            table->MarkWrittenBack(*surface);
            totals.readerStale++;
            continue;
        }
        applyMetadataClear(context, surface, 0u);
        if (!writeBackOlderFirst(context, *table, surface)) record.BlockExpand();
        if (surfaceDetiler == nullptr) surfaceDetiler = std::make_unique<Images::SurfaceDetiler>(context);
        std::string reason;
        if (!surfaceDetiler->WriteBack(*context.recorder, surface, reason)) {
            record.BlockExpand();
            totals.readerWriteBackRefusals++;
            continue;
        }
        const auto writtenAt = surface->stamp;
        noteWrittenBack(surface->key.address, surface->key.bytes, false, "depth seed write-backs");
        restampAfterWriteBack(*table, surface, writtenAt, true);
        table->MarkWrittenBack(*surface);
        totals.readerWriteBacks++;
        totals.readerWriteBackBytes += surface->key.bytes;
    }
}

inline void DrawRecorder::retireSurfacesUnderDepthWrite(const Context& context, const Images::DepthRecord& record, VkImageAspectFlags aspectMask) {
    auto* table = Resolve::Surfaces();
    if (table == nullptr) return;
    std::array<std::pair<std::uint64_t, std::uint64_t>, 2> planeRanges{};
    std::size_t rangeCount = 0;
    if ((aspectMask & VK_IMAGE_ASPECT_DEPTH_BIT) != 0u && (record.Aspects() & VK_IMAGE_ASPECT_DEPTH_BIT) != 0u && record.PlaneBytes() != 0u) {
        planeRanges[rangeCount++] = {record.Key().address, record.PlaneBytes()};
    }
    if ((aspectMask & VK_IMAGE_ASPECT_STENCIL_BIT) != 0u && (record.Aspects() & VK_IMAGE_ASPECT_STENCIL_BIT) != 0u && record.Key().stencilAddress != 0u && record.StencilBytes() != 0u) {
        planeRanges[rangeCount++] = {record.Key().stencilAddress, record.StencilBytes()};
    }
    const StartingDepth starting(startingDepth, record);
    if (rangeCount != 0u && !pendingGhosts.empty()) {
        clobberPendingGhosts(std::span<const std::pair<std::uint64_t, std::uint64_t>>(planeRanges.data(), rangeCount));
    }
    const auto creations = table->Creations();
    const auto memoSlot = static_cast<std::size_t>((reinterpret_cast<std::uintptr_t>(&record) * 0x9e3779b97f4a7c15ull) >> 61u);
    auto& memo = depthRetireMemos[memoSlot];
    const auto keyBytes = record.PlaneBytes() + (record.Key().stencilAddress != 0u ? record.StencilBytes() : 0u);
    const bool surfacesChecked = memo.record == &record && memo.address == record.Key().address && memo.bytes == keyBytes && (memo.aspects & aspectMask) == aspectMask && memo.surfaceCreations == creations;
    for (std::size_t index = 0; index < rangeCount; ++index) {
        const auto [begin, bytes] = planeRanges[index];
        static_cast<void>(Events::GpuWrites().Note(begin, bytes, 0u));
        static_cast<void>(Events::Shared().Note(begin, bytes, 0u, "depth target write"));
        if (surfacesChecked) continue;
        for (const auto& other : table->Overlapping(begin, bytes)) {
            if (other == nullptr || other->retired) continue;
            const bool covered = begin <= other->key.address && other->key.address + other->key.bytes <= begin + bytes;
            if (other->mirrorStale && !covered) {
                std::string why;
                askOrigin = "depth write";
                askWrites = true;
                static_cast<void>(handOverShape(context, *table, other));
            } else {
                keepRetiredSurfaceBytes(context.recorder, other);
                table->Retire(other, "depth target write");
            }
        }
    }
    if (!surfacesChecked && table->Creations() == creations) {
        if (memo.record == &record && memo.address == record.Key().address && memo.bytes == keyBytes && memo.surfaceCreations == creations) {
            memo.aspects |= aspectMask;
        } else {
            memo = {&record, record.Key().address, keyBytes, aspectMask, creations};
        }
    }
}

inline std::array<std::pair<std::uint64_t, std::uint64_t>, 2> DrawRecorder::planeRangesOf(const Images::DepthRecord& record) {
    const auto& key = record.Key();
    return {{{key.address, record.PlaneBytes()}, {key.stencilAddress, key.stencilAddress != 0u ? record.StencilBytes() : std::uint64_t{0}}}};
}

inline void DrawRecorder::takePlaneWrites(Images::DepthRecord& record) {
    constexpr std::array<VkImageAspectFlags, 2> planes{VK_IMAGE_ASPECT_DEPTH_BIT, VK_IMAGE_ASPECT_STENCIL_BIT};
    const auto ranges = planeRangesOf(record);
    for (std::size_t plane = 0; plane < ranges.size(); ++plane) {
        const auto [address, bytes] = ranges[plane];
        if (bytes == 0u || chainClean(address, bytes)) continue;
        if (RouteMemory::TakeCpuWritesIn(address, bytes)) record.NotePlaneWrites(planes[plane]);
    }
}

inline void DrawRecorder::startDepth(const Context& context, Graphics::Recorder& recorder, const std::shared_ptr<Images::DepthRecord>& record, const Graphics::DepthTarget& target, std::uint64_t program) {
    const bool fresh = !record->Initialized();
    if (fresh) {
        for (const auto& previous : record->Predecessors()) takePlaneWrites(*previous);
        startPlaneContent(*record);
    } else {
        takePlaneWrites(*record);
    }
    if (fresh && seedFromPredecessors(context, recorder, record)) return;
    const bool htileWritten = record->TakeHtileWrite();
    const bool stencilReturns = record->StencilMoved();
    const VkImageAspectFlags writtenAspects = record->TakePlaneWrites();
    if (stencilReturns) Images::Depths().NoteStencilReturned();
    const bool planeWritten = writtenAspects != 0u;
    if (!fresh && !htileWritten && !planeWritten) return;
    const bool stencil = (record->Aspects() & VK_IMAGE_ASPECT_STENCIL_BIT) != 0u;
    const auto htile = htileWritten && target.htileAddress != 0u ? Images::ReadHtile(target.htileAddress, record->HtileBytes(), target.htileDepthOnly, stencil, target.clearDepth) : Images::HtileState::Written;
    if (htileWritten) {
        if (htile == Images::HtileState::Cleared) {
            if (context.graphicsPipelineLibrary) record->SetPendingClear(target.clearDepth, target.clearStencil);
            else record->Initialize(recorder.Commands(), target.clearDepth, target.clearStencil);
            record->SetHtileSaysCleared(true);
            Images::Depths().NoteCleared();
            retireSurfacesUnderDepthWrite(context, *record, record->Aspects());
            totals.depthHtileClears++;
        } else {
            totals.depthHtileOther++;
        }
    }
    if (!fresh) {
        const VkImageAspectFlags reseedAspects = (htileWritten && htile == Images::HtileState::Cleared) ? 0u : writtenAspects;
        if (reseedAspects == 0u) return;
        writeBackStaleForDepth(context, *record, reseedAspects);
        if (surfaceDetiler == nullptr) surfaceDetiler = std::make_unique<Images::SurfaceDetiler>(context);
        std::string refusal;
        if (surfaceDetiler->SeedDepth(recorder, record, refusal, reseedAspects)) {
            if (totals.depthReseeds++ == 0u && seen.insert("depth reseed").second) std::fprintf(stderr, "[recode-depth] first record seeded again after a CPU write into its planes: 0x%llx %ux%u format %d\n", static_cast<unsigned long long>(record->Key().address), record->Key().width, record->Key().height, static_cast<int>(record->Key().format));
            return;
        }
        record->BlockExpand();
        totals.depthSeedRefusals++;
        if (seen.insert("depth reseed: " + refusal).second) std::fprintf(stderr, "[recode-depth] first refused seed after a CPU write: %s (record 0x%llx %ux%u format %d)\n", refusal.c_str(), static_cast<unsigned long long>(record->Key().address), record->Key().width, record->Key().height, static_cast<int>(record->Key().format));
        if (Downgrades::Active() && program != 0u) {
            char detail[160];
            std::snprintf(detail, sizeof(detail), "depth record 0x%llx kept its content after a CPU write into its planes: %s", static_cast<unsigned long long>(record->Key().address), refusal.c_str());
            Downgrades::Note(program, Downgrades::Kind::DepthSeedRefused, 8u, detail);
        }
        return;
    }
    if (htile != Images::HtileState::Written) {
        if (context.graphicsPipelineLibrary) record->SetPendingClear(target.clearDepth, target.clearStencil);
        else record->Initialize(recorder.Commands(), target.clearDepth, target.clearStencil);
        record->SetHtileSaysCleared(htile == Images::HtileState::Cleared);
        Images::Depths().NoteCleared();
        retireSurfacesUnderDepthWrite(context, *record, record->Aspects());
        return;
    }
    writeBackStaleForDepth(context, *record, record->Aspects());
    if (surfaceDetiler == nullptr) surfaceDetiler = std::make_unique<Images::SurfaceDetiler>(context);
    std::string reason;
    if (surfaceDetiler->SeedDepth(recorder, record, reason)) {
        totals.depthSeeds++;
        return;
    }
    record->BlockExpand();
    totals.depthSeedRefusals++;
    if (seen.insert("depth seed: " + reason).second) std::fprintf(stderr, "[recode-depth] first refused seed from memory: %s (record 0x%llx %ux%u format %d)\n", reason.c_str(), static_cast<unsigned long long>(record->Key().address), record->Key().width, record->Key().height, static_cast<int>(record->Key().format));
    if (Downgrades::Active() && program != 0u) {
        char detail[160];
        std::snprintf(detail, sizeof(detail), "depth record 0x%llx started from its clear value, not memory: %s", static_cast<unsigned long long>(record->Key().address), reason.c_str());
        Downgrades::Note(program, Downgrades::Kind::DepthSeedRefused, 8u, detail);
    }
    if (context.graphicsPipelineLibrary) record->SetPendingClear(target.clearDepth, target.clearStencil);
    else record->Initialize(recorder.Commands(), target.clearDepth, target.clearStencil);
    Images::Depths().NoteCleared();
    retireSurfacesUnderDepthWrite(context, *record, record->Aspects());
}

inline VkImageAspectFlags DrawRecorder::unsavedPlanes(Images::DepthRecord& record, VkImageAspectFlags planes) {
    const auto drawn = record.Initialized() ? record.DrawnIn(planes) : VkImageAspectFlags{0};
    if (drawn == 0u) return 0u;
    takePlaneWrites(record);
    const auto unsaved = record.UnsavedIn(planes);
    if (unsaved != drawn) totals.depthPlanesReplaced++;
    return unsaved;
}

inline void DrawRecorder::writeBackDepthRecords(const Context& context, const std::vector<std::shared_ptr<Images::DepthRecord>>& records, std::uint64_t address, std::uint64_t bytes) {
    if (records.empty()) return;
    totals.depthBufferReads++;
    if (seen.insert("depth buffer read").second) std::fprintf(stderr, "[recode-depth] first buffer read of depth record memory: 0x%llx+0x%llx\n", static_cast<unsigned long long>(address), static_cast<unsigned long long>(bytes));
    for (const auto& record : records) {
        const auto unsaved = record->TakeDrawnIn(unsavedPlanes(*record, record->Aspects()));
        if (unsaved == 0u) continue;
        if (surfaceDetiler == nullptr) surfaceDetiler = std::make_unique<Images::SurfaceDetiler>(context);
        std::vector<std::pair<std::uint64_t, std::uint64_t>> written;
        std::string reason;
        if (!surfaceDetiler->WriteBackDepth(*context.recorder, record, written, reason, unsaved)) {
            record->MarkDrawn(unsaved);
            totals.depthWriteBackRefusals++;
            if (seen.insert("depth write-back: " + reason).second) std::fprintf(stderr, "[recode-depth] first refused depth write-back: %s (record 0x%llx %ux%u format %d swizzle %u)\n", reason.c_str(), static_cast<unsigned long long>(record->Key().address), record->Key().width, record->Key().height, static_cast<int>(record->Key().format), record->Swizzle());
            continue;
        }
        if (totals.depthWriteBacks++ == 0u) std::fprintf(stderr, "[recode-depth] first depth write-back: record 0x%llx %ux%u format %d pipe-bank xor %u, %zu planes\n", static_cast<unsigned long long>(record->Key().address), record->Key().width, record->Key().height, static_cast<int>(record->Key().format), record->PipeBankXor(), written.size());
        for (const auto& [begin, size] : written) {
            noteWrittenBack(begin, size, false, "depth write-backs for writers");
            keepColourOver(begin, size);
        }
    }
}

inline void DrawRecorder::ensureDepthSnapshot(std::uint64_t generation) {
    if (depthPrimaryGeneration == generation) return;
    Images::Depths().SnapshotPrimary(depthSnapshotScratch);
    depthPrimaryAddresses.clear();
    for (const auto& entry : depthSnapshotScratch) {
        if (entry.address != 0u) depthPrimaryAddresses.push_back(entry.address);
        if (entry.stencilAddress != 0u) depthPrimaryAddresses.push_back(entry.stencilAddress);
    }
    depthPrimaryGeneration = generation;
}

}

}
