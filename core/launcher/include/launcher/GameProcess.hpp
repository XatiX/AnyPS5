#ifndef CORE_LAUNCHER_INCLUDE_LAUNCHER_GAMEPROCESS_HPP
#define CORE_LAUNCHER_INCLUDE_LAUNCHER_GAMEPROCESS_HPP

#include <cstdint>
#include <filesystem>
#include <map>
#include <optional>
#include <string>

namespace Launcher {

std::wstring EnvironmentBlock(const std::map<std::string, std::string>& changes);

class GameProcess {
public:
    GameProcess() = default;
    ~GameProcess();
    GameProcess(const GameProcess&) = delete;
    GameProcess& operator=(const GameProcess&) = delete;

    static bool IsRunning(const std::filesystem::path& executable);

    void Start(const std::filesystem::path& executable, const std::map<std::string, std::string>& environment, const std::optional<std::filesystem::path>& log);
    bool Active() const { return process != nullptr; }
    std::optional<std::uint32_t> PollExit();

private:
    void* process = nullptr;
};

}

#endif
