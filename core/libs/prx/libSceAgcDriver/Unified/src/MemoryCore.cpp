#include "prx/libSceAgcDriver/Unified/include/DrawReadCosts.hpp"
#include "prx/libSceAgcDriver/Unified/include/MemoryCore.hpp"
#include "prx/libSceAgcDriver/Unified/include/Downgrades.hpp"
#include "prx/libSceAgcDriver/Unified/include/Events.hpp"
#include "prx/libSceAgcDriver/Unified/include/FaultSites.hpp"
#include "prx/libSceAgcDriver/Unified/include/PageHash.hpp"
#include "prx/libSceAgcDriver/Unified/include/ReadbackAhead.hpp"
#include "prx/libSceAgcDriver/Unified/include/StreamMemory.hpp"
#include "prx/libSceAgcDriver/Unified/include/TickClock.hpp"
#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#endif
#ifdef __linux__
#include <sys/uio.h>
#include <unistd.h>
#endif
#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <shared_mutex>
#include <span>
#include <string_view>
#include <type_traits>
#include <unordered_map>
#include <vector>
#include "prx/libc/include/FailureReport.hpp"
#include "prx/libc/include/GuestAllocations.hpp"
#include "prx/libc/include/GuestArena.hpp"

namespace AgcDriver::Unified {

static std::atomic<std::uint32_t> drawReadScopeCount{0};
static FastTlsScalar drawReadCostsTls;
static FastTlsScalar drawTableCostsTls;

static DrawReadCosts* currentDrawReadCosts() noexcept {
    if (drawReadScopeCount.load(std::memory_order_relaxed) == 0u) return nullptr;
    return reinterpret_cast<DrawReadCosts*>(static_cast<std::uintptr_t>(drawReadCostsTls.Get()));
}

static DrawReadCosts* currentDrawTableCosts() noexcept {
    if (drawReadScopeCount.load(std::memory_order_relaxed) == 0u) return nullptr;
    return reinterpret_cast<DrawReadCosts*>(static_cast<std::uintptr_t>(drawTableCostsTls.Get()));
}

struct DrawTableScope {
    DrawReadCosts* previous = reinterpret_cast<DrawReadCosts*>(static_cast<std::uintptr_t>(std::exchange(drawTableCostsTls.Get(), drawReadCostsTls.Get())));
    ~DrawTableScope() { drawTableCostsTls.Get() = static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(previous)); }
};

static std::uint64_t readCostNow() {
    return static_cast<std::uint64_t>(TickClock::now().time_since_epoch().count());
}

DrawReadScope::DrawReadScope(DrawReadCosts& costs) : previous(nullptr) {
    drawReadScopeCount.fetch_add(1u, std::memory_order_relaxed);
    previous = reinterpret_cast<DrawReadCosts*>(static_cast<std::uintptr_t>(std::exchange(drawReadCostsTls.Get(), static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(&costs)))));
}

DrawReadScope::~DrawReadScope() {
    drawReadCostsTls.Get() = static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(previous));
    drawReadScopeCount.fetch_sub(1u, std::memory_order_relaxed);
}

namespace {

std::atomic<std::uint32_t> landingCount{0};
thread_local volatile bool landing = false;
#ifdef _WIN32
std::atomic<DWORD> probeTlsSlot{TLS_OUT_OF_INDEXES};

DWORD ensureProbeTlsSlot() noexcept {
    const DWORD existing = probeTlsSlot.load(std::memory_order_acquire);
    if (existing != TLS_OUT_OF_INDEXES) return existing;
    const DWORD allocated = TlsAlloc();
    if (allocated == TLS_OUT_OF_INDEXES) return TLS_OUT_OF_INDEXES;
    DWORD expected = TLS_OUT_OF_INDEXES;
    if (probeTlsSlot.compare_exchange_strong(expected, allocated, std::memory_order_acq_rel, std::memory_order_acquire)) return allocated;
    TlsFree(allocated);
    return expected;
}

std::uint32_t probeReadDepth() noexcept {
    const DWORD slot = probeTlsSlot.load(std::memory_order_acquire);
    if (slot == TLS_OUT_OF_INDEXES) return 0u;
    const DWORD lastError = GetLastError();
    const auto depth = static_cast<std::uint32_t>(reinterpret_cast<std::uintptr_t>(TlsGetValue(slot)));
    SetLastError(lastError);
    return depth;
}

void setProbeReadDepth(std::uint32_t depth) noexcept {
    const DWORD slot = ensureProbeTlsSlot();
    if (slot == TLS_OUT_OF_INDEXES) return;
    const DWORD lastError = GetLastError();
    TlsSetValue(slot, reinterpret_cast<LPVOID>(static_cast<std::uintptr_t>(depth)));
    SetLastError(lastError);
}
#else
thread_local std::uint32_t probingGuestRead = 0;

std::uint32_t probeReadDepth() noexcept {
    return probingGuestRead;
}
#endif

struct ProbeReadGuard {
    ProbeReadGuard() noexcept {
        std::atomic_signal_fence(std::memory_order_seq_cst);
#ifdef _WIN32
        previous = probeReadDepth();
        setProbeReadDepth(previous + 1u);
#else
        ++probingGuestRead;
#endif
        std::atomic_signal_fence(std::memory_order_seq_cst);
    }
    ~ProbeReadGuard() {
        std::atomic_signal_fence(std::memory_order_seq_cst);
#ifdef _WIN32
        setProbeReadDepth(previous);
#else
        --probingGuestRead;
#endif
        std::atomic_signal_fence(std::memory_order_seq_cst);
    }
    ProbeReadGuard(const ProbeReadGuard&) = delete;
    ProbeReadGuard& operator=(const ProbeReadGuard&) = delete;
#ifdef _WIN32
    std::uint32_t previous = 0;
#endif
};

std::atomic<std::uint64_t> faultCalls{0};
std::atomic<std::uint64_t> faultNanoseconds{0};
std::atomic<std::uint64_t> faultLockNanoseconds{0};
std::atomic<std::uint64_t> faultTableNanoseconds{0};
std::atomic<std::uint64_t> faultProtectNanoseconds{0};

std::atomic<std::uint64_t> lockFreeWrites{0};

std::array<std::atomic<std::uint64_t>, 8> consumeStageNanoseconds{};
std::atomic<std::uint64_t> consumeHashes{0};
std::atomic<std::uint64_t> unlockedHashNanoseconds{0};

struct DirtyRegionTally {
    std::uint64_t perOperation = 0;
    std::uint64_t operationCalls = 0;
    std::uint64_t global = 0;
};

bool tallysDirtyRegions() {
    static const bool tallies = std::getenv("APS5_RECODE_TRACE_LANE_WAITS") != nullptr;
    return tallies;
}

std::mutex dirtyRegionMutex;
std::unordered_map<std::uint64_t, DirtyRegionTally> dirtyRegions;

void tallyDirtyRegions(std::span<const DirtyRange> ranges, bool perOperation) {
    if (!tallysDirtyRegions() || ranges.empty()) return;
    constexpr std::uint64_t RegionShift = 21u;
    std::lock_guard lock(dirtyRegionMutex);
    std::uint64_t lastRegion = ~std::uint64_t{0};
    for (const auto& range : ranges) {
        for (auto page = range.address / PageBytes; page < (range.address + range.size + PageBytes - 1u) / PageBytes; ++page) {
            const auto region = (page * PageBytes) >> RegionShift;
            auto& tally = dirtyRegions[region];
            if (perOperation) {
                tally.perOperation++;
                if (region != lastRegion) tally.operationCalls++;
            } else {
                tally.global++;
            }
            lastRegion = region;
        }
    }
}

std::string dirtyRegionReport() {
    std::vector<std::pair<std::uint64_t, DirtyRegionTally>> top;
    {
        std::lock_guard lock(dirtyRegionMutex);
        top.assign(dirtyRegions.begin(), dirtyRegions.end());
        dirtyRegions.clear();
    }
    std::ranges::sort(top, [](const auto& a, const auto& b) { return a.second.perOperation + a.second.global > b.second.perOperation + b.second.global; });
    std::uint64_t perOperation = 0;
    std::uint64_t global = 0;
    for (const auto& [region, tally] : top) {
        perOperation += tally.perOperation;
        global += tally.global;
    }
    std::string line = "; dirty pages consumed by operations " + std::to_string(perOperation) + ", globally " + std::to_string(global) + " in " + std::to_string(top.size()) + " 2 MiB regions, top:";
    for (std::size_t index = 0; index < top.size() && index < 12u; ++index) {
        const auto address = top[index].first << 21u;
        char part[200];
        const auto found = GuestAllocations::GuestAllocationsLookup_nid_postfix(static_cast<std::uintptr_t>(address), false);
        std::snprintf(part, sizeof(part), " [0x%llx ops %llu pages in %llu calls, global %llu; allocation 0x%llx+0x%llx]", static_cast<unsigned long long>(address), static_cast<unsigned long long>(top[index].second.perOperation), static_cast<unsigned long long>(top[index].second.operationCalls), static_cast<unsigned long long>(top[index].second.global), static_cast<unsigned long long>(found ? found->address : 0u), static_cast<unsigned long long>(found ? found->bytes : 0u));
        line += part;
    }
    return line;
}

bool timesConsumeStages() {
    static const bool timed = std::getenv("APS5_RECODE_TRACE_LANE_WAITS") != nullptr;
    return timed;
}

std::uint64_t consumeClock() {
    if (!timesConsumeStages()) return 0u;
    return static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count());
}

bool probesBeforeGuardedHash() {
#ifdef _WIN32
    static const bool probe = std::getenv("APS5_RECODE_PROBE_BEFORE_HASH") != nullptr;
    return probe;
#else
    return true;
#endif
}

struct DeclinedFault {
    std::atomic<std::uint64_t> address{0};
    std::atomic<const char*> reason{nullptr};
    std::atomic<std::uint32_t> state{0};
    std::atomic<bool> write{false};
};

std::array<DeclinedFault, 8> declinedFaults;
std::atomic<std::uint64_t> declinedCount{0};

bool declined(std::uint64_t address, bool write, PageState state, const char* reason) {
    auto& entry = declinedFaults[declinedCount.fetch_add(1, std::memory_order_relaxed) % declinedFaults.size()];
    entry.address.store(address, std::memory_order_relaxed);
    entry.state.store(static_cast<std::uint32_t>(state), std::memory_order_relaxed);
    entry.write.store(write, std::memory_order_relaxed);
    entry.reason.store(reason, std::memory_order_release);
    return false;
}

void reportDeclinedFaults() noexcept {
    const auto count = declinedCount.load(std::memory_order_relaxed);
    std::fprintf(stderr, "[recode-memory] faults the memory core declined: %llu; the last ones, in no order:\n", static_cast<unsigned long long>(count));
    for (const auto& entry : declinedFaults) {
        const char* reason = entry.reason.load(std::memory_order_acquire);
        if (reason == nullptr) continue;
        std::fprintf(stderr, "[recode-memory]   %s of 0x%llx, page state %u: %s\n", entry.write.load(std::memory_order_relaxed) ? "write" : "read", static_cast<unsigned long long>(entry.address.load(std::memory_order_relaxed)), entry.state.load(std::memory_order_relaxed), reason);
    }
}

bool lockFreeFaults() {
    static const bool on = [] {
        const char* value = std::getenv("APS5_RECODE_LOCKED_FAULTS");
        return value == nullptr || std::string_view(value) == "0";
    }();
    return on;
}

bool growsFaults() {
    static const bool on = [] {
        const char* value = std::getenv("APS5_RECODE_GROW_FAULTS");
        return value == nullptr || *value == '\0' || std::string_view(value) != "0";
    }();
    return on;
}

bool writeWatchEnabled() {
    static const bool on = [] {
#ifdef _WIN32
        const char* value = std::getenv("APS5_RECODE_WRITE_WATCH");
        return (value == nullptr || *value == '\0' || std::string_view(value) != "0") && GuestArena::GuestArenaWriteWatched_nid_postfix();
#else
        return false;
#endif
    }();
    return on;
}

std::uint64_t since(std::chrono::steady_clock::time_point start) {
    return static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - start).count());
}

bool handleGuestFault(std::uintptr_t address, bool write) {
    if (probeReadDepth() != 0u) return false;
    if (landingCount.load(std::memory_order_relaxed) != 0u && landing) return declined(address, write, PageState::Untracked, "inside the core's own landing copy (state not read)");
    if (CoreMutex::HeldByThisThread()) return declined(address, write, PageState::Untracked, "while this thread already holds the memory core's lock");
    const auto start = std::chrono::steady_clock::now();
    const bool handled = MemoryCore::Get().HandleFault(address, write);
    if (FaultSites::Enabled() && handled && write) FaultSites::Note();
    faultCalls.fetch_add(1, std::memory_order_relaxed);
    faultNanoseconds.fetch_add(static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - start).count()), std::memory_order_relaxed);
    return handled;
}

bool prepareGuestHostWrite(std::uintptr_t address, std::size_t bytes) {
    MemoryCore::Get().NoteHostWriteBegin(address, bytes);
    return MemoryCore::Get().PrepareHostWrite(address, bytes);
}

#ifdef __linux__
void notifyGuestHostWrite(std::uintptr_t address, std::size_t bytes) {
    static_cast<void>(prepareGuestHostWrite(address, bytes));
}
#endif

[[maybe_unused]] bool tryPrepareGuestHostWrite(std::uintptr_t address, std::size_t bytes) {
    MemoryCore::Get().NoteHostWriteBegin(address, bytes);
    return MemoryCore::Get().TryPrepareHostWrite(address, bytes);
}

[[maybe_unused]] void finishGuestHostWrite(std::uintptr_t address, std::size_t bytes) {
    MemoryCore::Get().FinishHostWrite(address, bytes);
}

struct OpenHostWrites {
    static constexpr std::size_t Entries = 32;
    static constexpr std::uint64_t Overlapped = ~std::uint64_t{0};
    struct Entry {
        std::uint64_t address = 0;
        std::uint64_t size = 0;
        std::uint64_t cleanings = 0;
    };
    std::array<Entry, Entries> entries{};
    std::size_t next = 0;
};

OpenHostWrites& openHostWrites() {
    static FastTls<OpenHostWrites> tls;
    return tls.Get();
}

}

MemoryCore& MemoryCore::Get() {
    static MemoryCore& core = *new MemoryCore();
    return core;
}

bool MemoryCore::Install() {
    pages.SetHasher(&MemoryCore::readableHash);
    pages.SetWindowed(std::getenv("APS5_RECODE_NO_BUSY_WINDOW") == nullptr);
    pages.SetStreamMemory(StreamMemory::Classifying(), StreamMemory::Enabled());
    pages.SetStreamFinalRefusal(StreamMemory::FinalRefusalEnabled());
    pages.SetStreamIdleDemote(StreamMemory::IdleDemoteEnabled());
    FaultSites::Install();
    LibcRegisterFailureReport_nid_no_patch(reportDeclinedFaults);
#ifdef _WIN32
    static_cast<void>(ensureProbeTlsSlot());
    if (!GuestArena::GuestArenaSetGpuFaultHandler_nid_no_patch(handleGuestFault)) return false;
    GuestArena::GuestArenaSetGpuHostWriteGate_nid_no_patch(prepareGuestHostWrite);
    GuestArena::GuestArenaSetGpuHostWriteFastHook_nid_no_patch(tryPrepareGuestHostWrite);
    GuestArena::GuestArenaSetGpuHostWriteDoneHook_nid_no_patch(finishGuestHostWrite);
    if (std::getenv("APS5_RECODE_NO_PROTECT_OWNER") == nullptr) protector.Track(GuestArena::GuestArenaTrackProtect_nid_no_patch);
    return true;
#else
    if (!GuestArena::GuestArenaSetGpuFaultHandler_nid_no_patch(handleGuestFault)) return false;
    GuestArena::GuestArenaSetGpuHostWriteGate_nid_no_patch(prepareGuestHostWrite);
#ifdef __linux__
    GuestArena::GuestArenaSetGpuHostWriteHook_nid_no_patch(notifyGuestHostWrite);
    if (std::getenv("APS5_RECODE_NO_PROTECT_OWNER") == nullptr) {
        protector.Track(GuestArena::GuestArenaTrackProtect_nid_no_patch);
        protector.KeepStacksDirty(pages, GuestArena::GuestArenaStackIn_nid_postfix, [this] {
            BumpConsumeEpoch();
            writeFaultEpoch.fetch_add(1, std::memory_order_release);
        });
        if (GuestArena::GuestArenaFastHostWrites_nid_no_patch()) GuestArena::GuestArenaSetGpuHostWriteFastHook_nid_no_patch(tryPrepareGuestHostWrite);
    }
#endif
    return true;
#endif
}

void MemoryCore::AdvanceFrame() {
    const auto frame = watchFrame.fetch_add(1, std::memory_order_relaxed) + 1u;
    readableGen.fetch_add(1, std::memory_order_release);
    BumpConsumeEpoch();
    pages.AdvanceFrame();
    if ((frame & 7u) == 0u && pages.AnyWatched()) {
        MemoryCoreHold lock(mutex);
        const auto demoted = pages.DemoteIdleWatched(frame, 3600u);
        if (!demoted.empty()) {
            protector.Apply(demoted);
            std::vector<DirtyRange> runs;
            runs.reserve(demoted.size());
            for (const auto& change : demoted) runs.push_back({change.address, change.size});
            std::vector<DirtyRange> watchedRanges;
            std::vector<ProtectionChange> fallbackRearm;
            pollWatchedRuns(runs, watchedRanges, fallbackRearm);
            if (!watchedRanges.empty()) {
                std::vector<ProtectionChange> dirtyChanges;
                for (const auto& range : watchedRanges) {
                    const auto stop = range.address + range.size;
                    for (auto page = range.address & ~(PageBytes - 1u); page < stop; page += PageBytes) {
                        static_cast<void>(pages.HandleWrite(page, dirtyChanges));
                    }
                }
                if (!dirtyChanges.empty()) protector.Apply(dirtyChanges);
            }
        }
    }
    if (!pages.AnyStreamOrCandidate()) return;
    {
        MemoryCoreHold lock(mutex);
        protector.Apply(pages.PromoteStream());
    }
    if (pages.StreamDemotedPending()) StreamMemory::ConsumeDemoted();
}

void MemoryCore::Uninstall() {
    GuestArena::GuestArenaSetGpuHostWriteDoneHook_nid_no_patch(nullptr);
    GuestArena::GuestArenaSetGpuHostWriteFastHook_nid_no_patch(nullptr);
    GuestArena::GuestArenaSetGpuHostWriteGate_nid_no_patch(nullptr);
    GuestArena::GuestArenaSetGpuHostWriteHook_nid_no_patch(nullptr);
    GuestArena::GuestArenaSetGpuFaultHandler_nid_no_patch(nullptr);
#if defined(_WIN32) || defined(__linux__)
    protector.Track(nullptr);
#endif
}

void MemoryCore::Register(std::uint64_t address, std::uint64_t size) {
    MemoryCoreHold lock(mutex);
    const CleaningScope cleaning(*this);
    auto changes = pages.Register(address, size);
    tryPromoteToWatch(changes);
    protector.Apply(changes);
    consumeEpoch.fetch_add(1, std::memory_order_release);
    writeFaultEpoch.fetch_add(1, std::memory_order_release);
}

bool MemoryCore::checksResidentFirst() {
    static const bool checks = std::getenv("APS5_RECODE_LOCKED_RESIDENT") == nullptr;
    return checks;
}

void MemoryCore::Reserve(std::uint64_t address, std::uint64_t size) {
    if (checksResidentFirst() && !pages.NeedsReserve(address, size)) return;
    readableGen.fetch_add(1, std::memory_order_release);
    pages.Reserve(address, size);
}

void MemoryCore::MakeResident(std::uint64_t address, std::uint64_t size) {
    if (checksResidentFirst() && !pages.HasReserved(address, size)) return;
    MemoryCoreHold lock(mutex);
    auto changes = pages.MakeResident(address, size);
    tryPromoteToWatch(changes);
    protector.Apply(changes);
    consumeEpoch.fetch_add(1, std::memory_order_release);
    writeFaultEpoch.fetch_add(1, std::memory_order_release);
}

void MemoryCore::Unregister(std::uint64_t address, std::uint64_t size) {
    MemoryCoreHold lock(mutex);
    readableGen.fetch_add(1, std::memory_order_release);
    protector.Apply(pages.Unregister(address, size));
    if (size != 0u) {
        const auto startPage = address & ~(PageBytes - 1u);
        const auto endPage = (address + size + PageBytes - 1u) & ~(PageBytes - 1u);
        const auto eraseIn = [&](auto& map) {
            if (map.empty()) return;
            const auto pageCount = endPage > startPage ? (endPage - startPage) / PageBytes : 0u;
            if (pageCount <= map.size()) {
                for (auto page = startPage; page < endPage; page += PageBytes) map.erase(page);
            } else {
                std::erase_if(map, [&](const auto& entry) { return entry.first >= startPage && entry.first < endPage; });
            }
        };
        eraseIn(landedPages);
        eraseIn(preImages);
        activePreImages.store(preImages.size(), std::memory_order_release);
        eraseIn(sharedPreImages);
        eraseIn(landedInShared);
    }
    ForgetBusy(address, size);
}

#if !defined(_WIN32) && defined(__x86_64__) && (defined(__GNUC__) || defined(__clang__))
__attribute__((target("sse4.2")))
static std::uint64_t pageHashCrc32(const std::byte* data) {
    std::uint64_t h0 = 0x9e3779b97f4a7c15ull;
    std::uint64_t h1 = 0xc2b2ae3d27d4eb4full;
    std::uint64_t h2 = 0x165667b19e3779f9ull;
    std::uint64_t h3 = 0x27d4eb2f165667c5ull;
    for (std::size_t i = 0; i < PageBytes / sizeof(std::uint64_t); i += 4) {
        std::array<std::uint64_t, 4> words;
        std::memcpy(words.data(), data + i * sizeof(std::uint64_t), sizeof(words));
        h0 = __builtin_ia32_crc32di(h0, words[0]);
        h1 = __builtin_ia32_crc32di(h1, words[1]);
        h2 = __builtin_ia32_crc32di(h2, words[2]);
        h3 = __builtin_ia32_crc32di(h3, words[3]);
    }
    return PageHash::Fold({h0, h1, h2, h3});
}
#endif

bool MemoryCore::hashBytes(const std::byte* data, std::uint64_t& hash, bool guarded) {
#ifdef _WIN32
    std::array<std::uint64_t, 4> lanes{0x9e3779b97f4a7c15ull, 0xc2b2ae3d27d4eb4full, 0x165667b19e3779f9ull, 0x27d4eb2f165667c5ull};
    const bool ok = guarded
        ? GuestArena::GuestArenaPageHashGuarded_nid_no_patch(reinterpret_cast<std::uintptr_t>(data), lanes.data(), PageBytes)
        : [&] {
              const ProbeReadGuard guard;
              return GuestArena::GuestArenaPageHashGuarded_nid_no_patch(reinterpret_cast<std::uintptr_t>(data), lanes.data(), PageBytes);
          }();
    if (!ok) return false;
    hash = PageHash::Fold(lanes);
    return true;
#else
    static_cast<void>(guarded);
#if defined(__x86_64__) && (defined(__GNUC__) || defined(__clang__))
    static const bool hasCrc32 = __builtin_cpu_supports("sse4.2");
    if (hasCrc32) {
        hash = pageHashCrc32(data);
        return true;
    }
#endif
    std::array<std::uint64_t, 4> lanes{0x9e3779b97f4a7c15ull, 0xc2b2ae3d27d4eb4full, 0x165667b19e3779f9ull, 0x27d4eb2f165667c5ull};
    for (std::size_t i = 0; i < PageBytes / sizeof(std::uint64_t); i += lanes.size()) {
        std::array<std::uint64_t, 4> words;
        std::memcpy(words.data(), data + i * sizeof(std::uint64_t), sizeof(words));
        for (std::size_t lane = 0; lane < lanes.size(); ++lane) lanes[lane] = (lanes[lane] ^ words[lane]) * 0x100000001b3ull + (lanes[lane] >> 29u);
    }
    hash = PageHash::Fold(lanes);
    return true;
#endif
}

#ifdef __linux__
bool MemoryCore::readVertexHash(VertexPageHashes& cache, std::uint64_t page, std::uint64_t& hash) {
    auto& entry = cache.entries[page % VertexPageHashes::Slots];
    VertexPageHashes::Words current;
    const iovec local{current.data(), PageBytes};
    const iovec remote{reinterpret_cast<void*>(page * PageBytes), PageBytes};
    if (::process_vm_readv(::getpid(), &local, 1, &remote, 1, 0) != static_cast<ssize_t>(PageBytes)) {
        entry.page = 0;
        return false;
    }
    if (entry.page == page && entry.generation == cache.generation && current == entry.words) {
        ++cache.reused;
        hash = entry.hash;
        return true;
    }
    ++cache.hashed;
    if (!hashBytes(reinterpret_cast<const std::byte*>(current.data()), hash)) return false;
    entry.words = current;
    entry.hash = hash;
    entry.generation = cache.generation;
    entry.page = page;
    return true;
}
#endif

bool MemoryCore::tryPageHash(std::uint64_t page, std::uint64_t& hash, Protector::ProbeWalk* walk, bool guarded) {
    if (page == 0u) return false;
    auto* costs = currentDrawTableCosts();
#ifndef _WIN32
    const auto probeStart = costs ? readCostNow() : 0;
    if (costs && walk && !walk->pid) ++costs->probeWalks;
    const bool readable = Protector::probe(page * PageBytes, walk, costs ? &costs->pidCalls : nullptr);
    if (costs) {
        costs->probeNs += readCostNow() - probeStart;
        ++costs->probeCalls;
    }
    if (!readable) return false;
#else
    static_cast<void>(walk);
#endif
    const auto digestStart = costs ? readCostNow() : 0;
    const bool ok = hashBytes(reinterpret_cast<const std::byte*>(page * PageBytes), hash, guarded);
    if (costs) {
        costs->digestNs += readCostNow() - digestStart;
        ++costs->digestCalls;
        if (ok) costs->hashDigest = costs->hashDigest * 31u + hash;
    }
    return ok;
}

bool MemoryCore::TryCopyGuest(std::uint64_t address, void* destination, std::size_t bytes) {
    return tryCopyGuest(address, destination, bytes);
}

bool MemoryCore::tryCopyGuest(std::uint64_t address, void* destination, std::size_t bytes) {
    if (bytes == 0u) return true;
    if (address == 0u || destination == nullptr) return false;
#ifdef _WIN32
    const ProbeReadGuard guard;
    return GuestArena::GuestArenaCopyGuarded_nid_no_patch(static_cast<std::uintptr_t>(address), destination, bytes);
#else
    if (!Protector::Readable(address) || !Protector::Readable(address + bytes - 1u)) return false;
    std::memcpy(destination, reinterpret_cast<const void*>(static_cast<std::uintptr_t>(address)), bytes);
    return true;
#endif
}

bool MemoryCore::pageReadableCached(std::uint64_t address, std::uint64_t& okBegin, std::uint64_t& okEnd) {
    okBegin = 0;
    okEnd = 0;
    const auto page = address / PageBytes;
    const auto gen = readableGen.load(std::memory_order_acquire);
    const auto allocGen = GuestAllocations::GuestAllocationsGeneration_nid_postfix();
    const auto mapGen = GuestAllocations::GuestAllocationsMapGeneration_nid_postfix();
    auto& entry = readablePageFast[(page * 0x9e3779b97f4a7c15ull) >> FastCacheShift];
    if (page != 0u && entry.page == page && entry.gen == gen && entry.allocGen == allocGen && entry.mapGen == mapGen) {
        const auto state = pages.StateOf(page * PageBytes);
        if (state == PageState::CpuClean || state == PageState::CpuDirty) return true;
    }
    if (!Protector::Readable(address)) return false;
    const auto state = pages.StateOf(page * PageBytes);
    if (page != 0u && (state == PageState::CpuClean || state == PageState::CpuDirty) && GuestAllocations::GuestAllocationsMapGeneration_nid_postfix() == mapGen) {
        entry = {page, gen, allocGen, mapGen};
    }
    return true;
}

bool MemoryCore::readableHash(std::uint64_t page, std::uint64_t& hash) {
    auto& core = MemoryCore::Get();
    std::uint64_t okBegin = 0;
    std::uint64_t okEnd = 0;
    auto* costs = currentDrawTableCosts();
    const auto start = costs ? readCostNow() : 0;
    const bool skipProbe = !probesBeforeGuardedHash();
    const bool readable = skipProbe ? (core.pages.StateOf(page * PageBytes) != PageState::GpuOwned) : core.pageReadableCached(page * PageBytes, okBegin, okEnd);
    const bool ok = readable && tryPageHash(page, hash);
    if (!skipProbe && readable && !ok) core.readablePageFast[(page * 0x9e3779b97f4a7c15ull) >> FastCacheShift].page = 0u;
    if (costs) {
        costs->openNs += readCostNow() - start;
        if (ok) {
            ++costs->openHashes;
            costs->hashed(page);
        } else {
            ++costs->openFailed;
        }
    }
    return ok;
}

bool MemoryCore::rehash(std::uint64_t page, bool proven) {
    std::uint64_t okBegin = 0;
    std::uint64_t okEnd = 0;
    return rehash(page, proven, okBegin, okEnd);
}

bool MemoryCore::rehash(std::uint64_t page, bool proven, std::uint64_t& okBegin, std::uint64_t& okEnd, int readableHint, VertexPageHashes* vertex, Protector::ProbeWalk* walk, bool* unreadable, bool* skipped, bool guarded, std::shared_lock<SrwMutex>* busySharedLock) {
    static_cast<void>(skipped);
    const auto slot = (page * 0x9e3779b97f4a7c15ull) >> FastCacheShift;
    const auto address = page * PageBytes;
    const bool isReadable = readableHint >= 0 ? (readableHint != 0) : pageReadableCached(address, okBegin, okEnd);
    std::uint64_t hash = 0;
#ifdef __linux__
    if (vertex && vertex->entries && page != 0u) {
        if (isReadable && readVertexHash(*vertex, page, hash)) return rehashKnown(page, proven, hash, busySharedLock);
        vertex->entries[page % VertexPageHashes::Slots].page = 0;
    }
#endif
    if (!isReadable || !tryPageHash(page, hash, walk, guarded)) {
        if (auto* costs = currentDrawTableCosts()) ++costs->unreadable;
        if (vertex) ++vertex->failed;
        if (isReadable) readablePageFast[slot].page = 0u;
        unreadableHashes.fetch_add(1, std::memory_order_relaxed);
        if (unreadable != nullptr) *unreadable = true;
        return proven;
    }
    if (vertex) ++vertex->hashed;
    return rehashKnown(page, proven, hash, busySharedLock);
}

void MemoryCore::SetStagedHashes(bool enabled) {
    {
        std::lock_guard lock(busyMutex);
        busyHashes.clear();
        busyHashFast.fill({});
        stagedHashes = enabled;
        for (auto& word : busyFilter) word.store(0u, std::memory_order_relaxed);
        busyHashCount.store(0u, std::memory_order_release);
        stagedHashesActive.store(enabled, std::memory_order_release);
        busyHashGen.fetch_add(1u, std::memory_order_release);
    }
    pages.ClearAllBusyChecked();
    BumpConsumeEpoch();
}

void MemoryCore::ForgetBusy(std::uint64_t address, std::uint64_t size) {
    if (!size) return;
    const auto first = address / PageBytes;
    const auto last = (address + std::min(size - 1, UINT64_MAX - address)) / PageBytes;
    if (pages.HasBusyCheckedIn(address, size)) pages.ClearBusyChecked(address, size);
    bool erased = false;
    {
        std::lock_guard lock(busyMutex);
        const auto before = busyHashes.size();
        if (last - first > FastCacheSlots + busyHashes.size()) {
            std::erase_if(busyHashes, [&](const auto& entry) { return entry.first >= first && entry.first <= last; });
            for (auto& fast : busyHashFast) {
                if (fast.page >= first && fast.page <= last) fast = {};
            }
        } else {
            for (auto page = first; page <= last; ++page) {
                auto& fast = busyHashFast[(page * 0x9e3779b97f4a7c15ull) >> FastCacheShift];
                if (fast.page == page) fast = {};
                busyHashes.erase(page);
            }
        }
        erased = busyHashes.size() != before;
        busyHashCount.store(busyHashes.size(), std::memory_order_release);
        if (erased) busyHashGen.fetch_add(1u, std::memory_order_release);
    }
    if (erased) {
        pages.ClearBusyChecked(address, size);
        BumpStateEpoch();
    }
}

void MemoryCore::StageBusy(std::uint64_t address, std::span<const std::byte> bytes) {
    if (bytes.empty() || !stagedHashesActive.load(std::memory_order_acquire) || busyHashCount.load(std::memory_order_acquire) == 0u) return;
    const auto firstPage = address / PageBytes;
    const auto lastPage = (address + std::min<std::uint64_t>(bytes.size() - 1u, UINT64_MAX - address)) / PageBytes;
    if (lastPage - firstPage < 256u) {
        bool anyBusy = false;
        for (auto page = firstPage; page <= lastPage; ++page) {
            const auto bit = page % (BusyFilterWords * 64u);
            if ((busyFilter[bit / 64u].load(std::memory_order_acquire) & (std::uint64_t{1} << (bit % 64u))) != 0u) {
                anyBusy = true;
                break;
            }
        }
        if (!anyBusy) return;
    }
    const auto startAddress = address;
    const auto totalSize = bytes.size();
    bool cleared = false;
    {
        std::lock_guard lock(busyMutex);
        if (!stagedHashes || busyHashes.empty()) return;
        while (!bytes.empty()) {
            const auto page = address / PageBytes;
            const auto count = std::min<std::size_t>(PageBytes - address % PageBytes, bytes.size());
            if (auto entry = busyHashes.find(page); entry != busyHashes.end()) {
                auto& fast = busyHashFast[(page * 0x9e3779b97f4a7c15ull) >> FastCacheShift];
                std::uint64_t hash = 0;
                if (count == PageBytes && hashBytes(bytes.data(), hash)) {
                    entry->second = hash;
                    fast = {page, hash};
                    busyHashGen.fetch_add(1u, std::memory_order_release);
                } else {
                    entry->second.reset();
                    if (fast.page == page) fast = {};
                    busyHashGen.fetch_add(1u, std::memory_order_release);
                    cleared = true;
                }
            }
            address += count;
            bytes = bytes.subspan(count);
        }
    }
    if (cleared) {
        pages.ClearBusyChecked(startAddress, totalSize);
        BumpStateEpoch();
    }
}

bool MemoryCore::rehashKnown(std::uint64_t page, bool proven, std::uint64_t hash, std::shared_lock<SrwMutex>* busySharedLock) {
    const auto fastSlot = (page * 0x9e3779b97f4a7c15ull) >> FastCacheShift;
    const bool hadShared = busySharedLock != nullptr && busySharedLock->owns_lock();
    if (!proven && page != 0u) {
        if (hadShared) {
            const auto& fast = busyHashFast[fastSlot];
            if (fast.page == page && fast.hash == hash) {
                return false;
            }
        } else {
            std::shared_lock lock(busyMutex);
            const auto& fast = busyHashFast[fastSlot];
            if (fast.page == page && fast.hash == hash) {
                return false;
            }
        }
    }
    struct ReacquireShared {
        std::shared_lock<SrwMutex>* lock;
        ~ReacquireShared() {
            if (lock != nullptr) lock->lock();
        }
    };
    if (hadShared) busySharedLock->unlock();
    const ReacquireShared reacquire{hadShared ? busySharedLock : nullptr};
    std::lock_guard lock(busyMutex);
    auto& fast = busyHashFast[fastSlot];
    if (!proven && page != 0u && fast.page == page && fast.hash == hash) {
        return false;
    }
    auto [entry, inserted] = busyHashes.try_emplace(page);
    if (inserted) {
        const auto bit = page % (BusyFilterWords * 64u);
        busyFilter[bit / 64u].fetch_or(std::uint64_t{1} << (bit % 64u), std::memory_order_seq_cst);
        busyHashCount.store(busyHashes.size(), std::memory_order_release);
    }
    auto& observed = entry->second;
    if (!proven && observed == hash) {
        fast = {page, hash};
        return false;
    }
    if (!stagedHashes) {
        observed = hash;
        fast = {page, hash};
        busyHashGen.fetch_add(1u, std::memory_order_release);
    } else if (proven) {
        observed.reset();
        if (fast.page == page) fast = {};
        busyHashGen.fetch_add(1u, std::memory_order_release);
    }
    return true;
}

bool MemoryCore::changedSinceHashed(std::uint64_t page, std::uint64_t& okBegin, std::uint64_t& okEnd, bool guarded) {
    const auto slot = (page * 0x9e3779b97f4a7c15ull) >> FastCacheShift;
    std::uint64_t hash = 0;
    const bool skipProbe = guarded && !probesBeforeGuardedHash();
    if ((!skipProbe && !pageReadableCached(page * PageBytes, okBegin, okEnd)) || !tryPageHash(page, hash, nullptr, guarded)) {
        if (!skipProbe) readablePageFast[slot].page = 0u;
        return false;
    }
    return rehashKnown(page, false, hash);
}

std::string MemoryCore::ConsumeReport() {
    std::array<double, 8> stages{};
    for (std::size_t index = 0; index < stages.size(); ++index) stages[index] = static_cast<double>(consumeStageNanoseconds[index].exchange(0, std::memory_order_relaxed)) / 1e6;
    char text[384];
    std::snprintf(text, sizeof(text), "hashing before the lock %.1f ms, lock wait %.1f ms,table walk %.1f ms (of it hashing %.1f ms over %llu pages), protect %.1f ms, rearmed checks %.1f ms, unchanged rehash %.1f ms, notes %.1f ms, narrowing %.1f ms", static_cast<double>(unlockedHashNanoseconds.exchange(0, std::memory_order_relaxed)) / 1e6, stages[0], stages[1], stages[7], static_cast<unsigned long long>(consumeHashes.exchange(0, std::memory_order_relaxed)), stages[2], stages[3], stages[4], stages[5], stages[6]);
    return text + dirtyRegionReport();
}

std::vector<DirtyRange> MemoryCore::ConsumeDirty(DeferredConsumeWork* deferred, const ConsumeHooks& hooks) {
    static const bool hashBusy = std::getenv("APS5_RECODE_NO_BUSY_HASH") == nullptr;
    static const bool unlockedHash = std::getenv("APS5_RECODE_LOCKED_HASH") == nullptr;
    static const bool hashesOutsideLocks = std::getenv("APS5_RECODE_HASH_UNDER_HASH_LOCK") == nullptr;
    std::vector<std::pair<std::uint64_t, std::uint64_t>> precomputed;
    const auto busyGenBefore = busyHashGen.load(std::memory_order_acquire);
    const auto consumeEpochBefore = consumeEpoch.load(std::memory_order_acquire);
    const auto busyCheckBefore = busyCheckEpoch.load(std::memory_order_acquire);
    const auto writeFaultBefore = writeFaultEpoch.load(std::memory_order_acquire);
    if (hashBusy && unlockedHash && hashesOutsideLocks && stagedHashesActive.load(std::memory_order_acquire) && pages.BusyHashDue()) {
        const auto started = consumeClock();
        const auto busyPages = pages.BusyPages();
        struct BusyBatchScratch {
            std::vector<std::uint64_t> addrs;
            std::vector<std::uint8_t> readable;
        };
        static FastTls<BusyBatchScratch> busyScratchTls;
        auto& busyScratch = busyScratchTls.Get();
        auto& busyAddrs = busyScratch.addrs;
        auto& busyReadable = busyScratch.readable;
        busyAddrs.clear();
        busyAddrs.reserve(busyPages.size());
        for (const auto page : busyPages) {
            if (page != 0u && pages.StateOf(page * PageBytes) != PageState::GpuOwned) busyAddrs.push_back(page * PageBytes);
        }
        if (!busyAddrs.empty()) {
            const bool probeFirst = probesBeforeGuardedHash();
            if (probeFirst) Protector::QueryReadableBatch(busyAddrs, busyReadable);
            precomputed.reserve(busyAddrs.size());
            const ProbeReadGuard probeGuard;
            for (std::size_t index = 0; index < busyAddrs.size(); ++index) {
                if (probeFirst && busyReadable[index] == 0u) continue;
                const auto page = busyAddrs[index] / PageBytes;
                std::uint64_t hash = 0;
                if (!tryPageHash(page, hash, nullptr, true)) continue;
                precomputed.emplace_back(page, hash);
            }
        }
        if (started != 0u) unlockedHashNanoseconds.fetch_add(consumeClock() - started, std::memory_order_relaxed);
    }
    bool publishEntered = false;
    const auto enterPublish = [&] {
        if (!publishEntered && hooks.begin != nullptr) {
            publishEntered = true;
            hooks.begin(hooks.context);
        }
    };
    std::unique_lock hashLock(hashMutex);
    std::vector<std::pair<std::uint64_t, bool>> hashed;
    std::uint64_t okBegin = 0;
    std::uint64_t okEnd = 0;
    if (precomputed.empty() && hashBusy && unlockedHash && !hashesOutsideLocks && stagedHashesActive.load(std::memory_order_acquire) && pages.BusyHashDue()) {
        enterPublish();
        const auto started = consumeClock();
        const auto busyPages = pages.BusyPages();
        hashed.reserve(busyPages.size());
        for (const auto page : busyPages) {
            if (rehash(page, false, okBegin, okEnd)) hashed.emplace_back(page, true);
        }
        unlockedHashNanoseconds.fetch_add(consumeClock() - started, std::memory_order_relaxed);
    }
    const auto lockStarted = consumeClock();
    MemoryCoreTimedMutex timedMutex(mutex);
    std::unique_lock lock(timedMutex);
    const CleaningScope cleaning(*this);
    enterPublish();
    if (!precomputed.empty() && stagedHashesActive.load(std::memory_order_acquire) &&
        busyHashGen.load(std::memory_order_acquire) == busyGenBefore &&
        consumeEpoch.load(std::memory_order_acquire) == consumeEpochBefore &&
        busyCheckEpoch.load(std::memory_order_acquire) == busyCheckBefore &&
        writeFaultEpoch.load(std::memory_order_acquire) == writeFaultBefore) {
        std::shared_lock<SrwMutex> busySharedLock(busyMutex);
        if (stagedHashes) {
            hashed.reserve(precomputed.size());
            for (const auto& [page, hash] : precomputed) {
                hashed.emplace_back(page, rehashKnown(page, false, hash, &busySharedLock));
            }
        }
    }
    auto stageStarted = consumeClock();
    if (lockStarted != 0u) consumeStageNanoseconds[0].fetch_add(stageStarted - lockStarted, std::memory_order_relaxed);
    const auto stage = [&](std::size_t index) {
        if (stageStarted == 0u) return;
        const auto now = consumeClock();
        consumeStageNanoseconds[index].fetch_add(now - stageStarted, std::memory_order_relaxed);
        stageStarted = now;
    };
    std::vector<DirtyRange> watchedRanges;
    std::vector<ProtectionChange> fallbackRearm;
    if (pages.AnyWatched()) pollWatchedRuns(pages.WatchedRuns(), watchedRanges, fallbackRearm, hooks);
    std::vector<ProtectionChange> changes;
    std::vector<std::uint64_t> unchanged;
    std::size_t hashedCursor = 0;
    const int directReadableHint = probesBeforeGuardedHash() ? -1 : 1;
    const PageTable::WriteCheck written = [this, &hashed, &hashedCursor, &unchanged, &okBegin, &okEnd, directReadableHint](std::uint64_t page, bool proven) {
        bool changed = false;
        bool matched = false;
        if (!proven && !hashed.empty()) {
            while (hashedCursor < hashed.size() && hashed[hashedCursor].first < page) ++hashedCursor;
            if (hashedCursor < hashed.size() && hashed[hashedCursor].first == page) {
                changed = hashed[hashedCursor].second;
                matched = true;
            }
        }
        if (!matched) {
            const auto started = consumeClock();
            changed = rehash(page, proven, okBegin, okEnd, directReadableHint, nullptr, nullptr, nullptr, nullptr, true);
            if (started != 0u) consumeStageNanoseconds[7].fetch_add(consumeClock() - started, std::memory_order_relaxed);
            consumeHashes.fetch_add(1, std::memory_order_relaxed);
        }
        if (!changed) unchanged.push_back(page);
        return changed;
    };
    auto ranges = [&] {
        const ProbeReadGuard probeGuard;
        static const PageTable::WriteCheck unchecked;
        return pages.ConsumeDirty(changes, hashBusy ? written : unchecked, TakeNotice{hooks.context, hooks.takesPages});
    }();
    stage(1);
    tryPromoteToWatch(changes);
    if (!fallbackRearm.empty()) changes.insert(changes.end(), fallbackRearm.begin(), fallbackRearm.end());
    protector.Apply(changes);
    reopenRacedDirty(changes);
    if (!watchedRanges.empty()) ranges.insert(ranges.end(), watchedRanges.begin(), watchedRanges.end());
    stage(2);
    okBegin = okEnd = 0;
    const auto rearmed = pages.TakeRearmedUnproven();
    if (!rearmed.empty()) {
        struct RearmedBatchScratch {
            std::vector<std::uint64_t> addrs;
            std::vector<std::uint64_t> hashes;
            std::vector<std::uint8_t> readable;
        };
        static FastTls<RearmedBatchScratch> rearmedScratchTls;
        auto& rearmedScratch = rearmedScratchTls.Get();
        auto& rearmedAddrs = rearmedScratch.addrs;
        auto& rearmedHashes = rearmedScratch.hashes;
        auto& rearmedReadable = rearmedScratch.readable;
        rearmedAddrs.clear();
        rearmedHashes.clear();
        for (const auto& [page, hash] : rearmed) {
            if (pages.StateOf(page * PageBytes) != PageState::CpuClean) continue;
            rearmedAddrs.push_back(page * PageBytes);
            rearmedHashes.push_back(hash);
        }
        if (!rearmedAddrs.empty()) {
            const bool probeFirst = probesBeforeGuardedHash();
            if (probeFirst) Protector::QueryReadableBatch(rearmedAddrs, rearmedReadable);
            const ProbeReadGuard probeGuard;
            for (std::size_t index = 0; index < rearmedAddrs.size(); ++index) {
                const auto page = rearmedAddrs[index] / PageBytes;
                std::uint64_t current = 0;
                if ((probeFirst && rearmedReadable[index] == 0u) || !tryPageHash(page, current, nullptr, true)) {
                    unreadableHashes.fetch_add(1, std::memory_order_relaxed);
                    continue;
                }
                if (current == rearmedHashes[index]) continue;
                ranges.push_back({page * PageBytes, PageBytes});
                rearmedChanged.fetch_add(1, std::memory_order_relaxed);
            }
        }
    }
    stage(3);
    if (!unchanged.empty()) {
        const ProbeReadGuard probeGuard;
        for (const auto page : unchanged) {
            if (pages.StateOf(page * PageBytes) != PageState::CpuClean || !changedSinceHashed(page, okBegin, okEnd, true)) continue;
            ranges.push_back({page * PageBytes, PageBytes});
            rearmedChanged.fetch_add(1, std::memory_order_relaxed);
        }
    }
    stage(4);
    tallyDirtyRegions(ranges, false);
    if (!ranges.empty() && hooks.takesRanges != nullptr) hooks.takesRanges(hooks.context, ranges);
    std::vector<DirtyRange> notifyRanges;
    if (!ranges.empty()) notifyRanges = ranges;
    auto narrowed = withoutUnlandedWrites(narrowShared(std::move(ranges)));
    stage(5);
    lock.unlock();
    hashLock.unlock();
    if (deferred != nullptr) {
        deferred->changes = std::move(changes);
        deferred->notifyRanges = std::move(notifyRanges);
        deferred->watchLabel = "a CPU change found on consume";
        stage(6);
        return narrowed;
    }
    for (const auto& range : notifyRanges) {
        Downgrades::WatchTouch("a CPU change found on consume", range.address, range.size);
        Events::Shared().NoteCpu(range.address, range.size, "CPU dirty ranges");
    }
    stage(6);
    storeHashes(changes);
    return narrowed;
}

void MemoryCore::FinishConsume(const DeferredConsumeWork& deferred) {
    if (!deferred.notifyRanges.empty()) {
        const char* label = deferred.watchLabel != nullptr ? deferred.watchLabel : "a CPU change found on consume";
        for (const auto& range : deferred.notifyRanges) {
            Downgrades::WatchTouch(label, range.address, range.size);
            Events::Shared().NoteCpu(range.address, range.size, "CPU dirty ranges");
        }
    }
    if (!deferred.changes.empty()) {
        auto* costs = currentDrawReadCosts();
        const auto start = costs ? readCostNow() : 0;
        storeHashes(deferred.changes);
        if (costs) costs->postNs += readCostNow() - start;
    }
}

void MemoryCore::storeHashes(std::span<const ProtectionChange> changes) {
    if (!growsFaults()) return;
    constexpr std::uint64_t MaxPagesPerCall = 4096u;
    constexpr std::size_t ChunkPages = 1024u;
    struct StoreHashScratch {
        std::vector<std::uint64_t> addrs;
        std::vector<std::uint8_t> readable;
    };
    static FastTls<StoreHashScratch> scratchTls;
    auto& scratch = scratchTls.Get();
    auto& batchAddrs = scratch.addrs;
    auto& batchReadable = scratch.readable;
    batchAddrs.clear();
    auto* costs = currentDrawReadCosts();
    std::uint64_t hashedPages = 0;
    const auto flush = [&] {
        if (batchAddrs.empty()) return;
        const bool probeFirst = probesBeforeGuardedHash();
        if (probeFirst) Protector::QueryReadableBatch(batchAddrs, batchReadable);
        const ProbeReadGuard probeGuard;
        for (std::size_t index = 0; index < batchAddrs.size() && hashedPages < MaxPagesPerCall; ++index) {
            if (probeFirst && batchReadable[index] == 0u) continue;
            const auto page = batchAddrs[index] / PageBytes;
            if (!probeFirst && pages.StateOf(batchAddrs[index]) == PageState::GpuOwned) continue;
            std::uint64_t hash = 0;
            if (!tryPageHash(page, hash, nullptr, true)) {
                if (costs) ++costs->postFailed;
                continue;
            }
            if (costs) ++costs->postHashes;
            pages.StoreHash(page, hash);
            ++hashedPages;
        }
        batchAddrs.clear();
    };
    for (const auto& change : changes) {
        if (hashedPages >= MaxPagesPerCall) return;
        if (change.protection != Protection::ReadOnly || change.size == 0) continue;
        const auto first = change.address / PageBytes;
        const auto end = (change.address + change.size) / PageBytes;
        for (auto page = first; page < end; ++page) {
            batchAddrs.push_back(page * PageBytes);
            const auto limit = std::min<std::size_t>(ChunkPages, static_cast<std::size_t>(MaxPagesPerCall - hashedPages));
            if (batchAddrs.size() >= limit) {
                flush();
                if (hashedPages >= MaxPagesPerCall) return;
            }
        }
    }
    flush();
}

void MemoryCore::reopenRacedDirty(std::span<const ProtectionChange> changes) {
    bool reopened = false;
    for (const auto& change : changes) {
        if (change.protection != Protection::ReadOnly) continue;
        for (auto at = change.address; at < change.address + change.size; at += PageBytes) {
            if (pages.StateOf(at) == PageState::CpuDirty) {
                protector.Open(at, PageBytes);
                pages.ClearBusyChecked(at, PageBytes);
                reopened = true;
            }
        }
    }
    if (reopened) {
        BumpStateEpoch();
        writeFaultEpoch.fetch_add(1, std::memory_order_release);
    }
}

std::vector<DirtyRange> MemoryCore::ConsumeDirtyQuick() {
    std::vector<DirtyRange> notifyRanges;
    std::vector<DirtyRange> narrowed;
    {
        MemoryCoreHold lock(mutex);
        const CleaningScope cleaning(*this);
        std::vector<ProtectionChange> changes;
        auto ranges = pages.ConsumeDirty(changes);
        tryPromoteToWatch(changes);
        protector.Apply(changes);
        reopenRacedDirty(changes);
        if (!ranges.empty()) notifyRanges = ranges;
        narrowed = narrowShared(std::move(ranges));
    }
    for (const auto& range : notifyRanges) Events::Shared().NoteCpu(range.address, range.size, "CPU dirty ranges");
    return narrowed;
}

void MemoryCore::NoteSubmissionEpoch(std::uint64_t submission) {
    const auto epoch = busyCheckEpoch.fetch_add(1, std::memory_order_acq_rel) + 1u;
    auto& slot = submissionEpochs[submission % SubmissionEpochSlots];
    slot.submission.store(0u, std::memory_order_release);
    slot.epoch.store(epoch, std::memory_order_release);
    slot.submission.store(submission, std::memory_order_release);
}

MemoryCore::RecordingSubmission::RecordingSubmission(std::uint64_t submission) {
    auto& core = Get();
    const auto& slot = core.submissionEpochs[submission % SubmissionEpochSlots];
    if (submission == 0u || slot.submission.load(std::memory_order_acquire) != submission) return;
    const auto epoch = slot.epoch.load(std::memory_order_acquire);
    if (slot.submission.load(std::memory_order_acquire) == submission) recordingEpoch().Get() = epoch;
}

FastTlsScalar& MemoryCore::recordingEpoch() {
    static FastTlsScalar epoch;
    return epoch;
}

std::vector<DirtyRange> MemoryCore::ConsumeDirtyIn(std::span<const std::pair<std::uint64_t, std::uint64_t>> spans, bool skipQuietCheck, VertexPageHashes* vertex, DeferredConsumeWork* deferred, std::uint64_t busyFloor) {
    static const bool alwaysLocked = std::getenv("APS5_RECODE_LOCKED_CONSUMES") != nullptr;
    static const bool rehashEveryDraw = std::getenv("APS5_RECODE_REHASH_EVERY_DRAW") != nullptr;
    if (!alwaysLocked && !rehashEveryDraw) {
        const auto fastEpoch = busyCheckEpoch.load(std::memory_order_acquire);
        const auto fastFloor = busyFloor != 0u ? busyFloor : fastEpoch;
        if (fastEpoch != 0u && pages.AlreadyCheckedIn(spans, fastFloor, 262144u) && (busyFloor != 0u || busyCheckEpoch.load(std::memory_order_acquire) == fastEpoch)) {
            quietConsumes.fetch_add(1, std::memory_order_relaxed);
            return {};
        }
    } else if (!skipQuietCheck && !alwaysLocked && pages.NoDirtyIn(spans, 512u)) {
        quietConsumes.fetch_add(1, std::memory_order_relaxed);
        return {};
    }
    auto* costs = currentDrawReadCosts();
    const auto lockStart = costs ? readCostNow() : 0;
    std::unique_lock hashLock(hashMutex);
    MemoryCoreTimedMutex timedMutex(mutex);
    std::unique_lock lock(timedMutex);
    const CleaningScope cleaning(*this);
    auto& changes = consumeChangesScratch;
    changes.clear();
    if (costs) costs->lockNs += readCostNow() - lockStart;
    struct ConsumeInCtx {
        DrawReadCosts* costs;
        VertexPageHashes* vertex;
        MemoryCore* self;
        std::uint64_t okBegin;
        std::uint64_t okEnd;
        std::vector<std::uint8_t>& batchReadable;
        std::vector<std::uint64_t>& batchAddrs;
        std::vector<std::size_t>& batchIndices;
        std::vector<std::uint8_t>& batchOut;
        std::shared_lock<SrwMutex> busySharedLock;
        Protector::ProbeWalk walk{};
        bool lastUnreadable = false;
    };
    consumeBatchReadableScratch.clear();
    ConsumeInCtx ctx{costs, vertex, this, 0u, 0u, consumeBatchReadableScratch, consumeBatchAddrsScratch, consumeBatchIndicesScratch, consumeBatchOutScratch, std::shared_lock<SrwMutex>(busyMutex, std::defer_lock)};
    const auto prepareFn = [](void* context, std::span<const std::uint64_t> dirtyPages, std::span<const std::uint8_t> checkMask) {
        if (!probesBeforeGuardedHash()) return;
        auto* c = static_cast<ConsumeInCtx*>(context);
        auto* self = c->self;
        const auto start = c->costs ? readCostNow() : 0;
        c->batchReadable.assign(dirtyPages.size(), 2u);
        c->batchAddrs.clear();
        c->batchIndices.clear();
        const auto curReadableGen = self->readableGen.load(std::memory_order_acquire);
        const auto curAllocGen = GuestAllocations::GuestAllocationsGeneration_nid_postfix();
        const auto curMapGen = GuestAllocations::GuestAllocationsMapGeneration_nid_postfix();
        for (std::size_t i = 0; i < dirtyPages.size(); ++i) {
            if (i < checkMask.size() && checkMask[i] == 0u) continue;
            const auto page = dirtyPages[i];
            const auto& rEntry = self->readablePageFast[(page * 0x9e3779b97f4a7c15ull) >> FastCacheShift];
            if (page != 0u && rEntry.page == page && rEntry.gen == curReadableGen && rEntry.allocGen == curAllocGen && rEntry.mapGen == curMapGen) {
                c->batchReadable[i] = 1u;
                continue;
            }
            c->batchIndices.push_back(i);
            c->batchAddrs.push_back(page * PageBytes);
        }
        if (!c->batchAddrs.empty()) {
            Protector::QueryReadableBatch(c->batchAddrs, c->batchOut);
            const bool mapStable = GuestAllocations::GuestAllocationsMapGeneration_nid_postfix() == curMapGen;
            for (std::size_t k = 0; k < c->batchIndices.size(); ++k) {
                const auto idx = c->batchIndices[k];
                c->batchReadable[idx] = c->batchOut[k];
                if (mapStable && c->batchOut[k] != 0u) {
                    const auto page = dirtyPages[idx];
                    if (page != 0u) {
                        self->readablePageFast[(page * 0x9e3779b97f4a7c15ull) >> FastCacheShift] = {page, curReadableGen, curAllocGen, curMapGen};
                    }
                }
            }
        }
        if (c->costs) {
            c->costs->prepareNs += readCostNow() - start;
            c->costs->batchQueries += c->batchAddrs.size();
        }
    };
    const auto writtenFn = [](void* context, std::uint64_t page, bool proven, std::size_t pageIndex) -> bool {
        auto* c = static_cast<ConsumeInCtx*>(context);
        auto* self = c->self;
        const int hint = !probesBeforeGuardedHash()
            ? 1
            : (pageIndex < c->batchReadable.size() && c->batchReadable[pageIndex] != 2u ? static_cast<int>(c->batchReadable[pageIndex]) : -1);
        auto* stats = c->costs;
        const auto start = stats ? readCostNow() : 0;
        bool unreadable = false;
        bool skipped = false;
        const bool changed = self->rehash(page, proven, c->okBegin, c->okEnd, hint, proven ? nullptr : c->vertex, &c->walk, &unreadable, &skipped, true, &c->busySharedLock);
        c->lastUnreadable = unreadable;
        if (stats) {
            stats->hashNs += readCostNow() - start;
            if (!unreadable && !skipped) {
                stats->hashed(page);
                if (proven) ++stats->proven;
                else if (changed) ++stats->changed;
                else ++stats->equal;
            }
        }
        return changed;
    };
    const auto loopBeginFn = [](void* context) {
        auto* c = static_cast<ConsumeInCtx*>(context);
        if (!c->busySharedLock.owns_lock()) c->busySharedLock.lock();
    };
    const auto loopEndFn = [](void* context) {
        auto* c = static_cast<ConsumeInCtx*>(context);
        if (c->busySharedLock.owns_lock()) c->busySharedLock.unlock();
    };
    auto& watchedRanges = consumeWatchedScratch;
    auto& fallbackRearm = consumeFallbackScratch;
    watchedRanges.clear();
    fallbackRearm.clear();
    if (pages.AnyWatched()) pollWatchedRuns(pages.WatchedRunsIn(spans), watchedRanges, fallbackRearm);
    const auto skipBusyEpoch = rehashEveryDraw ? 0u : busyCheckEpoch.load(std::memory_order_acquire);
    std::vector<std::uint64_t> unchanged;
    const PageTable::ConsumeCallbacks callbacks{&ctx, writtenFn, prepareFn, skipBusyEpoch, busyFloor, &ctx.lastUnreadable, &unchanged, loopBeginFn, loopEndFn};
    const auto tableStart = costs ? readCostNow() : 0;
    auto ranges = [&] {
        const ProbeReadGuard probeGuard;
        if (!costs) return pages.ConsumeDirtyIn(spans, changes, callbacks);
        const DrawTableScope scope{};
        return pages.ConsumeDirtyIn(spans, changes, callbacks);
    }();
    if (costs) costs->tableNs += readCostNow() - tableStart;
    if (changes.empty() && ranges.empty() && watchedRanges.empty() && fallbackRearm.empty()) return {};
    tryPromoteToWatch(changes);
    if (!fallbackRearm.empty()) changes.insert(changes.end(), fallbackRearm.begin(), fallbackRearm.end());
    protector.Apply(changes);
    reopenRacedDirty(changes);
    if (!unchanged.empty()) {
        const ProbeReadGuard probeGuard;
        std::uint64_t okBegin = 0;
        std::uint64_t okEnd = 0;
        for (const auto page : unchanged) {
            if (pages.StateOf(page * PageBytes) != PageState::CpuClean || !changedSinceHashed(page, okBegin, okEnd, true)) continue;
            ranges.push_back({page * PageBytes, PageBytes});
            rearmedChanged.fetch_add(1, std::memory_order_relaxed);
        }
    }
    if (!watchedRanges.empty()) ranges.insert(ranges.end(), watchedRanges.begin(), watchedRanges.end());
    tallyDirtyRegions(ranges, true);
    std::vector<DirtyRange> notifyRanges;
    if (!ranges.empty()) notifyRanges = ranges;
    auto narrowed = withoutUnlandedWrites(narrowShared(std::move(ranges)));
    std::vector<ProtectionChange> toHash;
    if (!changes.empty()) toHash.swap(changes);
    lock.unlock();
    hashLock.unlock();
    if (deferred != nullptr) {
        deferred->changes = std::move(toHash);
        deferred->notifyRanges = std::move(notifyRanges);
        deferred->watchLabel = "a CPU change found on an operation's consume";
        return narrowed;
    }
    for (const auto& range : notifyRanges) {
        Downgrades::WatchTouch("a CPU change found on an operation's consume", range.address, range.size);
        Events::Shared().NoteCpu(range.address, range.size, "CPU dirty ranges");
    }
    if (!toHash.empty()) {
        const auto start = costs ? readCostNow() : 0;
        storeHashes(toHash);
        if (costs) costs->postNs += readCostNow() - start;
    }
    return narrowed;
}

std::vector<DirtyRange> MemoryCore::withoutUnlandedWrites(std::vector<DirtyRange> ranges) {
    static const bool keepsUnlanded = std::getenv("APS5_RECODE_CONSUME_UPLOADS_UNLANDED") == nullptr;
    static const bool dropsPages = std::getenv("APS5_RECODE_CONSUME_DROPS_GPU_PAGES") != nullptr;
    if (!keepsUnlanded || ranges.empty() || written.Empty()) return ranges;
    std::vector<DirtyRange> kept;
    kept.reserve(ranges.size());
    const auto keep = [&](std::uint64_t begin, std::uint64_t stop) {
        if (stop <= begin) return;
        if (!kept.empty() && kept.back().address + kept.back().size == begin) kept.back().size += stop - begin;
        else kept.push_back({begin, stop - begin});
    };
    for (const auto& range : ranges) {
        auto cursor = range.address;
        const auto end = range.address + range.size;
        if (!written.Any(cursor, range.size)) {
            keep(cursor, end);
            continue;
        }
        const auto allPieces = written.In(cursor, range.size);
        std::size_t pieceIndex = 0;
        while (cursor < end) {
            const auto next = std::min<std::uint64_t>(end, (cursor & ~(PageBytes - 1)) + PageBytes);
            while (pieceIndex < allPieces.size() && allPieces[pieceIndex].end <= cursor) ++pieceIndex;
            if (pieceIndex >= allPieces.size() || allPieces[pieceIndex].begin >= next) {
                keep(cursor, next);
            } else if (dropsPages) {
                keptGpuPages.fetch_add(1, std::memory_order_relaxed);
            } else {
                keptGpuPages.fetch_add(1, std::memory_order_relaxed);
                auto at = cursor;
                for (std::size_t k = pieceIndex; k < allPieces.size() && allPieces[k].begin < next; ++k) {
                    const auto pieceBegin = std::max(allPieces[k].begin, cursor);
                    const auto pieceEnd = std::min(allPieces[k].end, next);
                    if (pieceBegin > at) {
                        keep(at, pieceBegin);
                        uploadedBesideGpuBytes.fetch_add(pieceBegin - at, std::memory_order_relaxed);
                    }
                    at = std::max(at, pieceEnd);
                }
                if (at < next) {
                    keep(at, next);
                    uploadedBesideGpuBytes.fetch_add(next - at, std::memory_order_relaxed);
                }
            }
            cursor = next;
        }
    }
    static std::atomic<std::int64_t> lastReport{0};
    const auto now = std::chrono::duration_cast<std::chrono::seconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
    if (auto last = lastReport.load(std::memory_order_relaxed); now - last >= 10 && lastReport.compare_exchange_strong(last, now)) {
        std::fprintf(stderr, "[recode-memory] CPU-dirty pages with unlanded GPU writes %llu, CPU bytes uploaded beside those writes %llu\n", static_cast<unsigned long long>(keptGpuPages.load(std::memory_order_relaxed)), static_cast<unsigned long long>(uploadedBesideGpuBytes.load(std::memory_order_relaxed)));
    }
    return kept;
}

bool MemoryCore::copiesWithoutProbe(std::uint64_t page) const {
    if (!probesBeforeGuardedHash()) {
        const auto state = pages.StateOf(page);
        if (state == PageState::CpuClean || state == PageState::CpuDirty) return true;
    }
    return Protector::Readable(page);
}

std::vector<DirtyRange> MemoryCore::narrowShared(std::vector<DirtyRange> ranges, bool useView) {
    if (sharedPages.empty() && sharedPreImages.empty()) return ranges;
    auto* currentHost = useView ? host.load(std::memory_order_acquire) : nullptr;
    std::vector<DirtyRange> narrowed;
    narrowed.reserve(ranges.size());
    const auto emit = [&](std::uint64_t addr, std::uint64_t len) {
        if (len == 0u) return;
        if (!narrowed.empty() && narrowed.back().address + narrowed.back().size == addr) narrowed.back().size += len;
        else narrowed.push_back({addr, len});
    };
    for (const auto& range : ranges) {
        const auto end = range.address + range.size;
        for (auto at = range.address; at < end;) {
            const std::uint64_t page = at & ~(PageBytes - 1u);
            const auto stop = std::min(end, page + PageBytes);
            if (!isSharedPageFast(page)) {
                emit(at, stop - at);
                at = stop;
                continue;
            }
            const auto found = sharedPreImages.find(page);
            const bool isShared = found != sharedPreImages.end() || sharedPages.contains(page);
            if (!isShared) {
                emit(at, stop - at);
                at = stop;
                continue;
            }
            static FastTls<std::array<std::byte, PageBytes>> pageCopyTls;
            auto& pageCopy = pageCopyTls.Get();
            const auto* src = useView ? (currentHost != nullptr ? currentHost->View(page, PageBytes) : nullptr) : reinterpret_cast<const std::byte*>(page);
            const bool readable = src != nullptr && (useView || copiesWithoutProbe(page)) && tryCopyGuest(reinterpret_cast<std::uintptr_t>(src), pageCopy.data(), PageBytes);
            const auto landed = landedInShared.find(page);
            if (found == sharedPreImages.end() || !readable) {
                emit(at, stop - at);
                if (landed != landedInShared.end()) landedInShared.erase(landed);
                if (found == sharedPreImages.end() && readable && pages.StateOf(page) == PageState::CpuDirty) {
                    sharedPreImages[page].assign(pageCopy.data(), pageCopy.data() + PageBytes);
                }
                at = stop;
                continue;
            }
            const auto* now = pageCopy.data();
            if (landed != landedInShared.end()) {
                for (const auto& [first, last] : landed->second) {
                    for (auto offset = first; offset < last; ++offset) found->second[offset] = ~now[offset];
                }
                landedInShared.erase(landed);
            }
            const auto& before = found->second;
            const auto beginOff = static_cast<std::size_t>(at - page);
            const auto endOff = static_cast<std::size_t>(stop - page);
            const bool stillDirty = pages.StateOf(page) == PageState::CpuDirty;
            if (std::memcmp(now + beginOff, before.data() + beginOff, endOff - beginOff) == 0) {
                if (stillDirty) {
                    if (beginOff == 0u && endOff == PageBytes && stagedHashesActive.load(std::memory_order_acquire)) {
                        std::uint64_t hash = 0;
                        if (hashBytes(now, hash)) {
                            const auto pageIndex = page / PageBytes;
                            std::lock_guard busyLock(busyMutex);
                            if (const auto entry = busyHashes.find(pageIndex); entry != busyHashes.end() && !entry->second.has_value()) {
                                entry->second = hash;
                                busyHashFast[(pageIndex * 0x9e3779b97f4a7c15ull) >> FastCacheShift] = {pageIndex, hash};
                                busyHashGen.fetch_add(1u, std::memory_order_release);
                            }
                        }
                    }
                } else {
                    sharedPreImages.erase(found);
                }
                at = stop;
                continue;
            }
            auto offset = beginOff;
            while (offset < endOff) {
                while (offset + 8u <= endOff && std::memcmp(now + offset, before.data() + offset, 8u) == 0) offset += 8u;
                while (offset < endOff && now[offset] == before[offset]) ++offset;
                if (offset >= endOff) break;
                auto last = offset + 1u;
                while (last < endOff && now[last] != before[last]) ++last;
                emit(page + offset, last - offset);
                sharedNarrowedBytes.fetch_add(last - offset, std::memory_order_relaxed);
                offset = last;
            }
            if (stillDirty) {
                std::memcpy(found->second.data() + beginOff, now + beginOff, endOff - beginOff);
            } else {
                sharedPreImages.erase(found);
            }
            at = stop;
        }
    }
    return narrowed;
}

void MemoryCore::TrackGpuShared(std::uint64_t address, std::uint64_t size) {
    if (size == 0) return;
    MemoryCoreHold lock(mutex);
    const std::uint64_t startPage = address & ~(PageBytes - 1u);
    const std::uint64_t endPage = (address + size + PageBytes - 1u) & ~(PageBytes - 1u);
    for (std::uint64_t page = startPage; page < endPage; page += PageBytes) {
        sharedPages.insert(page);
        const auto bit = (page / PageBytes) % (SharedFilterWords * 64u);
        sharedFilter[bit / 64u].fetch_or(std::uint64_t{1} << (bit % 64u), std::memory_order_seq_cst);
    }
    if (pages.AnyWatched()) {
        const std::array<std::pair<std::uint64_t, std::uint64_t>, 1> span{{{startPage, endPage - startPage}}};
        const auto watchedRuns = pages.WatchedRunsIn(span);
        if (!watchedRuns.empty()) {
            std::vector<DirtyRange> watchedRanges;
            std::vector<ProtectionChange> fallbackRearm;
            pollWatchedRuns(watchedRuns, watchedRanges, fallbackRearm);
            std::unordered_set<std::uint64_t> dirtyPages;
            for (const auto& range : watchedRanges) {
                const auto rangeBegin = range.address & ~(PageBytes - 1u);
                const auto rangeEnd = (range.address + range.size + PageBytes - 1u) & ~(PageBytes - 1u);
                for (std::uint64_t p = rangeBegin; p < rangeEnd; p += PageBytes) dirtyPages.insert(p);
            }
            std::vector<ProtectionChange> demote;
            for (const auto& [runAddress, runBytes] : watchedRuns) {
                for (std::uint64_t page = runAddress; page < runAddress + runBytes; page += PageBytes) {
                    if (dirtyPages.contains(page)) {
                        std::vector<ProtectionChange> ignored;
                        static_cast<void>(pages.HandleWrite(page, ignored));
                    } else if (!demote.empty() && demote.back().address + demote.back().size == page) {
                        demote.back().size += PageBytes;
                    } else {
                        demote.push_back({page, PageBytes, Protection::ReadOnly});
                    }
                }
                pages.ClearWatched(runAddress, runBytes);
            }
            if (!demote.empty()) protector.Apply(demote);
            if (!dirtyPages.empty()) {
                consumeEpoch.fetch_add(1, std::memory_order_release);
                writeFaultEpoch.fetch_add(1, std::memory_order_release);
            }
        }
    }
}

void MemoryCore::keepSharedPreImage(std::uint64_t page) {
    if (!sharedPages.contains(page) || sharedPreImages.contains(page) || !Protector::Readable(page)) return;
    std::vector<std::byte> image(PageBytes);
    if (!tryCopyGuest(page, image.data(), PageBytes)) return;
    sharedPreImages.emplace(page, std::move(image));
}

void MemoryCore::pollWatchedRuns(std::span<const DirtyRange> runs, std::vector<DirtyRange>& dirtyRanges, std::vector<ProtectionChange>& fallbackRearm, const ConsumeHooks& hooks) {
    if (runs.empty()) return;
#ifdef _WIN32
    static FastTls<std::vector<void*>> pageBufTls;
    auto& pageBuf = pageBufTls.Get();
    const auto frame = watchFrame.load(std::memory_order_relaxed);
    for (const auto& run : runs) {
        const auto maxPages = static_cast<std::size_t>(run.size / PageBytes);
        if (maxPages == 0u) continue;
        if (pageBuf.size() < maxPages) pageBuf.resize(maxPages);
        std::size_t count = maxPages;
        if (!GuestArena::GuestArenaCoreWatchPoll_nid_no_patch(run.address, run.size, pageBuf.data(), &count, true)) {
            dirtyRanges.push_back(run);
            if (hooks.takesRanges != nullptr) hooks.takesRanges(hooks.context, std::span<const DirtyRange>(&run, 1u));
            pages.ClearWatched(run.address, run.size);
            fallbackRearm.push_back({run.address, run.size, Protection::ReadOnly});
            continue;
        }
        if (count == 0u) continue;
        std::sort(pageBuf.begin(), pageBuf.begin() + static_cast<std::ptrdiff_t>(count));
        std::uint64_t runBegin = 0;
        std::uint64_t runEnd = 0;
        for (std::size_t index = 0; index < count; ++index) {
            const auto pageAddr = reinterpret_cast<std::uintptr_t>(pageBuf[index]) & ~(PageBytes - 1u);
            pages.NoteWatchedWrite(pageAddr / PageBytes, frame);
            if (runEnd == 0u) {
                runBegin = pageAddr;
                runEnd = pageAddr + PageBytes;
            } else if (pageAddr == runEnd) {
                runEnd += PageBytes;
            } else if (pageAddr > runEnd) {
                dirtyRanges.push_back({runBegin, runEnd - runBegin});
                runBegin = pageAddr;
                runEnd = pageAddr + PageBytes;
            }
        }
        if (runEnd > runBegin) dirtyRanges.push_back({runBegin, runEnd - runBegin});
    }
#else
    static_cast<void>(runs);
    static_cast<void>(dirtyRanges);
    static_cast<void>(fallbackRearm);
    static_cast<void>(hooks);
#endif
}

void MemoryCore::tryPromoteToWatch(std::vector<ProtectionChange>& changes) {
    if (!writeWatchEnabled() || changes.empty()) return;
#ifdef _WIN32
    const auto frame = watchFrame.load(std::memory_order_relaxed);
    std::size_t kept = 0;
    bool anyWatched = false;
    for (std::size_t index = 0; index < changes.size(); ++index) {
        const auto& change = changes[index];
        bool hasShared = false;
        if (!sharedPages.empty() && change.protection == Protection::ReadOnly && change.size != 0u) {
            const std::uint64_t startPage = change.address & ~(PageBytes - 1u);
            const std::uint64_t stopPage = (change.address + change.size + PageBytes - 1u) & ~(PageBytes - 1u);
            for (std::uint64_t page = startPage; page < stopPage; page += PageBytes) {
                const auto bit = (page / PageBytes) % (SharedFilterWords * 64u);
                if ((sharedFilter[bit / 64u].load(std::memory_order_relaxed) & (std::uint64_t{1} << (bit % 64u))) != 0u
                    && sharedPages.contains(page)) {
                    hasShared = true;
                    break;
                }
            }
        }
        if (!hasShared && change.protection == Protection::ReadOnly && change.size != 0u && GuestArena::GuestArenaCoreWatchReset_nid_no_patch(change.address, change.size)) {
            pages.MarkWatched(change.address, change.size, frame);
            anyWatched = true;
            continue;
        }
        if (kept != index) changes[kept] = change;
        ++kept;
    }
    if (anyWatched) writeFaultEpoch.fetch_add(1, std::memory_order_release);
    changes.resize(kept);
#else
    static_cast<void>(changes);
#endif
}

void MemoryCore::MarkGpuOwned(std::uint64_t address, std::uint64_t size) {
    MemoryCoreHold lock(mutex);
    std::vector<DirtyRange> watchedRuns;
    if (pages.HasWatchedIn(address, size)) {
        const std::array<std::pair<std::uint64_t, std::uint64_t>, 1> span{{{address, size}}};
        watchedRuns = pages.WatchedRunsIn(span);
    }
    readableGen.fetch_add(1, std::memory_order_release);
    protector.Apply(pages.MarkGpuOwned(address, size));
    if (!watchedRuns.empty()) {
        std::vector<DirtyRange> watchedRanges;
        std::vector<ProtectionChange> fallbackRearm;
        pollWatchedRuns(watchedRuns, watchedRanges, fallbackRearm);
        if (!fallbackRearm.empty()) {
            std::vector<ProtectionChange> rearm;
            for (const auto& change : fallbackRearm) {
                const auto stop = change.address + change.size;
                for (auto page = change.address & ~(PageBytes - 1u); page < stop; page += PageBytes) {
                    if (pages.StateOf(page) == PageState::CpuClean) rearm.push_back({page, PageBytes, change.protection});
                }
            }
            if (!rearm.empty()) protector.Apply(rearm);
        }
    }
}

bool MemoryCore::HandleFault(std::uint64_t address, bool write) {
    return handleFault(address, write, true);
}

bool MemoryCore::handleFault(std::uint64_t address, bool write, bool trackSubpage) {
    if (probeReadDepth() != 0u) return false;
    if (CoreMutex::HeldByThisThread()) return declined(address, write, PageState::Untracked, "while this thread already holds the memory core's lock");
    const auto entered = std::chrono::steady_clock::now();
    if (write && lockFreeFaults() && !isSharedPageFast(address & ~(PageBytes - 1u)) && pages.BeginWriteFault(address)) {
        writeFaultEpoch.fetch_add(1, std::memory_order_release);
        const auto page = address & ~(PageBytes - 1);
        Downgrades::WatchTouch("a CPU write fault", page, PageBytes);
        Events::Shared().NoteCpu(page, PageBytes, "write faults");
        faultTableNanoseconds.fetch_add(since(entered), std::memory_order_relaxed);
        const auto grown = growsFaults() ? pages.GrowWriteFault(address) : std::vector<DirtyRange>{};
        bool held = false;
        const auto protectStart = std::chrono::steady_clock::now();
        auto first = page;
        auto last = page + PageBytes;
        for (const auto& run : grown) {
            if (run.address + run.size == first) first = run.address;
            else if (run.address == last) last = run.address + run.size;
        }
        protector.Open(first, last - first, &held);
#ifdef __linux__
        if (held) {
            held = false;
            protector.Open(page, PageBytes, &held);
        }
#endif
        pages.EndWriteFault(address);
        for (const auto& run : grown) {
            if (run.address < first || run.address >= last) protector.Open(run.address, run.size);
        }
        pages.EndGrow(grown);
        writeFaultEpoch.fetch_add(1, std::memory_order_release);
        faultProtectNanoseconds.fetch_add(since(protectStart), std::memory_order_relaxed);
        writesOpened.fetch_add(1, std::memory_order_relaxed);
        lockFreeWrites.fetch_add(1, std::memory_order_relaxed);
        return !held || declined(address, write, PageState::CpuClean, "opened without the lock, but a mapped view holds the page read-only");
    }
    if (write && lockFreeFaults() && pages.WaitOpening(address)) {
        staleFaults.fetch_add(1, std::memory_order_relaxed);
        return true;
    }
    MemoryCoreTimedMutex timedMutex(mutex);
    std::unique_lock lock(timedMutex);
    faultLockNanoseconds.fetch_add(since(entered), std::memory_order_relaxed);
    const auto state = pages.StateOf(address);
    if (state == PageState::Untracked || state == PageState::Reserved) {
        foreignFaults.fetch_add(1, std::memory_order_relaxed);
        return declined(address, write, state, "the page is not tracked");
    }
    if (state == PageState::GpuOwned) {
        gpuOwnedFaults.fetch_add(1, std::memory_order_relaxed);
        lock.unlock();
        if (!ReadbackAhead::CensusOn()) return resolveOwnedFault(address, write, trackSubpage);
        const auto parkStarted = std::chrono::steady_clock::now();
        const bool resolved = resolveOwnedFault(address, write, trackSubpage);
        ReadbackAhead::NoteFault(address, write, since(parkStarted));
        return resolved;
    }
    if (!write) {
        if (host.load(std::memory_order_acquire) == nullptr || !Protector::Readable(address)) return declined(address, write, state, "a read of a page that is not readable");
        staleFaults.fetch_add(1, std::memory_order_relaxed);
        return true;
    }
    if (state != PageState::CpuClean) {
        staleFaults.fetch_add(1, std::memory_order_relaxed);
        Events::Shared().NoteCpu(address & ~(PageBytes - 1), PageBytes, "write faults");
        const ProtectionChange reopen{address & ~(PageBytes - 1), PageBytes, Protection::ReadWrite};
        bool held = false;
        const bool applied = protector.Apply(std::span(&reopen, 1), &held) == 1;
        if (pages.HasBusyIn(reopen.address, reopen.size)) {
            pages.ClearBusyChecked(reopen.address, reopen.size);
            BumpStateEpoch();
        }
        writeFaultEpoch.fetch_add(1, std::memory_order_release);
        return (applied && !held) || declined(address, write, state, applied ? "reopened, but a mapped view holds the page read-only" : "the protection call to reopen the page failed");
    }
    std::vector<ProtectionChange> changes;
    const auto tableStart = std::chrono::steady_clock::now();
    if (!pages.HandleWrite(address, changes)) return declined(address, write, state, "the page table refused the write");
    consumeEpoch.fetch_add(1, std::memory_order_release);
    writeFaultEpoch.fetch_add(1, std::memory_order_release);
    Downgrades::WatchTouch("a CPU write fault", address & ~(PageBytes - 1), PageBytes);
    Events::Shared().NoteCpu(address & ~(PageBytes - 1), PageBytes, "write faults");
    faultTableNanoseconds.fetch_add(since(tableStart), std::memory_order_relaxed);
    if (!sharedPages.empty()) {
        for (const auto& change : changes) {
            for (auto page = change.address; page < change.address + change.size; page += PageBytes) keepSharedPreImage(page);
        }
    }
    bool held = false;
    const auto protectStart = std::chrono::steady_clock::now();
    protector.Apply(changes, &held);
#ifdef __linux__
    if (held) {
        held = false;
        protector.Open(address & ~(PageBytes - 1), PageBytes, &held);
    }
#endif
    consumeEpoch.fetch_add(1, std::memory_order_release);
    writeFaultEpoch.fetch_add(1, std::memory_order_release);
    faultProtectNanoseconds.fetch_add(since(protectStart), std::memory_order_relaxed);
    writesOpened.fetch_add(1, std::memory_order_relaxed);
    return !held || declined(address, write, state, "opened, but a mapped view holds the page read-only");
}

bool MemoryCore::PrepareHostWrite(std::uint64_t address, std::uint64_t size) {
    if (size == 0) return true;
#ifdef __linux__
    if (CoreMutex::HeldByThisThread()) return false;
#endif
    if (address + size < address) return false;
    const auto firstPage = address & ~(PageBytes - 1);
    const auto lastPage = (address + size - 1u) & ~(PageBytes - 1);
    const auto span = lastPage - firstPage + PageBytes;
    if (written.NeedsHostSettle(firstPage, span)) {
        auto* current = host.load(std::memory_order_acquire);
        if (current == nullptr || current->Bypass() || CoreMutex::HeldByThisThread() ||
            std::this_thread::get_id() == resolverThread || !SettleGpuWrites(firstPage, span)) return false;
    }
    InvalidateBusyCheckedIn(firstPage, span);
    writeFaultEpoch.fetch_add(1, std::memory_order_release);
    Downgrades::WatchTouch("a host write", address, size);
    Events::Shared().NoteCpu(address, size, "host writes");
    const auto end = address + size;
    std::vector<std::pair<std::uint64_t, std::byte*>> resolvedViews;
    if (auto* current = host.load(std::memory_order_acquire); current != nullptr && !pages.NoGpuOwnedIn(address, size)) {
        for (auto page = firstPage; page < end; page += PageBytes) {
            if (pages.StateOf(page) == PageState::GpuOwned) resolvedViews.emplace_back(page, current->PatientView(page, PageBytes));
        }
    }
    const auto viewFor = [&](std::uint64_t page) -> std::byte* {
        for (const auto& [at, view] : resolvedViews) {
            if (at == page) return view;
        }
        return nullptr;
    };
    MemoryCoreHold lock(mutex);
    if (written.NeedsHostSettle(firstPage, span)) return false;
    std::vector<ProtectionChange> changes;
    for (auto page = firstPage; page < end; page += PageBytes) {
        const auto state = pages.StateOf(page);
        if (state == PageState::GpuOwned) {
            openWithPreImage(page, viewFor(page));
            hostWritesOpened.fetch_add(1, std::memory_order_relaxed);
            continue;
        }
        if (state == PageState::CpuClean && pages.HandleWrite(page, changes)) hostWritesOpened.fetch_add(1, std::memory_order_relaxed);
#ifdef __linux__
        if (pages.OpeningForWrite(page)) GuestArena::GuestArenaAssistHostOpen_nid_no_patch(page, address, size);
#endif
    }
    if (!sharedPages.empty()) {
        for (const auto& change : changes) {
            for (auto at = change.address; at < change.address + change.size; at += PageBytes) keepSharedPreImage(at);
        }
    }
    protector.Apply(changes);
    InvalidateBusyCheckedIn(firstPage, span);
    writeFaultEpoch.fetch_add(1, std::memory_order_release);
    return true;
}

bool MemoryCore::TryPrepareHostWrite(std::uint64_t address, std::uint64_t size) {
    const auto note = [&](FastHostWrite kind) { fastHostWrites[static_cast<std::size_t>(kind)].fetch_add(1, std::memory_order_relaxed); };
    if (size == 0) return true;
    if (!lockFreeFaults() || written.MayNeedHostSettle(address, size)) {
        note(FastHostWrite::Locked);
        return false;
    }
    const auto end = address + size;
    const auto shared = [&](std::uint64_t page) { return isSharedPageFast(page); };
    const auto raced = [&](PageState state, std::uint64_t page) {
        if (state == PageState::CpuDirty && pages.OpeningForWrite(page) && !CoreMutex::HeldByThisThread()) {
            note(FastHostWrite::Raced);
            return true;
        }
        return false;
    };
    bool opens = false;
    bool anyTracked = false;
    for (auto page = address & ~(PageBytes - 1); page < end; page += PageBytes) {
        const auto state = pages.StateOf(page);
        if (state == PageState::GpuOwned || state == PageState::Arming) {
            note(FastHostWrite::GpuOwned);
            return false;
        }
        if (raced(state, page)) return false;
        if (state == PageState::Untracked || state == PageState::Reserved) continue;
        anyTracked = true;
        if (state != PageState::CpuClean) continue;
        if (shared(page)) {
            note(FastHostWrite::Shared);
            return false;
        }
        opens = true;
    }
    if (opens || anyTracked) {
        InvalidateBusyCheckedIn(address, size);
    }
    if (anyTracked) {
        writeFaultEpoch.fetch_add(1, std::memory_order_release);
    }
    Downgrades::WatchTouch("a host write", address, size);
    Events::Shared().NoteCpu(address, size, "host writes");
    if (!opens) {
        note(FastHostWrite::Ready);
        return true;
    }
    for (auto page = address & ~(PageBytes - 1); page < end; page += PageBytes) {
        for (int attempt = 0;; ++attempt) {
            const auto state = pages.StateOf(page);
            if (state == PageState::GpuOwned || state == PageState::Arming || attempt == 4) {
                note(state == PageState::GpuOwned ? FastHostWrite::GpuOwned : FastHostWrite::Raced);
                return false;
            }
            if (raced(state, page)) return false;
            if (state != PageState::CpuClean) break;
            if (shared(page)) {
                note(FastHostWrite::Shared);
                return false;
            }
            if (!pages.BeginWriteFault(page)) continue;
            struct FinishOpening {
                PageTable& pages;
                std::uint64_t page;
                bool opened = false;
                ~FinishOpening() { pages.EndWriteFault(page, opened); }
            } finish{pages, page};
            finish.opened = protector.Open(page, PageBytes);
            if (!finish.opened) return false;
            hostWritesOpened.fetch_add(1, std::memory_order_relaxed);
            break;
        }
    }
    InvalidateBusyCheckedIn(address, size);
    writeFaultEpoch.fetch_add(1, std::memory_order_release);
    note(FastHostWrite::Opened);
    return true;
}

void MemoryCore::NoteHostWriteBegin(std::uint64_t address, std::uint64_t size) {
    if (size == 0) return;
    const auto finished = cleaningsFinished.load(std::memory_order_seq_cst);
    const auto started = cleaningsStarted.load(std::memory_order_seq_cst);
    auto& open = openHostWrites();
    open.entries[open.next++ % OpenHostWrites::Entries] = {address, size, started == finished ? started : OpenHostWrites::Overlapped};
}

void MemoryCore::FinishHostWrite(std::uint64_t address, std::uint64_t size) {
    if (size == 0 || address + size < address || CoreMutex::HeldByThisThread()) return;
    auto& open = openHostWrites();
    auto began = OpenHostWrites::Overlapped;
    for (std::size_t back = 1; back <= OpenHostWrites::Entries; ++back) {
        auto& entry = open.entries[(open.next - back) % OpenHostWrites::Entries];
        if (entry.size != size || entry.address != address) continue;
        began = entry.cleanings;
        entry = {};
        break;
    }
    if (began != OpenHostWrites::Overlapped && cleaningsStarted.load(std::memory_order_seq_cst) == began) return;
    const auto firstPage = address & ~(PageBytes - 1);
    const auto end = address + size;
    bool tracked = false;
    bool reopens = false;
    for (auto page = firstPage; page < end && !reopens; page += PageBytes) {
        const auto state = pages.StateOf(page);
        tracked = tracked || state == PageState::CpuClean || state == PageState::CpuDirty;
        reopens = state == PageState::CpuClean || (state == PageState::CpuDirty && isSharedPageFast(page));
    }
    if (!tracked) return;
    if (reopens) {
        MemoryCoreHold lock(mutex);
        std::vector<ProtectionChange> changes;
        for (auto page = firstPage; page < end; page += PageBytes) {
            const auto state = pages.StateOf(page);
            if (state != PageState::CpuClean && state != PageState::CpuDirty) continue;
            const auto first = std::max(page, address) - page;
            const auto last = std::min(page + PageBytes, end) - page;
            if (first == 0u && last == PageBytes) {
                sharedPreImages.erase(page);
                landedInShared.erase(page);
            } else if (sharedPages.contains(page)) {
                keepSharedPreImage(page);
                landedInShared[page].emplace_back(first, last);
            }
            if (state == PageState::CpuClean) static_cast<void>(pages.HandleWrite(page, changes));
        }
        protector.Apply(changes);
        consumeEpoch.fetch_add(1, std::memory_order_release);
    }
    InvalidateBusyCheckedIn(firstPage, end - firstPage);
    writeFaultEpoch.fetch_add(1, std::memory_order_release);
    if (reopens) hostWritesReopened.fetch_add(1, std::memory_order_relaxed);
    Downgrades::WatchTouch("a host write finished after a consume", address, size);
    Events::Shared().NoteCpu(address, size, "host writes");
}

std::array<std::uint64_t, static_cast<std::size_t>(MemoryCore::FastHostWrite::Count)> MemoryCore::FastHostWriteCounts() const {
    std::array<std::uint64_t, static_cast<std::size_t>(FastHostWrite::Count)> counts{};
    for (std::size_t index = 0; index < counts.size(); ++index) counts[index] = fastHostWrites[index].load(std::memory_order_relaxed);
    return counts;
}

bool MemoryCore::OpenCleanForImport(std::uint64_t address, std::uint64_t size) {
    if (size == 0) return false;
    MemoryCoreHold lock(mutex);
    std::vector<ProtectionChange> changes;
    const auto end = address + size;
    for (auto page = address & ~(PageBytes - 1); page < end; page += PageBytes) {
        if (pages.StateOf(page) != PageState::CpuClean) continue;
        static_cast<void>(pages.HandleWrite(page, changes));
    }
    if (changes.empty()) return false;
    if (!sharedPages.empty()) {
        for (const auto& change : changes) {
            for (auto at = change.address; at < change.address + change.size; at += PageBytes) keepSharedPreImage(at);
        }
    }
    consumeEpoch.fetch_add(1, std::memory_order_release);
    writeFaultEpoch.fetch_add(1, std::memory_order_release);
    protector.Apply(changes);
    consumeEpoch.fetch_add(1, std::memory_order_release);
    writeFaultEpoch.fetch_add(1, std::memory_order_release);
    return true;
}

void MemoryCore::LandGpuWrite(std::uint64_t address, std::span<const std::byte> bytes, void* view, std::uint64_t serial) {
    if (bytes.empty()) return;
    Downgrades::WatchTouch("a GPU write landed from residency", address, bytes.size());
    if (view == nullptr) {
        if (auto* current = host.load(std::memory_order_acquire); current != nullptr) view = current->PatientView(address, bytes.size());
    }
    if (view != nullptr && view != reinterpret_cast<void*>(address)) {
        const auto generation = GuestAllocations::GuestAllocationsGeneration_nid_postfix();
        MemoryCoreHold lock(mutex);
        landGpuWriteThrough(address, static_cast<std::byte*>(view), bytes, serial, generation);
        landedBytes.fetch_add(bytes.size(), std::memory_order_relaxed);
        return;
    }
    MemoryCoreHold lock(mutex);
    std::vector<ProtectionChange> open;
    std::vector<ProtectionChange> close;
    const auto end = address + bytes.size();
    for (auto page = address & ~(PageBytes - 1); page < end; page += PageBytes) {
        const auto state = pages.StateOf(page);
        if (state == PageState::Untracked || state == PageState::Reserved) continue;
        open.push_back({page, PageBytes, Protection::ReadWrite});
        if (state == PageState::CpuClean || state == PageState::GpuOwned) {
            close.push_back({page, PageBytes, state == PageState::CpuClean ? Protection::ReadOnly : Protection::NoAccess});
        }
    }
    protector.Apply(open);
    landingCount.fetch_add(1u, std::memory_order_relaxed);
    landing = true;
    std::atomic_signal_fence(std::memory_order_seq_cst);
    std::memcpy(reinterpret_cast<void*>(address), bytes.data(), bytes.size());
    std::atomic_signal_fence(std::memory_order_seq_cst);
    landing = false;
    landingCount.fetch_sub(1u, std::memory_order_relaxed);
    protector.Apply(close);
    landedBytes.fetch_add(bytes.size(), std::memory_order_relaxed);
}

void MemoryCore::CollectWrites(std::uint64_t address, std::uint64_t size, PageTable::WrittenRun written, void* context) {
    std::lock_guard lock(collectMutex);
#ifdef _WIN32
    if (pages.HasWatchedIn(address, size)) {
        std::vector<DirtyRange> watchedRuns;
        {
            MemoryCoreHold memLock(mutex);
            const std::array<std::pair<std::uint64_t, std::uint64_t>, 1> span{{{address, size}}};
            watchedRuns = pages.WatchedRunsIn(span);
        }
        static FastTls<std::vector<void*>> pageBufTls;
        auto& pageBuf = pageBufTls.Get();
        for (const auto& run : watchedRuns) {
            const auto maxPages = static_cast<std::size_t>(run.size / PageBytes);
            if (maxPages == 0u) continue;
            if (pageBuf.size() < maxPages) pageBuf.resize(maxPages);
            std::size_t count = maxPages;
            if (!GuestArena::GuestArenaCoreWatchPoll_nid_no_patch(run.address, run.size, pageBuf.data(), &count, false)) {
                written(context, static_cast<std::uintptr_t>(run.address), static_cast<std::uintptr_t>(run.address + run.size));
                continue;
            }
            if (count == 0u) continue;
            std::sort(pageBuf.begin(), pageBuf.begin() + static_cast<std::ptrdiff_t>(count));
            std::uint64_t runBegin = 0;
            std::uint64_t runEnd = 0;
            for (std::size_t index = 0; index < count; ++index) {
                const auto pageAddr = reinterpret_cast<std::uintptr_t>(pageBuf[index]) & ~(PageBytes - 1u);
                if (runEnd == 0u) {
                    runBegin = pageAddr;
                    runEnd = pageAddr + PageBytes;
                } else if (pageAddr == runEnd) {
                    runEnd += PageBytes;
                } else if (pageAddr > runEnd) {
                    written(context, static_cast<std::uintptr_t>(runBegin), static_cast<std::uintptr_t>(runEnd));
                    runBegin = pageAddr;
                    runEnd = pageAddr + PageBytes;
                }
            }
            if (runEnd > runBegin) written(context, static_cast<std::uintptr_t>(runBegin), static_cast<std::uintptr_t>(runEnd));
        }
    }
#endif
    pages.Collect(address, size, written, context, [this](std::uint64_t page, bool proven) {
        std::uint64_t hash = 0;
        if (!Protector::Readable(page * PageBytes) || !tryPageHash(page, hash)) {
            unreadableHashes.fetch_add(1, std::memory_order_relaxed);
            return proven;
        }
        auto [entry, inserted] = collectHashes.try_emplace(page, hash);
        if (proven || (!inserted && entry->second != hash)) {
            entry->second = hash;
            return true;
        }
        return false;
    });
}

std::vector<DirtyRange> MemoryCore::NoteDriverWrite(std::uint64_t address, std::uint64_t size, std::uint64_t storedAddress, std::uint64_t storedSize) {
    std::vector<DirtyRange> cpuBytes;
    if (size == 0) return cpuBytes;
    std::vector<std::uint64_t> settledDirty;
    std::vector<std::uint64_t> reopened;
    std::vector<std::pair<std::uint64_t, std::uint64_t>> notCpu;
    if (storedSize != 0) notCpu.emplace_back(storedAddress, storedAddress + storedSize);
    MemoryCoreHold lock(mutex);
    std::vector<DirtyRange> watchedRanges;
    std::vector<ProtectionChange> fallbackRearm;
    if (pages.HasWatchedIn(address, size)) {
        const std::array<std::pair<std::uint64_t, std::uint64_t>, 1> span{{{address, size}}};
        pollWatchedRuns(pages.WatchedRunsIn(span), watchedRanges, fallbackRearm);
    }
    if (written.Any(address, size)) {
        for (const auto& range : written.In(address, size)) notCpu.emplace_back(range.begin, range.end);
        written.Discard(address, size);
        for (auto page = address & ~(PageBytes - 1); page < address + size; page += PageBytes) {
            if (pages.StateOf(page) != PageState::GpuOwned) continue;
            openWithPreImage(page);
            reopened.push_back(page / PageBytes);
        }
    }
    auto deviceChanges = pages.MarkDeviceWritten(address, size, &settledDirty);
    tryPromoteToWatch(deviceChanges);
    if (!fallbackRearm.empty()) {
        for (const auto& change : fallbackRearm) {
            const auto stop = change.address + change.size;
            for (auto page = change.address & ~(PageBytes - 1u); page < stop; page += PageBytes) {
                if (pages.StateOf(page) == PageState::CpuClean) deviceChanges.push_back({page, PageBytes, change.protection});
            }
        }
    }
    protector.Apply(deviceChanges);
    driverPagesSettled.fetch_add((size + PageBytes - 1) / PageBytes, std::memory_order_relaxed);
    if (!watchedRanges.empty()) {
        for (const auto& range : watchedRanges) {
            const auto stop = range.address + range.size;
            for (auto page = range.address & ~(PageBytes - 1u); page < stop; page += PageBytes) {
                settledDirty.push_back(page / PageBytes);
            }
        }
        std::ranges::sort(settledDirty);
        settledDirty.erase(std::unique(settledDirty.begin(), settledDirty.end()), settledDirty.end());
    }
    if (settledDirty.empty()) return cpuBytes;
    std::ranges::sort(notCpu);
    for (const auto page : settledDirty) {
        if (std::ranges::find(reopened, page) != reopened.end()) continue;
        driverDirtyPages.fetch_add(1, std::memory_order_relaxed);
        auto cursor = page * PageBytes;
        const auto end = cursor + PageBytes;
        for (const auto& [from, to] : notCpu) {
            if (to <= cursor || from >= end) continue;
            if (from > cursor) cpuBytes.push_back({cursor, from - cursor});
            cursor = std::max(cursor, to);
            if (cursor >= end) break;
        }
        if (cursor < end) cpuBytes.push_back({cursor, end - cursor});
    }
    return cpuBytes;
}

MemoryCoreCounts MemoryCore::Counts() const {
    MemoryCoreCounts counts;
    counts.writesOpened = writesOpened.load(std::memory_order_relaxed);
    counts.hostWritesOpened = hostWritesOpened.load(std::memory_order_relaxed);
    counts.gpuOwnedFaults = gpuOwnedFaults.load(std::memory_order_relaxed);
    counts.foreignFaults = foreignFaults.load(std::memory_order_relaxed);
    counts.staleFaults = staleFaults.load(std::memory_order_relaxed);
    counts.faultCalls = faultCalls.load(std::memory_order_relaxed);
    counts.faultNanoseconds = faultNanoseconds.load(std::memory_order_relaxed);
    counts.faultLockNanoseconds = faultLockNanoseconds.load(std::memory_order_relaxed);
    counts.faultTableNanoseconds = faultTableNanoseconds.load(std::memory_order_relaxed);
    counts.faultProtectNanoseconds = faultProtectNanoseconds.load(std::memory_order_relaxed);
    counts.lockFreeWrites = lockFreeWrites.load(std::memory_order_relaxed);
    counts.aheadLandedPages = aheadLandedPages.load(std::memory_order_relaxed);
    counts.aheadReowned = aheadReowned.load(std::memory_order_relaxed);
    counts.quietRetakes = quietRetakes.load(std::memory_order_relaxed);
    counts.landedBytes = landedBytes.load(std::memory_order_relaxed);
    counts.driverPagesSettled = driverPagesSettled.load(std::memory_order_relaxed);
    counts.driverDirtyPages = driverDirtyPages.load(std::memory_order_relaxed);
    counts.rearmedChanged = rearmedChanged.load(std::memory_order_relaxed);
    counts.ownedPages = ownedPages.load(std::memory_order_relaxed);
    counts.openBytes = openBytes.load(std::memory_order_relaxed);
    counts.faultsParked = faultsParked.load(std::memory_order_relaxed);
    counts.faultsBypassed = faultsBypassed.load(std::memory_order_relaxed);
    counts.faultsResolved = faultsResolved.load(std::memory_order_relaxed);
    counts.faultsOpenedStale = faultsOpenedStale.load(std::memory_order_relaxed);
    counts.readAheadPages = readAheadPages.load(std::memory_order_relaxed);
    counts.ownedLandedBytes = ownedLandedBytes.load(std::memory_order_relaxed);
    counts.parkNanoseconds = parkNanoseconds.load(std::memory_order_relaxed);
    counts.resolveWaits = resolveWaits.load(std::memory_order_relaxed);
    counts.resolveWaitNanoseconds = resolveWaitNanoseconds.load(std::memory_order_relaxed);
    counts.resolveReadNanoseconds = resolveReadNanoseconds.load(std::memory_order_relaxed);
    counts.resolveReadPages = resolveReadPages.load(std::memory_order_relaxed);
    counts.diffLandedBytes = diffLandedBytes.load(std::memory_order_relaxed);
    counts.diffUnchangedBytes = diffUnchangedBytes.load(std::memory_order_relaxed);
    counts.flushes = flushes.load(std::memory_order_relaxed);
    counts.flushPendingBytes = flushPendingBytes.load(std::memory_order_relaxed);
    counts.hotLandedPages = hotLandedPages.load(std::memory_order_relaxed);
    counts.preImages = preImageCount.load(std::memory_order_relaxed);
    counts.unviewedBytes = unviewedBytes.load(std::memory_order_relaxed);
    counts.unreadableHashes = unreadableHashes.load(std::memory_order_relaxed);
    counts.gpuOnlyBytes = gpuOnlyBytes.load(std::memory_order_relaxed);
    counts.bypassLanded = bypassLanded.load(std::memory_order_relaxed);
    counts.smallReads = smallReads.load(std::memory_order_relaxed);
    counts.imageFaults = imageFaults.load(std::memory_order_relaxed);
    counts.imageWriteFaults = imageWriteFaults.load(std::memory_order_relaxed);
    counts.smallReadBytes = smallReadBytes.load(std::memory_order_relaxed);
    counts.pieceWrites = pieceWrites.load(std::memory_order_relaxed);
    counts.quietOwnedTakes = quietOwnedTakes.load(std::memory_order_relaxed);
    counts.quietConsumes = quietConsumes.load(std::memory_order_relaxed);
    counts.ownedUnviewedBytes = ownedUnviewedBytes.load(std::memory_order_relaxed);
    counts.diffChainedBytes = diffChainedBytes.load(std::memory_order_relaxed);
    counts.diffForeignBytes = diffForeignBytes.load(std::memory_order_relaxed);
    counts.unchangedFaults = unchangedFaults.load(std::memory_order_relaxed);
    counts.unchangedOpenPromotions = unchangedOpenPromotions.load(std::memory_order_relaxed);
    counts.unchangedOpenRevocations = unchangedOpenRevocations.load(std::memory_order_relaxed);
    counts.unwrittenOwnedReads = unwrittenOwnedReads.load(std::memory_order_relaxed);
    return counts;
}

}
