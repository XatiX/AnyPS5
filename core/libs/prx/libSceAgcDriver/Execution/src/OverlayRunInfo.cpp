#include "prx/libSceAgcDriver/Execution/include/OverlayRunInfo.hpp"
#include <algorithm>
#include <array>
#include <cstdlib>

#ifndef _WIN32
extern char** environ;
#endif

namespace AgcDriver {
namespace {

bool contains(std::string_view text, std::string_view part) {
    return text.find(part) != std::string_view::npos;
}

bool secretName(std::string_view name) {
    constexpr std::array<std::string_view, 9> Secrets{"TOKEN", "PASSWORD", "PASSCODE", "SECRET", "API_KEY", "KEYFILE", "ACCOUNT", "USER_NAME", "ONLINE_ID"};
    return std::any_of(Secrets.begin(), Secrets.end(), [name](std::string_view secret) { return contains(name, secret); });
}

std::string_view baseName(std::string_view path) {
    while (path.size() > 1 && (path.back() == '/' || path.back() == '\\')) path.remove_suffix(1);
    const auto separator = path.find_last_of("/\\");
    return separator == std::string_view::npos ? path : path.substr(separator + 1);
}

}

std::string FormatOverlayRunFlag(std::string_view name, std::string_view value, std::string_view hostUser) {
    std::string shown(name);
    shown += '=';
    if (value.empty()) return shown;
    if (secretName(name) || contains(value, "://") || contains(value, "@")) return shown + "(hidden)";
    std::string text(contains(value, "/") || contains(value, "\\") ? baseName(value) : value);
    if (!hostUser.empty() && contains(text, hostUser)) return shown + "(hidden)";
    return shown + text;
}

std::vector<std::string> OverlayRunFlags(const std::vector<std::string>& environment, std::string_view hostUser) {
    std::vector<std::string> flags;
    for (const std::string& entry : environment) {
        const std::string_view text = entry;
        const auto equals = text.find('=');
        if (equals == std::string_view::npos || (!text.starts_with("APS5_") && !text.starts_with("ANYPS5_"))) continue;
        flags.push_back(FormatOverlayRunFlag(text.substr(0, equals), text.substr(equals + 1), hostUser));
    }
    std::sort(flags.begin(), flags.end());
    return flags;
}

std::vector<std::string> CurrentOverlayRunFlags() {
    std::vector<std::string> environment;
#ifdef _WIN32
    char** entries = _environ;
    const char* user = std::getenv("USERNAME");
#else
    char** entries = environ;
    const char* user = std::getenv("USER");
#endif
    for (; entries != nullptr && *entries != nullptr; ++entries) environment.emplace_back(*entries);
    return OverlayRunFlags(environment, user != nullptr ? user : "");
}

}
