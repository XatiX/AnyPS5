#include "prx/libSceAgcDriver/Execution/include/OverlaySources.hpp"
#include "prx/libSceAgcDriver/Execution/include/PerformanceOverlay.hpp"
#include "prx/libSceAgcDriver/Execution/include/Presentation.hpp"
#include "prx/libc/include/HostThread.hpp"
#include <atomic>
#include <cmath>
#include <utility>

namespace AgcDriver {
namespace {

std::atomic<int> hostRefreshRate{0};

}

OverlayHostReader MakeOverlayHostReader(std::uint32_t vendorId, std::uint32_t deviceId) {
    struct State {
        std::optional<OverlayReaders::CpuInfo> cpuInfo;
        std::unique_ptr<OverlayReaders::GpuReader> gpu;
    };
    return [state = std::make_shared<State>(), vendorId, deviceId] {
        if (!state->cpuInfo) state->cpuInfo = OverlayReaders::ReadCpuInfo();
        if (!state->gpu) state->gpu = std::make_unique<OverlayReaders::GpuReader>(vendorId, deviceId);
        OverlayHostSample sample;
        sample.cpu = OverlayReaders::ReadCpuSample();
        sample.cpuInfo = *state->cpuInfo;
        sample.cpuCelsius = OverlayReaders::ReadCpuCelsius();
        sample.processBytes = ReadProcessPrivateBytes();
        if (const auto commit = ReadCommitCharge()) {
            sample.commitBytes = commit->used;
            sample.commitLimit = commit->budget;
        }
        sample.memory = OverlayReaders::ReadSystemMemory();
        sample.gpu = state->gpu->Read();
        return sample;
    };
}

void FillOverlayHostFigures(const OverlayHostReadings& readings, OverlayFrameFigures& figures) {
    const auto& sample = readings.sample;
    auto& cpu = figures.cpu;
    cpu.processPercent = readings.load.processPercent;
    cpu.systemPercent = readings.load.systemPercent;
    cpu.corePercent.clear();
    for (const auto& core : readings.load.logical) {
        // A bar per processor or none: a bar at zero would claim an idle one.
        if (!core.percent) {
            cpu.corePercent.clear();
            break;
        }
        cpu.corePercent.push_back(*core.percent);
    }
    cpu.model = sample.cpuInfo.model.value_or(std::string());
    cpu.cores = sample.cpuInfo.physicalCores;
    cpu.threads = sample.cpuInfo.threads;
    cpu.l3Bytes = sample.cpuInfo.l3Bytes;
    if (sample.cpuCelsius) cpu.celsius = static_cast<int>(std::lround(*sample.cpuCelsius));
    figures.gpu.loadPercent = sample.gpu.loadPercent;
    figures.gpu.clockMhz = sample.gpu.coreClockMhz;
    figures.gpu.celsius = sample.gpu.temperatureCelsius;
    figures.gpu.powerWatts = sample.gpu.powerWatts;
    figures.gpu.powerLimitWatts = sample.gpu.powerLimitWatts;
    figures.gpu.fanPercent = sample.gpu.fanPercent;
    figures.memory.processBytes = sample.processBytes;
    figures.memory.commitBytes = sample.commitBytes;
    if (sample.memory) {
        figures.memory.systemUsedBytes = sample.memory->usedBytes;
        figures.memory.systemTotalBytes = sample.memory->totalBytes;
    }
}

void FillOverlayDriverFigures(const OverlayDriverFacts& facts, OverlayFrameFigures& figures) {
    figures.gpu.name = facts.gpuName;
    figures.gpu.driver = facts.driverVersion;
    figures.gpu.vramBytes = facts.vramTotalBytes;
    figures.memory.vramTotalBytes = facts.vramTotalBytes;
    figures.refreshHz = facts.refreshHz;
    figures.runtime.pipelinesMaking = facts.pipelinesMaking;
    figures.runtime.pipelinesMade = facts.pipelinesMade;
    figures.runtime.refusedShaders = facts.refusedShaders;
}

std::optional<double> OverlayHostRefreshRate() {
    const int hertz = hostRefreshRate.load(std::memory_order_relaxed);
    if (hertz <= 0) return std::nullopt;
    return hertz;
}

OverlayHostSampler::OverlayHostSampler(OverlayHostReader reader) : reader(std::move(reader)) {
    thread = Libc::StartHostJThread([this](std::stop_token stop) { run(std::move(stop)); });
}

OverlayHostSampler::~OverlayHostSampler() = default;

void OverlayHostSampler::Request() {
    {
        const std::lock_guard lock(mutex);
        pending = true;
    }
    requested.notify_one();
}

void OverlayHostSampler::Reset() {
    const std::lock_guard lock(mutex);
    ++generation;
    pending = false;
    latest.reset();
}

std::shared_ptr<const OverlayHostReadings> OverlayHostSampler::Latest() const {
    const std::lock_guard lock(mutex);
    return latest;
}

void OverlayHostSampler::run(std::stop_token stop) {
    OverlayReaders::CpuSample previous;
    std::uint64_t previousGeneration = 0;
    std::unique_lock lock(mutex);
    while (requested.wait(lock, stop, [this] { return pending; })) {
        pending = false;
        const auto started = generation;
        lock.unlock();
        auto readings = std::make_shared<OverlayHostReadings>();
        readings->sample = reader();
        if (previousGeneration != started) previous = {};
        readings->load = OverlayReaders::ComputeCpuLoad(previous, readings->sample.cpu);
        previous = readings->sample.cpu;
        previousGeneration = started;
        lock.lock();
        if (started == generation) latest = std::move(readings);
    }
}

}

extern "C" void AgcDriverSetHostRefreshRate_nid_postfix(int hertz) {
    AgcDriver::hostRefreshRate.store(hertz, std::memory_order_relaxed);
}
