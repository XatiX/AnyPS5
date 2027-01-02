#ifndef ELFPATCHER_WINDOWS_WINDOWSLAUNCHERBUILDER_HPP
#define ELFPATCHER_WINDOWS_WINDOWSLAUNCHERBUILDER_HPP

#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <vector>

namespace Elfpatcher::Windows {

struct LauncherContent {
    std::optional<std::vector<std::uint8_t>> Icon;
    std::filesystem::path IconPath;
    std::optional<std::vector<std::uint8_t>> Banner;
    std::filesystem::path BannerPath;
    std::string GameInfo;
};

class WindowsLauncherBuilder {
public:
    std::vector<std::uint8_t> Build(std::vector<std::uint8_t> launcher, const LauncherContent& content) const;
};

}

#endif
