#include "prx/libSceAgcDriver/Unified/include/MetadataClears.hpp"
#include "prx/libSceAgcDriver/Execution/include/GuestMemory.hpp"
#include "prx/libSceAgcDriver/Graphics/include/DccMetadata.hpp"
#include "prx/libSceAgcDriver/Graphics/include/Pipeline.hpp"
#include "prx/libSceAgcDriver/Graphics/include/Recorder.hpp"
#include "prx/libSceAgcDriver/Graphics/include/Resources.hpp"
#include "prx/libSceAgcDriver/Graphics/include/TextureDetiler.hpp"
#include "prx/libSceAgcDriver/Graphics/include/TextureFormat.hpp"
#include "prx/libSceAgcDriver/Unified/include/CommandEncoder.hpp"
#include "prx/libSceAgcDriver/Unified/include/RouteMemory.hpp"
#include "prx/libSceAgcDriver/Unified/include/VulkanImages.hpp"
#include "prx/libSceAgcDriver/Unified/shaders/CmaskColorClearFloatFrag_spv.h"
#include "prx/libSceAgcDriver/Unified/shaders/CmaskColorClearSintFrag_spv.h"
#include "prx/libSceAgcDriver/Unified/shaders/CmaskColorClearUintFrag_spv.h"
#include "prx/libSceAgcDriver/Unified/shaders/CmaskColorClearVert_spv.h"
#include "prx/libSceAgcDriver/Unified/shaders/DccClear_spv.h"
#include "prx/libSceAgcDriver/Unified/shaders/DccClearVolume_spv.h"
#include "prx/libSceAgcDriver/Unified/shaders/DccColorClearFloatFrag_spv.h"
#include "prx/libSceAgcDriver/Unified/shaders/DccColorClearSintFrag_spv.h"
#include "prx/libSceAgcDriver/Unified/shaders/DccColorClearUintFrag_spv.h"
#include "prx/libSceAgcDriver/Unified/shaders/DccColorClearVert_spv.h"
#include "prx/libSceAgcDriver/Unified/shaders/DccScan_spv.h"
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <shared_mutex>
#include <string_view>
#include <utility>

namespace AgcDriver::Unified::Images {

namespace {

constexpr std::uint32_t GroupSize = 64;
constexpr std::uint32_t MaxGroups = 65535;
constexpr std::uint32_t SetsPerPool = 64;
constexpr std::uint32_t ResultSlots = 512;
constexpr std::uint32_t MaxOptimalSlices = 16;
constexpr std::array<VkDynamicState, 2> OptimalDynamicStates{VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};

struct Push {
    std::uint32_t base = 0;
    std::uint32_t count = 0;
    std::uint32_t width = 0;
    std::uint32_t height = 0;
    std::uint32_t mode = 0;
    std::uint32_t slices = 1;
    std::uint32_t overExpanded = 0;
    std::uint32_t reserved = 0;
    std::uint32_t patterns[5][4]{};
};

struct DccScanPush {
    std::uint32_t base = 0;
    std::uint32_t count = 0;
    std::uint32_t overExpanded = 0;
    std::uint32_t diag = 0;
};

struct DccOptPush {
    std::uint32_t base = 0;
    std::uint32_t count = 0;
    std::uint32_t overExpanded = 0;
    std::uint32_t diag = 0;
    std::uint32_t patterns[5][4]{};
};

struct CmaskOptPush {
    std::uint32_t base = 0;
    std::uint32_t width = 0;
    std::uint32_t height = 0;
    std::uint32_t blocksPerRow = 0;
    std::uint32_t slice = 0;
    std::uint32_t pad0 = 0;
    std::uint32_t pad1 = 0;
    std::uint32_t pad2 = 0;
    std::uint32_t clearBits[4]{};
};

VkFormat linearAttachFormat(VkFormat format) {
    switch (format) {
        case VK_FORMAT_R8G8B8A8_SRGB: return VK_FORMAT_R8G8B8A8_UNORM;
        case VK_FORMAT_B8G8R8A8_SRGB: return VK_FORMAT_B8G8R8A8_UNORM;
        case VK_FORMAT_A8B8G8R8_SRGB_PACK32: return VK_FORMAT_A8B8G8R8_UNORM_PACK32;
        case VK_FORMAT_R8_SRGB: return VK_FORMAT_R8_UNORM;
        case VK_FORMAT_R8G8_SRGB: return VK_FORMAT_R8G8_UNORM;
        default: return format;
    }
}

std::uint32_t floatBits(float value) {
    std::uint32_t bits = 0;
    std::memcpy(&bits, &value, sizeof(bits));
    return bits;
}

bool halfToFloatBits(std::uint16_t raw, std::uint32_t& bits) {
    const std::uint32_t sign = (static_cast<std::uint32_t>(raw) >> 15u) & 1u;
    const std::uint32_t exp = (static_cast<std::uint32_t>(raw) >> 10u) & 0x1fu;
    std::uint32_t mant = static_cast<std::uint32_t>(raw) & 0x3ffu;
    if (exp == 0u) {
        if (mant == 0u) {
            bits = sign << 31u;
            return true;
        }
        std::uint32_t e = 113u;
        while ((mant & 0x400u) == 0u) {
            mant <<= 1u;
            --e;
        }
        mant &= 0x3ffu;
        bits = (sign << 31u) | (e << 23u) | (mant << 13u);
        return true;
    }
    if (exp == 31u) {
        if (mant != 0u) return false;
        bits = (sign << 31u) | 0x7f800000u;
        return true;
    }
    bits = (sign << 31u) | ((exp + 112u) << 23u) | (mant << 13u);
    return true;
}

bool ufloatToFloatBits(std::uint32_t raw, std::uint32_t mantBits, std::uint32_t& bits) {
    const std::uint32_t exp = raw >> mantBits;
    const std::uint32_t mant = raw & ((1u << mantBits) - 1u);
    if (exp == 0u) {
        if (mant == 0u) {
            bits = 0u;
            return true;
        }
        const float value = static_cast<float>(mant) / static_cast<float>(1u << (14u + mantBits));
        bits = floatBits(value);
        return true;
    }
    if (exp == 31u) {
        if (mant != 0u) return false;
        bits = 0x7f800000u;
        return true;
    }
    bits = ((exp + 112u) << 23u) | (mant << (23u - mantBits));
    return true;
}

bool unpackAttachmentColor(VkFormat attachFormat, std::span<const std::byte> texel, std::uint32_t (&out)[4], std::uint32_t& kindIndex) {
    std::memset(out, 0, sizeof(out));
    const auto u8At = [&](std::size_t idx) -> std::uint8_t { return static_cast<std::uint8_t>(texel[idx]); };
    const auto u16At = [&](std::size_t idx) -> std::uint16_t {
        std::uint16_t v = 0;
        std::memcpy(&v, texel.data() + idx * 2u, 2u);
        return v;
    };
    const auto u32At = [&](std::size_t idx) -> std::uint32_t {
        std::uint32_t v = 0;
        std::memcpy(&v, texel.data() + idx * 4u, 4u);
        return v;
    };
    const auto unpackUnorm8 = [&](std::size_t channels, bool bgra) {
        if (texel.size() < channels) return false;
        kindIndex = 0u;
        for (std::size_t c = 0; c < channels; ++c) {
            const std::size_t dst = bgra ? (c == 0u ? 2u : c == 2u ? 0u : c) : c;
            out[dst] = floatBits(static_cast<float>(u8At(c)) / 255.0f);
        }
        return true;
    };
    const auto unpackSnorm8 = [&](std::size_t channels) {
        if (texel.size() < channels) return false;
        kindIndex = 0u;
        for (std::size_t c = 0; c < channels; ++c) {
            const auto s = static_cast<std::int8_t>(u8At(c));
            if (s == -128) return false;
            out[c] = floatBits(static_cast<float>(s) / 127.0f);
        }
        return true;
    };
    const auto unpackUint8 = [&](std::size_t channels) {
        if (texel.size() < channels) return false;
        kindIndex = 1u;
        for (std::size_t c = 0; c < channels; ++c) out[c] = static_cast<std::uint32_t>(u8At(c));
        return true;
    };
    const auto unpackSint8 = [&](std::size_t channels) {
        if (texel.size() < channels) return false;
        kindIndex = 2u;
        for (std::size_t c = 0; c < channels; ++c) out[c] = static_cast<std::uint32_t>(static_cast<std::int32_t>(static_cast<std::int8_t>(u8At(c))));
        return true;
    };
    const auto unpackUnorm16 = [&](std::size_t channels) {
        if (texel.size() < channels * 2u) return false;
        kindIndex = 0u;
        for (std::size_t c = 0; c < channels; ++c) out[c] = floatBits(static_cast<float>(u16At(c)) / 65535.0f);
        return true;
    };
    const auto unpackSnorm16 = [&](std::size_t channels) {
        if (texel.size() < channels * 2u) return false;
        kindIndex = 0u;
        for (std::size_t c = 0; c < channels; ++c) {
            const auto s = static_cast<std::int16_t>(u16At(c));
            if (s == -32768) return false;
            out[c] = floatBits(static_cast<float>(s) / 32767.0f);
        }
        return true;
    };
    const auto unpackUint16 = [&](std::size_t channels) {
        if (texel.size() < channels * 2u) return false;
        kindIndex = 1u;
        for (std::size_t c = 0; c < channels; ++c) out[c] = static_cast<std::uint32_t>(u16At(c));
        return true;
    };
    const auto unpackSint16 = [&](std::size_t channels) {
        if (texel.size() < channels * 2u) return false;
        kindIndex = 2u;
        for (std::size_t c = 0; c < channels; ++c) out[c] = static_cast<std::uint32_t>(static_cast<std::int32_t>(static_cast<std::int16_t>(u16At(c))));
        return true;
    };
    const auto unpackFloat16 = [&](std::size_t channels) {
        if (texel.size() < channels * 2u) return false;
        kindIndex = 0u;
        for (std::size_t c = 0; c < channels; ++c) {
            if (!halfToFloatBits(u16At(c), out[c])) return false;
        }
        return true;
    };
    const auto unpackUint32 = [&](std::size_t channels) {
        if (texel.size() < channels * 4u) return false;
        kindIndex = 1u;
        for (std::size_t c = 0; c < channels; ++c) out[c] = u32At(c);
        return true;
    };
    const auto unpackSint32 = [&](std::size_t channels) {
        if (texel.size() < channels * 4u) return false;
        kindIndex = 2u;
        for (std::size_t c = 0; c < channels; ++c) out[c] = u32At(c);
        return true;
    };
    const auto unpackFloat32 = [&](std::size_t channels) {
        if (texel.size() < channels * 4u) return false;
        kindIndex = 0u;
        for (std::size_t c = 0; c < channels; ++c) {
            const std::uint32_t w = u32At(c);
            if ((w & 0x7fffffffu) > 0x7f800000u) return false;
            out[c] = w;
        }
        return true;
    };
    switch (attachFormat) {
        case VK_FORMAT_R8_UNORM: return unpackUnorm8(1u, false);
        case VK_FORMAT_R8_SNORM: return unpackSnorm8(1u);
        case VK_FORMAT_R8_UINT: return unpackUint8(1u);
        case VK_FORMAT_R8_SINT: return unpackSint8(1u);
        case VK_FORMAT_R8G8_UNORM: return unpackUnorm8(2u, false);
        case VK_FORMAT_R8G8_SNORM: return unpackSnorm8(2u);
        case VK_FORMAT_R8G8_UINT: return unpackUint8(2u);
        case VK_FORMAT_R8G8_SINT: return unpackSint8(2u);
        case VK_FORMAT_R8G8B8A8_UNORM:
        case VK_FORMAT_A8B8G8R8_UNORM_PACK32: return unpackUnorm8(4u, false);
        case VK_FORMAT_B8G8R8A8_UNORM: return unpackUnorm8(4u, true);
        case VK_FORMAT_R8G8B8A8_SNORM: return unpackSnorm8(4u);
        case VK_FORMAT_R8G8B8A8_UINT: return unpackUint8(4u);
        case VK_FORMAT_R8G8B8A8_SINT: return unpackSint8(4u);
        case VK_FORMAT_R16_UNORM: return unpackUnorm16(1u);
        case VK_FORMAT_R16_SNORM: return unpackSnorm16(1u);
        case VK_FORMAT_R16_UINT: return unpackUint16(1u);
        case VK_FORMAT_R16_SINT: return unpackSint16(1u);
        case VK_FORMAT_R16_SFLOAT: return unpackFloat16(1u);
        case VK_FORMAT_R16G16_UNORM: return unpackUnorm16(2u);
        case VK_FORMAT_R16G16_SNORM: return unpackSnorm16(2u);
        case VK_FORMAT_R16G16_UINT: return unpackUint16(2u);
        case VK_FORMAT_R16G16_SINT: return unpackSint16(2u);
        case VK_FORMAT_R16G16_SFLOAT: return unpackFloat16(2u);
        case VK_FORMAT_R16G16B16A16_UNORM: return unpackUnorm16(4u);
        case VK_FORMAT_R16G16B16A16_SNORM: return unpackSnorm16(4u);
        case VK_FORMAT_R16G16B16A16_UINT: return unpackUint16(4u);
        case VK_FORMAT_R16G16B16A16_SINT: return unpackSint16(4u);
        case VK_FORMAT_R16G16B16A16_SFLOAT: return unpackFloat16(4u);
        case VK_FORMAT_R32_UINT: return unpackUint32(1u);
        case VK_FORMAT_R32_SINT: return unpackSint32(1u);
        case VK_FORMAT_R32_SFLOAT: return unpackFloat32(1u);
        case VK_FORMAT_R32G32_UINT: return unpackUint32(2u);
        case VK_FORMAT_R32G32_SINT: return unpackSint32(2u);
        case VK_FORMAT_R32G32_SFLOAT: return unpackFloat32(2u);
        case VK_FORMAT_R32G32B32A32_UINT: return unpackUint32(4u);
        case VK_FORMAT_R32G32B32A32_SINT: return unpackSint32(4u);
        case VK_FORMAT_R32G32B32A32_SFLOAT: return unpackFloat32(4u);
        case VK_FORMAT_B10G11R11_UFLOAT_PACK32: {
            if (texel.size() < 4u) return false;
            kindIndex = 0u;
            const std::uint32_t w = u32At(0u);
            return ufloatToFloatBits(w & 0x7ffu, 6u, out[0]) && ufloatToFloatBits((w >> 11u) & 0x7ffu, 6u, out[1]) && ufloatToFloatBits((w >> 22u) & 0x3ffu, 5u, out[2]);
        }
        case VK_FORMAT_A2B10G10R10_UNORM_PACK32:
        case VK_FORMAT_A2R10G10B10_UNORM_PACK32: {
            if (texel.size() < 4u) return false;
            kindIndex = 0u;
            const std::uint32_t w = u32At(0u);
            const bool bgra = attachFormat == VK_FORMAT_A2R10G10B10_UNORM_PACK32;
            const std::uint32_t c0 = floatBits(static_cast<float>(w & 0x3ffu) / 1023.0f);
            const std::uint32_t c1 = floatBits(static_cast<float>((w >> 10u) & 0x3ffu) / 1023.0f);
            const std::uint32_t c2 = floatBits(static_cast<float>((w >> 20u) & 0x3ffu) / 1023.0f);
            const std::uint32_t c3 = floatBits(static_cast<float>((w >> 30u) & 0x3u) / 3.0f);
            out[0] = bgra ? c2 : c0;
            out[1] = c1;
            out[2] = bgra ? c0 : c2;
            out[3] = c3;
            return true;
        }
        case VK_FORMAT_A2B10G10R10_UINT_PACK32: {
            if (texel.size() < 4u) return false;
            kindIndex = 1u;
            const std::uint32_t w = u32At(0u);
            out[0] = w & 0x3ffu;
            out[1] = (w >> 10u) & 0x3ffu;
            out[2] = (w >> 20u) & 0x3ffu;
            out[3] = (w >> 30u) & 0x3u;
            return true;
        }
        default: return false;
    }
}

bool keepsEarlyWrites() {
    static const bool on = [] {
        const char* value = std::getenv("APS5_RECODE_METADATA_EARLY_WRITES");
        return value == nullptr || std::strcmp(value, "0") != 0;
    }();
    return on;
}

constexpr std::size_t EarlyWrites = 256;
constexpr std::size_t PendingWrites = 32;

bool couldClearMetadata(std::uint64_t address, std::uint64_t size) {
    return (address & 255u) == 0u && size >= 256u && size <= (8ull << 20u);
}

bool sliceClears() {
    static const bool on = std::getenv("APS5_RECODE_NO_SLICE_CLEARS") == nullptr;
    return on;
}

}

struct MetadataClears::PoolCache {
    VkDevice device = VK_NULL_HANDLE;
    PFN_vkDestroyDescriptorPool destroyPool = nullptr;
    PFN_vkResetDescriptorPool resetPool = nullptr;
    SrwMutex mutex;
    std::vector<VkDescriptorPool> freePools;
    bool alive = true;

    ~PoolCache() {
        for (const auto handle : freePools) {
            if (handle != VK_NULL_HANDLE) destroyPool(device, handle, nullptr);
        }
    }

    void Close() {
        std::vector<VkDescriptorPool> leftover;
        {
            std::lock_guard lock(mutex);
            alive = false;
            leftover = std::move(freePools);
        }
        for (const auto handle : leftover) {
            if (handle != VK_NULL_HANDLE) destroyPool(device, handle, nullptr);
        }
    }

    VkDescriptorPool Take() {
        std::lock_guard lock(mutex);
        if (freePools.empty()) return VK_NULL_HANDLE;
        const auto handle = freePools.back();
        freePools.pop_back();
        return handle;
    }

    void Recycle(VkDescriptorPool handle, bool discarded) {
        if (handle == VK_NULL_HANDLE) return;
        {
            std::lock_guard lock(mutex);
            if (alive && freePools.size() < 16u) {
                const auto result = discarded ? resetPool(device, handle, 0u) : CommandEncoder::ResetCompletedDescriptorPool(device, handle, 0u, resetPool);
                if (result == VK_SUCCESS) {
                    freePools.push_back(handle);
                    return;
                }
            }
        }
        destroyPool(device, handle, nullptr);
    }

    struct Holder {
        std::shared_ptr<PoolCache> cache;
        VkDescriptorPool pool = VK_NULL_HANDLE;
        bool discarded = false;

        ~Holder() {
            if (cache != nullptr) cache->Recycle(pool, discarded);
        }
    };
};

namespace {

VkPipelineStageFlags shaderConsumers(const Graphics::Context& context) {
    VkPipelineStageFlags stages = VK_PIPELINE_STAGE_VERTEX_SHADER_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT;
    if (context.tessellationShader) stages |= VK_PIPELINE_STAGE_TESSELLATION_CONTROL_SHADER_BIT | VK_PIPELINE_STAGE_TESSELLATION_EVALUATION_SHADER_BIT;
    return stages;
}

void groups(std::uint64_t invocations, std::uint32_t& x, std::uint32_t& y) {
    const auto total = std::max<std::uint64_t>((invocations + GroupSize - 1u) / GroupSize, 1u);
    x = static_cast<std::uint32_t>(std::min<std::uint64_t>(total, MaxGroups));
    y = static_cast<std::uint32_t>((total + x - 1u) / x);
}

std::string notResident(const char* what, std::uint64_t address, std::uint64_t bytes) {
    std::uint64_t committed = 0;
    for (const auto& [begin, end] : GuestMemory::CommittedRanges(address, static_cast<std::size_t>(bytes))) committed += end - begin;
    char text[160];
    std::snprintf(text, sizeof(text), "%s memory not resident (0x%llx+0x%llx, 0x%llx bytes committed)", what, static_cast<unsigned long long>(address), static_cast<unsigned long long>(bytes), static_cast<unsigned long long>(committed));
    return text;
}

bool pack(std::span<const std::byte> bytes, std::uint32_t (&pattern)[4]) {
    if (bytes.size() > 16u) return false;
    std::memset(pattern, 0, sizeof(pattern));
    std::memcpy(pattern, bytes.data(), bytes.size());
    return true;
}

}

bool MetadataClearsOn() {
    static const bool on = [] {
        const char* value = std::getenv("APS5_RECODE_METADATA_CLEARS");
        return value == nullptr || std::string_view(value) != "0";
    }();
    return on;
}

bool OptimalMetadataClearsOn() {
    static const bool on = [] {
        const char* value = std::getenv("APS5_RECODE_OPTIMAL_METADATA_CLEARS");
        return value == nullptr || *value == '\0' || std::string_view(value) != "0";
    }();
    return on;
}

MetadataClears::MetadataClears(const Graphics::Context& context) : context(context), detiler(std::make_unique<Graphics::TextureDetiler>(context)) {
    poolCache = std::make_shared<PoolCache>();
    poolCache->device = context.device;
    poolCache->destroyPool = context.Function<PFN_vkDestroyDescriptorPool>("vkDestroyDescriptorPool");
    poolCache->resetPool = context.Function<PFN_vkResetDescriptorPool>("vkResetDescriptorPool");
    optPoolCache = std::make_shared<PoolCache>();
    optPoolCache->device = context.device;
    optPoolCache->destroyPool = poolCache->destroyPool;
    optPoolCache->resetPool = poolCache->resetPool;
}

MetadataClears::~MetadataClears() {
    if (poolCache != nullptr) poolCache->Close();
    if (optPoolCache != nullptr) optPoolCache->Close();
    resultRing.reset();
    const auto destroyPipeline = context.Function<PFN_vkDestroyPipeline>("vkDestroyPipeline");
    const auto destroyRenderPass = context.Function<PFN_vkDestroyRenderPass>("vkDestroyRenderPass");
    const auto destroyShaderModule = context.Function<PFN_vkDestroyShaderModule>("vkDestroyShaderModule");
    const auto destroyPipelineLayout = context.Function<PFN_vkDestroyPipelineLayout>("vkDestroyPipelineLayout");
    const auto destroySetLayout = context.Function<PFN_vkDestroyDescriptorSetLayout>("vkDestroyDescriptorSetLayout");
    for (auto& [format, pass] : optimalPasses) {
        if (pass.dcc != VK_NULL_HANDLE) destroyPipeline(context.device, pass.dcc, nullptr);
        if (pass.cmask != VK_NULL_HANDLE) destroyPipeline(context.device, pass.cmask, nullptr);
        if (pass.renderPass != VK_NULL_HANDLE) destroyRenderPass(context.device, pass.renderPass, nullptr);
    }
    if (dccScanPipeline != VK_NULL_HANDLE) destroyPipeline(context.device, dccScanPipeline, nullptr);
    if (dccOptVert != VK_NULL_HANDLE) destroyShaderModule(context.device, dccOptVert, nullptr);
    for (auto& mod : dccOptFrags) {
        if (mod != VK_NULL_HANDLE) destroyShaderModule(context.device, mod, nullptr);
    }
    if (cmaskOptVert != VK_NULL_HANDLE) destroyShaderModule(context.device, cmaskOptVert, nullptr);
    for (auto& mod : cmaskOptFrags) {
        if (mod != VK_NULL_HANDLE) destroyShaderModule(context.device, mod, nullptr);
    }
    if (dccScanLayout != VK_NULL_HANDLE) destroyPipelineLayout(context.device, dccScanLayout, nullptr);
    if (dccOptClearLayout != VK_NULL_HANDLE) destroyPipelineLayout(context.device, dccOptClearLayout, nullptr);
    if (cmaskOptClearLayout != VK_NULL_HANDLE) destroyPipelineLayout(context.device, cmaskOptClearLayout, nullptr);
    if (dccOptSetLayout != VK_NULL_HANDLE) destroySetLayout(context.device, dccOptSetLayout, nullptr);
    if (cmaskOptSetLayout != VK_NULL_HANDLE) destroySetLayout(context.device, cmaskOptSetLayout, nullptr);
    if (pipeline != VK_NULL_HANDLE) destroyPipeline(context.device, pipeline, nullptr);
    if (volumePipeline != VK_NULL_HANDLE) destroyPipeline(context.device, volumePipeline, nullptr);
    if (pipelineLayout != VK_NULL_HANDLE) destroyPipelineLayout(context.device, pipelineLayout, nullptr);
    if (setLayout != VK_NULL_HANDLE) destroySetLayout(context.device, setLayout, nullptr);
}

namespace {

bool dropsStaleTargets() {
    static const bool on = std::getenv("APS5_RECODE_METADATA_KEEP_STALE_TARGETS") == nullptr;
    return on;
}

}

void MetadataClears::Forget(std::uint64_t target) {
    if (!dropsStaleTargets()) return;
    std::lock_guard lock(mutex);
    forgetLocked(target);
}

void MetadataClears::forgetLocked(std::uint64_t address) {
    const auto found = targets.find(address);
    if (found == targets.end()) return;
    auto& target = found->second;
    carryPendingLocked(target);
    bool erased = false;
    if (target.dcc != 0u) {
        if (spans.erase({target.dcc, address * 2u}) != 0u) erased = true;
        flatSpansDirty = true;
    }
    if (target.cmask != 0u) {
        if (spans.erase({target.cmask, address * 2u + 1u}) != 0u) erased = true;
        flatSpansDirty = true;
    }
    setPending(address, target, false, false);
    flatSpansDirty = true;
    targets.erase(found);
    if (erased) noteSpanErasedLocked();
}

bool MetadataClears::detachOthersLocked(std::uint64_t owner, std::uint64_t begin, std::uint64_t bytes) {
    if (begin == 0u || bytes == 0u) return false;
    std::vector<std::pair<std::uint64_t, std::uint64_t>> stale;
    const auto from = begin > longestSpan ? begin - longestSpan : 0u;
    for (auto span = spans.lower_bound({from, 0u}); span != spans.end() && span->first.first < begin + bytes; ++span) {
        if (span->second.end > begin && span->first.second / 2u != owner) stale.push_back(span->first);
    }
    for (const auto& key : stale) {
        spans.erase(key);
        flatSpansDirty = true;
        const auto found = targets.find(key.second / 2u);
        if (found == targets.end()) continue;
        auto& other = found->second;
        carryPendingLocked(other);
        if ((key.second & 1u) != 0u) {
            other.cmask = 0u;
            other.cmaskBytes = 0u;
            setPending(found->first, other, other.dccPending, false);
        } else {
            other.dcc = 0u;
            other.dccKeys = 0u;
            setPending(found->first, other, false, other.cmaskPending);
        }
        if (other.dcc == 0u && other.cmask == 0u) targets.erase(found);
    }
    return !stale.empty();
}

void MetadataClears::NoteTarget(const Graphics::ColorTarget& color) {
    if (color.dccAddress == 0u && (color.cmaskAddress == 0u || !color.cmaskFastClear)) {
        Forget(color.address);
        return;
    }
    const auto dccKeys = color.dccAddress != 0u ? Graphics::DccKeyBytes(color.bytes) : 0u;
    const auto cmask = color.cmaskFastClear ? color.cmaskAddress : 0u;
    const auto cmaskBytes = color.cmaskFastClear ? color.cmaskBytes : 0u;
    std::lock_guard lock(mutex);
    const auto consumeEarly = [&](Target& target) {
        if (!keepsEarlyWrites() || earlyWrites.empty()) {
            target.checkedEarlySerial = earlyWriteSerial;
            return;
        }
        const auto covered = [&](std::uint64_t begin, std::uint64_t bytes) {
            return begin != 0u && bytes != 0u && std::ranges::any_of(earlyWrites, [&](const auto& write) { return write.first < begin + bytes && begin < write.second; });
        };
        if (!target.dccPending && covered(target.dcc, target.dccKeys)) {
            setPending(color.address, target, true, target.cmaskPending);
            counts.pendingDcc++;
            counts.earlyWrites++;
        }
        if (!target.cmaskPending && covered(target.cmask, target.cmaskBytes)) {
            setPending(color.address, target, target.dccPending, true);
            counts.pendingCmask++;
            counts.earlyWrites++;
        }
        const auto erasedEarly = std::erase_if(earlyWrites, [&](const auto& write) {
            return (target.dcc != 0u && write.first < target.dcc + target.dccKeys && target.dcc < write.second) || (target.cmask != 0u && write.first < target.cmask + target.cmaskBytes && target.cmask < write.second);
        });
        if (erasedEarly != 0u) publishLastEarlyLocked(0u, 0u);
        earlyNext = std::min(earlyNext, earlyWrites.size());
        target.checkedEarlySerial = earlyWriteSerial;
    };
    if (const auto existing = targets.find(color.address); existing != targets.end()) {
        auto& current = existing->second;
        if (current.bytes == color.bytes && current.dcc == color.dccAddress && current.dccKeys == dccKeys && current.cmask == cmask && current.cmaskBytes == cmaskBytes) {
            current.format = color.format;
            current.elementBytes = color.elementBytes;
            current.alphaOnMsb = color.dccAlphaOnMsb;
            current.clearWords = color.clearWords;
            current.checkedEarlySerial = earlyWriteSerial;
            return;
        }
    }
    bool erasedSpan = false;
    if (dropsStaleTargets()) {
        if (detachOthersLocked(color.address, color.dccAddress, dccKeys)) erasedSpan = true;
        if (color.cmaskFastClear && detachOthersLocked(color.address, color.cmaskAddress, cmaskBytes)) erasedSpan = true;
    }
    auto& target = targets[color.address];
    carryPendingLocked(target);
    if (target.dcc != 0u) {
        if (spans.erase({target.dcc, color.address * 2u}) != 0u) erasedSpan = true;
        flatSpansDirty = true;
    }
    if (target.cmask != 0u) {
        if (spans.erase({target.cmask, color.address * 2u + 1u}) != 0u) erasedSpan = true;
        flatSpansDirty = true;
    }
    if (target.bytes != color.bytes || target.dcc != color.dccAddress) setPending(color.address, target, false, target.cmaskPending);
    if (target.bytes != color.bytes || target.cmask != cmask) setPending(color.address, target, target.dccPending, false);
    target.bytes = color.bytes;
    target.dcc = color.dccAddress;
    target.dccKeys = dccKeys;
    target.cmask = cmask;
    target.cmaskBytes = cmaskBytes;
    target.format = color.format;
    target.elementBytes = color.elementBytes;
    target.alphaOnMsb = color.dccAlphaOnMsb;
    target.clearWords = color.clearWords;
    consumeEarly(target);
    if (target.dcc != 0u) {
        spans[{target.dcc, color.address * 2u}] = {target.dcc + target.dccKeys, &target};
        longestSpan = std::max(longestSpan, target.dccKeys);
        flatSpansDirty = true;
    }
    if (target.cmask != 0u) {
        spans[{target.cmask, color.address * 2u + 1u}] = {target.cmask + target.cmaskBytes, &target};
        longestSpan = std::max(longestSpan, target.cmaskBytes);
        flatSpansDirty = true;
    }
    if (erasedSpan && (spans.empty() || ++spanFilterStaleCount >= 64u)) {
        rebuildSpanFilterLocked();
    } else {
        if (target.dcc != 0u && target.dccKeys != 0u) addSpanToFilterLocked(target.dcc, target.dcc + target.dccKeys);
        if (target.cmask != 0u && target.cmaskBytes != 0u) addSpanToFilterLocked(target.cmask, target.cmask + target.cmaskBytes);
    }
}

void MetadataClears::publishLastEarlyLocked(std::uint64_t begin, std::uint64_t end) noexcept {
    const auto seq = lastEarlySeq.load(std::memory_order_relaxed);
    lastEarlySeq.store(seq + 1u, std::memory_order_relaxed);
    std::atomic_thread_fence(std::memory_order_release);
    lastEarlyBegin.store(begin, std::memory_order_relaxed);
    lastEarlyEnd.store(end, std::memory_order_relaxed);
    lastEarlySeq.store(seq + 2u, std::memory_order_release);
}

bool MetadataClears::matchesLastEarlyFast(std::uint64_t begin, std::uint64_t end) const noexcept {
    const auto seq = lastEarlySeq.load(std::memory_order_acquire);
    if ((seq & 1u) != 0u || seq == 0u) return false;
    const auto cachedBegin = lastEarlyBegin.load(std::memory_order_relaxed);
    const auto cachedEnd = lastEarlyEnd.load(std::memory_order_relaxed);
    std::atomic_thread_fence(std::memory_order_acquire);
    return lastEarlySeq.load(std::memory_order_relaxed) == seq && cachedEnd != 0u && cachedBegin == begin && cachedEnd == end;
}

void MetadataClears::addSpanToFilterLocked(std::uint64_t begin, std::uint64_t end) {
    if (end <= begin) return;
    const auto firstPage = begin >> 16u;
    const auto lastPage = (end - 1u) >> 16u;
    if (lastPage - firstPage >= 4096u) {
        for (auto& word : spanBloom) word.store(~std::uint64_t{0}, std::memory_order_release);
    } else {
        for (auto p = firstPage; p <= lastPage; ++p) {
            const auto bit1 = spanBloomBit1(p);
            auto& word1 = spanBloom[bit1 >> 6u];
            word1.store(word1.load(std::memory_order_relaxed) | (std::uint64_t{1} << (bit1 & 63u)), std::memory_order_release);
            const auto bit2 = spanBloomBit2(p);
            auto& word2 = spanBloom[bit2 >> 6u];
            word2.store(word2.load(std::memory_order_relaxed) | (std::uint64_t{1} << (bit2 & 63u)), std::memory_order_release);
        }
    }
    const auto firstRegion = begin >> 21u;
    const auto lastRegion = (end - 1u) >> 21u;
    if (lastRegion - firstRegion >= 4096u) {
        for (auto& word : regionBloom) word.store(~std::uint64_t{0}, std::memory_order_release);
    } else {
        for (auto r = firstRegion; r <= lastRegion; ++r) {
            const auto bit1 = regionBloomBit1(r);
            auto& word1 = regionBloom[bit1 >> 6u];
            word1.store(word1.load(std::memory_order_relaxed) | (std::uint64_t{1} << (bit1 & 63u)), std::memory_order_release);
            const auto bit2 = regionBloomBit2(r);
            auto& word2 = regionBloom[bit2 >> 6u];
            word2.store(word2.load(std::memory_order_relaxed) | (std::uint64_t{1} << (bit2 & 63u)), std::memory_order_release);
        }
    }
    const auto curLo = spanMin.load(std::memory_order_relaxed);
    if (begin < curLo) spanMin.store(begin, std::memory_order_release);
    const auto curHi = spanMax.load(std::memory_order_relaxed);
    if (end > curHi) spanMax.store(end, std::memory_order_release);
}

void MetadataClears::noteSpanErasedLocked() {
    if (spans.empty()) {
        for (auto& word : spanBloom) word.store(0u, std::memory_order_release);
        for (auto& word : regionBloom) word.store(0u, std::memory_order_release);
        spanMin.store(~std::uint64_t{0}, std::memory_order_release);
        spanMax.store(0u, std::memory_order_release);
        spanFilterStaleCount = 0u;
        return;
    }
    if (++spanFilterStaleCount >= 64u) rebuildSpanFilterLocked();
}

void MetadataClears::rebuildSpanFilterLocked() {
    spanFilterStaleCount = 0u;
    std::uint64_t lo = ~std::uint64_t{0};
    std::uint64_t hi = 0u;
    std::array<std::uint64_t, SpanBloomWords> bloom{};
    std::array<std::uint64_t, SpanBloomWords> regBloom{};
    for (const auto& [key, entry] : spans) {
        const auto spanEnd = entry.end;
        lo = std::min(lo, key.first);
        hi = std::max(hi, spanEnd);
        const auto firstPage = key.first >> 16u;
        const auto lastPage = (spanEnd - 1u) >> 16u;
        if (lastPage - firstPage >= 4096u) {
            bloom.fill(~std::uint64_t{0});
        } else {
            for (auto p = firstPage; p <= lastPage; ++p) {
                const auto bit1 = spanBloomBit1(p);
                bloom[bit1 >> 6u] |= std::uint64_t{1} << (bit1 & 63u);
                const auto bit2 = spanBloomBit2(p);
                bloom[bit2 >> 6u] |= std::uint64_t{1} << (bit2 & 63u);
            }
        }
        const auto firstRegion = key.first >> 21u;
        const auto lastRegion = (spanEnd - 1u) >> 21u;
        if (lastRegion - firstRegion >= 4096u) {
            regBloom.fill(~std::uint64_t{0});
        } else {
            for (auto r = firstRegion; r <= lastRegion; ++r) {
                const auto bit1 = regionBloomBit1(r);
                regBloom[bit1 >> 6u] |= std::uint64_t{1} << (bit1 & 63u);
                const auto bit2 = regionBloomBit2(r);
                regBloom[bit2 >> 6u] |= std::uint64_t{1} << (bit2 & 63u);
            }
        }
    }
    for (std::size_t word = 0; word < bloom.size(); ++word) spanBloom[word].store(bloom[word], std::memory_order_release);
    for (std::size_t word = 0; word < regBloom.size(); ++word) regionBloom[word].store(regBloom[word], std::memory_order_release);
    spanMin.store(lo, std::memory_order_release);
    spanMax.store(hi, std::memory_order_release);
}

bool MetadataClears::mayOverlapSpans(std::uint64_t address, std::uint64_t size) const noexcept {
    const auto hi = spanMax.load(std::memory_order_acquire);
    if (hi == 0u || address >= hi) return false;
    const auto end = address <= std::numeric_limits<std::uint64_t>::max() - size ? address + size : std::numeric_limits<std::uint64_t>::max();
    const auto lo = spanMin.load(std::memory_order_acquire);
    if (end <= lo) return false;
    const auto firstPage = address >> 16u;
    const auto lastPage = (end - 1u) >> 16u;
    if (lastPage - firstPage >= 64u) {
        const auto firstRegion = address >> 21u;
        const auto lastRegion = (end - 1u) >> 21u;
        if (lastRegion - firstRegion >= 256u) return true;
        for (auto r = firstRegion; r <= lastRegion; ++r) {
            const auto bit1 = regionBloomBit1(r);
            if ((regionBloom[bit1 >> 6u].load(std::memory_order_acquire) & (std::uint64_t{1} << (bit1 & 63u))) == 0u) continue;
            const auto bit2 = regionBloomBit2(r);
            if ((regionBloom[bit2 >> 6u].load(std::memory_order_acquire) & (std::uint64_t{1} << (bit2 & 63u))) != 0u) return true;
        }
        return false;
    }
    for (auto p = firstPage; p <= lastPage; ++p) {
        const auto bit1 = spanBloomBit1(p);
        if ((spanBloom[bit1 >> 6u].load(std::memory_order_acquire) & (std::uint64_t{1} << (bit1 & 63u))) == 0u) continue;
        const auto bit2 = spanBloomBit2(p);
        if ((spanBloom[bit2 >> 6u].load(std::memory_order_acquire) & (std::uint64_t{1} << (bit2 & 63u))) != 0u) return true;
    }
    return false;
}

void MetadataClears::NoteWrite(std::uint64_t address, std::uint64_t size) {
    if (size == 0u) return;
    const bool mayOverlap = mayOverlapSpans(address, size);
    const bool plausibleEarly = keepsEarlyWrites() && couldClearMetadata(address, size);
    if (!plausibleEarly && !mayOverlap) return;
    if (!mayOverlap && matchesLastEarlyFast(address, address + size)) return;
    std::lock_guard lock(mutex);
    if (!mayOverlap && !mayOverlapSpans(address, size)) {
        addEarlyLocked(address, address + size);
        return;
    }
    noteWriteLocked(address, size);
}

void MetadataClears::NoteWrites(std::span<const std::pair<std::uint64_t, std::uint64_t>> ranges) {
    if (ranges.empty()) return;
    const bool trackEarly = keepsEarlyWrites();
    bool anyWork = false;
    for (const auto& [address, size] : ranges) {
        if (size == 0u) continue;
        if (mayOverlapSpans(address, size) || (trackEarly && couldClearMetadata(address, size))) {
            anyWork = true;
            break;
        }
    }
    if (!anyWork) return;
    std::lock_guard lock(mutex);
    for (const auto& [address, size] : ranges) {
        if (size == 0u) continue;
        if (mayOverlapSpans(address, size)) {
            noteWriteLocked(address, size);
        } else if (trackEarly && couldClearMetadata(address, size)) {
            addEarlyLocked(address, address + size);
        }
    }
}

void MetadataClears::addEarlyLocked(std::uint64_t begin, std::uint64_t end) {
    if (!earlyWrites.empty()) {
        const auto last = earlyWrites.size() < EarlyWrites ? earlyWrites.size() - 1u : (earlyNext + EarlyWrites - 1u) % EarlyWrites;
        if (earlyWrites[last] == std::pair{begin, end}) return;
    }
    if (earlyWrites.size() < EarlyWrites) earlyWrites.emplace_back(begin, end);
    else {
        earlyWrites[earlyNext % EarlyWrites] = {begin, end};
        earlyNext = (earlyNext + 1u) % EarlyWrites;
    }
    publishLastEarlyLocked(begin, end);
    ++earlyWriteSerial;
}

void MetadataClears::carryPendingLocked(const Target& target) {
    if (!keepsEarlyWrites()) return;
    for (const auto& [begin, end] : target.pendingWrites) addEarlyLocked(begin, end);
}

void MetadataClears::addPendingWrite(Target& target, std::uint64_t begin, std::uint64_t end) {
    if (!couldClearMetadata(begin, end - begin)) return;
    std::erase_if(target.pendingWrites, [&](const auto& write) {
        if (write.second <= begin || end <= write.first) return false;
        begin = std::min(begin, write.first);
        end = std::max(end, write.second);
        return true;
    });
    if (target.pendingWrites.size() >= PendingWrites) target.pendingWrites.erase(target.pendingWrites.begin());
    target.pendingWrites.emplace_back(begin, end);
}

void MetadataClears::noteWriteLocked(std::uint64_t address, std::uint64_t size) {
    static const bool scans = std::getenv("APS5_RECODE_METADATA_WRITE_SCAN") != nullptr;
    if (!scans) {
        if (flatSpansDirty) {
            flatSpans.clear();
            flatSpans.reserve(spans.size());
            std::uint64_t maxEnd = 0u;
            for (const auto& [key, entry] : spans) {
                if (entry.target == nullptr) continue;
                maxEnd = std::max(maxEnd, entry.end);
                flatSpans.push_back({key.first, entry.end, maxEnd, key.second / 2u, entry.target, (key.second & 1u) != 0u});
            }
            flatSpansDirty = false;
        }
        bool matched = false;
        const auto end = address <= std::numeric_limits<std::uint64_t>::max() - size ? address + size : std::numeric_limits<std::uint64_t>::max();
        if (!flatSpans.empty() && end > flatSpans.front().begin && address < flatSpans.back().prefixMaxEnd) {
            auto it = flatSpans.size() <= 32u
                ? flatSpans.begin()
                : std::upper_bound(flatSpans.begin(), flatSpans.end(), address, [](std::uint64_t value, const FlatSpan& span) { return value < span.prefixMaxEnd; });
            for (; it != flatSpans.end() && it->begin < end; ++it) {
                if (it->end <= address) continue;
                matched = true;
                auto& target = *it->target;
                addPendingWrite(target, address, end);
                if (it->isCmask) {
                    if (!target.cmaskPending) {
                        counts.pendingCmask++;
                        setPending(it->targetAddress, target, target.dccPending, true);
                    }
                } else {
                    if (!target.dccPending) {
                        counts.pendingDcc++;
                        setPending(it->targetAddress, target, true, target.cmaskPending);
                    }
                }
            }
        }
        if (!matched && keepsEarlyWrites() && couldClearMetadata(address, size)) {
            addEarlyLocked(address, address + size);
        }
        return;
    }
    for (auto& [at, target] : targets) {
        if (target.dcc != 0u && address < target.dcc + target.dccKeys && target.dcc < address + size) {
            if (!target.dccPending) counts.pendingDcc++;
            addPendingWrite(target, address, address + size);
            setPending(at, target, true, target.cmaskPending);
        }
        if (target.cmask != 0u && address < target.cmask + target.cmaskBytes && target.cmask < address + size) {
            if (!target.cmaskPending) counts.pendingCmask++;
            addPendingWrite(target, address, address + size);
            setPending(at, target, target.dccPending, true);
        }
    }
}

void MetadataClears::setPending(std::uint64_t address, Target& target, bool dcc, bool cmask) {
    if (target.dccPending != dcc || target.cmaskPending != cmask) pendingGeneration.fetch_add(1, std::memory_order_release);
    const bool before = target.dccPending || target.cmaskPending;
    target.dccPending = dcc;
    target.cmaskPending = cmask;
    const bool after = dcc || cmask;
    if (!after) target.pendingWrites.clear();
    if (!before && after) {
        pendingTargets.push_back(address);
        const auto bit = pendingBit(address);
        pendingMask[bit >> 6u].fetch_or(std::uint64_t{1} << (bit & 63u), std::memory_order_release);
        pendingCount.fetch_add(1u, std::memory_order_release);
    } else if (before && !after) {
        std::erase(pendingTargets, address);
        std::array<std::uint64_t, 16> mask{};
        for (const auto addr : pendingTargets) {
            const auto bit = pendingBit(addr);
            mask[bit >> 6u] |= std::uint64_t{1} << (bit & 63u);
        }
        for (std::size_t word = 0; word < mask.size(); ++word) pendingMask[word].store(mask[word], std::memory_order_release);
        pendingCount.fetch_sub(1u, std::memory_order_release);
    }
}

bool MetadataClears::Pending(std::uint64_t target, std::uint64_t bytes) const {
    const auto bit = pendingBit(target);
    if ((pendingMask[bit >> 6u].load(std::memory_order_acquire) & (std::uint64_t{1} << (bit & 63u))) == 0u) return false;
    std::shared_lock lock(mutex);
    const auto found = targets.find(target);
    return found != targets.end() && found->second.bytes == bytes && (found->second.dccPending || found->second.cmaskPending);
}

bool MetadataClears::CanApplyOptimal(std::uint64_t address, const VulkanSurface& surface) const {
    if (!OptimalMetadataClearsOn() || surface.Volume() || surface.Compressed() || !surface.Attachable() || !surface.OptimalLayout()) return false;
    const VkFormat attachFormat = linearAttachFormat(surface.Format());
    if (!surface.AllowsFormat(attachFormat)) return false;
    const auto elementBytes = Graphics::BytesPerElement(surface.Resource().format);
    if (elementBytes == 0u || elementBytes > 16u) return false;
    const auto slices = surface.Slices(0u);
    if (slices == 0u || slices > MaxOptimalSlices) return false;
    Target target;
    {
        std::shared_lock lock(mutex);
        const auto found = targets.find(address);
        if (found == targets.end() || (!found->second.dccPending && !found->second.cmaskPending)) return false;
        target = found->second;
    }
    if (target.cmaskPending && slices != 1u) return false;
    std::uint32_t unpacked[4]{};
    std::uint32_t kindIndex = 0u;
    if (target.cmaskPending) {
        std::array<std::byte, 16> texel{};
        std::memcpy(texel.data(), target.clearWords.data(), std::min<std::size_t>(sizeof(target.clearWords), elementBytes));
        if (!unpackAttachmentColor(attachFormat, std::span(texel.data(), elementBytes), unpacked, kindIndex)) return false;
    }
    if (target.dccPending) {
        const Graphics::DccKeys codes[4] = {Graphics::DccKeys::Clear0000, Graphics::DccKeys::Clear0001, Graphics::DccKeys::Clear1110, Graphics::DccKeys::Clear1111};
        std::array<std::byte, 16> texel{};
        for (std::size_t slot = 0; slot < 4u; ++slot) {
            if (!Graphics::FillDccClear(target.format, codes[slot], target.alphaOnMsb, std::span(texel.data(), elementBytes))) return false;
            if (!unpackAttachmentColor(attachFormat, std::span(texel.data(), elementBytes), unpacked, kindIndex)) return false;
        }
        texel.fill(std::byte{0});
        std::memcpy(texel.data(), target.clearWords.data(), std::min<std::size_t>(sizeof(target.clearWords), elementBytes));
        if (!unpackAttachmentColor(attachFormat, std::span(texel.data(), elementBytes), unpacked, kindIndex)) return false;
    }
    return true;
}

bool MetadataClears::Apply(Graphics::Recorder& recorder, std::uint64_t address, VulkanSurface& surface, std::string& reason) {
    Target target;
    {
        std::lock_guard lock(mutex);
        const auto found = targets.find(address);
        if (found == targets.end() || (!found->second.dccPending && !found->second.cmaskPending)) return false;
        target = found->second;
        setPending(address, found->second, false, false);
    }
    const bool slices = surface.Volume() || std::max(surface.Geometry().imageLayers, 1u) != 1u;
    if (surface.Compressed() || (slices && (target.cmaskPending || !sliceClears()))) {
        reason = surface.Compressed() ? "record is compressed" : target.cmaskPending ? "CMASK clear of a layered or volume record" : "record is layered or a volume";
        std::lock_guard lock(mutex);
        counts.refused++;
        return false;
    }
    const bool useOptimal = !surface.SupportsStorage();
    bool applied = false;
    try {
        if (target.cmaskPending) applied = (useOptimal ? applyCmaskOptimal(recorder, target, surface, reason) : applyCmask(recorder, target, surface, reason)) || applied;
        if (target.dccPending) applied = (useOptimal ? applyDccOptimal(recorder, target, surface, reason) : applyDcc(recorder, target, surface, reason)) || applied;
    } catch (const std::exception& error) {
        reason = std::string("metadata clear: ") + error.what();
        applied = false;
    }
    if (!reason.empty()) {
        std::lock_guard lock(mutex);
        counts.refused++;
    }
    return applied;
}

bool MetadataClears::applyCmask(Graphics::Recorder& recorder, const Target& target, VulkanSurface& surface, std::string& reason) {
    RouteMemory::OwnedSpan span;
    if (!RouteMemory::ServeOwned(context, target.cmask, target.cmaskBytes, &span) || span.handle == 0u || target.cmask < span.origin) {
        reason = notResident("CMASK", target.cmask, target.cmaskBytes);
        return false;
    }
    const auto serial = recorder.OpenBatchSerial();
    if (serial != batch) {
        detiler->BeginBatch();
        batch = serial;
    }
    const auto commands = recorder.Commands();
    surface.EnsureGeneral(commands);
    const auto& resource = surface.Resource();
    const auto elementBytes = Graphics::BytesPerElement(resource.format);
    detiler->DispatchCmaskClear(commands, reinterpret_cast<VkBuffer>(static_cast<std::uintptr_t>(span.handle)), target.cmask - span.origin, target.cmaskBytes, surface.StorageView(0u, 0u, elementBytes), resource.width, resource.height, elementBytes, target.clearWords, true);
    expand(recorder, reinterpret_cast<VkBuffer>(static_cast<std::uintptr_t>(span.handle)), target.cmask, target.cmask - span.origin, target.cmaskBytes);
    std::lock_guard lock(mutex);
    counts.cmaskApplied++;
    return true;
}

void MetadataClears::expand(Graphics::Recorder& recorder, VkBuffer buffer, std::uint64_t address, std::uint64_t offset, std::uint64_t bytes) {
    static const bool on = [] {
        const char* value = std::getenv("APS5_RECODE_METADATA_EXPAND");
        return value == nullptr || std::string_view(value) != "0";
    }();
    const auto whole = bytes & ~std::uint64_t{3u};
    if (!on || whole == 0u || (offset & 3u) != 0u) return;
    const auto commands = recorder.Commands();
    Graphics::RecordMemoryBarrier(context, commands, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_VERTEX_SHADER_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_TRANSFER_WRITE_BIT);
    context.Resolved(&Graphics::DeviceFunctions::cmdFillBuffer, "vkCmdFillBuffer")(commands, buffer, offset, whole, 0xffffffffu);
    Graphics::RecordMemoryBarrier(context, commands, VK_PIPELINE_STAGE_TRANSFER_BIT, shaderConsumers(context), VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT);
    std::lock_guard lock(mutex);
    expanded.emplace_back(address, whole);
    counts.expanded++;
}

std::vector<std::pair<std::uint64_t, std::uint64_t>> MetadataClears::TakeExpanded() {
    std::lock_guard lock(mutex);
    return std::exchange(expanded, {});
}

void MetadataClears::createPipeline() {
    std::array<VkDescriptorSetLayoutBinding, 3> bindings{};
    for (std::uint32_t index = 0; index < bindings.size(); ++index) {
        bindings[index].binding = index;
        bindings[index].descriptorType = index == 2 ? VK_DESCRIPTOR_TYPE_STORAGE_IMAGE : VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
        bindings[index].descriptorCount = 1;
        bindings[index].stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
    }
    VkDescriptorSetLayoutCreateInfo layoutInfo{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
    layoutInfo.bindingCount = static_cast<std::uint32_t>(bindings.size());
    layoutInfo.pBindings = bindings.data();
    Graphics::Check(context.Function<PFN_vkCreateDescriptorSetLayout>("vkCreateDescriptorSetLayout")(context.device, &layoutInfo, nullptr, &setLayout), "vkCreateDescriptorSetLayout recode DCC clear");
    const VkPushConstantRange pushRange{VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(Push)};
    VkPipelineLayoutCreateInfo pipelineLayoutInfo{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
    pipelineLayoutInfo.setLayoutCount = 1;
    pipelineLayoutInfo.pSetLayouts = &setLayout;
    pipelineLayoutInfo.pushConstantRangeCount = 1;
    pipelineLayoutInfo.pPushConstantRanges = &pushRange;
    Graphics::Check(context.Function<PFN_vkCreatePipelineLayout>("vkCreatePipelineLayout")(context.device, &pipelineLayoutInfo, nullptr, &pipelineLayout), "vkCreatePipelineLayout recode DCC clear");
    const auto build = [&](const std::uint32_t* words, std::size_t bytes, VkPipeline& made) {
        const auto module = Graphics::CreateShaderModule(context, words, bytes, "vkCreateShaderModule recode DCC clear");
        VkComputePipelineCreateInfo pipelineInfo{VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
        pipelineInfo.stage = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO};
        pipelineInfo.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
        pipelineInfo.stage.module = module;
        pipelineInfo.stage.pName = "main";
        pipelineInfo.layout = pipelineLayout;
        VkResult created;
        {
            auto pipelineCacheLock = context.LockPipelineCacheForUse();
            created = context.Function<PFN_vkCreateComputePipelines>("vkCreateComputePipelines")(context.device, context.pipelineCache, 1, &pipelineInfo, nullptr, &made);
        }
        context.Function<PFN_vkDestroyShaderModule>("vkDestroyShaderModule")(context.device, module, nullptr);
        Graphics::Check(created, "vkCreateComputePipelines recode DCC clear");
    };
    build(DCC_CLEAR_SPV, sizeof(DCC_CLEAR_SPV), pipeline);
    build(DCC_CLEAR_VOLUME_SPV, sizeof(DCC_CLEAR_VOLUME_SPV), volumePipeline);
}

void MetadataClears::createOptimalShared() {
    const auto createSetLayout = context.Function<PFN_vkCreateDescriptorSetLayout>("vkCreateDescriptorSetLayout");
    const auto createPipelineLayout = context.Function<PFN_vkCreatePipelineLayout>("vkCreatePipelineLayout");
    std::array<VkDescriptorSetLayoutBinding, 2> dccBindings{};
    for (std::uint32_t index = 0; index < dccBindings.size(); ++index) {
        dccBindings[index].binding = index;
        dccBindings[index].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
        dccBindings[index].descriptorCount = 1;
        dccBindings[index].stageFlags = VK_SHADER_STAGE_COMPUTE_BIT | VK_SHADER_STAGE_VERTEX_BIT;
    }
    VkDescriptorSetLayoutCreateInfo layoutInfo{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
    layoutInfo.bindingCount = static_cast<std::uint32_t>(dccBindings.size());
    layoutInfo.pBindings = dccBindings.data();
    Graphics::Check(createSetLayout(context.device, &layoutInfo, nullptr, &dccOptSetLayout), "vkCreateDescriptorSetLayout recode optimal DCC clear");
    VkDescriptorSetLayoutBinding cmaskBinding{};
    cmaskBinding.binding = 0;
    cmaskBinding.descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
    cmaskBinding.descriptorCount = 1;
    cmaskBinding.stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT;
    layoutInfo.bindingCount = 1;
    layoutInfo.pBindings = &cmaskBinding;
    Graphics::Check(createSetLayout(context.device, &layoutInfo, nullptr, &cmaskOptSetLayout), "vkCreateDescriptorSetLayout recode optimal CMASK clear");
    const VkPushConstantRange scanRange{VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(DccScanPush)};
    VkPipelineLayoutCreateInfo plInfo{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
    plInfo.setLayoutCount = 1;
    plInfo.pSetLayouts = &dccOptSetLayout;
    plInfo.pushConstantRangeCount = 1;
    plInfo.pPushConstantRanges = &scanRange;
    Graphics::Check(createPipelineLayout(context.device, &plInfo, nullptr, &dccScanLayout), "vkCreatePipelineLayout recode optimal DCC scan");
    const VkPushConstantRange dccClearRange{VK_SHADER_STAGE_VERTEX_BIT, 0, sizeof(DccOptPush)};
    plInfo.pPushConstantRanges = &dccClearRange;
    Graphics::Check(createPipelineLayout(context.device, &plInfo, nullptr, &dccOptClearLayout), "vkCreatePipelineLayout recode optimal DCC clear");
    const VkPushConstantRange cmaskClearRange{VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(CmaskOptPush)};
    plInfo.pSetLayouts = &cmaskOptSetLayout;
    plInfo.pPushConstantRanges = &cmaskClearRange;
    Graphics::Check(createPipelineLayout(context.device, &plInfo, nullptr, &cmaskOptClearLayout), "vkCreatePipelineLayout recode optimal CMASK clear");
    const auto scanMod = Graphics::CreateShaderModule(context, DCC_SCAN_SPV, sizeof(DCC_SCAN_SPV), "vkCreateShaderModule recode optimal DCC scan");
    VkComputePipelineCreateInfo scanPipeInfo{VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
    scanPipeInfo.stage = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO};
    scanPipeInfo.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
    scanPipeInfo.stage.module = scanMod;
    scanPipeInfo.stage.pName = "main";
    scanPipeInfo.layout = dccScanLayout;
    VkResult created;
    {
        auto pipelineCacheLock = context.LockPipelineCacheForUse();
        created = context.Function<PFN_vkCreateComputePipelines>("vkCreateComputePipelines")(context.device, context.pipelineCache, 1, &scanPipeInfo, nullptr, &dccScanPipeline);
    }
    context.Function<PFN_vkDestroyShaderModule>("vkDestroyShaderModule")(context.device, scanMod, nullptr);
    Graphics::Check(created, "vkCreateComputePipelines recode optimal DCC scan");
    dccOptVert = Graphics::CreateShaderModule(context, DCC_COLOR_CLEAR_VERT_SPV, sizeof(DCC_COLOR_CLEAR_VERT_SPV), "vkCreateShaderModule recode optimal DCC vert");
    dccOptFrags[0] = Graphics::CreateShaderModule(context, DCC_COLOR_CLEAR_FLOAT_FRAG_SPV, sizeof(DCC_COLOR_CLEAR_FLOAT_FRAG_SPV), "vkCreateShaderModule recode optimal DCC float frag");
    dccOptFrags[1] = Graphics::CreateShaderModule(context, DCC_COLOR_CLEAR_UINT_FRAG_SPV, sizeof(DCC_COLOR_CLEAR_UINT_FRAG_SPV), "vkCreateShaderModule recode optimal DCC uint frag");
    dccOptFrags[2] = Graphics::CreateShaderModule(context, DCC_COLOR_CLEAR_SINT_FRAG_SPV, sizeof(DCC_COLOR_CLEAR_SINT_FRAG_SPV), "vkCreateShaderModule recode optimal DCC sint frag");
    cmaskOptVert = Graphics::CreateShaderModule(context, CMASK_COLOR_CLEAR_VERT_SPV, sizeof(CMASK_COLOR_CLEAR_VERT_SPV), "vkCreateShaderModule recode optimal CMASK vert");
    cmaskOptFrags[0] = Graphics::CreateShaderModule(context, CMASK_COLOR_CLEAR_FLOAT_FRAG_SPV, sizeof(CMASK_COLOR_CLEAR_FLOAT_FRAG_SPV), "vkCreateShaderModule recode optimal CMASK float frag");
    cmaskOptFrags[1] = Graphics::CreateShaderModule(context, CMASK_COLOR_CLEAR_UINT_FRAG_SPV, sizeof(CMASK_COLOR_CLEAR_UINT_FRAG_SPV), "vkCreateShaderModule recode optimal CMASK uint frag");
    cmaskOptFrags[2] = Graphics::CreateShaderModule(context, CMASK_COLOR_CLEAR_SINT_FRAG_SPV, sizeof(CMASK_COLOR_CLEAR_SINT_FRAG_SPV), "vkCreateShaderModule recode optimal CMASK sint frag");
}

VkPipeline MetadataClears::createOptimalGraphicsPipeline(VkRenderPass renderPass, VkPipelineLayout layout, VkShaderModule vert, VkShaderModule frag, std::uint32_t samples) {
    std::array<VkPipelineShaderStageCreateInfo, 2> stages{};
    stages[0].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    stages[0].stage = VK_SHADER_STAGE_VERTEX_BIT;
    stages[0].module = vert;
    stages[0].pName = "main";
    stages[1].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    stages[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT;
    stages[1].module = frag;
    stages[1].pName = "main";
    VkPipelineVertexInputStateCreateInfo vertexInput{VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
    VkPipelineInputAssemblyStateCreateInfo assembly{VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO};
    assembly.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
    VkPipelineViewportStateCreateInfo viewport{VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO};
    viewport.viewportCount = 1;
    viewport.scissorCount = 1;
    VkPipelineRasterizationStateCreateInfo rasterization{VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO};
    rasterization.polygonMode = VK_POLYGON_MODE_FILL;
    rasterization.cullMode = VK_CULL_MODE_NONE;
    rasterization.frontFace = VK_FRONT_FACE_COUNTER_CLOCKWISE;
    rasterization.lineWidth = 1.0f;
    VkPipelineMultisampleStateCreateInfo multisample{VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO};
    multisample.rasterizationSamples = samples == 2u ? VK_SAMPLE_COUNT_2_BIT : samples == 4u ? VK_SAMPLE_COUNT_4_BIT : samples == 8u ? VK_SAMPLE_COUNT_8_BIT : VK_SAMPLE_COUNT_1_BIT;
    VkPipelineDepthStencilStateCreateInfo depthStencil{VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO};
    VkPipelineColorBlendAttachmentState blendAttachment{};
    blendAttachment.colorWriteMask = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT | VK_COLOR_COMPONENT_B_BIT | VK_COLOR_COMPONENT_A_BIT;
    VkPipelineColorBlendStateCreateInfo colorBlend{VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO};
    colorBlend.attachmentCount = 1;
    colorBlend.pAttachments = &blendAttachment;
    VkPipelineDynamicStateCreateInfo dynamic{VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO};
    dynamic.dynamicStateCount = static_cast<std::uint32_t>(OptimalDynamicStates.size());
    dynamic.pDynamicStates = OptimalDynamicStates.data();
    VkGraphicsPipelineCreateInfo pipelineInfo{VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO};
    pipelineInfo.stageCount = static_cast<std::uint32_t>(stages.size());
    pipelineInfo.pStages = stages.data();
    pipelineInfo.pVertexInputState = &vertexInput;
    pipelineInfo.pInputAssemblyState = &assembly;
    pipelineInfo.pViewportState = &viewport;
    pipelineInfo.pRasterizationState = &rasterization;
    pipelineInfo.pMultisampleState = &multisample;
    pipelineInfo.pDepthStencilState = &depthStencil;
    pipelineInfo.pColorBlendState = &colorBlend;
    pipelineInfo.pDynamicState = &dynamic;
    pipelineInfo.layout = layout;
    pipelineInfo.renderPass = renderPass;
    VkPipeline made = VK_NULL_HANDLE;
    VkResult created;
    {
        auto pipelineCacheLock = context.LockPipelineCacheForUse();
        created = context.Function<PFN_vkCreateGraphicsPipelines>("vkCreateGraphicsPipelines")(context.device, context.pipelineCache, 1, &pipelineInfo, nullptr, &made);
    }
    Graphics::Check(created, "vkCreateGraphicsPipelines recode optimal metadata clear");
    return made;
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
    if (resultRing == nullptr) {
        resultStride = (ResultBytes + alignment - 1u) & ~(alignment - 1u);
        resultRing = std::make_shared<Graphics::Buffer>(context, resultStride * ResultSlots, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT);
    }
    const auto resultOffset = static_cast<VkDeviceSize>(nextResultSlot % ResultSlots) * resultStride;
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
    static const bool overExpanded = std::getenv("APS5_RECODE_DCC_CLEAR_OVER_EXPANDED") != nullptr;
    const bool diag = Images::WatchesRecords();
    const VkDeviceSize clearBytes = (diag || overExpanded) ? ResultBytes : 16u;
    context.Resolved(&Graphics::DeviceFunctions::cmdFillBuffer, "vkCmdFillBuffer")(commands, resultRing->Handle(), resultOffset, clearBytes, 0u);
    Graphics::RecordMemoryBarrier(context, commands, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT | VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT);
    context.BindComputePipeline(commands, dccScanPipeline);
    context.Resolved(&Graphics::DeviceFunctions::cmdBindDescriptorSets, "vkCmdBindDescriptorSets")(commands, VK_PIPELINE_BIND_POINT_COMPUTE, dccScanLayout, 0, 1, &set, 0, nullptr);
    DccScanPush scanPush{};
    scanPush.base = static_cast<std::uint32_t>(base);
    scanPush.count = static_cast<std::uint32_t>(target.dccKeys);
    scanPush.overExpanded = overExpanded ? 1u : 0u;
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
    if (resultRing == nullptr) {
        resultStride = (ResultBytes + alignment - 1u) & ~(alignment - 1u);
        resultRing = std::make_shared<Graphics::Buffer>(context, resultStride * ResultSlots, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT);
    }
    const auto resultOffset = static_cast<VkDeviceSize>(nextResultSlot % ResultSlots) * resultStride;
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
    static const bool overExpanded = std::getenv("APS5_RECODE_DCC_CLEAR_OVER_EXPANDED") != nullptr;
    const bool diag = Images::WatchesRecords();
    const VkDeviceSize clearBytes = (diag || overExpanded) ? ResultBytes : 16u;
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
    push.overExpanded = overExpanded ? 1u : 0u;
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
