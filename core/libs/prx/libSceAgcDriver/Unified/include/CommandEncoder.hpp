#ifndef CORE_LIBS_PRX_LIBSCEAGCDRIVER_UNIFIED_INCLUDE_COMMANDENCODER_HPP
#define CORE_LIBS_PRX_LIBSCEAGCDRIVER_UNIFIED_INCLUDE_COMMANDENCODER_HPP

#include <cstdint>
#include <string>

#include <vulkan/vulkan.h>

namespace AgcDriver::Unified::CommandEncoder {

[[nodiscard]] bool Enabled();
[[nodiscard]] PFN_vkGetDeviceProcAddr Install(VkDevice device, PFN_vkGetDeviceProcAddr inner, std::uint32_t queueFamily);
void AttachThisThread();
void BeginBatch();
void EndBatch();
void Flush();
void Drain();
[[nodiscard]] std::string Line();

}

#endif
