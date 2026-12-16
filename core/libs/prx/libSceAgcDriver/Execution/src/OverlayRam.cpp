#include "prx/libSceAgcDriver/Execution/include/OverlayRam.hpp"
#include "prx/libSceAgcDriver/Execution/include/OverlayFiles.hpp"
#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#endif

namespace OverlayReaders {

std::optional<SystemMemory> ParseSystemMemory(std::string_view meminfo) {
    std::optional<std::uint64_t> total;
    std::optional<std::uint64_t> available;
    while (!meminfo.empty()) {
        const auto line = TakeLine(meminfo);
        const auto colon = line.find(':');
        if (colon == std::string_view::npos) continue;
        const auto name = line.substr(0, colon);
        if (name != "MemTotal" && name != "MemAvailable") continue;
        auto value = TrimText(line.substr(colon + 1));
        if (!value.ends_with(" kB")) continue;
        value.remove_suffix(3);
        (name == "MemTotal" ? total : available) = ParseUnsigned(value);
    }
    if (!total || !available || *available > *total) return std::nullopt;
    return SystemMemory{(*total - *available) * 1024u, *total * 1024u};
}

std::optional<SystemMemory> ReadSystemMemory() {
#ifdef _WIN32
    MEMORYSTATUSEX status{};
    status.dwLength = sizeof(status);
    if (GlobalMemoryStatusEx(&status) == 0) return std::nullopt;
    return SystemMemory{status.ullTotalPhys - status.ullAvailPhys, status.ullTotalPhys};
#else
    const auto meminfo = ReadTextFile("/proc/meminfo");
    if (!meminfo) return std::nullopt;
    return ParseSystemMemory(*meminfo);
#endif
}

}
