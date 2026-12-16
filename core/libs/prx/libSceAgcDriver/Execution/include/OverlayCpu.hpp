#ifndef CORE_LIBS_PRX_LIBSCEAGCDRIVER_EXECUTION_INCLUDE_OVERLAYCPU_HPP
#define CORE_LIBS_PRX_LIBSCEAGCDRIVER_EXECUTION_INCLUDE_OVERLAYCPU_HPP

#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace OverlayReaders {

struct CpuTicks {
    std::uint64_t busy = 0;
    std::uint64_t total = 0;
};

struct LogicalCpuTicks {
    std::uint32_t id = 0;
    CpuTicks ticks;
};

struct SystemCpuTicks {
    std::optional<CpuTicks> system;
    std::vector<LogicalCpuTicks> logical;
};

struct ProcessCpuTime {
    std::uint64_t cpuNanoseconds = 0;
    std::uint64_t wallNanoseconds = 0;
};

struct CpuSample {
    SystemCpuTicks machine;
    std::optional<ProcessCpuTime> process;
    std::optional<std::uint32_t> processors;
};

struct LogicalCpuLoad {
    std::uint32_t id = 0;
    std::optional<double> percent;
};

struct CpuLoad {
    std::optional<double> processPercent;
    std::optional<double> systemPercent;
    std::vector<LogicalCpuLoad> logical;
};

struct CpuInfo {
    std::optional<std::string> model;
    std::optional<std::uint32_t> physicalCores;
    std::optional<std::uint32_t> threads;
    std::vector<std::uint64_t> l3Bytes;
};

SystemCpuTicks ParseProcStat(std::string_view stat);
CpuLoad ComputeCpuLoad(const CpuSample& previous, const CpuSample& next);
CpuSample ReadCpuSample();

std::optional<std::string> ParseCpuModel(std::string_view cpuinfo);
CpuInfo ReadCpuTopology(const std::filesystem::path& cpuRoot);
CpuInfo ReadCpuInfo();

std::optional<double> ReadCpuCelsius(const std::filesystem::path& hwmonRoot);
std::optional<double> ReadCpuCelsius();

}

#endif
