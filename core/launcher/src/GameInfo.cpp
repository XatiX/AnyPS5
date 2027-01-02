#include <launcher/GameInfo.hpp>
#include <stdexcept>

namespace Launcher {

GameInfo ParseGameInfo(std::string_view text) {
    GameInfo info;
    while (!text.empty()) {
        const auto end = text.find('\n');
        const auto line = text.substr(0, end);
        text.remove_prefix(end == std::string_view::npos ? text.size() : end + 1);
        const auto separator = line.find('=');
        if (separator == std::string_view::npos) continue;
        const auto name = line.substr(0, separator);
        const std::string value(line.substr(separator + 1));
        if (name == "executable") info.Executable = value;
        else if (name == "title") info.Title = value;
        else if (name == "titleId") info.TitleId = value;
        else if (name == "version") info.Version = value;
    }
    if (info.Executable.empty() || info.Executable.find_first_of("/\\:") != std::string::npos) throw std::runtime_error("the launcher names no game program");
    return info;
}

}
