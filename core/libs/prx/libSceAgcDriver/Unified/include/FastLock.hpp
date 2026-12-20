#ifndef CORE_LIBS_PRX_LIBSCEAGCDRIVER_UNIFIED_INCLUDE_FASTLOCK_HPP
#define CORE_LIBS_PRX_LIBSCEAGCDRIVER_UNIFIED_INCLUDE_FASTLOCK_HPP

#include <chrono>
#include <cstdint>
#include <mutex>
#ifndef _WIN32
#include <condition_variable>
#include <shared_mutex>
#endif

namespace AgcDriver::Unified {

class SrwCondVar;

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
    friend class SrwCondVar;
    void* state = nullptr;
#else
    void lock() { mutex.lock(); }
    [[nodiscard]] bool try_lock() { return mutex.try_lock(); }
    void unlock() { mutex.unlock(); }
    void lock_shared() { mutex.lock_shared(); }
    [[nodiscard]] bool try_lock_shared() { return mutex.try_lock_shared(); }
    void unlock_shared() { mutex.unlock_shared(); }

private:
    friend class SrwCondVar;
    std::shared_mutex mutex;
#endif
};

class SrwCondVar {
public:
    SrwCondVar() noexcept = default;
    SrwCondVar(const SrwCondVar&) = delete;
    SrwCondVar& operator=(const SrwCondVar&) = delete;

#ifdef _WIN32
    void notify_one() noexcept;
    void notify_all() noexcept;

    template <typename Pred>
    void wait(std::unique_lock<SrwMutex>& lock, Pred pred) {
        while (!pred()) waitInfinite(*lock.mutex());
    }

    template <typename Rep, typename Period, typename Pred>
    bool wait_for(std::unique_lock<SrwMutex>& lock, const std::chrono::duration<Rep, Period>& relTime, Pred pred) {
        if (pred()) return true;
        if (relTime <= std::chrono::duration<Rep, Period>::zero()) return pred();
        if (relTime >= std::chrono::hours(24 * 365)) {
            wait(lock, std::move(pred));
            return true;
        }
        const auto deadline = std::chrono::steady_clock::now() + relTime;
        while (!pred()) {
            const auto now = std::chrono::steady_clock::now();
            if (now >= deadline) return pred();
            const auto remMs = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now + std::chrono::microseconds(999)).count();
            const auto clamped = remMs <= 0 ? 1u : (remMs > 0x7fffffffll ? 0x7fffffffu : static_cast<std::uint32_t>(remMs));
            waitMs(*lock.mutex(), clamped);
        }
        return true;
    }

private:
    void waitInfinite(SrwMutex& mutex) noexcept;
    void waitMs(SrwMutex& mutex, std::uint32_t milliseconds) noexcept;
    void* state = nullptr;
#else
    void notify_one() noexcept { cv.notify_one(); }
    void notify_all() noexcept { cv.notify_all(); }

    template <typename Pred>
    void wait(std::unique_lock<SrwMutex>& lock, Pred pred) {
        cv.wait(lock, std::move(pred));
    }

    template <typename Rep, typename Period, typename Pred>
    bool wait_for(std::unique_lock<SrwMutex>& lock, const std::chrono::duration<Rep, Period>& relTime, Pred pred) {
        return cv.wait_for(lock, relTime, std::move(pred));
    }

private:
    std::condition_variable_any cv;
#endif
};

[[nodiscard]] std::uint32_t CurrentThreadIdFast() noexcept;

}

#endif
