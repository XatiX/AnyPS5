#ifdef _WIN32

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <intrin.h>
#include <malloc.h>
#include <new>
#include <windows.h>
#include <xmmintrin.h>

namespace {

constexpr std::size_t Granule = 16;
constexpr std::size_t LargestShared = 1024;
constexpr std::size_t SharedClasses = LargestShared / Granule;
constexpr std::size_t LargestCached = 4096;
constexpr std::size_t Classes = LargestCached / Granule;
constexpr std::size_t SmallestKept = sizeof(void*);
constexpr std::uintptr_t HeldBits = Granule - 1;
constexpr std::size_t LargeThreadBytes = 4 * 1024 * 1024;
constexpr std::size_t LargeClassBytes = 256 * 1024;
constexpr std::uint32_t TrimInterval = 1u << 16;

constexpr std::uint16_t Depth(std::size_t sizeClass) {
    if (sizeClass >= SharedClasses) return static_cast<std::uint16_t>(std::max<std::size_t>(2, LargeClassBytes / ((sizeClass + 1) * Granule)));
    return sizeClass < 256 / Granule ? 64 : 16;
}

struct FreeBlock {
    std::uintptr_t link;
};

FreeBlock* Next(const FreeBlock* block) noexcept {
    return reinterpret_cast<FreeBlock*>(block->link & ~HeldBits);
}

std::size_t Held(const FreeBlock* block, std::size_t sizeClass) noexcept {
    return sizeClass * Granule + (block->link & HeldBits) + 1;
}

struct MediumFreeBlock {
    MediumFreeBlock* next;
    std::size_t held;
};

constexpr std::size_t ThreadMediumBuckets = 5;
constexpr std::uint32_t MediumTrimInterval = 1u << 12;

constexpr std::uint8_t ThreadMediumDepth(std::size_t bucket) {
    if (bucket < 2) return 16;
    if (bucket < 4) return 8;
    return 4;
}

struct Cache {
    FreeBlock* heads[Classes];
    std::uint16_t counts[Classes];
    std::uint8_t touched[Classes];
    std::size_t largeBytes;
    std::uint32_t largeOperations;
    MediumFreeBlock* mediumHeads[ThreadMediumBuckets];
    std::uint8_t mediumCounts[ThreadMediumBuckets];
    std::uint8_t mediumTouched[ThreadMediumBuckets];
    std::uint32_t mediumOperations;
};

Cache* CurrentCache() noexcept;

constexpr std::size_t DepotSlots = 64;
constexpr std::size_t DepotClassBytes = 256 * 1024;
constexpr std::size_t MediumMin = LargestCached + Granule;
constexpr std::size_t MediumFirstBucketBytes = 8192;
constexpr std::size_t MediumBuckets = 8;
constexpr std::size_t MediumMax = MediumFirstBucketBytes << (MediumBuckets - 1);
constexpr std::size_t MediumBucketBytes = 16 * 1024 * 1024;
constexpr std::size_t LargeClasses = Classes - SharedClasses;
constexpr std::size_t LargeDepotClassBytes = 512 * 1024;

constexpr std::size_t ListBytes(std::size_t sizeClass) {
    return Depth(sizeClass) * (sizeClass + 1) * Granule;
}

constexpr std::size_t KeptLists(std::size_t sizeClass) {
    return std::min(DepotSlots, DepotClassBytes / ListBytes(sizeClass));
}

constexpr std::size_t MediumBucketLimit(std::size_t bucket) {
    return std::max<std::size_t>(2, MediumBucketBytes / (MediumFirstBucketBytes << bucket));
}

std::size_t MediumBucketIndex(std::size_t bytes) noexcept {
    if (bytes <= MediumFirstBucketBytes) return 0;
    unsigned long bit = 0;
    _BitScanReverse64(&bit, static_cast<unsigned long long>(bytes - 1));
    return static_cast<std::size_t>(bit) - 12u;
}

static_assert(KeptLists(SharedClasses - 1) >= 1);

struct alignas(64) Depot {
    SRWLOCK lock = SRWLOCK_INIT;
    FreeBlock* lists[DepotSlots] = {};
    std::atomic<std::uint16_t> count{0};
};

Depot depots[SharedClasses];

struct alignas(64) LargeDepot {
    SRWLOCK lock = SRWLOCK_INIT;
    FreeBlock* head = nullptr;
    std::atomic<std::uint32_t> count{0};
};

LargeDepot largeDepots[LargeClasses];

constexpr std::uint32_t LargeDepotLimit(std::size_t sizeClass) {
    return static_cast<std::uint32_t>(std::max<std::size_t>(2, LargeDepotClassBytes / ((sizeClass + 1) * Granule)));
}

struct alignas(64) MediumDepot {
    SRWLOCK lock = SRWLOCK_INIT;
    MediumFreeBlock* head = nullptr;
    std::atomic<std::uint32_t> count{0};
};

MediumDepot mediumDepots[MediumBuckets];

void TrimMedium(Cache* cache) noexcept {
    for (std::size_t bucket = 0; bucket < ThreadMediumBuckets; ++bucket) {
        if (cache->mediumTouched[bucket] != 0) {
            cache->mediumTouched[bucket] = 0;
            continue;
        }
        while (MediumFreeBlock* block = cache->mediumHeads[bucket]) {
            cache->mediumHeads[bucket] = block->next;
            std::free(block);
        }
        cache->mediumCounts[bucket] = 0;
    }
}

void* TakeMedium(std::size_t bytes) noexcept {
    const auto bucket = MediumBucketIndex(bytes);
    if (bucket < ThreadMediumBuckets) {
        if (auto* cache = CurrentCache()) {
            while (MediumFreeBlock* block = cache->mediumHeads[bucket]) {
                cache->mediumHeads[bucket] = block->next;
                --cache->mediumCounts[bucket];
                cache->mediumTouched[bucket] = 1;
                if (block->held >= bytes || _msize(block) >= bytes) return block;
                std::free(block);
            }
        }
    }
    auto& depot = mediumDepots[bucket];
    while (depot.count.load(std::memory_order_relaxed) != 0u) {
        AcquireSRWLockExclusive(&depot.lock);
        MediumFreeBlock* block = depot.head;
        if (block != nullptr) {
            depot.head = block->next;
            depot.count.store(depot.count.load(std::memory_order_relaxed) - 1u, std::memory_order_relaxed);
        }
        ReleaseSRWLockExclusive(&depot.lock);
        if (block == nullptr) break;
        if (block->held >= bytes || _msize(block) >= bytes) return block;
        std::free(block);
    }
    return std::malloc(MediumFirstBucketBytes << bucket);
}

bool KeepMedium(void* raw, std::size_t held) noexcept {
    const auto bucket = MediumBucketIndex(held);
    auto* block = static_cast<MediumFreeBlock*>(raw);
    if (bucket < ThreadMediumBuckets) {
        if (auto* cache = CurrentCache()) {
            if ((++cache->mediumOperations & (MediumTrimInterval - 1u)) == 0u) TrimMedium(cache);
            if (cache->mediumCounts[bucket] < ThreadMediumDepth(bucket)) {
                block->next = cache->mediumHeads[bucket];
                block->held = held;
                cache->mediumHeads[bucket] = block;
                ++cache->mediumCounts[bucket];
                return true;
            }
        }
    }
    const auto limit = static_cast<std::uint32_t>(MediumBucketLimit(bucket));
    auto& depot = mediumDepots[bucket];
    if (depot.count.load(std::memory_order_relaxed) >= limit) return false;
    AcquireSRWLockExclusive(&depot.lock);
    const auto current = depot.count.load(std::memory_order_relaxed);
    const bool kept = current < limit;
    if (kept) {
        block->next = depot.head;
        block->held = held;
        depot.head = block;
        depot.count.store(current + 1u, std::memory_order_relaxed);
    }
    ReleaseSRWLockExclusive(&depot.lock);
    return kept;
}

bool KeepLarge(std::size_t sizeClass, FreeBlock* block, std::size_t held) noexcept {
    if (held != (sizeClass + 1) * Granule) return false;
    const auto limit = LargeDepotLimit(sizeClass);
    auto& depot = largeDepots[sizeClass - SharedClasses];
    if (depot.count.load(std::memory_order_relaxed) >= limit) return false;
    AcquireSRWLockExclusive(&depot.lock);
    const auto current = depot.count.load(std::memory_order_relaxed);
    const bool kept = current < limit;
    if (kept) {
        block->link = reinterpret_cast<std::uintptr_t>(depot.head);
        depot.head = block;
        depot.count.store(current + 1u, std::memory_order_relaxed);
    }
    ReleaseSRWLockExclusive(&depot.lock);
    return kept;
}

void* TakeLarge(std::size_t sizeClass) noexcept {
    auto& depot = largeDepots[sizeClass - SharedClasses];
    if (depot.count.load(std::memory_order_relaxed) == 0u) return nullptr;
    AcquireSRWLockExclusive(&depot.lock);
    FreeBlock* block = depot.head;
    if (block != nullptr) {
        depot.head = reinterpret_cast<FreeBlock*>(block->link);
        depot.count.store(depot.count.load(std::memory_order_relaxed) - 1u, std::memory_order_relaxed);
    }
    ReleaseSRWLockExclusive(&depot.lock);
    return block;
}

bool KeepList(std::size_t sizeClass, FreeBlock* list) noexcept {
    auto& depot = depots[sizeClass];
    const auto limit = KeptLists(sizeClass);
    if (depot.count.load(std::memory_order_relaxed) >= limit) return false;
    AcquireSRWLockExclusive(&depot.lock);
    const auto current = depot.count.load(std::memory_order_relaxed);
    const bool kept = current < limit;
    if (kept) {
        depot.lists[current] = list;
        depot.count.store(static_cast<std::uint16_t>(current + 1u), std::memory_order_relaxed);
    }
    ReleaseSRWLockExclusive(&depot.lock);
    return kept;
}

FreeBlock* TakeList(std::size_t sizeClass) noexcept {
    auto& depot = depots[sizeClass];
    if (depot.count.load(std::memory_order_relaxed) == 0u) return nullptr;
    AcquireSRWLockExclusive(&depot.lock);
    const auto current = depot.count.load(std::memory_order_relaxed);
    FreeBlock* list = nullptr;
    if (current != 0u) {
        list = depot.lists[current - 1u];
        depot.count.store(static_cast<std::uint16_t>(current - 1u), std::memory_order_relaxed);
    }
    ReleaseSRWLockExclusive(&depot.lock);
    return list;
}

Cache* const Closed = reinterpret_cast<Cache*>(std::uintptr_t{1});

constexpr unsigned long TlsSlotsOffset = 0x1480;
constexpr unsigned long TlsExpansionSlotsOffset = 0x1780;
constexpr DWORD DirectSlots = 64;
constexpr DWORD ExpansionSlots = 1024;

constexpr DWORD Unset = TLS_OUT_OF_INDEXES;
constexpr DWORD Failed = TLS_OUT_OF_INDEXES - 1;
std::atomic<DWORD> tlsSlot{Unset};
std::atomic<DWORD> flsSlot{FLS_OUT_OF_INDEXES};

void Drain(Cache* cache) noexcept {
    for (std::size_t sizeClass = 0; sizeClass < Classes; ++sizeClass) {
        while (FreeBlock* block = cache->heads[sizeClass]) {
            cache->heads[sizeClass] = Next(block);
            std::free(block);
        }
        cache->counts[sizeClass] = 0;
    }
    for (std::size_t bucket = 0; bucket < ThreadMediumBuckets; ++bucket) {
        while (MediumFreeBlock* block = cache->mediumHeads[bucket]) {
            cache->mediumHeads[bucket] = block->next;
            std::free(block);
        }
        cache->mediumCounts[bucket] = 0;
    }
}

void WINAPI ThreadEnded(void* data) {
    auto* cache = static_cast<Cache*>(data);
    if (cache == nullptr || cache == Closed) return;
    const auto slot = tlsSlot.load(std::memory_order_acquire);
    if (slot < Failed) TlsSetValue(slot, Closed);
    Drain(cache);
    std::free(cache);
}

DWORD Slot() noexcept {
    auto slot = tlsSlot.load(std::memory_order_acquire);
    if (slot != Unset) return slot;
    const DWORD error = GetLastError();
    const DWORD fls = FlsAlloc(ThreadEnded);
    DWORD tls = fls == FLS_OUT_OF_INDEXES ? TLS_OUT_OF_INDEXES : TlsAlloc();
    if (tls == TLS_OUT_OF_INDEXES || tls >= Failed) {
        if (tls != TLS_OUT_OF_INDEXES) TlsFree(tls);
        if (fls != FLS_OUT_OF_INDEXES) FlsFree(fls);
        tls = Failed;
    }
    DWORD expected = Unset;
    if (tlsSlot.compare_exchange_strong(expected, tls, std::memory_order_acq_rel)) {
        if (tls != Failed) flsSlot.store(fls, std::memory_order_release);
        SetLastError(error);
        return tls;
    }
    if (tls != Failed) {
        TlsFree(tls);
        FlsFree(fls);
    }
    SetLastError(error);
    return expected;
}

Cache* SlotValue(DWORD slot) noexcept {
    if (slot < DirectSlots) return reinterpret_cast<Cache*>(__readgsqword(TlsSlotsOffset + slot * sizeof(void*)));
    if (slot < DirectSlots + ExpansionSlots) {
        const auto expansion = reinterpret_cast<Cache* const*>(__readgsqword(TlsExpansionSlotsOffset));
        return expansion != nullptr ? expansion[slot - DirectSlots] : nullptr;
    }
    const DWORD error = GetLastError();
    auto* value = static_cast<Cache*>(TlsGetValue(slot));
    SetLastError(error);
    return value;
}

Cache* CreateCache(DWORD slot) noexcept {
    const auto fls = flsSlot.load(std::memory_order_acquire);
    if (fls == FLS_OUT_OF_INDEXES) return nullptr;
    auto* cache = static_cast<Cache*>(std::calloc(1, sizeof(Cache)));
    if (cache == nullptr) return nullptr;
    const DWORD error = GetLastError();
    if (!FlsSetValue(fls, cache) || !TlsSetValue(slot, cache)) {
        FlsSetValue(fls, nullptr);
        std::free(cache);
        cache = nullptr;
    }
    SetLastError(error);
    return cache;
}

Cache* CurrentCache() noexcept {
    const auto slot = Slot();
    if (slot == Failed) return nullptr;
    auto* cache = SlotValue(slot);
    if (cache == Closed) return nullptr;
    return cache != nullptr ? cache : CreateCache(slot);
}

void TrimLarge(Cache* cache) noexcept {
    for (std::size_t sizeClass = SharedClasses; sizeClass < Classes; ++sizeClass) {
        if (cache->touched[sizeClass] != 0) {
            cache->touched[sizeClass] = 0;
            continue;
        }
        while (FreeBlock* block = cache->heads[sizeClass]) {
            cache->heads[sizeClass] = Next(block);
            cache->largeBytes -= Held(block, sizeClass);
            std::free(block);
        }
        cache->counts[sizeClass] = 0;
    }
}

bool Keep(Cache* cache, FreeBlock* block, std::size_t held) noexcept {
    const auto sizeClass = (held - 1) / Granule;
    if (sizeClass >= SharedClasses) {
        if ((++cache->largeOperations & (TrimInterval - 1)) == 0) TrimLarge(cache);
        if (cache->counts[sizeClass] == Depth(sizeClass) || cache->largeBytes + held > LargeThreadBytes) {
            return KeepLarge(sizeClass, block, held);
        }
        cache->largeBytes += held;
    } else {
        if (cache->counts[sizeClass] == Depth(sizeClass) && KeepList(sizeClass, cache->heads[sizeClass])) {
            cache->heads[sizeClass] = nullptr;
            cache->counts[sizeClass] = 0;
        }
        if (cache->counts[sizeClass] == Depth(sizeClass)) return false;
    }
    block->link = reinterpret_cast<std::uintptr_t>(cache->heads[sizeClass]) | ((held - 1) & HeldBits);
    cache->heads[sizeClass] = block;
    ++cache->counts[sizeClass];
    return true;
}

void* TryAllocate(std::size_t bytes) noexcept {
    if (bytes == 0) bytes = 1;
    if (bytes <= LargestCached) {
        const auto sizeClass = (bytes - 1) / Granule;
        if (auto* cache = CurrentCache()) {
            if (cache->heads[sizeClass] == nullptr) {
                if (sizeClass < SharedClasses) {
                    if (FreeBlock* list = TakeList(sizeClass)) {
                        cache->heads[sizeClass] = list;
                        cache->counts[sizeClass] = Depth(sizeClass);
                    }
                } else if (void* sharedBlock = TakeLarge(sizeClass)) {
                    cache->touched[sizeClass] = 1;
                    return sharedBlock;
                }
            }
            if (FreeBlock* block = cache->heads[sizeClass]) {
                const std::uintptr_t link = block->link;
                FreeBlock* next = reinterpret_cast<FreeBlock*>(link & ~HeldBits);
                const std::size_t blockHeld = sizeClass * Granule + (link & HeldBits) + 1;
                cache->heads[sizeClass] = next;
                --cache->counts[sizeClass];
                if (sizeClass >= SharedClasses) {
                    cache->largeBytes -= blockHeld;
                    cache->touched[sizeClass] = 1;
                }
                if (next != nullptr) _mm_prefetch(reinterpret_cast<const char*>(next), _MM_HINT_T0);
                if (blockHeld >= bytes || _msize(block) >= bytes) return block;
                if (sizeClass == 0 || !Keep(cache, block, sizeClass * Granule)) std::free(block);
            }
        }
        return std::malloc((sizeClass + 1) * Granule);
    }
    if (bytes >= MediumMin && bytes <= MediumMax) return TakeMedium(bytes);
    return std::malloc(bytes);
}

std::atomic<void (*)(void*, std::size_t)> allocatedHook{nullptr};
std::atomic<void (*)(void*)> releasedHook{nullptr};

void* Allocate(std::size_t bytes) {
    for (;;) {
        if (void* block = TryAllocate(bytes)) {
            if (const auto hook = allocatedHook.load(std::memory_order_relaxed)) hook(block, bytes);
            return block;
        }
        const auto handler = std::get_new_handler();
        if (handler == nullptr) throw std::bad_alloc();
        handler();
    }
}

void Release(void* block, std::size_t bytes = 0) noexcept {
    if (block == nullptr) return;
    if (const auto hook = releasedHook.load(std::memory_order_relaxed)) hook(block);
    if ((reinterpret_cast<std::uintptr_t>(block) & HeldBits) == 0) {
        const auto held = bytes >= SmallestKept ? bytes : _msize(block);
        if (held >= SmallestKept && held < LargestCached + Granule) {
            if (auto* cache = CurrentCache(); cache != nullptr && Keep(cache, static_cast<FreeBlock*>(block), std::min(held, LargestCached))) return;
        } else if (held >= MediumMin && held <= MediumMax && KeepMedium(block, held)) {
            return;
        }
    }
    std::free(block);
}

}

std::size_t HostAllocatorLargeBytes() noexcept {
    const auto* cache = CurrentCache();
    return cache != nullptr ? cache->largeBytes : 0;
}

std::size_t HostAllocatorDepotBytes(std::size_t blockBytes) noexcept {
    if (blockBytes == 0 || (blockBytes - 1) / Granule >= SharedClasses) return 0;
    const auto sizeClass = (blockBytes - 1) / Granule;
    auto& depot = depots[sizeClass];
    AcquireSRWLockExclusive(&depot.lock);
    const auto bytes = depot.count.load(std::memory_order_relaxed) * ListBytes(sizeClass);
    ReleaseSRWLockExclusive(&depot.lock);
    return bytes;
}

void HostAllocatorSetHooks(void (*onAllocate)(void*, std::size_t), void (*onRelease)(void*)) noexcept {
    releasedHook.store(onRelease, std::memory_order_release);
    allocatedHook.store(onAllocate, std::memory_order_release);
}

void* operator new(std::size_t bytes) { return Allocate(bytes); }
void* operator new[](std::size_t bytes) { return Allocate(bytes); }
void* operator new(std::size_t bytes, const std::nothrow_t&) noexcept {
    try {
        return Allocate(bytes);
    } catch (...) {
        return nullptr;
    }
}
void* operator new[](std::size_t bytes, const std::nothrow_t&) noexcept {
    try {
        return Allocate(bytes);
    } catch (...) {
        return nullptr;
    }
}
void operator delete(void* block) noexcept { Release(block); }
void operator delete[](void* block) noexcept { Release(block); }
void operator delete(void* block, std::size_t bytes) noexcept { Release(block, bytes); }
void operator delete[](void* block, std::size_t bytes) noexcept { Release(block, bytes); }
void operator delete(void* block, const std::nothrow_t&) noexcept { Release(block); }
void operator delete[](void* block, const std::nothrow_t&) noexcept { Release(block); }

#endif
