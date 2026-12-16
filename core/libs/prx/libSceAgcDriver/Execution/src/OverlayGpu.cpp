#include "prx/libSceAgcDriver/Execution/include/OverlayGpu.hpp"
#include "prx/libSceAgcDriver/Execution/include/OverlayFiles.hpp"
#include <set>
#include <system_error>
#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#else
#include <dlfcn.h>
#endif

namespace OverlayReaders {
namespace {

constexpr std::uint32_t AmdVendor = 0x1002;
constexpr std::uint32_t NvidiaVendor = 0x10de;

struct NvmlPciInfo {
    char busIdLegacy[16];
    unsigned int domain;
    unsigned int bus;
    unsigned int device;
    unsigned int pciDeviceId;
    unsigned int pciSubSystemId;
    char busId[32];
};

std::optional<double> scaledFile(const std::filesystem::path& path, double divisor) {
    const auto value = ReadUnsignedFile(path);
    if (!value) return std::nullopt;
    return static_cast<double>(*value) / divisor;
}

std::set<std::filesystem::path> entries(const std::filesystem::path& root) {
    std::set<std::filesystem::path> paths;
    std::error_code error;
    for (std::filesystem::directory_iterator entry(root, error), end; !error && entry != end; entry.increment(error)) paths.insert(entry->path());
    return paths;
}

class NvmlLibrary {
public:
    NvmlLibrary() {
#ifdef _WIN32
        handle = LoadLibraryExW(L"nvml.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
#else
        handle = dlopen("libnvidia-ml.so.1", RTLD_NOW | RTLD_LOCAL);
#endif
    }

    ~NvmlLibrary() {
        if (shutdown != nullptr) shutdown();
        if (handle == nullptr) return;
#ifdef _WIN32
        FreeLibrary(static_cast<HMODULE>(handle));
#else
        dlclose(handle);
#endif
    }

    NvmlLibrary(const NvmlLibrary&) = delete;
    NvmlLibrary& operator=(const NvmlLibrary&) = delete;

    void* Open(std::uint32_t deviceId) {
        int (*init)() = nullptr;
        int (*stop)() = nullptr;
        int (*count)(unsigned int*) = nullptr;
        int (*byIndex)(unsigned int, void**) = nullptr;
        int (*pciInfo)(void*, NvmlPciInfo*) = nullptr;
        load(init, "nvmlInit_v2");
        load(stop, "nvmlShutdown");
        load(count, "nvmlDeviceGetCount_v2");
        load(byIndex, "nvmlDeviceGetHandleByIndex_v2");
        load(pciInfo, "nvmlDeviceGetPciInfo_v3");
        if (init == nullptr || stop == nullptr || count == nullptr || byIndex == nullptr || init() != 0) return nullptr;
        shutdown = stop;
        unsigned int devices = 0;
        if (count(&devices) != 0) return nullptr;
        for (unsigned int index = 0; index < devices; ++index) {
            void* device = nullptr;
            if (byIndex(index, &device) != 0) continue;
            if (deviceId == 0) return device;
            NvmlPciInfo info{};
            if (pciInfo != nullptr && pciInfo(device, &info) == 0 && info.pciDeviceId >> 16 == deviceId) return device;
        }
        return nullptr;
    }

    NvmlFunctions Functions() const {
        NvmlFunctions functions;
        load(functions.utilization, "nvmlDeviceGetUtilizationRates");
        load(functions.clock, "nvmlDeviceGetClockInfo");
        load(functions.temperature, "nvmlDeviceGetTemperature");
        load(functions.power, "nvmlDeviceGetPowerUsage");
        load(functions.powerLimit, "nvmlDeviceGetEnforcedPowerLimit");
        load(functions.fan, "nvmlDeviceGetFanSpeed");
        return functions;
    }

private:
    template <typename Function>
    void load(Function& function, const char* name) const {
        if (handle == nullptr) return;
#ifdef _WIN32
        function = reinterpret_cast<Function>(reinterpret_cast<void*>(GetProcAddress(static_cast<HMODULE>(handle), name)));
#else
        function = reinterpret_cast<Function>(dlsym(handle, name));
#endif
    }

    void* handle = nullptr;
    int (*shutdown)() = nullptr;
};

}

GpuStatus ReadNvmlStatus(const NvmlFunctions& functions, void* device) {
    GpuStatus status;
    NvmlUtilization utilization{};
    unsigned int value = 0;
    if (functions.utilization != nullptr && functions.utilization(device, &utilization) == 0) status.loadPercent = utilization.gpu;
    if (functions.clock != nullptr && functions.clock(device, 0, &value) == 0) status.coreClockMhz = value;
    if (functions.temperature != nullptr && functions.temperature(device, 0, &value) == 0) status.temperatureCelsius = value;
    if (functions.power != nullptr && functions.power(device, &value) == 0) status.powerWatts = value / 1000.0;
    if (functions.powerLimit != nullptr && functions.powerLimit(device, &value) == 0) status.powerLimitWatts = value / 1000.0;
    if (functions.fan != nullptr && functions.fan(device, &value) == 0) status.fanPercent = value;
    return status;
}

GpuStatus ReadAmdStatus(const std::filesystem::path& deviceRoot) {
    GpuStatus status;
    status.loadPercent = scaledFile(deviceRoot / "gpu_busy_percent", 1.0);
    for (const auto& sensor : entries(deviceRoot / "hwmon")) {
        status.coreClockMhz = scaledFile(sensor / "freq1_input", 1'000'000.0);
        status.temperatureCelsius = scaledFile(sensor / "temp1_input", 1000.0);
        status.powerWatts = scaledFile(sensor / "power1_average", 1'000'000.0);
        if (!status.powerWatts) status.powerWatts = scaledFile(sensor / "power1_input", 1'000'000.0);
        status.powerLimitWatts = scaledFile(sensor / "power1_cap", 1'000'000.0);
        const auto duty = ReadUnsignedFile(sensor / "pwm1");
        const auto maximum = ReadUnsignedFile(sensor / "pwm1_max");
        if (duty && maximum && *maximum != 0) status.fanPercent = 100.0 * static_cast<double>(*duty) / static_cast<double>(*maximum);
        break;
    }
    return status;
}

std::optional<std::filesystem::path> FindAmdDevice(const std::filesystem::path& drmRoot, std::uint32_t deviceId) {
    for (const auto& card : entries(drmRoot)) {
        const auto name = card.filename().string();
        if (!name.starts_with("card") || !ParseUnsigned(std::string_view(name).substr(4))) continue;
        const auto device = card / "device";
        if (ReadUnsignedFile(device / "vendor", 16) != AmdVendor) continue;
        if (deviceId == 0 || ReadUnsignedFile(device / "device", 16) == deviceId) return device;
    }
    return std::nullopt;
}

struct GpuReader::Source {
    std::optional<std::filesystem::path> amd;
    std::unique_ptr<NvmlLibrary> nvml;
    NvmlFunctions functions;
    void* device = nullptr;
};

GpuReader::GpuReader(std::uint32_t vendorId, std::uint32_t deviceId) : source(std::make_unique<Source>()) {
    if (vendorId == NvidiaVendor) {
        source->nvml = std::make_unique<NvmlLibrary>();
        source->device = source->nvml->Open(deviceId);
        if (source->device != nullptr) source->functions = source->nvml->Functions();
    }
#ifndef _WIN32
    if (vendorId == AmdVendor) source->amd = FindAmdDevice("/sys/class/drm", deviceId);
#endif
}

GpuReader::~GpuReader() = default;

GpuStatus GpuReader::Read() const {
    if (source->device != nullptr) return ReadNvmlStatus(source->functions, source->device);
    if (source->amd) return ReadAmdStatus(*source->amd);
    return {};
}

}
