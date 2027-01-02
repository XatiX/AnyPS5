#include "prx/libSceAgcDriver/Unified/src/Resolve/Resolver.hpp"

namespace AgcDriver::Unified::Resolve {

namespace {

bool imagesRouted() {
    return RouteOn();
}

inline void Resolver::Attach(const std::shared_ptr<VulkanDevice>& device) {
    if (device.get() == attachedDevice.load(std::memory_order_acquire)) return;
    drainAllQueues();
    std::scoped_lock lock(mutex, attachmentMutex);
    if (device.get() == attached.get()) return;
    if (attached != nullptr && surfaces != nullptr) {
        publishedSurfaces.store(nullptr, std::memory_order_release);
        targetViews.reset();
        surfaces.reset();
        surfaceDevice.reset();
        std::fprintf(stderr, "[recode-resolve] device replaced: image records dropped, they refill from guest memory\n");
    }
    Plans::Clear();
    pickedTables.Clear();
    attached = device;
    attachedShared.store(device, std::memory_order_release);
    attachedDevice.store(device.get(), std::memory_order_release);
    published.store(nullptr, std::memory_order_release);
    publishedTable.store(nullptr, std::memory_order_release);
    mirror.reset();
    rectangles.Clear();
    barycentrics.Clear();
    attachments.fetch_add(1, std::memory_order_release);
    heap.reset();
    GpuImages::Install(nullptr);
    Images::LogChangedSurfaces(false);
    Images::LogReadyImages(false);
    gpuImages.reset();
    table.reset();
    memo.reset();
    hasRefill.store(false, std::memory_order_release);
    refill.reset();
    buildTargets.store(nullptr, std::memory_order_release);
    if (device == nullptr) {
        context.reset();
        return;
    }
    context = std::make_shared<Graphics::Context>(device->graphicsContext());
    target = HeapTarget(device->Target());
    computeWave32 = HeapTarget(device->ComputeTarget(32u));
    computeWave64 = HeapTarget(device->ComputeTarget(64u));
    fixedSlots = device->GraphicsPipelineLibraries();
    allTargets.push_back(std::make_unique<const BuildTargets>(BuildTargets{context, context.get(), target, computeWave32, computeWave64, &templates, fixedSlots}));
    buildTargets.store(allTargets.back().get(), std::memory_order_release);
    try {
        if (!Heap::VulkanHeapDevice::Supported(*context)) {
            std::fprintf(stderr, "[recode-resolve] descriptor heap unsupported: indexing %d, runtime arrays %d, partially bound %d, sampled update after bind %d\n", context->descriptorIndexing, context->runtimeDescriptorArray, context->partiallyBound, context->sampledImageUpdateAfterBind);
            return;
        }
        if (GpuImages::Current().enabled) {
            try {
                gpuImages = std::make_unique<GpuImages::DeviceTable>(*context);
            } catch (const std::exception& error) {
                std::fprintf(stderr, "[recode-gpu-images] device image table unavailable: %s\n", error.what());
            }
        }
        heap = std::make_unique<Heap::VulkanHeapDevice>(*context, gpuImages != nullptr ? gpuImages->HeaderBuffer() : 0u, gpuImages != nullptr ? gpuImages->HeaderBytes() : 0u);
        GpuImages::Install(gpuImages.get());
        ReadLists::AllowImageSizes(!context->shaderImageMinLod);
        Images::LogChangedSurfaces(gpuImages != nullptr);
        Images::LogReadyImages(gpuImages != nullptr);
        table = std::make_unique<Heap::SlotTable>(*heap, heap->SampledSlotCount(), heap->SamplerSlotCount(), heap->StorageSlotCount(), heap->WideSlotCount());
        memo = std::make_unique<Heap::Memo>(Events::Shared(), Events::Images());
        refill = std::make_unique<Heap::Refill>(*table, *memo, [this](const Heap::SlotRequest& request) { return image(request); }, [this](const Heap::SlotRequest& request) { return sampler(request); });
        refill->SetDeferTest([this](const Heap::SlotRequest& request) { return storageWrittenRead(request); });
        mirror = std::make_unique<Tables::TableMirror>(*refill, Events::Shared(), Events::Images());
        if (imagesRouted() && surfaces == nullptr) {
            surfaceDevice = std::make_unique<Images::VulkanSurfaceDevice>(*context);
            surfaces = std::make_unique<Images::SurfaceTable>(*surfaceDevice, Events::Shared(), Events::GpuWrites(), surfaceBudget(*context));
            targetViews = std::make_unique<Images::TargetViews>(*context);
            publishedSurfaces.store(surfaces.get(), std::memory_order_release);
        }
        mirror->SetDeferredStable(surfaces != nullptr);
        hasRefill.store(true, std::memory_order_release);
        published.store(heap.get(), std::memory_order_release);
        publishedTable.store(table.get(), std::memory_order_release);
        std::fprintf(stderr, "[recode-resolve] descriptor heap: %u plain and %u other sampled, %u storage, %u sampler slots\n", heap->WideSlotCount(), heap->SampledSlotCount(), heap->StorageSlotCount(), heap->SamplerSlotCount());
    } catch (const std::exception& error) {
        std::fprintf(stderr, "[recode-resolve] descriptor heap unavailable: %s\n", error.what());
        hasRefill.store(false, std::memory_order_release);
        mirror.reset();
        heap.reset();
        table.reset();
        memo.reset();
        refill.reset();
    }
}

inline DrawOffsets Resolver::frontOffsets(const ProgramSet& programs) {
    if (programs.stages.empty() || programs.stages.front().result == nullptr || programs.decode.programs.empty()) return {};
    const auto& front = programs.decode.programs.front();
    return OffsetsOf(*programs.stages.front().result, front.userData, front.firstUserSgpr, front.userDataBase, front.hiddenUserWords);
}

inline std::optional<Graphics::DepthExpandPass> Resolver::depthExpandOf(const QueueState& state) {
    try {
        return Graphics::DecodeDepthExpandPass(state);
    } catch (const std::runtime_error&) {
        return std::nullopt;
    }
}

inline Loop::ItemPtr Resolver::loopItem(const Operation& operation, std::shared_ptr<const ResolvedDraw> resolved, const ResolveInput& state, bool holdSubmission) {
    Loop::Ensure(operation.queue);
    auto made = Loop::NewItem();
    auto& item = *made;
    item.operation = operation;
    item.resolved = std::move(resolved);
    if (holdSubmission && (IsDraw(operation.kind) || IsDispatch(operation.kind) || operation.kind == OpKind::RenderingWait)) item.submission = state.Held();
    if (!state.Guards().empty()) item.guards = state.Guards();
    item.sampleDumpBlocks = state.Live().sampleDumpBlocks;
    const auto* submission = state.CurrentSubmission();
    if (submission == nullptr || operation.packetOffset >= submission->commands.size()) return made;
    const auto header = submission->commands[operation.packetOffset];
    const auto count = std::min<std::size_t>(Pm4::PacketWords(header), submission->commands.size() - operation.packetOffset);
    const auto packet = std::span(submission->commands).subspan(operation.packetOffset, count);
    try {
        if (IsDraw(operation.kind)) {
            if (const auto* predecoded = state.DecodedDraw(); predecoded != nullptr) item.parameters = *predecoded;
            else item.parameters = Pm4::ResolveDraw(packet, state.Live());
            if (item.resolved != nullptr) item.offsetRefusal = ApplyDrawOffsets(*item.resolved, *item.parameters);
        } else if (IsDispatch(operation.kind)) {
            if (packet.size() >= 5u) {
                item.groups = {packet[1], packet[2], packet[3]};
                if ((packet[4] & 0x20u) != 0u) {
                    for (std::uint32_t axis = 0; axis < 3u; ++axis) item.groups[axis] = DriverDetail::ThreadDimensionGroups(item.groups[axis], std::max(DriverDetail::readRegister(state.Live().shader, 0x207 + axis) & 0xffffu, 1u));
                }
            }
        } else if (operation.kind != OpKind::Marker && operation.kind != OpKind::Wait && operation.kind != OpKind::RenderingWait && operation.kind != OpKind::Flip && operation.kind != OpKind::SampleDump && !(operation.kind == OpKind::LabelStore && operation.rowLabel)) {
            item.words.assign(packet.begin(), packet.end());
            if (operation.opcode == 0x83u) {
                if (const auto dump = Pm4::ResolveStore(packet, state.Live(), std::numeric_limits<std::size_t>::max())) {
                    const auto bytes = dump->Bytes();
                    item.payload.assign(bytes.begin(), bytes.end());
                }
            }
        }
    } catch (const std::exception&) {
    }
    return made;
}

inline void Resolver::applyTableUpdate(const Operation& operation, const ResolveInput& state) {
    const auto& facts = operation.dispatch;
    const auto* submission = state.CurrentSubmission();
    if (submission == nullptr || submission->shaders == nullptr) return;
    const auto& shader = state.Live().shader;
    const auto written = [&](std::uint32_t offset) {
        const auto found = shader.find(offset);
        return found == shader.end() ? 0u : static_cast<std::uint32_t>(found->second);
    };
    const auto address = (static_cast<std::uint64_t>(written(0x20c)) << 8u) | (static_cast<std::uint64_t>(written(0x20d) & 0xffu) << 40u);
    const auto entryBytes = TableUpdates::ScatterEntryBytes(*submission->shaders, address);
    if (entryBytes == 0u) return;
    const TableUpdates::Point at{operation.queue, operation.submission, operation.packetOffset};
    const bool plain = !facts.indirect && facts.groupsY == 1u && facts.groupsZ == 1u && ((written(0x213) >> 1u) & 0x1fu) == 12u && (written(0x207) & 0xffffu) == TableUpdates::Scatter::ThreadsPerGroup && written(0x204) == 0u;
    std::array<std::uint32_t, 12> userData{};
    for (std::uint32_t index = 0; index < userData.size(); ++index) userData[index] = written(0x240u + index);
    const auto scatter = plain ? TableUpdates::DecodeScatter(userData, facts.groupsX, entryBytes) : std::nullopt;
    if (scatter) TableUpdates::Apply(*scatter, at);
    else TableUpdates::Drop(0, ~std::uint64_t{0}, address);
    TableUpdates::NoteApplied(at);
}

}

}
