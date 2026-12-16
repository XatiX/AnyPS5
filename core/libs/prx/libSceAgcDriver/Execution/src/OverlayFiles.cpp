#include "prx/libSceAgcDriver/Execution/include/OverlayFiles.hpp"
#include <charconv>
#include <cstdio>

namespace OverlayReaders {

std::optional<std::string> ReadTextFile(const std::filesystem::path& path) {
#ifdef _WIN32
    std::FILE* file = _wfopen(path.c_str(), L"rb");
#else
    std::FILE* file = std::fopen(path.c_str(), "rb");
#endif
    if (file == nullptr) return std::nullopt;
    std::string text;
    char block[4096];
    for (std::size_t read = 0; (read = std::fread(block, 1, sizeof(block), file)) != 0;) text.append(block, read);
    const bool failed = std::ferror(file) != 0;
    std::fclose(file);
    if (failed) return std::nullopt;
    return text;
}

std::string_view TrimText(std::string_view text) {
    constexpr std::string_view space = " \t\r\n";
    const auto first = text.find_first_not_of(space);
    if (first == std::string_view::npos) return {};
    return text.substr(first, text.find_last_not_of(space) - first + 1);
}

std::string_view TakeLine(std::string_view& text) {
    const auto end = text.find('\n');
    const auto line = text.substr(0, end);
    text = end == std::string_view::npos ? std::string_view{} : text.substr(end + 1);
    return line;
}

std::optional<std::uint64_t> ParseUnsigned(std::string_view text, int base) {
    text = TrimText(text);
    if (base == 16 && text.starts_with("0x")) text.remove_prefix(2);
    std::uint64_t value = 0;
    const auto [last, error] = std::from_chars(text.data(), text.data() + text.size(), value, base);
    if (error != std::errc{} || last != text.data() + text.size()) return std::nullopt;
    return value;
}

std::optional<std::uint64_t> ReadUnsignedFile(const std::filesystem::path& path, int base) {
    const auto text = ReadTextFile(path);
    if (!text) return std::nullopt;
    return ParseUnsigned(*text, base);
}

}
