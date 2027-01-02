#ifndef CORE_LAUNCHER_INCLUDE_LAUNCHER_RUNHISTORY_HPP
#define CORE_LAUNCHER_INCLUDE_LAUNCHER_RUNHISTORY_HPP

#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>

namespace Launcher {

struct RunSummary {
    std::string Date;
    std::string Exit;
    std::optional<double> AverageFps;
};

struct PictureSize {
    std::uint32_t Width = 0;
    std::uint32_t Height = 0;

    bool operator==(const PictureSize&) const = default;
};

std::optional<RunSummary> ParseRunReport(std::string_view json);
std::optional<PictureSize> ParsePictureSize(std::string_view text);
std::optional<PictureSize> LastOutputSize(std::string_view summaryLines);
std::optional<RunSummary> LoadRunReport(const std::filesystem::path& gameDirectory);
std::optional<PictureSize> LoadLastOutputSize(const std::filesystem::path& gameDirectory);

}

#endif
