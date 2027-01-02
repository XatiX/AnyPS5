#ifndef CORE_RELINKER_CLI_INCLUDE_GAMELAUNCHER_HPP
#define CORE_RELINKER_CLI_INCLUDE_GAMELAUNCHER_HPP

#include <cstdint>
#include <filesystem>
#include <string>
#include <vector>

namespace Cli {

struct GameLauncher {
    std::filesystem::path Path;
    std::vector<std::uint8_t> Bytes;
};

std::filesystem::path LauncherProgramPath();
std::filesystem::path LauncherMetadataDirectory(const std::filesystem::path& input, const std::filesystem::path& executable);
std::filesystem::path LauncherOutputPath(const std::filesystem::path& executable);
std::string LauncherGameInfo(const std::filesystem::path& sceSysDirectory, const std::filesystem::path& executable);
GameLauncher PrepareGameLauncher(const std::filesystem::path& program, const std::filesystem::path& sceSysDirectory, const std::filesystem::path& executable);

}

#endif
