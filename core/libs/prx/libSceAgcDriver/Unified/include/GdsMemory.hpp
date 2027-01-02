#ifndef CORE_LIBS_PRX_LIBSCEAGCDRIVER_UNIFIED_INCLUDE_GDSMEMORY_HPP
#define CORE_LIBS_PRX_LIBSCEAGCDRIVER_UNIFIED_INCLUDE_GDSMEMORY_HPP

#include "prx/libSceAgcDriver/Graphics/include/Context.hpp"
#include <cstdint>
#include <optional>
#include <span>
#include <string>

namespace AgcDriver::Graphics {
class Recorder;
}

namespace AgcDriver::Unified::Gds {

struct Target {
    VkBuffer buffer = VK_NULL_HANDLE;
    VkDeviceSize offset = 0;
};

[[nodiscard]] bool Touches(std::span<const std::uint32_t> packet);
[[nodiscard]] std::optional<Target> ForGpu(const Graphics::Context& context, Graphics::Recorder* recorder);
void ForHost(const Graphics::Context& context, Graphics::Recorder& recorder);
void Reset();
[[nodiscard]] std::string Line();

}

#endif
