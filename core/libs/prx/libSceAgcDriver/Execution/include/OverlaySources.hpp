#ifndef CORE_LIBS_PRX_LIBSCEAGCDRIVER_EXECUTION_INCLUDE_OVERLAYSOURCES_HPP
#define CORE_LIBS_PRX_LIBSCEAGCDRIVER_EXECUTION_INCLUDE_OVERLAYSOURCES_HPP

// Joins the host readers and the presenting GPU driver to the frame statistics panel. Nothing here draws or calls the driver.
#include "prx/libSceAgcDriver/Execution/include/OverlayCpu.hpp"
#include "prx/libSceAgcDriver/Execution/include/OverlayFrameStats.hpp"
#include "prx/libSceAgcDriver/Execution/include/OverlayGpu.hpp"
#include "prx/libSceAgcDriver/Execution/include/OverlayRam.hpp"
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <thread>

namespace AgcDriver {

struct OverlayGpuIdentity {
    std::string_view name;
    std::string_view driverVersion;
    std::uint32_t vendorId = 0;
    std::uint32_t deviceId = 0;
};

// What the presenting driver knows; a field it does not know stays empty or absent.
struct OverlayDriverFacts {
    std::string gpuName;
    std::string driverVersion;
    std::optional<std::uint64_t> vramTotalBytes;
    std::optional<double> refreshHz;
    std::optional<std::uint64_t> pipelinesMaking;
    std::optional<std::uint64_t> pipelinesMade;
    std::optional<std::uint64_t> refusedShaders;
};

struct OverlayHostSample {
    OverlayReaders::CpuSample cpu;
    OverlayReaders::CpuInfo cpuInfo;
    std::optional<double> cpuCelsius;
    std::optional<std::uint64_t> processBytes;
    std::optional<std::uint64_t> commitBytes;
    std::optional<std::uint64_t> commitLimit;
    std::optional<OverlayReaders::SystemMemory> memory;
    OverlayReaders::GpuStatus gpu;
};

struct OverlayHostReadings {
    OverlayHostSample sample;
    // Against the sample before; absent figures in the first one.
    OverlayReaders::CpuLoad load;
};

using OverlayHostReader = std::function<OverlayHostSample()>;

// The reader of this host; the PCI ids pick the GPU. It is slow: call it off the present path.
OverlayHostReader MakeOverlayHostReader(std::uint32_t vendorId, std::uint32_t deviceId);

void FillOverlayHostFigures(const OverlayHostReadings& readings, OverlayFrameFigures& figures);
void FillOverlayDriverFigures(const OverlayDriverFacts& facts, OverlayFrameFigures& figures);

// The window display's refresh rate as the window system last reported it; absent before that.
std::optional<double> OverlayHostRefreshRate();

// Runs the reader on its own thread, once per request.
class OverlayHostSampler {
public:
    explicit OverlayHostSampler(OverlayHostReader reader);
    ~OverlayHostSampler();
    OverlayHostSampler(const OverlayHostSampler&) = delete;
    OverlayHostSampler& operator=(const OverlayHostSampler&) = delete;

    void Request();
    // Forgets the readings, also of a sample that is under way.
    void Reset();
    // Null until a sample is finished.
    std::shared_ptr<const OverlayHostReadings> Latest() const;

private:
    void run(std::stop_token stop);

    OverlayHostReader reader;
    mutable std::mutex mutex;
    std::condition_variable_any requested;
    bool pending = false;
    std::uint64_t generation = 0;
    std::shared_ptr<const OverlayHostReadings> latest;
    std::jthread thread;
};

}

#endif
