#ifndef CORE_LIBS_PRX_LIBSCEAGCDRIVER_UNIFIED_INCLUDE_FAULTSITES_HPP
#define CORE_LIBS_PRX_LIBSCEAGCDRIVER_UNIFIED_INCLUDE_FAULTSITES_HPP

#include <algorithm>
#include <charconv>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>

namespace AgcDriver::Unified::FaultSites {

inline constexpr std::size_t Slots = 16384;
inline constexpr std::size_t Shown = 8;

[[nodiscard]] bool Enabled();
void Install();
void Note();
[[nodiscard]] std::uintptr_t PendingSite();
[[nodiscard]] std::string Describe(std::uintptr_t site);
[[nodiscard]] std::string Line();

inline void WriteLabel(std::span<char> out, std::string_view kind, std::uint32_t geometry, std::uint32_t fragment, std::uint32_t count, std::uint32_t instances) {
    if (out.empty()) return;
    std::size_t used = 0;
    const auto text = [&](std::string_view value) {
        const auto bytes = std::min(value.size(), out.size() - 1u - used);
        std::copy_n(value.data(), bytes, out.data() + used);
        used += bytes;
    };
    const auto hex = [&](std::uint32_t value) {
        char digits[8];
        for (std::size_t index = 0; index < 8u; ++index) digits[index] = "0123456789abcdef"[(value >> (28u - 4u * index)) & 15u];
        text({digits, 8u});
    };
    const auto decimal = [&](std::uint32_t value) {
        char digits[10];
        text({digits, static_cast<std::size_t>(std::to_chars(digits, digits + sizeof(digits), value).ptr - digits)});
    };
    text("recode ");
    text(kind);
    text(" ");
    hex(geometry);
    text("/");
    hex(fragment);
    text(" c=");
    decimal(count);
    text(" i=");
    decimal(instances);
    out[used] = '\0';
}

}

#endif
