#ifndef CORE_LIBS_PRX_LIBSCEAGCDRIVER_EXECUTION_INCLUDE_OVERLAYGPU_HPP
#define CORE_LIBS_PRX_LIBSCEAGCDRIVER_EXECUTION_INCLUDE_OVERLAYGPU_HPP

#include <cstdint>
#include <filesystem>
#include <memory>
#include <optional>

namespace OverlayReaders {

struct GpuStatus {
    std::optional<double> loadPercent;
    std::optional<double> coreClockMhz;
    std::optional<double> temperatureCelsius;
    std::optional<double> powerWatts;
    std::optional<double> powerLimitWatts;
    std::optional<double> fanPercent;
};

struct NvmlUtilization {
    unsigned int gpu;
    unsigned int memory;
};

struct NvmlFunctions {
    int (*utilization)(void*, NvmlUtilization*) = nullptr;
    int (*clock)(void*, int, unsigned int*) = nullptr;
    int (*temperature)(void*, int, unsigned int*) = nullptr;
    int (*power)(void*, unsigned int*) = nullptr;
    int (*powerLimit)(void*, unsigned int*) = nullptr;
    int (*fan)(void*, unsigned int*) = nullptr;
};

GpuStatus ReadNvmlStatus(const NvmlFunctions& functions, void* device);
GpuStatus ReadAmdStatus(const std::filesystem::path& deviceRoot);
std::optional<std::filesystem::path> FindAmdDevice(const std::filesystem::path& drmRoot, std::uint32_t deviceId);

// Takes the PCI ids of the rendering device; a device id of 0 takes the first GPU of that vendor.
class GpuReader {
public:
    GpuReader(std::uint32_t vendorId, std::uint32_t deviceId);
    ~GpuReader();
    GpuReader(const GpuReader&) = delete;
    GpuReader& operator=(const GpuReader&) = delete;

    GpuStatus Read() const;

private:
    struct Source;
    std::unique_ptr<Source> source;
};

}

#endif
