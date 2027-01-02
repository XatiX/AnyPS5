#include "prx/libSceAgcDriver/Unified/src/DrawRecorder/Recorder.hpp"

namespace AgcDriver::Unified::Record {

namespace {

inline void DrawRecorder::noteMetadataWritesRanges(std::span<const std::pair<std::uint64_t, std::uint64_t>> writes) {
    if (writes.empty()) return;
    if (metadataClears != nullptr) metadataClears->NoteWrites(writes);
    if (Images::Depths().NoteGpuHtileWritesIn(writes) != 0u) {
    }
}

inline void DrawRecorder::noteMetadataWrites(const Resolve::ResolvedDraw& work) {
    auto& writes = metadataWritesScratch;
    writes.clear();
    for (std::size_t index = 0; index < work.uses.size() && index < work.imageBegin; ++index) {
        const auto& use = work.uses[index];
        if (!use.write || use.size == 0u || (index >= work.targetBegin && index < work.targetEnd)) continue;
        writes.emplace_back(use.address, use.size);
    }
    noteMetadataWritesRanges(writes);
}

inline bool DrawRecorder::noteMetadataPlace(const std::shared_ptr<Images::Surface>& record, std::span<const std::uint32_t, 8> words) {
    if (metadataClears == nullptr || record == nullptr || Images::MetadataAccessOf(words) != Images::MetadataAccess::Compressed || ShaderRecompiler::GcnGuestShaders()) return false;
    const auto place = Images::MetadataPlaceOf(words);
    if (place.surface != record->key.address || metadataClears->PlaceIsSettled(place.surface, record->key.bytes, place.metadata)) return false;
    Images::MetadataShape shape;
    if (const auto* vulkan = dynamic_cast<const Images::VulkanSurface*>(record->device.get()); vulkan != nullptr && !vulkan->Compressed() && record->key.mips <= 1u) {
        shape = {vulkan->Format(), Graphics::BytesPerElement(vulkan->Resource().format), ((words[6] >> 22u) & 1u) != 0u};
    }
    return metadataClears->NotePlace(place.surface, record->key.bytes, place.metadata, shape);
}

inline void DrawRecorder::applyMetadataClear(const Context& context, const std::shared_ptr<Images::Surface>& record, std::uint64_t program, Images::MetadataAccess access) {
    if (metadataClears == nullptr || !metadataClears->AnyPending() || record == nullptr || context.recorder == nullptr || !metadataClears->Pending(record->key.address, record->key.bytes)) return;
    if (Images::ClearIsStale(record->rawWritten, access)) {
        if (Images::WatchesRecords()) Images::WatchRecord("metadata clear left to the next target", *record, std::to_string(program));
        metadataClears->Forget(record->key.address);
        totals.staleMetadataClears++;
        return;
    }
    if (metadataClears->PrecedesContent(record->key.address, record->contentClock)) {
        if (Images::WatchesRecords()) Images::WatchRecord("metadata clear older than the content", *record, std::to_string(program));
        metadataClears->LeaveToOthers(record->key.address);
        totals.outdatedMetadataClears++;
        return;
    }
    if (Images::WatchesRecords()) Images::WatchRecord("metadata clear pending", *record, std::to_string(program));
    auto* vulkan = dynamic_cast<Images::VulkanSurface*>(record->device.get());
    auto* table = Resolve::Surfaces();
    if (vulkan == nullptr || table == nullptr) return;
    if (!vulkan->SupportsStorage() && !metadataClears->CanApplyOptimal(record->key.address, *vulkan)) {
        promoteSurfaceToStorage(context, record, 0u);
        vulkan = dynamic_cast<Images::VulkanSurface*>(record->device.get());
        if (vulkan == nullptr) return;
    }
    if (vulkan->PendingClear()) vulkan->FlushPendingClear(context.recorder->Commands());
    if (surfaceDetiler != nullptr) surfaceDetiler->FlushWriteBackBatch(*context.recorder);
    if (record->state != Images::State::Ready || record->refreshing) metadataClears->ExpandSingleIfPending(*context.recorder, record->key.address, *vulkan);
    drainSurfaces(context, *context.recorder);
    std::string reason;
    const bool applied = metadataClears->Apply(*context.recorder, record->key.address, *vulkan, reason);
    if (Images::WatchesRecords()) Images::WatchRecord(applied ? "metadata clear applied" : "metadata clear not applied", *record, reason);
    for (const auto& [begin, size] : metadataClears->TakeExpanded()) noteWrittenBack(begin, size, false, "metadata expansions");
    if (applied || !reason.empty()) {
        context.recorder->Keep(record->device);
        context.recorder->Keep(record);
    }
    if (applied) {
        if (vulkan->OptimalLayout() && vulkan->CurrentLayout() != VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL) {
            noteColorInAttachmentLayout(record);
        }
        markRecordWritten(*context.recorder, *table, *record);
        record->contentClock = Images::MetadataClears::Clock();
        totals.metadataClears++;
        return;
    }
    if (reason.empty()) return;
    if (seen.insert("metadata clear: " + reason).second) std::fprintf(stderr, "[recode-metadata] first refused clear: %s (record 0x%llx %ux%u format %u)\n", reason.c_str(), static_cast<unsigned long long>(record->key.address), record->key.width, record->key.height, record->key.format);
    if (Downgrades::Active() && program != 0u) {
        char detail[160];
        std::snprintf(detail, sizeof(detail), "fast clear of record 0x%llx not applied: %s", static_cast<unsigned long long>(record->key.address), reason.c_str());
        Downgrades::Note(program, Downgrades::Kind::MetadataClearRefused, 0u, detail);
    }
}

inline bool DrawRecorder::writeBackForReaders(const Context& context, const Resolve::ResolvedDraw& work, bool collectWriters, bool notesMetadata) {
    auto* table = Resolve::Surfaces();
    const bool active = table != nullptr && context.recorder != nullptr;
    if (!active) {
        if (notesMetadata) noteMetadataWrites(work);
        return false;
    }
    auto& readerRanges = readerRangesScratch;
    readerRanges.clear();
    const auto limit = std::min(work.uses.size(), static_cast<std::size_t>(work.imageBegin));
    readerRanges.reserve(limit);
    const bool wantWriters = collectWriters;
    auto& writerRanges = writerRangesScratch;
    writerRanges.clear();
    for (std::size_t index = 0; index < limit; ++index) {
        const auto& use = work.uses[index];
        if (use.size == 0u || (index >= work.targetBegin && index < work.targetEnd)) continue;
        if (use.write) {
            writerRanges.emplace_back(use.address, use.size);
        } else {
            readerRanges.emplace_back(use.address, use.size);
        }
    }
    if (notesMetadata && !writerRanges.empty()) noteMetadataWritesRanges(writerRanges);
    if (!readerRanges.empty()) {
        const auto depthRecords = Images::Depths().OverlappingIn(readerRanges);
        if (!depthRecords.empty()) writeBackDepthRecords(context, depthRecords, depthRecords.front()->Key().address, 0u);
    }
    if (!pendingGhosts.empty()) {
        std::uint64_t unattributedProgram = 0u;
        bool anyUnattributedAccess = !work.complete;
        bool anyBindlessRead = false;
        for (const auto& stage : work.stages) {
            const auto access = shaderUnattributedBdaAccess(stage);
            if (access.reads || access.stores) {
                anyUnattributedAccess = true;
                unattributedProgram = Downgrades::ProgramHash(stage.program.codeAddress);
                if (Downgrades::Active()) {
                    char key[64];
                    std::snprintf(key, sizeof(key), "unattr:%016llx", static_cast<unsigned long long>(unattributedProgram));
                    if (seen.insert(key).second) {
                        const auto* variant = stage.program.variant.get();
                        const auto* plan = stage.program.capture != nullptr ? stage.program.capture->plan.get() : nullptr;
                        const std::uint32_t kbDword = variant != nullptr ? variant->info.bindings.KnownBufferDword() : 0u;
                        const std::uint32_t kbCount = variant != nullptr ? variant->info.bindings.knownBufferCount : 0u;
                        const auto guestBases = variant != nullptr ? Unified::CollectKnownBufferGuestBases(variant->info, plan) : std::vector<Unified::KnownBufferGuestBase>{};
                        const auto analysis = stage.program.result != nullptr ? Unified::ShaderAnalyzeKnownBuffers(stage.program.result->spirv, kbDword, kbCount, guestBases) : Unified::SpirvKnownBufferAnalysis{};
                        std::size_t missingCount = 0u;
                        std::size_t firstMissing = 0u;
                        for (std::size_t i = 0; i < stage.knownBuffers.size(); ++i) {
                            if (!stage.knownBuffers[i].empty && (stage.knownBuffers[i].address == 0u || stage.knownBuffers[i].bytes == 0u)) {
                                if (missingCount == 0u) firstMissing = i;
                                ++missingCount;
                            }
                        }
                        std::fprintf(stderr, "[recode-unattr-bda] %016llx spv(r=%d s=%d b=%d rMask=0x%llx sMask=0x%llx) kb=%u stageKb=%zu missing=%zu(first=%zu) acc(r=%d s=%d b=%d)\n", static_cast<unsigned long long>(unattributedProgram), analysis.unattributedRead ? 1 : 0, analysis.unattributedStore ? 1 : 0, analysis.bindlessDescriptorRead ? 1 : 0, static_cast<unsigned long long>(analysis.readMask), static_cast<unsigned long long>(analysis.storedMask), kbCount, stage.knownBuffers.size(), missingCount, firstMissing, access.reads ? 1 : 0, access.stores ? 1 : 0, access.bindlessRead ? 1 : 0);
                    }
                }
                break;
            }
            if (access.bindlessRead) {
                anyBindlessRead = true;
                if (unattributedProgram == 0u) unattributedProgram = Downgrades::ProgramHash(stage.program.codeAddress);
            }
        }
        if (anyUnattributedAccess) {
            const auto beforeCount = totals.pendingGhostsFlushCount[0];
            const auto beforeBytes = totals.pendingGhostsFlushBytes[0];
            static_cast<void>(flushAllPendingGhosts(context, *context.recorder, 0u));
            const auto addedCount = totals.pendingGhostsFlushCount[0] - beforeCount;
            const auto addedBytes = totals.pendingGhostsFlushBytes[0] - beforeBytes;
            if (addedCount != 0u) {
                auto& entry = totals.pendingGhostsUnattributedPrograms[unattributedProgram];
                entry.first += addedCount;
                entry.second += addedBytes;
            }
        } else {
            if (!readerRanges.empty()) flushPendingGhostsIn(context, *context.recorder, readerRanges, 1u);
            if (!work.decodeReads.empty() && !pendingGhosts.empty()) flushPendingGhostsIn(context, *context.recorder, work.decodeReads, 1u);
            if (anyBindlessRead && !pendingGhosts.empty()) {
                if (const auto* gpuTable = GpuImages::Installed(); gpuTable != nullptr) {
                    flushPendingGhostsOverlappingGpuImages(context, *context.recorder, *gpuTable, 1u);
                } else {
                    static_cast<void>(flushAllPendingGhosts(context, *context.recorder, 0u));
                }
            }
        }
    }
    if (readerRanges.empty() || !table->OccupiedIn(readerRanges)) return wantWriters;
    const auto staleRecords = table->StaleOverlappingIn(readerRanges);
    if (staleRecords.empty()) return wantWriters;
    for (const auto& record : staleRecords) {
        if (record->retired || table->ChangedSinceWrite(*record)) continue;
        applyMetadataClear(context, record, 0u);
    }
    if (surfaceDetiler == nullptr) surfaceDetiler = std::make_unique<Images::SurfaceDetiler>(context);
    Images::SurfaceDetiler::WriteBackScope wbScope(surfaceDetiler.get(), context.recorder);
    for (const auto& record : staleRecords) {
        if (record->retired) continue;
        if (table->ChangedSinceWrite(*record)) {
            table->MarkWrittenBack(*record);
            totals.readerStale++;
            continue;
        }
        writeBackOlderFirst(context, *table, record);
        std::string reason;
        if (!surfaceDetiler->WriteBack(*context.recorder, record, reason)) {
            totals.readerWriteBackRefusals++;
            if (seen.insert("reader write-back: " + reason).second) std::fprintf(stderr, "[recode-record] first refused write-back for a buffer reader: %s\n", reason.c_str());
            continue;
        }
        const auto writtenAt = record->stamp;
        noteWrittenBack(record->key.address, record->key.bytes, false, "reader write-backs");
        restampAfterWriteBack(*table, record, writtenAt, true);
        table->MarkWrittenBack(*record);
        totals.readerWriteBacks++;
        totals.readerWriteBackBytes += record->key.bytes;
    }
    return wantWriters;
}

inline void DrawRecorder::handOverForWriters(const Context& context, const Resolve::ResolvedDraw& work, bool writersReady) {
    auto* table = Resolve::Surfaces();
    if (table == nullptr || context.recorder == nullptr) return;
    auto& writerRanges = writerRangesScratch;
    if (!writersReady) {
        writerRanges.clear();
        for (std::size_t index = 0; index < work.uses.size() && index < work.imageBegin; ++index) {
            const auto& use = work.uses[index];
            if (!use.write || use.size == 0u || (index >= work.targetBegin && index < work.targetEnd)) continue;
            writerRanges.emplace_back(use.address, use.size);
        }
    }
    if (writerRanges.empty()) return;
    const bool directDispatch = work.operation.kind == OpKind::Dispatch;
    if (!pendingGhosts.empty()) {
        std::vector<std::pair<std::uint64_t, std::uint64_t>> flushRanges;
        std::vector<std::pair<std::uint64_t, std::uint64_t>> writeOnlyClobbers;
        for (std::size_t index = 0; index < work.uses.size() && index < work.imageBegin; ++index) {
            const auto& use = work.uses[index];
            if (!use.write || use.size == 0u || (index >= work.targetBegin && index < work.targetEnd)) continue;
            if (directDispatch && use.writeOnly) writeOnlyClobbers.emplace_back(use.address, use.size);
            else flushRanges.emplace_back(use.address, use.size);
        }
        for (const auto& [readBegin, readBytes] : work.decodeReads) {
            if (readBytes != 0u) flushRanges.emplace_back(readBegin, readBytes);
        }
        if (!flushRanges.empty()) flushPendingGhostsIn(context, *context.recorder, flushRanges, 2u);
        if (!writeOnlyClobbers.empty()) clobberPendingGhostsBounded(context, *context.recorder, writeOnlyClobbers);
    }
    const auto depthRecords = Images::Depths().OverlappingAspectsIn(writerRanges);
    if (!depthRecords.empty()) {
        for (const auto& [record, aspectMask] : depthRecords) {
            const auto unsaved = unsavedPlanes(*record, aspectMask);
            if (unsaved != 0u) {
                if (surfaceDetiler == nullptr) surfaceDetiler = std::make_unique<Images::SurfaceDetiler>(context);
                std::vector<std::pair<std::uint64_t, std::uint64_t>> written;
                std::string reason;
                if (surfaceDetiler->WriteBackDepth(*context.recorder, record, written, reason, unsaved)) {
                    static_cast<void>(record->TakeDrawnIn(unsaved));
                    totals.depthWriteBacks++;
                    totals.depthWriterHandOvers++;
                    for (const auto& [begin, size] : written) {
                        noteWrittenBack(begin, size, false, "depth write-backs for writers");
                        keepColourOver(begin, size);
                    }
                } else {
                    totals.depthWriteBackRefusals++;
                }
            }
            record->NotePlaneWrites(aspectMask);
        }
    }
    if (!table->OccupiedIn(writerRanges)) return;
    const auto gpuNewerOverlapping = table->GpuNewerOverlappingIn(writerRanges);
    if (gpuNewerOverlapping.size() > 1u && surfaceDetiler == nullptr) surfaceDetiler = std::make_unique<Images::SurfaceDetiler>(context);
    Images::SurfaceDetiler::WriteBackScope wbScope(gpuNewerOverlapping.size() > 1u ? surfaceDetiler.get() : nullptr, context.recorder);
    for (const auto& record : gpuNewerOverlapping) {
        if (Downgrades::Active() && !work.stages.empty()) {
            ShapeHandOverKey handOverKey;
            handOverKey.bufferWrite = true;
            handOverKey.programHash = Downgrades::ProgramHash(work.stages.back().program.codeAddress);
            handOverKey.address = record->key.address;
            handOverKey.bytes = record->key.bytes;
            handOverKey.heldWidth = record->key.width;
            handOverKey.heldHeight = record->key.height;
            handOverKey.heldDepth = record->key.depth;
            handOverKey.heldMips = record->key.mips;
            handOverKey.heldFormat = record->key.format;
            totals.shapeHandOvers[handOverKey]++;
        }
        std::string why;
        if (Images::WatchesRecords()) handOverAsk = "buffer write by " + std::to_string(Downgrades::ProgramHash(recordingProgram));
        askOrigin = "buffer write";
        askWrites = true;
        const auto recBegin = record->key.address;
        const auto recEnd = recBegin + record->key.bytes;
        const auto maxCoverBytes = std::max(record->key.bytes * 2u, record->key.bytes + 65536u);
        bool writeOnlyCovered = directDispatch && work.uses.size() == 1u && work.uses[0].write && writerRanges.size() == 1u && writerRanges[0].first <= recBegin && writerRanges[0].first + writerRanges[0].second >= recEnd;
        if (writeOnlyCovered) {
            for (const auto& [readBegin, readBytes] : work.decodeReads) {
                if (readBytes != 0u && readBegin < recEnd && readBegin + readBytes > recBegin) {
                    writeOnlyCovered = false;
                    break;
                }
            }
        }
        bool hasOverlappingRead = false;
        std::vector<std::pair<std::uint64_t, std::uint64_t>> writeOnlySpans;
        if (!writeOnlyCovered && directDispatch) {
            bool hasCoveringWriteOnly = false;
            for (std::size_t index = 0; index < work.uses.size() && index < work.imageBegin; ++index) {
                const auto& use = work.uses[index];
                if (use.size == 0u || (index >= work.targetBegin && index < work.targetEnd)) continue;
                const auto useEnd = use.address + use.size;
                if (use.address >= recEnd || useEnd <= recBegin) continue;
                if (!use.writeOnly || use.size > maxCoverBytes) {
                    hasOverlappingRead = true;
                    break;
                }
                writeOnlySpans.emplace_back(use.address, use.size);
                if (use.address <= recBegin && useEnd >= recEnd) hasCoveringWriteOnly = true;
            }
            if (!hasOverlappingRead) {
                for (const auto& [readBegin, readBytes] : work.decodeReads) {
                    if (readBytes != 0u && readBegin < recEnd && readBegin + readBytes > recBegin) {
                        hasOverlappingRead = true;
                        break;
                    }
                }
            }
            writeOnlyCovered = hasCoveringWriteOnly && !hasOverlappingRead;
        } else if (!writeOnlyCovered) {
            hasOverlappingRead = true;
        }
        if (writeOnlyCovered) {
            markHandedToWrite(*record);
            keepRetiredSurfaceBytes(context.recorder, record);
            table->Retire(record, "overwritten by write-only buffer dispatch");
            totals.shapesReplaced++;
        } else if (record->mirrorStale) {
            if (!hasOverlappingRead && !writeOnlySpans.empty()) {
                static_cast<void>(deferGhost(context, *table, record, writeOnlySpans));
            } else {
                std::vector<std::pair<std::uint64_t, std::uint64_t>> overlap;
                const auto addOverlap = [&](std::uint64_t addr, std::uint64_t sz) {
                    if (sz == 0u) return;
                    const auto lo = std::max(recBegin, addr);
                    const auto hi = std::min(recEnd, addr + sz);
                    if (lo < hi) overlap.emplace_back(lo, hi);
                };
                for (std::size_t index = 0; index < work.uses.size() && index < work.imageBegin; ++index) {
                    if (index >= work.targetBegin && index < work.targetEnd) continue;
                    addOverlap(work.uses[index].address, work.uses[index].size);
                }
                for (const auto& [readBegin, readBytes] : work.decodeReads) addOverlap(readBegin, readBytes);
                if (overlap.size() > 1u) {
                    std::ranges::sort(overlap);
                    std::size_t out = 0;
                    for (const auto& span : overlap) {
                        if (out != 0u && span.first <= overlap[out - 1u].second) {
                            overlap[out - 1u].second = std::max(overlap[out - 1u].second, span.second);
                        } else {
                            overlap[out++] = span;
                        }
                    }
                    overlap.resize(out);
                }
                std::uint64_t overlapBytes = 0;
                for (const auto& [lo, hi] : overlap) overlapBytes += hi - lo;
                const bool unattributed = !work.complete || std::ranges::any_of(work.stages, [&](const Resolve::ResolvedStage& stage) {
                    return shaderHasUnattributedDataBdaAccess(stage);
                });
                if (!unattributed && !overlap.empty() && overlapBytes * 4u <= record->key.bytes * 3u && handOverPartialAndDeferGhost(context, *table, record, overlap, why)) {
                } else {
                    static_cast<void>(handOverShape(context, *table, record));
                }
            }
        } else {
            keepRetiredSurfaceBytes(context.recorder, record);
            table->Retire(record, "buffer write over it");
        }
        totals.writerHandOvers++;
    }
}

}

}
