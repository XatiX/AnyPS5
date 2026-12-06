#include "prx/libSceAgcDriver/Unified/include/HeapSampler.hpp"
#include "prx/libSceAgcDriver/Execution/include/GuestMemory.hpp"
#include <algorithm>
#include <array>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <map>
#include <mutex>
#include <span>
#include <unordered_map>
#include <vector>

#ifdef _WIN32
#include <windows.h>

void HostAllocatorSetHooks(void (*onAllocate)(void*, std::size_t), void (*onRelease)(void*)) noexcept;
#endif

namespace AgcDriver::Unified::HeapSampler {

namespace {

constexpr std::size_t Frames = 16;
constexpr std::size_t FilterSlots = 1u << 16u;
constexpr std::size_t SitesShown = 400;

struct Site {
    std::array<unsigned long long, Frames> frames{};
    std::uint64_t bytes = 0;
    std::uint64_t blocks = 0;
};

struct Live {
    std::uint64_t weight = 0;
    std::uint32_t site = 0;
};

struct State {
    std::mutex mutex;
    std::unordered_map<void*, Live> live;
    std::map<std::array<unsigned long long, Frames>, std::uint32_t> ids;
    std::vector<Site> sites;
    std::uint64_t sampledBytes = 0;
};

std::array<std::atomic<std::uint32_t>, FilterSlots> filter{};
thread_local std::int64_t countdown = 0;
thread_local bool inside = false;

const char* path() {
    static const char* const value = std::getenv("APS5_RECODE_HEAP_SAMPLE");
    return value;
}

std::int64_t interval() {
    static const std::int64_t bytes = [] {
        const char* value = std::getenv("APS5_RECODE_HEAP_SAMPLE_KIB");
        const auto kib = value != nullptr ? std::strtoull(value, nullptr, 10) : 0u;
        return static_cast<std::int64_t>((kib != 0u ? kib : 256u) << 10u);
    }();
    return bytes;
}

State& state() {
    static auto& value = *new State();
    return value;
}

std::size_t slotOf(const void* block) {
    return static_cast<std::size_t>((reinterpret_cast<std::uintptr_t>(block) >> 4u) * 0x9e3779b97f4a7c15ull >> 48u);
}

struct Code {
    std::uintptr_t base = 0;
    std::uintptr_t first = 0;
    std::uintptr_t end = 0;
};

#ifdef _WIN32
const Code& code() {
    static const Code value = [] {
        Code found;
        const auto self = reinterpret_cast<std::uintptr_t>(&code);
        MEMORY_BASIC_INFORMATION info{};
        if (VirtualQuery(reinterpret_cast<const void*>(self), &info, sizeof(info)) == 0) return found;
        found.base = reinterpret_cast<std::uintptr_t>(info.AllocationBase);
        const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(found.base);
        const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS*>(found.base + static_cast<std::uintptr_t>(dos->e_lfanew));
        const auto* section = IMAGE_FIRST_SECTION(nt);
        for (unsigned index = 0; index < nt->FileHeader.NumberOfSections; ++index) {
            const auto first = found.base + section[index].VirtualAddress;
            const auto last = first + section[index].Misc.VirtualSize;
            if (self >= first && self < last) {
                found.first = first;
                found.end = last;
            }
        }
        return found;
    }();
    return value;
}

bool followsCall(std::uintptr_t address) {
    const auto* bytes = reinterpret_cast<const unsigned char*>(address);
    if (bytes[-5] == 0xe8u) return true;
    for (const int back : {2, 3, 6, 7}) {
        if (bytes[-back] == 0xffu && (bytes[-back + 1] & 0x38u) == 0x10u) return true;
    }
    return false;
}
#endif

void walk(std::array<unsigned long long, Frames>& frames) {
#ifdef _WIN32
    const auto& image = code();
    if (image.first == 0) return;
    const auto* stack = reinterpret_cast<const std::uintptr_t*>(__builtin_frame_address(0));
    MEMORY_BASIC_INFORMATION info{};
    if (VirtualQuery(stack, &info, sizeof(info)) == 0) return;
    const auto* top = reinterpret_cast<const std::uintptr_t*>(reinterpret_cast<std::uintptr_t>(info.BaseAddress) + info.RegionSize);
    const auto* limit = std::min(top, stack + 1536);
    std::size_t count = 0;
    for (const auto* slot = stack; slot < limit && count < Frames; ++slot) {
        const auto value = *slot;
        if (value < image.first + 8u || value >= image.end || !followsCall(value)) continue;
        if (count != 0 && frames[count - 1] == value - image.base) continue;
        frames[count++] = value - image.base;
    }
#else
    static_cast<void>(GuestMemory::CaptureCallerOffsets(std::span<unsigned long long>(frames), 2));
#endif
}

void allocated(void* block, std::size_t bytes) {
    if (inside) return;
    countdown -= static_cast<std::int64_t>(bytes);
    if (countdown > 0) return;
    const auto step = interval();
    countdown = step;
    inside = true;
    std::array<unsigned long long, Frames> frames{};
    walk(frames);
    const auto weight = std::max<std::uint64_t>(bytes, static_cast<std::uint64_t>(step));
    {
        auto& all = state();
        std::lock_guard lock(all.mutex);
        const auto [found, added] = all.ids.try_emplace(frames, static_cast<std::uint32_t>(all.sites.size()));
        if (added) all.sites.push_back({frames, 0, 0});
        auto& site = all.sites[found->second];
        site.bytes += weight;
        site.blocks++;
        all.sampledBytes += weight;
        if (const auto [entry, fresh] = all.live.insert_or_assign(block, Live{weight, found->second}); fresh) filter[slotOf(block)].fetch_add(1, std::memory_order_relaxed);
    }
    inside = false;
}

void released(void* block) {
    if (filter[slotOf(block)].load(std::memory_order_relaxed) == 0u || inside) return;
    inside = true;
    {
        auto& all = state();
        std::lock_guard lock(all.mutex);
        if (const auto found = all.live.find(block); found != all.live.end()) {
            auto& site = all.sites[found->second.site];
            site.bytes -= found->second.weight;
            site.blocks--;
            all.live.erase(found);
            filter[slotOf(block)].fetch_sub(1, std::memory_order_relaxed);
        }
    }
    inside = false;
}

const bool started = [] {
#ifdef _WIN32
    if (path() != nullptr) HostAllocatorSetHooks(&allocated, &released);
#endif
    return true;
}();

}

std::string Report() {
    if (path() == nullptr || !started) return {};
    inside = true;
    std::vector<Site> sites;
    std::uint64_t total = 0;
    std::uint64_t sampled = 0;
    {
        auto& all = state();
        std::lock_guard lock(all.mutex);
        sites = all.sites;
        sampled = all.sampledBytes;
    }
    std::erase_if(sites, [](const Site& site) { return site.bytes == 0u; });
    std::sort(sites.begin(), sites.end(), [](const Site& left, const Site& right) { return left.bytes > right.bytes; });
    for (const auto& site : sites) total += site.bytes;
    if (auto* file = std::fopen(path(), "w")) {
        std::fprintf(file, "live %llu sampled %llu sites %zu\n", static_cast<unsigned long long>(total), static_cast<unsigned long long>(sampled), sites.size());
        for (std::size_t index = 0; index < sites.size() && index < SitesShown; ++index) {
            std::fprintf(file, "%llu %llu", static_cast<unsigned long long>(sites[index].bytes), static_cast<unsigned long long>(sites[index].blocks));
            for (const auto frame : sites[index].frames) std::fprintf(file, " %llx", frame);
            std::fputc(10, file);
        }
        std::fclose(file);
    }
    inside = false;
    return "[recode-heap-sample] " + std::to_string(total >> 20u) + " MiB live in sampled allocations of the driver's operator new, " + std::to_string(sites.size()) + " sites\n";
}

}
