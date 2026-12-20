#include "prx/libSceAgcDriver/Unified/include/VulkanImages.hpp"
#include "prx/libSceAgcDriver/Graphics/include/Resources.hpp"
#include "prx/libSceAgcDriver/Graphics/include/TextureDetiler.hpp"
#include "prx/libSceAgcDriver/Graphics/include/TextureFormat.hpp"
#include "RuntimeAbi.hpp"
#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <limits>
#include <vector>

namespace AgcDriver::Unified::Images {

namespace {

constexpr std::uint32_t DimensionsPerClass = 7;

VkFormat linearStorageFormat(VkFormat format) {
    switch (format) {
        case VK_FORMAT_R8G8B8A8_SRGB: return VK_FORMAT_R8G8B8A8_UNORM;
        case VK_FORMAT_B8G8R8A8_SRGB: return VK_FORMAT_B8G8R8A8_UNORM;
        case VK_FORMAT_A8B8G8R8_SRGB_PACK32: return VK_FORMAT_A8B8G8R8_UNORM_PACK32;
        case VK_FORMAT_R8_SRGB: return VK_FORMAT_R8_UNORM;
        case VK_FORMAT_R8G8_SRGB: return VK_FORMAT_R8G8_UNORM;
        default: return format;
    }
}

VkFormat packedStorageView(VkFormat format) {
    switch (format) {
        case VK_FORMAT_R5G6B5_UNORM_PACK16:
        case VK_FORMAT_A1R5G5B5_UNORM_PACK16:
        case VK_FORMAT_R5G5B5A1_UNORM_PACK16:
        case VK_FORMAT_B4G4R4A4_UNORM_PACK16: return VK_FORMAT_R16_UINT;
        default: return VK_FORMAT_UNDEFINED;
    }
}

VkFormat uintStorageView(VkFormat format) {
    switch (format) {
        case VK_FORMAT_R8G8_SINT: return VK_FORMAT_R8G8_UINT;
        case VK_FORMAT_R8G8B8A8_SINT: return VK_FORMAT_R8G8B8A8_UINT;
        case VK_FORMAT_R16_SINT: return VK_FORMAT_R16_UINT;
        case VK_FORMAT_R16G16_SINT: return VK_FORMAT_R16G16_UINT;
        case VK_FORMAT_R16G16B16A16_SINT: return VK_FORMAT_R16G16B16A16_UINT;
        case VK_FORMAT_R32_SINT: return VK_FORMAT_R32_UINT;
        case VK_FORMAT_R32G32_SINT: return VK_FORMAT_R32G32_UINT;
        case VK_FORMAT_R32G32B32A32_SINT: return VK_FORMAT_R32G32B32A32_UINT;
        case VK_FORMAT_R16_SFLOAT: return VK_FORMAT_R16_UINT;
        case VK_FORMAT_R16G16_SFLOAT: return VK_FORMAT_R16G16_UINT;
        case VK_FORMAT_R16G16B16A16_SFLOAT: return VK_FORMAT_R16G16B16A16_UINT;
        default: return VK_FORMAT_UNDEFINED;
    }
}

VkFormat compressedClass(VkFormat format) {
    switch (format) {
        case VK_FORMAT_BC1_RGB_SRGB_BLOCK: return VK_FORMAT_BC1_RGB_UNORM_BLOCK;
        case VK_FORMAT_BC1_RGBA_SRGB_BLOCK: return VK_FORMAT_BC1_RGBA_UNORM_BLOCK;
        case VK_FORMAT_BC2_SRGB_BLOCK: return VK_FORMAT_BC2_UNORM_BLOCK;
        case VK_FORMAT_BC3_SRGB_BLOCK: return VK_FORMAT_BC3_UNORM_BLOCK;
        case VK_FORMAT_BC7_SRGB_BLOCK: return VK_FORMAT_BC7_UNORM_BLOCK;
        default: return format;
    }
}

bool hasCompressedSibling(VkFormat format) {
    switch (compressedClass(format)) {
        case VK_FORMAT_BC1_RGB_UNORM_BLOCK:
        case VK_FORMAT_BC1_RGBA_UNORM_BLOCK:
        case VK_FORMAT_BC2_UNORM_BLOCK:
        case VK_FORMAT_BC3_UNORM_BLOCK:
        case VK_FORMAT_BC7_UNORM_BLOCK: return true;
        default: return false;
    }
}

bool blockStores() {
    static const bool enabled = [] {
        const char* value = std::getenv("APS5_RECODE_BLOCK_STORES");
        return value == nullptr || *value == '\0' || std::strcmp(value, "0") != 0;
    }();
    return enabled;
}

VkFormat blockStorageView(VkFormat format) {
    switch (format) {
        case VK_FORMAT_BC1_RGB_UNORM_BLOCK:
        case VK_FORMAT_BC1_RGB_SRGB_BLOCK:
        case VK_FORMAT_BC1_RGBA_UNORM_BLOCK:
        case VK_FORMAT_BC1_RGBA_SRGB_BLOCK:
        case VK_FORMAT_BC4_UNORM_BLOCK:
        case VK_FORMAT_BC4_SNORM_BLOCK: return VK_FORMAT_R32G32_UINT;
        case VK_FORMAT_BC2_UNORM_BLOCK:
        case VK_FORMAT_BC2_SRGB_BLOCK:
        case VK_FORMAT_BC3_UNORM_BLOCK:
        case VK_FORMAT_BC3_SRGB_BLOCK:
        case VK_FORMAT_BC5_UNORM_BLOCK:
        case VK_FORMAT_BC5_SNORM_BLOCK:
        case VK_FORMAT_BC6H_UFLOAT_BLOCK:
        case VK_FORMAT_BC6H_SFLOAT_BLOCK:
        case VK_FORMAT_BC7_UNORM_BLOCK:
        case VK_FORMAT_BC7_SRGB_BLOCK: return VK_FORMAT_R32G32B32A32_UINT;
        default: return VK_FORMAT_UNDEFINED;
    }
}

bool volumeTargets() {
    static const bool targets = std::getenv("APS5_RECODE_NO_VOLUME_TARGETS") == nullptr;
    return targets;
}

std::optional<VkComponentSwizzle> swizzleOf(std::uint32_t select) {
    switch (select) {
        case 0: return VK_COMPONENT_SWIZZLE_ZERO;
        case 1: return VK_COMPONENT_SWIZZLE_ONE;
        case 4: return VK_COMPONENT_SWIZZLE_R;
        case 5: return VK_COMPONENT_SWIZZLE_G;
        case 6: return VK_COMPONENT_SWIZZLE_B;
        case 7: return VK_COMPONENT_SWIZZLE_A;
        default: return std::nullopt;
    }
}

VkFormat srgbSiblingFormat(VkFormat format) {
    switch (format) {
        case VK_FORMAT_R8G8B8A8_UNORM: return VK_FORMAT_R8G8B8A8_SRGB;
        case VK_FORMAT_R8G8B8A8_SRGB: return VK_FORMAT_R8G8B8A8_UNORM;
        case VK_FORMAT_B8G8R8A8_UNORM: return VK_FORMAT_B8G8R8A8_SRGB;
        case VK_FORMAT_B8G8R8A8_SRGB: return VK_FORMAT_B8G8R8A8_UNORM;
        case VK_FORMAT_A8B8G8R8_UNORM_PACK32: return VK_FORMAT_A8B8G8R8_SRGB_PACK32;
        case VK_FORMAT_A8B8G8R8_SRGB_PACK32: return VK_FORMAT_A8B8G8R8_UNORM_PACK32;
        case VK_FORMAT_R8_UNORM: return VK_FORMAT_R8_SRGB;
        case VK_FORMAT_R8_SRGB: return VK_FORMAT_R8_UNORM;
        case VK_FORMAT_R8G8_UNORM: return VK_FORMAT_R8G8_SRGB;
        case VK_FORMAT_R8G8_SRGB: return VK_FORMAT_R8G8_UNORM;
        default: return VK_FORMAT_UNDEFINED;
    }
}

void colorLayoutSync(VkImageLayout layout, VkPipelineStageFlags& stages, VkAccessFlags& access) {
    switch (layout) {
        case VK_IMAGE_LAYOUT_UNDEFINED:
            stages = VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT;
            access = 0u;
            break;
        case VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL:
            stages = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
            access = VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
            break;
        case VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL:
            stages = VK_PIPELINE_STAGE_ALL_GRAPHICS_BIT | VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT;
            access = VK_ACCESS_SHADER_READ_BIT;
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

bool formatSupportsColorAttachment(const Graphics::Context& context, VkFormat format) {
    if (context.formatProperties == nullptr || context.physical == VK_NULL_HANDLE) return true;
    VkFormatProperties props{};
    context.formatProperties(context.physical, format, &props);
    return (props.optimalTilingFeatures & VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT) != 0u;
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

bool ColorOptimalLayoutEnabled() {
    static const bool enabled = [] {
        const char* value = std::getenv("APS5_RECODE_COLOR_OPTIMAL_LAYOUT");
        return value == nullptr || *value == '\0' || std::strcmp(value, "0") != 0;
    }();
    return enabled;
}

bool CompressedSiblings(std::uint32_t left, std::uint32_t right) {
    if (!Graphics::IsBlockCompressed(left) || !Graphics::IsBlockCompressed(right)) return false;
    const auto leftFormat = Graphics::ResolveTextureFormat(left);
    const auto rightFormat = Graphics::ResolveTextureFormat(right);
    return leftFormat != VK_FORMAT_UNDEFINED && hasCompressedSibling(leftFormat) && compressedClass(leftFormat) == compressedClass(rightFormat);
}

VulkanSurface::VulkanSurface(const Graphics::Context& context, const Graphics::GuestTextureResource& resource, Graphics::SurfaceGeometry geometry, VkFormat format, bool allowStorage) : context(context), resource(resource), geometry(std::move(geometry)), format(format) {
    const bool volume = resource.dimension == Graphics::TextureDimension::k3D;
    const bool line = Line();
    compressed = Graphics::BlockWidth(resource.format) != 1u;
    identity = Graphics::IsConvertedTextureFormat(resource.format) && format != VK_FORMAT_B10G11R11_UFLOAT_PACK32;
    VkImageCreateInfo info{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    const std::uint32_t samples = std::max(resource.samples, 1u);
    const bool multisampled = samples > 1u;
    blockStorage = !multisampled && compressed && blockStores() && blockStorageView(format) != VK_FORMAT_UNDEFINED && !volume && !line;
    const bool optimalNonStorage = ColorOptimalLayoutEnabled() && !allowStorage && !compressed;
    storageUsage = multisampled ? false : (compressed ? blockStorage : !optimalNonStorage);
    VkImageFormatListCreateInfo formatList{VK_STRUCTURE_TYPE_IMAGE_FORMAT_LIST_CREATE_INFO};
    if (multisampled) {
        info.flags = VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT;
    } else if (optimalNonStorage) {
        const VkFormat sibling = srgbSiblingFormat(format);
        const VkImageCreateFlags volumeFlag = volume && volumeTargets() ? VK_IMAGE_CREATE_2D_ARRAY_COMPATIBLE_BIT : 0u;
        if (sibling != VK_FORMAT_UNDEFINED && context.imageFormatList) {
            allowedFormats[0] = format;
            allowedFormats[1] = sibling;
            allowedFormatCount = 2u;
            formatList.viewFormatCount = allowedFormatCount;
            formatList.pViewFormats = allowedFormats.data();
            info.pNext = &formatList;
            info.flags = VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT | volumeFlag;
        } else if (sibling == VK_FORMAT_UNDEFINED) {
            allowedFormats[0] = format;
            allowedFormatCount = 1u;
            info.flags = volumeFlag;
        } else {
            info.flags = VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT | volumeFlag;
        }
    } else {
        info.flags = blockStorage ? VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT | VK_IMAGE_CREATE_BLOCK_TEXEL_VIEW_COMPATIBLE_BIT | VK_IMAGE_CREATE_EXTENDED_USAGE_BIT : compressed ? (hasCompressedSibling(format) ? VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT : 0u) : VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT | VK_IMAGE_CREATE_EXTENDED_USAGE_BIT | (volume && volumeTargets() ? VK_IMAGE_CREATE_2D_ARRAY_COMPATIBLE_BIT : 0u);
    }
    info.imageType = volume ? VK_IMAGE_TYPE_3D : line ? VK_IMAGE_TYPE_1D : VK_IMAGE_TYPE_2D;
    info.format = format;
    info.extent = {std::max(resource.width, 1u), line ? 1u : std::max(resource.height, 1u), volume ? std::max(this->geometry.imageDepth, 1u) : 1u};
    info.mipLevels = multisampled ? 1u : static_cast<std::uint32_t>(std::max<std::size_t>(this->geometry.mips.size(), 1u));
    info.arrayLayers = volume ? 1u : std::max(this->geometry.imageLayers, 1u);
    info.samples = sampleCountFlag(samples);
    info.tiling = VK_IMAGE_TILING_OPTIMAL;
    attachable = !compressed && !line && (!volume || volumeTargets()) && (multisampled || !optimalNonStorage || formatSupportsColorAttachment(context, format));
    info.usage = VK_IMAGE_USAGE_SAMPLED_BIT | (storageUsage ? VK_IMAGE_USAGE_STORAGE_BIT : 0u) | (attachable ? VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT : 0u) | VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
    info.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    info.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    Graphics::Check(context.Function<PFN_vkCreateImage>("vkCreateImage")(context.device, &info, nullptr, &image), "vkCreateImage recode surface");
    VkMemoryRequirements requirements{};
    context.Function<PFN_vkGetImageMemoryRequirements>("vkGetImageMemoryRequirements")(context.device, image, &requirements);
    const auto memoryType = context.MemoryType(requirements.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    VkResult allocated = VK_SUCCESS;
    if (PoolsImages()) {
        pool = PoolFor(context);
        allocated = pool->Allocate(requirements, memoryType, pooled);
    } else {
        VkMemoryAllocateInfo allocation{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
        allocation.allocationSize = requirements.size;
        allocation.memoryTypeIndex = memoryType;
        allocated = context.Function<PFN_vkAllocateMemory>("vkAllocateMemory")(context.device, &allocation, nullptr, &memory);
    }
    if (allocated != VK_SUCCESS) {
        context.Function<PFN_vkDestroyImage>("vkDestroyImage")(context.device, image, nullptr);
        image = VK_NULL_HANDLE;
        const auto counts = pool != nullptr ? pool->Counts() : PoolCounts{};
        pool.reset();
        const auto what = "vkAllocateMemory recode surface (" + std::to_string(requirements.size >> 20u) + " MiB, " + std::to_string(info.extent.width) + "x" + std::to_string(info.extent.height) + "x" + std::to_string(info.extent.depth) + " layers " + std::to_string(info.arrayLayers) + " mips " + std::to_string(info.mipLevels) + " format " + std::to_string(static_cast<int>(info.format)) + "; pool " + std::to_string(counts.blocks) + " blocks " + std::to_string(counts.blockBytes >> 20u) + " MiB, " + std::to_string(counts.dedicated) + " dedicated " + std::to_string(counts.dedicatedBytes >> 20u) + " MiB)";
        static std::atomic<std::uint32_t> reports{0};
        if (reports.fetch_add(1) < 4u) {
            std::string heaps;
            for (std::uint32_t heap = 0; heap < context.memory.memoryHeapCount; ++heap) {
                const auto report = context.ReportedHeap(heap);
                heaps += "; heap " + std::to_string(heap) + " uses " + std::to_string(report.usage >> 20u) + " of its " + std::to_string(report.budget >> 20u) + " MiB budget, size " + std::to_string(context.memory.memoryHeaps[heap].size >> 20u) + " MiB";
            }
            std::fprintf(stderr, "[recode-images] surface memory refused with result %d, memory type %u%s; %s, flags 0x%x usage 0x%x\n", static_cast<int>(allocated), memoryType, heaps.c_str(), what.c_str(), static_cast<unsigned>(info.flags), static_cast<unsigned>(info.usage));
        }
        Graphics::Check(allocated, what.c_str());
    }
    const auto bound = pool != nullptr ? context.Function<PFN_vkBindImageMemory>("vkBindImageMemory")(context.device, image, pooled.memory, pooled.offset) : context.Function<PFN_vkBindImageMemory>("vkBindImageMemory")(context.device, image, memory, 0);
    Graphics::Check(bound, "vkBindImageMemory recode surface");
}

VulkanSurface::~VulkanSurface() {
    metadataFramebuffers.clear();
    const auto destroyView = context.Function<PFN_vkDestroyImageView>("vkDestroyImageView");
    for (const auto& [key, view] : views) destroyView(context.device, view, nullptr);
    for (const auto& [key, view] : storageViews) destroyView(context.device, view, nullptr);
    for (const auto& [key, view] : shapedStorageViews) destroyView(context.device, view, nullptr);
    for (const auto& [key, view] : attachmentViews) destroyView(context.device, view, nullptr);
    if (image != VK_NULL_HANDLE) context.Function<PFN_vkDestroyImage>("vkDestroyImage")(context.device, image, nullptr);
    if (memory != VK_NULL_HANDLE) context.Function<PFN_vkFreeMemory>("vkFreeMemory")(context.device, memory, nullptr);
    if (pool != nullptr) pool->Free(pooled);
}

std::uint64_t VulkanSurface::View(const ViewKey& view, std::uint32_t kind, std::string& reason) {
    if (kind < ShaderRecompiler::RuntimeAbi::FirstImageBinding || kind >= ShaderRecompiler::RuntimeAbi::FirstStorageImageBinding) {
        reason = "image view for a storage kind";
        return 0;
    }
    const auto dimension = (kind - ShaderRecompiler::RuntimeAbi::FirstImageBinding) % DimensionsPerClass;
    if ((dimension == 4u || dimension == 5u) != (Samples() > 1u)) {
        reason = "image view sample count differs from the surface";
        return 0;
    }
    const bool volume = resource.dimension == Graphics::TextureDimension::k3D;
    VkImageViewType type = VK_IMAGE_VIEW_TYPE_2D;
    switch (dimension) {
        case 0: type = VK_IMAGE_VIEW_TYPE_1D; break;
        case 1: type = VK_IMAGE_VIEW_TYPE_1D_ARRAY; break;
        case 2:
        case 4: type = VK_IMAGE_VIEW_TYPE_2D; break;
        case 3:
        case 5: type = VK_IMAGE_VIEW_TYPE_2D_ARRAY; break;
        case 6: type = VK_IMAGE_VIEW_TYPE_3D; break;
        default: reason = "image view dimension " + std::to_string(dimension); return 0;
    }
    const bool lineView = type == VK_IMAGE_VIEW_TYPE_1D || type == VK_IMAGE_VIEW_TYPE_1D_ARRAY;
    if ((type == VK_IMAGE_VIEW_TYPE_3D) != volume || lineView != Line()) {
        reason = "image view shape differs from the surface (view type " + std::to_string(static_cast<int>(type)) + ", surface dimension " + std::to_string(static_cast<int>(resource.dimension)) + " " + std::to_string(resource.width) + "x" + std::to_string(resource.height) + ")";
        return 0;
    }
    const auto levels = static_cast<std::uint32_t>(std::max<std::size_t>(geometry.mips.size(), 1u));
    const auto layers = volume ? 1u : std::max(geometry.imageLayers, 1u);
    const auto baseLevel = std::min(view.baseLevel, levels - 1u);
    const auto lastLevel = std::clamp(view.lastLevel, baseLevel, levels - 1u);
    const std::uint32_t clampedMinLod = view.minLod > baseLevel * 256u ? std::min(view.minLod - baseLevel * 256u, (lastLevel - baseLevel) * 256u) : 0u;
    const auto baseLayer = volume ? 0u : std::min(view.baseArray, layers - 1u);
    const auto layerCount = type == VK_IMAGE_VIEW_TYPE_2D_ARRAY || type == VK_IMAGE_VIEW_TYPE_1D_ARRAY ? std::max(std::min(view.lastArray, layers - 1u), baseLayer) - baseLayer + 1u : 1u;
    const auto guestFormat = view.format != 0u && (!compressed || (view.format != resource.format && CompressedSiblings(view.format, resource.format) && hasCompressedSibling(format))) ? view.format : resource.format;
    auto viewFormat = format;
    auto viewIdentity = identity;
    if (guestFormat != resource.format) {
        viewFormat = Graphics::SampledTextureFormat(context, guestFormat);
        if (viewFormat == VK_FORMAT_UNDEFINED) {
            reason = "image view format";
            return 0;
        }
        viewIdentity = Graphics::IsConvertedTextureFormat(guestFormat) && viewFormat != VK_FORMAT_B10G11R11_UFLOAT_PACK32;
    }
    if (!AllowsFormat(viewFormat)) {
        reason = "view format requires mutable surface";
        return 0;
    }
    const auto key = std::make_tuple(baseLevel, lastLevel, baseLayer, layerCount, view.swizzle, static_cast<std::uint32_t>(type), static_cast<std::uint32_t>(viewFormat), clampedMinLod);
    std::lock_guard lock(mutex);
    if (const auto found = views.find(key); found != views.end()) return reinterpret_cast<std::uint64_t>(found->second);
    VkComponentMapping components{};
    VkComponentSwizzle* channels[] = {&components.r, &components.g, &components.b, &components.a};
    for (std::uint32_t channel = 0; channel < 4u && !viewIdentity; ++channel) {
        const auto select = swizzleOf((view.swizzle >> (channel * 4u)) & 0xfu);
        if (!select.has_value()) {
            reason = "invalid image channel selector";
            return 0;
        }
        *channels[channel] = Graphics::TextureComponentChannel(guestFormat, *select);
    }
    VkImageViewUsageCreateInfo usage{VK_STRUCTURE_TYPE_IMAGE_VIEW_USAGE_CREATE_INFO};
    usage.usage = VK_IMAGE_USAGE_SAMPLED_BIT;
    VkImageViewCreateInfo info{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
    info.pNext = compressed && !blockStorage ? nullptr : &usage;
    VkImageViewMinLodCreateInfoEXT minLodInfo{VK_STRUCTURE_TYPE_IMAGE_VIEW_MIN_LOD_CREATE_INFO_EXT};
    if (clampedMinLod != 0u && context.imageViewMinLod) {
        minLodInfo.minLod = static_cast<float>(clampedMinLod) / 256.0f;
        minLodInfo.pNext = info.pNext;
        info.pNext = &minLodInfo;
    }
    info.image = image;
    info.viewType = type;
    info.format = viewFormat;
    info.components = components;
    info.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, baseLevel, lastLevel - baseLevel + 1u, baseLayer, layerCount};
    VkImageView created = VK_NULL_HANDLE;
    if (context.Function<PFN_vkCreateImageView>("vkCreateImageView")(context.device, &info, nullptr, &created) != VK_SUCCESS) {
        reason = "vkCreateImageView recode surface";
        return 0;
    }
    views.emplace(key, created);
    return reinterpret_cast<std::uint64_t>(created);
}

VkImageView VulkanSurface::StorageView(std::uint32_t level, std::uint32_t layer, std::uint32_t elementBytes) {
    const auto key = std::make_tuple(level, layer, elementBytes);
    std::lock_guard lock(mutex);
    if (const auto found = storageViews.find(key); found != storageViews.end()) return found->second;
    VkImageViewUsageCreateInfo usage{VK_STRUCTURE_TYPE_IMAGE_VIEW_USAGE_CREATE_INFO};
    usage.usage = VK_IMAGE_USAGE_STORAGE_BIT;
    VkImageViewCreateInfo info{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
    info.pNext = &usage;
    info.image = image;
    info.viewType = VK_IMAGE_VIEW_TYPE_2D;
    info.format = Graphics::TextureDetiler::ImageElementFormat(elementBytes);
    info.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, level, 1u, layer, 1u};
    VkImageView created = VK_NULL_HANDLE;
    Graphics::Check(context.Function<PFN_vkCreateImageView>("vkCreateImageView")(context.device, &info, nullptr, &created), "vkCreateImageView recode surface storage");
    storageViews.emplace(key, created);
    return created;
}

std::uint32_t VulkanSurface::Slices(std::uint32_t level) const {
    return Volume() ? std::max(std::max(geometry.imageDepth, 1u) >> level, 1u) : std::max(geometry.imageLayers, 1u);
}

VkImageView VulkanSurface::SlicesStorageView(std::uint32_t level, std::uint32_t elementBytes) {
    const auto key = std::make_tuple(level, std::numeric_limits<std::uint32_t>::max(), elementBytes);
    std::lock_guard lock(mutex);
    if (const auto found = storageViews.find(key); found != storageViews.end()) return found->second;
    VkImageViewUsageCreateInfo usage{VK_STRUCTURE_TYPE_IMAGE_VIEW_USAGE_CREATE_INFO};
    usage.usage = VK_IMAGE_USAGE_STORAGE_BIT;
    VkImageViewCreateInfo info{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
    info.pNext = &usage;
    info.image = image;
    info.viewType = Volume() ? VK_IMAGE_VIEW_TYPE_3D : VK_IMAGE_VIEW_TYPE_2D_ARRAY;
    info.format = Graphics::TextureDetiler::ImageElementFormat(elementBytes);
    info.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, level, 1u, 0u, Volume() ? 1u : std::max(geometry.imageLayers, 1u)};
    VkImageView created = VK_NULL_HANDLE;
    Graphics::Check(context.Function<PFN_vkCreateImageView>("vkCreateImageView")(context.device, &info, nullptr, &created), "vkCreateImageView recode surface slices");
    storageViews.emplace(key, created);
    return created;
}

bool VulkanSurface::Matches(const Graphics::GuestTextureResource& other) const {
    const auto& own = resource;
    return own.baseAddress == other.baseAddress && own.width == other.width && own.height == other.height && own.depthOrLastArray == other.depthOrLastArray && own.baseArray == other.baseArray && own.mipCount == other.mipCount && own.baseLevel == other.baseLevel && own.tileMode == other.tileMode && own.dimension == other.dimension && own.format == other.format && own.dstSelX == other.dstSelX && own.dstSelY == other.dstSelY && own.dstSelZ == other.dstSelZ && own.dstSelW == other.dstSelW && own.pipeBankXor == other.pipeBankXor && own.bcSwizzle == other.bcSwizzle && own.lastLevel == other.lastLevel && own.dccAddress == other.dccAddress && own.dccAlphaOnMsb == other.dccAlphaOnMsb && own.dccPipeAligned == other.dccPipeAligned && own.iterate256 == other.iterate256 && own.minLod == other.minLod && own.allocatedMipCount == other.allocatedMipCount && own.samples == other.samples && own.gcnPitch == other.gcnPitch && own.gcnPow2Pad == other.gcnPow2Pad && own.gcnLinearGeneral == other.gcnLinearGeneral && own.linearPitch == other.linearPitch && own.fmaskCmaskAddress == other.fmaskCmaskAddress;
}

bool VulkanSurface::MatchesShape(const Graphics::GuestTextureResource& other) const {
    const auto& own = resource;
    return own.width == other.width && own.height == other.height && own.depthOrLastArray == other.depthOrLastArray && own.mipCount == other.mipCount && own.allocatedMipCount == other.allocatedMipCount && own.tileMode == other.tileMode && own.dimension == other.dimension && own.format == other.format && own.samples == other.samples && own.gcnPitch == other.gcnPitch && own.gcnPow2Pad == other.gcnPow2Pad && own.gcnLinearGeneral == other.gcnLinearGeneral && own.linearPitch == other.linearPitch && (own.dccAddress == 0u) == (other.dccAddress == 0u) && (own.fmaskCmaskAddress == 0u) == (other.fmaskCmaskAddress == 0u);
}

void VulkanSurface::EnsureLayout(VkCommandBuffer commands, VkImageLayout target) {
    const VkImageLayout from = currentLayout.load(std::memory_order_acquire);
    if (from == target) return;
    VkPipelineStageFlags srcStage = VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT;
    VkAccessFlags srcAccess = 0u;
    VkPipelineStageFlags dstStage = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
    VkAccessFlags dstAccess = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
    colorLayoutSync(from, srcStage, srcAccess);
    if (from == VK_IMAGE_LAYOUT_UNDEFINED && (TakeRecycled() || initialized.load(std::memory_order_acquire))) {
        srcStage = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
        srcAccess = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
    }
    colorLayoutSync(target, dstStage, dstAccess);
    VkImageMemoryBarrier barrier{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
    barrier.srcAccessMask = srcAccess;
    barrier.dstAccessMask = dstAccess;
    barrier.oldLayout = from;
    barrier.newLayout = target;
    barrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    barrier.image = image;
    barrier.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0u, VK_REMAINING_MIP_LEVELS, 0u, VK_REMAINING_ARRAY_LAYERS};
    context.Resolved(&Graphics::DeviceFunctions::cmdPipelineBarrier, "vkCmdPipelineBarrier")(commands, srcStage, dstStage, 0, 0, nullptr, 0, nullptr, 1, &barrier);
    currentLayout.store(target, std::memory_order_release);
    if (target != VK_IMAGE_LAYOUT_UNDEFINED) initialized.store(true, std::memory_order_release);
}

void VulkanSurface::TransitionForAttachmentClear(VkCommandBuffer commands, VkImageLayout targetLayout) {
    const bool reused = TakeRecycled() || initialized.load(std::memory_order_acquire);
    VkImageMemoryBarrier barrier{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
    barrier.srcAccessMask = reused ? (VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT) : 0u;
    barrier.dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
    barrier.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    barrier.newLayout = targetLayout;
    barrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    barrier.image = image;
    barrier.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0u, VK_REMAINING_MIP_LEVELS, 0u, VK_REMAINING_ARRAY_LAYERS};
    context.Resolved(&Graphics::DeviceFunctions::cmdPipelineBarrier, "vkCmdPipelineBarrier")(commands, reused ? VK_PIPELINE_STAGE_ALL_COMMANDS_BIT : VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, 0, 0, nullptr, 0, nullptr, 1, &barrier);
    currentLayout.store(targetLayout, std::memory_order_release);
    initialized.store(true, std::memory_order_release);
}

void VulkanSurface::FlushPendingClear(VkCommandBuffer commands) {
    VkClearColorValue clearValue{};
    if (!TakePendingClear(clearValue)) return;
    const bool reused = TakeRecycled() || initialized.load(std::memory_order_acquire);
    const bool optimal = OptimalLayout();
    const VkImageLayout clearLayout = optimal ? VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL : VK_IMAGE_LAYOUT_GENERAL;
    const VkImageLayout finalLayout = optimal ? VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL : VK_IMAGE_LAYOUT_GENERAL;
    constexpr VkPipelineStageFlags ClearSurfaceStages = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_ALL_GRAPHICS_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT;
    VkImageMemoryBarrier barrier{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
    barrier.srcAccessMask = reused ? (VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT) : 0u;
    barrier.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    barrier.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    barrier.newLayout = clearLayout;
    barrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    barrier.image = image;
    barrier.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0u, VK_REMAINING_MIP_LEVELS, 0u, VK_REMAINING_ARRAY_LAYERS};
    context.Resolved(&Graphics::DeviceFunctions::cmdPipelineBarrier, "vkCmdPipelineBarrier")(commands, reused ? VK_PIPELINE_STAGE_ALL_COMMANDS_BIT : VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0, nullptr, 1, &barrier);
    context.Function<PFN_vkCmdClearColorImage>("vkCmdClearColorImage")(commands, image, clearLayout, &clearValue, 1, &barrier.subresourceRange);
    barrier.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    barrier.dstAccessMask = optimal ? (VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_TRANSFER_READ_BIT) : (VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT);
    barrier.oldLayout = clearLayout;
    barrier.newLayout = finalLayout;
    context.Resolved(&Graphics::DeviceFunctions::cmdPipelineBarrier, "vkCmdPipelineBarrier")(commands, VK_PIPELINE_STAGE_TRANSFER_BIT, optimal ? (VK_PIPELINE_STAGE_ALL_GRAPHICS_BIT | VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT) : ClearSurfaceStages, 0, 0, nullptr, 0, nullptr, 1, &barrier);
    currentLayout.store(finalLayout, std::memory_order_release);
    initialized.store(true, std::memory_order_release);
}

void VulkanSurface::EnsureGeneral(VkCommandBuffer commands) {
    if (PendingClear()) {
        FlushPendingClear(commands);
        if (currentLayout.load(std::memory_order_acquire) == VK_IMAGE_LAYOUT_GENERAL) return;
    }
    if (initialized.load(std::memory_order_acquire) && currentLayout.load(std::memory_order_acquire) == VK_IMAGE_LAYOUT_GENERAL) return;
    EnsureLayout(commands, VK_IMAGE_LAYOUT_GENERAL);
    initialized.store(true, std::memory_order_release);
}

void CopyImageContent(const Graphics::Context& context, VkCommandBuffer commands, VkImage source, VkImage destination, std::uint32_t width, std::uint32_t height, std::uint32_t levels, std::uint32_t layers, std::uint32_t destinationLayer) {
    std::vector<VkImageCopy> regions;
    for (std::uint32_t level = 0; level < levels; ++level) {
        VkImageCopy region{};
        region.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, level, 0u, layers};
        region.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, level, destinationLayer, layers};
        region.extent = {std::max(width >> level, 1u), std::max(height >> level, 1u), 1u};
        regions.push_back(region);
    }
    Graphics::RecordMemoryBarrier(context, commands, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_MEMORY_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT);
    context.Function<PFN_vkCmdCopyImage>("vkCmdCopyImage")(commands, source, VK_IMAGE_LAYOUT_GENERAL, destination, VK_IMAGE_LAYOUT_GENERAL, static_cast<std::uint32_t>(regions.size()), regions.data());
    Graphics::RecordMemoryBarrier(context, commands, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT);
}

void CopySurfaceContent(const Graphics::Context& context, VkCommandBuffer commands, VulkanSurface& source, VulkanSurface& destination, std::uint32_t levels, std::uint32_t layers, std::uint32_t destinationLayer) {
    source.FlushPendingClear(commands);
    const bool volume = source.Volume() && destination.Volume();
    const bool line = source.Line() || destination.Line();
    const auto dstLevels = static_cast<std::uint32_t>(std::max<std::size_t>(destination.Geometry().mips.size(), 1u));
    const auto dstLayers = volume ? 1u : std::max(destination.Geometry().imageLayers, 1u);
    const std::uint32_t copyLayerCount = volume ? 1u : std::max(layers, 1u);
    if (destination.PendingClear() && (destinationLayer != 0u || copyLayerCount < dstLayers || levels < dstLevels)) {
        destination.FlushPendingClear(commands);
    }
    const VkImageLayout srcSaved = source.CurrentLayout();
    const VkImageLayout dstSaved = destination.CurrentLayout();
    const VkImageLayout srcCopyLayout = source.OptimalLayout() ? VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL : VK_IMAGE_LAYOUT_GENERAL;
    const VkImageLayout dstCopyLayout = destination.OptimalLayout() ? VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL : VK_IMAGE_LAYOUT_GENERAL;
    source.EnsureLayout(commands, srcCopyLayout);
    destination.EnsureLayout(commands, dstCopyLayout);
    const std::uint32_t width = std::max(source.Resource().width, 1u);
    const std::uint32_t height = line ? 1u : std::max(source.Resource().height, 1u);
    const std::uint32_t depth = volume ? std::max(source.Geometry().imageDepth, 1u) : 1u;
    std::vector<VkImageCopy> regions;
    regions.reserve(levels);
    for (std::uint32_t level = 0; level < levels; ++level) {
        VkImageCopy region{};
        region.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, level, 0u, copyLayerCount};
        region.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, level, volume ? 0u : destinationLayer, copyLayerCount};
        region.extent = {std::max(width >> level, 1u), line ? 1u : std::max(height >> level, 1u), volume ? std::max(depth >> level, 1u) : 1u};
        regions.push_back(region);
    }
    Graphics::RecordMemoryBarrier(context, commands, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_MEMORY_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT);
    context.Function<PFN_vkCmdCopyImage>("vkCmdCopyImage")(commands, source.Image(), srcCopyLayout, destination.Image(), dstCopyLayout, static_cast<std::uint32_t>(regions.size()), regions.data());
    source.EnsureLayout(commands, srcSaved != VK_IMAGE_LAYOUT_UNDEFINED ? srcSaved : source.DefaultLayout());
    destination.EnsureLayout(commands, dstSaved != VK_IMAGE_LAYOUT_UNDEFINED ? dstSaved : destination.DefaultLayout());
    Graphics::RecordMemoryBarrier(context, commands, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT);
    destination.SetInitialized();
}

VkImageView VulkanSurface::AttachmentView(VkFormat viewFormat, std::uint32_t level, std::uint32_t layer, std::uint32_t layers, std::string& reason) {
    if (!attachable) {
        reason = "surface is not attachable";
        return VK_NULL_HANDLE;
    }
    if (!AllowsFormat(viewFormat)) {
        reason = "attachment format requires mutable surface";
        return VK_NULL_HANDLE;
    }
    const bool volume = resource.dimension == Graphics::TextureDimension::k3D;
    const auto levels = static_cast<std::uint32_t>(std::max<std::size_t>(geometry.mips.size(), 1u));
    const auto imageLayers = volume ? std::max(std::max(geometry.imageDepth, 1u) >> level, 1u) : std::max(geometry.imageLayers, 1u);
    if (level >= levels || layers == 0u || layer + layers > imageLayers) {
        reason = "attachment outside the surface";
        return VK_NULL_HANDLE;
    }
    const auto key = std::make_tuple(static_cast<std::uint32_t>(viewFormat), level, layer, layers);
    std::lock_guard lock(mutex);
    if (const auto found = attachmentViews.find(key); found != attachmentViews.end()) return found->second;
    VkImageViewUsageCreateInfo usage{VK_STRUCTURE_TYPE_IMAGE_VIEW_USAGE_CREATE_INFO};
    usage.usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
    VkImageViewCreateInfo info{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
    info.pNext = &usage;
    info.image = image;
    info.viewType = layers > 1u || volume ? VK_IMAGE_VIEW_TYPE_2D_ARRAY : VK_IMAGE_VIEW_TYPE_2D;
    info.format = viewFormat;
    info.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, level, 1u, layer, layers};
    VkImageView created = VK_NULL_HANDLE;
    if (context.Function<PFN_vkCreateImageView>("vkCreateImageView")(context.device, &info, nullptr, &created) != VK_SUCCESS) {
        reason = "vkCreateImageView recode attachment";
        return VK_NULL_HANDLE;
    }
    attachmentViews.emplace(key, created);
    return created;
}

std::shared_ptr<void> VulkanSurface::MetadataFramebuffer(VkRenderPass renderPass, VkFormat viewFormat, std::uint32_t layer) {
    std::lock_guard lock(mutex);
    const auto found = metadataFramebuffers.find({renderPass, viewFormat, layer});
    return found != metadataFramebuffers.end() ? found->second : nullptr;
}

void VulkanSurface::SetMetadataFramebuffer(VkRenderPass renderPass, VkFormat viewFormat, std::uint32_t layer, std::shared_ptr<void> framebuffer) {
    std::lock_guard lock(mutex);
    metadataFramebuffers[{renderPass, viewFormat, layer}] = std::move(framebuffer);
}

bool Atomic64Resource(const Graphics::GuestTextureResource& resource) {
    const auto format = Graphics::ResolveTextureFormat(resource.format);
    const bool pair = format == VK_FORMAT_R32G32_UINT || format == VK_FORMAT_R32G32_SINT || format == VK_FORMAT_R32G32_SFLOAT;
    return pair && resource.dimension == Graphics::TextureDimension::k2D && resource.samples == 1u &&
        resource.mipCount == 1u && resource.baseLevel == 0u && resource.lastLevel == 0u && resource.baseArray == 0u &&
        resource.depthOrLastArray == 0u && resource.dccAddress == 0u && resource.fmaskCmaskAddress == 0u;
}

VkFormat Atomic64StorageFormat(const Graphics::Context& context) {
    if (context.formatProperties == nullptr || (!context.imageInt64Atomics && context.atomicLockTable == 0u)) return VK_FORMAT_UNDEFINED;
    const auto format = context.imageInt64Atomics ? VK_FORMAT_R64_UINT : VK_FORMAT_R32G32_UINT;
    VkFormatProperties properties{};
    context.formatProperties(context.physical, format, &properties);
    const VkFormatFeatureFlags required = VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT | (context.imageInt64Atomics ? VK_FORMAT_FEATURE_STORAGE_IMAGE_ATOMIC_BIT : 0u);
    return (properties.optimalTilingFeatures & required) == required ? format : VK_FORMAT_UNDEFINED;
}

VkImageView VulkanSurface::ShapedStorageView(std::uint32_t level, StorageShape shape, bool uintView, bool atomic, std::string& reason, std::uint32_t layer, std::uint32_t guestFormat, bool atomic64) {
    if (compressed && !blockStorage) {
        reason = "storage view of a compressed surface";
        return VK_NULL_HANDLE;
    }
    if (blockStorage && (atomic || (shape != StorageShape::Flat && !(shape == StorageShape::Array && context.blockTexelViewMultipleLayers)))) {
        reason = atomic ? "atomic storage view of a compressed surface" : "array storage view of a compressed surface";
        return VK_NULL_HANDLE;
    }
    const bool volume = resource.dimension == Graphics::TextureDimension::k3D;
    if (volume != (shape == StorageShape::Volume)) {
        reason = volume ? "flat storage view of a volume" : "volume storage view of a flat surface";
        return VK_NULL_HANDLE;
    }
    if (Line() != (shape == StorageShape::Line || shape == StorageShape::LineArray)) {
        reason = "storage view shape differs from the surface";
        return VK_NULL_HANDLE;
    }
    const auto levels = static_cast<std::uint32_t>(std::max<std::size_t>(geometry.mips.size(), 1u));
    if (level >= levels) {
        reason = "storage view past the levels";
        return VK_NULL_HANDLE;
    }
    const auto effectiveFormat = guestFormat != 0u ? guestFormat : resource.format;
    const auto storageFormat = linearStorageFormat(Graphics::ResolveTextureFormat(effectiveFormat));
    if (atomic && storageFormat != VK_FORMAT_R32_UINT && storageFormat != VK_FORMAT_R32_SINT && storageFormat != VK_FORMAT_R32_SFLOAT) {
        reason = "atomic storage view of a format that is not 32-bit single-channel";
        return VK_NULL_HANDLE;
    }
    const auto imageLayers = std::max(geometry.imageLayers, 1u);
    const bool arrayed = shape == StorageShape::Array || shape == StorageShape::LineArray;
    if (shape == StorageShape::Volume) layer = 0;
    if (layer >= imageLayers) {
        reason = "storage view past the layers";
        return VK_NULL_HANDLE;
    }
    const auto wideFormat = atomic64 ? Atomic64StorageFormat(context) : VK_FORMAT_UNDEFINED;
    if (atomic64 && (atomic || uintView || !storageUsage || shape != StorageShape::Flat || level != 0u || layer != 0u ||
        !Atomic64Resource(resource) || effectiveFormat != resource.format || storageFormat != format ||
        wideFormat == VK_FORMAT_UNDEFINED || !AllowsFormat(wideFormat))) {
        reason = "incompatible 64-bit atomic storage view";
        return VK_NULL_HANDLE;
    }
    const auto key = std::make_tuple(level, static_cast<std::uint32_t>(shape), uintView, atomic, layer, effectiveFormat, atomic64);
    std::lock_guard lock(mutex);
    if (const auto found = shapedStorageViews.find(key); found != shapedStorageViews.end()) return found->second;
    VkImageViewUsageCreateInfo usage{VK_STRUCTURE_TYPE_IMAGE_VIEW_USAGE_CREATE_INFO};
    usage.usage = VK_IMAGE_USAGE_STORAGE_BIT;
    VkImageViewCreateInfo info{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
    info.pNext = &usage;
    info.image = image;
    info.viewType = shape == StorageShape::Volume ? VK_IMAGE_VIEW_TYPE_3D : shape == StorageShape::Array ? VK_IMAGE_VIEW_TYPE_2D_ARRAY : shape == StorageShape::Line ? VK_IMAGE_VIEW_TYPE_1D : shape == StorageShape::LineArray ? VK_IMAGE_VIEW_TYPE_1D_ARRAY : VK_IMAGE_VIEW_TYPE_2D;
    const auto packed = packedStorageView(storageFormat);
    const auto uintFormat = uintView ? uintStorageView(storageFormat) : VK_FORMAT_UNDEFINED;
    info.format = atomic64 ? wideFormat : blockStorage ? blockStorageView(format) : atomic ? VK_FORMAT_R32_UINT : packed != VK_FORMAT_UNDEFINED ? packed : uintFormat != VK_FORMAT_UNDEFINED ? uintFormat : storageFormat;
    info.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, level, 1u, layer, arrayed ? imageLayers - layer : 1u};
    VkImageView created = VK_NULL_HANDLE;
    if (context.Function<PFN_vkCreateImageView>("vkCreateImageView")(context.device, &info, nullptr, &created) != VK_SUCCESS) {
        reason = "vkCreateImageView recode storage";
        return VK_NULL_HANDLE;
    }
    shapedStorageViews.emplace(key, created);
    return created;
}

std::shared_ptr<DeviceSurface> VulkanSurfaceDevice::Create(const SurfaceKey& key, std::span<const std::uint32_t, 8> words, std::string& reason) {
    try {
        return CreateFromResourceWithUsage(key, Graphics::DecodeTextureResource(words), !ColorOptimalLayoutEnabled(), reason);
    } catch (const std::exception& error) {
        reason = std::string("surface: ") + error.what();
        return nullptr;
    }
}

std::shared_ptr<DeviceSurface> VulkanSurfaceDevice::CreateStorage(const SurfaceKey& key, std::span<const std::uint32_t, 8> words, std::string& reason) {
    try {
        return CreateFromResourceWithUsage(key, Graphics::DecodeTextureResource(words), true, reason);
    } catch (const std::exception& error) {
        reason = std::string("surface: ") + error.what();
        return nullptr;
    }
}

std::shared_ptr<DeviceSurface> VulkanSurfaceDevice::CreateFromResource(const SurfaceKey& key, const Graphics::GuestTextureResource& resource, std::string& reason) {
    return CreateFromResourceWithUsage(key, resource, true, reason);
}

std::shared_ptr<DeviceSurface> VulkanSurfaceDevice::CreateFromResourceWithUsage(const SurfaceKey&, const Graphics::GuestTextureResource& resource, bool requireStorage, std::string& reason) {
    try {
        if (resource.dimension != Graphics::TextureDimension::k2D && resource.dimension != Graphics::TextureDimension::k2DArray && resource.dimension != Graphics::TextureDimension::k2DMsaa && resource.dimension != Graphics::TextureDimension::kCube && resource.dimension != Graphics::TextureDimension::k3D && resource.dimension != Graphics::TextureDimension::k1D && resource.dimension != Graphics::TextureDimension::k1DArray) {
            reason = "surface dimension";
            return nullptr;
        }
        if (Graphics::IsRepackedTextureFormat(resource.format)) {
            reason = "repacked surface";
            return nullptr;
        }
        auto geometry = Graphics::DescribeSurface(resource);
        const auto format = Graphics::SampledTextureFormat(context, resource.format);
        if (format == VK_FORMAT_UNDEFINED) {
            reason = "surface format";
            return nullptr;
        }
        return std::make_shared<VulkanSurface>(context, resource, std::move(geometry), format, resource.samples <= 1u && (requireStorage || !ColorOptimalLayoutEnabled()));
    } catch (const std::exception& error) {
        reason = std::string("surface: ") + error.what();
        return nullptr;
    }
}

}
