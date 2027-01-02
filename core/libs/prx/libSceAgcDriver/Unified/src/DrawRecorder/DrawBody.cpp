#include "prx/libSceAgcDriver/Unified/src/DrawRecorder/Recorder.hpp"

namespace AgcDriver::Unified::Record {

namespace {

std::atomic<std::uint32_t> meshTraceLines{0};
std::atomic<std::uint32_t> layeredTraceLines{0};
std::atomic<std::uint32_t> inputRefusalLines{0};

std::array<RecordPlans::Operand, 3> indexOperandsOf(std::span<std::uint64_t> patch, std::uint16_t first, const DrawInput& input, std::uint32_t size) {
    const auto type = size == 2u ? VK_INDEX_TYPE_UINT16 : VK_INDEX_TYPE_UINT32;
    const std::array<std::uint64_t, 3> values{reinterpret_cast<std::uintptr_t>(input.buffer), input.offset, static_cast<std::uint64_t>(type)};
    std::array<RecordPlans::Operand, 3> operands;
    for (std::uint16_t i = 0; i < values.size(); ++i) {
        const auto at = static_cast<std::uint16_t>(first + i);
        patch[at] = values[i];
        operands[i] = {RecordPlans::Source::Patched, at, values[i]};
    }
    return operands;
}

void mergeInputsInto(std::vector<InputRange>& ranges, std::vector<std::pair<std::uint64_t, std::uint64_t>>& unions) {
    unions.clear();
    std::array<std::size_t, 32> orderStack;
    std::span<std::size_t> order;
    if (ranges.size() <= orderStack.size()) {
        order = std::span<std::size_t>(orderStack.data(), ranges.size());
    } else {
        static FastTls<std::vector<std::size_t>> orderHeapTls;
        auto& orderHeap = orderHeapTls.Get();
        orderHeap.resize(ranges.size());
        order = std::span<std::size_t>(orderHeap.data(), ranges.size());
    }
    std::iota(order.begin(), order.end(), std::size_t{0});
    std::ranges::sort(order, {}, [&](std::size_t index) { return ranges[index].begin; });
    for (const auto index : order) {
        auto& range = ranges[index];
        if (!unions.empty() && range.begin < unions.back().second) unions.back().second = std::max(unions.back().second, range.end);
        else unions.emplace_back(range.begin, range.end);
        range.merged = unions.size() - 1;
    }
}

void countInput(Totals& totals, InputSource source) {
    switch (source) {
        case InputSource::Written: ++totals.inputsWritten; break;
        case InputSource::Mirrored: ++totals.inputsMirrored; break;
        case InputSource::Aliased: ++totals.inputsAliased; break;
        case InputSource::Refused: break;
    }
}

inline bool DrawRecorder::recordWithSlots(const Context& context, const Resolve::ResolvedDraw& draw, std::span<const Resolve::ResolvedStage> stages, const Pm4::DrawParameters& parameters, std::string& reason) {
    auto* recorder = context.recorder;
    const auto* heap = Resolve::HeapDevice();
    if (recorder == nullptr || heap == nullptr || draw.state == nullptr) {
        reason = "no recorder or heap";
        return false;
    }
    if (!attach(context, reason) || !precheck(draw, parameters, nullptr, reason)) return false;
    const bool passOpenAhead = main.chain->expecting && recorder->RenderPassOpen();
    if (!prepareGpuImages(context, draw, reason)) return false;
    if (passOpenAhead && !recorder->RenderPassOpen()) main.chain->later = true;
    const auto& state = *draw.state;
    const bool isMesh = state.stages.mesh.has_value();
    const bool meshIndirect = isMesh && parameters.indirect.has_value();
    std::optional<Graphics::MeshGrid> meshGrid;
    if (isMesh && !meshIndirect) {
        const auto& mesh = *state.stages.mesh;
        if (parameters.indexCount < DrawChain::MeshInputSize(mesh) || parameters.instanceCount == 0u) {
            totals.meshEmpty++;
            return true;
        }
        meshGrid = meshGridOf(context, mesh, parameters);
        if (!meshGrid) {
            reason = "mesh: workgroup count past the device limits";
            return false;
        }
    }
    if (Downgrades::Active() && std::ranges::any_of(state.colors, [](const Graphics::ColorTarget& color) { return color.layers > 1u; }) && layeredTraceLines.fetch_add(1, std::memory_order_relaxed) < 8u) {
        std::string targets;
        for (const auto& color : state.colors) {
            char text[160];
            std::snprintf(text, sizeof(text), " [0x%llx %ux%u slice %u layers %u format %d]", static_cast<unsigned long long>(color.address), color.extent.width, color.extent.height, color.arraySlice, color.layers, static_cast<int>(color.format));
            targets += text;
        }
        std::fprintf(stderr, "[recode-layered] program %016llx render layers %u layer exports 0x%x depth %d:%s\n", static_cast<unsigned long long>(Downgrades::ProgramHash(stages.back().program.codeAddress)), state.renderLayers, state.layerExports, state.depth ? 1 : 0, targets.c_str());
    }
    const bool splitTimers = splitTimersEnabled();
    auto phase = splitTimers ? TickClock::now() : TickClock::time_point{};
    drawingDepth = state.depth ? state.depth->address : 0u;
    drainSurfaces(context, *recorder);
    drawingDepth = 0u;
    if (splitTimers) totals.surfaceNanoseconds += elapsed(phase);
    noteChainStep(recorder, "surface work");
    auto& shaders = shadersScratch;
    shaders.clear();
    for (const auto& stage : stages) shaders.push_back({stage.program.stage, stage.program.result.get(), stage.program.pushOffset});
    auto splitMark = splitTimers ? TickClock::now() : TickClock::time_point{};
    const auto split = [&](std::size_t index) {
        if (!splitTimers) return;
        const auto now = TickClock::now();
        totals.recordSplit[index] += static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(now - splitMark).count());
        splitMark = now;
    };
    const auto& attributes = stages.front().program.vertexAttributes;
    Graphics::VertexInputLayout builtVertexInput;
    const Graphics::VertexInputLayout* vertexInputPtr = &builtVertexInput;
    auto& vertexBuffers = vertexBuffersScratch;
    auto& vertexOffsets = vertexOffsetsScratch;
    auto& inputCopies = inputCopiesScratch;
    auto& inputRanges = inputRangesScratch;
    vertexBuffers.clear();
    vertexOffsets.clear();
    inputCopies.clear();
    inputRanges.clear();
    inputUnionsScratch.clear();
    planned.vertexAlignmentsValid = false;
    planned.vertexZeroNullMask = 0;
    planned.vertexFormatKey = 0;
    if (!attributes.empty()) {
        const bool canCacheInput = attributes.size() <= 16u;
        std::array<VertexInputAttrKey, 16> attrKeys{};
        std::size_t vertexSlot = 0;
        bool vertexCacheHit = false;
        std::uint32_t zeroNullMask = 0;
        if (!vertexCacheHit && canCacheInput) {
            std::uint64_t keyHash = static_cast<std::uint64_t>(attributes.size()) * 0x9e3779b97f4a7c15ull;
            for (std::size_t index = 0; index < attributes.size(); ++index) {
                const auto& attribute = attributes[index];
                const bool zero = Graphics::VertexFetchUsesZeroBuffer(attribute);
                const bool nullDesc = Graphics::NullVertexDescriptor(attribute);
                zeroNullMask |= (zero ? 1u : 0u) << (index * 2u);
                zeroNullMask |= (nullDesc ? 2u : 0u) << (index * 2u);
                const std::uint32_t meta = (static_cast<std::uint32_t>(attribute.fetchIndex) & 0xffu)
                    | ((static_cast<std::uint32_t>(attribute.components) & 0xffu) << 8u)
                    | ((static_cast<std::uint32_t>(attribute.formatComponents) & 0xffu) << 16u)
                    | (zero ? (1u << 24u) : 0u)
                    | (nullDesc ? (1u << 25u) : 0u);
                const std::uint32_t word1High = attribute.resource.fields[1] & 0xffff0000u;
                const std::uint32_t word3 = attribute.resource.fields[3];
                attrKeys[index] = {attribute.location, meta, word1High, word3};
                keyHash ^= static_cast<std::uint64_t>(attribute.location) * 0xbf58476d1ce4e5b9ull
                    ^ (static_cast<std::uint64_t>(meta) << 17u)
                    ^ (static_cast<std::uint64_t>(word1High) << 32u)
                    ^ word3;
                keyHash *= 0x100000001b3ull;
            }
            vertexSlot = static_cast<std::size_t>(keyHash ^ (keyHash >> 16u)) & (vertexInputCache.size() - 1u);
            const auto& cached = vertexInputCache[vertexSlot];
            if (cached.device == context.device && cached.count == attributes.size() && std::equal(attrKeys.begin(), attrKeys.begin() + attributes.size(), cached.keys.begin())) {
                bool aligned = true;
                for (std::size_t index = 0; index < attributes.size(); ++index) {
                    const auto align = cached.alignments[index];
                    if (align != 0u) {
                        const auto addr = DrawInputs::VertexAddress(attributes[index]);
                        if (addr == 0u || (addr % align) != 0u) {
                            aligned = false;
                            break;
                        }
                    }
                }
                if (aligned) {
                    if (cached.widened) {
                        reason = "widened vertex format";
                        return false;
                    }
                    vertexInputPtr = &cached.layout;
                    vertexCacheHit = true;
                    if (planned.learn) {
                        planned.vertexAlignments = cached.alignments;
                        planned.vertexAlignmentCount = static_cast<std::uint8_t>(attributes.size());
                        planned.vertexAlignmentsValid = true;
                        planned.vertexZeroNullMask = zeroNullMask;
                        planned.vertexFormatKey = stages.front().program.vertexKey;
                    }
                }
            }
        }
        if (!vertexCacheHit) {
            builtVertexInput = Graphics::BuildVertexInputLayout(context, attributes);
            bool widened = false;
            for (std::size_t index = 0; index < attributes.size(); ++index) {
                const auto& attribute = attributes[index];
                if (builtVertexInput.attributes[index].format != Graphics::DecodeVertexFormat(attribute).format) {
                    widened = true;
                    break;
                }
            }
            if (canCacheInput) {
                auto& dst = vertexInputCache[vertexSlot];
                dst.device = context.device;
                dst.count = static_cast<std::uint32_t>(attributes.size());
                dst.widened = widened;
                for (std::size_t index = 0; index < attributes.size(); ++index) {
                    dst.keys[index] = attrKeys[index];
                    const bool zeroOrNull = (attrKeys[index].meta & (3u << 24u)) != 0u;
                    dst.alignments[index] = zeroOrNull ? 0u : static_cast<std::uint8_t>(Graphics::DecodeVertexFormat(attributes[index]).alignment);
                }
                dst.layout = builtVertexInput;
                if (!widened && planned.learn) {
                    planned.vertexAlignments = dst.alignments;
                    planned.vertexAlignmentCount = static_cast<std::uint8_t>(attributes.size());
                    planned.vertexAlignmentsValid = true;
                    planned.vertexZeroNullMask = zeroNullMask;
                    planned.vertexFormatKey = stages.front().program.vertexKey;
                }
            }
            if (widened) {
                reason = "widened vertex format";
                return false;
            }
        }
        for (std::size_t index = 0; index < attributes.size(); ++index) {
            const auto& attribute = attributes[index];
            const auto address = DrawInputs::VertexAddress(attribute);
            const auto extentEnd = address + Graphics::VertexBufferExtent(attribute);
            inputRanges.push_back({address, DrawInputs::UnclampedEnd(attribute, address, extentEnd), 0});
        }
        auto& unions = inputUnionsScratch;
        mergeInputsInto(inputRanges, unions);
        auto& unionInputs = unionInputsScratch;
        auto& unionSources = unionSourcesScratch;
        unionInputs.clear();
        unionSources.clear();
        for (std::size_t index = 0; index < unions.size(); ++index) {
            const auto& [begin, end] = unions[index];
            InputSource source = InputSource::Refused;
            std::optional<DrawInput> input;
            if (!replaysInput(context, RecordPlans::InputKind::Vertex, static_cast<std::uint32_t>(index), begin, end - begin, source, input)) {
                input = drawInput(context, begin, end - begin, source, true);
            }
            if (!input) {
                std::uint64_t committed = 0;
                for (const auto& [from, to] : GuestMemory::CommittedRanges(begin, static_cast<std::size_t>(end - begin))) committed += to - from;
                auto& pages = MemoryCore::Get().Pages();
                char range[192];
                std::snprintf(range, sizeof(range), " 0x%llx+0x%llx (gpu pending %d, gpu owned %d, gpu written %d, committed 0x%llx, residency %d)", static_cast<unsigned long long>(begin), static_cast<unsigned long long>(end - begin), gpuPending(begin, end - begin) ? 1 : 0, pages.GpuOwnedIn(begin, end - begin).empty() ? 0 : 1, pages.GpuWrittenIn(begin, end - begin) ? 1 : 0, static_cast<unsigned long long>(committed), ResidencyService::Get().Attached() ? 1 : 0);
                reason = std::string("vertex buffer not imported") + range;
                if (Downgrades::Active() && inputRefusalLines.fetch_add(1, std::memory_order_relaxed) < 16u) std::fprintf(stderr, "[recode-input] vertex buffer 0x%llx+0x%llx not imported: source %d, gpu pending %d, GPU-owned pages %zu, aliased %d, program %016llx\n", static_cast<unsigned long long>(begin), static_cast<unsigned long long>(end - begin), static_cast<int>(source), gpuPending(begin, end - begin) ? 1 : 0, MemoryCore::Get().Pages().GpuOwnedIn(begin, end - begin).size(), DirectMemoryAliased_nid_postfix(static_cast<std::uintptr_t>(begin), static_cast<std::size_t>(end - begin)) ? 1 : 0, static_cast<unsigned long long>(Downgrades::ProgramHash(stages.back().program.codeAddress)));
                return false;
            }
            if (source == InputSource::Written && end - begin <= DrawInputs::InputCopyLimitBytes) inputCopies.push_back({begin, end - begin, index});
            recorder->NotePendingRead(begin, end - begin, Graphics::Recorder::ReadKind::DrawInput);
            unionInputs.push_back(*input);
            unionSources.push_back(source);
            if (planned.tapping) learnedInputs.push_back({RecordPlans::InputKind::Vertex, static_cast<std::uint32_t>(index), static_cast<std::uint64_t>(source)});
        }
        for (const auto& range : inputRanges) {
            countInput(totals, unionSources[range.merged]);
            vertexBuffers.push_back(unionInputs[range.merged].buffer);
            vertexOffsets.push_back(unionInputs[range.merged].offset + (range.begin - unions[range.merged].first));
        }
        totals.inputsMerged += inputRanges.size() - unions.size();
    }
    split(0);
    auto& views = viewsScratch;
    auto& owners = ownersScratch;
    auto& residents = residentsScratch;
    auto& targetRecords = targetRecordsScratch;
    views.clear();
    owners.clear();
    residents.clear();
    targetRecords.clear();
    struct ClearDrawOwners {
        std::vector<std::shared_ptr<void>>& owners;
        std::vector<std::shared_ptr<Graphics::StorageTexture>>& residents;
        std::vector<std::shared_ptr<Images::Surface>>& targetRecords;
        ~ClearDrawOwners() {
            owners.clear();
            residents.clear();
            targetRecords.clear();
        }
    } clearDrawOwners{owners, residents, targetRecords};
    if (splitTimers) phase = TickClock::now();
    recordingProgram = stages.empty() ? 0u : stages.back().program.codeAddress;
    const bool tapeDraw = planned.active && !planned.dispatch && (planned.tape || planned.tapping);
    const bool passTracked = tapeDraw;
    const auto passBefore = passTracked ? tapePassId(*recorder) : RecordPlans::PassId{};
    const bool passOpenBefore = recorder->RenderPassOpen();
    const auto passGenBefore = passOpenBefore ? recorder->RenderPassGeneration() : std::uint64_t{0};
    const auto passSerialBefore = passOpenBefore ? recorder->OpenBatchSerial() : std::uint64_t{0};
    bool memoHit = false;
    const bool recordMemoUsable = std::exchange(recordTargetMemo.valid, false);
    std::shared_ptr<Images::DepthRecord> depthRecord;
    if (!recordMemoUsable) totals.targetMemoRefusals[0]++;
    if (recordMemoUsable && recordTargetsFromMemo(*recorder, state, views, owners, targetRecords, depthRecord)) {
        memoHit = true;
        totals.targetMemoHits++;
        if (!targetRecords.empty()) totals.recordTargetDraws++;
        if (depthRecord != nullptr) totals.depthRecordDraws++;
    } else if (crossPassTargetsFromCache(context, *recorder, state, views, owners, targetRecords, depthRecord)) {
        totals.targetMemoHits++;
    } else {
        totals.targetMemoMisses++;
        residents.clear();
        if (!findTargets(context, *recorder, draw, views, owners, targetRecords, depthRecord, reason)) return false;
    }
    noteChainStep(recorder, "inputs and targets");
    if (!tapeDraw && !memoHit && tapePass.IsOpen()) tapePass.Close();
    bool onPass = false;
    bool passReady = false;
    bool passSeeded = false;
    std::uint64_t seededValue = 0;
    auto passResult = RecordPlans::PassCheck::None;
    if (tapeDraw) {
        onPass = passTracked && memoHit && tapePass.Current(passBefore);
        if (onPass) {
            planned.facts = &tapePass.Facts();
            planned.factsValue = tapePass.Value();
        } else {
            passFactsOf(state, targetRecords, depthRecord, tapeFactsScratch);
            planned.facts = &tapeFactsScratch;
            planned.factsValue = RecordPlans::FactsValue(tapeFactsScratch);
        }
        if (planned.tape && planned.replay) {
            const auto& plan = *planned.plan;
            if (onPass) {
                passResult = tapePass.Check(plan.targets, plan.targetsValue);
            } else {
                passResult = plan.targetsValue == planned.factsValue ? RecordPlans::PassCheck::None : RecordPlans::CheckPass(plan.targets, *planned.facts);
                passSeeded = passTracked;
                seededValue = plan.targetsValue;
                if (!passTracked) RecordPlans::NotePassCheck(passResult);
            }
            if (passResult != RecordPlans::PassCheck::None) {
                plannedMiss(RecordPlans::Miss::Targets);
                planned.tapeMiss = RecordPlans::Miss::Targets;
            } else {
                passReady = onPass;
            }
        }
    }
    if (depthRecord != nullptr && nanCensus().draws != 0u && !censusWriters().empty()) censusDepth(context, *recorder, depthRecord, Downgrades::ProgramHash(recordingProgram));
    if (!targetRecords.empty() || depthRecord != nullptr) {
        const auto drainStarted = splitTimers ? TickClock::now() : TickClock::time_point{};
        drawingDepth = state.depth ? state.depth->address : 0u;
        drainSurfaces(context, *recorder);
        drawingDepth = 0u;
        if (splitTimers) totals.targetDrainNanoseconds += elapsed(drainStarted);
    }
    const auto& vertexInput = *vertexInputPtr;
    Graphics::PipelineSetLayouts sets;
    sets.split = draw.layout.split;
    sets.heap = heap->Layout();
    std::shared_ptr<Graphics::Pipeline> pipeline;
    if (planned.replay) {
        const auto& plan = *planned.plan;
        const auto* input = static_cast<const Graphics::VertexInputLayout*>(plan.vertexInput.get());
        if (input == nullptr || (input != &vertexInput && !sameVertexInput(*input, vertexInput))) {
            plannedMiss(RecordPlans::Miss::Vertex);
        } else {
            sets.main = handleFrom<VkDescriptorSetLayout>(plan.mainLayout);
            if (sets.split) sets.fragment = handleFrom<VkDescriptorSetLayout>(plan.fragmentLayout);
            if (const auto kept = std::static_pointer_cast<Graphics::Pipeline>(plan.drawPipeline.lock()); kept != nullptr) pipeline = Graphics::TouchCachedPipeline(context, plan.pipelineHash, kept);
            if (pipeline == nullptr) plannedMiss(RecordPlans::Miss::Pipeline);
        }
    }
    std::vector<std::uint32_t> mainKey;
    std::vector<std::uint32_t> fragmentKey;
    std::uint64_t storeHash = 0;
    std::optional<DrawPipelineFastCache::Place> fastPipe;
    if (pipeline == nullptr) {
        if (const auto* made = draw.aheadPipeline.Get(); made != nullptr && made->device == handleBits(context.device) && made->heap == handleBits(sets.heap)) {
            pipeline = Graphics::TouchCachedPipeline(context, made->hash, std::static_pointer_cast<Graphics::Pipeline>(made->pipeline.lock()));
            if (pipeline != nullptr) {
                sets.main = handleFrom<VkDescriptorSetLayout>(made->mainLayout);
                sets.fragment = handleFrom<VkDescriptorSetLayout>(made->fragmentLayout);
                storeHash = made->hash;
            }
        }
    }
    if (pipeline == nullptr && draw.state != nullptr && !stages.empty() && stages.size() <= 4u) {
        fastPipe = DrawPipelineFastCache::PlaceOf(draw, stages, vertexInput, sets.heap);
        if (const auto* found = drawPipelineFastCache.Find(*fastPipe, context, draw, stages, vertexInput, sets.heap); found != nullptr) {
            if (auto kept = found->pipeline.lock(); kept != nullptr) {
                pipeline = Graphics::TouchCachedPipeline(context, found->pipelineHash, kept);
                if (pipeline != nullptr) {
                    sets.main = found->mainLayout;
                    sets.fragment = found->fragmentLayout;
                    storeHash = found->pipelineHash;
                }
            }
        }
    }
    if (pipeline == nullptr) {
        sets.main = setLayoutFast(context, draw, 0);
        if (sets.split) sets.fragment = setLayoutFast(context, draw, 1);
        mainKey = layoutKeyFor(draw, 0);
        fragmentKey = layoutKeyFor(draw, 1);
        sets.mainKey = mainKey;
        sets.fragmentKey = fragmentKey;
    }
    if (splitTimers) {
        totals.targetNanoseconds += elapsed(phase);
        phase = TickClock::now();
    }
    if (pipeline == nullptr) {
        pipeline = Graphics::CachedPipeline(context, state, vertexInput, sets, shaders, VK_IMAGE_LAYOUT_GENERAL, nullptr, &storeHash);
        if (pipeline != nullptr && fastPipe.has_value() && storeHash != 0u) drawPipelineFastCache.Store(*fastPipe, context, draw, stages, vertexInput, sets, storeHash, pipeline);
    }
    const auto pipelineSpent = splitTimers ? elapsed(phase) : std::uint64_t{0};
    totals.graphicsPipelineNanoseconds += pipelineSpent;
    if (pipelineSpent >= 1000000u && Downgrades::Active()) {
        for (const auto& stage : stages) Downgrades::NoteCompile(stage.program.codeAddress, pipelineSpent);
    }
    if (pipeline == nullptr) {
        reason = "no pipeline";
        return false;
    }
    const bool meshWindow = Graphics::UsesMeshWindow(shaders);
    if (meshWindow) Graphics::PrepareMeshWindow(context);
    passReady = passReady && planned.replay;
    const auto framebufferExtent = ((static_cast<std::uint64_t>(state.renderExtent.width) << 32u) | state.renderExtent.height) ^ (static_cast<std::uint64_t>(state.renderLayers) << 48u);
    const bool dynamicPass = pipeline->DynamicRendering();
    std::shared_ptr<Graphics::Framebuffer> framebuffer;
    bool framebufferFromPass = false;
    if (dynamicPass) {
        framebufferFromPass = passReady;
    } else {
        if (passReady) {
            if (auto kept = tapePass.Framebuffer(reinterpret_cast<std::uintptr_t>(pipeline.get()), framebufferExtent); kept != nullptr) {
                framebuffer = std::static_pointer_cast<Graphics::Framebuffer>(std::move(kept));
                framebufferFromPass = true;
            }
        }
        if (framebuffer == nullptr) framebuffer = pipeline->AcquireFramebuffer(views, owners, state.renderExtent, state.renderLayers);
    }
    std::optional<Graphics::State> maskedMade;
    const std::optional<Graphics::State>* maskedFrom = planned.replay ? static_cast<const std::optional<Graphics::State>*>(planned.plan->masked.get()) : nullptr;
    std::uint32_t outputMask = 0;
    if (maskedFrom == nullptr) {
        outputMask = fragmentOutputs(shaders);
        maskedMade = maskedOutputs(state, outputMask);
        maskedFrom = &maskedMade;
    }
    const auto& masked = *maskedFrom;
    if (planned.learn) notePlannedDraw(sets, pipeline, storeHash, vertexInput, masked);
    split(1);

    recorder->OpenBatch();
    const auto serial = recorder->OpenBatchSerial();
    const auto completed = recorder->CompletedThrough();
    split(2);
    auto& copiedInputs = copiedInputsScratch;
    copiedInputs.clear();
    for (const auto& copy : inputCopies) {
        auto input = copiedInput(copiedInputs, copy.address, copy.bytes, serial, completed);
        if (!input && copy.merged < unionInputsScratch.size() && unionInputsScratch[copy.merged].buffer == VK_NULL_HANDLE) {
            emitFallback(RecordPlans::EmitMiss::InputClass);
            InputSource source = InputSource::Refused;
            input = drawInput(context, copy.address, copy.bytes, source, true);
            if (!input) {
                reason = "vertex buffer not imported after a refused input copy";
                return false;
            }
        }
        if (!input) {
            RouteMemory::WakeFor(copy.address, copy.bytes);
            continue;
        }
        for (std::size_t index = 0; index < inputRanges.size(); ++index) {
            if (inputRanges[index].merged != copy.merged) continue;
            vertexBuffers[index] = input->buffer;
            vertexOffsets[index] = input->offset + (inputRanges[index].begin - copy.address);
            totals.inputsCopied++;
        }
    }
    std::array<VkDescriptorSet, 2> descriptorSets{};
    std::array<std::array<std::uint32_t, 8>, 2> setDynamicOffsets{};
    std::array<std::uint32_t, 2> setDynamicCounts{};
    VkBuffer pageTableHandle = VK_NULL_HANDLE;
    VkBuffer faultHandle = VK_NULL_HANDLE;
    const std::uint32_t setCount = sets.split ? 2u : 1u;
    bool anyWritten = false;
    for (std::uint32_t set = 0; set < setCount; ++set) {
        const auto layout = set == 0u ? sets.main : sets.fragment;
        StaticSetEntry* staticSlot = nullptr;
        StaticSetEntry staticKey;
        std::array<const Bindings::Binding*, 8> dynamicBindings{};
        std::uint32_t dynamicBindingCount = 0;
        const bool emittedSet = emitStaticSet(context, draw, stages, set, serial, completed, pageTableHandle, descriptorSets[set]);
        const bool reusedSet = emittedSet || tryReuseStaticSet(context, draw, stages, set, layout, serial, completed, pageTableHandle, faultHandle, descriptorSets[set], staticSlot, staticKey, &dynamicBindings, &dynamicBindingCount);
        if (!reusedSet) {
            if (staticSlot != nullptr) {
                bool cachedStatic = false;
                descriptorSets[set] = allocateStaticSet(context, layout, staticKey.hasTableMap, serial, completed, cachedStatic);
                if (!cachedStatic) staticSlot = nullptr;
                else if (staticKey.hasTableMap) staticKey.mapRetireEpoch = tableMapStaticEpoch;
            } else {
                descriptorSets[set] = allocateSet(context, layout, serial, completed);
            }
            if (!writeSet(context, draw, stages, set, descriptorSets[set], serial, completed, pageTableHandle, reason, !anyWritten, false, &faultHandle)) return false;
            anyWritten = true;
            if (staticSlot != nullptr) {
                staticKey.set = descriptorSets[set];
                *staticSlot = staticKey;
            }
        }
        if (!emittedSet) rememberStaticSet(context, draw, stages, set, serial, completed, pageTableHandle, descriptorSets[set], reusedSet || staticSlot != nullptr);
        const auto emitDynamic = [&](const Bindings::Binding& binding) {
            if (setDynamicCounts[set] >= setDynamicOffsets[set].size()) {
                reason = "too many dynamic word bindings";
                return false;
            }
            if (!writeWordsToRing(context, stages, binding, serial, completed, setDynamicOffsets[set][setDynamicCounts[set]], reason)) {
                emitFallback(RecordPlans::EmitMiss::RingFull);
                return false;
            }
            ++setDynamicCounts[set];
            return true;
        };
        if (reusedSet && !emittedSet) {
            for (std::uint32_t dynIdx = 0; dynIdx < dynamicBindingCount; ++dynIdx) {
                if (!emitDynamic(*dynamicBindings[dynIdx])) return false;
            }
        } else {
            for (const auto& binding : draw.layout.bindings) {
                if (binding.set != set || !isDynamicWordsBinding(binding)) continue;
                if (!emitDynamic(binding)) return false;
            }
        }
    }
    if (anyWritten && !writeSetWrites.empty()) {
        const auto updateFn = updateDescriptorSetsFn != nullptr ? updateDescriptorSetsFn : context.Resolved(&Graphics::DeviceFunctions::updateDescriptorSets, "vkUpdateDescriptorSets");
        updateFn(context.device, static_cast<std::uint32_t>(writeSetWrites.size()), writeSetWrites.data(), 0u, nullptr);
    }
    split(3);

    std::array<std::byte, Graphics::PipelinePushConstantBytes> block{};
    for (std::size_t index = 0; index < stages.size(); ++index) {
        const auto& push = stageWords(index, stages[index]).pushConstants;
        if (push.empty()) continue;
        if (shaders[index].pushConstantOffset + push.size() > block.size()) {
            reason = "push data outside the block";
            return false;
        }
        std::memcpy(block.data() + shaders[index].pushConstantOffset, push.data(), push.size());
        servePushKnownBuffers(context, stages[index], std::span(block).subspan(shaders[index].pushConstantOffset), serial, completed);
    }
    VkShaderStageFlags pushStages = Graphics::PushConstantStages(shaders);
    if (!placeTessellationLevels(*draw.state, stages, block)) {
        reason = "tessellation: stage push data overlaps the tessellation levels";
        return false;
    }
    if (isMesh) {
        if (!meshWordsFit(stages)) {
            reason = "mesh: stage push data overlaps the mesh draw words";
            return false;
        }
        totals.meshDraws++;
    }

    VkBuffer argumentBuffer = VK_NULL_HANDLE;
    VkDeviceSize argumentOffset = 0;
    VkDeviceAddress meshArgDeviceAddress = 0;
    std::shared_ptr<Graphics::Buffer> meshArgumentOwned;
    const bool meshRestartWanted = isMesh && DrawChain::MeshRestarts(state, parameters);
    bool meshRestartActive = false;
    struct MeshRestartDispatch {
        VkDeviceAddress source = 0;
        VkDeviceAddress destination = 0;
        std::uint32_t indexCount = 0;
        std::uint32_t indexSize = 0;
    };
    std::optional<MeshRestartDispatch> meshRestartPatch;
    std::vector<std::uint32_t> cpuRestartTable;
    VkDeviceAddress gpuRestartSource = 0;
    std::uint32_t restartIndexCount = parameters.indexCount;
    RestartTable* restartTable = nullptr;
    bool convertsRestarts = false;
    if (meshRestartWanted && parameters.indexCount != 0u && parameters.indexSize != 0u) {
        if (!context.bufferDeviceAddress) {
            reason = "mesh restart table requires buffer device address";
            return false;
        }
        auto indexBytes = static_cast<std::size_t>(restartIndexCount) * parameters.indexSize;
        if (parameters.indirect && !GuestMemory::Accessible(reinterpret_cast<const std::byte*>(parameters.indexAddress), indexBytes, false)) {
            const auto committed = GuestMemory::CommittedRanges(parameters.indexAddress, indexBytes);
            if (!committed.empty() && committed.front().first == parameters.indexAddress) {
                const auto held = static_cast<std::size_t>(committed.front().second - committed.front().first) / parameters.indexSize * parameters.indexSize;
                if (held != 0u && held < indexBytes) {
                    indexBytes = held;
                    restartIndexCount = static_cast<std::uint32_t>(held / parameters.indexSize);
                }
            }
        }
        const auto* indexPtr = reinterpret_cast<const std::byte*>(parameters.indexAddress);
        if (indicesReadable(*recorder, parameters.indexAddress, indexBytes)) {
            cpuRestartTable = Graphics::MeshRestartTable(std::span<const std::byte>(indexPtr, indexBytes), parameters.indexSize);
            if (!cpuRestartTable.empty()) ++totals.meshRestartsRead;
        } else if (!parameters.indirect && (restartTable = currentRestarts(*recorder, parameters.indexAddress, restartIndexCount, parameters.indexSize)) != nullptr) {
        } else {
            const auto mirrored = ResidencyService::Get().MirrorSpan(parameters.indexAddress, indexBytes);
            if (!mirrored.has_value() || mirrored->address == 0u) {
                reason = "mesh strip indices not in the mirror";
                return false;
            }
            gpuRestartSource = mirrored->address;
            ++totals.meshRestartsConverted;
            if (!parameters.indirect) restartTable = restartsToConvert(context, *recorder, parameters.indexAddress, restartIndexCount, parameters.indexSize);
            convertsRestarts = restartTable != nullptr;
            recorder->NotePendingRead(parameters.indexAddress, indexBytes, Graphics::Recorder::ReadKind::DrawInput);
        }
    }
    const auto allocateMeshArgumentBytes = [&](std::size_t totalBytes, std::byte*& hostBytesOut) -> bool {
        if (ringAddress != 0u && totalBytes <= (RingBytes >> 3u)) {
            if (const auto placed = space->Allocate(totalBytes, serial, completed); placed.has_value()) {
                argumentBuffer = ring->Handle();
                argumentOffset = *placed;
                meshArgDeviceAddress = ringAddress + *placed;
                hostBytesOut = ring->Bytes().data() + *placed;
                return true;
            }
        }
        if (!context.bufferDeviceAddress) {
            reason = "mesh arguments require buffer device address";
            return false;
        }
        meshArgumentOwned = std::make_shared<Graphics::Buffer>(context, totalBytes, VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT | VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT);
        argumentBuffer = meshArgumentOwned->Handle();
        argumentOffset = 0u;
        meshArgDeviceAddress = meshArgumentOwned->DeviceAddress();
        hostBytesOut = meshArgumentOwned->Bytes().data();
        return true;
    };
    std::optional<DrawInput> indirectCount;
    std::optional<ArgumentPatch> argumentPatch;
    struct MeshArgumentDispatch {
        VkDeviceAddress source = 0;
        VkDeviceAddress destination = 0;
        Graphics::MeshArgumentRules rules{};
    };
    std::optional<MeshArgumentDispatch> meshArgumentPatch;
    auto indirectClass = RecordPlans::Indirect::None;
    bool prepatched = false;
    if (parameters.indirect) {
        using Rule = Pm4::DrawParameters::IndirectDraw::Rule;
        const auto& args = *parameters.indirect;
        const auto bytes = static_cast<std::size_t>(args.RangeBytes());
        const bool rewritten = args.vertexRule == Rule::Constant || args.instanceRule == Rule::Constant;
        if (!meshIndirect || (cpuRestartTable.empty() && gpuRestartSource == 0u)) {
            const PrepatchedArgumentKey key{draw.operation.queue, draw.operation.submission, draw.operation.packetOffset};
            if (const auto found = prepatchedArguments.find(key); found != prepatchedArguments.end()) {
                if (found->second.serial == serial && found->second.bytes == bytes) {
                    argumentBuffer = ring->Handle();
                    argumentOffset = found->second.ringOffset;
                    if (meshIndirect) meshArgDeviceAddress = ringAddress + argumentOffset;
                    totals.mirrorArguments++;
                    prepatched = true;
                }
                prepatchedArguments.erase(found);
            }
        }
        if (prepatched) {
            indirectClass = meshIndirect ? RecordPlans::Indirect::Mesh : RecordPlans::Indirect::Prepatched;
        } else if (meshIndirect) {
            indirectClass = RecordPlans::Indirect::Mesh;
            if (ringAddress == 0u && !context.bufferDeviceAddress) {
                reason = "mesh indirect requires buffer device address";
                return false;
            }
            const std::size_t extraRestartBytes = !cpuRestartTable.empty() ? sizeof(std::uint32_t) * (cpuRestartTable.size() + 1u) : gpuRestartSource != 0u ? sizeof(std::uint32_t) * (static_cast<std::size_t>(restartIndexCount) + 1u) : 0u;
            const auto rules = Graphics::MeshArgumentRulesFor(context, *state.stages.mesh, parameters);
            std::byte* hostBytes = nullptr;
            if (meshArgumentsReadable(*recorder, args, bytes)) {
                const auto resolved = Graphics::ResolveMeshArguments(Pm4::ReadDrawArguments(args, 0), rules);
                if (!allocateMeshArgumentBytes(sizeof(resolved) + extraRestartBytes, hostBytes)) return false;
                std::memcpy(hostBytes, &resolved, sizeof(resolved));
                totals.snapshotArguments++;
            } else {
                const auto mirrored = ResidencyService::Get().MirrorSpan(args.arguments, bytes);
                const VkDeviceAddress sourceDevice = mirrored.has_value() && mirrored->handle != 0u ? mirrored->address : 0u;
                if (sourceDevice == 0u) {
                    reason = "mesh indirect arguments not in the mirror";
                    return false;
                }
                if (!allocateMeshArgumentBytes(sizeof(Graphics::MeshArguments) + extraRestartBytes, hostBytes)) return false;
                recorder->NotePendingRead(args.arguments, bytes, Graphics::Recorder::ReadKind::Indirect);
                meshArgumentPatch = MeshArgumentDispatch{sourceDevice, meshArgDeviceAddress, rules};
                totals.mirrorArguments++;
            }
            if (!cpuRestartTable.empty()) {
                const auto length = static_cast<std::uint32_t>(cpuRestartTable.size());
                std::memcpy(hostBytes + ShaderRecompiler::MeshArgumentBytes, &length, sizeof(length));
                std::memcpy(hostBytes + ShaderRecompiler::MeshArgumentBytes + sizeof(length), cpuRestartTable.data(), cpuRestartTable.size() * sizeof(std::uint32_t));
                meshRestartActive = true;
            } else if (gpuRestartSource != 0u) {
                meshRestartPatch = MeshRestartDispatch{gpuRestartSource, meshArgDeviceAddress, restartIndexCount, parameters.indexSize};
                meshRestartActive = true;
            }
        } else if (argumentsReadable(*recorder, args, bytes)) {
            const auto offset = snapshotArguments(args, bytes, serial, completed);
            if (!offset.has_value()) {
                reason = "ring full";
                return false;
            }
            argumentBuffer = ring->Handle();
            argumentOffset = *offset;
            indirectClass = RecordPlans::Indirect::Snapshot;
        } else {
            indirectClass = args.countIndirect ? RecordPlans::Indirect::Count : RecordPlans::Indirect::Mirror;
            if (rewritten && !PatchableArguments(args)) {
                reason = "constant rule on GPU-written arguments the patch does not take";
                return false;
            }
            const auto readInput = [&](std::uint64_t address, std::uint64_t size, bool& mirrored) -> std::optional<DrawInput> {
                mirrored = false;
                if (mirrorPart("args")) {
                    const auto& pages = MemoryCore::Get().Pages();
                    if (!pages.GpuWrittenIn(address, size) && pages.NoGpuOwnedIn(address, size) && !gpuPending(address, size)) {
                        const std::array<std::pair<std::uint64_t, std::uint64_t>, 1> argSpan{{{address, size}}};
                        if (!pages.NoDirtyIn(argSpan, 32768u)) static_cast<void>(RouteMemory::ConsumeIn(argSpan));
                    }
                    if (auto input = mirrorInput(address, size)) {
                        mirrored = true;
                        return input;
                    }
                    if (gpuPending(address, size)) return std::nullopt;
                }
                return std::nullopt;
            };
            bool argumentsMirrored = false;
            const auto argumentInput = readInput(args.arguments, bytes, argumentsMirrored);
            if (!argumentInput) {
                reason = "indirect arguments not in the mirror";
                return false;
            }
            if (args.countIndirect) {
                if (!context.drawIndirectCount) {
                    reason = "no indirect count";
                    return false;
                }
                bool countMirrored = false;
                indirectCount = readInput(args.countAddress, sizeof(std::uint32_t), countMirrored);
                if (!indirectCount) {
                    reason = "indirect count neither in the mirror nor imported";
                    return false;
                }
                if (!countMirrored) recorder->NotePendingRead(args.countAddress, sizeof(std::uint32_t), Graphics::Recorder::ReadKind::Indirect);
            }
            if (argumentsMirrored) totals.mirrorArguments++;
            else recorder->NotePendingRead(args.arguments, bytes, Graphics::Recorder::ReadKind::Indirect);
            argumentBuffer = argumentInput->buffer;
            argumentOffset = argumentInput->offset;
            const bool needsGpuPatch = rewritten && !args.countIndirect && ringAddress != 0u && PatchableArguments(args);
            const auto mirrored = needsGpuPatch ? ResidencyService::Get().MirrorSpan(args.arguments, bytes) : std::nullopt;
            const VkDeviceAddress sourceDevice = mirrored.has_value() && mirrored->handle == reinterpret_cast<std::uintptr_t>(argumentBuffer) && mirrored->offset == argumentOffset ? mirrored->address : 0u;
            if ((rewritten || sourceDevice != 0u) && bytes != 0u) {
                const auto placed = space->Allocate(bytes, serial, completed);
                if (!placed.has_value()) {
                    reason = "ring full";
                    return false;
                }
                argumentPatch = ArgumentPatch{argumentBuffer, argumentOffset, *placed, sourceDevice};
                argumentBuffer = ring->Handle();
                argumentOffset = *placed;
                if (indirectClass == RecordPlans::Indirect::Mirror) indirectClass = RecordPlans::Indirect::Patched;
            }
        }
        totals.indirect++;
    }
    planned.indirect = indirectRulesOf(parameters, indirectClass, argumentPatch.has_value() && argumentPatch->sourceDevice != 0u);
    if (planned.plan != nullptr && planned.tape && planned.replay && RecordPlans::CheckIndirect(planned.plan->indirect, planned.indirect) != RecordPlans::IndirectCheck::Holds) {
        plannedMiss(RecordPlans::Miss::IndirectClass);
        passReady = false;
        planned.tapeMiss = RecordPlans::Miss::IndirectClass;
    }
    if (restartTable != nullptr) {
        meshArgDeviceAddress = restartTable->buffer->DeviceAddress();
        meshRestartActive = true;
        if (convertsRestarts) meshRestartPatch = MeshRestartDispatch{gpuRestartSource, meshArgDeviceAddress, restartIndexCount, parameters.indexSize};
    } else if (isMesh && !meshIndirect && (!cpuRestartTable.empty() || gpuRestartSource != 0u)) {
        const std::size_t extraRestartBytes = !cpuRestartTable.empty() ? sizeof(std::uint32_t) * (cpuRestartTable.size() + 1u) : sizeof(std::uint32_t) * (static_cast<std::size_t>(restartIndexCount) + 1u);
        std::byte* hostBytes = nullptr;
        if (!allocateMeshArgumentBytes(ShaderRecompiler::MeshArgumentBytes + extraRestartBytes, hostBytes)) return false;
        const Graphics::MeshArguments resolved{0u, 0u, 0u, parameters.indexCount, 0u};
        std::memcpy(hostBytes, &resolved, sizeof(resolved));
        if (!cpuRestartTable.empty()) {
            const auto length = static_cast<std::uint32_t>(cpuRestartTable.size());
            std::memcpy(hostBytes + ShaderRecompiler::MeshArgumentBytes, &length, sizeof(length));
            std::memcpy(hostBytes + ShaderRecompiler::MeshArgumentBytes + sizeof(length), cpuRestartTable.data(), cpuRestartTable.size() * sizeof(std::uint32_t));
            meshRestartActive = true;
        } else {
            meshRestartPatch = MeshRestartDispatch{gpuRestartSource, meshArgDeviceAddress, restartIndexCount, parameters.indexSize};
            meshRestartActive = true;
        }
    }
    if (isMesh) {
        placeMeshWords(parameters, meshGrid ? meshGrid->layerStride : 0u, meshRestartActive, meshArgDeviceAddress, block);
        pushStages |= VK_SHADER_STAGE_MESH_BIT_EXT;
    }
    std::optional<DrawInput> indexInput;
    if (parameters.indexed && !isMesh) {
        auto bytes = static_cast<std::size_t>(parameters.indexCount) * parameters.indexSize;
        InputSource source = InputSource::Refused;
        bool indexReplayed = !indexInput && bytes != 0u && replaysInput(context, RecordPlans::InputKind::Index, 0u, parameters.indexAddress, bytes, source, indexInput);
        if (indexReplayed && source == InputSource::Written) {
            indexInput = copiedInput(copiedInputs, parameters.indexAddress, bytes, serial, completed);
            if (indexInput) {
                totals.inputsCopied++;
            } else {
                indexReplayed = false;
                emitFallback(RecordPlans::EmitMiss::InputClass);
            }
        }
        if (!indexInput && bytes != 0u) indexInput = drawInput(context, parameters.indexAddress, bytes, source);
        if (!indexInput && parameters.indirect && bytes != 0u && parameters.indexSize != 0u) {
            const auto committed = GuestMemory::CommittedRanges(parameters.indexAddress, bytes);
            if (!committed.empty() && committed.front().first == parameters.indexAddress) {
                const auto held = static_cast<std::size_t>(committed.front().second - committed.front().first) / parameters.indexSize * parameters.indexSize;
                if (held != 0u && held < bytes) {
                    bytes = held;
                    indexInput = drawInput(context, parameters.indexAddress, bytes, source);
                    if (indexInput) totals.indexRangesClamped++;
                }
            }
        }
        if (!indexInput) {
            reason = bytes == 0u ? "indexed draw without indices" : "indices not imported";
            if (Downgrades::Active() && inputRefusalLines.fetch_add(1, std::memory_order_relaxed) < 16u) std::fprintf(stderr, "[recode-input] indices 0x%llx+0x%zx (%u of %u bytes) not imported: source %d, gpu pending %d, GPU-owned pages %zu, aliased %d, program %016llx\n", static_cast<unsigned long long>(parameters.indexAddress), bytes, parameters.indexCount, parameters.indexSize, static_cast<int>(source), bytes != 0u && gpuPending(parameters.indexAddress, bytes) ? 1 : 0, bytes != 0u ? MemoryCore::Get().Pages().GpuOwnedIn(parameters.indexAddress, bytes).size() : 0u, bytes != 0u && DirectMemoryAliased_nid_postfix(static_cast<std::uintptr_t>(parameters.indexAddress), bytes) ? 1 : 0, static_cast<unsigned long long>(Downgrades::ProgramHash(stages.back().program.codeAddress)));
            return false;
        }
        countInput(totals, source);
        if (!indexReplayed && source == InputSource::Written && bytes <= DrawInputs::InputCopyLimitBytes) {
            if (const auto copied = copiedInput(copiedInputs, parameters.indexAddress, bytes, serial, completed)) {
                indexInput = copied;
                totals.inputsCopied++;
            } else {
                RouteMemory::WakeFor(parameters.indexAddress, bytes);
            }
        }
        recorder->NotePendingRead(parameters.indexAddress, bytes, Graphics::Recorder::ReadKind::DrawInput);
        if (planned.tapping) learnedInputs.push_back({RecordPlans::InputKind::Index, 0u, static_cast<std::uint64_t>(source)});
    }
    split(4);

    markHangPhase(context, *recorder, 1u);
    const auto storesStarted = TickClock::now();
    const bool drawUsesGds = layoutUsesGds(draw.layout);
    const bool drawUsesGpuImages = gpuImagesProgram(draw) != nullptr;
    const auto* drawGpuTable = drawUsesGpuImages ? GpuImages::Installed() : nullptr;
    const auto drawTouches = [&](std::uint64_t begin, std::uint64_t end) -> bool {
        if (drawUsesGds) {
            const auto gds = Pm4::GdsAddress();
            if (begin < gds + Pm4::GdsBytes && gds < end) return true;
        }
        if (drawUsesGpuImages && (drawGpuTable == nullptr || drawGpuTable->OverlapsLive(begin, end))) return true;
        for (const auto& use : draw.uses) {
            if (use.size != 0u && begin < use.address + use.size && use.address < end) return true;
        }
        bool kbHit = false;
        for (const auto& stage : stages) {
            forEachStageKnownBuffer(stage, [&](std::uint64_t address, std::uint64_t bytes, bool) {
                if (!kbHit && address != 0u && bytes != 0u && begin < address + bytes && address < end) kbHit = true;
            });
            if (kbHit) return true;
        }
        for (const auto& [rBegin, rBytes] : draw.decodeReads) {
            if (rBytes != 0u && begin < rBegin + rBytes && rBegin < end) return true;
        }
        for (const auto& [vBegin, vEnd] : inputUnionsScratch) {
            if (vEnd > vBegin && begin < vEnd && vBegin < end) return true;
        }
        if (parameters.indexed && parameters.indexAddress != 0u && parameters.indexCount != 0u && parameters.indexSize != 0u) {
            const auto idxEnd = parameters.indexAddress + static_cast<std::uint64_t>(parameters.indexCount) * parameters.indexSize;
            if (begin < idxEnd && parameters.indexAddress < end) return true;
        }
        if (parameters.indirect.has_value()) {
            const auto argBytes = parameters.indirect->RangeBytes();
            if (parameters.indirect->arguments != 0u && argBytes != 0u && begin < parameters.indirect->arguments + argBytes && parameters.indirect->arguments < end) return true;
            if (parameters.indirect->countIndirect && parameters.indirect->countAddress != 0u && begin < parameters.indirect->countAddress + sizeof(std::uint32_t) && parameters.indirect->countAddress < end) return true;
        }
        for (const auto& color : state.colors) {
            if (color.dccAddress != 0u) {
                const auto dccBytes = Graphics::DccKeyBytes(color.bytes);
                if (dccBytes != 0u && begin < color.dccAddress + dccBytes && color.dccAddress < end) return true;
            }
            if (color.cmaskAddress != 0u && color.cmaskBytes != 0u && begin < color.cmaskAddress + color.cmaskBytes && color.cmaskAddress < end) return true;
        }
        if (depthRecord != nullptr && state.depth.has_value() && state.depth->htileAddress != 0u && depthRecord->HtileBytes() != 0u) {
            const auto htileBytes = depthRecord->HtileBytes();
            if (begin < state.depth->htileAddress + htileBytes && state.depth->htileAddress < end) return true;
        }
        return false;
    };
    bool drawBdaChecked = false;
    bool drawUnattributedBda = false;
    const auto drawNeedsFullFlush = [&]() -> bool {
        if (!draw.complete) return true;
        if (!drawBdaChecked) {
            drawBdaChecked = true;
            drawUnattributedBda = pageTableHandle != VK_NULL_HANDLE && std::ranges::any_of(stages, [&](const Resolve::ResolvedStage& stage) { return shaderHasUnattributedBdaAccess(stage); });
        }
        return drawUnattributedBda;
    };
    if (recorder->HasQueuedKeyStores() && (drawNeedsFullFlush() || recorder->AnyQueuedKeyStore(drawTouches))) recorder->FlushKeyStores();
    if (recorder->HasQueuedStores() && (drawNeedsFullFlush() || recorder->AnyQueuedStore(drawTouches))) recorder->FlushStores();
    totals.storeFlushNanoseconds += elapsed(storesStarted);
    markHangPhase(context, *recorder, 2u);
    const auto readsStarted = TickClock::now();
    consumeCombinedReads(pageTableHandle != VK_NULL_HANDLE ? std::span<const std::pair<std::uint64_t, std::uint64_t>>(draw.decodeReads) : std::span<const std::pair<std::uint64_t, std::uint64_t>>{}, stages, draw.operation.submission, splitTimers);
    bool touchesCollected = false;
    const auto collectTouches = [&] {
        if (touchesCollected) return;
        touchesCollected = true;
        touchRangesScratch.clear();
        if (drawUsesGds) {
            const auto gds = Pm4::GdsAddress();
            touchRangesScratch.emplace_back(gds, gds + Pm4::GdsBytes);
        }
        for (const auto& use : draw.uses) {
            if (use.size != 0u) touchRangesScratch.emplace_back(use.address, use.address + use.size);
        }
        for (const auto& stage : stages) {
            forEachStageKnownBuffer(stage, [&](std::uint64_t address, std::uint64_t bytes, bool) {
                if (address != 0u && bytes != 0u) touchRangesScratch.emplace_back(address, address + bytes);
            });
        }
        for (const auto& [rBegin, rBytes] : draw.decodeReads) {
            if (rBytes != 0u) touchRangesScratch.emplace_back(rBegin, rBegin + rBytes);
        }
        for (const auto& [vBegin, vEnd] : inputUnionsScratch) {
            if (vEnd > vBegin) touchRangesScratch.emplace_back(vBegin, vEnd);
        }
        if (parameters.indexed && parameters.indexAddress != 0u && parameters.indexCount != 0u && parameters.indexSize != 0u) {
            touchRangesScratch.emplace_back(parameters.indexAddress, parameters.indexAddress + static_cast<std::uint64_t>(parameters.indexCount) * parameters.indexSize);
        }
        if (parameters.indirect.has_value()) {
            const auto argBytes = parameters.indirect->RangeBytes();
            if (parameters.indirect->arguments != 0u && argBytes != 0u) touchRangesScratch.emplace_back(parameters.indirect->arguments, parameters.indirect->arguments + argBytes);
            if (parameters.indirect->countIndirect && parameters.indirect->countAddress != 0u) touchRangesScratch.emplace_back(parameters.indirect->countAddress, parameters.indirect->countAddress + sizeof(std::uint32_t));
        }
        for (const auto& color : state.colors) {
            if (color.dccAddress != 0u) {
                const auto dccBytes = Graphics::DccKeyBytes(color.bytes);
                if (dccBytes != 0u) touchRangesScratch.emplace_back(color.dccAddress, color.dccAddress + dccBytes);
            }
            if (color.cmaskAddress != 0u && color.cmaskBytes != 0u) touchRangesScratch.emplace_back(color.cmaskAddress, color.cmaskAddress + color.cmaskBytes);
        }
        if (depthRecord != nullptr && state.depth.has_value() && state.depth->htileAddress != 0u && depthRecord->HtileBytes() != 0u) {
            touchRangesScratch.emplace_back(state.depth->htileAddress, state.depth->htileAddress + depthRecord->HtileBytes());
        }
    };
    const auto pendingOverlap = [&] {
        if (drawUsesGpuImages && drawGpuTable == nullptr) return true;
        collectTouches();
        std::function<bool(std::uint64_t, std::uint64_t)> gpuExtra;
        if (drawUsesGpuImages && drawGpuTable != nullptr) {
            gpuExtra = [drawGpuTable](std::uint64_t begin, std::uint64_t end) { return drawGpuTable->OverlapsLive(begin, end); };
        }
        return RouteMemory::UploadsPendingNowOverlappingRanges(touchRangesScratch, gpuExtra);
    };
    if (!RouteMemory::PublishesSettled()) {
        if ((drawUsesGpuImages || drawNeedsFullFlush()) && !RouteMemory::PublishesCovered()) {
            RouteMemory::AwaitPublishes();
        } else {
            collectTouches();
            RouteMemory::AwaitPublishesOver(touchRangesScratch);
        }
    }
    noteChainStep(recorder, "constants and arguments");
    const bool pendingUploads = RouteMemory::UploadsAnnounced();
    const bool flushUploads = pendingUploads && (!recorder->RenderPassOpen() || drawNeedsFullFlush() || pendingOverlap());
    if (flushUploads) {
        main.chain->later = true;
        phase = TickClock::now();
        std::vector<std::shared_ptr<void>> kept;
        VkAccessFlags priorCovered = 0u;
        VkPipelineStageFlags priorCoveredStages = 0u;
        const auto uploadCommands = recorder->Commands(&priorCovered, &priorCoveredStages);
        if (RouteMemory::RecordPendingUploads(uploadCommands, kept) != 0u) {
            totals.residencyLands++;
            constexpr VkAccessFlags colorDepth = VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
            constexpr VkAccessFlags residentAccess = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_UNIFORM_READ_BIT | VK_ACCESS_INDEX_READ_BIT | VK_ACCESS_VERTEX_ATTRIBUTE_READ_BIT | VK_ACCESS_INDIRECT_COMMAND_READ_BIT | VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT;
            constexpr VkPipelineStageFlags residentStages = VK_PIPELINE_STAGE_DRAW_INDIRECT_BIT | VK_PIPELINE_STAGE_VERTEX_INPUT_BIT | VK_PIPELINE_STAGE_ALL_GRAPHICS_BIT | VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT;
            recorder->MarkCovered(residentAccess | (priorCovered & colorDepth), priorCovered != 0u ? (residentStages | priorCoveredStages) : residentStages);
        } else if (priorCovered != 0u) {
            recorder->MarkCovered(priorCovered, priorCoveredStages != 0u ? priorCoveredStages : VK_PIPELINE_STAGE_ALL_COMMANDS_BIT);
        }
        for (auto& object : kept) recorder->Keep(std::move(object));
        const auto uploadSpent = elapsed(phase);
        totals.hotSplit[3] += uploadSpent;
        totals.uploadNanoseconds += uploadSpent;
        StageCosts::Note(StageCosts::Stage::HostCopy, uploadSpent);
    }
    totals.decodeReadNanoseconds += elapsed(readsStarted);
    const auto comparesStarted = TickClock::now();
    flushCompares(context, *recorder);
    totals.compareFlushNanoseconds += elapsed(comparesStarted);
    split(5);
    std::uint64_t keyShape = 0;
    if (tapeDraw) keyShape = (passReady && planned.plan != nullptr) ? planned.plan->keyShape : Graphics::DrawRenderPassKey(context, state, {});
    planned.keyShape = keyShape;
    std::optional<std::uint64_t> passKey;
    if (passReady) passKey = tapePass.Key(keyShape);
    const bool keyFromPass = passReady && passKey.has_value();
    const auto key = keyFromPass ? *passKey : Graphics::DrawRenderPassKey(context, state, views);
    if (keyFromPass && framebufferFromPass) RecordPlans::Note(RecordPlans::Count::PassDraws);
    auto& passReads = passReadsScratch;
    auto& passWrites = passWritesScratch;
    auto& drawTargets = drawTargetsScratch;
    passReads.clear();
    passWrites.clear();
    drawTargets.clear();
    const bool depthWritten = state.depth.has_value() && state.depthWrite;
    const bool stencilWritten = state.depth.has_value() && state.stencilTest && writesStencil(state);
    for (std::size_t index = 0; index < draw.uses.size(); ++index) {
        const auto& use = draw.uses[index];
        if (use.size == 0u) continue;
        const std::pair range{use.address, use.address + use.size};
        if (use.write && Downgrades::Watching() && !stages.empty()) Downgrades::WatchProgramWrite(stages.back().program.codeAddress, use.address, use.size);
        if (index >= draw.targetBegin && index < draw.targetEnd) {
            const bool readOnlyDepth = state.depth.has_value() && (
                (!depthWritten && state.depth->address != 0u && use.address == state.depth->address) ||
                (!stencilWritten && state.depth->stencilAddress != 0u && use.address == state.depth->stencilAddress) ||
                (!depthWritten && !stencilWritten && state.depth->htileAddress != 0u && use.address == state.depth->htileAddress));
            if (!readOnlyDepth) drawTargets.push_back(range);
        }
        else if (use.write) passWrites.push_back(range);
        else passReads.push_back(range);
    }
    if (parameters.indirect.has_value()) {
        const auto argBytes = parameters.indirect->RangeBytes();
        if (parameters.indirect->arguments != 0u && argBytes != 0u) passReads.emplace_back(parameters.indirect->arguments, parameters.indirect->arguments + argBytes);
        if (parameters.indirect->countIndirect && parameters.indirect->countAddress != 0u) passReads.emplace_back(parameters.indirect->countAddress, parameters.indirect->countAddress + sizeof(std::uint32_t));
    }
    if (!passWrites.empty()) RouteMemory::NoteGpuWrites(passWrites);
    const bool useOptimalDepth = depthRecord != nullptr && pipeline->DynamicRendering();
    const bool depthSampledExplicit = useOptimalDepth && std::ranges::any_of(passReads, [&](const auto& read) { return readsDepth(*depthRecord, read); });
    const bool depthWritable = depthWritten || stencilWritten || (depthRecord != nullptr && depthRecord->PendingClear());
    bool depthSampledBindless = false;
    if (useOptimalDepth && !depthWritable && !depthSampledExplicit && gpuImagesProgram(draw) != nullptr) {
        if (auto* gpuTable = GpuImages::Installed(); gpuTable != nullptr) {
            depthSampledBindless = (depthRecord->PlaneBytes() != 0u && gpuTable->OverlapsLive(depthRecord->Key().address, depthRecord->Key().address + depthRecord->PlaneBytes())) ||
                                   (depthRecord->Key().stencilAddress != 0u && depthRecord->StencilBytes() != 0u && gpuTable->OverlapsLive(depthRecord->Key().stencilAddress, depthRecord->Key().stencilAddress + depthRecord->StencilBytes()));
        }
    }
    const bool depthSampled = depthSampledExplicit || depthSampledBindless;
    const VkImageLayout desiredDepthLayout = useOptimalDepth ? depthLayoutFor(*depthRecord, depthSampled, depthWritable) : VK_IMAGE_LAYOUT_GENERAL;
    const bool depthLayoutMismatch = useOptimalDepth && depthRecord->CurrentLayout() != desiredDepthLayout;
    const bool useOptimalColor = pipeline->DynamicRendering() && !targetRecords.empty();
    std::array<VkImageLayout, 8> desiredColorLayouts{};
    desiredColorLayouts.fill(VK_IMAGE_LAYOUT_GENERAL);
    std::uint64_t colorLayoutBits = 0u;
    bool colorLayoutMismatch = false;
    bool generalTargets = false;
    auto* colorGpuTable = (useOptimalColor && gpuImagesProgram(draw) != nullptr) ? GpuImages::Installed() : nullptr;
    for (std::size_t i = 0; i < targetRecords.size() && i < state.colors.size() && i < 8u; ++i) {
        auto* vulkan = dynamic_cast<Images::VulkanSurface*>(targetRecords[i]->device.get());
        if (vulkan == nullptr) continue;
        const bool bindlessFeedback = colorGpuTable != nullptr && targetRecords[i]->key.bytes != 0u && colorGpuTable->OverlapsLive(targetRecords[i]->key.address, targetRecords[i]->key.address + targetRecords[i]->key.bytes);
        const VkImageLayout wanted = (state.colors[i].partialWriteMask == 0u && useOptimalColor && vulkan->OptimalLayout() && !bindlessFeedback) ? VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL : VK_IMAGE_LAYOUT_GENERAL;
        desiredColorLayouts[i] = wanted;
        if (wanted == VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL) colorLayoutBits |= (std::uint64_t{1} << i);
        if (vulkan->CurrentLayout() != wanted) colorLayoutMismatch = true;
        if (!vulkan->OptimalLayout()) generalTargets = true;
    }
    const std::uint64_t depthLayoutTag = desiredDepthLayout == VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL ? 1u : desiredDepthLayout == VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL ? 2u : 0u;
    const auto passDrawKey = (useOptimalDepth || useOptimalColor) ? (key ^ ((depthLayoutTag | (colorLayoutBits << 2u)) * 0x9e3779b97f4a7c15ull)) : key;
    auto& attachments = attachmentsScratch;
    attachments.clear();
    for (const auto& resident : residents) attachments.push_back({resident->Image(), true});
    Graphics::PassAccess access{passReads, passWrites, stageStorageImages, attachments};
    const bool storesImages = std::ranges::any_of(stageStorageImages, [](const std::pair<VkImage, bool>& image) { return image.second; });
    access.anyReads = pageTableHandle != VK_NULL_HANDLE || gpuImagesProgram(draw) != nullptr;
    access.step = passStepOf(draw);
    access.anyWrites = pageTableHandle != VK_NULL_HANDLE && std::ranges::any_of(stages, [&](const Resolve::ResolvedStage& stage) {
        return shaderStoresThroughAddresses(stage.program.result) && (access.step == 0u || !draw.complete || shaderUnattributedBdaAccess(stage).stores);
    });
    const bool feedback = recorder->RenderPassOpen() && readsPassTargets(passReads, access.step);
    const bool sharesDepth = context.oneImageLayout && useOptimalDepth;
    const bool ordersDepth = sharesDepth && recorder->RenderPassOpen() && depthClash(access.step, depthSampled, depthWritable);
    if (feedback) totals.passFeedback++;
    const bool snapshotArguments = parameters.indirect && (meshArgumentOwned != nullptr || (ring != nullptr && argumentBuffer == ring->Handle())) && !argumentPatch.has_value() && !meshArgumentPatch.has_value() && !meshRestartPatch.has_value();
    const bool needsIndirectProbe = parameters.indirect && !snapshotArguments && !meshIndirect && willProbeDrawArguments(*parameters.indirect, stages.empty() ? 0u : stages.back().program.codeAddress);
    RecordPlans::PassInputs passInputs;
    passInputs.merges = true;
    passInputs.complete = draw.complete;
    passInputs.feedback = feedback;
    passInputs.storesImages = storesImages && access.step == 0u;
    passInputs.argumentPatch = argumentPatch.has_value();
    passInputs.meshPatch = meshArgumentPatch.has_value() || meshRestartPatch.has_value();
    passInputs.indirectProbe = needsIndirectProbe;
    passInputs.indirect = parameters.indirect.has_value();
    passInputs.snapshot = snapshotArguments;
    passInputs.indirectCount = indirectCount.has_value();
    passInputs.fenced = state.depth.has_value() || generalTargets;
    passInputs.indirectClass = indirectClass;
    RecordPlans::PassDecision passDecision;
    if (planned.tape && planned.replay && planned.plan != nullptr && passInputs == planned.plan->passInputs) {
        passDecision = planned.plan->pass;
    } else {
        if (planned.tape && planned.replay) {
            planned.partial = true;
            emitFallback(RecordPlans::EmitMiss::Pass);
            RecordPlans::Note(RecordPlans::Count::PassInputsChanged);
        }
        passDecision = RecordPlans::DecidePass(passInputs);
    }
    const bool forced = passDecision.forced;
    const bool fenced = passDecision.fenced;
    if (main.chain->expecting) chainForcedBy = forced ? forcedText(passInputs, draw, parameters) : std::string{};
    if (planned.tapping) {
        planned.passInputs = passInputs;
        planned.pass = passDecision;
    }
    if (feedback && runNotes.Pending()) flushRunNotes(RecordPlans::Flush::PassFeedback);
    split(6);
    if (hangMarking()) {
        const auto marked = recorder->Commands();
        Graphics::RecordMemoryBarrier(context, marked, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_MEMORY_WRITE_BIT, VK_ACCESS_TRANSFER_WRITE_BIT);
        markHang(context, *recorder, marked, stages.empty() ? 0u : Downgrades::ProgramHash(stages.back().program.codeAddress), 0u, draw);
    }
    if (auto* table = GpuImages::Installed(); table != nullptr && !recorder->RenderPassOpen()) table->PrepareBatch(*recorder);
    bool hasPendingTargetClear = depthRecord != nullptr && depthRecord->PendingClear();
    if (!hasPendingTargetClear) {
        for (std::size_t i = 0; i < targetRecords.size() && i < state.colors.size(); ++i) {
            if (targetRecords[i]->device != nullptr && targetRecords[i]->device->HasPendingClear()) {
                hasPendingTargetClear = true;
                break;
            }
        }
    }
    const bool hasPendingDepthSamplingTransition = depthWaitsForSampling(desiredDepthLayout != VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL ? depthRecord.get() : nullptr);
    const bool hasPendingColorSamplingTransition = colorWaitsForSampling(targetRecords);
    if (main.chain->expecting) chainKeepsGeneral = depthLayoutMismatch && depthRecord->CurrentLayout() == VK_IMAGE_LAYOUT_GENERAL && !(forced || hasPendingTargetClear || colorLayoutMismatch || hasPendingDepthSamplingTransition || hasPendingColorSamplingTransition);
    if (main.chain->expecting && !forced) {
        if (hasPendingTargetClear) chainForcedBy += " for a clear that waits,";
        if (depthLayoutMismatch) chainForcedBy += " for the depth layout " + std::to_string(depthRecord->CurrentLayout()) + " wanted " + std::to_string(desiredDepthLayout) + (depthSampledExplicit ? " sampled," : depthSampledBindless ? " in the image table," : depthWritable ? " written," : " tested,");
        if (colorLayoutMismatch) chainForcedBy += " for a color layout, image table " + std::string(colorGpuTable != nullptr ? "used," : "unused,");
        if (hasPendingDepthSamplingTransition) chainForcedBy += " for another depth image to be sampled,";
        if (hasPendingColorSamplingTransition) chainForcedBy += " for another color image to be sampled,";
    }
    noteChainStep(recorder, "uploads and layouts");
    const auto stepBefore = recorder->PassStep();
    const auto start = recorder->StartDrawPass(passDrawKey, forced || hasPendingTargetClear || depthLayoutMismatch || colorLayoutMismatch || hasPendingDepthSamplingTransition || hasPendingColorSamplingTransition || ordersDepth, fenced, access);
    split(7);
    const auto drawSerial = recorder->OpenBatchSerial();
    if (drawSerial != serial) {
        ++totals.batchMoves;
        if (space.has_value()) space->ExtendSerial(serial, drawSerial);
        for (auto& [pool, poolSerial] : pools) {
            if (poolSerial == serial) poolSerial = drawSerial;
        }
        if (cachedSetSerial == serial) cachedSetSerial = drawSerial;
        for (auto& fault : faults) {
            if (fault.serial == serial) fault.serial = drawSerial;
        }
        for (auto& [id, entry] : maps) {
            if (entry.serial == serial) entry.serial = drawSerial;
        }
        for (auto& entry : retiredMaps) {
            if (entry.serial == serial) entry.serial = drawSerial;
        }
    }
    const auto commands = start.commands;
    auto& recording = recorder->GraphicsState();
    if (start.continued) {
        totals.passesContinued++;
        for (const auto& range : drawTargets) {
            if (std::ranges::find(passTargets, range) == passTargets.end()) passTargets.push_back(range);
        }
    } else {
        totals.passesBegun++;
        totals.passBreaks[static_cast<std::size_t>(start.reason)]++;
        if (start.reason == Graphics::PassBreak::Forced) {
            const std::uint32_t depthWhy = !depthLayoutMismatch ? 0u : desiredDepthLayout == VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL ? 1u : (desiredDepthLayout == VK_IMAGE_LAYOUT_GENERAL ? 2u : 5u) + (depthWritten ? 0u : stencilWritten ? 1u : 2u);
            totals.forcedWhy[(draw.complete ? 0u : 1u) | (feedback ? 2u : 0u) | (storesImages ? 4u : 0u) | (passInputs.meshPatch || passInputs.argumentPatch || passInputs.indirectProbe ? 8u : 0u) | (hasPendingTargetClear ? 16u : 0u) | (colorLayoutMismatch ? 32u : 0u) |
                (hasPendingDepthSamplingTransition ? 64u : 0u) | (hasPendingColorSamplingTransition ? 128u : 0u) | depthWhy << 8u | (access.step != 0u && access.step == stepBefore ? 2048u : 0u) | (ordersDepth ? 4096u : 0u)]++;
            if (!draw.complete) totals.forcedIncomplete++;
            if (storesImages) totals.forcedStores++;
            if (parameters.indirect && !snapshotArguments) totals.forcedIndirect++;
            if (indirectCount.has_value()) totals.forcedCount++;
        }
        passTargets.assign(drawTargets.begin(), drawTargets.end());
        passDepth = {sharesDepth ? depthRecord : nullptr, 0u, 0u};
        recorder->PrepareSampleSlot();
    }
    if (passDepth.record != nullptr) noteDepthUse(access.step, depthSampled, depthWritable);
    if (start.barrier) orderPass(context, commands);
    const auto* maskedState = masked.has_value() ? &*masked : nullptr;
    if (start.continued) {
        if (parameters.indirect && !snapshotArguments && !meshIndirect && Downgrades::Active() && parameters.indirect->count != 0u && parameters.indirect->recordBytes <= 24u) {
            ++argumentProbes[stages.empty() ? 0u : stages.back().program.codeAddress];
        }
        pipeline->Continue(recording, state, maskedState);
    } else {
        const auto leadingPatches = planned.emitting ? planned.plan->list.Leading(RecordPlans::Op::ArgumentPatch) : 0u;
        if (planned.emitting && leadingPatches != (argumentPatch ? 1u : 0u)) emitFallback(RecordPlans::EmitMiss::List);
        bool argumentPatchBarrierEmitted = false;
        if (argumentPatch) {
            using Rule = Pm4::DrawParameters::IndirectDraw::Rule;
            const auto& args = *parameters.indirect;
            const std::array<RecordPlans::Operand, ArgumentPatchOperands> patchOperands{
                patchOperand(PatchArgumentPatch, handleBits(argumentPatch->source)), patchOperand(PatchArgumentPatch + 1u, argumentPatch->sourceOffset), patchOperand(PatchArgumentPatch + 2u, argumentPatch->sourceDevice), patchOperand(PatchArgumentPatch + 3u, argumentPatch->ringOffset),
                patchOperand(PatchArgumentPatch + 4u, args.count), patchOperand(PatchArgumentPatch + 5u, args.stride), patchOperand(PatchArgumentPatch + 6u, args.recordBytes),
                patchOperand(PatchArgumentPatch + 7u, args.vertexRule == Rule::Constant ? 1u : 0u), patchOperand(PatchArgumentPatch + 8u, args.vertexConstant), patchOperand(PatchArgumentPatch + 9u, args.instanceRule == Rule::Constant ? 1u : 0u), patchOperand(PatchArgumentPatch + 10u, args.instanceConstant),
                fixedOperand(0u)};
            for (std::size_t index = 0; index + 1u < patchOperands.size(); ++index) emitPatch[PatchArgumentPatch + index] = patchOperands[index].value;
            const auto issuePatch = [&](const RecordPlans::Issued& command) -> bool {
                if (command.op != RecordPlans::Op::ArgumentPatch || command.values.size() != ArgumentPatchOperands) return false;
                const auto values = command.values;
                auto patched = args;
                patched.count = static_cast<std::uint32_t>(values[4]);
                patched.stride = static_cast<std::uint32_t>(values[5]);
                patched.recordBytes = static_cast<std::uint32_t>(values[6]);
                patched.vertexRule = values[7] != 0u ? Rule::Constant : Rule::InPlace;
                patched.vertexConstant = static_cast<std::uint32_t>(values[8]);
                patched.instanceRule = values[9] != 0u ? Rule::Constant : Rule::InPlace;
                patched.instanceConstant = static_cast<std::uint32_t>(values[10]);
                const bool minOne = values[11] != 0u;
                const auto source = handleFrom<VkBuffer>(values[0]);
                const auto sourceOffset = static_cast<VkDeviceSize>(values[1]);
                const auto sourceDevice = static_cast<VkDeviceAddress>(values[2]);
                const auto ringOffset = static_cast<VkDeviceSize>(values[3]);
                const std::uint32_t maxWork = 0xffffffffu;
                const Graphics::Recorder::DrawArgumentRules rules{patched.count, patched.stride / 4u, patched.recordBytes / 4u, maxWork, patched.vertexRule == Rule::Constant ? 1u : 0u, patched.VertexDwordOffset() / 4u, patched.vertexConstant, (patched.instanceRule == Rule::Constant ? 1u : 0u) | (minOne ? 2u : 0u), patched.InstanceDwordOffset() / 4u, patched.instanceConstant};
                if (sourceDevice != 0u && recorder->RecordDrawArguments(commands, sourceDevice, ringAddress + ringOffset, rules)) {
                    argumentPatchBarrierEmitted = true;
                } else {
                    PatchIndirectArguments(context, commands, patched, source, sourceOffset, ring->Handle(), ringOffset);
                    if (minOne) {
                        const std::uint32_t one = 1u;
                        Graphics::RecordMemoryBarrier(context, commands, VK_PIPELINE_STAGE_DRAW_INDIRECT_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_TRANSFER_WRITE_BIT);
                        for (std::uint32_t record = 0; record < patched.count; ++record) context.Resolved(&Graphics::DeviceFunctions::cmdUpdateBuffer, "vkCmdUpdateBuffer")(commands, ring->Handle(), ringOffset + static_cast<VkDeviceSize>(record) * patched.stride + 4u, 4, &one);
                        Graphics::RecordMemoryBarrier(context, commands, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_DRAW_INDIRECT_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_INDIRECT_COMMAND_READ_BIT | VK_ACCESS_TRANSFER_READ_BIT);
                    }
                }
                totals.patchedArguments++;
                return true;
            };
            bool emittedPatch = false;
            if (planned.emitting) {
                RecordPlans::FunctionSink sink(issuePatch);
                const auto stop = RecordPlans::EmitList(planned.plan->list, {emitBatch, emitPatch, {}}, sink, 0u, leadingPatches);
                if (stop == RecordPlans::EmitStop::Sink) {
                    reason = "emitted argument patch refused";
                    return false;
                }
                emittedPatch = stop == RecordPlans::EmitStop::None;
                if (emittedPatch) listCommand(RecordPlans::Op::ArgumentPatch, patchOperands);
                else emitFallback(RecordPlans::EmitMiss::List);
            }
            if (!emittedPatch && !issueCommand(issuePatch, RecordPlans::Op::ArgumentPatch, patchOperands)) {
                reason = "argument patch refused";
                return false;
            }
        }
        if (meshArgumentPatch) {
            if (!recorder->RecordMeshArguments(commands, meshArgumentPatch->source, meshArgumentPatch->destination, meshRuleWords(meshArgumentPatch->rules))) {
                reason = "mesh indirect argument dispatch failed";
                return false;
            }
        }
        if (meshRestartPatch) {
            if (!recorder->RecordMeshRestartTable(commands, meshRestartPatch->source, meshRestartPatch->destination, meshRestartPatch->indexCount, meshRestartPatch->indexSize)) {
                reason = "mesh restart table dispatch failed";
                return false;
            }
            if (convertsRestarts) {
                if (runNotes.Pending()) flushRunNotes(RecordPlans::Flush::Reader);
                restartTable->stamp = Events::Shared().SettledSerial();
                restartTable->settled = true;
            }
        }
        if (parameters.indirect && !snapshotArguments && !meshIndirect) probeDrawArguments(context, *recorder, commands, *parameters.indirect, parameters.indexed, argumentPatch ? "patched copy" : "read in place", argumentBuffer, argumentOffset, indirectCount, stages.empty() ? 0u : stages.back().program.codeAddress, argumentPatch ? argumentPatch->source : VK_NULL_HANDLE, argumentPatch ? argumentPatch->sourceOffset : 0u);
        if (parameters.indirect || meshRestartPatch) {
            if ((prepatched || argumentPatchBarrierEmitted) && !meshRestartPatch) {
            } else if (snapshotArguments && !meshRestartPatch) {
                Graphics::RecordMemoryBarrier(context, commands, VK_PIPELINE_STAGE_HOST_BIT, VK_PIPELINE_STAGE_DRAW_INDIRECT_BIT, VK_ACCESS_HOST_WRITE_BIT, VK_ACCESS_INDIRECT_COMMAND_READ_BIT);
            } else if (argumentPatch.has_value() && !meshRestartPatch) {
                Graphics::RecordMemoryBarrier(context, commands, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_DRAW_INDIRECT_BIT, VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_INDIRECT_COMMAND_READ_BIT);
            } else {
                Graphics::RecordMemoryBarrier(context, commands, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT | VK_PIPELINE_STAGE_ALL_GRAPHICS_BIT | VK_PIPELINE_STAGE_HOST_BIT, (meshIndirect || meshRestartPatch) ? (VK_PIPELINE_STAGE_DRAW_INDIRECT_BIT | VK_PIPELINE_STAGE_MESH_SHADER_BIT_EXT) : VK_PIPELINE_STAGE_DRAW_INDIRECT_BIT, VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT | VK_ACCESS_HOST_WRITE_BIT, (meshIndirect || meshRestartPatch) ? (VK_ACCESS_INDIRECT_COMMAND_READ_BIT | VK_ACCESS_SHADER_READ_BIT) : VK_ACCESS_INDIRECT_COMMAND_READ_BIT);
            }
        }
        if (!depthsInAttachmentLayout.empty()) {
            transitionDepthsForSamplingCommands(commands, recorder, desiredDepthLayout != VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL ? depthRecord.get() : nullptr);
        }
        if (!colorsInAttachmentLayout.empty()) {
            transitionColorsForSamplingCommands(context, commands, targetRecords);
        }
        Graphics::Pipeline::BeginOps beginOps{};
        const bool hasBeginOps = settleTargets(commands, *pipeline, state, targetRecords, depthRecord, desiredColorLayouts, desiredDepthLayout, beginOps);
        if (dynamicPass) {
            pipeline->Begin(recording, views, state.renderExtent, state, maskedState, false, VK_IMAGE_LAYOUT_GENERAL, hasBeginOps ? &beginOps : nullptr);
        } else {
            pipeline->Begin(recording, *framebuffer, state.renderExtent, state, maskedState, false, VK_IMAGE_LAYOUT_GENERAL, hasBeginOps ? &beginOps : nullptr);
        }
        lastGraphicsHeapLayout = VK_NULL_HANDLE;
        lastGraphicsHeapSet = VK_NULL_HANDLE;
    }

    const auto bind = context.Resolved(&Graphics::DeviceFunctions::cmdBindDescriptorSets, "vkCmdBindDescriptorSets");
    const VkDescriptorSet heapSet = heap->Set();
    std::uint64_t timedProgram = 0;
    for (const auto& one : stages) {
        if (timedProgram == 0 || one.program.stage == ShaderRecompiler::ShaderStage::Fragment) timedProgram = one.program.codeAddress;
    }
    const auto beforeDraw = [&]() {
        noteFaultToken(context, *recorder, commands, stages, FaultStage::graphics, parameters.indirect ? "indirect" : (parameters.indexed ? "indexed" : "draw"), parameters.indexCount, parameters.instanceCount);
        recorder->NoteSampledDraw(commands);
        return recorder->BeginInPassGpuTiming(DrawTimingKey | (std::uint64_t{0x7ec} << 48u) | (timedProgram & 0xffffffffffffull));
    };
    const auto issueDraw = [&](const RecordPlans::Issued& command) -> bool {
        const auto values = command.values;
        switch (command.op) {
            case RecordPlans::Op::Sets: return bindSets(bind, commands, drawSerial, true, values);
            case RecordPlans::Op::Push:
                if (values.size() != 1u || command.bytes.size() < Graphics::PipelinePushConstantBytes) return false;
                if (meshWindow) Graphics::BindMeshWindow(context, commands, pipeline->Layout());
                pipeline->PushConstants(commands, static_cast<VkShaderStageFlags>(values[0]), std::span<const std::byte, Graphics::PipelinePushConstantBytes>(command.bytes.data(), Graphics::PipelinePushConstantBytes));
                return true;
            case RecordPlans::Op::Vertex: {
                if (values.empty() || values[0] > EmitVertexBuffers || values.size() != 1u + 2u * values[0]) return false;
                const auto count = static_cast<std::uint32_t>(values[0]);
                for (std::uint32_t index = 0; index < count; ++index) {
                    emitBuffers[index] = handleFrom<VkBuffer>(values[1u + index]);
                    emitOffsets[index] = static_cast<VkDeviceSize>(values[1u + count + index]);
                }
                context.Resolved(&Graphics::DeviceFunctions::cmdBindVertexBuffers, "vkCmdBindVertexBuffers")(commands, 0, count, emitBuffers.data(), emitOffsets.data());
                return true;
            }
            case RecordPlans::Op::Index:
                if (values.size() != 3u) return false;
                context.Resolved(&Graphics::DeviceFunctions::cmdBindIndexBuffer, "vkCmdBindIndexBuffer")(commands, handleFrom<VkBuffer>(values[0]), static_cast<VkDeviceSize>(values[1]), static_cast<VkIndexType>(values[2]));
                return true;
            case RecordPlans::Op::Draw: {
                if (values.size() != 4u) return false;
                const auto timing = beforeDraw();
                context.Resolved(&Graphics::DeviceFunctions::cmdDraw, "vkCmdDraw")(commands, static_cast<std::uint32_t>(values[0]), static_cast<std::uint32_t>(values[1]), static_cast<std::uint32_t>(values[2]), static_cast<std::uint32_t>(values[3]));
                recorder->EndGpuTiming(timing);
                return true;
            }
            case RecordPlans::Op::DrawIndexed: {
                if (values.size() != 5u) return false;
                const auto timing = beforeDraw();
                context.Resolved(&Graphics::DeviceFunctions::cmdDrawIndexed, "vkCmdDrawIndexed")(commands, static_cast<std::uint32_t>(values[0]), static_cast<std::uint32_t>(values[1]), static_cast<std::uint32_t>(values[2]), static_cast<std::int32_t>(static_cast<std::uint32_t>(values[3])), static_cast<std::uint32_t>(values[4]));
                recorder->EndGpuTiming(timing);
                return true;
            }
            case RecordPlans::Op::DrawIndirect:
            case RecordPlans::Op::DrawIndexedIndirect: {
                if (values.size() != 4u) return false;
                const auto timing = beforeDraw();
                const auto buffer = handleFrom<VkBuffer>(values[0]);
                const auto offset = static_cast<VkDeviceSize>(values[1]);
                if (command.op == RecordPlans::Op::DrawIndexedIndirect) context.Resolved(&Graphics::DeviceFunctions::cmdDrawIndexedIndirect, "vkCmdDrawIndexedIndirect")(commands, buffer, offset, static_cast<std::uint32_t>(values[2]), static_cast<std::uint32_t>(values[3]));
                else context.Resolved(&Graphics::DeviceFunctions::cmdDrawIndirect, "vkCmdDrawIndirect")(commands, buffer, offset, static_cast<std::uint32_t>(values[2]), static_cast<std::uint32_t>(values[3]));
                recorder->EndGpuTiming(timing);
                return true;
            }
            default: return false;
        }
    };
    const bool loopedIndirect = parameters.indirect && (indirectCount.has_value() || (parameters.indirect->count > 1u && !context.multiDrawIndirect));
    const bool listable = !isMesh && !meshGrid && !meshIndirect && !loopedIndirect && vertexBuffers.size() <= EmitVertexBuffers;
    if (!listable) {
        planned.listing = false;
        emitFallback(RecordPlans::EmitMiss::List);
    }
    planned.emitShape = (std::uint64_t{1} << 40u) | static_cast<std::uint64_t>(setDynamicCounts[0]) | (static_cast<std::uint64_t>(setDynamicCounts[1]) << 8u) | (static_cast<std::uint64_t>(vertexBuffers.size()) << 16u) | (sets.split ? std::uint64_t{1} << 32u : 0u) | (indexInput ? std::uint64_t{1} << 33u : 0u) | (parameters.indirect ? std::uint64_t{1} << 34u : 0u) | (parameters.indexed ? std::uint64_t{1} << 35u : 0u) | (argumentPatch ? std::uint64_t{1} << 36u : 0u);
    emitBatch[BatchSet0] = handleBits(descriptorSets[0]);
    emitBatch[BatchSet0 + 1u] = sets.split ? handleBits(descriptorSets[1]) : 0u;
    emitBatch[BatchHeap] = handleBits(heapSet);
    for (std::uint32_t set = 0; set < 2u; ++set) {
        for (std::uint32_t index = 0; index < setDynamicCounts[set]; ++index) emitPatch[PatchDynamic + set * 8u + index] = setDynamicOffsets[set][index];
    }
    if (listable) {
        for (std::size_t index = 0; index < vertexBuffers.size(); ++index) {
            emitPatch[PatchVertexBuffer + index] = handleBits(vertexBuffers[index]);
            emitPatch[PatchVertexOffset + index] = vertexOffsets[index];
        }
    }
    std::array<RecordPlans::Operand, 3> indexOperands;
    if (indexInput) indexOperands = indexOperandsOf(emitPatch, PatchIndexBuffer, *indexInput, parameters.indexSize);
    if (parameters.indirect) {
        emitPatch[PatchParameters] = parameters.indirect->count;
        emitPatch[PatchParameters + 1u] = parameters.indirect->stride;
        emitPatch[PatchArguments] = handleBits(argumentBuffer);
        emitPatch[PatchArguments + 1u] = argumentOffset;
    } else {
        emitPatch[PatchParameters] = parameters.indexCount;
        emitPatch[PatchParameters + 1u] = parameters.instanceCount;
        emitPatch[PatchParameters + 2u] = parameters.firstVertex;
        emitPatch[PatchParameters + 3u] = parameters.firstInstance;
    }
    bool issued = false;
    if (main.chain->expecting) compareChain(draw, {pipeline.get(), passDrawKey, start.continued, descriptorSets, setDynamicOffsets, setDynamicCounts, std::span<const std::byte>(block), pushStages, std::span<const VkBuffer>(vertexBuffers), std::span<const VkDeviceSize>(vertexOffsets), indexInput, argumentBuffer, argumentOffset}, start.reason);
    if (planned.emitting && planned.plan->emitShape != planned.emitShape) emitFallback(RecordPlans::EmitMiss::List);
    if (planned.emitting) {
        RecordPlans::FunctionSink sink(issueDraw);
        const auto stop = RecordPlans::EmitList(planned.plan->list, {emitBatch, emitPatch, std::span<const std::byte>(block)}, sink, planned.plan->list.Leading(RecordPlans::Op::ArgumentPatch));
        if (stop == RecordPlans::EmitStop::Sink) {
            reason = "emitted draw command refused";
            return false;
        }
        issued = stop == RecordPlans::EmitStop::None;
        if (!issued) emitFallback(RecordPlans::EmitMiss::List);
        planned.emitted = issued;
    }
    if (!issued) {
        setsOperands(VK_PIPELINE_BIND_POINT_GRAPHICS, pipeline->Layout(), ShaderRecompiler::RuntimeAbi::DescriptorSet, BatchSet0, descriptorSets[0], std::span<const std::uint32_t>(setDynamicOffsets[0].data(), setDynamicCounts[0]), PatchDynamic);
        bool ok = issueCommand(issueDraw, RecordPlans::Op::Sets, emitOperands);
        if (sets.split) {
            setsOperands(VK_PIPELINE_BIND_POINT_GRAPHICS, pipeline->Layout(), ShaderRecompiler::RuntimeAbi::FragmentDescriptorSet, BatchSet0 + 1u, descriptorSets[1], std::span<const std::uint32_t>(setDynamicOffsets[1].data(), setDynamicCounts[1]), PatchDynamic + 8u);
            ok = ok && issueCommand(issueDraw, RecordPlans::Op::Sets, emitOperands);
        }
        setsOperands(VK_PIPELINE_BIND_POINT_GRAPHICS, pipeline->Layout(), ShaderRecompiler::RuntimeAbi::DirectHeapSet, BatchHeap, heapSet, {}, PatchDynamic);
        ok = ok && issueCommand(issueDraw, RecordPlans::Op::Sets, emitOperands);
        const std::array pushOperands{fixedOperand(static_cast<std::uint64_t>(pushStages))};
        ok = ok && issueCommand(issueDraw, RecordPlans::Op::Push, pushOperands, std::span<const std::byte>(block));
        if (!vertexBuffers.empty()) {
            if (listable) {
                emitOperands.clear();
                emitOperands.push_back(fixedOperand(vertexBuffers.size()));
                for (std::size_t index = 0; index < vertexBuffers.size(); ++index) emitOperands.push_back(patchOperand(static_cast<std::uint16_t>(PatchVertexBuffer + index), handleBits(vertexBuffers[index])));
                for (std::size_t index = 0; index < vertexBuffers.size(); ++index) emitOperands.push_back(patchOperand(static_cast<std::uint16_t>(PatchVertexOffset + index), vertexOffsets[index]));
                ok = ok && issueCommand(issueDraw, RecordPlans::Op::Vertex, emitOperands);
            } else {
                context.Resolved(&Graphics::DeviceFunctions::cmdBindVertexBuffers, "vkCmdBindVertexBuffers")(commands, 0, static_cast<std::uint32_t>(vertexBuffers.size()), vertexBuffers.data(), vertexOffsets.data());
            }
        }
        if (indexInput) {
            ok = ok && issueCommand(issueDraw, RecordPlans::Op::Index, indexOperands);
        }
        if (listable && parameters.indirect) {
            const std::array indirectOperands{patchOperand(PatchArguments, handleBits(argumentBuffer)), patchOperand(PatchArguments + 1u, argumentOffset), patchOperand(PatchParameters, parameters.indirect->count), patchOperand(PatchParameters + 1u, parameters.indirect->stride)};
            ok = ok && issueCommand(issueDraw, parameters.indexed ? RecordPlans::Op::DrawIndexedIndirect : RecordPlans::Op::DrawIndirect, indirectOperands);
        } else if (listable && parameters.indexed) {
            const std::array drawOperands{patchOperand(PatchParameters, parameters.indexCount), patchOperand(PatchParameters + 1u, parameters.instanceCount), fixedOperand(0u), patchOperand(PatchParameters + 2u, parameters.firstVertex), patchOperand(PatchParameters + 3u, parameters.firstInstance)};
            ok = ok && issueCommand(issueDraw, RecordPlans::Op::DrawIndexed, drawOperands);
        } else if (listable) {
            const std::array drawOperands{patchOperand(PatchParameters, parameters.indexCount), patchOperand(PatchParameters + 1u, parameters.instanceCount), patchOperand(PatchParameters + 2u, parameters.firstVertex), patchOperand(PatchParameters + 3u, parameters.firstInstance)};
            ok = ok && issueCommand(issueDraw, RecordPlans::Op::Draw, drawOperands);
        }
        if (!ok) {
            reason = "draw command refused";
            return false;
        }
    }
    if (!listable) {
        const auto drawTiming = beforeDraw();
        if (meshIndirect) {
            context.Function<PFN_vkCmdDrawMeshTasksIndirectEXT>("vkCmdDrawMeshTasksIndirectEXT")(commands, argumentBuffer, argumentOffset, 1, sizeof(VkDrawMeshTasksIndirectCommandEXT));
        } else if (meshGrid) {
            if (Downgrades::Active() && meshTraceLines.fetch_add(1, std::memory_order_relaxed) < 40u) {
                std::string stagesText;
                for (std::size_t index = 0; index < stages.size(); ++index) {
                    const auto& stage = stages[index];
                    char text[200];
                    std::snprintf(text, sizeof(text), " [%016llx stage %d push %u+%zu attributes %zu known %zu window %d]", static_cast<unsigned long long>(Downgrades::ProgramHash(stage.program.codeAddress)), static_cast<int>(stage.program.stage), shaders[index].pushConstantOffset, stage.program.result->pushConstants.size(), stage.program.vertexAttributes.size(), stage.program.variant != nullptr ? stage.program.variant->info.info.knownBuffers.size() : 0u, stage.program.result->meshWindowBuffer ? 1 : 0);
                    stagesText += text;
                }
                std::size_t meshBindings = 0;
                for (const auto& binding : draw.layout.bindings) meshBindings += binding.stage == 0u ? 1u : 0u;
                std::fprintf(stderr, "[recode-mesh] groups %u layers %u stride %u instances %u indices %u size %u indexed %d at 0x%llx first vertex %u input %u per group %u; bindings %zu (%zu mesh), uses %zu; push stages 0x%x;%s\n", meshGrid->groups, meshGrid->layers, meshGrid->layerStride, parameters.instanceCount, parameters.indexCount, parameters.indexSize, parameters.indexed ? 1 : 0, static_cast<unsigned long long>(parameters.indexAddress), parameters.firstVertex, state.stages.mesh->inputPrimitive, state.stages.mesh->primitivesPerGroup, draw.layout.bindings.size(), meshBindings, draw.uses.size(), static_cast<unsigned>(pushStages), stagesText.c_str());
            }
            context.Function<PFN_vkCmdDrawMeshTasksEXT>("vkCmdDrawMeshTasksEXT")(commands, meshGrid->groups, parameters.instanceCount, meshGrid->layers);
        } else if (parameters.indirect) {
            const auto& args = *parameters.indirect;
            if (indirectCount) {
                if (parameters.indexed) context.Function<PFN_vkCmdDrawIndexedIndirectCountKHR>("vkCmdDrawIndexedIndirectCountKHR")(commands, argumentBuffer, argumentOffset, indirectCount->buffer, indirectCount->offset, args.count, args.stride);
                else context.Function<PFN_vkCmdDrawIndirectCountKHR>("vkCmdDrawIndirectCountKHR")(commands, argumentBuffer, argumentOffset, indirectCount->buffer, indirectCount->offset, args.count, args.stride);
            } else if (args.count <= 1u || context.multiDrawIndirect) {
                if (parameters.indexed) context.Resolved(&Graphics::DeviceFunctions::cmdDrawIndexedIndirect, "vkCmdDrawIndexedIndirect")(commands, argumentBuffer, argumentOffset, args.count, args.stride);
                else context.Resolved(&Graphics::DeviceFunctions::cmdDrawIndirect, "vkCmdDrawIndirect")(commands, argumentBuffer, argumentOffset, args.count, args.stride);
            } else {
                for (std::uint32_t record = 0; record < args.count; ++record) {
                    const auto offset = argumentOffset + static_cast<VkDeviceSize>(record) * args.stride;
                    if (parameters.indexed) context.Resolved(&Graphics::DeviceFunctions::cmdDrawIndexedIndirect, "vkCmdDrawIndexedIndirect")(commands, argumentBuffer, offset, 1, args.stride);
                    else context.Resolved(&Graphics::DeviceFunctions::cmdDrawIndirect, "vkCmdDrawIndirect")(commands, argumentBuffer, offset, 1, args.stride);
                }
            }
        } else if (parameters.indexed) {
            context.Resolved(&Graphics::DeviceFunctions::cmdDrawIndexed, "vkCmdDrawIndexed")(commands, parameters.indexCount, parameters.instanceCount, 0, static_cast<std::int32_t>(parameters.firstVertex), parameters.firstInstance);
        } else {
            context.Resolved(&Graphics::DeviceFunctions::cmdDraw, "vkCmdDraw")(commands, parameters.indexCount, parameters.instanceCount, parameters.firstVertex, parameters.firstInstance);
        }
        recorder->EndGpuTiming(drawTiming);
    }
    split(8);

    recorder->LeaveRenderPassOpen(passDrawKey, Graphics::Recorder::NoTiming, fenced, access);
    openPassKey = passDrawKey;
    openPassGeneration = recorder->RenderPassGeneration();
    const auto keepSerial = recorder->OpenBatchSerial();
    const auto pipelineHandle = reinterpret_cast<std::uintptr_t>(pipeline.get());
    const bool planKeeps = planned.tape && planned.replay && planned.plan != nullptr;
    if (!planKeeps || planned.plan->keptSerial != keepSerial || planned.plan->keptHandle != pipelineHandle) recorder->Keep(pipeline);
    if (planKeeps) {
        planned.plan->keptSerial = keepSerial;
        planned.plan->keptHandle = pipelineHandle;
    }
    if (dynamicPass) {
        if (!start.continued || keepSerial != passBefore.serial) {
            for (const auto& owner : owners) {
                if (owner != nullptr) recorder->Keep(owner);
            }
        }
    } else if (!framebufferFromPass || keepSerial != passBefore.serial) {
        recorder->Keep(framebuffer);
    }
    if (meshArgumentOwned != nullptr) recorder->Keep(meshArgumentOwned);
    for (std::size_t index = 0; index < stages.size(); ++index) {
        const auto& stage = stages[index];
        for (const auto& owner : stage.owners) recorder->Keep(std::const_pointer_cast<void>(owner));
        if (const auto& tableMap = stageTableMap(index, stage); tableMap != nullptr) recorder->Keep(std::const_pointer_cast<Tables::Mirror>(tableMap));
    }
    if (pageTableHandle != VK_NULL_HANDLE && cachedMirrorTable != nullptr) recorder->Keep(cachedMirrorTable);
    const bool continuedSamePass = memoHit && passOpenBefore && recorder->RenderPassOpen() && recorder->RenderPassGeneration() == passGenBefore && keepSerial == passSerialBefore;
    const bool sameNotedPass = continuedSamePass && lastNotedPassRecorder == recorder->Id() && lastNotedPassGen == passGenBefore && lastNotedPassSerial == keepSerial;
    chainQuiet = Events::ThreadNotes() == chainNotes;
    const bool sparesSetups = !chainQuiet && notesSpareSetups(chainNotes);
    const bool harmlessNotes = sparesSetups && !notesReachSetup(draw, notedRanges);
    noteDrawWritten(context, *recorder, state, stages, depthRecord, targetRecords, sameNotedPass, keepSerial);
    if (frameCapture().ops != 0u) captureOpEnd(context, *recorder, "draw", draw, stages.empty() ? std::uint64_t{0} : Downgrades::ProgramHash(stages.back().program.codeAddress), {parameters.instanceCount, parameters.indexCount, 0u});
    std::vector<bool> storeNow(residents.size(), false);
    for (std::size_t index = 0; index < residents.size(); ++index) {
        auto& resident = residents[index];
        if (!resident->Cached()) recorder->KeepBytes(resident.get(), static_cast<std::size_t>(resident->BudgetBytes()));
        if (resident->Descriptor().tileMode == Graphics::TextureTileMode::kLinear) storeNow[index] = !resident->MarkDrawn(state.colors[index].arraySlice, 1u, state.scissor) || !resident->Cached();
        else resident->MarkSliceDirty(state.colors[index].arraySlice, 1u);
        recorder->Keep(resident);
        if (dumpsRecords()) maybeDumpUpstream(context, *recorder, resident, stages.empty() ? std::uint64_t{0} : Downgrades::ProgramHash(stages.back().program.codeAddress), state.colors[index].mip);
    }
    for (std::size_t index = 0; index < residents.size(); ++index) {
        if (!storeNow[index]) continue;
        const auto addr = residents[index]->Descriptor().baseAddress;
        const auto bytes = static_cast<std::size_t>(residents[index]->GuestBytes());
        if (GuestMemory::GpuMutex().HeldByThisThread()) {
            Graphics::StorageTexture::FlushPending(addr, bytes, nullptr, "linear target");
        } else if (std::unique_lock<GuestMemory::GpuMutexType> gpuTry(GuestMemory::GpuMutex(), std::try_to_lock); gpuTry.owns_lock()) {
            Graphics::StorageTexture::FlushPending(addr, bytes, nullptr, "linear target");
        } else {
            Releases::Queue([addr, bytes] { Graphics::StorageTexture::FlushPending(addr, bytes, nullptr, "linear target"); });
        }
    }
    totals.linearStores += static_cast<std::uint64_t>(std::ranges::count(storeNow, true));
    auto* surfaceTable = Resolve::Surfaces();
    bool retiredAny = false;
    if (continuedSamePass && surfaceTable != nullptr && surfaceTable->Retirements() != recordTargetMemo.surfaceRetirements) {
        for (const auto& record : targetRecords) {
            if (record == nullptr || record->retired) {
                retiredAny = true;
                break;
            }
        }
    }
    if (continuedSamePass && !retiredAny && surfaceTable != nullptr && recordTargetMemo.recorder == recorder->Id() && recordTargetMemo.generation == passGenBefore) {
        recordTargetMemo.surfaceRetirements = surfaceTable->Retirements();
        recordTargetMemo.depthGeneration = Images::Depths().Generation();
        recordTargetMemo.valid = true;
    } else {
        rememberRecordTargets(*recorder, state, views, targetRecords, depthRecord);
    }
    if (passTracked) rememberPass(*recorder, onPass, passSeeded ? std::optional<std::uint64_t>(seededValue) : std::nullopt, passResult, keyShape, key, pipelineHandle, framebufferExtent, framebuffer);
    const bool knownWrites = !passWrites.empty() && !access.anyWrites && access.step != 0u && (chainQuiet || harmlessNotes) && recorder->OpenBatchSerial() == serial && apartFromImages(passWrites);
    if (knownWrites) {
        for (const auto& [begin, end] : passWrites) {
            main.chainRanges.Remove(begin, end - begin);
            std::erase_if(main.chainVertices, [&](const VertexRange& held) { return held.address < end && begin < held.address + held.bytes; });
        }
        ++main.chainRangesEpoch;
    } else if (!passWrites.empty() || !stageStorageImages.empty() || access.anyWrites) {
        drawChainBreaks().fetch_add(1u, std::memory_order_acq_rel);
    }
    const bool closesNoted = harmlessNotes || sparesSetups;
    if (closesNoted) closeNotedSetups();
    if (harmlessNotes) chainQuiet = true;
    openChain(draw, stages, *recorder, {descriptorSets, pipeline, depthRecord, pageTableHandle, pushStages, passDrawKey, timedProgram, sets.split, fenced, forced, access.anyReads, access.anyWrites, knownWrites, closesNoted, sharesDepth && depthSampled});
    return true;
}

inline void DrawRecorder::rememberPass(Graphics::Recorder& recorder, bool onPass, std::optional<std::uint64_t> seeded, RecordPlans::PassCheck result, std::uint64_t keyShape, std::uint64_t key, std::uintptr_t pipelineHandle, std::uint64_t framebufferExtent, const std::shared_ptr<Graphics::Framebuffer>& framebuffer) {
    if (!recordTargetMemo.valid || !recorder.RenderPassOpen()) {
        tapePass.Close();
        if (seeded.has_value()) RecordPlans::NotePassCheck(result);
        return;
    }
    const auto after = tapePassId(recorder);
    if (onPass) {
        tapePass.Follow(after);
    } else if (planned.facts != nullptr) {
        tapePass.Open(after, *planned.facts);
        planned.facts = &tapePass.Facts();
    }
    if (seeded.has_value()) tapePass.Seed(*seeded, result);
    tapePass.RememberKey(keyShape, key);
    if (framebuffer != nullptr) tapePass.RememberFramebuffer(pipelineHandle, framebufferExtent, framebuffer);
}

}

}
