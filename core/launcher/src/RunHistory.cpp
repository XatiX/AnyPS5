#include <launcher/RunHistory.hpp>
#include <algorithm>
#include <charconv>
#include <fstream>
#include <iterator>

namespace Launcher {

namespace {

constexpr std::streamoff SummaryTailBytes = 256 * 1024;

std::optional<std::string_view> scalar(std::string_view json, std::string_view name, const std::size_t from = 0) {
    const auto key = '"' + std::string(name) + '"';
    auto position = json.find(key, from);
    if (position == std::string_view::npos) return std::nullopt;
    position = json.find_first_not_of(" \t\r\n", position + key.size());
    if (position == std::string_view::npos || json[position] != ':') return std::nullopt;
    position = json.find_first_not_of(" \t\r\n", position + 1);
    if (position == std::string_view::npos) return std::nullopt;
    const bool quoted = json[position] == '"';
    if (quoted) ++position;
    const auto end = quoted ? json.find('"', position) : json.find_first_of(",}] \t\r\n", position);
    if (end == std::string_view::npos) return std::nullopt;
    return json.substr(position, end - position);
}

std::string readTail(const std::filesystem::path& path, const std::streamoff limit) {
    std::ifstream stream(path, std::ios::binary | std::ios::ate);
    if (!stream) return {};
    const auto size = static_cast<std::streamoff>(stream.tellg());
    stream.seekg(size > limit ? size - limit : 0);
    return {std::istreambuf_iterator<char>(stream), std::istreambuf_iterator<char>()};
}

}

std::optional<RunSummary> ParseRunReport(std::string_view json) {
    const auto format = scalar(json, "format");
    const auto generated = scalar(json, "generated");
    const auto run = json.find("\"run\"");
    if (!format || *format != "anyps5-report" || !generated || generated->size() < 10 || run == std::string_view::npos) return std::nullopt;
    RunSummary summary;
    summary.Date = generated->substr(0, 10);
    if (const auto exit = scalar(json, "exit", run)) summary.Exit = *exit;
    if (const auto text = scalar(json, "averageFps", run)) {
        double value = 0.0;
        if (std::from_chars(text->data(), text->data() + text->size(), value).ec == std::errc{}) summary.AverageFps = value;
    }
    return summary;
}

std::optional<PictureSize> ParsePictureSize(std::string_view text) {
    PictureSize size;
    const auto* end = text.data() + text.size();
    const auto width = std::from_chars(text.data(), end, size.Width);
    if (width.ec != std::errc{} || width.ptr == end || *width.ptr != 'x') return std::nullopt;
    const auto height = std::from_chars(width.ptr + 1, end, size.Height);
    if (height.ec != std::errc{} || height.ptr != end || size.Width == 0 || size.Height == 0) return std::nullopt;
    return size;
}

std::optional<PictureSize> LastOutputSize(std::string_view summaryLines) {
    for (auto position = summaryLines.rfind("\"resolution\""); position != std::string_view::npos; position = position == 0 ? std::string_view::npos : summaryLines.rfind("\"resolution\"", position - 1)) {
        const auto text = scalar(summaryLines, "resolution", position);
        if (const auto size = text ? ParsePictureSize(*text) : std::nullopt) return size;
    }
    return std::nullopt;
}

std::optional<RunSummary> LoadRunReport(const std::filesystem::path& gameDirectory) {
    return ParseRunReport(readTail(gameDirectory / "anyps5-report.json", 16 * 1024 * 1024));
}

std::optional<PictureSize> LoadLastOutputSize(const std::filesystem::path& gameDirectory) {
    return LastOutputSize(readTail(gameDirectory / "aps5-summary.jsonl", SummaryTailBytes));
}

}
