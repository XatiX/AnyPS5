#ifndef CORE_LIBS_PRX_LIBSCEAGCDRIVER_UNIFIED_INCLUDE_FASTLOCK_HPP
#define CORE_LIBS_PRX_LIBSCEAGCDRIVER_UNIFIED_INCLUDE_FASTLOCK_HPP

#include <cstdint>
#ifndef _WIN32
#include <shared_mutex>
#endif

namespace AgcDriver::Unified {

class SrwMutex {
public:
    SrwMutex() noexcept = default;
    SrwMutex(const SrwMutex&) = delete;
    SrwMutex& operator=(const SrwMutex&) = delete;

#ifdef _WIN32
    void lock() noexcept;
    [[nodiscard]] bool try_lock() noexcept;
    void unlock() noexcept;
    void lock_shared() noexcept;
    [[nodiscard]] bool try_lock_shared() noexcept;
    void unlock_shared() noexcept;

private:
    void* state = nullptr;
#else
    void lock() { mutex.lock(); }
    [[nodiscard]] bool try_lock() { return mutex.try_lock(); }
    void unlock() { mutex.unlock(); }
    void lock_shared() { mutex.lock_shared(); }
    [[nodiscard]] bool try_lock_shared() { return mutex.try_lock_shared(); }
    void unlock_shared() { mutex.unlock_shared(); }

private:
    std::shared_mutex mutex;
#endif
};

[[nodiscard]] std::uint32_t CurrentThreadIdFast() noexcept;

}

#endif
