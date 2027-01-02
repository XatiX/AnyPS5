#include "prx/libSceAgcDriver/Unified/src/MetadataClears/Shared.hpp"

namespace AgcDriver::Unified::Images {

namespace {

constexpr std::uint32_t GroupSize = 64;
constexpr std::uint32_t MaxGroups = 65535;
constexpr std::uint32_t SetsPerPool = 64;
constexpr std::uint32_t ResultSlots = 512;

void groups(std::uint64_t invocations, std::uint32_t& x, std::uint32_t& y) {
    const auto total = std::max<std::uint64_t>((invocations + GroupSize - 1u) / GroupSize, 1u);
    x = static_cast<std::uint32_t>(std::min<std::uint64_t>(total, MaxGroups));
    y = static_cast<std::uint32_t>((total + x - 1u) / x);
}

bool pack(std::span<const std::byte> bytes, std::uint32_t (&pattern)[4]) {
    if (bytes.size() > 16u) return false;
    std::memset(pattern, 0, sizeof(pattern));
    std::memcpy(pattern, bytes.data(), bytes.size());
    return true;
}

}

MetadataClears::OptimalPass& MetadataClears::optimalPassFor(VkFormat attachFormat, std::uint32_t kindIndex, std::uint32_t samples) {
    auto& pass = optimalPasses[{attachFormat, samples}];
    if (pass.renderPass != VK_NULL_HANDLE) return pass;
    VkAttachmentDescription attachment{};
    attachment.format = attachFormat;
    attachment.samples = samples == 2u ? VK_SAMPLE_COUNT_2_BIT : samples == 4u ? VK_SAMPLE_COUNT_4_BIT : samples == 8u ? VK_SAMPLE_COUNT_8_BIT : VK_SAMPLE_COUNT_1_BIT;
    attachment.loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
    attachment.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    attachment.stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
    attachment.stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
    attachment.initialLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    attachment.finalLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    const VkAttachmentReference reference{0, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL};
    VkSubpassDescription subpass{};
    subpass.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
    subpass.colorAttachmentCount = 1;
    subpass.pColorAttachments = &reference;
    const VkPipelineStageFlags externalStages = shaderConsumers(context);
    const VkSubpassDependency dependencies[2] = {
        {VK_SUBPASS_EXTERNAL, 0, externalStages, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_VERTEX_SHADER_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT, VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_SHADER_READ_BIT, 0},
        {0, VK_SUBPASS_EXTERNAL, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, externalStages, VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT, VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT, 0},
    };
    VkRenderPassCreateInfo renderPassInfo{VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO};
    renderPassInfo.attachmentCount = 1;
    renderPassInfo.pAttachments = &attachment;
    renderPassInfo.subpassCount = 1;
    renderPassInfo.pSubpasses = &subpass;
    renderPassInfo.dependencyCount = 2;
    renderPassInfo.pDependencies = dependencies;
    Graphics::Check(context.Function<PFN_vkCreateRenderPass>("vkCreateRenderPass")(context.device, &renderPassInfo, nullptr, &pass.renderPass), "vkCreateRenderPass recode optimal metadata clear");
    pass.dcc = createOptimalGraphicsPipeline(pass.renderPass, dccOptClearLayout, dccOptVert, dccOptFrags[kindIndex], samples);
    pass.cmask = createOptimalGraphicsPipeline(pass.renderPass, cmaskOptClearLayout, cmaskOptVert, cmaskOptFrags[kindIndex], samples);
    return pass;
}

VkDescriptorSet MetadataClears::allocateOptimalSet(Graphics::Recorder& recorder, VkDescriptorSetLayout layout, std::string& reason) {
    const auto serial = recorder.OpenBatchSerial();
    if (optPool == VK_NULL_HANDLE || optPoolBatch != serial) {
        auto holder = std::make_shared<PoolCache::Holder>();
        holder->cache = optPoolCache;
        holder->pool = optPoolCache->Take();
        if (holder->pool == VK_NULL_HANDLE) {
            const VkDescriptorPoolSize size{VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, SetsPerPool * 2u};
            VkDescriptorPoolCreateInfo poolInfo{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
            poolInfo.maxSets = SetsPerPool;
            poolInfo.poolSizeCount = 1;
            poolInfo.pPoolSizes = &size;
            Graphics::Check(context.Function<PFN_vkCreateDescriptorPool>("vkCreateDescriptorPool")(context.device, &poolInfo, nullptr, &holder->pool), "vkCreateDescriptorPool recode optimal metadata clear");
        }
        optPool = holder->pool;
        optPoolBatch = serial;
        recorder.Keep(std::static_pointer_cast<void>(holder));
        recorder.OnDiscard([kept = std::weak_ptr<PoolCache::Holder>(holder)] {
            if (const auto lost = kept.lock()) lost->discarded = true;
        });
    }
    VkDescriptorSetAllocateInfo allocate{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
    allocate.descriptorPool = optPool;
    allocate.descriptorSetCount = 1;
    allocate.pSetLayouts = &layout;
    VkDescriptorSet set = VK_NULL_HANDLE;
    if (context.Function<PFN_vkAllocateDescriptorSets>("vkAllocateDescriptorSets")(context.device, &allocate, &set) != VK_SUCCESS) {
        optPool = VK_NULL_HANDLE;
        reason = "optimal metadata clear descriptor pool full";
        return VK_NULL_HANDLE;
    }
    return set;
}

bool MetadataClears::applyCmaskOptimal(Graphics::Recorder& recorder, const Target& target, VulkanSurface& surface, std::string& reason) {
    const auto& resource = surface.Resource();
    const auto elementBytes = Graphics::BytesPerElement(resource.format);
    if (elementBytes == 0u || elementBytes > 16u || target.cmaskBytes == 0u) {
        reason = "optimal CMASK clear of this element size";
        return false;
    }
    const VkFormat attachFormat = linearAttachFormat(surface.Format());
    std::array<std::byte, 16> texel{};
    std::memcpy(texel.data(), target.clearWords.data(), std::min<std::size_t>(sizeof(target.clearWords), elementBytes));
    CmaskOptPush push{};
    std::uint32_t kindIndex = 0u;
    if (!unpackAttachmentColor(attachFormat, std::span(texel.data(), elementBytes), push.clearBits, kindIndex)) {
        reason = "optimal CMASK clear of this format";
        return false;
    }
    RouteMemory::OwnedSpan span;
    if (!RouteMemory::ServeOwned(context, target.cmask, target.cmaskBytes, &span) || span.handle == 0u || target.cmask < span.origin) {
        reason = notResident("CMASK", target.cmask, target.cmaskBytes);
        return false;
    }
    if (dccOptSetLayout == VK_NULL_HANDLE) createOptimalShared();
    auto& pass = optimalPassFor(attachFormat, kindIndex, surface.Samples());
    const auto set = allocateOptimalSet(recorder, cmaskOptSetLayout, reason);
    if (set == VK_NULL_HANDLE) return false;
    const auto alignment = std::max<VkDeviceSize>(context.limits.minStorageBufferOffsetAlignment, 4);
    const auto buffer = reinterpret_cast<VkBuffer>(static_cast<std::uintptr_t>(span.handle));
    const auto offset = target.cmask - span.origin;
    const auto descriptorOffset = offset - offset % alignment;
    const auto base = offset - descriptorOffset;
    const VkDescriptorBufferInfo cmaskInfo{buffer, descriptorOffset, (base + target.cmaskBytes + 3u) & ~std::uint64_t{3u}};
    VkWriteDescriptorSet write{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
    write.dstSet = set;
    write.dstBinding = 0;
    write.descriptorCount = 1;
    write.descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
    write.pBufferInfo = &cmaskInfo;
    context.Resolved(&Graphics::DeviceFunctions::updateDescriptorSets, "vkUpdateDescriptorSets")(context.device, 1, &write, 0, nullptr);
    const VkExtent2D extent{std::max(resource.width, 1u), std::max(resource.height, 1u)};
    auto framebuffer = std::static_pointer_cast<Graphics::Framebuffer>(surface.MetadataFramebuffer(pass.renderPass, attachFormat, 0u));
    if (framebuffer == nullptr) {
        const VkImageView view = surface.AttachmentView(attachFormat, 0u, 0u, 1u, reason);
        if (view == VK_NULL_HANDLE) return false;
        const std::array<VkImageView, 1> views{view};
        framebuffer = std::make_shared<Graphics::Framebuffer>(context, pass.renderPass, views, extent);
        surface.SetMetadataFramebuffer(pass.renderPass, attachFormat, 0u, framebuffer);
    }
    const auto commands = recorder.Commands();
    surface.EnsureLayout(commands, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
    push.base = static_cast<std::uint32_t>(base);
    push.width = extent.width;
    push.height = extent.height;
    push.blocksPerRow = (extent.width + 1023u) / 1024u;
    push.slice = 0u;
    recorder.RecordUncounted([&](Graphics::CommandState& recording) {
        const auto drawCommands = recording.Commands();
        VkRenderPassBeginInfo begin{VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO};
        begin.renderPass = pass.renderPass;
        begin.framebuffer = framebuffer->Handle();
        begin.renderArea = {{0, 0}, extent};
        context.Resolved(&Graphics::DeviceFunctions::cmdBeginRenderPass, "vkCmdBeginRenderPass")(drawCommands, &begin, VK_SUBPASS_CONTENTS_INLINE);
        const auto slots = Graphics::CommandState::DynamicSlots(OptimalDynamicStates);
        recording.BindPipeline(context, pass.cmask, slots);
        recording.SetViewport(context, VkViewport{0.0f, 0.0f, static_cast<float>(extent.width), static_cast<float>(extent.height), 0.0f, 1.0f});
        recording.SetScissor(context, VkRect2D{{0, 0}, extent});
        context.Resolved(&Graphics::DeviceFunctions::cmdBindDescriptorSets, "vkCmdBindDescriptorSets")(drawCommands, VK_PIPELINE_BIND_POINT_GRAPHICS, cmaskOptClearLayout, 0, 1, &set, 0, nullptr);
        context.Resolved(&Graphics::DeviceFunctions::cmdPushConstants, "vkCmdPushConstants")(drawCommands, cmaskOptClearLayout, VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(push), &push);
        context.Resolved(&Graphics::DeviceFunctions::cmdDraw, "vkCmdDraw")(drawCommands, 3, 1, 0, 0);
        context.Resolved(&Graphics::DeviceFunctions::cmdEndRenderPass, "vkCmdEndRenderPass")(drawCommands);
    });
    recorder.Keep(std::static_pointer_cast<void>(framebuffer));
    expand(recorder, buffer, target.cmask, offset, target.cmaskBytes);
    std::lock_guard lock(mutex);
    counts.cmaskApplied++;
    counts.cmaskOptimalApplied++;
    return true;
}

void MetadataClears::ExpandSingleIfPending(Graphics::Recorder& recorder, std::uint64_t address, const VulkanSurface& surface) {
    if (surface.Compressed()) return;
    const auto elementBytes = Graphics::BytesPerElement(surface.Resource().format);
    if (elementBytes != 1u && elementBytes != 2u && elementBytes != 4u && elementBytes != 8u && elementBytes != 16u) return;
    Target target;
    {
        std::shared_lock lock(mutex);
        const auto found = targets.find(address);
        if (found == targets.end() || !found->second.dccPending || found->second.dcc == 0u || found->second.dccKeys == 0u || found->second.bytes < 256u) return;
        target = found->second;
    }
    const auto blockCount = std::min<std::uint64_t>(target.dccKeys, target.bytes / 256u);
    if (blockCount == 0u) return;
    const auto surfaceBytes = blockCount * 256u;
    RouteMemory::OwnedSpan dccSpan;
    if (!RouteMemory::ServeOwned(context, target.dcc, target.dccKeys, &dccSpan) || dccSpan.handle == 0u || target.dcc < dccSpan.origin) return;
    RouteMemory::OwnedSpan surfSpan;
    if (!RouteMemory::ServeOwned(context, address, surfaceBytes, &surfSpan) || surfSpan.handle == 0u || address < surfSpan.origin) return;
    const auto alignment = std::max<VkDeviceSize>(context.limits.minStorageBufferOffsetAlignment, 4);
    const auto dccOffset = target.dcc - dccSpan.origin;
    const auto dccDescOff = dccOffset - dccOffset % alignment;
    const auto dccBase = dccOffset - dccDescOff;
    const auto surfOffset = address - surfSpan.origin;
    const auto surfDescOff = surfOffset - surfOffset % alignment;
    const auto surfBase = surfOffset - surfDescOff;
    if ((surfBase & 3u) != 0u) return;
    if (dccOptSetLayout == VK_NULL_HANDLE) createOptimalShared();
    std::string reason;
    const auto set = allocateOptimalSet(recorder, dccOptSetLayout, reason);
    if (set == VK_NULL_HANDLE) return;
    const VkDescriptorBufferInfo keyInfo{reinterpret_cast<VkBuffer>(static_cast<std::uintptr_t>(dccSpan.handle)), dccDescOff, (dccBase + target.dccKeys + 3u) & ~std::uint64_t{3u}};
    const VkDescriptorBufferInfo surfInfo{reinterpret_cast<VkBuffer>(static_cast<std::uintptr_t>(surfSpan.handle)), surfDescOff, (surfBase + surfaceBytes + 3u) & ~std::uint64_t{3u}};
    std::array<VkWriteDescriptorSet, 2> writes{};
    for (std::uint32_t index = 0; index < writes.size(); ++index) {
        writes[index].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
        writes[index].dstSet = set;
        writes[index].dstBinding = index;
        writes[index].descriptorCount = 1;
        writes[index].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
    }
    writes[0].pBufferInfo = &keyInfo;
    writes[1].pBufferInfo = &surfInfo;
    context.Resolved(&Graphics::DeviceFunctions::updateDescriptorSets, "vkUpdateDescriptorSets")(context.device, static_cast<std::uint32_t>(writes.size()), writes.data(), 0, nullptr);
    const auto commands = recorder.Commands();
    if (RouteMemory::UploadsPendingNow()) {
        std::vector<std::shared_ptr<void>> kept;
        static_cast<void>(RouteMemory::RecordUploads(commands, kept));
        for (auto& object : kept) recorder.Keep(std::move(object));
    }
    Sync2::RecordMemoryBarrier(context, commands, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT | VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT, VK_ACCESS_2_SHADER_WRITE_BIT | VK_ACCESS_2_TRANSFER_WRITE_BIT | VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_READ_BIT | VK_ACCESS_2_SHADER_WRITE_BIT);
    context.BindComputePipeline(commands, dccSinglePipeline);
    context.Resolved(&Graphics::DeviceFunctions::cmdBindDescriptorSets, "vkCmdBindDescriptorSets")(commands, VK_PIPELINE_BIND_POINT_COMPUTE, dccSingleLayout, 0, 1, &set, 0, nullptr);
    const DccSingleExpandPush push{static_cast<std::uint32_t>(dccBase), static_cast<std::uint32_t>(blockCount), static_cast<std::uint32_t>(surfBase >> 2u), elementBytes};
    context.Resolved(&Graphics::DeviceFunctions::cmdPushConstants, "vkCmdPushConstants")(commands, dccSingleLayout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(push), &push);
    const auto x = static_cast<std::uint32_t>(std::min<std::uint64_t>(blockCount, MaxGroups));
    const auto y = static_cast<std::uint32_t>((blockCount + x - 1u) / x);
    context.Resolved(&Graphics::DeviceFunctions::cmdDispatch, "vkCmdDispatch")(commands, x, y, 1);
    Sync2::RecordMemoryBarrier(context, commands, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_WRITE_BIT, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT, VK_ACCESS_2_SHADER_READ_BIT | VK_ACCESS_2_TRANSFER_READ_BIT);
}

bool MetadataClears::applyDccOptimal(Graphics::Recorder& recorder, const Target& target, VulkanSurface& surface, std::string& reason) {
    const auto& resource = surface.Resource();
    const auto elementBytes = Graphics::BytesPerElement(resource.format);
    if (elementBytes == 0u || elementBytes > 16u || target.dccKeys == 0u) {
        reason = "optimal DCC clear of this element size";
        return false;
    }
    const auto slices = surface.Slices(0u);
    if (slices == 0u || slices > MaxOptimalSlices) {
        reason = "optimal DCC clear of this slice count";
        return false;
    }
    const VkFormat attachFormat = linearAttachFormat(surface.Format());
    DccOptPush optPush{};
    std::uint32_t kindIndex = 0u;
    const Graphics::DccKeys codes[4] = {Graphics::DccKeys::Clear0000, Graphics::DccKeys::Clear0001, Graphics::DccKeys::Clear1110, Graphics::DccKeys::Clear1111};
    std::array<std::byte, 16> texel{};
    for (std::size_t slot = 0; slot < 4u; ++slot) {
        if (!Graphics::FillDccClear(target.format, codes[slot], target.alphaOnMsb, std::span(texel.data(), elementBytes)) || !unpackAttachmentColor(attachFormat, std::span(texel.data(), elementBytes), optPush.patterns[slot], kindIndex)) {
            reason = "optimal DCC clear of this format";
            return false;
        }
    }
    texel.fill(std::byte{0});
    std::memcpy(texel.data(), target.clearWords.data(), std::min<std::size_t>(sizeof(target.clearWords), elementBytes));
    if (!unpackAttachmentColor(attachFormat, std::span(texel.data(), elementBytes), optPush.patterns[4], kindIndex)) {
        reason = "optimal DCC clear of this clear register value";
        return false;
    }
    RouteMemory::OwnedSpan span;
    if (!RouteMemory::ServeOwned(context, target.dcc, target.dccKeys, &span) || span.handle == 0u || target.dcc < span.origin) {
        reason = notResident("DCC", target.dcc, target.dccKeys);
        return false;
    }
    if (dccOptSetLayout == VK_NULL_HANDLE) createOptimalShared();
    auto& pass = optimalPassFor(attachFormat, kindIndex, surface.Samples());
    const auto set = allocateOptimalSet(recorder, dccOptSetLayout, reason);
    if (set == VK_NULL_HANDLE) return false;
    constexpr VkDeviceSize ResultBytes = (4u + 8u + 256u + 2u) * 4u;
    const auto alignment = std::max<VkDeviceSize>(context.limits.minStorageBufferOffsetAlignment, 4);
    const auto completed = recorder.CompletedThrough();
    const auto batchSerial = recorder.OpenBatchSerial();
    if (resultRing == nullptr || resultSlotSerials[nextResultSlot % ResultSlots] > completed) {
        resultStride = (ResultBytes + alignment - 1u) & ~(alignment - 1u);
        resultRing = std::make_shared<Graphics::Buffer>(context, resultStride * ResultSlots, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT);
        resultSlotSerials.fill(0u);
        nextResultSlot = 0;
    }
    const auto slotIdx = nextResultSlot % ResultSlots;
    resultSlotSerials[slotIdx] = batchSerial;
    const auto resultOffset = static_cast<VkDeviceSize>(slotIdx) * resultStride;
    nextResultSlot++;
    const auto buffer = reinterpret_cast<VkBuffer>(static_cast<std::uintptr_t>(span.handle));
    const auto offset = target.dcc - span.origin;
    const auto descriptorOffset = offset - offset % alignment;
    const auto base = offset - descriptorOffset;
    const VkDescriptorBufferInfo keyInfo{buffer, descriptorOffset, (base + target.dccKeys + 3u) & ~std::uint64_t{3u}};
    const VkDescriptorBufferInfo resultInfo{resultRing->Handle(), resultOffset, ResultBytes};
    std::array<VkWriteDescriptorSet, 2> writes{};
    for (std::uint32_t index = 0; index < writes.size(); ++index) {
        writes[index].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
        writes[index].dstSet = set;
        writes[index].dstBinding = index;
        writes[index].descriptorCount = 1;
        writes[index].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
    }
    writes[0].pBufferInfo = &keyInfo;
    writes[1].pBufferInfo = &resultInfo;
    context.Resolved(&Graphics::DeviceFunctions::updateDescriptorSets, "vkUpdateDescriptorSets")(context.device, static_cast<std::uint32_t>(writes.size()), writes.data(), 0, nullptr);
    const VkExtent2D extent{std::max(resource.width, 1u), std::max(resource.height, 1u)};
    std::vector<std::shared_ptr<Graphics::Framebuffer>> framebuffers;
    framebuffers.reserve(slices);
    for (std::uint32_t layer = 0; layer < slices; ++layer) {
        auto framebuffer = std::static_pointer_cast<Graphics::Framebuffer>(surface.MetadataFramebuffer(pass.renderPass, attachFormat, layer));
        if (framebuffer == nullptr) {
            const VkImageView view = surface.AttachmentView(attachFormat, 0u, layer, 1u, reason);
            if (view == VK_NULL_HANDLE) return false;
            const std::array<VkImageView, 1> views{view};
            framebuffer = std::make_shared<Graphics::Framebuffer>(context, pass.renderPass, views, extent);
            surface.SetMetadataFramebuffer(pass.renderPass, attachFormat, layer, framebuffer);
        }
        framebuffers.push_back(std::move(framebuffer));
    }
    const auto commands = recorder.Commands();
    surface.EnsureLayout(commands, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
    const bool diag = Images::WatchesRecords();
    const VkDeviceSize clearBytes = diag ? ResultBytes : 16u;
    context.Resolved(&Graphics::DeviceFunctions::cmdFillBuffer, "vkCmdFillBuffer")(commands, resultRing->Handle(), resultOffset, clearBytes, 0u);
    Graphics::RecordMemoryBarrier(context, commands, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT | VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT);
    context.BindComputePipeline(commands, dccScanPipeline);
    context.Resolved(&Graphics::DeviceFunctions::cmdBindDescriptorSets, "vkCmdBindDescriptorSets")(commands, VK_PIPELINE_BIND_POINT_COMPUTE, dccScanLayout, 0, 1, &set, 0, nullptr);
    DccScanPush scanPush{};
    scanPush.base = static_cast<std::uint32_t>(base);
    scanPush.count = static_cast<std::uint32_t>(target.dccKeys);
    scanPush.overExpanded = 0u;
    scanPush.diag = diag ? 1u : 0u;
    context.Resolved(&Graphics::DeviceFunctions::cmdPushConstants, "vkCmdPushConstants")(commands, dccScanLayout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(scanPush), &scanPush);
    std::uint32_t x = 0;
    std::uint32_t y = 0;
    groups((target.dccKeys + 3u) / 4u, x, y);
    context.Resolved(&Graphics::DeviceFunctions::cmdDispatch, "vkCmdDispatch")(commands, x, y, 1);
    Graphics::RecordMemoryBarrier(context, commands, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_VERTEX_SHADER_BIT, VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT);
    optPush.base = scanPush.base;
    optPush.count = scanPush.count;
    optPush.overExpanded = scanPush.overExpanded;
    optPush.diag = scanPush.diag;
    recorder.RecordUncounted([&](Graphics::CommandState& recording) {
        const auto drawCommands = recording.Commands();
        const auto slots = Graphics::CommandState::DynamicSlots(OptimalDynamicStates);
        for (const auto& framebuffer : framebuffers) {
            VkRenderPassBeginInfo begin{VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO};
            begin.renderPass = pass.renderPass;
            begin.framebuffer = framebuffer->Handle();
            begin.renderArea = {{0, 0}, extent};
            context.Resolved(&Graphics::DeviceFunctions::cmdBeginRenderPass, "vkCmdBeginRenderPass")(drawCommands, &begin, VK_SUBPASS_CONTENTS_INLINE);
            recording.BindPipeline(context, pass.dcc, slots);
            recording.SetViewport(context, VkViewport{0.0f, 0.0f, static_cast<float>(extent.width), static_cast<float>(extent.height), 0.0f, 1.0f});
            recording.SetScissor(context, VkRect2D{{0, 0}, extent});
            context.Resolved(&Graphics::DeviceFunctions::cmdBindDescriptorSets, "vkCmdBindDescriptorSets")(drawCommands, VK_PIPELINE_BIND_POINT_GRAPHICS, dccOptClearLayout, 0, 1, &set, 0, nullptr);
            context.Resolved(&Graphics::DeviceFunctions::cmdPushConstants, "vkCmdPushConstants")(drawCommands, dccOptClearLayout, VK_SHADER_STAGE_VERTEX_BIT, 0, sizeof(optPush), &optPush);
            context.Resolved(&Graphics::DeviceFunctions::cmdDraw, "vkCmdDraw")(drawCommands, 3, 1, 0, 0);
            context.Resolved(&Graphics::DeviceFunctions::cmdEndRenderPass, "vkCmdEndRenderPass")(drawCommands);
        }
    });
    for (auto& framebuffer : framebuffers) recorder.Keep(std::static_pointer_cast<void>(framebuffer));
    expand(recorder, buffer, target.dcc, offset, target.dccKeys);
    recorder.Keep(std::static_pointer_cast<void>(resultRing));
    recorder.OnComplete([result = resultRing, resultOffset, diag, mixed = mixedKeys, dcc = target.dcc, keys = target.dccKeys, width = resource.width, height = resource.height, format = target.format, elementBytes, volume = surface.Volume()] {
        std::uint32_t mixedFlag = 0u;
        std::memcpy(&mixedFlag, result->Bytes().data() + resultOffset, sizeof(mixedFlag));
        if (mixedFlag == 0u) return;
        mixed->fetch_add(1, std::memory_order_relaxed);
        static std::atomic<std::uint32_t> lines{0};
        if (!diag || volume || lines.fetch_add(1, std::memory_order_relaxed) >= 2000u) return;
        std::array<std::uint32_t, 4u + 8u + 256u> state{};
        std::memcpy(state.data(), result->Bytes().data() + resultOffset, sizeof(state));
        std::string phases;
        for (std::size_t phase = 0; phase < 8u; ++phase) phases += " " + std::to_string(state[4u + phase]);
        std::string codes;
        for (std::size_t code = 0; code < 256u; ++code) {
            if (state[12u + code] == 0u) continue;
            char text[32];
            std::snprintf(text, sizeof(text), " %02zx:%u", code, state[12u + code]);
            codes += text;
        }
        std::fprintf(stderr, "[recode-metadata] mixed DCC keys at 0x%llx: %llu keys for %ux%u format %d (%u bytes per element), %u differ from the first, first at %llu, last at %u; differing by index mod 8:%s; codes:%s\n", static_cast<unsigned long long>(dcc), static_cast<unsigned long long>(keys), width, height, static_cast<int>(format), elementBytes, state[3], static_cast<unsigned long long>(keys - state[1]), state[2], phases.c_str(), codes.c_str());
    });
    std::lock_guard lock(mutex);
    counts.dccApplied++;
    counts.dccOptimalApplied++;
    return true;
}

bool MetadataClears::applyDcc(Graphics::Recorder& recorder, const Target& target, VulkanSurface& surface, std::string& reason) {
    const auto& resource = surface.Resource();
    const auto elementBytes = Graphics::BytesPerElement(resource.format);
    if (elementBytes == 0u || elementBytes > 16u || target.dccKeys == 0u) {
        reason = "DCC clear of this element size";
        return false;
    }
    Push push;
    const Graphics::DccKeys codes[4] = {Graphics::DccKeys::Clear0000, Graphics::DccKeys::Clear0001, Graphics::DccKeys::Clear1110, Graphics::DccKeys::Clear1111};
    std::array<std::byte, 16> texel{};
    for (std::size_t slot = 0; slot < 4u; ++slot) {
        if (!Graphics::FillDccClear(target.format, codes[slot], target.alphaOnMsb, std::span(texel.data(), elementBytes)) || !pack(std::span(texel.data(), elementBytes), push.patterns[slot])) {
            reason = "DCC clear of this format";
            return false;
        }
    }
    std::memcpy(texel.data(), target.clearWords.data(), std::min<std::size_t>(sizeof(target.clearWords), elementBytes));
    static_cast<void>(pack(std::span(texel.data(), std::min<std::size_t>(elementBytes, sizeof(target.clearWords))), push.patterns[4]));
    RouteMemory::OwnedSpan span;
    if (!RouteMemory::ServeOwned(context, target.dcc, target.dccKeys, &span) || span.handle == 0u || target.dcc < span.origin) {
        reason = notResident("DCC", target.dcc, target.dccKeys);
        return false;
    }
    if (pipeline == VK_NULL_HANDLE) createPipeline();
    const auto commands = recorder.Commands();
    surface.EnsureGeneral(commands);
    const auto serial = recorder.OpenBatchSerial();
    if (pool == VK_NULL_HANDLE || poolBatch != serial) {
        auto holder = std::make_shared<PoolCache::Holder>();
        holder->cache = poolCache;
        holder->pool = poolCache->Take();
        if (holder->pool == VK_NULL_HANDLE) {
            const std::array<VkDescriptorPoolSize, 2> sizes{{{VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, SetsPerPool * 2u}, {VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, SetsPerPool}}};
            VkDescriptorPoolCreateInfo poolInfo{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
            poolInfo.maxSets = SetsPerPool;
            poolInfo.poolSizeCount = static_cast<std::uint32_t>(sizes.size());
            poolInfo.pPoolSizes = sizes.data();
            Graphics::Check(context.Function<PFN_vkCreateDescriptorPool>("vkCreateDescriptorPool")(context.device, &poolInfo, nullptr, &holder->pool), "vkCreateDescriptorPool recode DCC clear");
        }
        pool = holder->pool;
        poolBatch = serial;
        recorder.Keep(std::static_pointer_cast<void>(holder));
        recorder.OnDiscard([kept = std::weak_ptr<PoolCache::Holder>(holder)] {
            if (const auto lost = kept.lock()) lost->discarded = true;
        });
    }
    VkDescriptorSetAllocateInfo allocate{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
    allocate.descriptorPool = pool;
    allocate.descriptorSetCount = 1;
    allocate.pSetLayouts = &setLayout;
    VkDescriptorSet set = VK_NULL_HANDLE;
    if (context.Function<PFN_vkAllocateDescriptorSets>("vkAllocateDescriptorSets")(context.device, &allocate, &set) != VK_SUCCESS) {
        pool = VK_NULL_HANDLE;
        reason = "DCC clear descriptor pool full";
        return false;
    }
    constexpr VkDeviceSize ResultBytes = (4u + 8u + 256u + 2u) * 4u;
    const auto alignment = std::max<VkDeviceSize>(context.limits.minStorageBufferOffsetAlignment, 4);
    const auto completed = recorder.CompletedThrough();
    const auto batchSerial = recorder.OpenBatchSerial();
    if (resultRing == nullptr || resultSlotSerials[nextResultSlot % ResultSlots] > completed) {
        resultStride = (ResultBytes + alignment - 1u) & ~(alignment - 1u);
        resultRing = std::make_shared<Graphics::Buffer>(context, resultStride * ResultSlots, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT);
        resultSlotSerials.fill(0u);
        nextResultSlot = 0;
    }
    const auto slotIdx = nextResultSlot % ResultSlots;
    resultSlotSerials[slotIdx] = batchSerial;
    const auto resultOffset = static_cast<VkDeviceSize>(slotIdx) * resultStride;
    nextResultSlot++;
    const auto buffer = reinterpret_cast<VkBuffer>(static_cast<std::uintptr_t>(span.handle));
    const auto offset = target.dcc - span.origin;
    const auto descriptorOffset = offset - offset % alignment;
    const auto base = offset - descriptorOffset;
    const VkDescriptorBufferInfo keyInfo{buffer, descriptorOffset, (base + target.dccKeys + 3u) & ~std::uint64_t{3u}};
    const VkDescriptorBufferInfo resultInfo{resultRing->Handle(), resultOffset, ResultBytes};
    const VkDescriptorImageInfo imageInfo{VK_NULL_HANDLE, surface.SlicesStorageView(0u, elementBytes), VK_IMAGE_LAYOUT_GENERAL};
    std::array<VkWriteDescriptorSet, 3> writes{};
    for (std::uint32_t index = 0; index < writes.size(); ++index) {
        writes[index].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
        writes[index].dstSet = set;
        writes[index].dstBinding = index;
        writes[index].descriptorCount = 1;
        writes[index].descriptorType = index == 2 ? VK_DESCRIPTOR_TYPE_STORAGE_IMAGE : VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
    }
    writes[0].pBufferInfo = &keyInfo;
    writes[1].pBufferInfo = &resultInfo;
    writes[2].pImageInfo = &imageInfo;
    context.Resolved(&Graphics::DeviceFunctions::updateDescriptorSets, "vkUpdateDescriptorSets")(context.device, static_cast<std::uint32_t>(writes.size()), writes.data(), 0, nullptr);
    const bool diag = Images::WatchesRecords();
    const VkDeviceSize clearBytes = diag ? ResultBytes : 16u;
    context.Resolved(&Graphics::DeviceFunctions::cmdFillBuffer, "vkCmdFillBuffer")(commands, resultRing->Handle(), resultOffset, clearBytes, 0u);
    Graphics::RecordMemoryBarrier(context, commands, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT | VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT);
    context.BindComputePipeline(commands, surface.Volume() ? volumePipeline : pipeline);
    context.Resolved(&Graphics::DeviceFunctions::cmdBindDescriptorSets, "vkCmdBindDescriptorSets")(commands, VK_PIPELINE_BIND_POINT_COMPUTE, pipelineLayout, 0, 1, &set, 0, nullptr);
    push.base = static_cast<std::uint32_t>(base);
    push.count = static_cast<std::uint32_t>(target.dccKeys);
    push.width = resource.width;
    push.height = resource.height;
    push.slices = surface.Slices(0u);
    std::uint32_t x = 0;
    std::uint32_t y = 0;
    push.mode = 0u;
    push.overExpanded = 0u;
    push.reserved = diag ? 1u : 0u;
    context.Resolved(&Graphics::DeviceFunctions::cmdPushConstants, "vkCmdPushConstants")(commands, pipelineLayout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(push), &push);
    groups((target.dccKeys + 3u) / 4u, x, y);
    context.Resolved(&Graphics::DeviceFunctions::cmdDispatch, "vkCmdDispatch")(commands, x, y, 1);
    Graphics::RecordMemoryBarrier(context, commands, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT);
    push.mode = 1u;
    context.Resolved(&Graphics::DeviceFunctions::cmdPushConstants, "vkCmdPushConstants")(commands, pipelineLayout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(push), &push);
    context.Resolved(&Graphics::DeviceFunctions::cmdDispatch, "vkCmdDispatch")(commands, (resource.width + 63u) / 64u, std::max(resource.height, 1u), std::max(push.slices, 1u));
    Graphics::RecordMemoryBarrier(context, commands, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, shaderConsumers(context), VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT);
    expand(recorder, buffer, target.dcc, offset, target.dccKeys);
    recorder.Keep(std::static_pointer_cast<void>(resultRing));
    recorder.OnComplete([result = resultRing, resultOffset, diag, mixed = mixedKeys, dcc = target.dcc, keys = target.dccKeys, width = resource.width, height = resource.height, format = target.format, elementBytes, volume = surface.Volume()] {
        std::uint32_t mixedFlag = 0u;
        std::memcpy(&mixedFlag, result->Bytes().data() + resultOffset, sizeof(mixedFlag));
        if (mixedFlag == 0u) return;
        mixed->fetch_add(1, std::memory_order_relaxed);
        static std::atomic<std::uint32_t> lines{0};
        if (!diag || volume || lines.fetch_add(1, std::memory_order_relaxed) >= 2000u) return;
        std::array<std::uint32_t, 4u + 8u + 256u> state{};
        std::memcpy(state.data(), result->Bytes().data() + resultOffset, sizeof(state));
        std::string phases;
        for (std::size_t phase = 0; phase < 8u; ++phase) phases += " " + std::to_string(state[4u + phase]);
        std::string codes;
        for (std::size_t code = 0; code < 256u; ++code) {
            if (state[12u + code] == 0u) continue;
            char text[32];
            std::snprintf(text, sizeof(text), " %02zx:%u", code, state[12u + code]);
            codes += text;
        }
        std::fprintf(stderr, "[recode-metadata] mixed DCC keys at 0x%llx: %llu keys for %ux%u format %d (%u bytes per element), %u differ from the first, first at %llu, last at %u; differing by index mod 8:%s; codes:%s\n", static_cast<unsigned long long>(dcc), static_cast<unsigned long long>(keys), width, height, static_cast<int>(format), elementBytes, state[3], static_cast<unsigned long long>(keys - state[1]), state[2], phases.c_str(), codes.c_str());
    });
    std::lock_guard lock(mutex);
    counts.dccApplied++;
    return true;
}

MetadataCounts MetadataClears::TakeCounts() {
    std::lock_guard lock(mutex);
    auto taken = counts;
    taken.dccMixed = mixedKeys->exchange(0, std::memory_order_relaxed);
    counts = {};
    return taken;
}

}
