#include "prx/libSceAgcDriver/Unified/include/ImageDetile.hpp"
#include "prx/libSceAgcDriver/Graphics/include/BufferPool.hpp"
#include "prx/libSceAgcDriver/Graphics/include/Recorder.hpp"
#include "prx/libSceAgcDriver/Graphics/include/Resources.hpp"
#include "prx/libSceAgcDriver/Graphics/include/TextureDetiler.hpp"
#include "prx/libSceAgcDriver/Graphics/include/TextureFormat.hpp"
#include "prx/libSceAgcDriver/Graphics/include/TextureTiling.hpp"
#include "prx/libSceAgcDriver/Unified/include/DepthRecords.hpp"
#include "prx/libSceAgcDriver/Unified/include/Events.hpp"
#include "prx/libSceAgcDriver/Unified/include/ImagePool.hpp"
#include "prx/libSceAgcDriver/Unified/include/MemoryCore.hpp"
#include "prx/libSceAgcDriver/Unified/include/ResidencyService.hpp"
#include "prx/libSceAgcDriver/Unified/include/RouteMemory.hpp"
#include "prx/libSceAgcDriver/Unified/include/ShaderStages.hpp"
#include "prx/libSceAgcDriver/Unified/include/Sync2.hpp"
#include "prx/libSceAgcDriver/Unified/include/VulkanImages.hpp"
#include <cstdlib>
#include <algorithm>
#include <array>
#include <bit>
#include <chrono>
#include <deque>
#include <exception>
#include <stdexcept>
#include <string_view>
#include <utility>
#include <vector>

namespace AgcDriver::Unified::Images {

namespace {

void imageBarrier(const Graphics::Context& context, VkCommandBuffer commands, VkImage image, VkImageLayout from, VkPipelineStageFlags sourceStage, VkPipelineStageFlags destinationStage, VkAccessFlags sourceAccess, VkAccessFlags destinationAccess) {
    VkImageMemoryBarrier2 barrier{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2};
    barrier.srcStageMask = sourceStage;
    barrier.srcAccessMask = sourceAccess;
    barrier.dstStageMask = destinationStage;
    barrier.dstAccessMask = destinationAccess;
    barrier.oldLayout = from;
    barrier.newLayout = VK_IMAGE_LAYOUT_GENERAL;
    barrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    barrier.image = image;
    barrier.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0u, VK_REMAINING_MIP_LEVELS, 0u, VK_REMAINING_ARRAY_LAYERS};
    Sync2::RecordImageBarrier(context, commands, barrier);
}

std::uint32_t copyLayers(const Graphics::SurfaceGeometry& geometry) {
    if (geometry.imageDepth > 1u) return std::max(geometry.layers, geometry.imageDepth);
    return std::min(geometry.layers, std::max(geometry.imageLayers, 1u));
}

std::vector<std::uint8_t> changedLayers(const Surface& surface, const VulkanSurface& vulkan, std::uint32_t layers) {
    const auto& geometry = vulkan.Geometry();
    if (!surface.refreshing || !vulkan.Initialized() || surface.stamp == 0u || layers < 2u || geometry.thick || geometry.imageDepth > 1u || geometry.layerBytes == 0u) return {};
    std::vector<std::pair<std::uint64_t, std::uint64_t>> ranges;
    if (!Events::Shared().ChangedRangesSince(surface.key.address, surface.key.bytes, surface.stamp, OwnerOf(surface), ranges)) return {};
    std::vector<std::uint8_t> changed(layers, std::uint8_t{0});
    for (const auto& [begin, end] : ranges) {
        const auto first = (begin - surface.key.address) / geometry.layerBytes;
        const auto last = std::min<std::uint64_t>((end - 1u - surface.key.address) / geometry.layerBytes, layers - 1u);
        for (auto layer = first; layer <= last; ++layer) changed[static_cast<std::size_t>(layer)] = 1u;
    }
    return changed;
}

}

namespace {

constexpr std::uint64_t MirrorQuietFrames = 30;

constexpr auto MirrorQuietTime = std::chrono::milliseconds(2500);

constexpr std::uint64_t MirrorSweepFloorFrames = 8;
constexpr std::chrono::milliseconds MirrorQuietTimeUnderPressure{500};

void releaseQuietMirror(const SurfaceTable& table, std::uint64_t frame) {
    using Clock = std::chrono::steady_clock;
    static std::uint64_t swept = 0;
    static Clock::time_point sweptAt{};
    if (frame < swept + std::min(MirrorQuietFrames, MirrorSweepFloorFrames)) return;
    const auto span = frame - swept;
    const auto now = Clock::now();
    const auto sweepTime = CurrentVideoPressure() == VideoPressure::High ? std::min(MirrorQuietTime, MirrorQuietTimeUnderPressure) : MirrorQuietTime;
    if (span < MirrorQuietFrames && now - sweptAt < sweepTime) return;
    swept = frame;
    sweptAt = now;
    const auto spans = table.SpansForMirror(frame - std::min(span, MirrorQuietFrames));
    if (spans.quiet.empty()) return;
    std::vector<GuestSpan> quiet;
    quiet.reserve(spans.quiet.size());
    const auto& pages = MemoryCore::Get().Pages();
    std::vector<GuestSpan> excluded;
    excluded.reserve(spans.written.size() + spans.busy.size());
    for (const auto& [address, bytes] : spans.quiet) {
        if (pages.GpuWrittenIn(address, bytes) || !Depths().Overlapping(address, bytes).empty()) excluded.push_back({address, bytes});
        else quiet.push_back({address, bytes});
    }
    for (const auto& [address, bytes] : spans.written) excluded.push_back({address, bytes});
    for (const auto& [address, bytes] : spans.busy) excluded.push_back({address, bytes});
    static_cast<void>(ResidencyService::Get().ReleaseUnderImages(std::move(quiet), std::move(excluded)));
}

constexpr VkAccessFlags WriteBackCovered = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_UNIFORM_READ_BIT | VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT | VK_ACCESS_INDIRECT_COMMAND_READ_BIT | VK_ACCESS_VERTEX_ATTRIBUTE_READ_BIT | VK_ACCESS_INDEX_READ_BIT;
constexpr VkAccessFlags2 WriteBackCovered2 = VK_ACCESS_2_SHADER_READ_BIT | VK_ACCESS_2_SHADER_WRITE_BIT | VK_ACCESS_2_UNIFORM_READ_BIT | VK_ACCESS_2_TRANSFER_READ_BIT | VK_ACCESS_2_TRANSFER_WRITE_BIT | VK_ACCESS_2_INDIRECT_COMMAND_READ_BIT | VK_ACCESS_2_VERTEX_ATTRIBUTE_READ_BIT | VK_ACCESS_2_INDEX_READ_BIT;

VkPipelineStageFlags writeBackReaders(const Graphics::Context& context) {
    return GuestShaderStages(context) | VK_PIPELINE_STAGE_VERTEX_INPUT_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT | VK_PIPELINE_STAGE_DRAW_INDIRECT_BIT;
}

VkPipelineStageFlags2 writeBackWriters2(const Graphics::Context& context) {
    return GuestShaderStages2(context) | VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT;
}

VkPipelineStageFlags2 writeBackReaders2(const Graphics::Context& context) {
    return GuestShaderStages2(context) | VK_PIPELINE_STAGE_2_VERTEX_ATTRIBUTE_INPUT_BIT | VK_PIPELINE_STAGE_2_INDEX_INPUT_BIT | VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT | VK_PIPELINE_STAGE_2_DRAW_INDIRECT_BIT;
}

VkPipelineStageFlags legacyStageMask(VkPipelineStageFlags2 mask) noexcept {
    constexpr VkPipelineStageFlags2 same = ShaderStages(true, true, true);
    auto out = static_cast<VkPipelineStageFlags>(mask & same);
    if ((mask & VK_PIPELINE_STAGE_2_TOP_OF_PIPE_BIT) != 0u) out |= VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT;
    if ((mask & VK_PIPELINE_STAGE_2_DRAW_INDIRECT_BIT) != 0u) out |= VK_PIPELINE_STAGE_DRAW_INDIRECT_BIT;
    if ((mask & (VK_PIPELINE_STAGE_2_VERTEX_INPUT_BIT | VK_PIPELINE_STAGE_2_VERTEX_ATTRIBUTE_INPUT_BIT | VK_PIPELINE_STAGE_2_INDEX_INPUT_BIT)) != 0u) out |= VK_PIPELINE_STAGE_VERTEX_INPUT_BIT;
    if ((mask & VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT) != 0u) out |= VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
    if ((mask & (VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT | VK_PIPELINE_STAGE_2_TRANSFER_BIT)) != 0u) out |= VK_PIPELINE_STAGE_TRANSFER_BIT;
    return out;
}

}

void SurfaceDetiler::BeginWriteBackBatch(Graphics::Recorder& recorder) noexcept {
    if (wbBatchDepth == 0u) {
        wbBatchRecorder = &recorder;
        wbBatchSerial = 0u;
        wbBatchTiming = Graphics::Recorder::NoTiming;
        wbBatchPreEmitted = false;
        wbBatchHasWrite = false;
        wbBatchRanges.clear();
    }
    ++wbBatchDepth;
}

void SurfaceDetiler::FlushWriteBackBatch(Graphics::Recorder& recorder) {
    if (!wbBatchHasWrite || wbBatchRecorder != &recorder) return;
    wbBatchPreEmitted = false;
    wbBatchHasWrite = false;
    wbBatchRanges.clear();
    const auto commands = recorder.Commands();
    emitWriteBackSync(commands, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT, writeBackReaders2(context), VK_ACCESS_2_SHADER_WRITE_BIT | VK_ACCESS_2_TRANSFER_WRITE_BIT, WriteBackCovered2);
    recorder.MarkCovered(WriteBackCovered);
}

void SurfaceDetiler::EndWriteBackBatch(Graphics::Recorder& recorder) {
    if (wbBatchDepth == 0u) return;
    --wbBatchDepth;
    if (wbBatchDepth != 0u) return;
    const bool flush = wbBatchHasWrite && wbBatchRecorder == &recorder;
    const auto timing = wbBatchTiming;
    wbBatchRecorder = nullptr;
    wbBatchSerial = 0u;
    wbBatchTiming = Graphics::Recorder::NoTiming;
    wbBatchPreEmitted = false;
    wbBatchHasWrite = false;
    wbBatchRanges.clear();
    if (flush) {
        const auto commands = recorder.Commands();
        emitWriteBackSync(commands, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT, writeBackReaders2(context), VK_ACCESS_2_SHADER_WRITE_BIT | VK_ACCESS_2_TRANSFER_WRITE_BIT, WriteBackCovered2);
        recorder.MarkCovered(WriteBackCovered);
    }
    if (timing != Graphics::Recorder::NoTiming) recorder.EndGpuTiming(timing);
}

bool SurfaceDetiler::batchOverlaps(std::uint64_t begin, std::uint64_t end) const noexcept {
    for (const auto& [lo, hi] : wbBatchRanges) {
        if (begin < hi && lo < end) return true;
    }
    return false;
}

void SurfaceDetiler::noteBatchRange(std::uint64_t begin, std::uint64_t end) {
    if (begin < end) wbBatchRanges.emplace_back(begin, end);
}

void SurfaceDetiler::emitWriteBackSync(VkCommandBuffer commands, VkPipelineStageFlags2 srcStage, VkPipelineStageFlags2 dstStage, VkAccessFlags2 srcAccess, VkAccessFlags2 dstAccess, const VkImageMemoryBarrier2* imgBarrier) const {
    const bool hasMem = srcStage != 0u && dstStage != 0u;
    if (context.synchronization2) {
        VkMemoryBarrier2 memBarrier{VK_STRUCTURE_TYPE_MEMORY_BARRIER_2};
        memBarrier.srcStageMask = srcStage;
        memBarrier.srcAccessMask = srcAccess;
        memBarrier.dstStageMask = dstStage;
        memBarrier.dstAccessMask = dstAccess;
        VkDependencyInfo dep{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
        dep.memoryBarrierCount = hasMem ? 1u : 0u;
        dep.pMemoryBarriers = hasMem ? &memBarrier : nullptr;
        dep.imageMemoryBarrierCount = imgBarrier != nullptr ? 1u : 0u;
        dep.pImageMemoryBarriers = imgBarrier;
        context.Resolved(&Graphics::DeviceFunctions::cmdPipelineBarrier2, "vkCmdPipelineBarrier2KHR")(commands, &dep);
        return;
    }
    VkMemoryBarrier mem{VK_STRUCTURE_TYPE_MEMORY_BARRIER, nullptr, static_cast<VkAccessFlags>(srcAccess), static_cast<VkAccessFlags>(dstAccess)};
    VkImageMemoryBarrier img{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
    VkPipelineStageFlags legSrc = hasMem ? legacyStageMask(srcStage) : 0u;
    VkPipelineStageFlags legDst = hasMem ? legacyStageMask(dstStage) : 0u;
    if (imgBarrier != nullptr) {
        img.srcAccessMask = static_cast<VkAccessFlags>(imgBarrier->srcAccessMask);
        img.dstAccessMask = static_cast<VkAccessFlags>(imgBarrier->dstAccessMask);
        img.oldLayout = imgBarrier->oldLayout;
        img.newLayout = imgBarrier->newLayout;
        img.srcQueueFamilyIndex = imgBarrier->srcQueueFamilyIndex;
        img.dstQueueFamilyIndex = imgBarrier->dstQueueFamilyIndex;
        img.image = imgBarrier->image;
        img.subresourceRange = imgBarrier->subresourceRange;
        legSrc |= legacyStageMask(imgBarrier->srcStageMask);
        legDst |= legacyStageMask(imgBarrier->dstStageMask);
    }
    context.Resolved(&Graphics::DeviceFunctions::cmdPipelineBarrier, "vkCmdPipelineBarrier")(commands, legSrc, legDst, 0, hasMem ? 1u : 0u, hasMem ? &mem : nullptr, 0, nullptr, imgBarrier != nullptr ? 1u : 0u, imgBarrier != nullptr ? &img : nullptr);
}

SurfaceDetiler::SurfaceDetiler(const Graphics::Context& context) : context(context), detiler(std::make_unique<Graphics::TextureDetiler>(context)) {}

SurfaceDetiler::~SurfaceDetiler() = default;

void SurfaceDetiler::Record(Graphics::Recorder& recorder, SurfaceTable& table, std::span<const std::shared_ptr<Surface>> surfaces, const Refused& refused) {
    struct Served {
        const std::shared_ptr<Surface>* surface = nullptr;
        VulkanSurface* vulkan = nullptr;
        VkBuffer buffer = VK_NULL_HANDLE;
        std::uint64_t base = 0;
        bool direct = false;
    };
    counts.recordCalls++;
    const auto stamp = Events::Shared().SettledSerial();
    const auto imageStamp = Events::GpuWrites().SettledSerial();
    const auto serveStart = std::chrono::steady_clock::now();
    std::vector<Served> served;
    served.reserve(surfaces.size());
    std::size_t directCount = 0;
    const auto mirrorFrame = ResidencyService::Get().Frame();
    for (const auto& surface : surfaces) surface->mirrorUse = mirrorFrame;
    releaseQuietMirror(table, mirrorFrame);
    for (const auto& surface : surfaces) {
        auto* vulkan = dynamic_cast<VulkanSurface*>(surface->device.get());
        if (vulkan == nullptr) {
            counts.refused++;
            refused("surface without a Vulkan image");
            continue;
        }
        const auto& key = surface->key;
        RouteMemory::OwnedSpan span;
        const bool resident = [&] {
            const Residency::ImageBinds imageBinds(key.address, key.bytes);
            return RouteMemory::ServeOwned(context, key.address, key.bytes, &span);
        }();
        if (!resident || span.handle == 0u || key.address < span.origin) {
            counts.refused++;
            refused("surface memory not resident");
            continue;
        }
        const auto& geometry = vulkan->Geometry();
        const bool direct = vulkan->SupportsStorage() && (!vulkan->Compressed() || vulkan->BlockStorage()) && !vulkan->Line();
        if (direct) directCount++;
        served.push_back({&surface, vulkan, reinterpret_cast<VkBuffer>(static_cast<std::uintptr_t>(span.handle)), key.address - span.origin, direct});
    }
    counts.serveNs += static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - serveStart).count());
    if (served.empty()) return;
    FlushWriteBackBatch(recorder);
    VkCommandBuffer commands = VK_NULL_HANDLE;
    auto timing = Graphics::Recorder::NoTiming;
    const auto uploadStart = std::chrono::steady_clock::now();
    try {
        const auto serial = recorder.OpenBatchSerial();
        if (serial != batch) {
            detiler->BeginBatch();
            batch = serial;
            batchScratch.Clear();
            batchScratchBuffers.clear();
        }
        commands = recorder.Commands();
        timing = recorder.BeginGpuTiming(DetileTimingKey);
        std::vector<std::pair<std::uint64_t, std::uint64_t>> read;
        read.reserve(served.size());
        for (const auto& entry : served) read.emplace_back((*entry.surface)->key.address, (*entry.surface)->key.address + (*entry.surface)->key.bytes);
        if (RouteMemory::UploadsPendingBeside(read)) {
            std::vector<std::shared_ptr<void>> kept;
            if (RouteMemory::RecordPendingUploads(commands, kept) != 0u) {
                for (auto& object : kept) recorder.Keep(std::move(object));
            }
        }
        if (directCount == 0u) {
            Graphics::RecordMemoryBarrier(context, commands, GuestShaderStages(context) | VK_PIPELINE_STAGE_TRANSFER_BIT | VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT | VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT);
        }
    } catch (const std::exception& error) {
        counts.uploadNs += static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - uploadStart).count());
        recorder.EndGpuTiming(timing);
        counts.refused += served.size();
        refused(std::string("detile: ") + error.what());
        return;
    }
    counts.uploadNs += static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - uploadStart).count());
    if (directCount != 0u) {
        const auto directStart = std::chrono::steady_clock::now();
        constexpr VkPipelineStageFlags2 shaderStages = VK_PIPELINE_STAGE_2_ALL_GRAPHICS_BIT | VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_2_TRANSFER_BIT;
        std::vector<VkImageMemoryBarrier2> preBarriers;
        std::vector<VkImageMemoryBarrier2> postBarriers;
        preBarriers.reserve(directCount);
        postBarriers.reserve(directCount);
        for (const auto& one : served) {
            if (!one.direct) continue;
            const bool wasInit = one.vulkan->Initialized();
            const bool reused = wasInit || one.vulkan->TakeRecycled();
            VkImageMemoryBarrier2 pre{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2};
            pre.srcStageMask = shaderStages;
            pre.srcAccessMask = reused ? (VK_ACCESS_2_SHADER_READ_BIT | VK_ACCESS_2_SHADER_WRITE_BIT | VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_2_TRANSFER_READ_BIT | VK_ACCESS_2_TRANSFER_WRITE_BIT) : 0u;
            pre.dstStageMask = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT;
            pre.dstAccessMask = VK_ACCESS_2_SHADER_WRITE_BIT;
            pre.oldLayout = wasInit ? one.vulkan->CurrentLayout() : VK_IMAGE_LAYOUT_UNDEFINED;
            pre.newLayout = VK_IMAGE_LAYOUT_GENERAL;
            pre.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            pre.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            pre.image = one.vulkan->Image();
            pre.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0u, VK_REMAINING_MIP_LEVELS, 0u, VK_REMAINING_ARRAY_LAYERS};
            preBarriers.push_back(pre);
            VkImageMemoryBarrier2 post = pre;
            post.srcStageMask = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT;
            post.srcAccessMask = VK_ACCESS_2_SHADER_WRITE_BIT;
            post.dstStageMask = shaderStages;
            post.dstAccessMask = VK_ACCESS_2_SHADER_READ_BIT | VK_ACCESS_2_SHADER_WRITE_BIT | VK_ACCESS_2_TRANSFER_READ_BIT;
            post.oldLayout = VK_IMAGE_LAYOUT_GENERAL;
            postBarriers.push_back(post);
        }
        VkMemoryBarrier2 preMemBarrier{VK_STRUCTURE_TYPE_MEMORY_BARRIER_2};
        preMemBarrier.srcStageMask = shaderStages;
        preMemBarrier.srcAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT | VK_ACCESS_2_SHADER_WRITE_BIT;
        preMemBarrier.dstStageMask = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT;
        preMemBarrier.dstAccessMask = VK_ACCESS_2_SHADER_READ_BIT;
        Sync2::RecordImageBarriers(context, commands, preBarriers, &preMemBarrier);
        for (const auto& one : served) {
            if (!one.direct) continue;
            one.vulkan->SetLayout(VK_IMAGE_LAYOUT_GENERAL);
            try {
                const auto& resource = one.vulkan->Resource();
                const auto& geometry = one.vulkan->Geometry();
                const auto elementBytes = Graphics::BytesPerElement(resource.format);
                const auto layers = copyLayers(geometry);
                const auto changed = changedLayers(**one.surface, *one.vulkan, layers);
                Graphics::DetileWindow window;
                window.pipeBankXor = resource.pipeBankXor;
                for (std::uint32_t level = 0; level < geometry.mips.size(); ++level) {
                    const auto& mip = geometry.mips[level];
                    const std::uint32_t levelSlices = std::min(layers, one.vulkan->Slices(level));
                    if (levelSlices > 1u && changed.empty()) {
                        const std::uint32_t mipBlockDepth = (geometry.thick && !mip.gcnMicroTiled) ? std::max(geometry.blockDepth, 1u) : 1u;
                        const std::uint64_t slabStride = geometry.levelMajor ? mip.tiledSize : geometry.layerBytes;
                        if (detiler->DispatchImageSlices(commands, resource.tileMode, elementBytes, one.buffer, one.base + geometry.GuestOffset(0u, mip), slabStride, mipBlockDepth, one.vulkan->ArrayStorageView(level, elementBytes), mip, 0u, levelSlices, false, window, geometry.thick)) {
                            counts.dispatches++;
                            continue;
                        }
                    }
                    for (std::uint32_t layer = 0; layer < layers; ++layer) {
                        if (!geometry.HasLayer(level, layer) || (!changed.empty() && changed[layer] == 0u)) continue;
                        detiler->DispatchImage(commands, resource.tileMode, elementBytes, one.buffer, one.base + geometry.GuestOffset(layer, mip), one.vulkan->StorageView(level, layer, elementBytes), mip, false, layer, window, geometry.thick);
                        counts.dispatches++;
                    }
                }
                one.vulkan->SetLayout(VK_IMAGE_LAYOUT_GENERAL);
                one.vulkan->SetInitialized();
                table.MarkReady(**one.surface, stamp, imageStamp);
                counts.surfaces++;
                counts.bytes += (*one.surface)->key.bytes;
                recorder.Keep(*one.surface);
            } catch (const std::exception& error) {
                counts.refused++;
                refused(std::string("detile: ") + error.what());
            }
        }
        Sync2::RecordImageBarriers(context, commands, postBarriers);
        counts.directNs += static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - directStart).count());
    }
    if (directCount < served.size()) {
        const auto bufStart = std::chrono::steady_clock::now();
        struct PendingCopy {
            const Served* one = nullptr;
            std::shared_ptr<Graphics::DeviceBuffer> scratch;
            std::vector<VkBufferImageCopy> regions;
        };
        std::vector<PendingCopy> copies;
        copies.reserve(served.size() - directCount);
        const auto flushCopies = [&] {
            if (copies.empty()) return;
            Graphics::RecordMemoryBarrier(context, commands, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT);
            constexpr VkPipelineStageFlags2 DetileStages = VK_PIPELINE_STAGE_2_ALL_GRAPHICS_BIT | VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_2_TRANSFER_BIT;
            std::vector<VkImageMemoryBarrier2> preBarriers;
            std::vector<VkImageMemoryBarrier2> postBarriers;
            preBarriers.reserve(copies.size());
            postBarriers.reserve(copies.size());
            for (const auto& copy : copies) {
                const bool optimal = copy.one->vulkan->OptimalLayout();
                const bool wasInit = copy.one->vulkan->Initialized();
                const bool reused = wasInit || copy.one->vulkan->TakeRecycled();
                const VkImageLayout copyLayout = optimal ? VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL : VK_IMAGE_LAYOUT_GENERAL;
                const VkImageLayout postLayout = optimal ? VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL : VK_IMAGE_LAYOUT_GENERAL;
                VkImageMemoryBarrier2 pre{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2};
                pre.srcStageMask = DetileStages;
                pre.srcAccessMask = reused ? (VK_ACCESS_2_SHADER_READ_BIT | VK_ACCESS_2_SHADER_WRITE_BIT | VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_2_TRANSFER_READ_BIT | VK_ACCESS_2_TRANSFER_WRITE_BIT) : 0u;
                pre.dstStageMask = VK_PIPELINE_STAGE_2_TRANSFER_BIT;
                pre.dstAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT;
                pre.oldLayout = wasInit ? copy.one->vulkan->CurrentLayout() : VK_IMAGE_LAYOUT_UNDEFINED;
                pre.newLayout = copyLayout;
                pre.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
                pre.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
                pre.image = copy.one->vulkan->Image();
                pre.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0u, VK_REMAINING_MIP_LEVELS, 0u, VK_REMAINING_ARRAY_LAYERS};
                preBarriers.push_back(pre);
                VkImageMemoryBarrier2 post = pre;
                post.srcStageMask = VK_PIPELINE_STAGE_2_TRANSFER_BIT;
                post.srcAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT;
                post.dstStageMask = DetileStages;
                post.dstAccessMask = VK_ACCESS_2_SHADER_READ_BIT | VK_ACCESS_2_SHADER_WRITE_BIT | VK_ACCESS_2_TRANSFER_READ_BIT;
                post.oldLayout = copyLayout;
                post.newLayout = postLayout;
                postBarriers.push_back(post);
            }
            Sync2::RecordImageBarriers(context, commands, preBarriers);
            const auto copyFn = context.Resolved(&Graphics::DeviceFunctions::cmdCopyBufferToImage, "vkCmdCopyBufferToImage");
            for (const auto& copy : copies) {
                const VkImageLayout copyLayout = copy.one->vulkan->OptimalLayout() ? VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL : VK_IMAGE_LAYOUT_GENERAL;
                copyFn(commands, copy.scratch->Handle(), copy.one->vulkan->Image(), copyLayout, static_cast<std::uint32_t>(copy.regions.size()), copy.regions.data());
            }
            Sync2::RecordImageBarriers(context, commands, postBarriers);
            for (const auto& copy : copies) {
                copy.one->vulkan->SetLayout(copy.one->vulkan->OptimalLayout() ? VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL : VK_IMAGE_LAYOUT_GENERAL);
                copy.one->vulkan->SetInitialized();
                table.MarkReady(**copy.one->surface, stamp, imageStamp);
                counts.surfaces++;
                counts.bytes += (*copy.one->surface)->key.bytes;
                recorder.Keep(*copy.one->surface);
                recorder.Keep(copy.scratch);
            }
            copies.clear();
        };
        for (const auto& one : served) {
            if (one.direct) continue;
            try {
                const auto& resource = one.vulkan->Resource();
                const auto& geometry = one.vulkan->Geometry();
                const auto elementBytes = Graphics::BytesPerElement(resource.format);
                const auto layers = copyLayers(geometry);
                Graphics::DetileWindow window;
                window.pipeBankXor = resource.pipeBankXor;
                const auto blockWidth = std::max(Graphics::BlockWidth(resource.format), 1u);
                std::uint64_t total = 0;
                for (const auto& mip : geometry.mips) total = std::max(total, mip.linearOffset + mip.linearSize);
                const auto layerBytes = std::max<std::uint64_t>(geometry.sliceLinearBytes, total);
                std::vector<VkBufferImageCopy> regions;
                const auto changed = changedLayers(**one.surface, *one.vulkan, layers);
                std::vector<std::uint32_t> scratchSlots(layers, 0u);
                std::uint32_t usedLayers = 0;
                for (std::uint32_t layer = 0; layer < layers; ++layer) {
                    if (changed.empty() || changed[layer] != 0u) scratchSlots[layer] = usedLayers++;
                }
                if (!changed.empty()) {
                }
                for (std::uint32_t level = 0; level < geometry.mips.size(); ++level) {
                    const auto& mip = geometry.mips[level];
                    if (mip.pitchBytes == 0u || mip.pitchBytes % elementBytes != 0u) throw std::runtime_error("linear mip pitch");
                    const auto rowTexels = mip.pitchBytes / elementBytes * blockWidth;
                    for (std::uint32_t layer = 0; layer < layers; ++layer) {
                        if (!geometry.HasLayer(level, layer) || (!changed.empty() && changed[layer] == 0u)) continue;
                        VkBufferImageCopy region{};
                        region.bufferOffset = static_cast<std::uint64_t>(scratchSlots[layer]) * layerBytes + mip.linearOffset;
                        region.bufferRowLength = rowTexels;
                        region.bufferImageHeight = 0u;
                        region.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, level, geometry.CopyLayer(layer), 1u};
                        region.imageOffset = {0, 0, geometry.CopyDepth(layer)};
                        region.imageExtent = {std::max(resource.width >> level, 1u), one.vulkan->Line() ? 1u : std::max(resource.height >> level, 1u), 1u};
                        regions.push_back(region);
                    }
                }
                if (regions.empty()) {
                    table.MarkReady(**one.surface, stamp, imageStamp);
                    continue;
                }
                const auto scratchBytes = static_cast<std::size_t>(layerBytes * std::max(usedLayers, 1u));
                if (batchScratch.Full(scratchBytes)) {
                    flushCopies();
                    Graphics::RecordMemoryBarrier(context, commands, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_TRANSFER_READ_BIT, VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT);
                    batchScratch.Release();
                }
                auto scratch = acquireBatchScratch(scratchBytes);
                std::vector<Graphics::SliceDispatch> dispatches;
                dispatches.reserve(regions.size());
                std::size_t index = 0;
                for (std::uint32_t level = 0; level < geometry.mips.size(); ++level) {
                    const auto& mip = geometry.mips[level];
                    for (std::uint32_t layer = 0; layer < layers; ++layer) {
                        if (!geometry.HasLayer(level, layer) || (!changed.empty() && changed[layer] == 0u)) continue;
                        dispatches.push_back({one.base + geometry.GuestOffset(layer, mip), regions[index++].bufferOffset, &mip, layer});
                    }
                }
                counts.dispatches += detiler->DispatchSlices(commands, resource.tileMode, elementBytes, one.buffer, scratch->Handle(), dispatches, false, geometry.thick, window);
                copies.push_back({&one, std::move(scratch), std::move(regions)});
            } catch (const std::exception& error) {
                counts.refused++;
                refused(std::string("detile: ") + error.what());
            }
        }
        flushCopies();
        counts.throughBufNs += static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - bufStart).count());
    }
    recorder.EndGpuTiming(timing);
}

bool ScratchReuse::Full(std::uint64_t bytes) const {
    return limit != 0u && busyBytes != 0u && busyBytes + bytes > limit;
}

std::optional<std::size_t> ScratchReuse::Take(std::uint64_t bytes) {
    std::optional<std::size_t> best;
    for (std::size_t index = 0; index < slots.size(); ++index) {
        if (slots[index].busy || slots[index].bytes < bytes || (best && slots[*best].bytes <= slots[index].bytes)) continue;
        best = index;
    }
    if (!best) return std::nullopt;
    slots[*best].busy = true;
    busyBytes += slots[*best].bytes;
    return best;
}

void ScratchReuse::Add(std::uint64_t bytes) {
    slots.push_back({bytes, true});
    busyBytes += bytes;
}

void ScratchReuse::Release() {
    for (auto& slot : slots) slot.busy = false;
    busyBytes = 0;
}

void ScratchReuse::Clear() {
    slots.clear();
    busyBytes = 0;
}

std::shared_ptr<Graphics::DeviceBuffer> SurfaceDetiler::acquireBatchScratch(std::size_t bytes) {
    if (const auto slot = batchScratch.Take(bytes)) {
        counts.scratchHits++;
        return batchScratchBuffers[*slot];
    }
    auto created = acquireScratch(bytes);
    batchScratchBuffers.push_back(created);
    batchScratch.Add(created->Size());
    return created;
}

constexpr std::uint64_t ScratchIdleUses = 2048;

std::shared_ptr<Graphics::DeviceBuffer> SurfaceDetiler::acquireScratch(std::size_t bytes) {
    const auto now = ++scratchClock;
    if (now >= scratchSweep) {
        scratchSweep = now + ScratchIdleUses / 4u;
        std::size_t freed = 0;
        std::erase_if(scratchPool, [&](const Scratch& entry) {
            if (entry.buffer.use_count() != 1 || now - entry.used <= ScratchIdleUses) return false;
            const auto sz = entry.buffer->Size();
            freed += sz;
            return true;
        });
        if (freed != 0u && context.bufferPool != nullptr) static_cast<void>(context.bufferPool->ReclaimIdleDevice(freed, std::chrono::steady_clock::now()));
    }
    Scratch* best = nullptr;
    for (auto& entry : scratchPool) {
        if (entry.buffer->Size() >= bytes && entry.buffer.use_count() == 1 && (best == nullptr || entry.buffer->Size() < best->buffer->Size())) best = &entry;
    }
    if (best != nullptr) {
        counts.scratchHits++;
        best->used = now;
        return best->buffer;
    }
    counts.scratchMisses++;
    const auto rounded = std::bit_ceil(std::max<std::size_t>(bytes, 65536u));
    auto created = std::make_shared<Graphics::DeviceBuffer>(context, rounded, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT);
    if (rounded <= 32u * 1024u * 1024u) {
        scratchPool.push_back({created, now});
    }
    return created;
}

void SurfaceDetiler::writeBackThroughBuffer(Graphics::Recorder& recorder, VkCommandBuffer commands, VulkanSurface& surface, VkBuffer destination, std::uint64_t base, std::uint32_t layers) {
    const auto& resource = surface.Resource();
    const auto& geometry = surface.Geometry();
    const auto elementBytes = Graphics::BytesPerElement(resource.format);
    const auto blockWidth = std::max(Graphics::BlockWidth(resource.format), 1u);
    Graphics::DetileWindow window;
    window.pipeBankXor = resource.pipeBankXor;
    std::uint64_t total = 0;
    for (const auto& mip : geometry.mips) total = std::max(total, mip.linearOffset + mip.linearSize);
    const auto layerBytes = std::max<std::uint64_t>(geometry.sliceLinearBytes, total);
    std::vector<VkBufferImageCopy> regions;
    std::vector<std::pair<std::uint32_t, std::uint32_t>> parts;
    for (std::uint32_t level = 0; level < geometry.mips.size(); ++level) {
        const auto& mip = geometry.mips[level];
        if (mip.pitchBytes == 0u || mip.pitchBytes % elementBytes != 0u) throw std::runtime_error("linear mip pitch");
        const auto rowTexels = mip.pitchBytes / elementBytes * blockWidth;
        for (std::uint32_t layer = 0; layer < layers; ++layer) {
            if (!geometry.HasLayer(level, layer)) continue;
            VkBufferImageCopy region{};
            region.bufferOffset = static_cast<std::uint64_t>(layer) * layerBytes + mip.linearOffset;
            region.bufferRowLength = rowTexels;
            region.bufferImageHeight = 0u;
            region.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, level, geometry.CopyLayer(layer), 1u};
            region.imageOffset = {0, 0, geometry.CopyDepth(layer)};
            region.imageExtent = {std::max(resource.width >> level, 1u), surface.Line() ? 1u : std::max(resource.height >> level, 1u), 1u};
            regions.push_back(region);
            parts.emplace_back(level, layer);
        }
    }
    if (regions.empty()) return;
    auto scratch = acquireScratch(static_cast<std::size_t>(layerBytes * layers));
    const bool optimal = surface.OptimalLayout();
    const VkImageLayout savedLayout = surface.CurrentLayout();
    const VkImageLayout srcLayout = optimal ? VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL : VK_IMAGE_LAYOUT_GENERAL;
    if (optimal) {
        surface.EnsureLayout(commands, srcLayout);
    } else {
        imageBarrier(context, commands, surface.Image(), savedLayout != VK_IMAGE_LAYOUT_UNDEFINED ? savedLayout : VK_IMAGE_LAYOUT_GENERAL, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT);
        surface.SetLayout(VK_IMAGE_LAYOUT_GENERAL);
    }
    context.Function<PFN_vkCmdCopyImageToBuffer>("vkCmdCopyImageToBuffer")(commands, surface.Image(), srcLayout, scratch->Handle(), static_cast<std::uint32_t>(regions.size()), regions.data());
    if (optimal) {
        surface.EnsureLayout(commands, savedLayout != VK_IMAGE_LAYOUT_UNDEFINED ? savedLayout : surface.DefaultLayout());
    }
    Graphics::RecordMemoryBarrier(context, commands, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT);
    std::vector<Graphics::SliceDispatch> dispatches;
    dispatches.reserve(regions.size());
    for (std::size_t index = 0; index < regions.size(); ++index) {
        const auto [level, layer] = parts[index];
        const auto& mip = geometry.mips[level];
        dispatches.push_back({regions[index].bufferOffset, base + geometry.GuestOffset(layer, mip), &mip, layer});
    }
    counts.writeBackDispatches += detiler->DispatchSlices(commands, resource.tileMode, elementBytes, scratch->Handle(), destination, dispatches, true, geometry.thick, window);
    recorder.Keep(scratch);
}

bool SurfaceDetiler::recordThroughBuffer(Graphics::Recorder& recorder, VkCommandBuffer commands, VulkanSurface& surface, VkBuffer source, std::uint64_t base, std::uint32_t layers, std::string& reason) {
    const auto& resource = surface.Resource();
    const auto& geometry = surface.Geometry();
    const auto elementBytes = Graphics::BytesPerElement(resource.format);
    Graphics::DetileWindow window;
    window.pipeBankXor = resource.pipeBankXor;
    const auto blockWidth = std::max(Graphics::BlockWidth(resource.format), 1u);
    std::uint64_t total = 0;
    for (const auto& mip : geometry.mips) total = std::max(total, mip.linearOffset + mip.linearSize);
    const auto layerBytes = std::max<std::uint64_t>(geometry.sliceLinearBytes, total);
    std::vector<VkBufferImageCopy> regions;
    for (std::uint32_t level = 0; level < geometry.mips.size(); ++level) {
        const auto& mip = geometry.mips[level];
        if (mip.pitchBytes == 0u || mip.pitchBytes % elementBytes != 0u) {
            reason = "linear mip pitch";
            return false;
        }
        const auto rowTexels = mip.pitchBytes / elementBytes * blockWidth;
        for (std::uint32_t layer = 0; layer < layers; ++layer) {
            if (!geometry.HasLayer(level, layer)) continue;
            VkBufferImageCopy region{};
            region.bufferOffset = static_cast<std::uint64_t>(layer) * layerBytes + mip.linearOffset;
            region.bufferRowLength = rowTexels;
            region.bufferImageHeight = 0u;
            region.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, level, geometry.CopyLayer(layer), 1u};
            region.imageOffset = {0, 0, geometry.CopyDepth(layer)};
            region.imageExtent = {std::max(resource.width >> level, 1u), surface.Line() ? 1u : std::max(resource.height >> level, 1u), 1u};
            regions.push_back(region);
        }
    }
    auto scratch = acquireScratch(static_cast<std::size_t>(layerBytes * layers));
    std::vector<Graphics::SliceDispatch> dispatches;
    dispatches.reserve(regions.size());
    std::size_t index = 0;
    for (std::uint32_t level = 0; level < geometry.mips.size(); ++level) {
        const auto& mip = geometry.mips[level];
        for (std::uint32_t layer = 0; layer < layers; ++layer) {
            if (!geometry.HasLayer(level, layer)) continue;
            dispatches.push_back({base + geometry.GuestOffset(layer, mip), regions[index++].bufferOffset, &mip, layer});
        }
    }
    counts.dispatches += detiler->DispatchSlices(commands, resource.tileMode, elementBytes, source, scratch->Handle(), dispatches, false, geometry.thick, window);
    Graphics::RecordMemoryBarrier(context, commands, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT);
    const bool initialized = surface.Initialized();
    const bool optimal = surface.OptimalLayout();
    const VkImageLayout copyLayout = optimal ? VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL : VK_IMAGE_LAYOUT_GENERAL;
    const VkImageLayout postLayout = optimal ? VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL : VK_IMAGE_LAYOUT_GENERAL;
    if (optimal) {
        if (!initialized) surface.SetLayout(VK_IMAGE_LAYOUT_UNDEFINED);
        surface.EnsureLayout(commands, copyLayout);
    } else {
        const bool reused = initialized || surface.TakeRecycled();
        imageBarrier(context, commands, surface.Image(), initialized ? surface.CurrentLayout() : VK_IMAGE_LAYOUT_UNDEFINED, reused ? (VK_PIPELINE_STAGE_ALL_GRAPHICS_BIT | VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT) : VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, reused ? (VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT) : 0u, VK_ACCESS_TRANSFER_WRITE_BIT);
    }
    context.Resolved(&Graphics::DeviceFunctions::cmdCopyBufferToImage, "vkCmdCopyBufferToImage")(commands, scratch->Handle(), surface.Image(), copyLayout, static_cast<std::uint32_t>(regions.size()), regions.data());
    if (optimal) {
        surface.EnsureLayout(commands, postLayout);
    } else {
        imageBarrier(context, commands, surface.Image(), VK_IMAGE_LAYOUT_GENERAL, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_ALL_GRAPHICS_BIT | VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_TRANSFER_READ_BIT);
        surface.SetLayout(VK_IMAGE_LAYOUT_GENERAL);
    }
    recorder.Keep(scratch);
    return true;
}

bool SurfaceDetiler::WriteBack(Graphics::Recorder& recorder, const std::shared_ptr<Surface>& surface, std::string& reason) {
    auto* vulkan = dynamic_cast<VulkanSurface*>(surface->device.get());
    if (vulkan == nullptr) {
        reason = "record without a Vulkan image";
        return false;
    }
    if (vulkan->Samples() > 1u) {
        reason = "multisampled color needs per-sample write-back";
        return false;
    }
    if (vulkan->PendingClear()) {
        vulkan->FlushPendingClear(recorder.Commands());
        if (wbBatchDepth != 0u && wbBatchRecorder == &recorder) wbBatchPreEmitted = false;
    }
    if (!vulkan->Initialized() && !surface->gpuNewer) {
        reason = "record never filled";
        return false;
    }
    if (vulkan->CurrentLayout() == VK_IMAGE_LAYOUT_UNDEFINED) {
        reason = "record image layout undefined";
        return false;
    }
    if (vulkan->Compressed() && !vulkan->BlockStorage()) {
        reason = "block-compressed record";
        return false;
    }
    const auto& key = surface->key;
    RouteMemory::OwnedSpan span;
    if (!RouteMemory::ServeOwned(context, key.address, key.bytes, &span) || span.handle == 0u || key.address < span.origin) {
        static std::atomic<std::uint32_t> notes{0};
        if (notes.fetch_add(1, std::memory_order_relaxed) < 8u) std::fprintf(stderr, "[recode-images] write-back refused, memory not served: record 0x%llx+0x%llx %ux%u format %u (span handle %llu origin 0x%llx)\n", static_cast<unsigned long long>(key.address), static_cast<unsigned long long>(key.bytes), key.width, key.height, key.format, static_cast<unsigned long long>(span.handle), static_cast<unsigned long long>(span.origin));
        reason = "record memory not resident";
        return false;
    }
    const auto buffer = reinterpret_cast<VkBuffer>(static_cast<std::uintptr_t>(span.handle));
    const auto base = key.address - span.origin;
    const std::array<std::pair<std::uint64_t, std::uint64_t>, 1> all{{{key.address, key.address + key.bytes}}};
    return writeBackInPlace(recorder, surface, *vulkan, buffer, base, all, nullptr, reason);
}

bool SurfaceDetiler::writeBackInPlace(Graphics::Recorder& recorder, const std::shared_ptr<Surface>& surface, VulkanSurface& vulkan, VkBuffer buffer, std::uint64_t base, std::span<const std::pair<std::uint64_t, std::uint64_t>> spans, const std::vector<WriteBackPart>* parts, std::string& reason) {
    const auto& key = surface->key;
    const auto serial = recorder.OpenBatchSerial();
    if (serial != batch) {
        detiler->BeginBatch();
        batch = serial;
    }
    const auto commands = recorder.Commands();
    const bool batched = wbBatchDepth != 0u && wbBatchRecorder == &recorder;
    if (batched && wbBatchHasWrite && wbBatchSerial != serial) {
        wbBatchPreEmitted = false;
        wbBatchRanges.clear();
    }
    if (batched) wbBatchSerial = serial;
    std::uint32_t timing = Graphics::Recorder::NoTiming;
    if (batched) {
        if (wbBatchTiming == Graphics::Recorder::NoTiming) wbBatchTiming = recorder.BeginGpuTiming(DetileTimingKey);
    } else {
        timing = recorder.BeginGpuTiming(DetileTimingKey);
    }
    bool uploaded = false;
    if (RouteMemory::UploadsPendingBeside(std::array{std::pair{key.address, key.address + key.bytes}})) {
        std::vector<std::shared_ptr<void>> kept;
        if (RouteMemory::RecordPendingUploads(commands, kept) != 0u) {
            uploaded = true;
            for (auto& object : kept) recorder.Keep(std::move(object));
        }
    }
    const auto& resource = vulkan.Resource();
    const auto& geometry = vulkan.Geometry();
    const auto elementBytes = Graphics::BytesPerElement(resource.format);
    const auto layers = copyLayers(geometry);
    const bool throughBuf = !vulkan.SupportsStorage() || (vulkan.Compressed() && !vulkan.BlockStorage()) || vulkan.Line();
    const bool overlaps = batched && wbBatchHasWrite && std::ranges::any_of(spans, [&](const auto& span) { return batchOverlaps(span.first, span.second); });
    const bool needMem = !batched || !wbBatchPreEmitted || overlaps || uploaded;
    const VkPipelineStageFlags2 memSrcStage = !batched || !wbBatchPreEmitted ? writeBackWriters2(context) : (VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT);
    const VkPipelineStageFlags2 memDstStage = batched ? (VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT) : VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT;
    const VkAccessFlags2 memSrcAccess = !batched || !wbBatchPreEmitted ? (VK_ACCESS_2_TRANSFER_WRITE_BIT | VK_ACCESS_2_SHADER_WRITE_BIT | VK_ACCESS_2_SHADER_READ_BIT | VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT) : (VK_ACCESS_2_SHADER_WRITE_BIT | VK_ACCESS_2_TRANSFER_WRITE_BIT);
    const VkAccessFlags2 memDstAccess = batched ? (VK_ACCESS_2_SHADER_READ_BIT | VK_ACCESS_2_SHADER_WRITE_BIT | VK_ACCESS_2_TRANSFER_READ_BIT | VK_ACCESS_2_TRANSFER_WRITE_BIT) : VK_ACCESS_2_SHADER_WRITE_BIT;
    if (!throughBuf) {
        const VkImageLayout curLayout = vulkan.CurrentLayout();
        const bool skipImgBarrier = batched && wbBatchPreEmitted && !needMem && curLayout == VK_IMAGE_LAYOUT_GENERAL;
        if (!skipImgBarrier) {
            VkImageMemoryBarrier2 imgBarrier{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2};
            imgBarrier.srcStageMask = writeBackWriters2(context);
            imgBarrier.srcAccessMask = VK_ACCESS_2_SHADER_WRITE_BIT | VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_2_TRANSFER_WRITE_BIT;
            imgBarrier.dstStageMask = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT;
            imgBarrier.dstAccessMask = VK_ACCESS_2_SHADER_READ_BIT;
            imgBarrier.oldLayout = curLayout;
            imgBarrier.newLayout = VK_IMAGE_LAYOUT_GENERAL;
            imgBarrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            imgBarrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            imgBarrier.image = vulkan.Image();
            imgBarrier.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0u, VK_REMAINING_MIP_LEVELS, 0u, VK_REMAINING_ARRAY_LAYERS};
            emitWriteBackSync(commands, needMem ? memSrcStage : 0u, needMem ? memDstStage : 0u, needMem ? memSrcAccess : 0u, needMem ? memDstAccess : 0u, &imgBarrier);
            vulkan.SetLayout(VK_IMAGE_LAYOUT_GENERAL);
        }
    } else if (needMem) {
        emitWriteBackSync(commands, memSrcStage, memDstStage, memSrcAccess, memDstAccess);
    }
    if (batched) {
        if (overlaps) wbBatchRanges.clear();
        wbBatchPreEmitted = true;
    }
    Graphics::DetileWindow window;
    window.pipeBankXor = resource.pipeBankXor;
    try {
        if (parts != nullptr) {
            for (const auto& part : *parts) {
                const auto& mip = geometry.mips[part.level];
                detiler->DispatchImage(commands, resource.tileMode, elementBytes, buffer, base + geometry.GuestOffset(part.layer, mip), vulkan.StorageView(part.level, part.layer, elementBytes), mip, true, part.layer, part.window, geometry.thick);
                counts.writeBackDispatches++;
            }
        } else if (throughBuf) {
            writeBackThroughBuffer(recorder, commands, vulkan, buffer, base, layers);
        } else {
            for (std::uint32_t level = 0; level < geometry.mips.size(); ++level) {
                const auto& mip = geometry.mips[level];
                const std::uint32_t levelSlices = std::min(layers, vulkan.Slices(level));
                if (levelSlices > 1u) {
                    const std::uint32_t mipBlockDepth = (geometry.thick && !mip.gcnMicroTiled) ? std::max(geometry.blockDepth, 1u) : 1u;
                    const std::uint64_t slabStride = geometry.levelMajor ? mip.tiledSize : geometry.layerBytes;
                    if (detiler->DispatchImageSlices(commands, resource.tileMode, elementBytes, buffer, base + geometry.GuestOffset(0u, mip), slabStride, mipBlockDepth, vulkan.ArrayStorageView(level, elementBytes), mip, 0u, levelSlices, true, window, geometry.thick)) {
                        counts.writeBackDispatches++;
                        continue;
                    }
                }
                for (std::uint32_t layer = 0; layer < layers; ++layer) {
                    if (!geometry.HasLayer(level, layer)) continue;
                    detiler->DispatchImage(commands, resource.tileMode, elementBytes, buffer, base + geometry.GuestOffset(layer, mip), vulkan.StorageView(level, layer, elementBytes), mip, true, layer, window, geometry.thick);
                    counts.writeBackDispatches++;
                }
            }
        }
    } catch (const std::exception& error) {
        if (!batched) recorder.EndGpuTiming(timing);
        reason = std::string("write-back: ") + error.what();
        return false;
    }
    if (batched) {
        wbBatchHasWrite = true;
        for (const auto& [begin, end] : spans) noteBatchRange(begin, end);
    } else {
        emitWriteBackSync(commands, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, writeBackReaders2(context), VK_ACCESS_2_SHADER_WRITE_BIT, WriteBackCovered2);
        recorder.MarkCovered(WriteBackCovered);
        recorder.EndGpuTiming(timing);
    }
    recorder.Keep(surface);
    counts.writeBacks++;
    for (const auto& [begin, end] : spans) counts.writeBackBytes += end - begin;
    return true;
}

bool SurfaceDetiler::WriteBackRanges(Graphics::Recorder& recorder, const std::shared_ptr<Surface>& surface, std::span<const std::pair<std::uint64_t, std::uint64_t>> liveRanges, std::string& reason) {
    if (liveRanges.empty()) return true;
    const auto& key = surface->key;
    const auto recBegin = key.address;
    const auto recEnd = recBegin + key.bytes;
    std::vector<std::pair<std::uint64_t, std::uint64_t>> clamped;
    clamped.reserve(liveRanges.size());
    for (const auto& [begin, end] : liveRanges) {
        const auto lo = std::max(begin, recBegin);
        const auto hi = std::min(end, recEnd);
        if (lo < hi) clamped.emplace_back(lo, hi);
    }
    if (clamped.empty()) return true;
    if (clamped.size() == 1u && clamped[0].first == recBegin && clamped[0].second == recEnd) {
        return WriteBack(recorder, surface, reason);
    }
    auto* vulkan = dynamic_cast<VulkanSurface*>(surface->device.get());
    if (vulkan == nullptr) {
        reason = "record without a Vulkan image";
        return false;
    }
    if (vulkan->Samples() > 1u) {
        reason = "multisampled color needs per-sample write-back";
        return false;
    }
    if (vulkan->PendingClear()) {
        vulkan->FlushPendingClear(recorder.Commands());
        if (wbBatchDepth != 0u && wbBatchRecorder == &recorder) wbBatchPreEmitted = false;
    }
    if (!vulkan->Initialized() && !surface->gpuNewer) {
        reason = "record never filled";
        return false;
    }
    if (vulkan->CurrentLayout() == VK_IMAGE_LAYOUT_UNDEFINED) {
        reason = "record image layout undefined";
        return false;
    }
    if (vulkan->Compressed() && !vulkan->BlockStorage()) {
        reason = "block-compressed record";
        return false;
    }
    RouteMemory::OwnedSpan span;
    if (!RouteMemory::ServeOwned(context, key.address, key.bytes, &span) || span.handle == 0u || key.address < span.origin) {
        reason = "record memory not resident";
        return false;
    }
    const auto buffer = reinterpret_cast<VkBuffer>(static_cast<std::uintptr_t>(span.handle));
    const auto base = key.address - span.origin;
    if (vulkan->SupportsStorage() && (!vulkan->Compressed() || vulkan->BlockStorage()) && !vulkan->Line()) {
        auto spans = clamped;
        for (auto& [begin, end] : spans) {
            begin -= recBegin;
            end -= recBegin;
        }
        const auto& resource = vulkan->Resource();
        const auto& geometry = vulkan->Geometry();
        std::vector<WriteBackPart> parts;
        if (SplitWriteBack(geometry, resource.tileMode, Graphics::BytesPerElement(resource.format), copyLayers(geometry), resource.pipeBankXor, spans, parts)) {
            counts.writeBacksInPlace++;
            return parts.empty() || writeBackInPlace(recorder, surface, *vulkan, buffer, base, clamped, &parts, reason);
        }
    }
    counts.writeBacksStaged++;
    const auto serial = recorder.OpenBatchSerial();
    if (serial != batch) {
        detiler->BeginBatch();
        batch = serial;
    }
    const auto commands = recorder.Commands();
    const bool batched = wbBatchDepth != 0u && wbBatchRecorder == &recorder;
    if (batched && wbBatchHasWrite && wbBatchSerial != serial) {
        wbBatchPreEmitted = false;
        wbBatchRanges.clear();
    }
    if (batched) wbBatchSerial = serial;
    std::uint32_t timing = Graphics::Recorder::NoTiming;
    if (batched) {
        if (wbBatchTiming == Graphics::Recorder::NoTiming) wbBatchTiming = recorder.BeginGpuTiming(DetileTimingKey);
    } else {
        timing = recorder.BeginGpuTiming(DetileTimingKey);
    }
    bool uploaded = false;
    if (RouteMemory::UploadsPendingBeside(std::array{std::pair{key.address, key.address + key.bytes}})) {
        std::vector<std::shared_ptr<void>> kept;
        if (RouteMemory::RecordPendingUploads(commands, kept) != 0u) {
            uploaded = true;
            for (auto& object : kept) recorder.Keep(std::move(object));
        }
    }
    const auto& resource = vulkan->Resource();
    const auto& geometry = vulkan->Geometry();
    const auto stagingSize = static_cast<std::size_t>(std::max<std::uint64_t>(key.bytes, geometry.guestBytes));
    auto staging = acquireScratch(stagingSize);
    std::vector<VkBufferCopy> toStaging;
    std::vector<VkBufferCopy> toMirror;
    toStaging.reserve(clamped.size());
    toMirror.reserve(clamped.size());
    std::uint64_t copiedBytes = 0;
    bool overlaps = false;
    for (const auto& [lo, hi] : clamped) {
        const auto rel = lo - recBegin;
        const auto len = hi - lo;
        toStaging.push_back(VkBufferCopy{base + rel, rel, len});
        toMirror.push_back(VkBufferCopy{rel, base + rel, len});
        copiedBytes += len;
        if (batched && wbBatchHasWrite && batchOverlaps(lo, hi)) overlaps = true;
    }
    const auto copyBufferFn = context.Function<PFN_vkCmdCopyBuffer>("vkCmdCopyBuffer");
    const bool needStagePre = !batched || !wbBatchPreEmitted || overlaps || uploaded;
    if (needStagePre) {
        const VkPipelineStageFlags2 preStage = !batched || !wbBatchPreEmitted ? writeBackWriters2(context) : (VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT);
        const VkPipelineStageFlags2 preDstStage = batched ? (VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT) : VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT;
        const VkAccessFlags2 preAccess = !batched || !wbBatchPreEmitted ? (VK_ACCESS_2_TRANSFER_WRITE_BIT | VK_ACCESS_2_SHADER_WRITE_BIT | VK_ACCESS_2_SHADER_READ_BIT | VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT) : (VK_ACCESS_2_SHADER_WRITE_BIT | VK_ACCESS_2_TRANSFER_WRITE_BIT);
        const VkAccessFlags2 preDstAccess = batched ? (VK_ACCESS_2_SHADER_READ_BIT | VK_ACCESS_2_SHADER_WRITE_BIT | VK_ACCESS_2_TRANSFER_READ_BIT | VK_ACCESS_2_TRANSFER_WRITE_BIT) : (VK_ACCESS_2_TRANSFER_READ_BIT | VK_ACCESS_2_TRANSFER_WRITE_BIT);
        emitWriteBackSync(commands, preStage, preDstStage, preAccess, preDstAccess);
    }
    if (batched && overlaps) wbBatchRanges.clear();
    copyBufferFn(commands, buffer, staging->Handle(), static_cast<std::uint32_t>(toStaging.size()), toStaging.data());
    const bool throughBuf = !vulkan->SupportsStorage() || (vulkan->Compressed() && !vulkan->BlockStorage()) || vulkan->Line();
    if (!throughBuf) {
        VkImageMemoryBarrier2 imgBarrier{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2};
        imgBarrier.srcStageMask = writeBackWriters2(context);
        imgBarrier.srcAccessMask = VK_ACCESS_2_SHADER_WRITE_BIT | VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_2_TRANSFER_WRITE_BIT;
        imgBarrier.dstStageMask = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT;
        imgBarrier.dstAccessMask = VK_ACCESS_2_SHADER_READ_BIT;
        imgBarrier.oldLayout = vulkan->CurrentLayout();
        imgBarrier.newLayout = VK_IMAGE_LAYOUT_GENERAL;
        imgBarrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        imgBarrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        imgBarrier.image = vulkan->Image();
        imgBarrier.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0u, VK_REMAINING_MIP_LEVELS, 0u, VK_REMAINING_ARRAY_LAYERS};
        emitWriteBackSync(commands, VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT, VK_ACCESS_2_SHADER_READ_BIT | VK_ACCESS_2_SHADER_WRITE_BIT, &imgBarrier);
        vulkan->SetLayout(VK_IMAGE_LAYOUT_GENERAL);
    } else {
        emitWriteBackSync(commands, VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT, VK_ACCESS_2_SHADER_READ_BIT | VK_ACCESS_2_SHADER_WRITE_BIT);
    }
    if (batched) wbBatchPreEmitted = true;
    const auto elementBytes = Graphics::BytesPerElement(resource.format);
    const auto layers = copyLayers(geometry);
    Graphics::DetileWindow window;
    window.pipeBankXor = resource.pipeBankXor;
    try {
        if (throughBuf) {
            writeBackThroughBuffer(recorder, commands, *vulkan, staging->Handle(), 0u, layers);
        } else {
            for (std::uint32_t level = 0; level < geometry.mips.size(); ++level) {
                const auto& mip = geometry.mips[level];
                const std::uint32_t levelSlices = std::min(layers, vulkan->Slices(level));
                if (levelSlices > 1u) {
                    const std::uint32_t mipBlockDepth = (geometry.thick && !mip.gcnMicroTiled) ? std::max(geometry.blockDepth, 1u) : 1u;
                    const std::uint64_t slabStride = geometry.levelMajor ? mip.tiledSize : geometry.layerBytes;
                    if (detiler->DispatchImageSlices(commands, resource.tileMode, elementBytes, staging->Handle(), geometry.GuestOffset(0u, mip), slabStride, mipBlockDepth, vulkan->ArrayStorageView(level, elementBytes), mip, 0u, levelSlices, true, window, geometry.thick)) {
                        counts.writeBackDispatches++;
                        continue;
                    }
                }
                for (std::uint32_t layer = 0; layer < layers; ++layer) {
                    if (!geometry.HasLayer(level, layer)) continue;
                    detiler->DispatchImage(commands, resource.tileMode, elementBytes, staging->Handle(), geometry.GuestOffset(layer, mip), vulkan->StorageView(level, layer, elementBytes), mip, true, layer, window, geometry.thick);
                    counts.writeBackDispatches++;
                }
            }
        }
    } catch (const std::exception& error) {
        if (!batched) recorder.EndGpuTiming(timing);
        reason = std::string("write-back ranges: ") + error.what();
        return false;
    }
    emitWriteBackSync(commands, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT, VK_ACCESS_2_SHADER_WRITE_BIT, VK_ACCESS_2_TRANSFER_READ_BIT | VK_ACCESS_2_TRANSFER_WRITE_BIT);
    copyBufferFn(commands, staging->Handle(), buffer, static_cast<std::uint32_t>(toMirror.size()), toMirror.data());
    if (batched) {
        wbBatchHasWrite = true;
        for (const auto& [lo, hi] : clamped) noteBatchRange(lo, hi);
    } else {
        emitWriteBackSync(commands, VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT, writeBackReaders2(context), VK_ACCESS_2_TRANSFER_WRITE_BIT, WriteBackCovered2);
        recorder.MarkCovered(WriteBackCovered);
        recorder.EndGpuTiming(timing);
    }
    recorder.Keep(staging);
    recorder.Keep(surface);
    counts.writeBacks++;
    counts.writeBackBytes += copiedBytes;
    return true;
}

bool SurfaceDetiler::depthPlanes(const DepthRecord& record, VkImageAspectFlags aspectMask, std::vector<DepthPlane>& planes, std::uint64_t& stagingBytes, std::string& reason) {
    const auto& key = record.Key();
    if (key.samples > 1u) {
        reason = "multisampled depth needs per-sample transfer";
        return false;
    }
    const bool d32 = key.format == VK_FORMAT_D32_SFLOAT || key.format == VK_FORMAT_D32_SFLOAT_S8_UINT;
    const bool d16 = key.format == VK_FORMAT_D16_UNORM || key.format == VK_FORMAT_D16_UNORM_S8_UINT;
    const bool d24 = key.format == VK_FORMAT_D24_UNORM_S8_UINT || key.format == VK_FORMAT_X8_D24_UNORM_PACK32;
    if (!d32 && !(d16 || d24)) {
        reason = "depth format other than D32, D24 or D16";
        return false;
    }
    if (record.Swizzle() != Graphics::XorSwizzleMode(Graphics::TextureTileMode::kZ64KBX)) {
        reason = "depth plane outside the Z 64 KiB swizzle";
        return false;
    }
    if ((aspectMask & VK_IMAGE_ASPECT_DEPTH_BIT) != 0u && (record.Aspects() & VK_IMAGE_ASPECT_DEPTH_BIT) != 0u) planes.push_back({key.address, d16 ? 7u : d24 ? 20u : 22u, d16 ? 2u : 4u, VK_IMAGE_ASPECT_DEPTH_BIT});
    if ((aspectMask & VK_IMAGE_ASPECT_STENCIL_BIT) != 0u && key.stencilAddress != 0u && (record.Aspects() & VK_IMAGE_ASPECT_STENCIL_BIT) != 0u) planes.push_back({key.stencilAddress, 5u, 1u, VK_IMAGE_ASPECT_STENCIL_BIT});
    if (planes.empty()) {
        reason = "no matching depth or stencil plane";
        return false;
    }
    stagingBytes = 0;
    for (auto& plane : planes) {
        Graphics::GuestTextureResource resource{};
        resource.baseAddress = plane.address;
        resource.width = key.width;
        resource.height = key.height;
        resource.mipCount = 1;
        resource.allocatedMipCount = 1;
        resource.tileMode = Graphics::TextureTileMode::kZ64KBX;
        resource.dimension = Graphics::TextureDimension::k2D;
        resource.format = plane.format;
        resource.pipeBankXor = record.PipeBankXor();
        resource.dstSelX = 4;
        resource.dstSelY = 5;
        resource.dstSelZ = 6;
        resource.dstSelW = 7;
        plane.geometry = Graphics::DescribeSurface(resource);
        if (plane.geometry.mips.empty()) {
            reason = "depth plane layout";
            return false;
        }
        const auto& mip = plane.geometry.mips.front();
        if (mip.pitchBytes == 0u || mip.pitchBytes % plane.elementBytes != 0u) {
            reason = "depth plane pitch";
            return false;
        }
        RouteMemory::OwnedSpan span;
        if (!RouteMemory::ServeOwned(context, plane.address, plane.geometry.guestBytes, &span) || span.handle == 0u || plane.address < span.origin) {
            reason = "depth plane memory not resident";
            return false;
        }
        plane.buffer = reinterpret_cast<VkBuffer>(static_cast<std::uintptr_t>(span.handle));
        plane.base = plane.address - span.origin;
        plane.staged = stagingBytes;
        stagingBytes += (mip.linearOffset + mip.linearSize + 255u) & ~std::uint64_t{255u};
    }
    return true;
}

VkCommandBuffer SurfaceDetiler::depthCommands(Graphics::Recorder& recorder, std::span<const DepthPlane> planes) {
    const auto serial = recorder.OpenBatchSerial();
    if (serial != batch) {
        detiler->BeginBatch();
        batch = serial;
    }
    const auto commands = recorder.Commands();
    std::vector<std::pair<std::uint64_t, std::uint64_t>> touched;
    touched.reserve(planes.size());
    for (const auto& plane : planes) touched.emplace_back(plane.address, plane.address + plane.geometry.guestBytes);
    if (RouteMemory::UploadsPendingBeside(touched)) {
        std::vector<std::shared_ptr<void>> kept;
        if (RouteMemory::RecordPendingUploads(commands, kept) != 0u) {
            for (auto& object : kept) recorder.Keep(std::move(object));
        }
    }
    return commands;
}

bool SurfaceDetiler::SeedDepth(Graphics::Recorder& recorder, const std::shared_ptr<DepthRecord>& record, std::string& reason, VkImageAspectFlags aspectMask) {
    if (record->PendingClear()) record->FlushPendingClear(recorder.Commands());
    const auto& key = record->Key();
    const VkImageAspectFlags activeMask = record->Initialized() ? (record->Aspects() & aspectMask) : record->Aspects();
    std::vector<DepthPlane> planes;
    std::uint64_t stagingBytes = 0;
    if (!depthPlanes(*record, activeMask, planes, stagingBytes, reason)) return false;
    const auto commands = depthCommands(recorder, planes);
    const auto timing = recorder.BeginGpuTiming(DetileTimingKey);
    auto staging = acquireScratch(static_cast<std::size_t>(stagingBytes));
    Graphics::RecordMemoryBarrier(context, commands, VK_PIPELINE_STAGE_ALL_GRAPHICS_BIT | VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT | VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT);
    try {
        for (const auto& plane : planes) {
            const auto& mip = plane.geometry.mips.front();
            Graphics::DetileWindow window;
            window.pipeBankXor = record->PipeBankXor();
            detiler->Dispatch(commands, Graphics::TextureTileMode::kZ64KBX, plane.elementBytes, plane.buffer, plane.base + plane.geometry.GuestOffset(0u, mip), staging->Handle(), plane.staged + mip.linearOffset, mip, false, 0u, false, window);
            counts.dispatches++;
        }
    } catch (const std::exception& error) {
        recorder.EndGpuTiming(timing);
        reason = std::string("depth seed: ") + error.what();
        return false;
    }
    Graphics::RecordMemoryBarrier(context, commands, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT);
    const VkImageLayout copyLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    const VkImageLayout postLayout = record->Settled(VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL);
    const bool priorUse = record->Initialized() || record->TakeReusedImage();
    if (record->Initialized()) {
        record->EnsureLayout(commands, copyLayout);
    } else {
        VkImageMemoryBarrier2 barrier{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2};
        barrier.srcStageMask = priorUse ? VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT : VK_PIPELINE_STAGE_2_TOP_OF_PIPE_BIT;
        barrier.srcAccessMask = priorUse ? (VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT) : 0u;
        barrier.dstStageMask = VK_PIPELINE_STAGE_2_TRANSFER_BIT;
        barrier.dstAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT;
        barrier.oldLayout = record->Initialized() ? record->CurrentLayout() : VK_IMAGE_LAYOUT_UNDEFINED;
        barrier.newLayout = copyLayout;
        barrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        barrier.image = record->Image();
        barrier.subresourceRange = {record->Initialized() ? activeMask : record->Aspects(), 0u, 1u, 0u, 1u};
        Sync2::RecordImageBarrier(context, commands, barrier);
        record->SetLayout(copyLayout);
    }
    for (const auto& plane : planes) {
        const auto& mip = plane.geometry.mips.front();
        VkBufferImageCopy copy{};
        copy.bufferOffset = plane.staged + mip.linearOffset;
        copy.bufferRowLength = mip.pitchBytes / plane.elementBytes;
        copy.imageSubresource = {static_cast<VkImageAspectFlags>(plane.aspect), 0u, 0u, 1u};
        copy.imageExtent = {std::max(key.width, 1u), std::max(key.height, 1u), 1u};
        context.Function<PFN_vkCmdCopyBufferToImage>("vkCmdCopyBufferToImage")(commands, staging->Handle(), record->Image(), copyLayout, 1, &copy);
    }
    record->EnsureLayout(commands, postLayout);
    recorder.EndGpuTiming(timing);
    recorder.Keep(staging);
    recorder.Keep(record);
    record->SetInitialized();
    counts.depthSeeds++;
    return true;
}

bool SurfaceDetiler::WriteBackDepth(Graphics::Recorder& recorder, const std::shared_ptr<DepthRecord>& record, std::vector<std::pair<std::uint64_t, std::uint64_t>>& written, std::string& reason, VkImageAspectFlags aspectMask) {
    if (record->PendingClear()) record->FlushPendingClear(recorder.Commands());
    const auto& key = record->Key();
    const VkImageAspectFlags activeMask = record->Aspects() & aspectMask;
    std::vector<DepthPlane> planes;
    std::uint64_t stagingBytes = 0;
    if (!depthPlanes(*record, activeMask, planes, stagingBytes, reason)) return false;
    const auto commands = depthCommands(recorder, planes);
    const auto timing = recorder.BeginGpuTiming(DetileTimingKey);
    auto staging = acquireScratch(static_cast<std::size_t>(stagingBytes));
    const VkImageLayout savedLayout = record->CurrentLayout();
    const VkImageLayout srcLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
    record->EnsureLayout(commands, srcLayout);
    for (const auto& plane : planes) {
        const auto& mip = plane.geometry.mips.front();
        VkBufferImageCopy copy{};
        copy.bufferOffset = plane.staged + mip.linearOffset;
        copy.bufferRowLength = mip.pitchBytes / plane.elementBytes;
        copy.imageSubresource = {static_cast<VkImageAspectFlags>(plane.aspect), 0u, 0u, 1u};
        copy.imageExtent = {std::max(key.width, 1u), std::max(key.height, 1u), 1u};
        context.Function<PFN_vkCmdCopyImageToBuffer>("vkCmdCopyImageToBuffer")(commands, record->Image(), srcLayout, staging->Handle(), 1, &copy);
    }
    record->EnsureLayout(commands, savedLayout != VK_IMAGE_LAYOUT_UNDEFINED ? savedLayout : record->Settled(VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL));
    Graphics::RecordMemoryBarrier(context, commands, VK_PIPELINE_STAGE_TRANSFER_BIT | VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_ALL_GRAPHICS_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT | VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_SHADER_READ_BIT, VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT);
    try {
        for (const auto& plane : planes) {
            const auto& mip = plane.geometry.mips.front();
            Graphics::DetileWindow window;
            window.pipeBankXor = record->PipeBankXor();
            detiler->Dispatch(commands, Graphics::TextureTileMode::kZ64KBX, plane.elementBytes, staging->Handle(), plane.staged + mip.linearOffset, plane.buffer, plane.base + plane.geometry.GuestOffset(0u, mip), mip, true, 0u, false, window);
            counts.writeBackDispatches++;
            written.emplace_back(plane.address, plane.geometry.guestBytes);
        }
    } catch (const std::exception& error) {
        recorder.EndGpuTiming(timing);
        reason = std::string("depth write-back: ") + error.what();
        return false;
    }
    constexpr VkAccessFlags writeBackCovered = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_UNIFORM_READ_BIT | VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT | VK_ACCESS_INDIRECT_COMMAND_READ_BIT | VK_ACCESS_VERTEX_ATTRIBUTE_READ_BIT | VK_ACCESS_INDEX_READ_BIT;
    Graphics::RecordMemoryBarrier(context, commands, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, writeBackReaders(context), VK_ACCESS_SHADER_WRITE_BIT, writeBackCovered);
    recorder.MarkCovered(writeBackCovered);
    recorder.EndGpuTiming(timing);
    recorder.Keep(staging);
    recorder.Keep(record);
    counts.depthWriteBacks++;
    return true;
}

DetileCounts SurfaceDetiler::TakeCounts() {
    const auto taken = counts;
    counts = {};
    return taken;
}

}
