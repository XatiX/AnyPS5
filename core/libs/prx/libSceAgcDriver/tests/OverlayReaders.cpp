#include "prx/libSceAgcDriver/Execution/include/OverlayCpu.hpp"
#include "prx/libSceAgcDriver/Execution/include/OverlayFiles.hpp"
#include "prx/libSceAgcDriver/Execution/include/OverlayGpu.hpp"
#include "prx/libSceAgcDriver/Execution/include/OverlayRam.hpp"
#include <chrono>
#include <cmath>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <stdexcept>
#include <string>
#include <string_view>

namespace {

using namespace OverlayReaders;

void require(bool condition, const std::string& reason) {
    if (!condition) throw std::runtime_error(reason);
}

bool is(const std::optional<double>& value, double expected) {
    return value && std::abs(*value - expected) < 1e-9;
}

class Fixture {
public:
    Fixture() : root(std::filesystem::temp_directory_path() / ("overlay_readers_" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()))) {
        std::filesystem::create_directories(root);
    }
    ~Fixture() {
        std::error_code error;
        std::filesystem::remove_all(root, error);
    }
    void Write(const std::string& file, std::string_view text) const {
        const auto path = root / file;
        std::filesystem::create_directories(path.parent_path());
        std::ofstream(path, std::ios::binary) << text;
    }
    const std::filesystem::path root;
};

void cpuLoadTests() {
    CpuSample before;
    before.machine = ParseProcStat("cpu  100 0 100 700 100 0 0 0 50 0\ncpu0 50 0 50 350 50 0 0 0 0 0\ncpu2 1 1 1 1\nintr 5\n");
    require(before.machine.system && before.machine.system->busy == 200 && before.machine.system->total == 1000, "the aggregate line is read wrong");
    require(before.machine.logical.size() == 2 && before.machine.logical[1].id == 2, "the per-CPU lines are read wrong");
    CpuSample after;
    after.machine = ParseProcStat("cpu  350 0 100 1450 100 0 0 0 50 0\ncpu0 150 0 50 350 50 0 0 0 0 0\ncpu1 9 9 9 9\ncpu2 1 1 1 1\n");
    before.process = ProcessCpuTime{1'000, 10'000};
    after.process = ProcessCpuTime{3'000, 11'000};
    after.processors = 4;
    const auto load = ComputeCpuLoad(before, after);
    require(is(load.systemPercent, 25.0), "the system load is wrong");
    require(is(load.processPercent, 50.0), "2 us of CPU in 1 us on 4 processors is not 50 percent");
    require(load.logical.size() == 3 && is(load.logical[0].percent, 100.0), "the per-CPU load is wrong");
    require(!load.logical[1].percent && !load.logical[2].percent, "a CPU without two samples or without new ticks has a load");
    const auto empty = ComputeCpuLoad({}, {});
    require(!empty.systemPercent && !empty.processPercent && empty.logical.empty(), "empty samples give a load");
    require(!ParseProcStat("cpu  1 x 3 4\n").system, "a damaged line gives ticks");
}

void cpuInfoTests() {
    require(ParseCpuModel("processor\t: 0\nmodel\t\t: 183\nmodel name\t: Example CPU @ 3GHz\n") == "Example CPU @ 3GHz", "the model name is wrong");
    require(!ParseCpuModel("processor : 0\n"), "a missing model name is invented");
#ifndef _WIN32
    const Fixture fixture;
    for (int cpu = 0; cpu < 4; ++cpu) {
        const auto base = "cpu" + std::to_string(cpu) + "/";
        fixture.Write(base + "topology/thread_siblings_list", cpu < 2 ? "0-1\n" : "2-3\n");
        fixture.Write(base + "cache/index0/level", "1\n");
        fixture.Write(base + "cache/index1/level", "3\n");
        fixture.Write(base + "cache/index1/shared_cpu_list", cpu < 2 ? "0-1\n" : "2-3\n");
        fixture.Write(base + "cache/index1/size", cpu < 2 ? "98304K\n" : "32M\n");
    }
    fixture.Write("cpu4/online", "0\n");
    fixture.Write("cpufreq/policy0", "");
    const auto info = ReadCpuTopology(fixture.root);
    require(info.threads == 4u && info.physicalCores == 2u, "the core or thread count is wrong");
    require(info.l3Bytes.size() == 2 && info.l3Bytes[0] == 98304ull * 1024 && info.l3Bytes[1] == 32ull * 1024 * 1024, "the L3 sizes are wrong");
    const auto none = ReadCpuTopology(fixture.root / "absent");
    require(!none.threads && !none.physicalCores && none.l3Bytes.empty(), "a missing tree gives a topology");
    fixture.Write("hwmon/hwmon0/name", "nvme\n");
    fixture.Write("hwmon/hwmon0/temp1_input", "90000\n");
    require(!ReadCpuCelsius(fixture.root / "hwmon"), "a disk sensor reads as the CPU");
    fixture.Write("hwmon/hwmon1/name", "k10temp\n");
    fixture.Write("hwmon/hwmon1/temp1_input", "61500\n");
    require(is(ReadCpuCelsius(fixture.root / "hwmon"), 61.5), "the CPU temperature is wrong");
#endif
}

void memoryTests() {
    const auto memory = ParseSystemMemory("MemTotal:       1000 kB\nMemFree:  10 kB\nMemAvailable:    400 kB\n");
    require(memory && memory->totalBytes == 1000 * 1024 && memory->usedBytes == 600 * 1024, "system memory is wrong");
    require(!ParseSystemMemory("MemTotal: 1000 kB\n"), "memory without MemAvailable is invented");
    require(!ParseSystemMemory("MemTotal: 10 kB\nMemAvailable: 20 kB\n"), "more available than total is accepted");
}

int nvmlUtilization(void*, NvmlUtilization* value) {
    value->gpu = 90;
    value->memory = 10;
    return 0;
}
int nvmlValue(void*, unsigned int* value) {
    *value = 321000;
    return 0;
}
int nvmlTyped(void*, int, unsigned int* value) {
    *value = 58;
    return 0;
}
int nvmlUnsupported(void*, unsigned int* value) {
    *value = 77;
    return 3;
}

void gpuTests() {
    const auto status = ReadNvmlStatus({nvmlUtilization, nvmlTyped, nvmlTyped, nvmlValue, nullptr, nvmlUnsupported}, nullptr);
    require(is(status.loadPercent, 90) && is(status.coreClockMhz, 58) && is(status.temperatureCelsius, 58) && is(status.powerWatts, 321), "NVML values are wrong");
    require(!status.powerLimitWatts && !status.fanPercent, "a missing or failed NVML query gives a value");

    const Fixture fixture;
    fixture.Write("card0/device/vendor", "0x10de\n");
    fixture.Write("card1-DP-1/status", "connected\n");
    fixture.Write("card1/device/vendor", "0x1002\n");
    fixture.Write("card1/device/device", "0x744c\n");
    require(FindAmdDevice(fixture.root, 0x744c) == fixture.root / "card1" / "device", "the AMD card is not found");
    require(FindAmdDevice(fixture.root, 0) == fixture.root / "card1" / "device", "device id 0 does not take the AMD card");
    require(!FindAmdDevice(fixture.root, 0x1234), "another device id matches");
    fixture.Write("card1/device/gpu_busy_percent", "37\n");
    fixture.Write("card1/device/hwmon/hwmon3/freq1_input", "2500000000\n");
    fixture.Write("card1/device/hwmon/hwmon3/temp1_input", "55000\n");
    fixture.Write("card1/device/hwmon/hwmon3/power1_input", "120500000\n");
    fixture.Write("card1/device/hwmon/hwmon3/power1_cap", "303000000\n");
    fixture.Write("card1/device/hwmon/hwmon3/pwm1", "51\n");
    fixture.Write("card1/device/hwmon/hwmon3/pwm1_max", "255\n");
    const auto amd = ReadAmdStatus(fixture.root / "card1" / "device");
    require(is(amd.loadPercent, 37) && is(amd.coreClockMhz, 2500) && is(amd.temperatureCelsius, 55) && is(amd.powerWatts, 120.5) && is(amd.powerLimitWatts, 303) && is(amd.fanPercent, 20), "AMD values are wrong");
    const auto none = ReadAmdStatus(fixture.root / "card0" / "device");
    require(!none.loadPercent && !none.coreClockMhz && !none.temperatureCelsius && !none.powerWatts && !none.powerLimitWatts && !none.fanPercent, "a card without files gives values");
}

std::string text(const std::optional<double>& value) {
    return value ? std::to_string(*value) : "-";
}

void printLive(std::uint32_t vendorId) {
    const auto info = ReadCpuInfo();
    const auto first = ReadCpuSample();
    for (const auto end = std::chrono::steady_clock::now() + std::chrono::milliseconds(200); std::chrono::steady_clock::now() < end;) {}
    const auto load = ComputeCpuLoad(first, ReadCpuSample());
    std::cout << info.model.value_or("-") << ", cores " << info.physicalCores.value_or(0) << ", threads " << info.threads.value_or(0) << ", L3";
    for (const auto bytes : info.l3Bytes) std::cout << ' ' << bytes;
    std::cout << "\nprocess " << text(load.processPercent) << ", system " << text(load.systemPercent) << ", logical " << load.logical.size() << ", CPU C " << text(ReadCpuCelsius()) << '\n';
    if (const auto memory = ReadSystemMemory()) std::cout << "RAM " << memory->usedBytes << " / " << memory->totalBytes << '\n';
    const auto gpu = GpuReader(vendorId, 0).Read();
    std::cout << "GPU load " << text(gpu.loadPercent) << ", MHz " << text(gpu.coreClockMhz) << ", C " << text(gpu.temperatureCelsius) << ", W " << text(gpu.powerWatts)
        << " / " << text(gpu.powerLimitWatts) << ", fan " << text(gpu.fanPercent) << '\n';
}

}

int main(int argc, char** argv) {
    try {
        if (argc == 3 && std::string_view(argv[1]) == "live") {
            printLive(static_cast<std::uint32_t>(ParseUnsigned(argv[2], 16).value_or(0)));
            return 0;
        }
        cpuLoadTests();
        cpuInfoTests();
        memoryTests();
        gpuTests();
        return 0;
    } catch (const std::exception& error) {
        std::fprintf(stderr, "%s\n", error.what());
        return 1;
    }
}
