#include "prx/libSceAgcDriver/Unified/include/Waits.hpp"
#include "prx/libSceAgcDriver/Unified/include/TickClock.hpp"
#include <array>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <thread>
#if defined(__x86_64__) || defined(_M_X64) || defined(__i386__) || defined(_M_IX86)
#include <immintrin.h>
#endif
#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#elif defined(__linux__)
#include <cerrno>
#include <climits>
#include <linux/futex.h>
#include <sys/syscall.h>
#include <unistd.h>
#endif

namespace AgcDriver::Unified::Waits {

namespace {

constexpr std::size_t KindCount = static_cast<std::size_t>(Kind::Count);
constexpr std::size_t TimedCount = static_cast<std::size_t>(Timed::Count);

struct alignas(64) Counters {
    std::atomic<std::uint64_t> sleeps{0};
    std::atomic<std::uint64_t> wakes{0};
    std::atomic<std::uint64_t> spinHits{0};
    std::atomic<std::uint64_t> timeouts{0};
    std::atomic<std::uint64_t> samples{0};
    std::atomic<std::uint64_t> latencyNanoseconds{0};
    std::atomic<std::uint64_t> asleepNanoseconds{0};
    std::atomic<std::int64_t> stamp{0};
};

std::array<Counters, KindCount>& counters() {
    static auto* held = new std::array<Counters, KindCount>();
    return *held;
}

std::array<std::atomic<std::uint64_t>, TimedCount>& timedCounts() {
    static auto* held = new std::array<std::atomic<std::uint64_t>, TimedCount>();
    return *held;
}

std::atomic<int> forced{-1};

bool fromEnvironment() {
    static const bool on = [] {
        const char* value = std::getenv("APS5_RECODE_BLOCKING_WAITS");
        return value == nullptr || *value == '\0' || std::strcmp(value, "0") != 0;
    }();
    return on;
}

struct Census {
    std::mutex mutex;
    std::array<Counts, KindCount> seen{};
    std::array<std::uint64_t, TimedCount> timedSeen{};
    std::int64_t since = 0;
};

Census& census() {
    static auto* held = new Census();
    return *held;
}

Counters& of(Kind kind) {
    return counters()[static_cast<std::size_t>(kind)];
}

constexpr std::array<const char*, KindCount> KindNames{"encoder", "encoder room", "record", "lane", "lane room"};
constexpr std::array<const char*, TimedCount> TimedNames{"guest label", "parked submit", "lock busy", "no timeline", "safety"};

}

bool Enabled() {
    const int value = forced.load(std::memory_order_relaxed);
    if (value >= 0) return value != 0;
    return fromEnvironment();
}

void SetEnabled(bool enabled) {
    forced.store(enabled ? 1 : 0, std::memory_order_relaxed);
}

bool FutexEnabled() {
    static const bool on = [] {
        const char* value = std::getenv("APS5_RECODE_FUTEX_WAITS");
        return value == nullptr || *value == '\0' || std::strcmp(value, "0") != 0;
    }();
    return on;
}

#ifdef _WIN32
namespace {

struct WaitApi {
    using WaitFn = BOOL(WINAPI*)(volatile void*, void*, std::size_t, DWORD);
    using WakeFn = void(WINAPI*)(void*);
    WaitFn wait = nullptr;
    WakeFn wakeOne = nullptr;
    WakeFn wakeAll = nullptr;

    WaitApi() noexcept {
        HMODULE module = LoadLibraryW(L"api-ms-win-core-synch-l1-2-0.dll");
        if (module == nullptr) return;
        wait = reinterpret_cast<WaitFn>(GetProcAddress(module, "WaitOnAddress"));
        wakeOne = reinterpret_cast<WakeFn>(GetProcAddress(module, "WakeByAddressSingle"));
        wakeAll = reinterpret_cast<WakeFn>(GetProcAddress(module, "WakeByAddressAll"));
    }
};

const WaitApi& waitApi() noexcept {
    static const WaitApi api;
    return api;
}

}
#endif

namespace {

template <typename T>
void atomicWaitImpl(const std::atomic<T>& value, T expected) {
    if (FutexEnabled()) {
#ifdef _WIN32
        const auto& api = waitApi();
        if (api.wait != nullptr) {
            auto* address = const_cast<std::atomic<T>*>(&value);
            if (value.load(std::memory_order_seq_cst) == expected) {
                api.wait(address, &expected, sizeof(expected), INFINITE);
            }
            return;
        }
#elif defined(__linux__)
        auto* address = reinterpret_cast<std::uint32_t*>(const_cast<std::atomic<T>*>(&value));
        const auto low = static_cast<std::uint32_t>(expected);
        while (value.load(std::memory_order_seq_cst) == expected) {
            const long result = syscall(SYS_futex, address, FUTEX_WAIT_PRIVATE, low, nullptr, nullptr, 0);
            if (result == 0 || errno != EAGAIN) break;
        }
        return;
#endif
    }
    value.wait(expected, std::memory_order_seq_cst);
}

template <typename T>
void atomicWakeOneImpl(std::atomic<T>& value) {
    if (FutexEnabled()) {
#ifdef _WIN32
        const auto& api = waitApi();
        if (api.wakeOne != nullptr) {
            api.wakeOne(&value);
            return;
        }
#elif defined(__linux__)
        syscall(SYS_futex, reinterpret_cast<std::uint32_t*>(&value), FUTEX_WAKE_PRIVATE, 1, nullptr, nullptr, 0);
        return;
#endif
    }
    value.notify_one();
}

template <typename T>
void atomicWakeAllImpl(std::atomic<T>& value) {
    if (FutexEnabled()) {
#ifdef _WIN32
        const auto& api = waitApi();
        if (api.wakeAll != nullptr) {
            api.wakeAll(&value);
            return;
        }
#elif defined(__linux__)
        syscall(SYS_futex, reinterpret_cast<std::uint32_t*>(&value), FUTEX_WAKE_PRIVATE, INT_MAX, nullptr, nullptr, 0);
        return;
#endif
    }
    value.notify_all();
}

}

void AtomicWait(const std::atomic<std::uint64_t>& value, std::uint64_t expected) {
    atomicWaitImpl(value, expected);
}

void AtomicWait(const std::atomic<std::uint32_t>& value, std::uint32_t expected) {
    atomicWaitImpl(value, expected);
}

void AtomicWakeOne(std::atomic<std::uint64_t>& value) {
    atomicWakeOneImpl(value);
}

void AtomicWakeOne(std::atomic<std::uint32_t>& value) {
    atomicWakeOneImpl(value);
}

void AtomicWakeAll(std::atomic<std::uint64_t>& value) {
    atomicWakeAllImpl(value);
}

void AtomicWakeAll(std::atomic<std::uint32_t>& value) {
    atomicWakeAllImpl(value);
}

std::int64_t Now() {
    return TickClock::now().time_since_epoch().count();
}

void Pause() {
#if defined(__x86_64__) || defined(_M_X64) || defined(__i386__) || defined(_M_IX86)
    _mm_pause();
#else
    std::this_thread::yield();
#endif
}

void NoteSpinHit(Kind kind) {
    of(kind).spinHits.fetch_add(1, std::memory_order_relaxed);
}

void NoteWake(Kind kind) {
    auto& held = of(kind);
    held.wakes.fetch_add(1, std::memory_order_relaxed);
    held.stamp.store(Now(), std::memory_order_relaxed);
}

void NoteSleep(Kind kind, std::int64_t sleptAt, bool timedOut) {
    auto& held = of(kind);
    const auto now = Now();
    held.sleeps.fetch_add(1, std::memory_order_relaxed);
    if (now > sleptAt) held.asleepNanoseconds.fetch_add(static_cast<std::uint64_t>(now - sleptAt), std::memory_order_relaxed);
    if (timedOut) {
        held.timeouts.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    const auto stamp = held.stamp.load(std::memory_order_relaxed);
    if (stamp < sleptAt || stamp > now) return;
    held.samples.fetch_add(1, std::memory_order_relaxed);
    held.latencyNanoseconds.fetch_add(static_cast<std::uint64_t>(now - stamp), std::memory_order_relaxed);
}

void NoteTimed(Timed reason) {
    timedCounts()[static_cast<std::size_t>(reason)].fetch_add(1, std::memory_order_relaxed);
}

Counts Total(Kind kind) {
    const auto& held = of(kind);
    Counts counts;
    counts.sleeps = held.sleeps.load(std::memory_order_relaxed);
    counts.wakes = held.wakes.load(std::memory_order_relaxed);
    counts.spinHits = held.spinHits.load(std::memory_order_relaxed);
    counts.timeouts = held.timeouts.load(std::memory_order_relaxed);
    counts.samples = held.samples.load(std::memory_order_relaxed);
    counts.latencyNanoseconds = held.latencyNanoseconds.load(std::memory_order_relaxed);
    counts.asleepNanoseconds = held.asleepNanoseconds.load(std::memory_order_relaxed);
    return counts;
}

std::uint64_t TimedTotal(Timed reason) {
    return timedCounts()[static_cast<std::size_t>(reason)].load(std::memory_order_relaxed);
}

std::string CensusLine() {
    auto& state = census();
    std::lock_guard lock(state.mutex);
    const auto now = Now();
    const double seconds = state.since != 0 && now > state.since ? static_cast<double>(now - state.since) / 1e9 : 0.0;
    state.since = now;
    char text[2048];
    int used = std::snprintf(text, sizeof(text), "[recode-waits] %.1f s:", seconds);
    for (std::size_t index = 0; index < KindCount && used > 0 && static_cast<std::size_t>(used) < sizeof(text); ++index) {
        const auto total = Total(static_cast<Kind>(index));
        auto& seen = state.seen[index];
        const auto sleeps = total.sleeps - seen.sleeps;
        const auto samples = total.samples - seen.samples;
        const auto latency = total.latencyNanoseconds - seen.latencyNanoseconds;
        used += std::snprintf(text + used, sizeof(text) - static_cast<std::size_t>(used), "%s %s: sleeps %llu, wakes %llu, spins that found work %llu, timeouts %llu, wake latency %.1f us mean of %llu, asleep %.0f ms", index == 0 ? "" : ";", KindNames[index], static_cast<unsigned long long>(sleeps), static_cast<unsigned long long>(total.wakes - seen.wakes), static_cast<unsigned long long>(total.spinHits - seen.spinHits), static_cast<unsigned long long>(total.timeouts - seen.timeouts), samples != 0u ? static_cast<double>(latency) / 1e3 / static_cast<double>(samples) : 0.0, static_cast<unsigned long long>(samples), static_cast<double>(total.asleepNanoseconds - seen.asleepNanoseconds) / 1e6);
        seen = total;
    }
    for (std::size_t index = 0; index < TimedCount && used > 0 && static_cast<std::size_t>(used) < sizeof(text); ++index) {
        const auto total = TimedTotal(static_cast<Timed>(index));
        used += std::snprintf(text + used, sizeof(text) - static_cast<std::size_t>(used), "%s %s %llu", index == 0 ? "; record timed waits:" : ",", TimedNames[index], static_cast<unsigned long long>(total - state.timedSeen[index]));
        state.timedSeen[index] = total;
    }
    return text;
}

}
