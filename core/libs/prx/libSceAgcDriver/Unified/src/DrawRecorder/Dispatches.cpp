#include "prx/libSceAgcDriver/Unified/src/DrawRecorder/Recorder.hpp"

namespace AgcDriver::Unified::Record {

namespace {

void finishHangMark(const Context& context, VkCommandBuffer commands) {
    static const bool marking = std::getenv("APS5_RECODE_HANG_MARKS") != nullptr;
    if (!marking) return;
    auto& marks = hangMarks();
    std::uint32_t sequence = 0;
    std::shared_ptr<Graphics::Buffer> buffer;
    {
        std::lock_guard lock(marks.mutex);
        sequence = marks.next;
        buffer = marks.buffer;
    }
    if (buffer == nullptr) return;
    context.Function<PFN_vkCmdFillBuffer>("vkCmdFillBuffer")(commands, buffer->Handle(), 4, 4, sequence);
}

bool overlapsDispatches() {
    static const bool overlaps = [] {
        const char* value = std::getenv("APS5_RECODE_NO_DISPATCH_OVERLAP");
        return value != nullptr && std::strcmp(value, "0") == 0;
    }();
    return overlaps;
}

constexpr std::uint32_t DispatchRunKey = 1u;

inline bool DrawRecorder::recordDispatch(const Context& context, const Resolve::ResolvedDraw& dispatch, const std::array<std::uint32_t, 3>& groups, std::string& reason) {
    recordingProgram = dispatch.stages.empty() ? 0u : dispatch.stages.back().program.codeAddress;
    drawTargets.clear();
    writtenRecords.clear();
    stageStorageImages.clear();
    const bool splitTimers = splitTimersEnabled();
    auto dMark = splitTimers ? TickClock::now() : TickClock::time_point{};
    if (planned.tape) {
        if (tapeReadsPending(dispatch, nullptr)) flushRunNotes(RecordPlans::Flush::Reader);
        else if (std::ranges::any_of(dispatch.stages, [](const Resolve::ResolvedStage& stage) { return !stage.deferredImages.empty() || tableImagesDeferred(stage); })) flushRunNotes(RecordPlans::Flush::Images);
    }
    auto preSubMark = splitTimers ? TickClock::now() : TickClock::time_point{};
    guardStream(dispatch);
    if (splitTimers) {
        totals.dispatchPreSplit[0] += elapsed(preSubMark);
        preSubMark = TickClock::now();
    }
    if (planned.tape && tapePreClear(context, dispatch)) {
        noteMetadataWritesRanges(tapeWritersScratch);
        if (splitTimers) totals.dispatchPreSplit[1] += elapsed(preSubMark);
    } else {
        if (planned.tape) {
            planned.partial = true;
            planned.emitting = false;
            flushRunNotes(RecordPlans::Flush::Partial);
        }
        if (splitTimers) {
            totals.dispatchPreSplit[1] += elapsed(preSubMark);
            preSubMark = TickClock::now();
        }
        const bool collectedWriters = writeBackForReaders(context, dispatch, true);
        if (hangMarking() && context.recorder != nullptr) markHangPhase(context, *context.recorder, 5u);
        if (splitTimers) {
            totals.dispatchPreSplit[2] += elapsed(preSubMark);
            preSubMark = TickClock::now();
        }
        handOverForWriters(context, dispatch, collectedWriters);
        if (hangMarking() && context.recorder != nullptr) markHangPhase(context, *context.recorder, 6u);
        if (splitTimers) totals.dispatchPreSplit[3] += elapsed(preSubMark);
    }
    if (splitTimers) totals.dispatchSplit[0] += elapsed(dMark);
    if (dispatch.stages.size() != 1u || (dispatch.stages.front().deferredImages.empty() && !tableImagesDeferred(dispatch.stages.front()))) {
        if (!prepareGpuImages(context, dispatch, reason)) return false;
        return recordBound(context, dispatch, dispatch.stages, groups, {}, reason);
    }
    if (splitTimers) dMark = TickClock::now();
    const StageOverrideScope overrides(*this, 1u);
    if (splitTimers) totals.hotSplit[4] += elapsed(dMark);
    auto& written = writtenTexturesScratch;
    written.clear();
    struct ClearWrittenTextures {
        std::vector<std::shared_ptr<Graphics::StorageTexture>>& written;
        ~ClearWrittenTextures() { written.clear(); }
    } clearWritten{written};
    const auto& stage = dispatch.stages.front();
    emitDerived(RecordPlans::Piece::Images);
    if (!stage.deferredImages.empty() && !bindDeferredImages(context, stage, stageOverridesScratch[0], written, reason, 0, 0, &dispatch)) return false;
    auto hMark = splitTimers ? TickClock::now() : TickClock::time_point{};
    if (!bindTableImages(context, stage, stageOverridesScratch[0].tableMap, reason)) return false;
    if (splitTimers) totals.hotSplit[5] += elapsed(hMark);
    const auto promotionsBeforeGpu = totals.surfacesPromoted;
    if (!prepareGpuImages(context, dispatch, reason)) return false;
    if (totals.surfacesPromoted != promotionsBeforeGpu && tableImagesDeferred(stage)) {
        if (!bindTableImages(context, stage, stageOverridesScratch[0].tableMap, reason)) return false;
    }
    if (splitTimers) totals.dispatchSplit[1] += elapsed(dMark);
    return recordBound(context, dispatch, dispatch.stages, groups, written, reason);
}

inline void DrawRecorder::copyTemplateWordsReuse(ShaderRecompiler::TemplateWords& dst, const ShaderRecompiler::TemplateWords& src) {
    dst.pushConstants.assign(src.pushConstants.begin(), src.pushConstants.end());
    dst.poisonedSrtReads = src.poisonedSrtReads;
    dst.bindings.resize(src.bindings.size());
    for (std::size_t index = 0; index < src.bindings.size(); ++index) {
        dst.bindings[index].first = src.bindings[index].first;
        dst.bindings[index].second.assign(src.bindings[index].second.begin(), src.bindings[index].second.end());
    }
}

inline void DrawRecorder::noteStorageWrites(const Context& context, Graphics::Recorder& recorder, std::span<const std::shared_ptr<Graphics::StorageTexture>> written, std::uint64_t program) {
    for (const auto& texture : written) {
        recorder.Keep(texture);
        texture->MarkDirty();
        static_cast<void>(Graphics::DepthSurfaceStoreBack(context, *texture));
        totals.storageWrites++;
    }
    if (!written.empty() || !writtenRecords.empty()) GuestMemory::BreakProofs();
    auto* surfaceTable = Resolve::Surfaces();
    for (const auto& record : writtenRecords) {
        const auto owner = Images::OwnerOf(*record);
        static_cast<void>(Events::GpuWrites().Note(record->key.address, record->key.bytes, owner));
        static_cast<void>(Events::Shared().Note(record->key.address, record->key.bytes, owner));
        if (surfaceTable != nullptr) markRecordWritten(recorder, *surfaceTable, *record);
        record->contentClock = Images::MetadataClears::Clock();
        if (program != 0u && dumpsRecords()) maybeDumpRecord(context, recorder, record, program);
        totals.recordWrites++;
    }
}

inline void DrawRecorder::markRecordWritten(Graphics::Recorder& recorder, Images::SurfaceTable& table, Images::Surface& record) {
    const auto depthGen = Images::Depths().Generation();
    const auto depthMemoSlot = static_cast<std::size_t>((reinterpret_cast<std::uintptr_t>(&record) * 0x9e3779b97f4a7c15ull) >> 60u);
    auto& depthMemo = colorDepthRetireMemos[depthMemoSlot];
    const bool depthChecked = depthMemo.record == &record && depthMemo.address == record.key.address && depthMemo.bytes == record.key.bytes && depthMemo.starting == startingDepth && depthMemo.depthGeneration == depthGen;
    if (!depthChecked) {
        static_cast<void>(Images::Depths().RetireOverlapping(record.key.address, record.key.bytes, startingDepth));
        depthMemo = {&record, record.key.address, record.key.bytes, startingDepth, Images::Depths().Generation()};
    }
    const bool wasStale = record.mirrorStale;
    const bool wasNewer = record.gpuNewer;
    if (!pendingGhosts.empty()) {
        const std::pair<std::uint64_t, std::uint64_t> written{record.key.address, record.key.bytes};
        clobberPendingGhosts(std::span<const std::pair<std::uint64_t, std::uint64_t>>(&written, 1u));
    }
    record.targetGeneration = 0;
    table.MarkGpuWritten(record);
    record.lastWriter = Downgrades::ProgramHash(recordingProgram);
    watchRecordEvent("written", record, record.lastWriter);
    if (!wasNewer) {
        for (const auto& other : table.Overlapping(record.key.address, record.key.bytes)) {
            if (other.get() == &record || !other->seeded || other->retired || other->gpuNewer || other->mirrorStale || Images::SameBacking(other->key, record.key)) continue;
            keepRetiredSurfaceBytes(&recorder, other);
            table.Retire(other, "read shape under a new write");
            totals.readShapesRetiredOnWrite++;
        }
    }
    if (!wasStale && record.mirrorStale) Downgrades::WatchTouch("a record's first GPU write", record.key.address, record.key.bytes);
    return;
}

inline bool DrawRecorder::sharesRun(const Resolve::ResolvedDraw& dispatch, bool counts) {
    if (dispatch.operation.barrierEpoch == 0u || !dispatch.complete || dispatch.stages.size() != 1u || layoutUsesGds(dispatch.layout)) return false;
    const auto& stage = dispatch.stages.front();
    if (stage.program.result == nullptr || stage.program.result->workgroupMemoryDwords != 0u) return false;
    const auto access = shaderUnattributedBdaAccess(stage);
    if (!access.stores && !access.reads && !access.bindlessRead) return true;
    if (counts) (access.stores ? totals.dispatchesApartStores : totals.dispatchesApartReads)++;
    return false;
}

inline void DrawRecorder::startDispatches(const Context& context, VkCommandBuffer commands, VkAccessFlags covered, bool indirect) {
    const VkAccessFlags needed = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_UNIFORM_READ_BIT | (indirect ? VK_ACCESS_INDIRECT_COMMAND_READ_BIT : 0u);
    if (Graphics::Recorder::MergeBarriers() && (covered & needed) == needed) return;
    const VkPipelineStageFlags sources = GuestShaderStages(context) | VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT | VK_PIPELINE_STAGE_HOST_BIT;
    Graphics::RecordMemoryBarrier(context, commands, sources, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | (indirect ? VK_PIPELINE_STAGE_DRAW_INDIRECT_BIT : 0u), VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT | VK_ACCESS_HOST_WRITE_BIT, needed);
}

inline void DrawRecorder::recordUploads(Graphics::Recorder& recorder) {
    std::vector<std::shared_ptr<void>> kept;
    VkAccessFlags covered = 0u;
    const auto commands = recorder.Commands(&covered);
    if (RouteMemory::RecordPendingUploads(commands, kept) != 0u) totals.residencyLands++;
    else if (covered != 0u) recorder.MarkCovered(covered);
    for (auto& object : kept) recorder.Keep(std::move(object));
}

inline void DrawRecorder::separateDispatch(const Context& context, VkCommandBuffer commands, VkAccessFlags covered, bool indirect) {
    const VkAccessFlags needed = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_UNIFORM_READ_BIT | (indirect ? VK_ACCESS_INDIRECT_COMMAND_READ_BIT : 0u);
    if ((covered & needed) == needed) return;
    Graphics::RecordMemoryBarrier(context, commands, GuestShaderStages(context) | VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT | VK_PIPELINE_STAGE_HOST_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | (indirect ? VK_PIPELINE_STAGE_DRAW_INDIRECT_BIT : 0u), VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT | VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT | VK_ACCESS_HOST_WRITE_BIT, needed);
}

inline bool DrawRecorder::recordBound(const Context& context, const Resolve::ResolvedDraw& dispatch, std::span<const Resolve::ResolvedStage> stages, const std::array<std::uint32_t, 3>& groups, std::span<const std::shared_ptr<Graphics::StorageTexture>> written, std::string& reason) {
    auto* recorder = context.recorder;
    const auto* heap = Resolve::HeapDevice();
    if (recorder == nullptr || heap == nullptr) {
        reason = "no recorder or heap";
        return false;
    }
    if (!attach(context, reason) || !dispatchPrecheck(dispatch, reason)) return false;
    const bool splitTimers = splitTimersEnabled();
    auto dMark = splitTimers ? TickClock::now() : TickClock::time_point{};
    const bool indirect = dispatch.operation.dispatch.indirect;
    for (std::uint32_t axis = 0; axis < 3 && !indirect; ++axis) {
        if (groups[axis] > context.limits.maxComputeWorkGroupCount[axis]) {
            reason = "group count past the device limit";
            return false;
        }
    }
    drainSurfaces(context, *recorder);
    const auto& stage = stages.front();
    const auto workgroupDwords = stage.program.result != nullptr ? stage.program.result->workgroupMemoryDwords : 0u;
    std::shared_ptr<WorkgroupMemoryBuffer> workgroupSlice;
    std::uint32_t indirectMaxWorkgroups = 0u;
    if (workgroupDwords != 0u) {
        const std::uint64_t groupBytes = static_cast<std::uint64_t>(workgroupDwords) * sizeof(std::uint32_t);
        const std::uint64_t maxRange = context.limits.maxStorageBufferRange;
        if (groupBytes > maxRange) {
            reason = "workgroup memory buffer exceeds device limit";
            return false;
        }
        std::uint64_t neededBytes = groupBytes;
        if (!indirect) {
            std::uint64_t totalGroups = 1u;
            for (const std::uint64_t count : groups) {
                if (count != 0u && totalGroups > maxRange / groupBytes / count) {
                    reason = "workgroup memory buffer exceeds device limit";
                    return false;
                }
                totalGroups *= count;
            }
            neededBytes = std::max<std::uint64_t>(totalGroups, 1u) * groupBytes;
        } else {
            const auto addr = dispatch.operation.dispatch.indirectAddress;
            constexpr std::size_t ArgBytes = 3u * sizeof(std::uint32_t);
            const auto* src = reinterpret_cast<const std::byte*>(addr);
            if (!Graphics::Recorder::SnapshotWriteOverlaps(addr, ArgBytes) && recorder->PendingLeaseSerial(addr, ArgBytes) == 0u && !MemoryCore::Get().Pages().GpuWrittenIn(addr, ArgBytes) && !gpuPending(addr, ArgBytes) && MemoryCore::Get().Pages().GpuOwnedIn(addr, ArgBytes).empty() && GuestMemory::Accessible(src, ArgBytes, false)) {
                std::array<std::uint32_t, 3> cpuGroups{};
                std::memcpy(cpuGroups.data(), src, sizeof(cpuGroups));
                bool valid = true;
                for (std::uint32_t axis = 0; axis < 3u; ++axis) {
                    if (cpuGroups[axis] > context.limits.maxComputeWorkGroupCount[axis]) valid = false;
                }
                if (valid) {
                    std::uint64_t totalGroups = 1u;
                    for (const std::uint64_t count : cpuGroups) {
                        if (count != 0u && totalGroups > maxRange / groupBytes / count) {
                            reason = "workgroup memory buffer exceeds device limit";
                            return false;
                        }
                        totalGroups *= count;
                    }
                    neededBytes = std::max<std::uint64_t>(totalGroups, 1u) * groupBytes;
                }
            } else {
                constexpr std::uint64_t IndirectWorkgroupCap = 256ull << 20u;
                neededBytes = std::max<std::uint64_t>(groupBytes, std::min<std::uint64_t>(IndirectWorkgroupCap, maxRange));
                indirectMaxWorkgroups = static_cast<std::uint32_t>(std::min<std::uint64_t>(neededBytes / groupBytes, std::numeric_limits<std::uint32_t>::max()));
            }
        }
        workgroupSlice = workgroupMemoryFor(context, neededBytes, reason);
        if (workgroupSlice == nullptr) return false;
    }
    VkDescriptorSetLayout main = VK_NULL_HANDLE;
    std::shared_ptr<ComputePipeline> pipeline;
    if (planned.replay) {
        main = handleFrom<VkDescriptorSetLayout>(planned.plan->mainLayout);
        pipeline = std::static_pointer_cast<ComputePipeline>(planned.plan->pipeline);
    } else {
        main = setLayoutFast(context, dispatch, 0);
        pipeline = builtPipelineFast(context, dispatch);
    }
    if (pipeline == nullptr) {
        reason = "compute pipeline not ready";
        return false;
    }
    if (planned.learn) {
        planned.mainLayout = handleBits(main);
        planned.pipeline = pipeline;
    }

    recorder->OpenBatch();
    const auto serial = recorder->OpenBatchSerial();
    const auto completed = recorder->CompletedThrough();
    VkBuffer pageTableHandle = VK_NULL_HANDLE;
    VkBuffer faultHandle = VK_NULL_HANDLE;
    VkDescriptorSet set = VK_NULL_HANDLE;
    StaticSetEntry* staticSlot = nullptr;
    StaticSetEntry staticKey;
    std::array<const Bindings::Binding*, 8> dynamicBindings{};
    std::uint32_t dynamicBindingCount = 0;
    const bool pushSet = usesComputePushDescriptors(context, dispatch, 0u);
    std::array<VkDescriptorBufferInfo, 8> pushInfos{};
    std::array<VkWriteDescriptorSet, 8> pushWrites{};
    std::uint32_t pushWriteCount = 0u;
    const auto setsStart = splitTimers ? TickClock::now() : TickClock::time_point{};
    std::array<std::byte, Graphics::ComputePushConstantBytes> block{};
    const auto& push = stageWords(0u, stage).pushConstants;
    std::array<std::uint32_t, 8> dynamicOffsets{};
    std::uint32_t dynamicOffsetCount = 0;
    bool setWritten = false;
    if (pushSet) {
        setWritten = writeSetPush(context, dispatch, stages, 0u, serial, completed, pageTableHandle, reason, pushInfos, pushWrites, pushWriteCount, &faultHandle);
        if (splitTimers) totals.knownSplit[0] += elapsed(setsStart);
    } else {
        const bool emittedSet = emitStaticSet(context, dispatch, stages, 0u, serial, completed, pageTableHandle, set);
        const bool reusedSet = emittedSet || tryReuseStaticSet(context, dispatch, stages, 0, main, serial, completed, pageTableHandle, faultHandle, set, staticSlot, staticKey, &dynamicBindings, &dynamicBindingCount);
        if (!reusedSet) {
            if (staticSlot != nullptr) {
                bool cachedStatic = false;
                set = allocateStaticSet(context, main, staticKey.hasTableMap, serial, completed, cachedStatic);
                if (!cachedStatic) staticSlot = nullptr;
                else if (staticKey.hasTableMap) staticKey.mapRetireEpoch = tableMapStaticEpoch;
            } else {
                set = allocateSet(context, main, serial, completed);
            }
        }
        setWritten = reusedSet || writeSet(context, dispatch, stages, 0, set, serial, completed, pageTableHandle, reason, true, true, &faultHandle);
        if (setWritten) {
            const auto emitDynamic = [&](const Bindings::Binding& binding) {
                if (dynamicOffsetCount >= dynamicOffsets.size()) {
                    reason = "too many dynamic word bindings";
                    setWritten = false;
                    return false;
                }
                if (!writeWordsToRing(context, stages, binding, serial, completed, dynamicOffsets[dynamicOffsetCount], reason)) {
                    emitFallback(RecordPlans::EmitMiss::RingFull);
                    setWritten = false;
                    return false;
                }
                ++dynamicOffsetCount;
                return true;
            };
            if (reusedSet && !emittedSet) {
                for (std::uint32_t dynIdx = 0; dynIdx < dynamicBindingCount; ++dynIdx) {
                    if (!emitDynamic(*dynamicBindings[dynIdx])) break;
                }
            } else {
                for (const auto& binding : dispatch.layout.bindings) {
                    if (binding.set != 0u || !isDynamicWordsBinding(binding)) continue;
                    if (!emitDynamic(binding)) break;
                }
            }
        }
        if (splitTimers) totals.knownSplit[0] += elapsed(setsStart);
        if (!reusedSet && setWritten && staticSlot != nullptr) {
            staticKey.set = set;
            *staticSlot = staticKey;
        }
        if (setWritten && !emittedSet) rememberStaticSet(context, dispatch, stages, 0u, serial, completed, pageTableHandle, set, reusedSet || staticSlot != nullptr);
    }
    if (setWritten) {
        if (!push.empty()) std::memcpy(block.data(), push.data(), push.size());
        servePushKnownBuffers(context, stage, block, serial, completed);
        if (context.recorder != nullptr) flushCompares(context, *context.recorder);
    }
    if (!setWritten) return false;
    if (stage.program.result != nullptr && stage.program.result->splitStateLanes != 0u) watchLoops(*recorder, serial);
    VkBuffer argumentBuffer = VK_NULL_HANDLE;
    VkDeviceSize argumentOffset = 0;
    VkDeviceAddress argumentDevice = 0u;
    bool argumentCpuChecked = false;
    const std::uint32_t dispatchMaxTotal = indirectMaxWorkgroups != 0u ? std::min(indirectMaxWorkgroups, RefusedIndirectDispatchGroups) : RefusedIndirectDispatchGroups;
    const auto argsStart = splitTimers ? TickClock::now() : TickClock::time_point{};
    const bool argsOk = !indirect || placeDispatchArguments(context, *recorder, dispatch.operation.dispatch.indirectAddress, serial, completed, argumentBuffer, argumentOffset, argumentDevice, dispatchMaxTotal, argumentCpuChecked, reason);
    if (splitTimers) totals.knownSplit[3] += elapsed(argsStart);
    if (!argsOk) {
        return false;
    }
    if (splitTimers) {
        totals.dispatchSplit[2] += elapsed(dMark);
        dMark = TickClock::now();
    }

    markHangPhase(context, *recorder, 1u);
    const bool computeHasQueuedStores = recorder->HasQueuedKeyStores() || recorder->HasQueuedStores();
    const bool dispatchUsesGds = layoutUsesGds(dispatch.layout);
    const bool dispatchUsesGpuImages = gpuImagesProgram(dispatch) != nullptr;
    const auto* dispatchGpuTable = dispatchUsesGpuImages ? GpuImages::Installed() : nullptr;
    const auto computeTouches = [&](std::uint64_t begin, std::uint64_t end) -> bool {
        if (dispatchUsesGds) {
            const auto gds = Pm4::GdsAddress();
            if (begin < gds + Pm4::GdsBytes && gds < end) return true;
        }
        if (dispatchUsesGpuImages && (dispatchGpuTable == nullptr || dispatchGpuTable->OverlapsLive(begin, end))) return true;
        for (const auto& use : dispatch.uses) {
            if (use.size != 0u && begin < use.address + use.size && use.address < end) return true;
        }
        bool kbHit = false;
        forEachStageKnownBuffer(stage, [&](std::uint64_t address, std::uint64_t bytes, bool) {
            if (!kbHit && address != 0u && bytes != 0u && begin < address + bytes && address < end) kbHit = true;
        });
        if (kbHit) return true;
        for (const auto& [rBegin, rBytes] : dispatch.decodeReads) {
            if (rBytes != 0u && begin < rBegin + rBytes && rBegin < end) return true;
        }
        if (indirect) {
            const auto argAddr = dispatch.operation.dispatch.indirectAddress;
            if (begin < argAddr + 3u * sizeof(std::uint32_t) && argAddr < end) return true;
        }
        return false;
    };
    bool computeBdaChecked = false;
    bool computeUnattributedRead = false;
    bool computeUnattributedStore = false;
    const auto checkComputeBda = [&]() {
        if (!computeBdaChecked) {
            computeBdaChecked = true;
            if (pageTableHandle != VK_NULL_HANDLE) {
                const auto access = shaderUnattributedBdaAccess(stage);
                computeUnattributedRead = access.reads || access.bindlessRead;
                computeUnattributedStore = access.stores;
            }
        }
    };
    const auto computeNeedsFullFlush = [&]() -> bool {
        if (!dispatch.complete) return true;
        checkComputeBda();
        return computeUnattributedRead || computeUnattributedStore;
    };
    if (computeHasQueuedStores) {
        if (recorder->HasQueuedKeyStores() && (computeNeedsFullFlush() || recorder->AnyQueuedKeyStore(computeTouches))) recorder->FlushKeyStores();
        if (recorder->HasQueuedStores() && (computeNeedsFullFlush() || recorder->AnyQueuedStore(computeTouches))) recorder->FlushStores();
    }
    if (!depthsInAttachmentLayout.empty()) transitionDepthsForSampling(*recorder);
    if (!colorsInAttachmentLayout.empty()) transitionColorsForSampling(context, *recorder);
    markHangPhase(context, *recorder, 2u);
    if (pageTableHandle != VK_NULL_HANDLE || !stage.knownBuffers.empty() || stage.program.capture != nullptr) {
        consumeCombinedReads(pageTableHandle != VK_NULL_HANDLE ? std::span<const std::pair<std::uint64_t, std::uint64_t>>(dispatch.decodeReads) : std::span<const std::pair<std::uint64_t, std::uint64_t>>{}, std::span<const Resolve::ResolvedStage>(&stage, 1u), dispatch.operation.submission, splitTimers);
    }
    bool touchesCollected = false;
    const auto collectTouches = [&] {
        if (touchesCollected) return;
        touchesCollected = true;
        touchRangesScratch.clear();
        if (dispatchUsesGds) {
            const auto gds = Pm4::GdsAddress();
            touchRangesScratch.emplace_back(gds, gds + Pm4::GdsBytes);
        }
        for (const auto& use : dispatch.uses) {
            if (use.size != 0u) touchRangesScratch.emplace_back(use.address, use.address + use.size);
        }
        forEachStageKnownBuffer(stage, [&](std::uint64_t address, std::uint64_t bytes, bool) {
            if (address != 0u && bytes != 0u) touchRangesScratch.emplace_back(address, address + bytes);
        });
        for (const auto& [rBegin, rBytes] : dispatch.decodeReads) {
            if (rBytes != 0u) touchRangesScratch.emplace_back(rBegin, rBegin + rBytes);
        }
        if (indirect) {
            const auto argAddr = dispatch.operation.dispatch.indirectAddress;
            touchRangesScratch.emplace_back(argAddr, argAddr + 3u * sizeof(std::uint32_t));
        }
    };
    if (!RouteMemory::PublishesSettled()) {
        if ((dispatchUsesGpuImages || computeNeedsFullFlush()) && !RouteMemory::PublishesCovered()) {
            RouteMemory::AwaitPublishes();
        } else {
            collectTouches();
            RouteMemory::AwaitPublishesOver(touchRangesScratch);
        }
    }
    if (RouteMemory::UploadsAnnounced()) {
        const bool needUpload = !recorder->RunOpen() || computeNeedsFullFlush() || (dispatchUsesGpuImages && dispatchGpuTable == nullptr) || [&] {
            collectTouches();
            std::function<bool(std::uint64_t, std::uint64_t)> gpuExtra;
            if (dispatchUsesGpuImages && dispatchGpuTable != nullptr) {
                gpuExtra = [dispatchGpuTable](std::uint64_t begin, std::uint64_t end) { return dispatchGpuTable->OverlapsLive(begin, end); };
            }
            return RouteMemory::UploadsPendingNowOverlappingRanges(touchRangesScratch, gpuExtra);
        }();
        if (needUpload) {
            const auto hMark = splitTimers ? TickClock::now() : TickClock::time_point{};
            recordUploads(*recorder);
            if (splitTimers) totals.hotSplit[3] += elapsed(hMark);
        }
    }
    if (splitTimers) {
        totals.dispatchSplit[3] += elapsed(dMark);
        dMark = TickClock::now();
    }
    const bool epochRuns = overlapsWithinEpoch();
    const bool runs = workgroupDwords == 0u && (epochRuns ? sharesRun(dispatch, true) : overlapsDispatches());
    if (epochRuns && !runs) totals.dispatchesApart++;
    const std::uint64_t barrierEpoch = epochRuns ? dispatch.operation.barrierEpoch : 0u;
    bool joined = false;
    Graphics::Recorder::RunImageReader imageReader{};
    if (runs) {
        runAccessScratch.clear();
        for (std::size_t index = 0; index < dispatch.uses.size(); ++index) {
            const auto& use = dispatch.uses[index];
            if (use.size == 0u || (epochRuns && !use.write && index < dispatch.imageBegin)) continue;
            const auto domain = index >= dispatch.imageBegin ? Graphics::Recorder::RunAccessImage : Graphics::Recorder::RunAccessBuffer;
            runAccessScratch.push_back({use.address, use.address + use.size, domain | (use.write ? Graphics::Recorder::RunAccessWritten : 0u)});
        }
        for (const auto& [address, bytes] : dispatch.decodeReads) {
            if (bytes != 0u && !epochRuns) runAccessScratch.push_back({address, address + bytes, Graphics::Recorder::RunAccessBuffer});
        }
        if (indirect) runAccessScratch.push_back({dispatch.operation.dispatch.indirectAddress, dispatch.operation.dispatch.indirectAddress + 3u * sizeof(std::uint32_t), Graphics::Recorder::RunAccessBuffer | Graphics::Recorder::RunAccessIndirect});
        for (const auto& texture : written) {
            if (texture != nullptr && texture->Descriptor().baseAddress != 0u && texture->GuestBytes() != 0u) {
                const auto addr = texture->Descriptor().baseAddress;
                runAccessScratch.push_back({addr, addr + texture->GuestBytes(), Graphics::Recorder::RunAccessImage | Graphics::Recorder::RunAccessWritten});
            } else {
                runAccessScratch.push_back({0u, ~std::uint64_t{0}, Graphics::Recorder::RunAccessImage | Graphics::Recorder::RunAccessWritten});
            }
        }
        for (const auto& record : writtenRecords) {
            if (record != nullptr && record->key.address != 0u && record->key.bytes != 0u) {
                runAccessScratch.push_back({record->key.address, record->key.address + record->key.bytes, Graphics::Recorder::RunAccessImage | Graphics::Recorder::RunAccessWritten});
            }
        }
        if (gpuImagesProgram(dispatch) != nullptr) {
            if (auto* gpuTable = GpuImages::Installed(); gpuTable != nullptr) {
                imageReader = {[](void* ctx, std::uint64_t begin, std::uint64_t end) {
                    return static_cast<const GpuImages::DeviceTable*>(ctx)->OverlapsLive(begin, end);
                }, gpuTable};
            } else {
                runAccessScratch.push_back({0u, ~std::uint64_t{0}, Graphics::Recorder::RunAccessImage});
            }
        }
        if (dispatchUsesGds) {
            const auto gds = Pm4::GdsAddress();
            runAccessScratch.push_back({gds, gds + Pm4::GdsBytes, Graphics::Recorder::RunAccessBuffer | Graphics::Recorder::RunAccessWritten});
        }
        forEachStageKnownBuffer(stage, [&](std::uint64_t address, std::uint64_t bytes, bool isWritten) {
            if (address != 0u && bytes != 0u && (isWritten || !epochRuns)) {
                runAccessScratch.push_back({address, address + bytes, Graphics::Recorder::RunAccessBuffer | (isWritten ? Graphics::Recorder::RunAccessWritten : 0u)});
            }
        });
        if (!dispatch.complete) {
            runAccessScratch.push_back({0u, ~std::uint64_t{0}, Graphics::Recorder::RunAccessBuffer | Graphics::Recorder::RunAccessWritten});
            runAccessScratch.push_back({0u, ~std::uint64_t{0}, Graphics::Recorder::RunAccessImage | Graphics::Recorder::RunAccessWritten});
        } else if (pageTableHandle != VK_NULL_HANDLE) {
            checkComputeBda();
            if (computeUnattributedStore) runAccessScratch.push_back({0u, ~std::uint64_t{0}, Graphics::Recorder::RunAccessBuffer | Graphics::Recorder::RunAccessWritten});
            else if (computeUnattributedRead) runAccessScratch.push_back({0u, ~std::uint64_t{0}, Graphics::Recorder::RunAccessBuffer});
        }
        mergeRunAccesses(runAccessScratch);
    }
    const bool runWasOpen = runs && recorder->RunOpen();
    const std::uint32_t dispatchQueueKey = epochRuns ? static_cast<std::uint32_t>(dispatch.operation.queue) + 1u : DispatchRunKey;
    const bool epochWasOpen = epochRuns && runs && recorder->RunOpenIn(dispatchQueueKey, barrierEpoch);
    VkAccessFlags covered = 0u;
    const auto commands = runs ? recorder->OverlapCommands(dispatchQueueKey, {}, runAccessScratch, &covered, joined, Graphics::PassBreak::Dispatch, nullptr, imageReader, barrierEpoch) : recorder->Commands(&covered);
    if (joined) {
        totals.dispatchesOverlapped++;
    } else if (runWasOpen) {
        totals.dispatchesInConflict++;
        if (epochWasOpen) totals.dispatchesClashing++;
        separateDispatch(context, commands, covered, indirect);
    } else {
        if (runs) totals.dispatchesAfterOther++;
        startDispatches(context, commands, covered, indirect || runs);
    }
    argumentChecks.Enter(serial, joined);
    if (epochRuns && runs && !joined) checkArgumentsAhead(context, *recorder, commands, serial, completed, {indirect ? dispatch.operation.dispatch.indirectAddress : 0u, indirect && !argumentCpuChecked ? argumentDevice : 0u, dispatchMaxTotal, 0u, 0u, false});
    if (indirect && !argumentCpuChecked) {
        const auto argAddr = dispatch.operation.dispatch.indirectAddress;
        const VkDeviceAddress sourceDevice = argumentDevice;
        if (const auto* checked = argumentChecks.Find(argAddr, sourceDevice, dispatchMaxTotal); checked != nullptr) {
            argumentBuffer = handleFrom<VkBuffer>(checked->buffer);
            argumentOffset = checked->offset;
            if (checked->ahead) totals.argumentChecksReused++;
        } else if (checkDispatchArguments(*recorder, commands, serial, completed, sourceDevice, argumentBuffer, argumentOffset, dispatchMaxTotal, false) && runs) {
            argumentChecks.Add({argAddr, sourceDevice, dispatchMaxTotal, handleBits(argumentBuffer), argumentOffset, false});
        }
    }
    markHang(context, *recorder, commands, Downgrades::ProgramHash(stage.program.codeAddress), groups[0] * groups[1] * groups[2], dispatch);
    const auto bind = context.Resolved(&Graphics::DeviceFunctions::cmdBindDescriptorSets, "vkCmdBindDescriptorSets");
    const auto pushFn = cmdPushConstantsFn != nullptr ? cmdPushConstantsFn : context.Function<PFN_vkCmdPushConstants>("vkCmdPushConstants");
    const VkDescriptorSet heapSet = heap->Set();
    static const bool timesPrograms = std::getenv("APS5_PROFILE_GPU_DISPATCHES") != nullptr;
    const auto issueDispatch = [&](const RecordPlans::Issued& command) -> bool {
        const auto values = command.values;
        switch (command.op) {
            case RecordPlans::Op::Pipeline: {
                if (values.size() != 1u) return false;
                const auto bound = pipeline->Bound();
                context.BindComputePipeline(commands, bound);
                Downgrades::NotePipeline(handleBits(bound), stage.program.codeAddress, stage.program.result != nullptr ? stage.program.result->spirv.ContentHash().low : 0u);
                if (pushSet && pushWriteCount != 0u) {
                    context.Resolved(&Graphics::DeviceFunctions::cmdPushDescriptorSet, "vkCmdPushDescriptorSetKHR")(commands, VK_PIPELINE_BIND_POINT_COMPUTE, pipeline->layout, ShaderRecompiler::RuntimeAbi::DescriptorSet, pushWriteCount, pushWrites.data());
                }
                return true;
            }
            case RecordPlans::Op::Sets: return bindSets(bind, commands, serial, false, values);
            case RecordPlans::Op::Push:
                if (values.size() != 4u || command.bytes.size() < values[3]) return false;
                pushFn(commands, handleFrom<VkPipelineLayout>(values[0]), static_cast<VkShaderStageFlags>(values[1]), static_cast<std::uint32_t>(values[2]), static_cast<std::uint32_t>(values[3]), command.bytes.data());
                return true;
            case RecordPlans::Op::Dispatch:
            case RecordPlans::Op::DispatchIndirect: {
                const bool viaArguments = command.op == RecordPlans::Op::DispatchIndirect;
                if (values.size() != (viaArguments ? 2u : 3u)) return false;
                const auto buffer = viaArguments ? handleFrom<VkBuffer>(values[0]) : VK_NULL_HANDLE;
                const auto offset = viaArguments ? static_cast<VkDeviceSize>(values[1]) : VkDeviceSize{0};
                noteFaultToken(context, *recorder, commands, stages, FaultStage::compute, indirect ? "dispatch indirect" : "dispatch", groups[0], groups[1] * groups[2]);
                const auto dispatchTiming = recorder->BeginGpuTiming(timesPrograms ? (std::uint64_t{0x7ed} << 48u) | (Downgrades::ProgramHash(stage.program.codeAddress) >> 16u) : DispatchTimingKey);
                if (viaArguments) {
                    if (watchesBatchPrograms()) {
                        constexpr std::uint32_t Slots = 4096;
                        constexpr VkDeviceSize SlotBytes = 16;
                        if (hangArguments == nullptr) hangArguments = std::make_shared<Graphics::Buffer>(context, Slots * SlotBytes, VK_BUFFER_USAGE_TRANSFER_DST_BIT);
                        const auto slot = nextHangArgument++ % Slots;
                        const VkBufferCopy region{offset, slot * SlotBytes, 3u * sizeof(std::uint32_t)};
                        Graphics::RecordMemoryBarrier(context, commands, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT);
                        context.Function<PFN_vkCmdCopyBuffer>("vkCmdCopyBuffer")(commands, buffer, hangArguments->Handle(), 1, &region);
                        Graphics::RecordMemoryBarrier(context, commands, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_DRAW_INDIRECT_BIT, VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_INDIRECT_COMMAND_READ_BIT);
                        recorder->Keep(hangArguments);
                        lastHangArguments = hangArguments->Bytes().data() + slot * SlotBytes;
                    }
                    context.Resolved(&Graphics::DeviceFunctions::cmdDispatchIndirect, "vkCmdDispatchIndirect")(commands, buffer, offset);
                    totals.indirectDispatches++;
                    readIndirectGroups(context, *recorder, commands, buffer, offset, stage.program.codeAddress);
                } else {
                    context.Resolved(&Graphics::DeviceFunctions::cmdDispatch, "vkCmdDispatch")(commands, static_cast<std::uint32_t>(values[0]), static_cast<std::uint32_t>(values[1]), static_cast<std::uint32_t>(values[2]));
                }
                recorder->EndGpuTiming(dispatchTiming);
                return true;
            }
            default: return false;
        }
    };
    if (computeExpected.dispatch != nullptr) compareCompute(dispatch, stages, pipeline->Bound(), set, block, std::span<const std::uint32_t>(dynamicOffsets.data(), dynamicOffsetCount), argumentBuffer, argumentOffset);
    planned.emitShape = (static_cast<std::uint64_t>(dynamicOffsetCount) << 8u) | (workgroupSlice != nullptr ? 1u : 0u) | (push.empty() ? 2u : 0u) | (indirect ? 4u : 0u) | (pushSet ? 8u : 0u);
    emitBatch[BatchHeap] = handleBits(heapSet);
    emitBatch[BatchWorkgroup] = workgroupSlice != nullptr ? handleBits(workgroupSlice->set) : 0u;
    emitBatch[BatchSet0] = handleBits(set);
    for (std::uint32_t index = 0; index < dynamicOffsetCount; ++index) emitPatch[PatchDynamic + index] = dynamicOffsets[index];
    for (std::uint32_t axis = 0; axis < 3u; ++axis) emitPatch[PatchParameters + axis] = groups[axis];
    emitPatch[PatchArguments] = handleBits(argumentBuffer);
    emitPatch[PatchArguments + 1u] = argumentOffset;
    bool issued = false;
    if (planned.emitting && planned.plan->emitShape != planned.emitShape) emitFallback(RecordPlans::EmitMiss::List);
    if (planned.emitting) {
        RecordPlans::FunctionSink sink(issueDispatch);
        const auto stop = RecordPlans::EmitList(planned.plan->list, {emitBatch, emitPatch, std::span<const std::byte>(block)}, sink);
        if (stop == RecordPlans::EmitStop::Sink) {
            reason = "emitted dispatch command refused";
            return false;
        }
        issued = stop == RecordPlans::EmitStop::None;
        if (!issued) emitFallback(RecordPlans::EmitMiss::List);
        planned.emitted = issued;
    }
    if (!issued) {
        const std::array pipelineOperand{fixedOperand(handleBits(pipeline->pipeline))};
        bool ok = issueCommand(issueDispatch, RecordPlans::Op::Pipeline, pipelineOperand);
        if (!pushSet) {
            setsOperands(VK_PIPELINE_BIND_POINT_COMPUTE, pipeline->layout, ShaderRecompiler::RuntimeAbi::DescriptorSet, BatchSet0, set, std::span<const std::uint32_t>(dynamicOffsets.data(), dynamicOffsetCount), PatchDynamic);
            ok = ok && issueCommand(issueDispatch, RecordPlans::Op::Sets, emitOperands);
        }
        if (workgroupSlice != nullptr) {
            setsOperands(VK_PIPELINE_BIND_POINT_COMPUTE, pipeline->layout, ShaderRecompiler::WorkgroupMemoryDescriptorSet, BatchWorkgroup, workgroupSlice->set, {}, PatchDynamic);
            ok = ok && issueCommand(issueDispatch, RecordPlans::Op::Sets, emitOperands);
        }
        setsOperands(VK_PIPELINE_BIND_POINT_COMPUTE, pipeline->layout, ShaderRecompiler::RuntimeAbi::DirectHeapSet, BatchHeap, heapSet, {}, PatchDynamic);
        ok = ok && issueCommand(issueDispatch, RecordPlans::Op::Sets, emitOperands);
        if (!push.empty()) {
            const std::array pushOperands{fixedOperand(handleBits(pipeline->layout)), fixedOperand(VK_SHADER_STAGE_COMPUTE_BIT), fixedOperand(0u), fixedOperand(Graphics::ComputePushConstantBytes)};
            ok = ok && issueCommand(issueDispatch, RecordPlans::Op::Push, pushOperands, std::span<const std::byte>(block));
        }
        if (indirect) {
            const std::array argumentOperands{patchOperand(PatchArguments, handleBits(argumentBuffer)), patchOperand(PatchArguments + 1u, argumentOffset)};
            ok = ok && issueCommand(issueDispatch, RecordPlans::Op::DispatchIndirect, argumentOperands);
        } else {
            const std::array groupOperands{patchOperand(PatchParameters, groups[0]), patchOperand(PatchParameters + 1u, groups[1]), patchOperand(PatchParameters + 2u, groups[2])};
            ok = ok && issueCommand(issueDispatch, RecordPlans::Op::Dispatch, groupOperands);
        }
        if (!ok) {
            reason = "dispatch command refused";
            return false;
        }
    }
    watchOnGpu(context, *recorder, commands, Downgrades::ProgramHash(stage.program.codeAddress), dispatch.operation.queue, dispatch.operation.submission);
    if (runs) recorder->DeferDispatchBarrier(dispatchQueueKey, {}, runAccessScratch, imageReader, barrierEpoch);
    else Graphics::RecordMemoryBarrier(context, commands, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT | VK_PIPELINE_STAGE_HOST_BIT, VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_UNIFORM_READ_BIT | VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT | VK_ACCESS_INDIRECT_COMMAND_READ_BIT | VK_ACCESS_INDEX_READ_BIT | VK_ACCESS_VERTEX_ATTRIBUTE_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_HOST_READ_BIT);
    finishHangMark(context, commands);
    if (hangMarking()) {
        if (recorder->HasQueuedKeyStores()) recorder->FlushKeyStores();
        if (recorder->HasQueuedStores()) recorder->FlushStores();
        markHangPhase(context, *recorder, 3u);
    }
    if (splitTimers) {
        totals.dispatchSplit[4] += elapsed(dMark);
        dMark = TickClock::now();
    }

    const bool keptForPlan = planned.tape && planned.plan != nullptr && planned.plan->keptSerial == serial && planned.plan->pipeline == pipeline;
    if (!keptForPlan) recorder->Keep(pipeline);
    if (planned.tape && planned.plan != nullptr && planned.plan->pipeline == pipeline) planned.plan->keptSerial = serial;
    if (workgroupSlice != nullptr) recorder->Keep(workgroupSlice);
    for (const auto& owned : stage.owners) recorder->Keep(std::const_pointer_cast<void>(owned));
    if (const auto& tableMap = stageTableMap(0u, stage); tableMap != nullptr) recorder->Keep(std::const_pointer_cast<Tables::Mirror>(tableMap));
    if (pageTableHandle != VK_NULL_HANDLE && cachedMirrorTable != nullptr) recorder->Keep(cachedMirrorTable);
    if (planned.tape && (!written.empty() || !writtenRecords.empty())) flushRunNotes(RecordPlans::Flush::Records);
    noteStorageWrites(context, *recorder, written, Downgrades::ProgramHash(stage.program.codeAddress));
    if (nanCensus().draws != 0u && (censusReads().empty() || !censusWriters().empty())) {
        for (const auto& record : writtenRecords) censusRecord(context, *recorder, record, Downgrades::ProgramHash(stage.program.codeAddress));
    }
    if (frameCapture().ops != 0u) {
        for (const auto& record : writtenRecords) captureRecord(context, *recorder, record, Downgrades::ProgramHash(stage.program.codeAddress), false);
        captureOpEnd(context, *recorder, "dispatch", dispatch, Downgrades::ProgramHash(stage.program.codeAddress), groups);
    }
    auto& writtenRanges = writtenRangesScratch;
    writtenRanges.clear();
    for (std::size_t index = 0; index < dispatch.uses.size(); ++index) {
        const auto& use = dispatch.uses[index];
        if (!use.write) continue;
        if (Downgrades::Watching()) Downgrades::WatchProgramWrite(stage.program.codeAddress, use.address, use.size);
        if (std::ranges::any_of(writtenRecords, [&](const std::shared_ptr<Images::Surface>& record) { return record->key.address <= use.address && use.address + use.size <= record->key.address + record->key.bytes; })) continue;
        writtenRanges.emplace_back(use.address, use.address + use.size);
    }
    auto ownRecords = std::exchange(writtenRecords, {});
    if (Downgrades::Watching()) {
        char what[80];
        std::snprintf(what, sizeof(what), "a write of dispatch %016llx outside its records", static_cast<unsigned long long>(Downgrades::ProgramHash(stage.program.codeAddress)));
        for (const auto& [begin, end] : writtenRanges) {
            Downgrades::WatchTouch(what, begin, end - begin);
            if (end - begin <= 0x4000u && GuestMemory::Accessible(reinterpret_cast<const void*>(static_cast<std::uintptr_t>(begin)), static_cast<std::size_t>(end - begin), false)) Downgrades::WatchWords("guest memory when that dispatch is recorded", begin, std::span<const std::byte>(reinterpret_cast<const std::byte*>(static_cast<std::uintptr_t>(begin)), static_cast<std::size_t>(end - begin)));
        }
    }
    learnRecords(ownRecords);
    if (!writtenRanges.empty()) {
        if (planned.tape && ownRecords.empty() && written.empty()) {
            deferRunNotes(writtenRanges, "dispatch writes");
        } else {
            if (planned.tape) RecordPlans::Note(RecordPlans::Count::NotesImmediate, writtenRanges.size());
            Events::NoteRanges(writtenRanges, 0, "dispatch writes");
        }
    }
    restampOwnRecords(ownRecords, writtenRanges);
    for (const auto& [begin, end] : writtenRanges) {
        MemoryCore::Get().Pages().NoteGpuWritten(begin, end - begin);
    }
    if (splitTimers) totals.dispatchSplit[5] += elapsed(dMark);
    return true;
}

}

}
