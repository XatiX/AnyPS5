#ifndef CORE_LIBS_PRX_LIBSCEAGCDRIVER_EXECUTION_INCLUDE_OVERLAYFILES_HPP
#define CORE_LIBS_PRX_LIBSCEAGCDRIVER_EXECUTION_INCLUDE_OVERLAYFILES_HPP

#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>

namespace OverlayReaders {

std::optional<std::string> ReadTextFile(const std::filesystem::path& path);
std::optional<std::uint64_t> ParseUnsigned(std::string_view text, int base = 10);
std::optional<std::uint64_t> ReadUnsignedFile(const std::filesystem::path& path, int base = 10);
std::string_view TrimText(std::string_view text);
std::string_view TakeLine(std::string_view& text);

}

#endif
