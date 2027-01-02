#ifndef CORE_LAUNCHER_INCLUDE_LAUNCHER_LAUNCHERRESOURCES_HPP
#define CORE_LAUNCHER_INCLUDE_LAUNCHER_LAUNCHERRESOURCES_HPP

#include <cstdint>
#include <string_view>

namespace Launcher {

inline constexpr std::uint16_t BannerResource = 256;
inline constexpr std::uint16_t GameInfoResource = 257;
inline constexpr std::string_view ProgramName = "anyps5-launcher.exe";
inline constexpr std::string_view OutputSuffix = "-Launcher.exe";

}

#endif
