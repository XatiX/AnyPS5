#include "prx/libSceAgcDriver/Unified/include/FastLock.hpp"
#include <cstdlib>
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

namespace Detail {

namespace {

std::atomic<std::uint32_t> nextFastTlsScalar{0u};
std::atomic<std::uint32_t> nextFastTlsObject{0u};

void DestroyFastTlsBlock(FastTlsBlock& block) noexcept {
    for (std::size_t index = MaxFastTlsObjects; index > 0u; --index) {
        auto& entry = block.objects[index - 1u];
        void* ptr = entry.ptr;
        auto* destroy = entry.destroy;
        entry.ptr = nullptr;
        entry.destroy = nullptr;
        if (ptr != nullptr && destroy != nullptr) destroy(ptr);
    }
}

struct FallbackBlockOwner {
    FastTlsBlock block{};
    ~FallbackBlockOwner() { DestroyFastTlsBlock(block); }
};

#ifdef _WIN32
FastTlsBlock* const ClosedFastTls = reinterpret_cast<FastTlsBlock*>(std::uintptr_t{1});
std::atomic<DWORD> fastFlsSlot{FLS_OUT_OF_INDEXES};

void WINAPI FastTlsThreadEnded(void* data) {
    auto* block = static_cast<FastTlsBlock*>(data);
    if (block == nullptr || block == ClosedFastTls) return;
    const auto slot = fastTlsSlot.load(std::memory_order_acquire);
    if (slot < FastTlsFailed) TlsSetValue(slot, ClosedFastTls);
    DestroyFastTlsBlock(*block);
    std::free(block);
}

SRWLOCK fastTlsInitLock = SRWLOCK_INIT;

DWORD EnsureFastTlsSlot() noexcept {
    auto slot = fastTlsSlot.load(std::memory_order_acquire);
    if (slot != FastTlsUnset) return slot;
    const DWORD error = GetLastError();
    AcquireSRWLockExclusive(&fastTlsInitLock);
    slot = fastTlsSlot.load(std::memory_order_relaxed);
    if (slot == FastTlsUnset) {
        const DWORD fls = FlsAlloc(FastTlsThreadEnded);
        DWORD tls = fls == FLS_OUT_OF_INDEXES ? TLS_OUT_OF_INDEXES : TlsAlloc();
        if (tls == TLS_OUT_OF_INDEXES || tls >= FastTlsFailed) {
            if (tls != TLS_OUT_OF_INDEXES) TlsFree(tls);
            if (fls != FLS_OUT_OF_INDEXES) FlsFree(fls);
            tls = FastTlsFailed;
        } else {
            fastFlsSlot.store(fls, std::memory_order_relaxed);
        }
        slot = static_cast<std::uint32_t>(tls);
        fastTlsSlot.store(slot, std::memory_order_release);
    }
    ReleaseSRWLockExclusive(&fastTlsInitLock);
    SetLastError(error);
    return static_cast<DWORD>(slot);
}
#endif

}

std::uint32_t AllocateFastTlsScalar() noexcept {
    return nextFastTlsScalar.fetch_add(1u, std::memory_order_relaxed);
}

std::uint32_t AllocateFastTlsObject() noexcept {
    return nextFastTlsObject.fetch_add(1u, std::memory_order_relaxed);
}

FastTlsBlock& FallbackFastTlsBlock() noexcept {
    thread_local FallbackBlockOwner owner;
    return owner.block;
}

#ifdef _WIN32
std::atomic<std::uint32_t> fastTlsSlot{FastTlsUnset};

FastTlsBlock* SlowFastTlsBlock() noexcept {
    const DWORD slot = EnsureFastTlsSlot();
    if (slot == FastTlsFailed) return nullptr;
    const DWORD error = GetLastError();
    auto* existing = static_cast<FastTlsBlock*>(TlsGetValue(slot));
    if (existing == ClosedFastTls) {
        SetLastError(error);
        return nullptr;
    }
    if (existing != nullptr) {
        SetLastError(error);
        return existing;
    }
    const DWORD fls = fastFlsSlot.load(std::memory_order_acquire);
    if (fls == FLS_OUT_OF_INDEXES) {
        SetLastError(error);
        return nullptr;
    }
    auto* block = static_cast<FastTlsBlock*>(std::calloc(1u, sizeof(FastTlsBlock)));
    if (block == nullptr) {
        SetLastError(error);
        return nullptr;
    }
    if (!FlsSetValue(fls, block) || !TlsSetValue(slot, block)) {
        FlsSetValue(fls, nullptr);
        std::free(block);
        block = nullptr;
    }
    SetLastError(error);
    return block;
}
#else
FastTlsBlock* CurrentFastTlsBlock() noexcept {
    return &FallbackFastTlsBlock();
}
#endif

}

#ifdef _WIN32
static_assert(sizeof(SRWLOCK) == sizeof(void*));
static_assert(alignof(SRWLOCK) == alignof(void*));
static_assert(sizeof(CONDITION_VARIABLE) == sizeof(void*));
static_assert(alignof(CONDITION_VARIABLE) == alignof(void*));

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

void SrwCondVar::notify_one() noexcept {
    WakeConditionVariable(reinterpret_cast<PCONDITION_VARIABLE>(&state));
}

void SrwCondVar::notify_all() noexcept {
    WakeAllConditionVariable(reinterpret_cast<PCONDITION_VARIABLE>(&state));
}

void SrwCondVar::waitInfinite(SrwMutex& mutex) noexcept {
    SleepConditionVariableSRW(reinterpret_cast<PCONDITION_VARIABLE>(&state), reinterpret_cast<PSRWLOCK>(&mutex.state), INFINITE, 0);
}

void SrwCondVar::waitMs(SrwMutex& mutex, std::uint32_t milliseconds) noexcept {
    SleepConditionVariableSRW(reinterpret_cast<PCONDITION_VARIABLE>(&state), reinterpret_cast<PSRWLOCK>(&mutex.state), milliseconds, 0);
}

#if !(defined(__x86_64__) && defined(__GNUC__))
std::uint32_t CurrentThreadIdFast() noexcept {
    return static_cast<std::uint32_t>(GetCurrentThreadId());
}
#endif
#else
std::uint32_t CurrentThreadIdFast() noexcept {
    static std::atomic<std::uint32_t> next{1u};
    static thread_local const std::uint32_t cached = next.fetch_add(1u, std::memory_order_relaxed);
    return cached;
}
#endif

}
