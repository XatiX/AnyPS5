#ifndef CORE_LIBS_PRX_LIBSCEAGCDRIVER_UNIFIED_SRC_MEMORYCORE_SHARED_HPP
#define CORE_LIBS_PRX_LIBSCEAGCDRIVER_UNIFIED_SRC_MEMORYCORE_SHARED_HPP

#include "prx/libSceAgcDriver/Unified/include/MemoryCore.hpp"
#include "prx/libSceAgcDriver/Unified/src/MemoryCore/ComparedPages.hpp"
#include "prx/libSceAgcDriver/Unified/include/RouteMemory.hpp"
#include "prx/libSceAgcDriver/Unified/include/Downgrades.hpp"
#include "prx/libSceAgcDriver/Unified/include/Events.hpp"
#include "prx/libSceAgcDriver/Unified/include/FaultSites.hpp"
#include "prx/libSceAgcDriver/Unified/include/PageHash.hpp"
#include "prx/libSceAgcDriver/Unified/include/ReadbackAhead.hpp"
#include "prx/libSceAgcDriver/Unified/include/TickClock.hpp"
#include "prx/libSceAgcDriver/Unified/include/Waits.hpp"
#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#endif
#ifndef _WIN32
#include "prx/libkernel/System/include/RaiseHold.hpp"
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
#include <optional>
#include <shared_mutex>
#include <span>
#include <string_view>
#include <type_traits>
#include <unordered_map>
#include <vector>
#include "prx/libc/include/FailureReport.hpp"
#include "prx/libc/include/GuestAllocations.hpp"
#include "prx/libc/include/GuestArena.hpp"
#ifdef __linux__
#include "prx/libc/include/General.hpp"
#endif

namespace AgcDriver::Unified {

class HelperCrew;
HelperCrew& MemoryCoreCheckCrew();

class RaisesHeld {
public:
#ifdef _WIN32
    RaisesHeld() {}
    ~RaisesHeld() {}
#else
    RaisesHeld() { KernelHoldRaises_nid_no_patch(); }
    ~RaisesHeld() { KernelReleaseRaises_nid_no_patch(); }
#endif
    RaisesHeld(const RaisesHeld&) = delete;
    RaisesHeld& operator=(const RaisesHeld&) = delete;
};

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

bool probesBeforeGuardedHash() {
#if defined(_WIN32) || defined(__linux__)
    return false;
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

}

}

#endif
