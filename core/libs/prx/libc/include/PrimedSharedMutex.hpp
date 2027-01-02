#ifndef CORE_LIBS_PRX_LIBC_INCLUDE_PRIMEDSHAREDMUTEX_HPP
#define CORE_LIBS_PRX_LIBC_INCLUDE_PRIMEDSHAREDMUTEX_HPP

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

class PrimedSharedMutex {
public:
    constexpr PrimedSharedMutex() noexcept = default;
    PrimedSharedMutex(const PrimedSharedMutex&) = delete;
    PrimedSharedMutex& operator=(const PrimedSharedMutex&) = delete;

    void lock() noexcept { AcquireSRWLockExclusive(&native); }
    [[nodiscard]] bool try_lock() noexcept { return TryAcquireSRWLockExclusive(&native) != 0; }
    void unlock() noexcept { ReleaseSRWLockExclusive(&native); }
    void lock_shared() noexcept { AcquireSRWLockShared(&native); }
    [[nodiscard]] bool try_lock_shared() noexcept { return TryAcquireSRWLockShared(&native) != 0; }
    void unlock_shared() noexcept { ReleaseSRWLockShared(&native); }

private:
    SRWLOCK native = SRWLOCK_INIT;
};
#else
#include <shared_mutex>

class PrimedSharedMutex : public std::shared_mutex {
public:
    PrimedSharedMutex() {
        lock();
        unlock();
    }
};
#endif

#endif
