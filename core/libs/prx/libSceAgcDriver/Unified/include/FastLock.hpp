#ifndef CORE_LIBS_PRX_LIBSCEAGCDRIVER_UNIFIED_INCLUDE_FASTLOCK_HPP
#define CORE_LIBS_PRX_LIBSCEAGCDRIVER_UNIFIED_INCLUDE_FASTLOCK_HPP

#include <atomic>
#include <chrono>
#include <cstddef>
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

#if defined(_WIN32) && defined(__x86_64__) && defined(__GNUC__)
inline std::uint32_t CurrentThreadIdFast() noexcept {
    std::uint32_t tid = 0;
    __asm__("movl %%gs:0x48, %0" : "=r"(tid));
    return tid;
}
#else
[[nodiscard]] std::uint32_t CurrentThreadIdFast() noexcept;
#endif

namespace Detail {

inline constexpr std::size_t MaxFastTlsScalars = 64;
inline constexpr std::size_t MaxFastTlsObjects = 128;

struct FastTlsObject {
    void* ptr = nullptr;
    void (*destroy)(void*) = nullptr;
};

struct FastTlsBlock {
    std::uint64_t scalars[MaxFastTlsScalars]{};
    FastTlsObject objects[MaxFastTlsObjects]{};
};

[[nodiscard]] std::uint32_t AllocateFastTlsScalar() noexcept;
[[nodiscard]] std::uint32_t AllocateFastTlsObject() noexcept;

#ifdef _WIN32
inline constexpr std::uint32_t FastTlsUnset = 0xffffffffu;
inline constexpr std::uint32_t FastTlsFailed = 0xfffffffeu;
inline constexpr std::uint32_t FastTlsDirectLimit = 64u;
inline constexpr std::uintptr_t FastTlsDirectOffset = 0x1480u;
inline constexpr std::uintptr_t FastTlsExpansionOffset = 0x1780u;

extern std::atomic<std::uint32_t> fastTlsSlot;
[[nodiscard]] FastTlsBlock* SlowFastTlsBlock() noexcept;

inline FastTlsBlock* CurrentFastTlsBlock() noexcept {
#if defined(__x86_64__) && defined(__GNUC__)
    const auto slot = fastTlsSlot.load(std::memory_order_relaxed);
    if (slot < FastTlsDirectLimit) {
        std::uintptr_t raw = 0;
        __asm__ __volatile__("movq %%gs:(%1), %0" : "=r"(raw) : "r"(FastTlsDirectOffset + static_cast<std::uintptr_t>(slot) * sizeof(void*)) : "memory");
        if (raw > 1u) return reinterpret_cast<FastTlsBlock*>(raw);
    } else if (slot < FastTlsFailed) {
        std::uintptr_t expRaw = 0;
        __asm__ __volatile__("movq %%gs:(%1), %0" : "=r"(expRaw) : "r"(FastTlsExpansionOffset) : "memory");
        if (expRaw != 0u) {
            const auto raw = reinterpret_cast<const std::uintptr_t*>(expRaw)[slot - FastTlsDirectLimit];
            if (raw > 1u) return reinterpret_cast<FastTlsBlock*>(raw);
        }
    }
#endif
    return SlowFastTlsBlock();
}
#else
[[nodiscard]] FastTlsBlock* CurrentFastTlsBlock() noexcept;
#endif

[[nodiscard]] FastTlsBlock& FallbackFastTlsBlock() noexcept;

}

class FastTlsScalar {
public:
    FastTlsScalar() noexcept : slot(Detail::AllocateFastTlsScalar()) {}
    FastTlsScalar(const FastTlsScalar&) = delete;
    FastTlsScalar& operator=(const FastTlsScalar&) = delete;

    [[nodiscard]] std::uint64_t& Get() const noexcept {
        if (slot < Detail::MaxFastTlsScalars) {
            if (auto* block = Detail::CurrentFastTlsBlock()) return block->scalars[slot];
            return Detail::FallbackFastTlsBlock().scalars[slot];
        }
        return Detail::FallbackFastTlsBlock().scalars[0];
    }

private:
    std::uint32_t slot;
};

template <typename T>
class FastTls {
public:
    FastTls() noexcept : slot(Detail::AllocateFastTlsObject()) {}
    FastTls(const FastTls&) = delete;
    FastTls& operator=(const FastTls&) = delete;

    [[nodiscard]] T& Get() const {
        if (slot < Detail::MaxFastTlsObjects) {
            auto* block = Detail::CurrentFastTlsBlock();
            if (block == nullptr) block = &Detail::FallbackFastTlsBlock();
            auto& entry = block->objects[slot];
            if (entry.ptr == nullptr) {
                entry.ptr = new T();
                entry.destroy = [](void* ptr) { delete static_cast<T*>(ptr); };
            }
            return *static_cast<T*>(entry.ptr);
        }
        thread_local T overflow{};
        return overflow;
    }

private:
    std::uint32_t slot;
};

}

#endif
