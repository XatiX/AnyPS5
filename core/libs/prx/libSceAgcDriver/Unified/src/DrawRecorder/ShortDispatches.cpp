#include "prx/libSceAgcDriver/Unified/src/DrawRecorder/Recorder.hpp"

namespace AgcDriver::Unified::Record {

namespace {

inline bool DrawRecorder::shortDispatchAllowed() {
    static const bool allowed = DrawChain::ShortDispatches() != DrawChain::Mode::Off && DrawPacks::Chosen() != DrawChain::Mode::Off && chainAllowed() && overlapsWithinEpoch() && !hangMarking() && !watchesBatchPrograms();
    return allowed && !Downgrades::Watching() && nanCensus().draws == 0u && frameCapture().ops == 0u;
}

inline bool DrawRecorder::prepareCompute(const Context& context, const std::shared_ptr<const Resolve::ResolvedDraw>& offer, ComputeSetup& setup) {
    const auto& dispatch = *offer;
    const auto& stage = dispatch.stages.front();
    const auto& program = stage.program;
    std::string reason;
    const auto held = std::make_shared<Resolve::ResolvedDraw>();
    held->operation = dispatch.operation;
    held->stages = dispatch.stages;
    held->stages.front().owners.clear();
    held->layout = dispatch.layout;
    setup.chain.opener = held;
    if (!dispatchPrecheck(dispatch, reason) || program.result->workgroupMemoryDwords != 0u || program.result->splitStateLanes != 0u || !sharesRun(dispatch, false) || gpuImagesProgram(dispatch) != nullptr) return true;
    setup.pipeline = builtPipelineFast(context, dispatch);
    if (setup.pipeline == nullptr) return false;
    auto& chain = setup.chain;
    setup.hasPageTable = false;
    setup.hasFault = false;
    setup.pushWriteCount = 0u;
    for (const auto& binding : held->layout.bindings) {
        if (binding.set == 0u && setup.pushWriteCount < setup.pushBindingKind.size()) {
            if (binding.source == Bindings::Source::PageTable) {
                setup.hasPageTable = true;
                setup.pushBindingKind[setup.pushWriteCount] = 1u;
                setup.pushDstBinding[setup.pushWriteCount++] = binding.binding;
            } else if (binding.source == Bindings::Source::Fault) {
                setup.hasFault = true;
                setup.pushBindingKind[setup.pushWriteCount] = 2u;
                setup.pushDstBinding[setup.pushWriteCount++] = binding.binding;
            } else if (binding.source == Bindings::Source::Words) {
                setup.pushBindingKind[setup.pushWriteCount] = 0u;
                setup.pushDstBinding[setup.pushWriteCount++] = binding.binding;
            }
        }
        if (binding.source == Bindings::Source::PageTable || binding.source == Bindings::Source::Fault) continue;
        if (binding.set != 0u || binding.stage != 0u || !isDynamicWordsBinding(binding) || chain.wordCounts[0] == chain.words[0].size()) return true;
        chain.words[0][chain.wordCounts[0]++] = &binding;
    }
    if (!DrawPacks::LayOut(dispatch, alignment, chain.packed) || chain.packed.blockCount != chain.wordCounts[0] || chain.packed.pushBytes > Graphics::ComputePushConstantBytes) return true;
    chain.packs = packArena != 0u;
    chain.heap = Resolve::HeapDevice();
    chain.slots.resize(1u);
    setup.usable = chain.packs && chain.heap != nullptr;
    return true;
}

inline DrawRecorder::ComputeSetup* DrawRecorder::computeSetup(const Context& context, const std::shared_ptr<const Resolve::ResolvedDraw>& offer, std::uint64_t shape) {
    if (shape == 0u) return nullptr;
    const auto setIndex = static_cast<std::size_t>((shape * 0x9e3779b97f4a7c15ull) >> 55u) & (ComputeSetupSets - 1u);
    auto& set = computeSetups[setIndex];
    for (auto& place : set) {
        if (place.shape == shape) return place.usable ? place.setup.get() : nullptr;
    }
    auto setup = std::make_unique<ComputeSetup>();
    if (!prepareCompute(context, offer, *setup)) return nullptr;
    ++computeCounts.opened;
    std::size_t victim = ComputeSetupWays;
    for (std::size_t i = 0; i < ComputeSetupWays; ++i) {
        if (set[i].shape == 0u) {
            victim = i;
            break;
        }
    }
    if (victim == ComputeSetupWays) victim = computeSetupNext[setIndex]++ & (ComputeSetupWays - 1u);
    set[victim] = {shape, setup->usable, std::move(setup)};
    return set[victim].usable ? set[victim].setup.get() : nullptr;
}

inline void DrawRecorder::openComputeRanges(Hand& hand, const Resolve::ResolvedDraw& dispatch) {
    const auto& chain = *hand.chain;
    const ChainScope scope{chain.recorder, 0u, chain.serial, dispatch.operation.submission, chain.breaks, chain.creations, chain.retirements, chain.depthGeneration, chain.removals, chain.detaches, GuestAllocations::GuestAllocationsGeneration_nid_postfix(), 0u, dispatch.operation.queue, dispatch.operation.barrierEpoch};
    hand.chainWrites.clear();
    hand.chainAsks.clear();
    hand.chainWanted.clear();
    hand.chainWantedPages.Clear();
    hand.chainPairs.clear();
    hand.chainOwed.clear();
    hand.chainKnown.clear();
    hand.chainReusesCopies = true;
    if (scope == hand.chainScope) return;
    if (runNotes.Pending()) flushRunNotes(RecordPlans::Flush::Reader);
    hand.chainScope = scope;
    clearChainRanges(hand);
    hand.chainCopies.Clear();
    ++computeCounts.scopes;
}

inline DrawChain::Miss DrawRecorder::computeApart(const Images::SurfaceTable& table) {
    using DrawChain::Miss;
    computeDepthWrites.clear();
    if (computeWrites.empty()) return Miss::None;
    tapeWritersScratch.clear();
    for (const auto& [begin, end] : computeWrites) tapeWritersScratch.emplace_back(begin, end - begin);
    if (table.OccupiedIn(tapeWritersScratch) && table.HasGpuNewerOverlapping(tapeWritersScratch)) return Miss::Records;
    if (pendingGhostsOverlap({}, tapeWritersScratch)) return Miss::Ghosts;
    refreshTapeDepth();
    if (!tapeRun.depth.Empty() && std::ranges::any_of(tapeWritersScratch, [&](const auto& range) { return tapeRun.depth.Overlaps(range.first, range.second); })) {
        auto depthRecords = Images::Depths().OverlappingAspectsIn(tapeWritersScratch);
        for (const auto& [record, aspectMask] : depthRecords) {
            if (unsavedPlanes(*record, aspectMask) != 0u) return Miss::Records;
        }
        computeDepthWrites = std::move(depthRecords);
    }
    return Miss::None;
}

inline DrawChain::Miss DrawRecorder::computeImages(Hand& hand, Graphics::Recorder& recorder, const Resolve::ResolvedDraw& dispatch) {
    using DrawChain::Miss;
    hand.chainImages.clear();
    computeImageWrites.clear();
    writtenRecords.clear();
    auto& slots = hand.chain->slots.front();
    slots.clear();
    if (dispatch.stages.front().deferredImages.empty()) return Miss::None;
    const auto& place = hand.chain->packed.stages.front();
    if (place.slots == DrawPacks::NoPlace || dispatch.stages.front().slots.size() * sizeof(std::uint32_t) > place.slotBytes) return Miss::Layout;
    if (runNotes.Pending()) flushRunNotes(RecordPlans::Flush::Images);
    for (std::size_t index = dispatch.imageBegin; index < dispatch.uses.size(); ++index) {
        const auto& use = dispatch.uses[index];
        if (use.size == 0u) continue;
        hand.chainImages.emplace_back(use.address, use.address + use.size);
        if (use.write) computeImageWrites.emplace_back(use.address, use.address + use.size);
    }
    if (const auto miss = directImages(hand, recorder, dispatch); miss != Miss::None) return miss;
    const auto isHeld = [&](const auto& range) {
        return std::ranges::any_of(writtenRecords, [&](const auto& record) { return record->key.address <= range.first && range.second <= record->key.address + record->key.bytes; });
    };
    if (!std::ranges::all_of(computeImageWrites, isHeld)) return Miss::Written;
    slots.assign(hand.directSlots.front().begin(), hand.directSlots.front().end());
    return Miss::None;
}

inline void DrawRecorder::bindComputeSet(const Hand& hand, PFN_vkCmdBindDescriptorSets bind, VkCommandBuffer commands, VkPipelineLayout layout, std::uint32_t first, VkDescriptorSet set, std::span<const std::uint32_t> offsets) {
    std::array<std::uint64_t, 13> values{static_cast<std::uint64_t>(VK_PIPELINE_BIND_POINT_COMPUTE), handleBits(layout), first, handleBits(set), offsets.size()};
    std::ranges::copy(offsets, values.begin() + 5);
    if (!bindSets(bind, commands, hand.chain->serial, false, std::span<const std::uint64_t>(values.data(), 5u + offsets.size()))) throw std::runtime_error("a short dispatch's descriptor set was refused");
}

inline DrawChain::Miss DrawRecorder::recordShortDispatch(const Context& context, const std::shared_ptr<const Resolve::ResolvedDraw>& offer, const std::array<std::uint32_t, 3>& groups, const PackedDraw& source, bool& emitted) {
    using DrawChain::Miss;
    const auto& dispatch = *offer;
    const auto& stage = dispatch.stages.front();
    auto& recorder = *context.recorder;
    auto& hand = compute;
    const auto* table = Resolve::Surfaces();
    const bool starts = !recorder.RunOpen();
    if ((starts && !DrawChain::ShortStarts()) || device != context.device || ring == nullptr || ringAddress == 0u || table == nullptr) return Miss::NotOpen;
    if (!pendingTableStores.empty()) return Miss::Queued;
    if (table->HasWork() || table->HasEvicted() || Resolve::StorageHeapPressure()) return Miss::Work;
    if (dispatch.operation.barrierEpoch == 0u || !dispatch.complete) return Miss::Stages;
    const bool indirect = dispatch.operation.dispatch.indirect;
    if (indirect && dispatch.operation.dispatch.indirectAddress == 0u) return Miss::Indirect;
    for (std::uint32_t axis = 0; axis < 3u && !indirect; ++axis) {
        if (groups[axis] > context.limits.maxComputeWorkGroupCount[axis]) return Miss::Indirect;
    }
    auto* const setup = computeSetup(context, offer, source.pack->draws[source.index].computeShape);
    if (setup == nullptr) return Miss::Stages;
    auto& chain = setup->chain;
    if (chain.heap != Resolve::HeapDevice()) return Miss::Surfaces;
    if (starts) {
        transitionDepthsForSampling(recorder);
        transitionColorsForSampling(context, recorder);
        if (RouteMemory::UploadsPendingNow()) recordUploads(recorder);
        recorder.OpenBatch();
        hand.chainScope = {};
    }
    if (!depthsInAttachmentLayout.empty() || !colorsInAttachmentLayout.empty()) return Miss::ImageNotReady;
    const auto serial = recorder.OpenBatchSerial();
    const auto completed = recorder.CompletedThrough();
    const auto& residency = ResidencyService::Get();
    hand.chain = &chain;
    chain.recorder = recorder.Id();
    chain.serial = serial;
    chain.breaks = dispatchChainBreaks().load(std::memory_order_acquire);
    chain.creations = table->Creations();
    chain.retirements = table->Retirements();
    chain.depthGeneration = Images::Depths().Generation();
    chain.removals = residency.Removals();
    chain.detaches = residency.Detaches();
    openComputeRanges(hand, dispatch);
    computeWrites.clear();
    for (std::size_t index = 0; index < std::min(dispatch.imageBegin, dispatch.uses.size()); ++index) {
        const auto& use = dispatch.uses[index];
        if (!use.write || use.size == 0u) continue;
        computeWrites.emplace_back(use.address, use.address + use.size);
    }
    if (const auto miss = computeApart(*table); miss != Miss::None) return miss;
    if (const auto miss = computeImages(hand, recorder, dispatch); miss != Miss::None) return miss;
    const bool pushSet = usesComputePushDescriptors(context, dispatch, 0u);
    VkBuffer pushFault = VK_NULL_HANDLE;
    if (pushSet) {
        chain.sets[0] = VK_NULL_HANDLE;
        chain.pageTable = VK_NULL_HANDLE;
        if (setup->hasPageTable) {
            chain.pageTable = mirrorTableHandle();
            if (chain.pageTable == VK_NULL_HANDLE) return Miss::Set;
        }
        if (setup->hasFault) pushFault = faultFor(context, serial, completed);
        if (setup->setSerial != serial) {
            setup->setSerial = serial;
            setup->keptSerial = 0u;
        }
    } else if (setup->setSerial != serial || (chain.pageTable != VK_NULL_HANDLE && mirrorTableHandle() != chain.pageTable)) {
        VkBuffer fault = VK_NULL_HANDLE;
        chain.pageTable = VK_NULL_HANDLE;
        setup->setSerial = 0u;
        if (!directSet(hand, context, dispatch, 0u, setLayoutFast(context, dispatch, 0u), chain.pageTable, fault, chain.sets[0])) return Miss::Set;
        setup->setSerial = serial;
        setup->keptSerial = 0u;
    }
    hand.packReader = &dispatch;
    hand.packRun = {};
    const auto* const packed = packedDraw(hand, context, recorder, source);
    if (packed == nullptr) return Miss::Known;
    if (const auto miss = verifyDirect(hand, recorder); miss != Miss::None) return miss;
    auto& next = chain.Next();
    if (const auto miss = buildPacked(hand, context, *source.pack, *packed, Pm4::DrawParameters{}, next, completed); miss != Miss::None) return miss;
    VkBuffer arguments = VK_NULL_HANDLE;
    VkDeviceSize argumentOffset = 0;
    VkDeviceAddress argumentDevice = 0;
    bool argumentsChecked = false;
    std::string reason;
    if (indirect && !placeDispatchArguments(context, recorder, dispatch.operation.dispatch.indirectAddress, serial, completed, arguments, argumentOffset, argumentDevice, RefusedIndirectDispatchGroups, argumentsChecked, reason)) return Miss::Indirect;
    if (RouteMemory::UploadsAnnounced()) {
        auto& touched = touchRangesScratch;
        touched.assign(computeWrites.begin(), computeWrites.end());
        for (auto at = packed->writtenBegin; at < packed->writtenEnd; ++at) touched.emplace_back(source.pack->written[at].address, source.pack->written[at].address + source.pack->written[at].bytes);
        if (indirect) touched.emplace_back(dispatch.operation.dispatch.indirectAddress, dispatch.operation.dispatch.indirectAddress + 3u * sizeof(std::uint32_t));
        if (!touched.empty() && RouteMemory::UploadsPendingNowOverlappingRanges(touched)) return Miss::Uploads;
    }
    const auto bound = setup->pipeline->Bound();
    const std::span<const std::uint32_t> offsets(next.offsets[0].data(), chain.wordCounts[0]);
    if (DrawChain::ShortDispatches() == DrawChain::Mode::Compare && computeCompareTurn++ % DrawChain::CompareDispatchEvery() == 0u) {
        expectCompute(dispatch, bound, chain, next, arguments, argumentOffset);
        return Miss::None;
    }
    runAccessScratch.clear();
    for (const auto& [begin, end] : computeWrites) runAccessScratch.push_back({begin, end, Graphics::Recorder::RunAccessBuffer | Graphics::Recorder::RunAccessWritten});
    for (auto at = packed->writtenBegin; at < packed->writtenEnd; ++at) runAccessScratch.push_back({source.pack->written[at].address, source.pack->written[at].address + source.pack->written[at].bytes, Graphics::Recorder::RunAccessBuffer | Graphics::Recorder::RunAccessWritten});
    for (const auto& [begin, end] : hand.chainImages) runAccessScratch.push_back({begin, end, Graphics::Recorder::RunAccessImage});
    for (const auto& record : writtenRecords) runAccessScratch.push_back({record->key.address, record->key.address + record->key.bytes, Graphics::Recorder::RunAccessImage | Graphics::Recorder::RunAccessWritten});
    if (indirect) runAccessScratch.push_back({dispatch.operation.dispatch.indirectAddress, dispatch.operation.dispatch.indirectAddress + 3u * sizeof(std::uint32_t), Graphics::Recorder::RunAccessBuffer | Graphics::Recorder::RunAccessIndirect});
    mergeRunAccesses(runAccessScratch);
    const auto queueKey = static_cast<std::uint32_t>(dispatch.operation.queue) + 1u;
    const std::uint64_t epoch = dispatch.operation.barrierEpoch;
    const bool epochWasOpen = recorder.RunOpenIn(queueKey, epoch);
    bool joined = false;
    VkAccessFlags covered = 0u;
    emitted = true;
    const auto commands = recorder.OverlapCommands(queueKey, {}, runAccessScratch, &covered, joined, Graphics::PassBreak::Dispatch, nullptr, {}, epoch);
    if (joined) {
        totals.dispatchesOverlapped++;
        ++computeCounts.joined;
    } else if (starts) {
        totals.dispatchesAfterOther++;
        ++computeCounts.started;
        startDispatches(context, commands, covered, true);
    } else {
        totals.dispatchesInConflict++;
        if (epochWasOpen) totals.dispatchesClashing++;
        separateDispatch(context, commands, covered, indirect);
    }
    argumentChecks.Enter(serial, joined);
    if (!joined) checkArgumentsAhead(context, recorder, commands, serial, completed, {indirect ? dispatch.operation.dispatch.indirectAddress : 0u, indirect && !argumentsChecked ? argumentDevice : 0u, RefusedIndirectDispatchGroups});
    if (indirect && !argumentsChecked) {
        const auto address = dispatch.operation.dispatch.indirectAddress;
        if (const auto* checked = argumentChecks.Find(address, argumentDevice, RefusedIndirectDispatchGroups); checked != nullptr) {
            arguments = handleFrom<VkBuffer>(checked->buffer);
            argumentOffset = checked->offset;
            if (checked->ahead) totals.argumentChecksReused++;
        } else if (checkDispatchArguments(recorder, commands, serial, completed, argumentDevice, arguments, argumentOffset, RefusedIndirectDispatchGroups, false)) {
            argumentChecks.Add({address, argumentDevice, RefusedIndirectDispatchGroups, handleBits(arguments), argumentOffset, false});
        }
    }
    context.BindComputePipeline(commands, bound);
    if (std::exchange(setup->named, bound) != bound) Downgrades::NotePipeline(handleBits(bound), stage.program.codeAddress, stage.program.result->spirv.ContentHash().low);
    const auto bind = cmdBindDescriptorSetsFn != nullptr ? cmdBindDescriptorSetsFn : context.Resolved(&Graphics::DeviceFunctions::cmdBindDescriptorSets, "vkCmdBindDescriptorSets");
    if (pushSet) {
        std::array<VkDescriptorBufferInfo, 8> pushInfos{};
        std::array<VkWriteDescriptorSet, 8> pushWrites{};
        const std::uint32_t pushWriteCount = setup->pushWriteCount;
        std::uint32_t wordIdx = 0u;
        const VkDeviceSize ringBytes = ring->Bytes().size();
        for (std::uint32_t idx = 0u; idx < pushWriteCount; ++idx) {
            const auto kind = setup->pushBindingKind[idx];
            if (kind == 0u) {
                const auto offset = offsets[wordIdx++];
                pushInfos[idx] = {ring->Handle(), offset, std::min<VkDeviceSize>(DynamicWordsRange, ringBytes - offset)};
            } else if (kind == 1u) {
                pushInfos[idx] = {chain.pageTable, 0u, VK_WHOLE_SIZE};
            } else {
                pushInfos[idx] = {pushFault, 0u, VK_WHOLE_SIZE};
            }
            VkWriteDescriptorSet write{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
            write.dstBinding = setup->pushDstBinding[idx];
            write.descriptorCount = 1u;
            write.descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
            write.pBufferInfo = &pushInfos[idx];
            pushWrites[idx] = write;
        }
        if (pushWriteCount != 0u) {
            const auto pushDesc = cmdPushDescriptorSetFn != nullptr ? cmdPushDescriptorSetFn : context.Resolved(&Graphics::DeviceFunctions::cmdPushDescriptorSet, "vkCmdPushDescriptorSetKHR");
            pushDesc(commands, VK_PIPELINE_BIND_POINT_COMPUTE, setup->pipeline->layout, ShaderRecompiler::RuntimeAbi::DescriptorSet, pushWriteCount, pushWrites.data());
        }
    } else {
        bindComputeSet(hand, bind, commands, setup->pipeline->layout, ShaderRecompiler::RuntimeAbi::DescriptorSet, chain.sets[0], offsets);
    }
    const auto computeLayout = setup->pipeline->layout;
    const auto computeHeapSet = chain.heap->Set();
    if (!joined || commands != lastComputeHeapCmd || serial != lastComputeHeapSerial || computeLayout != lastComputeHeapLayout || computeHeapSet != lastComputeHeapSet) {
        bindComputeSet(hand, bind, commands, computeLayout, ShaderRecompiler::RuntimeAbi::DirectHeapSet, computeHeapSet, {});
        lastComputeHeapCmd = commands;
        lastComputeHeapSerial = serial;
        lastComputeHeapLayout = computeLayout;
        lastComputeHeapSet = computeHeapSet;
    }
    if (!stage.program.words.pushConstants.empty()) {
        const auto push = cmdPushConstantsFn != nullptr ? cmdPushConstantsFn : context.Function<PFN_vkCmdPushConstants>("vkCmdPushConstants");
        push(commands, setup->pipeline->layout, VK_SHADER_STAGE_COMPUTE_BIT, 0u, Graphics::ComputePushConstantBytes, next.block.data());
    }
    noteFaultToken(context, recorder, commands, dispatch.stages, FaultStage::compute, indirect ? "dispatch indirect" : "dispatch", groups[0], groups[1] * groups[2]);
    static const bool timesPrograms = std::getenv("APS5_PROFILE_GPU_DISPATCHES") != nullptr;
    const auto timing = recorder.BeginGpuTiming(timesPrograms ? (std::uint64_t{0x7ed} << 48u) | (Downgrades::ProgramHash(stage.program.codeAddress) >> 16u) : DispatchTimingKey);
    if (indirect) {
        const auto dispInd = cmdDispatchIndirectFn != nullptr ? cmdDispatchIndirectFn : context.Resolved(&Graphics::DeviceFunctions::cmdDispatchIndirect, "vkCmdDispatchIndirect");
        dispInd(commands, arguments, argumentOffset);
        totals.indirectDispatches++;
    } else {
        const auto disp = cmdDispatchFn != nullptr ? cmdDispatchFn : context.Resolved(&Graphics::DeviceFunctions::cmdDispatch, "vkCmdDispatch");
        disp(commands, groups[0], groups[1], groups[2]);
    }
    recorder.EndGpuTiming(timing);
    recorder.DeferDispatchBarrier(queueKey, {}, runAccessScratch, {}, epoch);
    chain.current ^= 1u;
    keepCompute(recorder, *setup, dispatch, serial);
    for (const auto& [record, aspectMask] : computeDepthWrites) record->NotePlaneWrites(aspectMask);
    computeDepthWrites.clear();
    if (writtenRecords.empty()) noteComputeWrites(dispatch);
    else noteComputeStores(context, recorder, dispatch);
    return Miss::None;
}

inline bool DrawRecorder::readyDispatch(const Context& context, const std::shared_ptr<const Resolve::ResolvedDraw>& offer, ComputeSetup* setup) {
    const auto& dispatch = *offer;
    auto* const table = Resolve::Surfaces();
    if (context.recorder == nullptr || table == nullptr || setup == nullptr || (setup->vain >= DispatchReadyTries && (++setup->waits % DispatchReadyPause) != 0u)) return false;
    const auto& stage = dispatch.stages.front();
    recordingProgram = stage.program.codeAddress;
    drawTargets.clear();
    writtenRecords.clear();
    stageStorageImages.clear();
    if (runNotes.Pending()) flushRunNotes(RecordPlans::Flush::Reader);
    guardStream(dispatch);
    const bool collectedWriters = writeBackForReaders(context, dispatch, true, false);
    handOverForWriters(context, dispatch, collectedWriters);
    if (!stage.deferredImages.empty()) {
        const StageOverrideScope overrides(*this, 1u);
        auto& written = writtenTexturesScratch;
        written.clear();
        std::string reason;
        const bool bound = bindDeferredImages(context, stage, stageOverridesScratch[0], written, reason, 0, 0, &dispatch);
        written.clear();
        writtenRecords.clear();
        stageStorageImages.clear();
        if (!bound) return false;
    }
    if (table->HasWork() || table->HasEvicted()) drainSurfaces(context, *context.recorder);
    if (RouteMemory::UploadsPendingNow()) recordUploads(*context.recorder);
    compute.chainScope = {};
    ++computeCounts.readied;
    return true;
}

inline void DrawRecorder::keepCompute(Graphics::Recorder& recorder, ComputeSetup& setup, const Resolve::ResolvedDraw& dispatch, std::uint64_t serial) {
    if (std::exchange(setup.keptSerial, serial) != serial) {
        recorder.Keep(setup.pipeline);
        if (setup.chain.pageTable != VK_NULL_HANDLE && cachedMirrorTable != nullptr && (keptMirrorTableSerial != serial || keptMirrorTableHandle != setup.chain.pageTable)) {
            keptMirrorTableSerial = serial;
            keptMirrorTableHandle = setup.chain.pageTable;
            recorder.Keep(cachedMirrorTable);
        }
    }
    for (const auto& owner : dispatch.stages.front().owners) keepOwnerOnce(recorder, serial, owner);
}

inline void DrawRecorder::noteComputeWrites(const Resolve::ResolvedDraw& dispatch) {
    if (computeWrites.empty()) return;
    noteMetadataWrites(dispatch);
    if (RecordPlans::Enabled()) deferRunNotes(computeWrites, "dispatch writes");
    else Events::NoteRanges(computeWrites, 0, "dispatch writes");
    for (const auto& [begin, end] : computeWrites) MemoryCore::Get().Pages().NoteGpuWritten(begin, end - begin);
}

inline void DrawRecorder::noteComputeStores(const Context& context, Graphics::Recorder& recorder, const Resolve::ResolvedDraw& dispatch) {
    ++computeCounts.stored;
    flushRunNotes(RecordPlans::Flush::Records);
    recordingProgram = dispatch.stages.front().program.codeAddress;
    noteStorageWrites(context, recorder, {}, Downgrades::ProgramHash(recordingProgram));
    computeStored.swap(writtenRecords);
    writtenRecords.clear();
    if (!computeWrites.empty()) noteMetadataWrites(dispatch);
    std::erase_if(computeWrites, [&](const auto& range) {
        return std::ranges::any_of(computeStored, [&](const auto& record) { return record->key.address <= range.first && range.second <= record->key.address + record->key.bytes; });
    });
    if (!computeWrites.empty()) {
        Events::NoteRanges(computeWrites, 0, "dispatch writes");
        restampOwnRecords(computeStored, computeWrites);
        for (const auto& [begin, end] : computeWrites) {
            MemoryCore::Get().Pages().NoteGpuWritten(begin, end - begin);
        }
    }
    computeStored.clear();
}

inline void DrawRecorder::expectCompute(const Resolve::ResolvedDraw& dispatch, VkPipeline pipeline, const Chain& chain, const ChainDraw& next, VkBuffer arguments, VkDeviceSize argumentOffset) {
    auto& expected = computeExpected;
    expected.dispatch = &dispatch;
    expected.pipeline = pipeline;
    expected.set = chain.sets[0];
    std::copy_n(next.block.begin(), expected.block.size(), expected.block.begin());
    expected.words.clear();
    for (std::uint32_t index = 0; index < chain.packed.blockCount; ++index) {
        const auto from = chain.packed.blocks[index].at;
        const auto to = index + 1u < chain.packed.blockCount ? chain.packed.blocks[index + 1u].at : chain.packed.Bytes();
        const auto bytes = ring->Bytes().subspan(next.offsets[0][index], to - from);
        expected.words.emplace_back(bytes.begin(), bytes.end());
    }
    expected.arguments = arguments;
    expected.argumentOffset = argumentOffset;
}

inline void DrawRecorder::compareCompute(const Resolve::ResolvedDraw& dispatch, std::span<const Resolve::ResolvedStage> stages, VkPipeline pipeline, VkDescriptorSet set, std::span<const std::byte> block, std::span<const std::uint32_t> offsets, VkBuffer arguments, VkDeviceSize argumentOffset) {
    auto& expected = computeExpected;
    if (std::exchange(expected.dispatch, nullptr) != &dispatch) return;
    const auto& stage = stages.front();
    const auto& program = stage.program;
    const bool known = program.variant != nullptr;
    const auto difference = [&]() -> std::string {
        if (expected.pipeline != pipeline) return "pipeline";
        if (expected.set != set) return "descriptor set";
        if (expected.words.size() != offsets.size()) return "count of word blocks";
        for (std::size_t index = 0; index < offsets.size(); ++index) {
            std::size_t bytes = 0;
            std::size_t seen = 0;
            bool data = false;
            for (const auto& binding : dispatch.layout.bindings) {
                if (!isDynamicWordsBinding(binding) || seen++ != index) continue;
                data = DrawInputs::ShaderDataBinding(stage, binding.index);
                bytes = std::max<std::size_t>({DrawInputs::WordsOf(program.words, program, binding.index).size_bytes(), data && !stage.deferredImages.empty() ? (static_cast<std::size_t>(program.result->directSlotDword) + stage.slots.size()) * sizeof(std::uint32_t) : 0u, data && known ? static_cast<std::size_t>(program.variant->info.bindings.ShaderDataDwords()) * sizeof(std::uint32_t) : 0u});
                break;
            }
            if (bytes > expected.words[index].size()) return "size of word block " + std::to_string(index);
            const auto held = ring->Bytes().subspan(offsets[index], bytes);
            const std::vector<std::byte> usual(held.begin(), held.end());
            if (!chainBlockSame(dispatch, 0u, data && known, std::span<const std::byte>(expected.words[index]).first(bytes), usual)) return "words of block " + std::to_string(index);
        }
        const auto pushed = program.words.pushConstants.size();
        if (pushed != 0u && !chainBlockSame(dispatch, 0u, known && program.variant->info.bindings.UsesPushData(), std::span<const std::byte>(expected.block).first(pushed), block.first(pushed))) return "push data" + firstDifference(std::span<const std::byte>(expected.block).first(pushed), block.first(pushed), dispatch);
        if (dispatch.operation.dispatch.indirect && expected.arguments != ring->Handle() && arguments != ring->Handle() && (expected.arguments != arguments || expected.argumentOffset != argumentOffset)) return "arguments";
        return {};
    }();
    ++computeCounts.compared;
    if (difference.empty()) return;
    ++computeCounts.differed;
    if (computeDifferences++ < 64u) std::fprintf(stderr, "[recode-short-dispatch-differs] program %016llx: %s\n", static_cast<unsigned long long>(Downgrades::ProgramHash(program.codeAddress)), difference.c_str());
}

inline std::string DrawRecorder::firstDifference(std::span<const std::byte> mine, std::span<const std::byte> usual, const Resolve::ResolvedDraw& dispatch) {
    for (std::size_t at = 0; at + sizeof(std::uint64_t) <= mine.size() && at + sizeof(std::uint64_t) <= usual.size(); at += sizeof(std::uint32_t)) {
        std::uint64_t left = 0;
        std::uint64_t right = 0;
        std::memcpy(&left, mine.data() + at, sizeof(left));
        std::memcpy(&right, usual.data() + at, sizeof(right));
        if (static_cast<std::uint32_t>(left) == static_cast<std::uint32_t>(right)) continue;
        const auto& program = dispatch.stages.front().program;
        const auto first = program.variant != nullptr ? program.variant->info.bindings.KnownBufferDword() : 0u;
        char text[160];
        std::snprintf(text, sizeof(text), " at word %zu (known buffers from %u): %016llx, not %016llx", at / sizeof(std::uint32_t), first, static_cast<unsigned long long>(left), static_cast<unsigned long long>(right));
        return text;
    }
    return {};
}

inline std::string DrawRecorder::computeLine() {
    const auto& now = computeCounts;
    const auto& before = computeCountsBefore;
    const auto of = [&](std::uint64_t ComputeCounts::*member) { return static_cast<unsigned long long>(now.*member - before.*member); };
    const auto recorded = of(&ComputeCounts::recorded);
    char text[400];
    std::snprintf(text, sizeof(text), "[recode-short-dispatch] %llu dispatches on the short path (%.2f us each), %llu beside the one before, %llu at the start of a row, %llu storing images, %llu barrier steps, %llu programs prepared, %llu made ready first (%llu in vain); compared %llu, DIFFERED %llu; tries that failed took %.1f ms", recorded, recorded == 0u ? 0.0 : static_cast<double>(of(&ComputeCounts::nanoseconds)) / 1e3 / static_cast<double>(recorded), of(&ComputeCounts::joined), of(&ComputeCounts::started), of(&ComputeCounts::stored), of(&ComputeCounts::scopes), of(&ComputeCounts::opened), of(&ComputeCounts::readied), of(&ComputeCounts::readiedInVain), of(&ComputeCounts::compared), of(&ComputeCounts::differed), static_cast<double>(of(&ComputeCounts::missedNanoseconds)) / 1e6);
    std::string line = text;
    bool any = false;
    for (std::size_t index = 1; index < now.misses.size(); ++index) {
        const auto count = now.misses[index] - before.misses[index];
        if (count == 0u) continue;
        line += any ? ", " : "; normal path because ";
        line += DrawChain::MissName(static_cast<DrawChain::Miss>(index));
        line += ' ';
        line += std::to_string(count);
        any = true;
    }
    line += DrawChain::MissCostLine(now.misses, before.misses, now.missCosts, before.missCosts);
    computeCountsBefore = computeCounts;
    return line;
}

}

}
