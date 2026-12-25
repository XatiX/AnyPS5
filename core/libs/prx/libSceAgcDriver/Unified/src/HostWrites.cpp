#include "prx/libSceAgcDriver/Unified/include/HostWrites.hpp"
#include "prx/libSceAgcDriver/Unified/include/FastLock.hpp"
#include "prx/libSceAgcDriver/Unified/include/MemoryCore.hpp"
#include "prx/libSceAgcDriver/Execution/include/FrameRecorder.hpp"
#include "prx/libc/include/GuestArena.hpp"
#include <atomic>
#include <cstdio>
#include <memory>
#include <mutex>

namespace AgcDriver::Unified::HostWrites {

namespace {

constexpr std::size_t LibcCounts = static_cast<std::size_t>(GuestArena::HostWriteCount::Count);
constexpr std::size_t CoreCounts = static_cast<std::size_t>(MemoryCore::FastHostWrite::Count);
constexpr std::size_t InterpolantKinds = static_cast<std::size_t>(Interpolant::Count);

std::atomic<std::uint64_t> epoch{1};
std::atomic<std::uint64_t> running{0};
FastTlsScalar ownChangesTls;
std::array<std::atomic<std::uint64_t>, InterpolantKinds> interpolants{};

struct Census {
    SrwMutex mutex;
    std::array<std::uint64_t, LibcCounts> libc{};
    std::array<std::uint64_t, CoreCounts> core{};
    std::array<std::uint64_t, InterpolantKinds> interpolant{};
};

Census& census() {
    static auto& shared = *new Census();
    return shared;
}

struct Running {
    Running() = default;
    Running(const Running&) = delete;
    Running& operator=(const Running&) = delete;
    ~Running() {
        epoch.fetch_add(1, std::memory_order_seq_cst);
        running.fetch_sub(1, std::memory_order_seq_cst);
    }
};

}

void NotePreparationChange() {
    ++ownChangesTls.Get();
    epoch.fetch_add(1, std::memory_order_seq_cst);
}

std::function<void()> TrackPreparation(std::function<void()> task) {
    running.fetch_add(1, std::memory_order_seq_cst);
    NotePreparationChange();
    auto pending = std::make_shared<Running>();
    return [task = std::move(task), pending = std::move(pending)]() mutable {
        auto held = std::move(pending);
        task();
    };
}

std::uint64_t PreparationEpoch(std::uint64_t* own) {
    if (own != nullptr) *own = ownChangesTls.Get();
    const auto before = epoch.load(std::memory_order_seq_cst);
    if (running.load(std::memory_order_seq_cst) != 0 || FrameRecorder::Active() != nullptr) return 0;
    const auto after = epoch.load(std::memory_order_seq_cst);
    return before == after ? after : 0;
}

void NoteInterpolant(std::uint32_t outcome) {
    if (outcome < InterpolantKinds) interpolants[outcome].fetch_add(1, std::memory_order_relaxed);
}

std::array<std::uint64_t, static_cast<std::size_t>(Interpolant::Count)> InterpolantCounts() {
    std::array<std::uint64_t, InterpolantKinds> counts{};
    for (std::size_t index = 0; index < InterpolantKinds; ++index) counts[index] = interpolants[index].load(std::memory_order_relaxed);
    return counts;
}

std::string CensusLine() {
    std::array<std::uint64_t, LibcCounts> libc{};
    GuestArena::GuestArenaHostWriteCounts_nid_no_patch(libc.data(), libc.size());
    const auto core = MemoryCore::Get().FastHostWriteCounts();
    const auto interpolant = InterpolantCounts();
    if (!GuestArena::GuestArenaFastHostWrites_nid_no_patch() && interpolant[static_cast<std::size_t>(Interpolant::Hit)] + interpolant[static_cast<std::size_t>(Interpolant::Miss)] + interpolant[static_cast<std::size_t>(Interpolant::Uncached)] == 0) return {};
    auto& held = census();
    std::lock_guard lock(held.mutex);
    std::array<std::uint64_t, LibcCounts> host{};
    std::array<std::uint64_t, CoreCounts> fast{};
    std::array<std::uint64_t, InterpolantKinds> mapped{};
    for (std::size_t index = 0; index < LibcCounts; ++index) host[index] = libc[index] - held.libc[index];
    for (std::size_t index = 0; index < CoreCounts; ++index) fast[index] = core[index] - held.core[index];
    for (std::size_t index = 0; index < InterpolantKinds; ++index) mapped[index] = interpolant[index] - held.interpolant[index];
    held.libc = libc;
    held.core = core;
    held.interpolant = interpolant;
    const auto at = [&](GuestArena::HostWriteCount kind) { return static_cast<unsigned long long>(host[static_cast<std::size_t>(kind)]); };
    const auto coreAt = [&](MemoryCore::FastHostWrite kind) { return static_cast<unsigned long long>(fast[static_cast<std::size_t>(kind)]); };
    const auto mappedAt = [&](Interpolant kind) { return static_cast<unsigned long long>(mapped[static_cast<std::size_t>(kind)]); };
    const auto micro = [&](GuestArena::HostWriteCount nanoseconds, GuestArena::HostWriteCount samples) {
        const auto count = host[static_cast<std::size_t>(samples)];
        return count == 0 ? 0.0 : static_cast<double>(host[static_cast<std::size_t>(nanoseconds)]) / static_cast<double>(count) / 1000.0;
    };
    using Count = GuestArena::HostWriteCount;
    using Core = MemoryCore::FastHostWrite;
    char line[768];
    std::snprintf(line, sizeof(line),
                  "[recode-host-writes] calls %llu: own stack %llu, plain %llu, slow %llu (core declined %llu, mappings declined %llu, stack list full %llu); core fast: ready %llu, opened %llu, gpu-owned %llu, shared %llu, locked %llu, raced %llu; finished after a consume %llu in total; begin %.3f us, end %.3f us a call; interpolant mappings: hits %llu, misses %llu, uncached %llu, stored %llu\n",
                  at(Count::Calls), at(Count::Stack), at(Count::Plain), at(Count::Slow), at(Count::SlowCore), at(Count::SlowMappings), at(Count::SlowStackDepth), coreAt(Core::Ready), coreAt(Core::Opened), coreAt(Core::GpuOwned), coreAt(Core::Shared), coreAt(Core::Locked), coreAt(Core::Raced), static_cast<unsigned long long>(MemoryCore::Get().HostWritesReopened()), micro(Count::BeginNanoseconds, Count::SampledBegins), micro(Count::EndNanoseconds, Count::SampledEnds), mappedAt(Interpolant::Hit), mappedAt(Interpolant::Miss), mappedAt(Interpolant::Uncached), mappedAt(Interpolant::Stored));
    return line;
}

}
