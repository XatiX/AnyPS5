#ifndef CORE_LAUNCHER_INCLUDE_LAUNCHER_LAUNCHERSETTINGS_HPP
#define CORE_LAUNCHER_INCLUDE_LAUNCHER_LAUNCHERSETTINGS_HPP

#include <filesystem>
#include <map>
#include <span>
#include <string>
#include <string_view>

namespace Launcher {

class LauncherSettings {
public:
    static constexpr std::string_view LogToFile = "launcher.logToFile";

    static LauncherSettings Parse(std::string_view text);
    static LauncherSettings Load(const std::filesystem::path& path);
    static bool ValidVariableName(std::string_view name);

    void Save(const std::filesystem::path& path) const;
    std::string Serialize() const;
    std::string Get(std::string_view name) const;
    void Set(std::string_view name, std::string_view value);
    void Reset(std::span<const std::string_view> names);
    std::map<std::string, std::string> Environment() const;
    std::string OtherVariables(std::span<const std::string_view> known) const;
    void SetOtherVariables(std::span<const std::string_view> known, std::string_view text);

    bool operator==(const LauncherSettings&) const = default;

private:
    std::map<std::string, std::string, std::less<>> values;
};

}

#endif
