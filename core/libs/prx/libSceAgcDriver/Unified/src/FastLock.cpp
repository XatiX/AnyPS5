#include "prx/libSceAgcDriver/Unified/include/FastLock.hpp"
#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#else
#include <atomic>
#endif

namespace AgcDriver::Unified {

#ifdef _WIN32
static_assert(sizeof(SRWLOCK) == sizeof(void*));
static_assert(alignof(SRWLOCK) == alignof(void*));

void SrwMutex::lock() noexcept {
    AcquireSRWLockExclusive(reinterpret_cast<PSRWLOCK>(&state));
}

bool SrwMutex::try_lock() noexcept {
    return TryAcquireSRWLockExclusive(reinterpret_cast<PSRWLOCK>(&state)) != 0;
}

void SrwMutex::unlock() noexcept {
    ReleaseSRWLockExclusive(reinterpret_cast<PSRWLOCK>(&state));
}

void SrwMutex::lock_shared() noexcept {
    AcquireSRWLockShared(reinterpret_cast<PSRWLOCK>(&state));
}

bool SrwMutex::try_lock_shared() noexcept {
    return TryAcquireSRWLockShared(reinterpret_cast<PSRWLOCK>(&state)) != 0;
}

void SrwMutex::unlock_shared() noexcept {
    ReleaseSRWLockShared(reinterpret_cast<PSRWLOCK>(&state));
}

std::uint32_t CurrentThreadIdFast() noexcept {
    return static_cast<std::uint32_t>(GetCurrentThreadId());
}
#else
std::uint32_t CurrentThreadIdFast() noexcept {
    static std::atomic<std::uint32_t> next{1u};
    static thread_local const std::uint32_t cached = next.fetch_add(1u, std::memory_order_relaxed);
    return cached;
}
#endif

}
