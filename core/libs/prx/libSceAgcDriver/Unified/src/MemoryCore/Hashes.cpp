#include "prx/libSceAgcDriver/Unified/src/MemoryCore/Shared.hpp"

namespace AgcDriver::Unified {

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
    if (!tryCopyGuest(page * PageBytes, current.data(), PageBytes)) {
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
#ifdef __linux__
    static_cast<void>(walk);
    std::array<std::byte, PageBytes> copy;
    return tryCopyGuest(page * PageBytes, copy.data(), copy.size()) && hashBytes(copy.data(), hash, guarded);
#else
#ifndef _WIN32
    const bool readable = Protector::probe(page * PageBytes, walk);
    if (!readable) return false;
#else
    static_cast<void>(walk);
#endif
    const bool ok = hashBytes(reinterpret_cast<const std::byte*>(page * PageBytes), hash, guarded);
    return ok;
#endif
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
#elif defined(__linux__)
    const ProbeReadGuard guard;
    return GuestCopyInUnsynced_nid_no_patch(destination, reinterpret_cast<const void*>(static_cast<std::uintptr_t>(address)), bytes);
#else
    if (!Protector::Readable(address) || !Protector::Readable(address + bytes - 1u)) return false;
    std::memcpy(destination, reinterpret_cast<const void*>(static_cast<std::uintptr_t>(address)), bytes);
    return true;
#endif
}

bool MemoryCore::tryStoreGuest(std::uint64_t destination, const void* source, std::size_t bytes) {
    if (bytes == 0u) return true;
    if (destination == 0u || source == nullptr) return false;
#ifdef _WIN32
    const ProbeReadGuard guard;
    return GuestArena::GuestArenaStoreGuarded_nid_no_patch(static_cast<std::uintptr_t>(destination), source, bytes);
#elif defined(__linux__)
    const ProbeReadGuard guard;
    return GuestCopyOutUnsynced_nid_no_patch(reinterpret_cast<void*>(static_cast<std::uintptr_t>(destination)), source, bytes);
#else
    std::memcpy(reinterpret_cast<void*>(static_cast<std::uintptr_t>(destination)), source, bytes);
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
    const bool skipProbe = !probesBeforeGuardedHash();
    const bool readable = skipProbe ? (core.pages.StateOf(page * PageBytes) != PageState::GpuOwned) : core.pageReadableCached(page * PageBytes, okBegin, okEnd);
    const bool ok = readable && tryPageHash(page, hash);
    if (!skipProbe && readable && !ok) core.readablePageFast[(page * 0x9e3779b97f4a7c15ull) >> FastCacheShift].page = 0u;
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
        busyHashes.Clear();
        stagedHashes = enabled;
        for (auto& word : busyFilter) word.store(0u, std::memory_order_relaxed);
        busyHashCount.store(0u, std::memory_order_release);
        stagedHashesActive.store(enabled, std::memory_order_release);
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
        const auto before = busyHashes.Size();
        if (last - first > before) busyHashes.EraseIn(first, last);
        else for (auto page = first; page <= last; ++page) static_cast<void>(busyHashes.Erase(page));
        erased = busyHashes.Size() != before;
        busyHashCount.store(busyHashes.Size(), std::memory_order_release);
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
    while (!bytes.empty()) {
        constexpr std::size_t Together = 16;
        struct Staged {
            std::uint64_t page = 0;
            std::uint64_t hash = 0;
            bool known = false;
        };
        std::array<Staged, Together> staged{};
        std::size_t count = 0;
        for (; count < staged.size() && !bytes.empty(); ++count) {
            const auto size = std::min<std::size_t>(PageBytes - address % PageBytes, bytes.size());
            auto& entry = staged[count];
            entry.page = address / PageBytes;
            entry.known = size == PageBytes && hashBytes(bytes.data(), entry.hash);
            address += size;
            bytes = bytes.subspan(size);
        }
        std::lock_guard lock(busyMutex);
        if (!stagedHashes) return;
        for (const auto& entry : std::span(staged).first(count)) {
            auto* const held = busyHashes.Find(entry.page);
            if (held == nullptr) continue;
            if (entry.known) {
                held->Set(entry.hash);
            } else {
                held->Forget();
                cleared = true;
            }
        }
    }
    if (cleared) {
        pages.ClearBusyChecked(startAddress, totalSize);
        BumpStateEpoch();
    }
}

void MemoryCore::SettleUnmirrored(std::uint64_t address, std::uint64_t size) {
    if (!stagedHashesActive.load(std::memory_order_acquire) || busyHashCount.load(std::memory_order_acquire) == 0u) return;
    std::array<std::pair<std::uint64_t, std::uint64_t>, 16> seen{};
    std::size_t count = 0;
    const auto store = [&] {
        std::lock_guard lock(busyMutex);
        for (const auto& [page, hash] : std::span(seen).first(stagedHashes ? count : 0u)) {
            if (auto* const held = busyHashes.Find(page); held != nullptr) held->Set(hash);
        }
        count = 0;
    };
    std::uint64_t okBegin = 0;
    std::uint64_t okEnd = 0;
    const bool probesFirst = probesBeforeGuardedHash();
    const ProbeReadGuard probeGuard;
    for (auto page = (address + PageBytes - 1u) / PageBytes; page < (address + size) / PageBytes; ++page) {
        const auto bit = page % (BusyFilterWords * 64u);
        if ((busyFilter[bit / 64u].load(std::memory_order_acquire) & (std::uint64_t{1} << (bit % 64u))) == 0u) continue;
        std::uint64_t hash = 0;
        if ((probesFirst && !pageReadableCached(page * PageBytes, okBegin, okEnd)) || !tryPageHash(page, hash, nullptr, true)) continue;
        seen[count++] = {page, hash};
        if (count == seen.size()) store();
    }
    if (count != 0u) store();
}

bool MemoryCore::rehashKnown(std::uint64_t page, bool proven, std::uint64_t hash, std::shared_lock<SrwMutex>* busySharedLock) {
    const bool hadShared = busySharedLock != nullptr && busySharedLock->owns_lock();
    const auto unchanged = [&] {
        const auto* held = busyHashes.Find(page);
        return held != nullptr && held->Is(hash);
    };
    if (!proven) {
        if (hadShared) {
            if (unchanged()) return false;
        } else {
            std::shared_lock lock(busyMutex);
            if (unchanged()) return false;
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
    const auto [entry, inserted] = busyHashes.Insert(page);
    if (inserted) {
        const auto bit = page % (BusyFilterWords * 64u);
        busyFilter[bit / 64u].fetch_or(std::uint64_t{1} << (bit % 64u), std::memory_order_seq_cst);
        busyHashCount.store(busyHashes.Size(), std::memory_order_release);
    }
    if (!proven && entry->Is(hash)) return false;
    if (!stagedHashes) entry->Set(hash);
    else if (proven) entry->Forget();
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

}
