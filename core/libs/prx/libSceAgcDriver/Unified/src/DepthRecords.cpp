#include "prx/libSceAgcDriver/Unified/include/DepthExpand.hpp"
#include "prx/libSceAgcDriver/Unified/include/DepthRecords.hpp"
#include "prx/libSceAgcDriver/Unified/include/Images.hpp"
#include "prx/libSceAgcDriver/Graphics/include/DepthSurface.hpp"
#include "prx/libSceAgcDriver/Graphics/include/TextureTiling.hpp"
#include "prx/libSceAgcDriver/Unified/include/PageTable.hpp"
#include "prx/libSceAgcDriver/Unified/include/Protector.hpp"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <mutex>
#include <optional>
#include <string_view>
#include <tuple>
#include <vector>

namespace AgcDriver::Unified::Images {

namespace {

bool hasStencil(VkFormat format) {
    return format == VK_FORMAT_D32_SFLOAT_S8_UINT || format == VK_FORMAT_D24_UNORM_S8_UINT || format == VK_FORMAT_D16_UNORM_S8_UINT || format == VK_FORMAT_S8_UINT;
}

bool hasDepth(VkFormat format) {
    return format != VK_FORMAT_S8_UINT;
}

std::uint64_t alignUp(std::uint64_t value, std::uint64_t alignment) {
    return (value + alignment - 1u) & ~(alignment - 1u);
}

std::uint64_t planeBytes(const DepthKey& key, std::uint32_t swizzle = Graphics::XorSwizzleMode(Graphics::TextureTileMode::kZ64KBX)) {
    if (key.width == 0u || key.height == 0u) return 0u;
    const std::uint64_t texel = key.format == VK_FORMAT_D16_UNORM || key.format == VK_FORMAT_D16_UNORM_S8_UINT ? 2u : 4u;
    const std::uint64_t sampleCount = std::max(key.samples, 1u);
    if (swizzle == Graphics::XorSwizzleMode(Graphics::TextureTileMode::kZ64KBX)) {
        if (sampleCount > 1u) return Graphics::MultisampledDepthBytes_nid_no_patch({key.width, key.height}, static_cast<std::uint32_t>(texel), key.samples);
        const std::uint64_t tileWidth = texel == 2u ? 256u : 128u;
        const std::uint64_t tileHeight = 128u;
        return alignUp(key.width, tileWidth) * alignUp(key.height, tileHeight) * texel;
    }
    return static_cast<std::uint64_t>(key.width) * key.height * texel * sampleCount;
}

std::uint64_t stencilBytes(const DepthKey& key, std::uint32_t swizzle = Graphics::XorSwizzleMode(Graphics::TextureTileMode::kZ64KBX)) {
    if (key.width == 0u || key.height == 0u) return 0u;
    const std::uint64_t sampleCount = std::max(key.samples, 1u);
    if (swizzle == Graphics::XorSwizzleMode(Graphics::TextureTileMode::kZ64KBX)) {
        if (sampleCount > 1u) return Graphics::MultisampledDepthBytes_nid_no_patch({key.width, key.height}, 1u, key.samples);
        return alignUp(key.width, 256u) * alignUp(key.height, 256u);
    }
    return static_cast<std::uint64_t>(key.width) * key.height * sampleCount;
}

VkSampleCountFlagBits sampleCountFlag(std::uint32_t samples) {
    switch (samples) {
        case 2: return VK_SAMPLE_COUNT_2_BIT;
        case 4: return VK_SAMPLE_COUNT_4_BIT;
        case 8: return VK_SAMPLE_COUNT_8_BIT;
        default: return VK_SAMPLE_COUNT_1_BIT;
    }
}

}

namespace {

struct SpareDepthImage {
    VkDevice device = VK_NULL_HANDLE;
    VkFormat format = VK_FORMAT_UNDEFINED;
    std::uint32_t width = 0;
    std::uint32_t height = 0;
    std::uint32_t samples = 1;
    VkImage image = VK_NULL_HANDLE;
    VkDeviceMemory memory = VK_NULL_HANDLE;
    VkImageView view = VK_NULL_HANDLE;
    VkImageView depthView = VK_NULL_HANDLE;
    VkImageView arrayView = VK_NULL_HANDLE;
    VkImageView stencilView = VK_NULL_HANDLE;
    VkDeviceSize bytes = 0;
    std::shared_ptr<ImagePool> pool;
    PooledMemory pooled{};
    PFN_vkDestroyImageView destroyView = nullptr;
    PFN_vkDestroyImage destroyImage = nullptr;
    PFN_vkFreeMemory freeMemory = nullptr;
};

void destroySpareDepthImage(const SpareDepthImage& spare) {
    if (spare.destroyView != nullptr) {
        if (spare.depthView != VK_NULL_HANDLE) spare.destroyView(spare.device, spare.depthView, nullptr);
        if (spare.arrayView != VK_NULL_HANDLE) spare.destroyView(spare.device, spare.arrayView, nullptr);
        if (spare.stencilView != VK_NULL_HANDLE) spare.destroyView(spare.device, spare.stencilView, nullptr);
        if (spare.view != VK_NULL_HANDLE) spare.destroyView(spare.device, spare.view, nullptr);
    }
    if (spare.destroyImage != nullptr && spare.image != VK_NULL_HANDLE) spare.destroyImage(spare.device, spare.image, nullptr);
    if (spare.freeMemory != nullptr && spare.memory != VK_NULL_HANDLE) spare.freeMemory(spare.device, spare.memory, nullptr);
    if (spare.pool != nullptr) spare.pool->Free(spare.pooled);
}

std::atomic<std::uint64_t> liveDepthBytes{0};

struct SpareDepthImages {
    std::mutex mutex;
    std::vector<SpareDepthImage> spares;
    std::atomic<std::uint64_t> reused{0};
};

constexpr std::size_t SpareDepthLimit = 32;
constexpr VkDeviceSize DepthPooledLimitBytes = VkDeviceSize{32} << 20u;

SpareDepthImages& spareDepthImages() {
    static auto* spares = new SpareDepthImages;
    return *spares;
}

std::optional<SpareDepthImage> takeSpareDepthImage(VkDevice device, const DepthKey& key) {
    const auto width = std::max(key.width, 1u);
    const auto height = std::max(key.height, 1u);
    const auto samples = std::max(key.samples, 1u);
    auto& shared = spareDepthImages();
    std::lock_guard lock(shared.mutex);
    for (std::size_t i = shared.spares.size(); i-- > 0;) {
        const auto& s = shared.spares[i];
        if (s.device == device && s.format == key.format && s.width == width && s.height == height && s.samples == samples) {
            auto spare = std::move(shared.spares[i]);
            shared.spares.erase(shared.spares.begin() + static_cast<std::ptrdiff_t>(i));
            shared.reused.fetch_add(1, std::memory_order_relaxed);
            return spare;
        }
    }
    return std::nullopt;
}

bool keepSpareDepthImage(SpareDepthImage spare) {
    std::optional<SpareDepthImage> evicted;
    {
        auto& shared = spareDepthImages();
        std::lock_guard lock(shared.mutex);
        if (shared.spares.size() >= SpareDepthLimit) {
            evicted = std::move(shared.spares.front());
            shared.spares.erase(shared.spares.begin());
        }
        shared.spares.push_back(std::move(spare));
    }
    if (evicted.has_value()) destroySpareDepthImage(*evicted);
    return true;
}

struct SpareDepthArray {
    VkDevice device = VK_NULL_HANDLE;
    VkFormat format = VK_FORMAT_UNDEFINED;
    std::uint32_t width = 0;
    std::uint32_t height = 0;
    std::uint32_t layers = 0;
    VkImage image = VK_NULL_HANDLE;
    VkDeviceMemory memory = VK_NULL_HANDLE;
    VkImageView view = VK_NULL_HANDLE;
    VkDeviceSize bytes = 0;
    PFN_vkDestroyImageView destroyView = nullptr;
    PFN_vkDestroyImage destroyImage = nullptr;
    PFN_vkFreeMemory freeMemory = nullptr;
};

struct SpareDepthArrays {
    std::mutex mutex;
    std::vector<SpareDepthArray> spares;
    VkDeviceSize bytes = 0;
    std::atomic<std::uint64_t> made{0};
    std::atomic<std::uint64_t> reused{0};
};

constexpr std::size_t SpareArrayLimit = 48;
constexpr VkDeviceSize SpareArrayBytes = VkDeviceSize{96} << 20u;

SpareDepthArrays& spareDepthArrays() {
    static auto* spares = new SpareDepthArrays;
    return *spares;
}

std::optional<SpareDepthArray> takeSpareDepthArray(VkDevice device, VkFormat format, std::uint32_t width, std::uint32_t height, std::uint32_t layers) {
    auto& shared = spareDepthArrays();
    shared.made.fetch_add(1, std::memory_order_relaxed);
    std::lock_guard lock(shared.mutex);
    for (std::size_t i = shared.spares.size(); i-- > 0;) {
        const auto& spare = shared.spares[i];
        if (spare.device != device || spare.format != format || spare.width != width || spare.height != height || spare.layers != layers) continue;
        const auto taken = spare;
        shared.spares.erase(shared.spares.begin() + static_cast<std::ptrdiff_t>(i));
        shared.bytes -= taken.bytes;
        shared.reused.fetch_add(1, std::memory_order_relaxed);
        return taken;
    }
    return std::nullopt;
}

bool keepSpareDepthArray(const SpareDepthArray& spare) {
    if (spare.bytes > SpareArrayBytes / 4u) return false;
    const bool crowded = CurrentVideoPressure() != VideoPressure::None;
    std::vector<SpareDepthArray> evicted;
    {
        auto& shared = spareDepthArrays();
        std::lock_guard lock(shared.mutex);
        if (!crowded) {
            shared.spares.push_back(spare);
            shared.bytes += spare.bytes;
        }
        while (!shared.spares.empty() && (crowded || shared.spares.size() > SpareArrayLimit || shared.bytes > SpareArrayBytes)) {
            shared.bytes -= shared.spares.front().bytes;
            evicted.push_back(shared.spares.front());
            shared.spares.erase(shared.spares.begin());
        }
    }
    for (const auto& old : evicted) {
        old.destroyView(old.device, old.view, nullptr);
        old.destroyImage(old.device, old.image, nullptr);
        old.freeMemory(old.device, old.memory, nullptr);
    }
    return !crowded;
}

}

std::uint64_t ReusedDepthImages() {
    return spareDepthImages().reused.load(std::memory_order_relaxed);
}

std::uint64_t DepthArraysMade() {
    return spareDepthArrays().made.load(std::memory_order_relaxed);
}

std::uint64_t ReusedDepthArrays() {
    return spareDepthArrays().reused.load(std::memory_order_relaxed);
}

std::uint64_t LiveDepthBytes() {
    return liveDepthBytes.load(std::memory_order_relaxed);
}

DepthRecord::DepthRecord(const Graphics::Context& context, const DepthKey& key) : device(context.device), key(key), oneLayout(context.oneImageLayout) {
    createView = context.Function<PFN_vkCreateImageView>("vkCreateImageView");
    destroyView = context.Function<PFN_vkDestroyImageView>("vkDestroyImageView");
    destroyImage = context.Function<PFN_vkDestroyImage>("vkDestroyImage");
    freeMemory = context.Function<PFN_vkFreeMemory>("vkFreeMemory");
    pipelineBarrier = context.Function<PFN_vkCmdPipelineBarrier>("vkCmdPipelineBarrier");
    if (context.synchronization2) pipelineBarrier2 = context.Resolved(&Graphics::DeviceFunctions::cmdPipelineBarrier2, "vkCmdPipelineBarrier2KHR");
    clearImage = context.Function<PFN_vkCmdClearDepthStencilImage>("vkCmdClearDepthStencilImage");
    aspects = (hasDepth(key.format) ? VK_IMAGE_ASPECT_DEPTH_BIT : 0u) | (hasStencil(key.format) ? VK_IMAGE_ASPECT_STENCIL_BIT : 0u);
    if (const auto spare = takeSpareDepthImage(device, key)) {
        image = spare->image;
        memory = spare->memory;
        view = spare->view;
        depthView = spare->depthView;
        arrayView = spare->arrayView;
        stencilView = spare->stencilView;
        allocatedBytes = spare->bytes;
        pool = spare->pool;
        pooled = spare->pooled;
        reusedImage = true;
        liveDepthBytes.fetch_add(allocatedBytes, std::memory_order_relaxed);
        return;
    }
    VkImageCreateInfo info{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    info.imageType = VK_IMAGE_TYPE_2D;
    info.format = key.format;
    info.extent = {std::max(key.width, 1u), std::max(key.height, 1u), 1u};
    info.mipLevels = 1;
    info.arrayLayers = 1;
    info.samples = sampleCountFlag(key.samples);
    info.tiling = VK_IMAGE_TILING_OPTIMAL;
    info.usage = VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    info.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    info.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    Graphics::Check(context.Function<PFN_vkCreateImage>("vkCreateImage")(context.device, &info, nullptr, &image), "vkCreateImage recode depth record");
    VkMemoryRequirements requirements{};
    context.Function<PFN_vkGetImageMemoryRequirements>("vkGetImageMemoryRequirements")(context.device, image, &requirements);
    const auto memoryType = context.MemoryType(requirements.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    VkResult allocated = VK_SUCCESS;
    pool = PoolFor(context);
    allocated = pool->Allocate(requirements, memoryType, pooled, DepthPooledLimitBytes);
    if (allocated != VK_SUCCESS) {
        context.Function<PFN_vkDestroyImage>("vkDestroyImage")(context.device, image, nullptr);
        image = VK_NULL_HANDLE;
        pool.reset();
        Graphics::Check(allocated, "vkAllocateMemory recode depth record");
    }
    allocatedBytes = requirements.size;
    liveDepthBytes.fetch_add(allocatedBytes, std::memory_order_relaxed);
    const auto boundMemory = pool != nullptr ? pooled.memory : memory;
    const auto boundOffset = pool != nullptr ? pooled.offset : VkDeviceSize{0};
    Graphics::Check(context.Function<PFN_vkBindImageMemory>("vkBindImageMemory")(context.device, image, boundMemory, boundOffset), "vkBindImageMemory recode depth record");
    VkImageViewCreateInfo viewInfo{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
    viewInfo.image = image;
    viewInfo.viewType = VK_IMAGE_VIEW_TYPE_2D;
    viewInfo.format = key.format;
    viewInfo.subresourceRange = {aspects, 0u, 1u, 0u, 1u};
    Graphics::Check(createView(device, &viewInfo, nullptr, &view), "vkCreateImageView recode depth record");
}

DepthRecord::~DepthRecord() {
    liveDepthBytes.fetch_sub(allocatedBytes, std::memory_order_relaxed);
    if (image != VK_NULL_HANDLE && (memory != VK_NULL_HANDLE || pool != nullptr) && view != VK_NULL_HANDLE && keepSpareDepthImage({device, key.format, std::max(key.width, 1u), std::max(key.height, 1u), std::max(key.samples, 1u), image, memory, view, depthView, arrayView, stencilView, allocatedBytes, std::move(pool), pooled, destroyView, destroyImage, freeMemory})) return;
    if (depthView != VK_NULL_HANDLE) destroyView(device, depthView, nullptr);
    if (arrayView != VK_NULL_HANDLE) destroyView(device, arrayView, nullptr);
    if (stencilView != VK_NULL_HANDLE) destroyView(device, stencilView, nullptr);
    if (view != VK_NULL_HANDLE) destroyView(device, view, nullptr);
    if (image != VK_NULL_HANDLE) destroyImage(device, image, nullptr);
    if (memory != VK_NULL_HANDLE) freeMemory(device, memory, nullptr);
    if (pool != nullptr) pool->Free(pooled);
}

namespace {

void recordImageBarrier(PFN_vkCmdPipelineBarrier legacyFn, PFN_vkCmdPipelineBarrier2KHR sync2Fn, VkCommandBuffer commands, const VkImageMemoryBarrier2& barrier) {
    if (sync2Fn != nullptr) {
        VkDependencyInfo info{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
        info.imageMemoryBarrierCount = 1u;
        info.pImageMemoryBarriers = &barrier;
        sync2Fn(commands, &info);
        return;
    }
    VkImageMemoryBarrier legacy{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
    legacy.srcAccessMask = static_cast<VkAccessFlags>(barrier.srcAccessMask);
    legacy.dstAccessMask = static_cast<VkAccessFlags>(barrier.dstAccessMask);
    legacy.oldLayout = barrier.oldLayout;
    legacy.newLayout = barrier.newLayout;
    legacy.srcQueueFamilyIndex = barrier.srcQueueFamilyIndex;
    legacy.dstQueueFamilyIndex = barrier.dstQueueFamilyIndex;
    legacy.image = barrier.image;
    legacy.subresourceRange = barrier.subresourceRange;
    legacyFn(commands, static_cast<VkPipelineStageFlags>(barrier.srcStageMask), static_cast<VkPipelineStageFlags>(barrier.dstStageMask), 0, 0, nullptr, 0, nullptr, 1, &legacy);
}

void depthLayoutSync(VkImageLayout layout, VkPipelineStageFlags& stages, VkAccessFlags& access) {
    switch (layout) {
        case VK_IMAGE_LAYOUT_UNDEFINED:
            stages = VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT;
            access = 0u;
            break;
        case VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL:
            stages = VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT;
            access = VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
            break;
        case VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL:
            stages = VK_PIPELINE_STAGE_ALL_GRAPHICS_BIT | VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT;
            access = VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_SHADER_READ_BIT;
            break;
        case VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL:
            stages = VK_PIPELINE_STAGE_TRANSFER_BIT;
            access = VK_ACCESS_TRANSFER_WRITE_BIT;
            break;
        case VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL:
            stages = VK_PIPELINE_STAGE_TRANSFER_BIT;
            access = VK_ACCESS_TRANSFER_READ_BIT;
            break;
        default:
            stages = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
            access = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
            break;
    }
}

}

void DepthRecord::EnsureLayout(VkCommandBuffer commands, VkImageLayout target) {
    if (currentLayout == target) return;
    VkPipelineStageFlags srcStage = VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT;
    VkAccessFlags srcAccess = 0u;
    VkPipelineStageFlags dstStage = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
    VkAccessFlags dstAccess = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
    depthLayoutSync(currentLayout, srcStage, srcAccess);
    if (currentLayout == VK_IMAGE_LAYOUT_UNDEFINED && (reusedImage || pendingPriorUse)) {
        srcStage = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
        srcAccess = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
        reusedImage = false;
        pendingPriorUse = false;
    }
    depthLayoutSync(target, dstStage, dstAccess);
    VkImageMemoryBarrier2 barrier{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2};
    barrier.srcStageMask = srcStage;
    barrier.srcAccessMask = srcAccess;
    barrier.dstStageMask = dstStage;
    barrier.dstAccessMask = dstAccess;
    barrier.oldLayout = currentLayout;
    barrier.newLayout = target;
    barrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    barrier.image = image;
    barrier.subresourceRange = {aspects, 0u, 1u, 0u, 1u};
    recordImageBarrier(pipelineBarrier, pipelineBarrier2, commands, barrier);
    currentLayout = target;
}

void DepthRecord::Initialize(VkCommandBuffer commands, float clearDepth, std::uint8_t clearStencil) {
    pendingClear = false;
    const bool priorUse = initialized || reusedImage;
    const VkImageLayout clearLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    const VkImageLayout finalLayout = Settled(VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL);
    VkImageMemoryBarrier2 barrier{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2};
    barrier.srcStageMask = priorUse ? VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT : VK_PIPELINE_STAGE_2_TOP_OF_PIPE_BIT;
    barrier.srcAccessMask = priorUse ? (VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT) : 0u;
    barrier.dstStageMask = VK_PIPELINE_STAGE_2_TRANSFER_BIT;
    barrier.dstAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT;
    barrier.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    barrier.newLayout = clearLayout;
    barrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    barrier.image = image;
    barrier.subresourceRange = {aspects, 0u, 1u, 0u, 1u};
    recordImageBarrier(pipelineBarrier, pipelineBarrier2, commands, barrier);
    const VkClearDepthStencilValue value{clearDepth, clearStencil};
    const VkImageSubresourceRange range{aspects, 0u, 1u, 0u, 1u};
    clearImage(commands, image, clearLayout, &value, 1, &range);
    barrier.srcStageMask = VK_PIPELINE_STAGE_2_TRANSFER_BIT;
    barrier.srcAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT;
    VkPipelineStageFlags nextStages = 0u;
    VkAccessFlags nextAccess = 0u;
    depthLayoutSync(finalLayout, nextStages, nextAccess);
    barrier.dstStageMask = nextStages;
    barrier.dstAccessMask = nextAccess;
    barrier.oldLayout = clearLayout;
    barrier.newLayout = finalLayout;
    recordImageBarrier(pipelineBarrier, pipelineBarrier2, commands, barrier);
    currentLayout = finalLayout;
    SetInitialized();
    reusedImage = false;
    writtenAspects.store(0u, std::memory_order_release);
    bumpSerial();
}

void DepthRecord::TransitionForAttachmentClear(VkCommandBuffer commands, VkImageLayout requestedLayout) {
    const bool priorUse = pendingPriorUse || reusedImage;
    const VkImageLayout targetLayout = requestedLayout != VK_IMAGE_LAYOUT_UNDEFINED ? requestedLayout : Settled(VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL);
    VkImageMemoryBarrier2 barrier{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2};
    barrier.srcStageMask = priorUse ? VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT : VK_PIPELINE_STAGE_2_TOP_OF_PIPE_BIT;
    barrier.srcAccessMask = priorUse ? (VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT) : 0u;
    barrier.dstStageMask = VK_PIPELINE_STAGE_2_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_2_LATE_FRAGMENT_TESTS_BIT;
    barrier.dstAccessMask = VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
    barrier.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    barrier.newLayout = targetLayout;
    barrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    barrier.image = image;
    barrier.subresourceRange = {aspects, 0u, 1u, 0u, 1u};
    recordImageBarrier(pipelineBarrier, pipelineBarrier2, commands, barrier);
    currentLayout = targetLayout;
    pendingPriorUse = false;
    reusedImage = false;
}

void DepthRecord::FlushPendingClear(VkCommandBuffer commands) {
    if (!pendingClear) return;
    pendingClear = false;
    const bool priorUse = pendingPriorUse || reusedImage;
    pendingPriorUse = false;
    reusedImage = false;
    const VkImageLayout clearLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    const VkImageLayout finalLayout = Settled(VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL);
    VkImageMemoryBarrier2 barrier{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2};
    barrier.srcStageMask = priorUse ? VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT : VK_PIPELINE_STAGE_2_TOP_OF_PIPE_BIT;
    barrier.srcAccessMask = priorUse ? (VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT) : 0u;
    barrier.dstStageMask = VK_PIPELINE_STAGE_2_TRANSFER_BIT;
    barrier.dstAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT;
    barrier.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    barrier.newLayout = clearLayout;
    barrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    barrier.image = image;
    barrier.subresourceRange = {aspects, 0u, 1u, 0u, 1u};
    recordImageBarrier(pipelineBarrier, pipelineBarrier2, commands, barrier);
    const VkClearDepthStencilValue value{pendingClearDepth, pendingClearStencil};
    const VkImageSubresourceRange range{aspects, 0u, 1u, 0u, 1u};
    clearImage(commands, image, clearLayout, &value, 1, &range);
    barrier.srcStageMask = VK_PIPELINE_STAGE_2_TRANSFER_BIT;
    barrier.srcAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT;
    VkPipelineStageFlags nextStages = 0u;
    VkAccessFlags nextAccess = 0u;
    depthLayoutSync(finalLayout, nextStages, nextAccess);
    barrier.dstStageMask = nextStages;
    barrier.dstAccessMask = nextAccess;
    barrier.oldLayout = clearLayout;
    barrier.newLayout = finalLayout;
    recordImageBarrier(pipelineBarrier, pipelineBarrier2, commands, barrier);
    currentLayout = finalLayout;
}

std::uint64_t DepthRecord::PlaneBytes() const {
    return planeBytes(key, swizzle);
}

std::uint64_t DepthRecord::StencilBytes() const {
    return stencilBytes(key, swizzle);
}

VkImageView DepthRecord::SampledArrayView() {
    if (arrayView != VK_NULL_HANDLE || (aspects & VK_IMAGE_ASPECT_DEPTH_BIT) == 0u) return arrayView;
    VkImageViewCreateInfo viewInfo{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
    viewInfo.image = image;
    viewInfo.viewType = VK_IMAGE_VIEW_TYPE_2D_ARRAY;
    viewInfo.format = key.format;
    viewInfo.subresourceRange = {VK_IMAGE_ASPECT_DEPTH_BIT, 0u, 1u, 0u, 1u};
    Graphics::Check(createView(device, &viewInfo, nullptr, &arrayView), "vkCreateImageView recode depth record array view");
    return arrayView;
}

VkImageView DepthRecord::SampledView(bool stencil) {
    auto& made = stencil ? stencilView : depthView;
    const VkImageAspectFlags aspect = stencil ? VK_IMAGE_ASPECT_STENCIL_BIT : VK_IMAGE_ASPECT_DEPTH_BIT;
    if (made != VK_NULL_HANDLE || (aspects & aspect) == 0u) return made;
    VkImageViewCreateInfo viewInfo{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
    viewInfo.image = image;
    viewInfo.viewType = VK_IMAGE_VIEW_TYPE_2D;
    viewInfo.format = key.format;
    viewInfo.subresourceRange = {aspect, 0u, 1u, 0u, 1u};
    Graphics::Check(createView(device, &viewInfo, nullptr, &made), "vkCreateImageView recode depth record sampled view");
    return made;
}

DepthArray::DepthArray(const Graphics::Context& context, VkFormat format, std::uint32_t width, std::uint32_t height, std::uint32_t layers) : device(context.device), format(format), width(width), height(height), layers(layers) {
    destroyView = context.Function<PFN_vkDestroyImageView>("vkDestroyImageView");
    destroyImage = context.Function<PFN_vkDestroyImage>("vkDestroyImage");
    freeMemory = context.Function<PFN_vkFreeMemory>("vkFreeMemory");
    pipelineBarrier = context.Function<PFN_vkCmdPipelineBarrier>("vkCmdPipelineBarrier");
    if (context.synchronization2) pipelineBarrier2 = context.Resolved(&Graphics::DeviceFunctions::cmdPipelineBarrier2, "vkCmdPipelineBarrier2KHR");
    copyImage = context.Function<PFN_vkCmdCopyImage>("vkCmdCopyImage");
    clearImage = context.Function<PFN_vkCmdClearDepthStencilImage>("vkCmdClearDepthStencilImage");
    if (const auto spare = takeSpareDepthArray(device, format, width, height, layers)) {
        image = spare->image;
        memory = spare->memory;
        view = spare->view;
        allocatedBytes = spare->bytes;
        return;
    }
    VkImageCreateInfo info{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    info.imageType = VK_IMAGE_TYPE_2D;
    info.format = format;
    info.extent = {std::max(width, 1u), std::max(height, 1u), 1u};
    info.mipLevels = 1;
    info.arrayLayers = layers;
    info.samples = VK_SAMPLE_COUNT_1_BIT;
    info.tiling = VK_IMAGE_TILING_OPTIMAL;
    info.usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    info.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    info.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    Graphics::Check(context.Function<PFN_vkCreateImage>("vkCreateImage")(context.device, &info, nullptr, &image), "vkCreateImage recode depth array");
    VkMemoryRequirements requirements{};
    context.Function<PFN_vkGetImageMemoryRequirements>("vkGetImageMemoryRequirements")(context.device, image, &requirements);
    VkMemoryAllocateInfo allocation{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    allocation.allocationSize = requirements.size;
    allocation.memoryTypeIndex = context.MemoryType(requirements.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    const auto allocated = context.Function<PFN_vkAllocateMemory>("vkAllocateMemory")(context.device, &allocation, nullptr, &memory);
    if (allocated != VK_SUCCESS) {
        destroyImage(context.device, image, nullptr);
        image = VK_NULL_HANDLE;
        Graphics::Check(allocated, "vkAllocateMemory recode depth array");
    }
    allocatedBytes = requirements.size;
    Graphics::Check(context.Function<PFN_vkBindImageMemory>("vkBindImageMemory")(context.device, image, memory, 0), "vkBindImageMemory recode depth array");
    VkImageViewCreateInfo viewInfo{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
    viewInfo.image = image;
    viewInfo.viewType = VK_IMAGE_VIEW_TYPE_2D_ARRAY;
    viewInfo.format = format;
    viewInfo.subresourceRange = {VK_IMAGE_ASPECT_DEPTH_BIT, 0u, 1u, 0u, layers};
    Graphics::Check(context.Function<PFN_vkCreateImageView>("vkCreateImageView")(context.device, &viewInfo, nullptr, &view), "vkCreateImageView recode depth array");
}

DepthArray::~DepthArray() {
    if (view != VK_NULL_HANDLE && image != VK_NULL_HANDLE && memory != VK_NULL_HANDLE && keepSpareDepthArray({device, format, width, height, layers, image, memory, view, allocatedBytes, destroyView, destroyImage, freeMemory})) return;
    if (view != VK_NULL_HANDLE) destroyView(device, view, nullptr);
    if (image != VK_NULL_HANDLE) destroyImage(device, image, nullptr);
    if (memory != VK_NULL_HANDLE) freeMemory(device, memory, nullptr);
}

bool DepthArray::NeedsGather(const std::vector<std::shared_ptr<DepthRecord>>& sources) const {
    if (!initialized || gatheredFrom.size() != sources.size()) return true;
    for (std::size_t index = 0; index < sources.size(); ++index) {
        if (gatheredFrom[index] != sources[index].get()) return true;
        if (sources[index] != nullptr && gatheredSerials[index] != sources[index]->DrawSerial()) return true;
    }
    return false;
}

bool DepthArray::NeedsGather(std::span<const GatherLayer> sources) const {
    if (!initialized || gatheredFrom.size() != layers) return true;
    std::size_t at = 0;
    for (std::uint32_t layer = 0; layer < layers; ++layer) {
        const DepthRecord* source = nullptr;
        for (; at < sources.size() && sources[at].layer == layer; ++at) {
            if (sources[at].record->Initialized()) source = sources[at].record;
        }
        if (gatheredFrom[layer] != source) return true;
        if (source != nullptr && gatheredSerials[layer] != source->DrawSerial()) return true;
    }
    return false;
}

bool DepthArray::Gather(VkCommandBuffer commands, const std::vector<std::shared_ptr<DepthRecord>>& sources) {
    if (!NeedsGather(sources)) return false;
    const auto previousFrom = gatheredFrom;
    const bool wasInitialized = initialized;
    gatheredFrom.clear();
    gatheredSerials.clear();
    for (const auto& source : sources) {
        gatheredFrom.push_back(source.get());
        gatheredSerials.push_back(source != nullptr ? source->DrawSerial() : 0u);
    }
    constexpr VkPipelineStageFlags shaderStages = VK_PIPELINE_STAGE_ALL_GRAPHICS_BIT | VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT;
    constexpr VkPipelineStageFlags depthStages = VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT;
    std::vector<VkImageLayout> savedLayouts;
    savedLayouts.reserve(sources.size());
    for (const auto& source : sources) {
        if (source == nullptr) {
            savedLayouts.push_back(VK_IMAGE_LAYOUT_UNDEFINED);
            continue;
        }
        if (source->PendingClear()) source->FlushPendingClear(commands);
        savedLayouts.push_back(source->CurrentLayout());
        source->EnsureLayout(commands, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
    }
    VkImageMemoryBarrier2 target{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2};
    target.srcStageMask = depthStages | shaderStages | VK_PIPELINE_STAGE_2_TRANSFER_BIT;
    target.srcAccessMask = initialized ? (VK_ACCESS_2_SHADER_READ_BIT | VK_ACCESS_2_TRANSFER_WRITE_BIT) : 0u;
    target.dstStageMask = VK_PIPELINE_STAGE_2_TRANSFER_BIT;
    target.dstAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT;
    target.oldLayout = initialized ? VK_IMAGE_LAYOUT_GENERAL : VK_IMAGE_LAYOUT_UNDEFINED;
    target.newLayout = VK_IMAGE_LAYOUT_GENERAL;
    target.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    target.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    target.image = image;
    target.subresourceRange = {VK_IMAGE_ASPECT_DEPTH_BIT, 0u, 1u, 0u, layers};
    recordImageBarrier(pipelineBarrier, pipelineBarrier2, commands, target);
    const VkClearDepthStencilValue clearValue{1.0f, 0u};
    const VkImageLayout srcLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
    for (std::uint32_t layer = 0; layer < layers; ++layer) {
        const auto* source = layer < sources.size() ? sources[layer].get() : nullptr;
        if (source != nullptr) {
            VkImageCopy copy{};
            copy.srcSubresource = {VK_IMAGE_ASPECT_DEPTH_BIT, 0u, 0u, 1u};
            copy.dstSubresource = {VK_IMAGE_ASPECT_DEPTH_BIT, 0u, layer, 1u};
            copy.extent = {std::max(width, 1u), std::max(height, 1u), 1u};
            copyImage(commands, source->Image(), srcLayout, image, VK_IMAGE_LAYOUT_GENERAL, 1, &copy);
        } else if (!wasInitialized || (layer < previousFrom.size() && previousFrom[layer] != nullptr)) {
            const VkImageSubresourceRange layerRange{VK_IMAGE_ASPECT_DEPTH_BIT, 0u, 1u, layer, 1u};
            clearImage(commands, image, VK_IMAGE_LAYOUT_GENERAL, &clearValue, 1, &layerRange);
        }
    }
    target.oldLayout = VK_IMAGE_LAYOUT_GENERAL;
    target.srcStageMask = VK_PIPELINE_STAGE_2_TRANSFER_BIT;
    target.srcAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT;
    target.dstStageMask = depthStages | shaderStages;
    target.dstAccessMask = VK_ACCESS_2_SHADER_READ_BIT;
    recordImageBarrier(pipelineBarrier, pipelineBarrier2, commands, target);
    for (std::size_t index = 0; index < sources.size(); ++index) {
        const auto& source = sources[index];
        if (source == nullptr) continue;
        const auto restore = savedLayouts[index] != VK_IMAGE_LAYOUT_UNDEFINED ? savedLayouts[index] : source->Settled(VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL);
        source->EnsureLayout(commands, restore);
    }
    initialized = true;
    return true;
}

void DepthRecords::indexExtents() const {
    if (extentsCurrent) return;
    extents.clear();
    ordered.clear();
    htileSpans.clear();
    minHtile = ~std::uint64_t{0};
    maxHtile = 0;
    for (const auto& [key, record] : records) {
        const auto order = ordered.size();
        ordered.push_back(record);
        const auto depthSize = record->PlaneBytes();
        const auto stencilSize = record->StencilBytes();
        if (depthSize != 0u) extents.push_back({key.address, key.address + depthSize, 0u, order, VK_IMAGE_ASPECT_DEPTH_BIT, record});
        if (key.stencilAddress != 0u && stencilSize != 0u) extents.push_back({key.stencilAddress, key.stencilAddress + stencilSize, 0u, order, VK_IMAGE_ASPECT_STENCIL_BIT, record});
        if (key.htileAddress != 0u) {
            const auto htileEnd = key.htileAddress + record->HtileBytes();
            htileSpans.push_back({key.htileAddress, htileEnd, record.get()});
            minHtile = std::min(minHtile, key.htileAddress);
            maxHtile = std::max(maxHtile, htileEnd);
        }
    }
    std::sort(extents.begin(), extents.end(), [](const Extent& left, const Extent& right) { return left.begin < right.begin; });
    std::uint64_t reach = 0;
    for (auto& extent : extents) {
        reach = std::max(reach, extent.end);
        extent.reach = reach;
    }
    extentsCurrent = true;
    if (extents.empty()) {
        extentMin.store(~std::uint64_t{0}, std::memory_order_release);
        extentMax.store(0u, std::memory_order_release);
    } else {
        extentMin.store(extents.front().begin, std::memory_order_release);
        extentMax.store(extents.back().reach, std::memory_order_release);
    }
    extentFilter.PublishLocked(std::span<const Extent>(extents));
    extentBoundsValid.store(true, std::memory_order_release);
}

void DepthRecords::overlapping(std::uint64_t address, std::uint64_t bytes, std::vector<std::size_t>& orders) const {
    indexExtents();
    orders.clear();
    if (extents.empty() || bytes == 0u) return;
    const auto end = address + bytes;
    if (end <= extents.front().begin || address >= extents.back().reach) return;
    auto at = std::partition_point(extents.begin(), extents.end(), [end](const Extent& extent) { return extent.begin < end; });
    while (at != extents.begin()) {
        --at;
        if (at->reach <= address) break;
        if (at->end > address) orders.push_back(at->order);
    }
    if (orders.size() > 1u) {
        std::sort(orders.begin(), orders.end());
        orders.erase(std::unique(orders.begin(), orders.end()), orders.end());
    }
}

bool DepthRecords::Overlaps(std::uint64_t address, std::uint64_t bytes, bool includeHtile) const {
    if (bytes == 0u) return false;
    if (!includeHtile) {
        const std::array<std::pair<std::uint64_t, std::uint64_t>, 1> single{{{address, bytes}}};
        if (extentFilter.DefinitivelyEmptyFor(single)) return false;
        if (extentBoundsValid.load(std::memory_order_acquire)) {
            const auto lo = extentMin.load(std::memory_order_acquire);
            const auto hi = extentMax.load(std::memory_order_acquire);
            if (lo >= hi || address >= hi || address + bytes <= lo) return false;
        }
    }
    std::lock_guard lock(mutex);
    indexExtents();
    if (includeHtile && bytes != 0u && address < maxHtile && minHtile < address + bytes) {
        for (const auto& span : htileSpans) {
            if (address < span.end && span.begin < address + bytes) return true;
        }
    }
    if (extents.empty() || bytes == 0u) return false;
    const auto end = address + bytes;
    if (end <= extents.front().begin || address >= extents.back().reach) return false;
    auto at = std::partition_point(extents.begin(), extents.end(), [end](const Extent& extent) { return extent.begin < end; });
    while (at != extents.begin()) {
        --at;
        if (at->reach <= address) break;
        if (at->end > address) return true;
    }
    return false;
}

std::uint64_t DepthRecords::ExtentSpans(std::vector<std::pair<std::uint64_t, std::uint64_t>>& out) const {
    std::lock_guard lock(mutex);
    indexExtents();
    out.clear();
    out.reserve(extents.size());
    for (const auto& extent : extents) out.emplace_back(extent.begin, extent.end);
    return generation.load(std::memory_order_acquire);
}

HtileState ReadHtile(std::uint64_t address, std::uint64_t bytes, bool depthOnly, bool stencil, float clearDepth) {
    if (address == 0u || bytes < 4u) return HtileState::Unknown;
    for (auto page = address & ~(PageBytes - 1u); page < address + bytes;) {
        std::uint64_t begin = 0;
        std::uint64_t end = 0;
        if (!Protector::ReadableSpan(page, begin, end) || end <= page) return HtileState::Unknown;
        page = end;
    }
    const auto* words = reinterpret_cast<const std::uint32_t*>(address);
    const auto count = bytes / 4u;
    for (std::uint64_t at = 0; at < count; ++at) {
        const auto word = words[at];
        if ((word & 15u) == 15u) return HtileState::Written;
        const auto depth = depthOnly ? word : word & 0xfffff00fu;
        const bool depthCleared = (depth == 0u && clearDepth == 0.0f) || (depth == (depthOnly ? 0xfffffff0u : 0xfffc0000u) && clearDepth == 1.0f);
        if (!depthCleared) return HtileState::Written;
        if (stencil && !depthOnly && ((word >> 8u) & 3u) != 0u) return HtileState::Written;
    }
    return HtileState::Cleared;
}

std::size_t DepthRecords::NoteHtileWrites(std::uint64_t address, std::uint64_t bytes) {
    if (bytes == 0u) return 0u;
    std::lock_guard lock(mutex);
    indexExtents();
    std::size_t noted = 0;
    if (!htileSpans.empty() && address < maxHtile && address + bytes > minHtile) {
        const auto end = address + bytes;
        for (const auto& span : htileSpans) {
            if (address < span.end && span.begin < end) {
                span.record->NoteHtileWrite();
                ++noted;
            }
        }
    }
    if (noted != 0u) counts.htileWrites++;
    return noted;
}

void DepthRecords::recordEarlyGpuHtileWrite(std::uint64_t address, std::uint64_t bytes) {
    if (bytes == 0u) return;
    const auto end = address + bytes;
    if ((address & 0xfffu) == 0u && bytes >= 0x1000u) htileFills[htileFillSlot(address)] = {address, end};
    const auto slot = static_cast<std::size_t>(((address * 11400714819323198485ull) ^ (end * 14029467366897019727ull)) >> 55u) & 511u;
    auto& quick = earlyGpuHtileQuick[slot];
    if (quick.gen == earlyGpuHtileGen && quick.begin == address && quick.end == end) return;
    const std::pair<std::uint64_t, std::uint64_t> range{address, end};
    if (std::ranges::find(earlyGpuHtileWrites, range) != earlyGpuHtileWrites.end()) {
        quick = {earlyGpuHtileGen, address, end};
        return;
    }
    if (earlyGpuHtileWrites.size() < EarlyGpuHtileWrites) {
        earlyGpuHtileWrites.push_back(range);
        quick = {earlyGpuHtileGen, address, end};
        return;
    }
    ++earlyGpuHtileGen;
    earlyGpuHtileWrites[earlyGpuHtileNext % EarlyGpuHtileWrites] = range;
    earlyGpuHtileNext = (earlyGpuHtileNext + 1u) % EarlyGpuHtileWrites;
    quick = {earlyGpuHtileGen, address, end};
}

std::size_t DepthRecords::NoteGpuHtileWrites(std::uint64_t address, std::uint64_t bytes) {
    if (bytes == 0u) return 0u;
    std::lock_guard lock(mutex);
    recordEarlyGpuHtileWrite(address, bytes);
    indexExtents();
    std::size_t noted = 0;
    if (!htileSpans.empty() && address < maxHtile && address + bytes > minHtile) {
        const auto end = address + bytes;
        for (const auto& span : htileSpans) {
            if (address < span.end && span.begin < end) {
                span.record->NoteGpuHtileWrite();
                ++noted;
            }
        }
    }
    if (noted != 0u) counts.gpuHtileWrites++;
    return noted;
}

std::size_t DepthRecords::NoteGpuHtileWritesIn(std::span<const std::pair<std::uint64_t, std::uint64_t>> ranges) {
    if (ranges.empty()) return 0u;
    std::lock_guard lock(mutex);
    indexExtents();
    std::size_t notedTotal = 0;
    for (const auto& [address, bytes] : ranges) {
        if (bytes == 0u) continue;
        recordEarlyGpuHtileWrite(address, bytes);
        if (htileSpans.empty() || address >= maxHtile || address + bytes <= minHtile) continue;
        std::size_t noted = 0;
        const auto end = address + bytes;
        for (const auto& span : htileSpans) {
            if (address < span.end && span.begin < end) {
                span.record->NoteGpuHtileWrite();
                ++noted;
            }
        }
        if (noted != 0u) {
            counts.gpuHtileWrites++;
            notedTotal += noted;
        }
    }
    return notedTotal;
}

bool DepthRecords::HtileFilled(std::uint64_t htileAddress, std::uint64_t bytes) const {
    std::lock_guard lock(mutex);
    const auto& fill = htileFills[htileFillSlot(htileAddress)];
    return bytes != 0u && fill.begin == htileAddress && fill.end >= htileAddress + bytes;
}

std::size_t DepthRecords::NoteCpuWrites(std::span<const DirtyRange> ranges) {
    if (ranges.empty()) return 0u;
    std::lock_guard lock(mutex);
    indexExtents();
    std::size_t noted = 0;
    for (std::size_t at = 0; at < ranges.size();) {
        const auto runs = ranges.subspan(at, SamePageRuns(ranges.subspan(at)));
        at += runs.size();
        if (!touchesPlane(runs.front().address, runs.back().address + runs.back().size)) continue;
        for (const auto& run : runs) noted += noteCpuWritesLocked(run.address, run.size);
    }
    return noted;
}

bool DepthRecords::touchesPlane(std::uint64_t begin, std::uint64_t end) const {
    auto at = std::partition_point(extents.begin(), extents.end(), [end](const Extent& extent) { return extent.begin < end; });
    while (at != extents.begin()) {
        --at;
        if (at->reach <= begin) return false;
        if (at->end > begin) return true;
    }
    return false;
}

std::size_t DepthRecords::noteCpuWritesLocked(std::uint64_t address, std::uint64_t bytes) {
    if (bytes == 0u) return 0u;
    const auto end = address + bytes;
    std::vector<std::pair<std::size_t, VkImageAspectFlags>> hit;
    auto at = std::partition_point(extents.begin(), extents.end(), [end](const Extent& extent) { return extent.begin < end; });
    while (at != extents.begin()) {
        --at;
        if (at->reach <= address) break;
        if (at->end > address) hit.emplace_back(at->order, at->aspect);
    }
    if (hit.empty()) return 0u;
    std::sort(hit.begin(), hit.end(), [](const auto& left, const auto& right) { return left.first < right.first; });
    std::size_t noted = 0;
    for (std::size_t index = 0; index < hit.size();) {
        const auto order = hit[index].first;
        VkImageAspectFlags mask = 0;
        while (index < hit.size() && hit[index].first == order) mask |= hit[index++].second;
        ordered[order]->NotePlaneWrites(mask);
        ++noted;
    }
    counts.cpuPlaneWrites++;
    return noted;
}

std::vector<std::shared_ptr<DepthRecord>> DepthRecords::Overlapping(std::uint64_t address, std::uint64_t bytes) const {
    std::lock_guard lock(mutex);
    std::vector<std::shared_ptr<DepthRecord>> found;
    thread_local std::vector<std::size_t> orders;
    overlapping(address, bytes, orders);
    for (const auto order : orders) found.push_back(ordered[order]);
    return found;
}

std::vector<std::shared_ptr<DepthRecord>> DepthRecords::OverlappingIn(std::span<const std::pair<std::uint64_t, std::uint64_t>> ranges) const {
    std::vector<std::shared_ptr<DepthRecord>> found;
    if (ranges.empty()) return found;
    if (extentFilter.DefinitivelyEmptyFor(ranges)) return found;
    if (extentBoundsValid.load(std::memory_order_acquire)) {
        const auto lo = extentMin.load(std::memory_order_acquire);
        const auto hi = extentMax.load(std::memory_order_acquire);
        if (lo >= hi) return found;
        const bool anyOverlap = std::ranges::any_of(ranges, [lo, hi](const auto& range) {
            return range.second != 0u && range.first < hi && range.first + range.second > lo;
        });
        if (!anyOverlap) return found;
    }
    std::lock_guard lock(mutex);
    indexExtents();
    if (extents.empty()) return found;
    const auto frontBegin = extents.front().begin;
    const auto backReach = extents.back().reach;
    thread_local std::vector<std::size_t> seenOrders;
    seenOrders.clear();
    for (const auto& [address, bytes] : ranges) {
        if (bytes == 0u) continue;
        const auto end = address + bytes;
        if (end <= frontBegin || address >= backReach) continue;
        auto at = std::partition_point(extents.begin(), extents.end(), [end](const Extent& extent) { return extent.begin < end; });
        while (at != extents.begin()) {
            --at;
            if (at->reach <= address) break;
            if (at->end > address) seenOrders.push_back(at->order);
        }
    }
    if (seenOrders.empty()) return found;
    if (seenOrders.size() > 1u) {
        std::sort(seenOrders.begin(), seenOrders.end());
        seenOrders.erase(std::unique(seenOrders.begin(), seenOrders.end()), seenOrders.end());
    }
    found.reserve(seenOrders.size());
    for (const auto order : seenOrders) found.push_back(ordered[order]);
    return found;
}

std::vector<std::pair<std::shared_ptr<DepthRecord>, VkImageAspectFlags>> DepthRecords::OverlappingAspectsIn(std::span<const std::pair<std::uint64_t, std::uint64_t>> ranges) const {
    std::vector<std::pair<std::shared_ptr<DepthRecord>, VkImageAspectFlags>> found;
    if (ranges.empty()) return found;
    if (extentFilter.DefinitivelyEmptyFor(ranges)) return found;
    if (extentBoundsValid.load(std::memory_order_acquire)) {
        const auto lo = extentMin.load(std::memory_order_acquire);
        const auto hi = extentMax.load(std::memory_order_acquire);
        if (lo >= hi) return found;
        const bool anyOverlap = std::ranges::any_of(ranges, [lo, hi](const auto& range) {
            return range.second != 0u && range.first < hi && range.first + range.second > lo;
        });
        if (!anyOverlap) return found;
    }
    std::lock_guard lock(mutex);
    indexExtents();
    if (extents.empty()) return found;
    thread_local std::vector<std::pair<std::size_t, VkImageAspectFlags>> hit;
    hit.clear();
    for (const auto& [address, bytes] : ranges) {
        if (bytes == 0u) continue;
        const auto end = address + bytes;
        if (end <= extents.front().begin || address >= extents.back().reach) continue;
        auto at = std::partition_point(extents.begin(), extents.end(), [end](const Extent& extent) { return extent.begin < end; });
        while (at != extents.begin()) {
            --at;
            if (at->reach <= address) break;
            if (at->end > address) hit.emplace_back(at->order, at->aspect);
        }
    }
    if (hit.empty()) return found;
    std::sort(hit.begin(), hit.end(), [](const auto& left, const auto& right) { return left.first < right.first; });
    for (std::size_t index = 0; index < hit.size();) {
        const auto order = hit[index].first;
        VkImageAspectFlags mask = 0;
        while (index < hit.size() && hit[index].first == order) mask |= hit[index++].second;
        found.emplace_back(ordered[order], mask);
    }
    return found;
}

std::size_t DepthRecords::RetireOverlapping(std::uint64_t address, std::uint64_t bytes, const DepthRecord* keep) {
    if (bytes == 0u) return 0;
    std::lock_guard lock(mutex);
    if (extentsCurrent) {
        thread_local std::vector<std::size_t> orders;
        overlapping(address, bytes, orders);
        if (orders.empty()) return 0;
    }
    const auto end = address + bytes;
    std::size_t removed = 0;
    bool moved = false;
    for (auto at = records.begin(); at != records.end();) {
        const auto& key = at->first;
        const auto& record = at->second;
        const bool hitsDepth = key.address < end && address < key.address + record->PlaneBytes();
        const bool hitsStencil = key.stencilAddress != 0u && key.stencilAddress < end && address < key.stencilAddress + record->StencilBytes();
        if (hitsStencil && !hitsDepth && record.get() != keep && record->Initialized() && (record->Aspects() & VK_IMAGE_ASPECT_DEPTH_BIT) != 0u) {
            moved = record->MoveStencil() || moved;
            counts.stencilMoves++;
            ++at;
            continue;
        }
        if ((hitsDepth || hitsStencil) && record.get() != keep) {
            if (key.stencilAddress != 0u) {
                if (const auto stencil = byStencil.find(key.stencilAddress); stencil != byStencil.end()) {
                    stencil->second.erase(key);
                    if (stencil->second.empty()) byStencil.erase(stencil);
                }
            }
            record->MarkRetired();
            forgetHtileFill(key.htileAddress);
            at = records.erase(at);
            invalidateExtentsLocked();
            removed++;
            counts.retired++;
            continue;
        }
        ++at;
    }
    if (removed != 0u) {
        for (auto at = arrays.begin(); at != arrays.end();) {
            const auto& [arrAddr, layers, format, width, height] = at->first;
            const DepthKey head{arrAddr, 0u, 0u, width, height, format, 0u};
            if (arrAddr < end && address < arrAddr + planeBytes(head) * layers) at = arrays.erase(at);
            else ++at;
        }
        hasArrays.store(!arrays.empty(), std::memory_order_release);
    }
    if (removed != 0u || moved) generation.fetch_add(1, std::memory_order_release);
    return removed;
}

std::shared_ptr<DepthRecord> DepthRecords::At(std::uint64_t address, bool& stencil) {
    std::lock_guard lock(mutex);
    const DepthKey* first = nullptr;
    for (auto at = records.lower_bound(DepthKey{address}); at != records.end() && at->first.address == address; ++at) {
        if (at->first.slice != 0u) continue;
        first = &at->first;
        break;
    }
    if (address != 0u) {
        if (const auto stencils = byStencil.find(address); stencils != byStencil.end()) {
            for (const auto& key : stencils->second) {
                if (key.slice != 0u) continue;
                if (first == nullptr || key < *first) first = &key;
                break;
            }
        }
    }
    if (first == nullptr) return nullptr;
    const auto& record = records.at(*first);
    stencil = first->address != address;
    return record->Initialized() && !(stencil && record->StencilMoved()) ? record : nullptr;
}

void DepthRecords::SnapshotPrimary(std::vector<PrimaryEntry>& out) const {
    out.clear();
    std::lock_guard lock(mutex);
    for (const auto& [key, record] : records) {
        if (key.slice == 0u) out.push_back({key.address, key.stencilAddress, record != nullptr && record->Initialized() ? record.get() : nullptr});
    }
}

std::shared_ptr<DepthArray> DepthRecords::ArrayAt(const Graphics::Context& context, std::uint64_t address, std::uint32_t layers, std::vector<std::shared_ptr<DepthRecord>>& sources) {
    sources.clear();
    if (layers < 2u) return nullptr;
    std::uint32_t width = 0;
    std::uint32_t height = 0;
    std::uint64_t layerBytes = 0;
    {
        std::lock_guard lock(mutex);
        for (const auto& [key, record] : records) {
            if (key.samples == 1u && key.slice == 0u && key.address == address && record->Aspects() == VK_IMAGE_ASPECT_DEPTH_BIT) {
                width = key.width;
                height = key.height;
                layerBytes = record->PlaneBytes();
                break;
            }
        }
    }
    if (layerBytes == 0u) return nullptr;
    return ArrayAt(context, address, layers, width, height, layerBytes, sources);
}

std::shared_ptr<DepthArray> DepthRecords::ArrayAt(const Graphics::Context& context, std::uint64_t address, std::uint32_t layers, std::uint32_t width, std::uint32_t height, std::uint64_t layerBytes, std::vector<std::shared_ptr<DepthRecord>>& sources) {
    sources.clear();
    if (layers < 2u || width == 0u || height == 0u || layerBytes == 0u) return nullptr;
    std::lock_guard lock(mutex);
    VkFormat foundFormat = VK_FORMAT_UNDEFINED;
    sources.assign(layers, nullptr);
    bool anyInitialized = false;
    for (std::uint32_t layer = 0; layer < layers; ++layer) {
        const auto wanted = address + layerBytes * layer;
        for (const auto& [key, record] : records) {
            if (key.samples != 1u || key.address != wanted || key.width != width || key.height != height || record->Aspects() != VK_IMAGE_ASPECT_DEPTH_BIT || record->PlaneBytes() != layerBytes) continue;
            if (foundFormat != VK_FORMAT_UNDEFINED && key.format != foundFormat) continue;
            foundFormat = key.format;
            if (record->Initialized()) {
                sources[layer] = record;
                anyInitialized = true;
            }
            break;
        }
    }
    if (!anyInitialized || foundFormat == VK_FORMAT_UNDEFINED) {
        sources.clear();
        return nullptr;
    }
    auto& made = arrays[{address, layers, foundFormat, width, height}];
    hasArrays.store(true, std::memory_order_release);
    if (made == nullptr) {
        gatherPlansCurrent = false;
        made = std::make_shared<DepthArray>(context, foundFormat, width, height, layers);
        if (DepthArraysMade() <= 64u) std::fprintf(stderr, "[recode-depth] array 0x%llx %u layers %ux%u format %d gathered from its layer records\n", static_cast<unsigned long long>(address), layers, width, height, static_cast<int>(foundFormat));
    }
    return made;
}

std::shared_ptr<DepthRecord> DepthRecords::LayerAt(std::uint64_t address, std::uint32_t layer) {
    std::lock_guard lock(mutex);
    const DepthKey* head = nullptr;
    for (const auto& [key, record] : records) {
        if (key.samples == 1u && key.slice == 0u && key.address == address) {
            head = &key;
            break;
        }
    }
    if (head == nullptr) return nullptr;
    const auto wanted = head->address + planeBytes(*head) * layer;
    for (const auto& [key, record] : records) {
        if (key.samples == 1u && key.address == wanted && key.format == head->format && key.width == head->width && key.height == head->height) return record;
    }
    return nullptr;
}

void DepthRecords::indexGatherPlans() const {
    if (gatherPlansCurrent) return;
    gatherPlans.clear();
    gathersNothing = false;
    for (const auto& [shape, array] : arrays) {
        const auto& [address, layers, format, width, height] = shape;
        const DepthKey head{address, 0u, 0u, width, height, format, 0u};
        const auto layerBytes = planeBytes(head);
        GatherPlan plan{address, address + layerBytes * layers, array.get(), {}};
        for (auto at = records.lower_bound(DepthKey{address}); at != records.end() && at->first.address < plan.end; ++at) {
            const auto& [key, record] = *at;
            if (key.samples != 1u || key.format != format || key.width != width || key.height != height) continue;
            const auto offset = key.address - address;
            if (offset % layerBytes != 0u) continue;
            record->FeedArray();
            plan.layers.push_back({static_cast<std::uint32_t>(offset / layerBytes), record.get()});
        }
        std::ranges::stable_sort(plan.layers, {}, &GatherLayer::layer);
        gatherPlans.push_back(std::move(plan));
    }
    gatherPlansCurrent = true;
}

std::vector<PendingGather> DepthRecords::Gathers(std::uint64_t drawingDepth) {
    if (!hasArrays.load(std::memory_order_acquire)) return {};
    std::lock_guard lock(mutex);
    indexGatherPlans();
    const auto changes = DepthRecord::LayerChanges();
    if (gathersNothing && gathersNothingChanges == changes && (!gathersNothingButDrawn || gathersNothingDepth == drawingDepth)) return {};
    bool wanted = false;
    bool drawnOnly = false;
    for (const auto& plan : gatherPlans) {
        if (!plan.array->NeedsGather(std::span<const GatherLayer>(plan.layers))) continue;
        wanted = drawingDepth < plan.begin || drawingDepth >= plan.end;
        if (wanted) break;
        drawnOnly = true;
    }
    gathersNothing = !wanted;
    gathersNothingButDrawn = drawnOnly;
    gathersNothingDepth = drawingDepth;
    gathersNothingChanges = changes;
    if (!wanted) return {};
    std::vector<PendingGather> found;
    for (const auto& [shape, array] : arrays) {
        const auto& [address, layers, format, width, height] = shape;
        const DepthKey head{address, 0u, 0u, width, height, format, 0u};
        if (drawingDepth >= address && drawingDepth < address + planeBytes(head) * layers) continue;
        PendingGather pending{array, std::vector<std::shared_ptr<DepthRecord>>(layers)};
        for (const auto& [key, record] : records) {
            if (key.samples != 1u || key.format != format || key.width != width || key.height != height || key.address < address) continue;
            const auto offset = key.address - address;
            if (offset % planeBytes(head) != 0u || offset / planeBytes(head) >= layers) continue;
            if (record->Initialized()) pending.sources[offset / planeBytes(head)] = record;
        }
        found.push_back(std::move(pending));
    }
    return found;
}

std::shared_ptr<DepthRecord> DepthRecords::Find(const Graphics::Context& context, const Graphics::DepthTarget& target, std::string& reason, bool exclusive) {
    const std::uint32_t samples = std::max(target.samples, 1u);
    if (samples != 1u && samples != 2u && samples != 4u && samples != 8u) {
        reason = "multisampled depth target";
        std::lock_guard lock(mutex);
        counts.refused++;
        return nullptr;
    }
    if (target.firstSlice != target.lastSlice) {
        reason = "layered depth target";
        std::lock_guard lock(mutex);
        counts.refused++;
        return nullptr;
    }
    const DepthKey key{target.address, target.stencilAddress, target.htileAddress, target.extent.width, target.extent.height, target.format, target.firstSlice, samples};
    const auto newDepthBytes = planeBytes(key, target.depthSwizzle);
    const auto newStencilBytes = key.stencilAddress != 0u ? stencilBytes(key, target.depthSwizzle) : 0u;
    std::lock_guard lock(mutex);
    const auto found = records.find(key);
    if (exclusive) {
        const DepthBacking source{{{key.address, newDepthBytes}, {key.stencilAddress, newStencilBytes},
                                   {key.htileAddress, HtileBlockBytes(key.width, key.height)}}};
        for (auto it = records.begin(); it != records.end(); ++it) {
            if (it == found) continue;
            const auto& [held, record] = *it;
            const DepthBacking owner{{{held.address, record->PlaneBytes()}, {held.stencilAddress, record->StencilBytes()},
                                      {held.htileAddress, record->HtileBytes()}}};
            if (AliasesDepth(source, owner)) {
                reason = "depth expand conflicts with another record or its HTILE";
                counts.refused++;
                return nullptr;
            }
        }
    }
    if (found != records.end()) {
        counts.found++;
        return found->second;
    }
    std::vector<std::shared_ptr<DepthRecord>> superseded;
    bool erased = false;
    for (auto at = records.begin(); at != records.end();) {
        const auto& held = at->first;
        const auto heldDepthBytes = at->second->PlaneBytes();
        const auto heldStencilBytes = held.stencilAddress != 0u ? at->second->StencilBytes() : 0u;
        const bool depthOverlap = held.address < key.address + newDepthBytes && key.address < held.address + heldDepthBytes;
        const bool stencilOverlap = (newStencilBytes != 0u && held.address < key.stencilAddress + newStencilBytes && key.stencilAddress < held.address + heldDepthBytes) || (heldStencilBytes != 0u && held.stencilAddress < key.address + newDepthBytes && key.address < held.stencilAddress + heldStencilBytes) || (newStencilBytes != 0u && heldStencilBytes != 0u && held.stencilAddress < key.stencilAddress + newStencilBytes && key.stencilAddress < held.stencilAddress + heldStencilBytes);
        if (depthOverlap || stencilOverlap) {
            counts.superseded++;
            if (at->second->Initialized() && held.address == key.address && held.width == key.width && held.height == key.height && held.format == key.format && held.samples == key.samples) superseded.push_back(at->second);
            if (held.stencilAddress != 0u) {
                if (const auto stencil = byStencil.find(held.stencilAddress); stencil != byStencil.end()) {
                    stencil->second.erase(held);
                    if (stencil->second.empty()) byStencil.erase(stencil);
                }
            }
            at->second->MarkRetired();
            forgetHtileFill(held.htileAddress);
            at = records.erase(at);
            invalidateExtentsLocked();
            erased = true;
            continue;
        }
        ++at;
    }
    if (erased) {
        const auto end = key.address + newDepthBytes;
        for (auto at = arrays.begin(); at != arrays.end();) {
            const auto& [arrAddr, layers, format, width, height] = at->first;
            const DepthKey head{arrAddr, 0u, 0u, width, height, format, 0u};
            if (arrAddr < end && key.address < arrAddr + planeBytes(head) * layers) at = arrays.erase(at);
            else ++at;
        }
        hasArrays.store(!arrays.empty(), std::memory_order_release);
    }
    NoteClearDepth(target.clearDepth);
    forgetHtileFill(key.htileAddress);
    auto created = std::make_shared<DepthRecord>(context, key);
    created->SetPredecessors(std::move(superseded));
    created->SetTiling(target.depthSwizzle, target.pipeBankXor);
    if (key.htileAddress != 0u && !earlyGpuHtileWrites.empty()) {
        const auto htileBegin = key.htileAddress;
        const auto htileEnd = htileBegin + created->HtileBytes();
        if (std::ranges::any_of(earlyGpuHtileWrites, [&](const auto& write) { return write.first < htileEnd && htileBegin < write.second; })) {
            created->NoteGpuHtileWrite();
            counts.gpuHtileWrites++;
        }
        if (std::erase_if(earlyGpuHtileWrites, [&](const auto& write) { return write.first >= htileBegin && write.second <= htileEnd; }) != 0u) ++earlyGpuHtileGen;
        earlyGpuHtileNext = std::min(earlyGpuHtileNext, earlyGpuHtileWrites.size());
    }
    records.emplace(key, created);
    Events::Shared().Watch(key.address, created->PlaneBytes());
    if (key.stencilAddress != 0u) {
        Events::Shared().Watch(key.stencilAddress, created->StencilBytes());
        byStencil[key.stencilAddress].insert(key);
    }
    invalidateExtentsLocked();
    generation.fetch_add(1, std::memory_order_release);
    counts.created++;
    if (counts.created <= 16u) std::fprintf(stderr, "[recode-depth] record 0x%llx stencil 0x%llx htile 0x%llx %ux%u format %d slice %u clear %g/%u\n", static_cast<unsigned long long>(key.address), static_cast<unsigned long long>(key.stencilAddress), static_cast<unsigned long long>(key.htileAddress), key.width, key.height, static_cast<int>(key.format), key.slice, static_cast<double>(target.clearDepth), static_cast<unsigned>(target.clearStencil));
    return created;
}

void NoteReadyDepth(const DepthKey& key) {
    if (key.slice != 0u || key.samples > 1u) return;
    NoteReadyImage({key.address, true, static_cast<std::uint32_t>(key.format), key.width, key.height});
}

DepthRecords& Depths() {
    static auto* depths = new DepthRecords;
    return *depths;
}

}
