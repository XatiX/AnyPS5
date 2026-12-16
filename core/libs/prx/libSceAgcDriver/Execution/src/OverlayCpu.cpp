#include "prx/libSceAgcDriver/Execution/include/OverlayCpu.hpp"
#include "prx/libSceAgcDriver/Execution/include/OverlayFiles.hpp"
#include <algorithm>
#include <chrono>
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
#include <ctime>
#include <unistd.h>
#endif

namespace OverlayReaders {
namespace {

std::optional<double> loadPercent(const CpuTicks& previous, const CpuTicks& next) {
    if (next.total <= previous.total || next.busy < previous.busy) return std::nullopt;
    const auto busy = next.busy - previous.busy;
    const auto total = next.total - previous.total;
    if (busy > total) return std::nullopt;
    return 100.0 * static_cast<double>(busy) / static_cast<double>(total);
}

std::optional<CpuTicks> parseTicks(std::string_view fields) {
    std::uint64_t values[8]{};
    std::size_t count = 0;
    while (count < 8) {
        fields = TrimText(fields);
        if (fields.empty()) break;
        const auto end = fields.find(' ');
        const auto value = ParseUnsigned(fields.substr(0, end));
        if (!value) return std::nullopt;
        values[count++] = *value;
        fields = end == std::string_view::npos ? std::string_view{} : fields.substr(end);
    }
    if (count < 4) return std::nullopt;
    CpuTicks ticks;
    for (const auto value : values) ticks.total += value;
    ticks.busy = ticks.total - values[3] - values[4];
    return ticks;
}

#ifdef _WIN32
std::uint64_t fileTime(const FILETIME& time) {
    return (static_cast<std::uint64_t>(time.dwHighDateTime) << 32) | time.dwLowDateTime;
}

SystemCpuTicks readSystemTicks() {
    SystemCpuTicks ticks;
    FILETIME idle{}, kernel{}, user{};
    if (GetSystemTimes(&idle, &kernel, &user)) {
        const auto total = fileTime(kernel) + fileTime(user);
        ticks.system = CpuTicks{total - fileTime(idle), total};
    }
    // The per-CPU query covers one processor group only.
    if (GetActiveProcessorGroupCount() != 1) return ticks;
    struct Performance {
        LARGE_INTEGER idle;
        LARGE_INTEGER kernel;
        LARGE_INTEGER user;
        LARGE_INTEGER reserved[2];
        ULONG count;
    };
    using Query = LONG(WINAPI*)(int, void*, ULONG, ULONG*);
    const HMODULE ntdll = GetModuleHandleW(L"ntdll.dll");
    const auto query = ntdll == nullptr ? nullptr : reinterpret_cast<Query>(reinterpret_cast<void*>(GetProcAddress(ntdll, "NtQuerySystemInformation")));
    if (query == nullptr) return ticks;
    std::vector<Performance> processors(GetActiveProcessorCount(0));
    ULONG size = 0;
    constexpr int processorPerformance = 8;
    if (query(processorPerformance, processors.data(), static_cast<ULONG>(processors.size() * sizeof(Performance)), &size) < 0) return ticks;
    processors.resize(size / sizeof(Performance));
    for (std::size_t id = 0; id < processors.size(); ++id) {
        const auto total = static_cast<std::uint64_t>(processors[id].kernel.QuadPart + processors[id].user.QuadPart);
        ticks.logical.push_back({static_cast<std::uint32_t>(id), {total - static_cast<std::uint64_t>(processors[id].idle.QuadPart), total}});
    }
    return ticks;
}

template <typename Visit>
bool visitProcessorRelations(LOGICAL_PROCESSOR_RELATIONSHIP relation, Visit visit) {
    DWORD size = 0;
    GetLogicalProcessorInformationEx(relation, nullptr, &size);
    if (size == 0) return false;
    std::vector<unsigned char> buffer(size);
    if (!GetLogicalProcessorInformationEx(relation, reinterpret_cast<PSYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX>(buffer.data()), &size)) return false;
    for (DWORD offset = 0; offset < size;) {
        const auto* entry = reinterpret_cast<const SYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX*>(buffer.data() + offset);
        visit(*entry);
        offset += entry->Size;
    }
    return true;
}
#else
std::optional<std::uint64_t> cacheBytes(std::string_view text) {
    text = TrimText(text);
    std::uint64_t unit = 1;
    if (text.ends_with('K')) unit = 1024u;
    else if (text.ends_with('M')) unit = 1024u * 1024u;
    if (unit != 1) text.remove_suffix(1);
    const auto value = ParseUnsigned(text);
    if (!value) return std::nullopt;
    return *value * unit;
}
#endif

}

SystemCpuTicks ParseProcStat(std::string_view stat) {
    SystemCpuTicks ticks;
    while (!stat.empty()) {
        const auto line = TakeLine(stat);
        if (!line.starts_with("cpu")) continue;
        const auto space = line.find(' ');
        if (space == std::string_view::npos) continue;
        const auto values = parseTicks(line.substr(space));
        if (!values) continue;
        if (space == 3) {
            ticks.system = values;
        } else if (const auto id = ParseUnsigned(line.substr(3, space - 3))) {
            ticks.logical.push_back({static_cast<std::uint32_t>(*id), *values});
        }
    }
    return ticks;
}

CpuLoad ComputeCpuLoad(const CpuSample& previous, const CpuSample& next) {
    CpuLoad load;
    if (previous.machine.system && next.machine.system) load.systemPercent = loadPercent(*previous.machine.system, *next.machine.system);
    for (const auto& cpu : next.machine.logical) {
        LogicalCpuLoad entry{cpu.id, std::nullopt};
        const auto before = std::ranges::find(previous.machine.logical, cpu.id, &LogicalCpuTicks::id);
        if (before != previous.machine.logical.end()) entry.percent = loadPercent(before->ticks, cpu.ticks);
        load.logical.push_back(entry);
    }
    if (previous.process && next.process && next.processors && *next.processors != 0
        && next.process->wallNanoseconds > previous.process->wallNanoseconds && next.process->cpuNanoseconds >= previous.process->cpuNanoseconds) {
        const auto cpu = static_cast<double>(next.process->cpuNanoseconds - previous.process->cpuNanoseconds);
        const auto wall = static_cast<double>(next.process->wallNanoseconds - previous.process->wallNanoseconds);
        load.processPercent = std::min(100.0, 100.0 * cpu / (wall * *next.processors));
    }
    return load;
}

CpuSample ReadCpuSample() {
    CpuSample sample;
    const auto wall = static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count());
#ifdef _WIN32
    sample.machine = readSystemTicks();
    FILETIME created{}, exited{}, kernel{}, user{};
    if (GetProcessTimes(GetCurrentProcess(), &created, &exited, &kernel, &user)) sample.process = ProcessCpuTime{(fileTime(kernel) + fileTime(user)) * 100u, wall};
    if (const auto count = GetActiveProcessorCount(ALL_PROCESSOR_GROUPS); count != 0) sample.processors = count;
#else
    if (const auto stat = ReadTextFile("/proc/stat")) sample.machine = ParseProcStat(*stat);
    timespec time{};
    if (clock_gettime(CLOCK_PROCESS_CPUTIME_ID, &time) == 0)
        sample.process = ProcessCpuTime{static_cast<std::uint64_t>(time.tv_sec) * 1'000'000'000u + static_cast<std::uint64_t>(time.tv_nsec), wall};
    if (const auto count = sysconf(_SC_NPROCESSORS_ONLN); count > 0) sample.processors = static_cast<std::uint32_t>(count);
#endif
    return sample;
}

std::optional<std::string> ParseCpuModel(std::string_view cpuinfo) {
    while (!cpuinfo.empty()) {
        const auto line = TakeLine(cpuinfo);
        const auto colon = line.find(':');
        if (colon == std::string_view::npos || TrimText(line.substr(0, colon)) != "model name") continue;
        const auto model = TrimText(line.substr(colon + 1));
        if (!model.empty()) return std::string(model);
    }
    return std::nullopt;
}

CpuInfo ReadCpuTopology(const std::filesystem::path& cpuRoot) {
    CpuInfo info;
#ifdef _WIN32
    static_cast<void>(cpuRoot);
    std::uint32_t cores = 0;
    std::uint32_t threads = 0;
    if (visitProcessorRelations(RelationProcessorCore, [&](const SYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX& entry) {
        ++cores;
        for (WORD group = 0; group < entry.Processor.GroupCount; ++group) {
            for (auto mask = entry.Processor.GroupMask[group].Mask; mask != 0; mask &= mask - 1) ++threads;
        }
    })) {
        info.physicalCores = cores;
        info.threads = threads;
    }
    visitProcessorRelations(RelationCache, [&](const SYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX& entry) {
        if (entry.Cache.Level == 3) info.l3Bytes.push_back(entry.Cache.CacheSize);
    });
#else
    std::set<std::string> cores;
    std::set<std::string> caches;
    std::set<std::uint64_t> ids;
    std::error_code error;
    for (std::filesystem::directory_iterator entry(cpuRoot, error), end; !error && entry != end; entry.increment(error)) {
        const auto name = entry->path().filename().string();
        if (!name.starts_with("cpu")) continue;
        if (const auto id = ParseUnsigned(std::string_view(name).substr(3))) ids.insert(*id);
    }
    std::uint32_t threads = 0;
    bool everyCoreKnown = true;
    for (const auto id : ids) {
        const auto cpu = cpuRoot / ("cpu" + std::to_string(id));
        if (ReadUnsignedFile(cpu / "online") == 0u) continue;
        ++threads;
        if (const auto siblings = ReadTextFile(cpu / "topology" / "thread_siblings_list")) cores.insert(*siblings);
        else everyCoreKnown = false;
        for (std::uint32_t index = 0;; ++index) {
            const auto cache = cpu / "cache" / ("index" + std::to_string(index));
            const auto level = ReadUnsignedFile(cache / "level");
            if (!level) break;
            if (*level != 3) continue;
            const auto shared = ReadTextFile(cache / "shared_cpu_list");
            const auto size = ReadTextFile(cache / "size");
            if (!shared || !size || !caches.insert(*shared).second) continue;
            if (const auto bytes = cacheBytes(*size)) info.l3Bytes.push_back(*bytes);
        }
    }
    if (threads != 0) info.threads = threads;
    if (everyCoreKnown && !cores.empty()) info.physicalCores = static_cast<std::uint32_t>(cores.size());
#endif
    return info;
}

CpuInfo ReadCpuInfo() {
    auto info = ReadCpuTopology("/sys/devices/system/cpu");
#ifdef _WIN32
    char name[256]{};
    DWORD size = sizeof(name);
    if (RegGetValueA(HKEY_LOCAL_MACHINE, "HARDWARE\\DESCRIPTION\\System\\CentralProcessor\\0", "ProcessorNameString", RRF_RT_REG_SZ, nullptr, name, &size) == ERROR_SUCCESS) {
        const auto model = TrimText(name);
        if (!model.empty()) info.model = std::string(model);
    }
#else
    if (const auto cpuinfo = ReadTextFile("/proc/cpuinfo")) info.model = ParseCpuModel(*cpuinfo);
#endif
    return info;
}

std::optional<double> ReadCpuCelsius(const std::filesystem::path& hwmonRoot) {
    std::error_code error;
    std::set<std::filesystem::path> sensors;
    for (std::filesystem::directory_iterator entry(hwmonRoot, error), end; !error && entry != end; entry.increment(error)) sensors.insert(entry->path());
    for (const auto& sensor : sensors) {
        const auto name = ReadTextFile(sensor / "name");
        if (!name) continue;
        const auto driver = TrimText(*name);
        if (driver != "coretemp" && driver != "k10temp" && driver != "zenpower") continue;
        if (const auto value = ReadUnsignedFile(sensor / "temp1_input")) return static_cast<double>(*value) / 1000.0;
    }
    return std::nullopt;
}

std::optional<double> ReadCpuCelsius() {
#ifdef _WIN32
    return std::nullopt;
#else
    return ReadCpuCelsius("/sys/class/hwmon");
#endif
}

}
