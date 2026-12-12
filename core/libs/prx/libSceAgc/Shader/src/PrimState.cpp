#include "prx/libSceAgc/Shader/include/PrimState.hpp"

#include <cstdio>
#include <array>
#include <algorithm>
#include <cstring>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <prx/libc/include/General.hpp>
#include <prx/libc/include/GuestArena.hpp>

#include "SceShaders.hpp"
#include "prx/libSceAgcDriver/Execution/include/Driver.hpp"
#include "prx/libSceAgcDriver/Execution/include/ShaderPreparationScope.hpp"
#include "prx/libSceAgcDriver/Unified/include/InterpolantCache.hpp"
#include "prx/libSceAgc/Shader/include/ShaderUtils.hpp"
#include "prx/libSceAgc/Shader/include/ShaderConstants.hpp"

namespace {

void RequireSpecialOffset(const ShaderRegister& reg, std::uint32_t expected, const char* name) {
    if (reg.offset != expected) {
        char message[160];
        std::snprintf(message, sizeof(message), "sceAgcCreatePrimState: %s special register at offset 0x%x, expected 0x%x", name, static_cast<unsigned>(reg.offset), static_cast<unsigned>(expected));
        throw std::runtime_error(message);
    }
}

bool OpenHostWrite(std::optional<GuestArena::HostWrite>& scope, void* pointer, std::size_t bytes) {
    scope.emplace(pointer, bytes);
    return scope->Open() && GuestWritable_nid_no_patch(pointer, bytes);
}

struct PrimStateCacheKey {
    std::uintptr_t hs;
    std::uintptr_t gs;
    std::uint32_t primType;
    std::uint32_t pad;
    std::array<std::byte, sizeof(Shader)> hsHeader;
    std::array<std::byte, sizeof(Shader)> gsHeader;
    std::array<ShaderRegister, 2> contextValues;
    std::array<ShaderRegister, 3> primitiveValues;
};

struct PrimStateCacheEntry {
    bool valid = false;
    std::uint64_t epoch = 0;
    std::uint64_t hash = 0;
    PrimStateCacheKey key{};
};

struct PrimStateCacheTable {
    static constexpr std::size_t Sets = 512;
    static constexpr std::size_t Ways = 4;
    static constexpr std::size_t Stripes = 64;
    std::array<std::array<PrimStateCacheEntry, Ways>, Sets> sets{};
    std::array<std::uint8_t, Sets> next{};
    std::array<std::mutex, Stripes> stripes;
};

PrimStateCacheTable& PrimStateCache() {
    static auto& shared = *new PrimStateCacheTable();
    return shared;
}

std::uint64_t HashPrimStateKey(const PrimStateCacheKey& key) {
    std::uint64_t hash = 0x9e3779b97f4a7c15ull;
    const auto* bytes = reinterpret_cast<const std::byte*>(&key);
    std::size_t at = 0;
    for (; at + sizeof(std::uint64_t) <= sizeof(PrimStateCacheKey); at += sizeof(std::uint64_t)) {
        std::uint64_t word = 0;
        std::memcpy(&word, bytes + at, sizeof(word));
        hash = (hash ^ word) * 0xff51afd7ed558ccdull;
        hash ^= hash >> 29u;
    }
    for (; at < sizeof(PrimStateCacheKey); ++at) {
        hash = (hash ^ static_cast<std::uint8_t>(bytes[at])) * 0xff51afd7ed558ccdull;
        hash ^= hash >> 29u;
    }
    return hash;
}

}

extern "C" {

int APS5_VABI sceAgcCreatePrimState(ShaderRegister* cx_regs, ShaderRegister* uc_regs, const Shader* hs, const Shader* gs, std::uint32_t prim_type) {
    if (cx_regs == nullptr && uc_regs == nullptr) {
        return 0;
    }
    if (gs == nullptr) {
        throw std::runtime_error(std::string(__func__) + ": gs is null");
    }

    Shader gsShader{};
    Shader hsShader{};
    if (!GuestCopyIn_nid_no_patch(&gsShader, gs, sizeof(gsShader)) || (hs != nullptr && !GuestCopyIn_nid_no_patch(&hsShader, hs, sizeof(hsShader)))) {
        throw std::runtime_error(std::string(__func__) + ": gs or hs is not readable");
    }
    if (gsShader.type != static_cast<std::uint8_t>(ShaderRegs::ShaderBinaryType::Gs) || gsShader.specials == nullptr || (hs != nullptr && (hsShader.type != static_cast<std::uint8_t>(ShaderRegs::ShaderBinaryType::Hs) || hsShader.specials == nullptr))) {
        throw std::runtime_error(std::string(__func__) + ": invalid shader type or missing special registers");
    }
    ShaderSpecialRegs gsSpecials{};
    ShaderSpecialRegs hsSpecials{};
    if (!GuestCopyIn_nid_no_patch(&gsSpecials, gsShader.specials, sizeof(gsSpecials)) || (hs != nullptr && !GuestCopyIn_nid_no_patch(&hsSpecials, hsShader.specials, sizeof(hsSpecials)))) {
        throw std::runtime_error(std::string(__func__) + ": special registers are not readable");
    }
    (void)GraphicsPrimTypeToGsOut(prim_type);
    RequireSpecialOffset(gsSpecials.vgt_shader_stages_en, ShaderRegs::VGT_SHADER_STAGES_EN, "VGT_SHADER_STAGES_EN");
    if (hs != nullptr) RequireSpecialOffset(hsSpecials.vgt_shader_stages_en, ShaderRegs::VGT_SHADER_STAGES_EN, "VGT_SHADER_STAGES_EN");
    RequireSpecialOffset(gsSpecials.ge_cntl, ShaderRegs::GE_CNTL, "GE_CNTL");
    std::array<ShaderRegister, 2> contextValues{gsSpecials.vgt_shader_stages_en, gsSpecials.vgt_gs_out_prim_type};
    if (hs != nullptr) {
        contextValues[0].value |= hsSpecials.vgt_shader_stages_en.value;
    }
    if ((contextValues[0].value & ShaderRegs::VGT_SHADER_STAGES_GS_BIT) != 0) {
        RequireSpecialOffset(gsSpecials.vgt_gs_out_prim_type, ShaderRegs::VGT_GS_OUT_PRIM_TYPE, "VGT_GS_OUT_PRIM_TYPE");
    } else if (hs != nullptr) {
        RequireSpecialOffset(hsSpecials.vgt_gs_out_prim_type, ShaderRegs::VGT_GS_OUT_PRIM_TYPE, "VGT_GS_OUT_PRIM_TYPE");
        contextValues[1] = hsSpecials.vgt_gs_out_prim_type;
    } else {
        contextValues[1] = {ShaderRegs::VGT_GS_OUT_PRIM_TYPE, GraphicsPrimTypeToGsOut(prim_type)};
    }
    std::array<ShaderRegister, 3> primitiveValues{gsSpecials.ge_cntl, hs != nullptr ? hsSpecials.ge_user_vgpr_en : gsSpecials.ge_user_vgpr_en, ShaderRegister{ShaderRegs::VGT_PRIMITIVE_TYPE, prim_type}};
    const bool patch = prim_type == static_cast<std::uint32_t>(ShaderRegs::PrimitiveType::Patch);
    const bool resolves = patch == ((contextValues[0].value & ShaderRegs::VGT_SHADER_STAGES_HS_BIT) != 0);
    if (AgcDriver::Unified::InterpolantCache::Enabled()) {
        std::uint64_t ownBefore = 0;
        const auto before = AgcDriverShaderPreparationEpoch_nid_no_patch(&ownBefore);
        if (before != 0) {
            if (!resolves) {
                if (cx_regs != nullptr) std::copy_n(contextValues.begin(), contextValues.size(), cx_regs);
                if (uc_regs != nullptr) std::copy_n(primitiveValues.begin(), primitiveValues.size(), uc_regs);
                return 0;
            }
            PrimStateCacheKey key{};
            std::memset(&key, 0, sizeof(key));
            key.hs = reinterpret_cast<std::uintptr_t>(hs);
            key.gs = reinterpret_cast<std::uintptr_t>(gs);
            key.primType = prim_type;
            if (hs != nullptr) std::memcpy(key.hsHeader.data(), &hsShader, sizeof(Shader));
            std::memcpy(key.gsHeader.data(), &gsShader, sizeof(Shader));
            key.contextValues = contextValues;
            key.primitiveValues = primitiveValues;
            const auto hash = HashPrimStateKey(key);
            auto& cache = PrimStateCache();
            const auto set = static_cast<std::size_t>(hash % PrimStateCacheTable::Sets);
            {
                std::lock_guard lock(cache.stripes[set % PrimStateCacheTable::Stripes]);
                for (const auto& entry : cache.sets[set]) {
                    if (!entry.valid || entry.hash != hash || entry.epoch != before || std::memcmp(&entry.key, &key, sizeof(PrimStateCacheKey)) != 0) continue;
                    if (cx_regs != nullptr) std::copy_n(contextValues.begin(), contextValues.size(), cx_regs);
                    if (uc_regs != nullptr) std::copy_n(primitiveValues.begin(), primitiveValues.size(), uc_regs);
                    return 0;
                }
            }
            const std::array<const Shader*, 2> stages{hs, gs};
            AgcDriver::ShaderPreparationScope transaction({hs, gs});
            AgcDriverResolveGraphicsStagesAbi_nid_postfix(std::span(stages).subspan(hs == nullptr ? 1u : 0u), contextValues, primitiveValues);
            transaction.Commit();
            std::uint64_t ownAfter = 0;
            const auto after = AgcDriverShaderPreparationEpoch_nid_no_patch(&ownAfter);
            if (after != 0 && after - before == ownAfter - ownBefore) {
                std::lock_guard lock(cache.stripes[set % PrimStateCacheTable::Stripes]);
                auto& way = cache.next[set];
                auto& entry = cache.sets[set][way];
                way = static_cast<std::uint8_t>((way + 1u) % PrimStateCacheTable::Ways);
                entry.valid = true;
                entry.epoch = after;
                entry.hash = hash;
                std::memcpy(&entry.key, &key, sizeof(PrimStateCacheKey));
            }
            if (cx_regs != nullptr) std::copy_n(contextValues.begin(), contextValues.size(), cx_regs);
            if (uc_regs != nullptr) std::copy_n(primitiveValues.begin(), primitiveValues.size(), uc_regs);
            return 0;
        }
    }
    std::optional<GuestArena::HostWrite> contextWrite;
    std::optional<GuestArena::HostWrite> primitiveWrite;
    if (cx_regs != nullptr && !OpenHostWrite(contextWrite, cx_regs, sizeof(contextValues))) {
        throw std::runtime_error(std::string(__func__) + ": cx_regs is not writable");
    }
    if (uc_regs != nullptr && !OpenHostWrite(primitiveWrite, uc_regs, sizeof(primitiveValues))) {
        throw std::runtime_error(std::string(__func__) + ": uc_regs is not writable");
    }
    const std::array<const Shader*, 2> stages{hs, gs};
    if (resolves) {
        AgcDriver::ShaderPreparationScope transaction({hs, gs});
        AgcDriverResolveGraphicsStagesAbi_nid_postfix(std::span(stages).subspan(hs == nullptr ? 1u : 0u), contextValues, primitiveValues);
        transaction.Commit();
    }
    if (cx_regs != nullptr && !GuestCopyOut_nid_no_patch(cx_regs, contextValues.data(), sizeof(contextValues))) {
        throw std::runtime_error(std::string(__func__) + ": cx_regs is not writable");
    }
    if (uc_regs != nullptr && !GuestCopyOut_nid_no_patch(uc_regs, primitiveValues.data(), sizeof(primitiveValues))) {
        throw std::runtime_error(std::string(__func__) + ": uc_regs is not writable");
    }
    return 0;
}

int APS5_VABI sceAgcUpdatePrimState(ShaderRegister* cx_regs, ShaderRegister* uc_regs, std::uint32_t prim_type) {
    if (cx_regs != nullptr) {
        std::array<ShaderRegister, 2> context{};
        if (!GuestCopyIn_nid_no_patch(context.data(), cx_regs, sizeof(context))) {
            throw std::runtime_error(std::string(__func__) + ": cx_regs is not readable");
        }
        if ((context[0].value & (ShaderRegs::VGT_SHADER_STAGES_GS_BIT | ShaderRegs::VGT_SHADER_STAGES_HS_BIT)) == 0) {
            context[1].value &= ~0x7u;
            context[1].value |= GraphicsPrimTypeToGsOut(prim_type);
            if (!GuestCopyOut_nid_no_patch(&cx_regs[1].value, &context[1].value, sizeof(context[1].value))) {
                throw std::runtime_error(std::string(__func__) + ": cx_regs is not writable");
            }
        }
    }

    if (uc_regs != nullptr) {
        std::uint32_t value = 0;
        if (!GuestCopyIn_nid_no_patch(&value, &uc_regs[2].value, sizeof(value))) {
            throw std::runtime_error(std::string(__func__) + ": uc_regs is not readable");
        }
        value &= ~0x1Fu;
        value |= prim_type;
        if (!GuestCopyOut_nid_no_patch(&uc_regs[2].value, &value, sizeof(value))) {
            throw std::runtime_error(std::string(__func__) + ": uc_regs is not writable");
        }
    }

    return 0;
}

}
