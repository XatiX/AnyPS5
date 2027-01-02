#include "prx/libSceAgcDriver/Unified/src/DrawRecorder/Recorder.hpp"

namespace AgcDriver::Unified::Record {

namespace {

inline bool DrawRecorder::startsPasses() {
    static const bool enabled = [] {
        const char* const value = std::getenv("APS5_RECODE_PASS_STARTS");
        return value == nullptr || std::string_view(value) != "0";
    }();
    return enabled;
}

inline void DrawRecorder::orderPass(const Context& context, VkCommandBuffer commands) {
    const VkPipelineStageFlags srcStages = GuestShaderStages(context) | VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT | VK_PIPELINE_STAGE_HOST_BIT;
    Graphics::RecordMemoryBarrier(context, commands, srcStages, VK_PIPELINE_STAGE_ALL_GRAPHICS_BIT, VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT | VK_ACCESS_HOST_WRITE_BIT, VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT | VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_UNIFORM_READ_BIT | VK_ACCESS_INDIRECT_COMMAND_READ_BIT | VK_ACCESS_INDEX_READ_BIT | VK_ACCESS_VERTEX_ATTRIBUTE_READ_BIT);
}

inline bool DrawRecorder::settleTargets(VkCommandBuffer commands, const Graphics::Pipeline& pipeline, const Graphics::State& state, std::span<const std::shared_ptr<Images::Surface>> targetRecords, const std::shared_ptr<Images::DepthRecord>& depthRecord, const std::array<VkImageLayout, 8>& colorLayouts, VkImageLayout depthLayout, Graphics::Pipeline::BeginOps& beginOps) {
    beginOps.colorLayouts.fill(VK_IMAGE_LAYOUT_GENERAL);
    const bool clearsInPass = pipeline.DynamicRendering() && !state.rasterizerDiscard && state.renderLayers == 1u;
    const auto coversPass = [&](std::uint32_t width, std::uint32_t height) { return clearsInPass && state.renderExtent.width == width && state.renderExtent.height == height; };
    bool hasBeginOps = false;
    std::array<Images::VulkanSurface*, 8> surfaces{};
    const auto colorCount = std::min({targetRecords.size(), state.colors.size(), surfaces.size()});
    for (std::size_t index = 0; index < colorCount; ++index) {
        auto* const vulkan = dynamic_cast<Images::VulkanSurface*>(targetRecords[index]->device.get());
        surfaces[index] = vulkan;
        if (vulkan == nullptr || !vulkan->PendingClear()) continue;
        if (state.colors[index].partialWriteMask != 0u || index >= beginOps.clearColors.size() || !coversPass(vulkan->Resource().width, vulkan->Resource().height)) {
            vulkan->FlushPendingClear(commands);
            continue;
        }
        vulkan->TakePendingClear(beginOps.clearColors[index]);
        vulkan->TransitionForAttachmentClear(commands, colorLayouts[index]);
        beginOps.clearColorMask |= 1u << index;
        hasBeginOps = true;
    }
    if (depthRecord != nullptr && depthRecord->PendingClear()) {
        if (coversPass(depthRecord->Key().width, depthRecord->Key().height)) {
            float clearDepth = 1.0f;
            std::uint8_t clearStencil = 0u;
            depthRecord->TakePendingClear(clearDepth, clearStencil);
            depthRecord->TransitionForAttachmentClear(commands, depthLayout);
            beginOps.clearDepth = (depthRecord->Aspects() & VK_IMAGE_ASPECT_DEPTH_BIT) != 0u;
            beginOps.clearStencil = (depthRecord->Aspects() & VK_IMAGE_ASPECT_STENCIL_BIT) != 0u;
            beginOps.clearDepthStencil = {clearDepth, clearStencil};
            hasBeginOps = true;
        } else {
            depthRecord->FlushPendingClear(commands);
        }
    }
    for (std::size_t index = 0; index < colorCount && index < colorLayouts.size(); ++index) {
        auto* const vulkan = surfaces[index];
        if (vulkan == nullptr) continue;
        vulkan->EnsureLayout(commands, colorLayouts[index]);
        if (colorLayouts[index] == VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL) noteColorInAttachmentLayout(targetRecords[index]);
        if (!pipeline.DynamicRendering()) continue;
        beginOps.colorLayouts[index] = colorLayouts[index];
        beginOps.hasColorLayouts = true;
        hasBeginOps = true;
    }
    if (depthRecord != nullptr) {
        depthRecord->EnsureLayout(commands, depthLayout);
        if (depthLayout != VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL) noteDepthInAttachmentLayout(depthRecord);
        if (depthLayout != VK_IMAGE_LAYOUT_GENERAL) {
            beginOps.depthLayout = depthLayout;
            hasBeginOps = true;
        }
    }
    return hasBeginOps;
}

inline bool DrawRecorder::refusesStart(PassStartMiss why) {
    ++totals.passStartMisses[static_cast<std::size_t>(why)];
    return false;
}

inline PassStartMiss DrawRecorder::passFits(const Resolve::ResolvedDraw& draw) {
    const auto* const made = draw.aheadPipeline.Get();
    if (!draw.complete || draw.state == nullptr || draw.stages.empty()) return PassStartMiss::Shape;
    if (made == nullptr || made->shape == 0u) return PassStartMiss::Pipeline;
    if (layoutUsesGds(draw.layout)) return PassStartMiss::Shape;
    passReadsScratch.clear();
    startWritesScratch.clear();
    drawTargetsScratch.clear();
    const auto& state = *draw.state;
    const auto written = depthWritesOf(state);
    for (std::size_t index = 0; index < draw.uses.size(); ++index) {
        const auto& use = draw.uses[index];
        if (use.size == 0u) continue;
        const std::pair range{use.address, use.address + use.size};
        if (index >= draw.targetBegin && index < draw.targetEnd) {
            const bool readOnlyDepth = state.depth.has_value() && (((written & 1u) == 0u && state.depth->address != 0u && use.address == state.depth->address) || ((written & 2u) == 0u && state.depth->stencilAddress != 0u && use.address == state.depth->stencilAddress) || (written == 0u && state.depth->htileAddress != 0u && use.address == state.depth->htileAddress));
            if (!readOnlyDepth) drawTargetsScratch.push_back(range);
        } else if (use.write) {
            if (index >= draw.imageBegin || passStepOf(draw) == 0u) return PassStartMiss::BufferWrites;
            startWritesScratch.push_back(range);
        } else if (index >= draw.imageBegin) {
            passReadsScratch.push_back(range);
        }
    }
    return std::ranges::any_of(draw.stages, [this](const Resolve::ResolvedStage& stage) { return shaderUnattributedBdaAccess(stage).stores; }) ? PassStartMiss::AddressStores : PassStartMiss::None;
}

inline DrawRecorder::PassWish DrawRecorder::passWish(const Graphics::Recorder& recorder, const Resolve::ResolvedDraw& draw) const {
    if (!recorder.RenderPassOpen()) return PassWish::Closed;
    const auto& memo = recordTargetMemo;
    const auto& state = *draw.state;
    if (memo.recorder != recorder.Id() || memo.generation != recorder.RenderPassGeneration()) return PassWish::Foreign;
    if (state.colors.size() != memo.colors.size() || state.depth.has_value() != memo.depth.has_value()) return PassWish::Targets;
    if (!std::equal(state.colors.begin(), state.colors.end(), memo.colors.begin()) || (state.depth && !(*state.depth == *memo.depth))) return PassWish::Targets;
    const auto step = passStepOf(draw);
    const bool samplesDepth = memo.depthRecord != nullptr && std::ranges::any_of(passReadsScratch, [&](const auto& read) { return readsDepth(*memo.depthRecord, read); });
    return readsPassTargets(passReadsScratch, step) || (state.depth.has_value() && depthClash(step, samplesDepth, depthWritesOf(state) != 0u)) ? PassWish::Ordered : PassWish::None;
}

inline bool DrawRecorder::targetsTouched(const Graphics::Recorder& recorder, const Graphics::State& state, const std::shared_ptr<Images::DepthRecord>& depthRecord) {
    auto& touched = touchRangesScratch;
    touched.assign(drawTargetsScratch.begin(), drawTargetsScratch.end());
    for (const auto& color : state.colors) {
        const auto keys = color.dccAddress != 0u ? Graphics::DccKeyBytes(color.bytes) : 0u;
        if (keys != 0u) touched.emplace_back(color.dccAddress, color.dccAddress + keys);
        if (color.cmaskAddress != 0u && color.cmaskBytes != 0u) touched.emplace_back(color.cmaskAddress, color.cmaskAddress + color.cmaskBytes);
    }
    if (depthRecord != nullptr && state.depth.has_value() && state.depth->htileAddress != 0u && depthRecord->HtileBytes() != 0u) touched.emplace_back(state.depth->htileAddress, state.depth->htileAddress + depthRecord->HtileBytes());
    if (queuedStoresTouch(recorder, touched)) return true;
    if (!RouteMemory::PublishesSettled()) RouteMemory::AwaitPublishesOver(touched);
    return false;
}

inline bool DrawRecorder::suitsOpenPass(const Context& context, const Graphics::Recorder& recorder, const Graphics::State& state) {
    const auto& memo = recordTargetMemo;
    const auto generation = recorder.RenderPassGeneration();
    if (!memo.valid || memo.generation != generation || openPassGeneration != generation) return false;
    auto& views = viewsScratch;
    views.assign(memo.views.begin(), memo.views.end());
    if (state.depth.has_value()) views.push_back(memo.depthView);
    const auto key = Graphics::DrawRenderPassKey(context, state, views);
    views.clear();
    return key == openPassKey;
}

inline bool DrawRecorder::opensBase(Graphics::Recorder& recorder, const std::shared_ptr<const Resolve::ResolvedDraw>& offer) {
    const auto generation = recorder.RenderPassGeneration();
    settleTargetMemo();
    const auto* const depth = recordTargetMemo.depthRecord.get();
    if (!recordTargetMemo.valid || (depth != nullptr && (depth->PendingClear() || depth->HasPendingUpdates())) || !targetsSettled(*offer->state)) return refusesStart(PassStartMiss::Unwanted);
    dropChains();
    passBase.opener = offer;
    passBase.recorder = recorder.Id();
    passBase.generation = generation;
    passBase.serial = recorder.OpenBatchSerial();
    passBase.clearGeneration = metadataClears != nullptr ? metadataClears->PendingGeneration() : 0u;
    passBase.passKey = openPassKey;
    passBase.fenced = recorder.RenderPassFenced();
    passBase.open = true;
    drawChainOpen().store(true, std::memory_order_release);
    ++totals.passBasesOpened;
    return true;
}

inline bool DrawRecorder::startPass(const Context& context, const std::shared_ptr<const Resolve::ResolvedDraw>& offer, const Pm4::DrawParameters& parameters, DrawChain::Miss miss) {
    const auto& draw = *offer;
    auto* const recorder = context.recorder;
    auto* const table = Resolve::Surfaces();
    if (!startsPasses() || !context.oneImageLayout || recorder == nullptr || table == nullptr || device != context.device || ringAddress == 0u || !chainAllowed() || DrawChain::Held() < 2u) return false;
    if (Downgrades::Watching() || nanCensus().draws != 0u || frameCapture().ops != 0u || dumpsRecords() || hangMarking()) return false;
    if (Resolve::StorageHeapPressure() || !pendingTableStores.empty()) return refusesStart(PassStartMiss::Memory);
    if (const auto fits = passFits(draw); fits != PassStartMiss::None) return refusesStart(fits);
    auto wish = passWish(*recorder, draw);
    if (wish == PassWish::Foreign) return refusesStart(PassStartMiss::Unwanted);
    const auto& state = *draw.state;
    if (wish == PassWish::None && !suitsOpenPass(context, *recorder, state)) wish = PassWish::Targets;
    const bool passMatchesOpen = (main.chain->open && main.chain->recorder == recorder->Id() && main.chain->generation == recorder->RenderPassGeneration() && main.chain->serial == recorder->OpenBatchSerial())
        || (passBase.open && passBase.recorder == recorder->Id() && passBase.generation == recorder->RenderPassGeneration() && passBase.serial == recorder->OpenBatchSerial());
    if (wish == PassWish::None && miss == DrawChain::Miss::Pass && recorder->RenderPassOpen() && passMatchesOpen) wish = PassWish::Ordered;
    const bool hasUnregisteredWrites = !startWritesScratch.empty() && (!recorder->RenderPassOpen() || std::ranges::any_of(startWritesScratch, [&](const auto& range) { return !isRegisteredWrite(range, recorder->OpenBatchSerial()); }));
    if (wish == PassWish::None && !readySolves(miss) && !hasUnregisteredWrites) return opensBase(*recorder, offer);
    const auto generation = recorder->RenderPassOpen() ? recorder->RenderPassGeneration() : 0u;
    const auto openSerialBefore = recorder->OpenBatchSerial();
    const auto& made = *draw.aheadPipeline.Get();
    auto& pipeSlot = batchPipelines[static_cast<std::size_t>((made.hash * 0x9e3779b97f4a7c15ull) >> 58u)];
    std::shared_ptr<Graphics::Pipeline> pipeline;
    if (openSerialBefore != 0u && pipeSlot.serial == openSerialBefore && pipeSlot.hash == made.hash && pipeSlot.pipeline != nullptr && !made.pipeline.owner_before(pipeSlot.pipeline) && !pipeSlot.pipeline.owner_before(made.pipeline)) {
        pipeline = pipeSlot.pipeline;
    } else {
        pipeline = Graphics::TouchCachedPipeline(context, made.hash, std::static_pointer_cast<Graphics::Pipeline>(made.pipeline.lock()));
        if (pipeline != nullptr && openSerialBefore != 0u) pipeSlot = {made.hash, openSerialBefore, 0u, pipeline};
    }
    if (pipeline == nullptr || !pipeline->DynamicRendering()) return refusesStart(PassStartMiss::Pipeline);
    if (runNotes.Pending()) flushRunNotes(RecordPlans::Flush::Reader);
    recordingProgram = draw.stages.back().program.codeAddress;
    noteDrawTargets(draw);
    guardStream(draw);
    if (!pendingGhosts.empty()) flushGhostsUnderInputs(context, draw, parameters);
    static_cast<void>(writeBackForReaders(context, draw, false));
    promoteTargets(context, draw);
    const auto drain = [&] {
        drawingDepth = state.depth ? state.depth->address : 0u;
        drainSurfaces(context, *recorder);
        drawingDepth = 0u;
    };
    std::string reason;
    if (!bindsImagesAhead(context, draw) || !bindsTablesAhead(context, draw) || !prepareGpuImages(context, draw, reason)) return refusesStart(PassStartMiss::Images);
    const auto imagesCreations = table->Creations();
    const auto imagesRetirements = table->Retirements();
    const auto imagesDepthGen = Images::Depths().Generation();
    const auto imagesClearGen = metadataClears != nullptr ? metadataClears->PendingGeneration() : 0u;
    const auto imagesSharedSerial = Events::Shared().Serial();
    const bool imagesReadyAhead = std::ranges::none_of(draw.stages, tableImagesDeferred);
    drain();
    if (!startWritesScratch.empty()) {
        if (queuedStoresTouch(*recorder, startWritesScratch)) return refusesStart(PassStartMiss::QueuedStores);
        if (!recorder->RenderPassOpen() || std::ranges::any_of(startWritesScratch, [&](const auto& range) { return !isRegisteredWrite(range, recorder->OpenBatchSerial()); })) {
            recorder->OpenBatch();
            if (!registerBufferWrites(context, draw, recorder->OpenBatchSerial(), startWritesScratch, true)) return refusesStart(PassStartMiss::BufferWrites);
        } else {
            Events::NoteRanges(startWritesScratch, 0, "draw buffer writes");
            bool evicted = false;
            for (const auto& [begin, end] : startWritesScratch) {
                evicted |= main.chainRanges.Remove(begin, end - begin);
                evicted |= std::erase_if(main.chainVertices, [&](const VertexRange& held) { return held.address < end && begin < held.address + held.bytes; }) != 0u;
            }
            if (evicted) ++main.chainRangesEpoch;
        }
    }
    if (miss == DrawChain::Miss::UnnamedReads) {
        if (recorder->HasQueuedKeyStores()) recorder->FlushKeyStores();
        if (recorder->HasQueuedStores()) recorder->FlushStores();
        if (!RouteMemory::PublishesSettled() && !RouteMemory::PublishesCovered()) RouteMemory::AwaitPublishes();
        if (RouteMemory::UploadsAnnounced()) recordUploads(*recorder);
    }
    if (wish == PassWish::None) {
        if ((miss == DrawChain::Miss::Uploads || !startWritesScratch.empty()) && RouteMemory::UploadsAnnounced()) recordUploads(*recorder);
        if (recorder->RenderPassOpen() && recorder->RenderPassGeneration() == generation && suitsOpenPass(context, *recorder, state)) return opensBase(*recorder, offer);
        wish = recorder->RenderPassOpen() ? PassWish::Targets : PassWish::Closed;
    }
    auto& views = viewsScratch;
    auto& owners = ownersScratch;
    auto& targetRecords = targetRecordsScratch;
    struct ClearScratch {
        std::vector<std::shared_ptr<void>>& owners;
        std::vector<std::shared_ptr<Images::Surface>>& targetRecords;
        ~ClearScratch() {
            owners.clear();
            targetRecords.clear();
        }
    } const cleared{owners, targetRecords};
    views.clear();
    owners.clear();
    targetRecords.clear();
    recordTargetMemo.valid = false;
    std::shared_ptr<Images::DepthRecord> depthRecord;
    if (!crossPassTargetsFromCache(context, *recorder, state, views, owners, targetRecords, depthRecord) && !findTargets(context, *recorder, draw, views, owners, targetRecords, depthRecord, reason)) return refusesStart(PassStartMiss::Targets);
    if (table->HasWork()) drain();
    if (depthRecord != nullptr && depthRecord->HasPendingUpdates()) return refusesStart(PassStartMiss::DepthUpdates);
    if (targetsTouched(*recorder, state, depthRecord) || (!startWritesScratch.empty() && queuedStoresTouch(*recorder, startWritesScratch))) return refusesStart(PassStartMiss::QueuedStores);
    if (RouteMemory::UploadsPendingNow()) recordUploads(*recorder);
    const bool dynamicPass = pipeline->DynamicRendering();
    const auto framebuffer = dynamicPass ? std::shared_ptr<Graphics::Framebuffer>{} : pipeline->AcquireFramebuffer(views, owners, state.renderExtent, state.renderLayers);
    recorder->OpenBatch();
    const auto key = Graphics::DrawRenderPassKey(context, state, views);
    if (wish == PassWish::Targets && recorder->RenderPassOpen() && openPassGeneration == recorder->RenderPassGeneration() && openPassKey == key) return refusesStart(PassStartMiss::SamePass);
    if (auto* const gpuTable = GpuImages::Installed(); gpuTable != nullptr && !recorder->RenderPassOpen()) gpuTable->PrepareBatch(*recorder);
    Graphics::PassAccess access{{}, {}, {}, {}};
    access.step = passStepOf(draw);
    const auto start = recorder->StartDrawPass(key, wish == PassWish::Ordered, true, access);
    if (start.continued) return refusesStart(PassStartMiss::Continued);
    ++totals.passesBegun;
    ++totals.passesStarted;
    ++totals.passBreaks[static_cast<std::size_t>(start.reason)];
    passTargets.assign(drawTargetsScratch.begin(), drawTargetsScratch.end());
    passDepth = {depthRecord, 0u, 0u};
    recorder->PrepareSampleSlot();
    if (start.barrier || !startWritesScratch.empty()) orderPass(context, start.commands);
    static constexpr std::array<VkImageLayout, 8> layouts{
        VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_GENERAL,
        VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_GENERAL};
    Graphics::Pipeline::BeginOps beginOps{};
    const bool hasBeginOps = settleTargets(start.commands, *pipeline, state, targetRecords, depthRecord, layouts, VK_IMAGE_LAYOUT_GENERAL, beginOps);
    auto* const prep = findChainPrep(draw);
    std::uint32_t fragOutputs = 0u;
    if (prep != nullptr) {
        fragOutputs = prep->fragOutputs;
    } else {
        auto& shaders = shadersScratch;
        shaders.clear();
        for (const auto& stage : draw.stages) shaders.push_back({stage.program.stage, stage.program.result.get(), stage.program.pushOffset});
        fragOutputs = fragmentOutputs(shaders);
    }
    const auto masked = maskedOutputs(state, fragOutputs);
    if (dynamicPass) {
        pipeline->Begin(recorder->GraphicsState(), views, state.renderExtent, state, masked ? &*masked : nullptr, false, VK_IMAGE_LAYOUT_GENERAL, hasBeginOps ? &beginOps : nullptr);
    } else {
        pipeline->Begin(recorder->GraphicsState(), *framebuffer, state.renderExtent, state, masked ? &*masked : nullptr, false, VK_IMAGE_LAYOUT_GENERAL, hasBeginOps ? &beginOps : nullptr);
    }
    lastGraphicsHeapLayout = VK_NULL_HANDLE;
    lastGraphicsHeapSet = VK_NULL_HANDLE;
    recorder->LeaveRenderPassOpen(key, Graphics::Recorder::NoTiming, true, access);
    const auto openSerialAfter = recorder->OpenBatchSerial();
    if (pipeSlot.serial == openSerialAfter && pipeSlot.hash == made.hash && pipeSlot.pipeline == pipeline) {
        if (pipeSlot.keptSerial != openSerialAfter) {
            recorder->Keep(pipeline);
            pipeSlot.keptSerial = openSerialAfter;
        }
    } else {
        recorder->Keep(pipeline);
        pipeSlot = {made.hash, openSerialAfter, openSerialAfter, pipeline};
    }
    if (dynamicPass) {
        for (const auto& owner : owners) {
            if (owner != nullptr) keepOwnerOnce(*recorder, openSerialAfter, owner);
        }
    } else {
        recorder->Keep(framebuffer);
    }
    openPassKey = key;
    openPassGeneration = recorder->RenderPassGeneration();
    rememberRecordTargets(*recorder, state, views, targetRecords, depthRecord);
    if (tapePass.IsOpen()) tapePass.Close();
    dropChains();
    if (!recordTargetMemo.valid || (depthRecord != nullptr && depthRecord->PendingClear())) return refusesStart(PassStartMiss::NotKept);
    if (!startWritesScratch.empty()) {
        if (std::ranges::any_of(startWritesScratch, [&](const auto& range) { return !isRegisteredWrite(range, openSerialAfter); })) {
            static_cast<void>(registerBufferWrites(context, draw, openSerialAfter, startWritesScratch, true));
        }
    }
    passBase.opener = offer;
    passBase.recorder = recorder->Id();
    passBase.generation = openPassGeneration;
    passBase.serial = openSerialAfter;
    passBase.clearGeneration = metadataClears != nullptr ? metadataClears->PendingGeneration() : 0u;
    passBase.passKey = key;
    passBase.fenced = true;
    passBase.open = true;
    drawChainOpen().store(true, std::memory_order_release);
    const auto nowClearGen = metadataClears != nullptr ? metadataClears->PendingGeneration() : 0u;
    const auto nowDepthGen = Images::Depths().Generation();
    const auto nowSharedSerial = Events::Shared().Serial();
    passStartHandoff = {
        offer.get(),
        pipeline,
        prep,
        passBase.recorder,
        passBase.generation,
        passBase.serial,
        table->Creations(),
        table->Retirements(),
        nowDepthGen,
        nowClearGen,
        nowSharedSerial,
        imagesReadyAhead && !main.computes && table->Creations() == imagesCreations && table->Retirements() == imagesRetirements && nowDepthGen == imagesDepthGen && nowClearGen == imagesClearGen && nowSharedSerial == imagesSharedSerial
    };
    return true;
}

inline bool DrawRecorder::bindsImagesAhead(const Context& context, const Resolve::ResolvedDraw& draw) {
    if (directImages(main, *context.recorder, draw) == DrawChain::Miss::None) return true;
    const auto stores = [](const Heap::DeferredImage& deferred) { return (deferred.request.flags & Heap::RequestFlag::Storage) != 0u; };
    if (std::ranges::any_of(draw.stages, [&](const Resolve::ResolvedStage& stage) { return std::ranges::any_of(stage.deferredImages, stores); })) return false;
    const StageOverrideScope overrides(*this, draw.stages.size());
    const auto [feedbackDepth, feedbackStencil] = depthFeedbackOf(context, draw);
    auto& written = writtenTexturesScratch;
    written.clear();
    std::string reason;
    bool bound = true;
    for (std::size_t index = 0; bound && index < draw.stages.size(); ++index) {
        if (!draw.stages[index].deferredImages.empty()) bound = bindDeferredImages(context, draw.stages[index], stageOverridesScratch[index], written, reason, feedbackDepth, feedbackStencil);
    }
    written.clear();
    writtenRecords.clear();
    stageStorageImages.clear();
    return bound && directImages(main, *context.recorder, draw) == DrawChain::Miss::None;
}

inline bool DrawRecorder::bindsTablesAhead(const Context& context, const Resolve::ResolvedDraw& draw) {
    if (std::ranges::none_of(draw.stages, tableImagesDeferred)) return true;
    const StageOverrideScope overrides(*this, draw.stages.size());
    std::string reason;
    for (std::size_t index = 0; index < draw.stages.size(); ++index) {
        const auto& stage = draw.stages[index];
        if (!tableImagesDeferred(stage)) continue;
        if (!bindTableImages(context, stage, stageOverridesScratch[index].tableMap, reason, 0u, 0u) || lastTableEntry == nullptr || !lastTableEntry->storagePositions.empty()) return false;
    }
    return true;
}

inline void DrawRecorder::flushGhostsUnderInputs(const Context& context, const Resolve::ResolvedDraw& draw, const Pm4::DrawParameters& parameters) {
    auto& ranges = drawReadRangesScratch;
    ranges.clear();
    if (!draw.stages.empty()) {
        for (const auto& attribute : draw.stages.front().program.vertexAttributes) {
            const auto address = DrawInputs::VertexAddress(attribute);
            const auto extent = Graphics::VertexBufferExtent(attribute);
            if (address != 0u && extent != 0u) ranges.emplace_back(address, extent);
        }
    }
    if (parameters.indirect.has_value()) {
        const auto bytes = parameters.indirect->RangeBytes();
        if (parameters.indirect->arguments != 0u && bytes != 0u) ranges.emplace_back(parameters.indirect->arguments, bytes);
        if (parameters.indirect->countIndirect && parameters.indirect->countAddress != 0u) ranges.emplace_back(parameters.indirect->countAddress, sizeof(std::uint32_t));
    }
    if (parameters.indexed && parameters.indexAddress != 0u && parameters.indexCount != 0u && parameters.indexSize != 0u) ranges.emplace_back(parameters.indexAddress, static_cast<std::uint64_t>(parameters.indexCount) * parameters.indexSize);
    if (!ranges.empty()) flushPendingGhostsIn(context, *context.recorder, ranges);
}

}

}
