#ifndef CORE_LIBS_PRX_LIBSCEAGCDRIVER_UNIFIED_INCLUDE_SLOTREQUESTS_HPP
#define CORE_LIBS_PRX_LIBSCEAGCDRIVER_UNIFIED_INCLUDE_SLOTREQUESTS_HPP

#include "IntermediateRepresentation/IrMetadata/CompiledShaderInfo.hpp"
#include "IntermediateRepresentation/IrMetadata/ResourcePlan.hpp"
#include <algorithm>
#include <array>
#include <cstdint>
#include <string>
#include <vector>

namespace AgcDriver::Unified::Heap {

namespace RequestFlag {
inline constexpr std::uint32_t Sampler = 1u;
inline constexpr std::uint32_t Point = 2u;
inline constexpr std::uint32_t Inactive = 4u;
inline constexpr std::uint32_t Storage = 8u;
inline constexpr std::uint32_t Written = 16u;
inline constexpr std::uint32_t Atomic = 32u;
inline constexpr std::uint32_t Atomic64 = 64u;
inline constexpr std::uint32_t TableColor = 128u;
inline constexpr std::uint32_t UintView = 256u;
inline constexpr std::uint32_t Compare = 512u;
inline constexpr std::uint32_t Unnormalized = 1024u;
inline constexpr std::uint32_t Scaled = 2048u;
inline constexpr std::uint32_t IntegerBorder = 4096u;
inline constexpr std::uint32_t TableSampler = 8192u;
inline constexpr std::uint32_t MipShift = 16u;
}

struct SlotRequest {
    std::uint32_t kind = 0;
    std::uint32_t flags = 0;
    std::array<std::uint32_t, 8> words{};
    std::uint32_t resource = ~std::uint32_t{0};
};

struct SlotStatistics {
    std::uint64_t images = 0;
    std::uint64_t samplers = 0;
};

[[nodiscard]] inline bool NullImageWords(const std::array<std::uint32_t, 8>& words) {
    if ((words[0] == 0u && (words[1] & 0xffu) == 0u) || ((words[3] >> 28u) & 0xfu) <= 1u) return true;
    return words[3] == 0xffffffffu && std::ranges::all_of(words, [](std::uint32_t word) { return word == 0xffffffffu; });
}

inline void PromoteCompareLineWords(std::array<std::uint32_t, 8>& words) noexcept {
    const auto type = (words[3] >> 28u) & 0xfu;
    if (type == 8u) {
        words[2] &= ~(0x3fffu << 14u);
        words[4] &= ~0x1fff1fffu;
        words[3] = (words[3] & 0x0fffffffu) | (9u << 28u);
    } else if (type == 12u) {
        words[2] &= ~(0x3fffu << 14u);
        words[3] = (words[3] & 0x0fffffffu) | (13u << 28u);
    }
}

[[nodiscard]] std::uint32_t PointFilterWord(std::uint32_t filter);

[[nodiscard]] bool BuildSlotRequests(const ShaderRecompiler::CompiledShaderInfo& compiled, const ShaderRecompiler::ResourceSnapshot& snapshot, std::vector<SlotRequest>& requests, SlotStatistics& statistics, std::string& reason, bool allowStorage);

}

#endif
