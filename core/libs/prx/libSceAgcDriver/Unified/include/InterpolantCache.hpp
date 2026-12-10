#ifndef CORE_LIBS_PRX_LIBSCEAGCDRIVER_UNIFIED_INCLUDE_INTERPOLANTCACHE_HPP
#define CORE_LIBS_PRX_LIBSCEAGCDRIVER_UNIFIED_INCLUDE_INTERPOLANTCACHE_HPP

#include "SceShaders.hpp"
#include "prx/libSceAgc/Shader/include/ShaderUtils.hpp"
#include "prx/libSceAgcDriver/Execution/include/Driver.hpp"
#include "prx/libSceAgcDriver/Execution/include/ShaderPreparationScope.hpp"
#include <algorithm>
#include <array>
#include <atomic>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <optional>
#include <span>

namespace AgcDriver::Unified::InterpolantCache {

using ValueFn = std::uint32_t (*)(std::uint32_t psWord, const ShaderSemantic* gsSemantic);

inline constexpr std::uint32_t Registers = 32;
inline constexpr std::size_t Sets = 512;
inline constexpr std::size_t Ways = 4;
inline constexpr std::size_t Stripes = 64;

enum class Outcome : std::uint32_t { Hit, Miss, Uncached, Stored };

struct Key {
    std::uintptr_t variant;
    std::uintptr_t gs;
    std::uintptr_t ps;
    std::uint32_t fillIdentityTail;
    std::uint32_t count;
    std::array<std::byte, sizeof(Shader)> gsHeader;
    std::array<std::byte, sizeof(Shader)> psHeader;
    std::array<ShaderRegister, Registers> values;
};

struct Entry {
    bool valid = false;
    std::uint64_t epoch = 0;
    std::uint64_t hash = 0;
    Key key;
};

struct Table {
    std::array<std::array<Entry, Ways>, Sets> sets{};
    std::array<std::uint8_t, Sets> next{};
    std::array<std::mutex, Stripes> stripes;
};

inline std::atomic<int>& Forced() {
    static std::atomic<int> forced{-1};
    return forced;
}

inline bool switchedOn(const char* name) {
    const char* value = std::getenv(name);
    return value != nullptr && *value != '\0' && std::strcmp(value, "0") != 0;
}

inline bool Enabled() {
    if (const auto forced = Forced().load(std::memory_order_relaxed); forced >= 0) return forced != 0;
    static const bool on = [] {
        const char* cache = std::getenv("APS5_RECODE_INTERPOLANT_CACHE");
        if (cache != nullptr && *cache != '\0') return std::strcmp(cache, "0") != 0;
        const char* fast = std::getenv("APS5_RECODE_FAST_HOST_WRITES");
        return fast == nullptr || *fast == '\0' || std::strcmp(fast, "0") != 0;
    }();
    return on;
}

inline Table& table() {
    static auto& shared = *new Table();
    return shared;
}

inline std::uint64_t hashOf(const Key& key) {
    std::uint64_t hash = 0x9e3779b97f4a7c15ull;
    std::array<std::uint64_t, sizeof(Key) / sizeof(std::uint64_t)> words{};
    std::memcpy(words.data(), &key, sizeof(words));
    for (const auto word : words) {
        hash = (hash ^ word) * 0xff51afd7ed558ccdull;
        hash ^= hash >> 29u;
    }
    return hash;
}

inline void note(Outcome outcome) {
    AgcDriverNoteInterpolantMapping_nid_no_patch(static_cast<std::uint32_t>(outcome));
}

inline bool cacheable(const ShaderRegister* regs, const Shader* gs, const Shader* ps) {
    if (regs == nullptr || ps == nullptr || ps->num_input_semantics > Registers) return false;
    if (ps->num_input_semantics == 0) return true;
    return ps->input_semantics != nullptr && gs != nullptr && (gs->num_output_semantics == 0 || gs->output_semantics != nullptr);
}

inline std::uint32_t compute(const Shader* gs, const Shader* ps, ValueFn createValue, bool fillIdentityTail, ShaderRegister* values) {
    if (ps->num_input_semantics == 0) {
        if (fillIdentityTail) FillIdentityInterpolants(values, 0);
        return fillIdentityTail ? Registers : 0u;
    }
    for (std::uint32_t i = 0; i < ps->num_input_semantics; ++i) {
        const ShaderSemantic& psSemantic = ps->input_semantics[i];
        SetInterpolantRegister(values, i, createValue(ShaderSemanticWord(psSemantic), FindOutputSemantic(gs, psSemantic.semantic)));
    }
    if (fillIdentityTail) FillIdentityInterpolants(values, ps->num_input_semantics);
    return fillIdentityTail ? Registers : ps->num_input_semantics;
}

inline void resolve(const Shader* gs, const Shader* ps, std::span<const ShaderRegister> values) {
    AgcDriverResolveShaderAbi_nid_postfix(ps, values, {});
    if (gs != nullptr) AgcDriverResolveGraphicsAbi_nid_postfix(gs, ps, 0);
}

inline std::optional<int> Map(ShaderRegister* regs, const Shader* gs, const Shader* ps, ValueFn createValue, bool fillIdentityTail) {
    if (!Enabled() || !cacheable(regs, gs, ps)) return std::nullopt;
    std::uint64_t ownBefore = 0;
    const auto before = AgcDriverShaderPreparationEpoch_nid_no_patch(&ownBefore);
    if (before == 0) {
        note(Outcome::Uncached);
        return std::nullopt;
    }
    Key key;
    std::memset(&key, 0, sizeof(key));
    key.count = compute(gs, ps, createValue, fillIdentityTail, key.values.data());
    key.variant = reinterpret_cast<std::uintptr_t>(createValue);
    key.gs = reinterpret_cast<std::uintptr_t>(gs);
    key.ps = reinterpret_cast<std::uintptr_t>(ps);
    key.fillIdentityTail = fillIdentityTail ? 1u : 0u;
    if (gs != nullptr) std::memcpy(key.gsHeader.data(), gs, sizeof(Shader));
    std::memcpy(key.psHeader.data(), ps, sizeof(Shader));
    const auto hash = hashOf(key);
    auto& cache = table();
    const auto set = static_cast<std::size_t>(hash % Sets);
    {
        std::lock_guard lock(cache.stripes[set % Stripes]);
        for (const auto& entry : cache.sets[set]) {
            if (!entry.valid || entry.hash != hash || entry.epoch != before || std::memcmp(&entry.key, &key, sizeof(Key)) != 0) continue;
            std::copy_n(key.values.begin(), key.count, regs);
            note(Outcome::Hit);
            return 0;
        }
    }
    note(Outcome::Miss);
    AgcDriver::ShaderPreparationScope transaction({gs, ps});
    resolve(gs, ps, {key.values.data(), key.count});
    transaction.Commit();
    std::uint64_t ownAfter = 0;
    const auto after = AgcDriverShaderPreparationEpoch_nid_no_patch(&ownAfter);
    if (after != 0 && after - before == ownAfter - ownBefore) {
        std::lock_guard lock(cache.stripes[set % Stripes]);
        auto& way = cache.next[set];
        auto& entry = cache.sets[set][way];
        way = static_cast<std::uint8_t>((way + 1u) % Ways);
        entry.valid = true;
        entry.epoch = after;
        entry.hash = hash;
        std::memcpy(&entry.key, &key, sizeof(Key));
        note(Outcome::Stored);
    }
    std::copy_n(key.values.begin(), key.count, regs);
    return 0;
}

}

#endif
