#ifndef CORE_LIBS_PRX_LIBSCEAGCDRIVER_EXECUTION_INCLUDE_OVERLAYRAM_HPP
#define CORE_LIBS_PRX_LIBSCEAGCDRIVER_EXECUTION_INCLUDE_OVERLAYRAM_HPP

#include <cstdint>
#include <optional>
#include <string_view>

namespace OverlayReaders {

struct SystemMemory {
    std::uint64_t usedBytes = 0;
    std::uint64_t totalBytes = 0;
};

std::optional<SystemMemory> ParseSystemMemory(std::string_view meminfo);
std::optional<SystemMemory> ReadSystemMemory();

}

#endif
