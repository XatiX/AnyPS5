#ifndef CORE_LAUNCHER_INCLUDE_LAUNCHER_GAMEINFO_HPP
#define CORE_LAUNCHER_INCLUDE_LAUNCHER_GAMEINFO_HPP

#include <string>
#include <string_view>

namespace Launcher {

struct GameInfo {
    std::string Executable;
    std::string Title;
    std::string TitleId;
    std::string Version;
};

GameInfo ParseGameInfo(std::string_view text);

}

#endif
