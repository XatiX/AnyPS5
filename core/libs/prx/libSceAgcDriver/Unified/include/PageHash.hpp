#ifndef CORE_LIBS_PRX_LIBSCEAGCDRIVER_UNIFIED_INCLUDE_PAGEHASH_HPP
#define CORE_LIBS_PRX_LIBSCEAGCDRIVER_UNIFIED_INCLUDE_PAGEHASH_HPP

#include <array>
#include <bit>
#include <cstdint>

namespace AgcDriver::Unified::PageHash {

[[nodiscard]] constexpr std::uint64_t Fold(const std::array<std::uint64_t, 4>& lanes) noexcept {
    std::uint64_t hash = (lanes[0] ^ std::rotl(lanes[1], 32)) * 0x9e3779b185ebca87ull;
    hash ^= hash >> 32u;
    hash = (hash ^ lanes[2] ^ std::rotl(lanes[3], 32)) * 0xc2b2ae3d27d4eb4full;
    return hash ^ (hash >> 29u);
}

}

#endif
