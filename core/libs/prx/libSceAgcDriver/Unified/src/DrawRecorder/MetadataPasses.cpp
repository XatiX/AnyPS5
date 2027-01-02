#include "prx/libSceAgcDriver/Unified/src/DrawRecorder/Recorder.hpp"

namespace AgcDriver::Unified::Record {

namespace {

inline VkRenderPass DrawRecorder::resolveRenderPass(const Context& context, VkFormat format, std::uint32_t samples) {
    const auto key = std::make_pair(format, samples);
    if (const auto found = resolvePasses.find(key); found != resolvePasses.end()) return found->second;
    const VkSampleCountFlagBits sampleBits = samples == 2u ? VK_SAMPLE_COUNT_2_BIT : samples == 4u ? VK_SAMPLE_COUNT_4_BIT : samples == 8u ? VK_SAMPLE_COUNT_8_BIT : VK_SAMPLE_COUNT_1_BIT;
    std::array<VkAttachmentDescription, 2> attachments{};
    attachments[0].format = format;
    attachments[0].samples = sampleBits;
    attachments[0].loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
    attachments[0].storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    attachments[0].stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
    attachments[0].stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
    attachments[0].initialLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    attachments[0].finalLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    attachments[1].format = format;
    attachments[1].samples = VK_SAMPLE_COUNT_1_BIT;
    attachments[1].loadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
    attachments[1].storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    attachments[1].stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
    attachments[1].stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
    attachments[1].initialLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    attachments[1].finalLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    const VkAttachmentReference colorRef{0, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL};
    const VkAttachmentReference resolveRef{1, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL};
    VkSubpassDescription subpass{};
    subpass.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
    subpass.colorAttachmentCount = 1;
    subpass.pColorAttachments = &colorRef;
    subpass.pResolveAttachments = &resolveRef;
    VkRenderPassCreateInfo info{VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO};
    info.attachmentCount = static_cast<std::uint32_t>(attachments.size());
    info.pAttachments = attachments.data();
    info.subpassCount = 1;
    info.pSubpasses = &subpass;
    VkRenderPass made = VK_NULL_HANDLE;
    Graphics::Check(context.Function<PFN_vkCreateRenderPass>("vkCreateRenderPass")(context.device, &info, nullptr, &made), "vkCreateRenderPass recode MSAA resolve");
    resolvePasses.emplace(key, made);
    return made;
}

inline bool DrawRecorder::RecordColorMetadataPass(const Context& context, const Graphics::ColorMetadataPass& pass, std::string& reason) {
    std::lock_guard lock(mutex);
    if (context.recorder == nullptr) {
        reason = "no recorder";
        return false;
    }
    if (!attach(context, reason)) return false;
    if (pass.mode != Graphics::ColorMetadataPass::Mode::EliminateFastClear && pass.mode != Graphics::ColorMetadataPass::Mode::DccDecompress && pass.mode != Graphics::ColorMetadataPass::Mode::FmaskDecompress && pass.mode != Graphics::ColorMetadataPass::Mode::Resolve) {
        reason = "unsupported color metadata pass mode";
        return false;
    }
    drainSurfaces(context, *context.recorder);
    if (metadataClears == nullptr) metadataClears = std::make_unique<Images::MetadataClears>(context);
    auto* table = Resolve::Surfaces();
    if (pass.mode == Graphics::ColorMetadataPass::Mode::Resolve) {
        if (!pass.source.has_value() || pass.targets.empty()) {
            reason = "incomplete color resolve pass";
            return false;
        }
        if (table == nullptr) {
            reason = "no surface table";
            return false;
        }
        const auto& source = *pass.source;
        const auto& destination = pass.targets.front();
        if (!supportedTargetSamples(source) || destination.samples != 1u) {
            reason = "multisampled color resolve";
            return false;
        }
        if (metadataClears != nullptr) {
            metadataClears->NoteTarget(source);
            metadataClears->NoteTarget(destination);
        }
        const auto srcResource = targetSurfaceResource(source);
        const auto srcKey = Images::KeyOf(srcResource, reason);
        if (!srcKey.has_value()) return false;
        std::shared_ptr<Images::Surface> srcRecord;
        std::uint32_t containingLayer = 0;
        Absorbed absorbed;
        bool replaced = false;
        askOrigin = "resolve-source";
        srcRecord = ownedRecord(context, *table, srcKey->surface, &containingLayer, &absorbed, &replaced);
        if (srcRecord == nullptr && reason.empty()) {
            auto adopted = table->CreateResource(srcKey->surface, srcResource, reason, false);
            if (adopted != nullptr) {
                startCleared(context, *context.recorder, *table, *adopted, false);
                srcRecord = table->Seed(adopted);
                absorbLayers(context, *table, srcRecord, absorbed);
            }
        }
        if (srcRecord == nullptr) return false;
        applyMetadataClear(context, srcRecord, 0u, Images::MetadataAccess::Target);
        flushPendingSurfaceClear(context, srcRecord);
        auto* srcVulkan = dynamic_cast<Images::VulkanSurface*>(srcRecord->device.get());
        if (srcVulkan == nullptr) {
            reason = "resolve source without a Vulkan image";
            return false;
        }
        VkImageView destView = VK_NULL_HANDLE;
        auto destRecord = targetRecord(context, destination, destView);
        if (destRecord == nullptr) {
            reason = lastTargetRefusal.empty() ? "resolve destination without a record" : lastTargetRefusal;
            return false;
        }
        flushPendingSurfaceClear(context, destRecord);
        auto* destVulkan = dynamic_cast<Images::VulkanSurface*>(destRecord->device.get());
        if (destVulkan == nullptr) {
            reason = "resolve destination without a Vulkan image";
            return false;
        }
        const std::uint32_t srcSlice = containingLayer + srcResource.baseArray + source.arraySlice;
        const VkExtent3D extent{std::min(source.extent.width, destination.extent.width), std::min(source.extent.height, destination.extent.height), 1u};
        if (extent.width != 0u && extent.height != 0u) {
            const auto commands = context.recorder->Commands();
            if (srcVulkan->Format() == destVulkan->Format()) {
                const VkImageLayout srcTransferLayout = srcVulkan->OptimalLayout() ? VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL : VK_IMAGE_LAYOUT_GENERAL;
                const VkImageLayout dstTransferLayout = destVulkan->OptimalLayout() ? VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL : VK_IMAGE_LAYOUT_GENERAL;
                srcVulkan->EnsureLayout(commands, srcTransferLayout);
                destVulkan->EnsureLayout(commands, dstTransferLayout);
                Graphics::RecordMemoryBarrier(context, commands, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT);
                if (srcVulkan->Samples() > 1u) {
                    VkImageResolve region{};
                    region.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, source.mip, srcSlice, 1u};
                    region.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, destination.mip, destination.arraySlice, 1u};
                    region.extent = extent;
                    context.Function<PFN_vkCmdResolveImage>("vkCmdResolveImage")(commands, srcVulkan->Image(), srcTransferLayout, destVulkan->Image(), dstTransferLayout, 1u, &region);
                } else {
                    VkImageCopy region{};
                    region.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, source.mip, srcSlice, 1u};
                    region.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, destination.mip, destination.arraySlice, 1u};
                    region.extent = extent;
                    context.Function<PFN_vkCmdCopyImage>("vkCmdCopyImage")(commands, srcVulkan->Image(), srcTransferLayout, destVulkan->Image(), dstTransferLayout, 1u, &region);
                }
                srcVulkan->EnsureLayout(commands, srcVulkan->DefaultLayout());
                destVulkan->EnsureLayout(commands, destVulkan->DefaultLayout());
                Graphics::RecordMemoryBarrier(context, commands, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_TRANSFER_READ_BIT);
            } else if (srcVulkan->Samples() > 1u) {
                const VkFormat resolveFormat = (destVulkan->AllowsFormat(source.format) && srcVulkan->AllowsFormat(source.format)) ? source.format : destVulkan->Format();
                if (!srcVulkan->AllowsFormat(resolveFormat) || !destVulkan->AllowsFormat(resolveFormat)) {
                    reason = "resolve format mismatch";
                    return false;
                }
                const VkImageView srcView = srcVulkan->AttachmentView(resolveFormat, source.mip, srcSlice, 1u, reason);
                const VkImageView dstView = destVulkan->AttachmentView(resolveFormat, destination.mip, destination.arraySlice, 1u, reason);
                if (srcView == VK_NULL_HANDLE || dstView == VK_NULL_HANDLE) return false;
                const VkRenderPass renderPass = resolveRenderPass(context, resolveFormat, srcVulkan->Samples());
                const std::array<VkImageView, 2> attachViews{srcView, dstView};
                auto framebuffer = std::make_shared<Graphics::Framebuffer>(context, renderPass, attachViews, VkExtent2D{extent.width, extent.height});
                srcVulkan->EnsureLayout(commands, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
                destVulkan->EnsureLayout(commands, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
                Graphics::RecordMemoryBarrier(context, commands, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT);
                VkRenderPassBeginInfo begin{VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO};
                begin.renderPass = renderPass;
                begin.framebuffer = framebuffer->Handle();
                begin.renderArea = {{0, 0}, {extent.width, extent.height}};
                context.Resolved(&Graphics::DeviceFunctions::cmdBeginRenderPass, "vkCmdBeginRenderPass")(commands, &begin, VK_SUBPASS_CONTENTS_INLINE);
                context.Resolved(&Graphics::DeviceFunctions::cmdEndRenderPass, "vkCmdEndRenderPass")(commands);
                srcVulkan->EnsureLayout(commands, srcVulkan->DefaultLayout());
                destVulkan->EnsureLayout(commands, destVulkan->DefaultLayout());
                Graphics::RecordMemoryBarrier(context, commands, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT, VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_TRANSFER_READ_BIT);
                context.recorder->Keep(std::move(framebuffer));
            } else {
                const VkImageLayout srcTransferLayout = srcVulkan->OptimalLayout() ? VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL : VK_IMAGE_LAYOUT_GENERAL;
                const VkImageLayout dstTransferLayout = destVulkan->OptimalLayout() ? VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL : VK_IMAGE_LAYOUT_GENERAL;
                srcVulkan->EnsureLayout(commands, srcTransferLayout);
                destVulkan->EnsureLayout(commands, dstTransferLayout);
                Graphics::RecordMemoryBarrier(context, commands, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT);
                VkImageBlit region{};
                region.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, source.mip, srcSlice, 1u};
                region.srcOffsets[1] = {static_cast<std::int32_t>(extent.width), static_cast<std::int32_t>(extent.height), 1};
                region.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, destination.mip, destination.arraySlice, 1u};
                region.dstOffsets[1] = {static_cast<std::int32_t>(extent.width), static_cast<std::int32_t>(extent.height), 1};
                context.Function<PFN_vkCmdBlitImage>("vkCmdBlitImage")(commands, srcVulkan->Image(), srcTransferLayout, destVulkan->Image(), dstTransferLayout, 1u, &region, VK_FILTER_NEAREST);
                srcVulkan->EnsureLayout(commands, srcVulkan->DefaultLayout());
                destVulkan->EnsureLayout(commands, destVulkan->DefaultLayout());
                Graphics::RecordMemoryBarrier(context, commands, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_TRANSFER_READ_BIT);
            }
            destVulkan->SetInitialized();
        }
        markRecordWritten(*context.recorder, *table, *destRecord);
        destRecord->contentClock = Images::MetadataClears::Clock();
        context.recorder->Keep(srcRecord->device);
        context.recorder->Keep(srcRecord);
        context.recorder->Keep(destRecord->device);
        context.recorder->Keep(destRecord);
        landWrites();
        scheduleLandings(context);
        return true;
    }
    for (const auto& color : pass.targets) {
        if (!supportedTargetSamples(color)) {
            reason = "multisampled color metadata pass";
            return false;
        }
        if (metadataClears != nullptr) metadataClears->NoteTarget(color);
        if (table == nullptr) continue;
        const auto resource = targetSurfaceResource(color);
        std::string why;
        const auto key = Images::KeyOf(resource, why);
        if (!key.has_value()) continue;
        const auto found = table->FindFromResource(key->surface, resource, why);
        if (found.has_value() && found->surface != nullptr) applyMetadataClear(context, found->surface, 0u, Images::MetadataAccess::Target);
    }
    landWrites();
    scheduleLandings(context);
    return true;
}

inline bool DrawRecorder::RecordDepthExpandPass(const Context& context, const Graphics::DepthExpandPass& pass, std::string& reason) {
    std::lock_guard lock(mutex);
    if (context.recorder == nullptr) {
        reason = "no recorder";
        return false;
    }
    if (!attach(context, reason)) return false;
    if (pass.source.firstSlice != 0u || pass.source.lastSlice != 0u || pass.source.address == 0u ||
        (pass.destination == 0u && pass.stencilDestination == 0u)) {
        reason = "depth expand requires one unlayered source and a destination";
        return false;
    }
    auto& recorder = *context.recorder;
    drainSurfaces(context, recorder);
    const auto source = Images::Depths().Find(context, pass.source, reason, true);
    if (source == nullptr) return false;
    const auto& key = source->Key();
    const auto overlap = [](std::uint64_t left, std::uint64_t leftBytes, std::uint64_t right, std::uint64_t rightBytes) {
        return left < right + rightBytes && right < left + leftBytes;
    };
    const auto* table = Resolve::Surfaces();
    const auto conflict = [&](std::uint64_t begin, std::uint64_t size) {
        if (begin == 0u || size == 0u) return false;
        const std::array ranges{std::pair{begin, size}};
        return table == nullptr || table->Holds(begin, size) || pendingGhostsOverlap(ranges);
    };
    if ((key.stencilAddress && overlap(key.address, source->PlaneBytes(), key.stencilAddress, source->StencilBytes())) ||
        (key.htileAddress && (overlap(key.htileAddress, source->HtileBytes(), key.address, source->PlaneBytes()) ||
                              (key.stencilAddress && overlap(key.htileAddress, source->HtileBytes(), key.stencilAddress, source->StencilBytes()))))) {
        reason = "overlapping source depth, stencil or metadata";
        return false;
    }
    if (!source->CanExpand() || source->Swizzle() != pass.source.depthSwizzle || source->PipeBankXor() != pass.source.pipeBankXor ||
        conflict(key.address, source->PlaneBytes()) || conflict(key.stencilAddress, source->StencilBytes()) ||
        conflict(key.htileAddress, source->HtileBytes())) {
        reason = "unresolved depth source or overlapping colour owner";
        return false;
    }
    struct Plane {
        std::uint64_t from;
        std::uint64_t to;
        std::uint64_t bytes;
        DeviceSpan read{};
        DeviceSpan write{};
    };
    std::vector<Plane> planes;
    if (pass.destination != 0u) planes.push_back({key.address, pass.destination, source->PlaneBytes()});
    if (pass.stencilDestination != 0u) planes.push_back({key.stencilAddress, pass.stencilDestination, source->StencilBytes()});
    for (std::size_t index = 0; index < planes.size(); ++index) {
        auto& plane = planes[index];
        if (plane.from == 0u || plane.bytes == 0u || conflict(plane.to, plane.bytes) ||
            Images::Depths().Overlaps(plane.to, plane.bytes, true) ||
            (index != 0u && overlap(plane.to, plane.bytes, planes[0].to, planes[0].bytes))) {
            reason = "missing, oversized or overlapping depth expand plane";
            return false;
        }
        const auto resident = [&](std::uint64_t address, DeviceSpan& span) {
            RouteMemory::OwnedSpan owned;
            if (!RouteMemory::ServeOwned(context, address, plane.bytes, &owned)) return false;
            const auto mapped = ResidencyService::Get().MirrorSpan(address, plane.bytes);
            if (!mapped || !mapped->handle || mapped->handle != owned.handle || mapped->bytes < plane.bytes) return false;
            span = *mapped;
            return true;
        };
        const auto& pages = MemoryCore::Get().Pages();
        if (!resident(plane.from, plane.read) || !resident(plane.to, plane.write) ||
            !RouteMemory::Installed() || !RouteMemory::ResidentDrawInputs() ||
            !pages.OwnedBy(plane.to, plane.bytes) || pages.HasReserved(plane.to, plane.bytes) ||
            pages.HasBusyIn(plane.to, plane.bytes) || pages.UnchangedOpenIn(plane.to, plane.bytes) ||
            Mirror::PatientView(plane.to, static_cast<std::size_t>(plane.bytes)) == nullptr) {
            reason = "depth expand needs resident mirror planes and a viewed destination";
            return false;
        }
    }
    if (recorder.HasQueuedKeyStores()) recorder.FlushKeyStores();
    if (recorder.HasQueuedStores()) recorder.FlushStores();
    if (!source->Initialized() && key.htileAddress != 0u &&
        Images::ReadHtile(key.htileAddress, source->HtileBytes(), pass.source.htileDepthOnly,
                          (source->Aspects() & VK_IMAGE_ASPECT_STENCIL_BIT) != 0u, pass.source.clearDepth) != Images::HtileState::Written) {
        reason = "depth expand requires written source metadata";
        return false;
    }
    if (surfaceDetiler == nullptr) surfaceDetiler = std::make_unique<Images::SurfaceDetiler>(context);
    if (!source->Initialized()) startPlaneContent(*source);
    if (!Images::SeedForExpand(*source, [&](VkImageAspectFlags mask) {
            const bool fresh = !source->Initialized();
            if (!surfaceDetiler->SeedDepth(recorder, source, reason, mask)) {
                totals.depthSeedRefusals++;
                return false;
            }
            if (fresh) totals.depthSeeds++;
            else totals.depthReseeds++;
            return true;
        })) {
        if (reason.empty()) reason = "cannot prepare the source depth plane";
        return false;
    }
    noteDepthInAttachmentLayout(source);
    source->MarkDrawn();
    writeBackDepthRecords(context, {source}, key.address, source->PlaneBytes());
    if (source->Drawn() || !source->CanExpand() || source->HasPendingUpdates()) {
        reason = "depth write-back failed or a pending update superseded it";
        return false;
    }
    const auto commands = recorder.Commands();
    const auto copy = context.Function<PFN_vkCmdCopyBuffer>("vkCmdCopyBuffer");
    std::vector<DirtyRange> destinations;
    for (const auto& plane : planes) destinations.push_back({plane.to, plane.bytes});
    if (!MemoryCore::Get().TryNotePlaneWrites(destinations, recorder.OpenBatchSerial())) {
        reason = "depth expand requires ownership of every destination page";
        return false;
    }
    for (const auto& plane : planes) {
        const std::array written{std::pair{plane.to, plane.to + plane.bytes}};
        RouteMemory::NoteGpuWrites(written);
    }
    std::vector<std::pair<std::uint64_t, std::uint64_t>> touched;
    for (const auto& plane : planes) {
        touched.emplace_back(plane.from, plane.from + plane.bytes);
        touched.emplace_back(plane.to, plane.to + plane.bytes);
    }
    if (RouteMemory::UploadsPendingBeside(touched)) {
        std::vector<std::shared_ptr<void>> kept;
        static_cast<void>(RouteMemory::RecordPendingUploads(commands, kept));
        for (auto& object : kept) recorder.Keep(std::move(object));
    }
    for (const auto& plane : planes) {
        const std::array written{std::pair{plane.to, plane.to + plane.bytes}};
        Graphics::RecordMemoryBarrier(context, commands, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_MEMORY_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT);
        const auto from = reinterpret_cast<VkBuffer>(static_cast<std::uintptr_t>(plane.read.handle));
        const auto to = reinterpret_cast<VkBuffer>(static_cast<std::uintptr_t>(plane.write.handle));
        const VkBufferCopy region{plane.read.offset, plane.write.offset, plane.bytes};
        copy(commands, from, to, 1, &region);
        Graphics::RecordMemoryBarrier(context, commands, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT);
        Events::NoteRanges(written, 0, "depth expands");
    }
    if (seen.insert("depth expand pass").second) std::fprintf(stderr, "[recode-depth] first DB expand: record 0x%llx %ux%u format %d to 0x%llx, stencil to 0x%llx\n", static_cast<unsigned long long>(source->Key().address), source->Key().width, source->Key().height, static_cast<int>(source->Key().format), static_cast<unsigned long long>(pass.destination), static_cast<unsigned long long>(pass.stencilDestination));
    landWrites();
    scheduleLandings(context);
    return true;
}

}

}
