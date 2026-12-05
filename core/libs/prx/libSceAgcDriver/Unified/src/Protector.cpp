#include "prx/libSceAgcDriver/Unified/include/Protector.hpp"
#include <algorithm>
#include <array>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <psapi.h>
#else
#include <sys/mman.h>
#include <sys/uio.h>
#include <unistd.h>
#endif

namespace AgcDriver::Unified {

namespace {

std::uint64_t pageDown(std::uint64_t address) {
    return address & ~(PageBytes - 1);
}

std::uint64_t pageUp(std::uint64_t address) {
    return (address + PageBytes - 1) & ~(PageBytes - 1);
}

struct ImageRange {
    std::uint64_t begin = 0;
    std::uint64_t end = 0;
};

const ImageRange& gameImage() {
    static const ImageRange range = [] {
        ImageRange found;
        if (std::getenv("APS5_RECODE_PROTECT_GAME_IMAGE") != nullptr) return found;
#ifdef _WIN32
        MODULEINFO info{};
        if (GetModuleInformation(GetCurrentProcess(), GetModuleHandleW(nullptr), &info, sizeof(info)) != 0) {
            found.begin = reinterpret_cast<std::uint64_t>(info.lpBaseOfDll);
            found.end = found.begin + info.SizeOfImage;
        }
#endif
        return found;
    }();
    return range;
}

std::atomic<std::uint64_t> imageRefusals{0};

bool clipsGameImage(std::uint64_t address, std::uint64_t size, std::uint32_t protection, const char* what) {
    const auto& image = gameImage();
    if (image.end == 0u || address >= image.end || address + size <= image.begin) return false;
    if (imageRefusals.fetch_add(1, std::memory_order_relaxed) < 16u) std::fprintf(stderr, "[recode-protect] %s of 0x%llx+0x%llx (protection %u) overlaps the game image 0x%llx-0x%llx; that part is left alone\n", what, static_cast<unsigned long long>(address), static_cast<unsigned long long>(size), protection, static_cast<unsigned long long>(image.begin), static_cast<unsigned long long>(image.end));
    return true;
}

}

void Protector::NeverArm(std::uint64_t address, std::uint64_t size) {
    std::lock_guard lock(mutex);
    auto begin = pageDown(address);
    auto end = pageUp(address + size);
    auto it = excluded.upper_bound(begin);
    if (it != excluded.begin()) {
        auto previous = std::prev(it);
        if (previous->second >= begin) {
            begin = previous->first;
            end = std::max(end, previous->second);
            it = excluded.erase(previous);
        }
    }
    while (it != excluded.end() && it->first <= end) {
        end = std::max(end, it->second);
        it = excluded.erase(it);
    }
    excluded.emplace(begin, end);
}

void Protector::AllowArm(std::uint64_t address, std::uint64_t size) {
    std::lock_guard lock(mutex);
    const auto begin = pageDown(address);
    const auto end = pageUp(address + size);
    std::vector<std::pair<std::uint64_t, std::uint64_t>> kept;
    for (auto it = excluded.begin(); it != excluded.end();) {
        if (it->second <= begin || it->first >= end) {
            ++it;
            continue;
        }
        if (it->first < begin) kept.emplace_back(it->first, begin);
        if (it->second > end) kept.emplace_back(end, it->second);
        it = excluded.erase(it);
    }
    for (const auto& [first, last] : kept) excluded.emplace(first, last);
}

bool Protector::NeverArmed(std::uint64_t address) const {
    std::lock_guard lock(mutex);
    auto it = excluded.upper_bound(address);
    if (it == excluded.begin()) return false;
    --it;
    return address < it->second;
}

bool Protector::Readable(std::uint64_t address) {
#ifdef _WIN32
    PSAPI_WORKING_SET_EX_INFORMATION resident{};
    resident.VirtualAddress = reinterpret_cast<PVOID>(static_cast<std::uintptr_t>(pageDown(address)));
    if (K32QueryWorkingSetEx(GetCurrentProcess(), &resident, sizeof(resident)) != 0 && resident.VirtualAttributes.Valid != 0) {
        const auto protection = static_cast<DWORD>(resident.VirtualAttributes.Win32Protection);
        const auto held = protection & 0xffu;
        return (protection & PAGE_GUARD) == 0 && held != PAGE_NOACCESS && held != 0;
    }
    MEMORY_BASIC_INFORMATION memory{};
    if (VirtualQuery(reinterpret_cast<const void*>(address), &memory, sizeof(memory)) != sizeof(memory) || memory.State != MEM_COMMIT) return false;
    const auto access = memory.Protect & 0xffu;
    return (memory.Protect & PAGE_GUARD) == 0 && access != PAGE_NOACCESS && access != 0;
#else
    std::byte probe{};
    const iovec local{&probe, 1};
    const iovec remote{reinterpret_cast<void*>(static_cast<std::uintptr_t>(address)), 1};
    return ::process_vm_readv(::getpid(), &local, 1, &remote, 1, 0) == 1;
#endif
}

void Protector::QueryReadableBatch(std::span<const std::uint64_t> addresses, std::vector<std::uint8_t>& readable) {
    readable.resize(addresses.size());
    if (addresses.empty()) return;
#ifdef _WIN32
    constexpr std::size_t ChunkPages = 1024u;
    std::array<PSAPI_WORKING_SET_EX_INFORMATION, ChunkPages> info{};
    const auto process = GetCurrentProcess();
    for (std::size_t base = 0; base < addresses.size(); base += ChunkPages) {
        const auto count = std::min(ChunkPages, addresses.size() - base);
        for (std::size_t k = 0; k < count; ++k) {
            info[k].VirtualAddress = reinterpret_cast<PVOID>(static_cast<std::uintptr_t>(pageDown(addresses[base + k])));
            info[k].VirtualAttributes.Flags = 0;
        }
        const bool ok = K32QueryWorkingSetEx(process, info.data(), static_cast<DWORD>(count * sizeof(PSAPI_WORKING_SET_EX_INFORMATION))) != 0;
        for (std::size_t k = 0; k < count; ++k) {
            if (ok && info[k].VirtualAttributes.Valid != 0) {
                const auto protection = static_cast<DWORD>(info[k].VirtualAttributes.Win32Protection);
                const auto held = protection & 0xffu;
                readable[base + k] = ((protection & PAGE_GUARD) == 0 && held != PAGE_NOACCESS && held != 0) ? 1u : 0u;
            } else {
                readable[base + k] = Readable(addresses[base + k]) ? 1u : 0u;
            }
        }
    }
#else
    for (std::size_t i = 0; i < addresses.size(); ++i) readable[i] = Readable(addresses[i]) ? 1u : 0u;
#endif
}

const char* Protector::RegionKind(std::uint64_t address) {
#ifdef _WIN32
    MEMORY_BASIC_INFORMATION memory{};
    if (VirtualQuery(reinterpret_cast<const void*>(address), &memory, sizeof(memory)) != sizeof(memory)) return "unknown";
    if (memory.State != MEM_COMMIT) return memory.State == MEM_RESERVE ? "reserved" : "free";
    return memory.Type == MEM_MAPPED ? "mapped" : memory.Type == MEM_PRIVATE ? "private" : memory.Type == MEM_IMAGE ? "image" : "other";
#else
    static_cast<void>(address);
    return "unknown";
#endif
}

bool Protector::SectionBacked(std::uint64_t address) {
#ifdef _WIN32
    MEMORY_BASIC_INFORMATION memory{};
    return VirtualQuery(reinterpret_cast<const void*>(address), &memory, sizeof(memory)) == sizeof(memory) && memory.State == MEM_COMMIT && memory.Type == MEM_MAPPED;
#else
    static_cast<void>(address);
    return false;
#endif
}

std::vector<DirtyRange> Protector::ReadableRanges(std::uint64_t address, std::uint64_t size) {
    std::vector<DirtyRange> readable;
#ifdef _WIN32
    const auto end = address + size;
    for (auto cursor = address; cursor < end;) {
        MEMORY_BASIC_INFORMATION memory{};
        if (VirtualQuery(reinterpret_cast<const void*>(cursor), &memory, sizeof(memory)) != sizeof(memory)) break;
        const auto stop = std::min<std::uint64_t>(end, reinterpret_cast<std::uint64_t>(memory.BaseAddress) + memory.RegionSize);
        const auto access = memory.Protect & 0xffu;
        const bool open = memory.State == MEM_COMMIT && (memory.Protect & PAGE_GUARD) == 0 && access != PAGE_NOACCESS && access != 0;
        if (open) {
            if (!readable.empty() && readable.back().address + readable.back().size == cursor) readable.back().size += stop - cursor;
            else readable.push_back({cursor, stop - cursor});
        }
        cursor = stop;
    }
#else
    readable.push_back({address, size});
#endif
    return readable;
}

bool Protector::ReadableSpan(std::uint64_t address, std::uint64_t& begin, std::uint64_t& end) {
#ifdef _WIN32
    MEMORY_BASIC_INFORMATION memory{};
    if (VirtualQuery(reinterpret_cast<const void*>(pageDown(address)), &memory, sizeof(memory)) != sizeof(memory) || memory.State != MEM_COMMIT) return false;
    const auto access = memory.Protect & 0xffu;
    if ((memory.Protect & PAGE_GUARD) != 0 || access == PAGE_NOACCESS || access == 0) return false;
    begin = reinterpret_cast<std::uint64_t>(memory.BaseAddress);
    end = begin + memory.RegionSize;
    return true;
#else
    if (!Readable(address)) return false;
    begin = pageDown(address);
    end = begin + PageBytes;
    return true;
#endif
}

void Protector::Track(Tracker next) {
    std::lock_guard lock(mutex);
    tracker.store(next, std::memory_order_release);
}

bool Protector::Open(std::uint64_t address, std::uint64_t size, bool* held) {
    if (clipsGameImage(address, size, static_cast<std::uint32_t>(Protection::ReadWrite), "an open")) {
        const auto& image = gameImage();
        bool done = true;
        if (address < image.begin) done = Open(address, image.begin - address, held) && done;
        if (address + size > image.end) done = Open(image.end, address + size - image.end, held) && done;
        return done;
    }
    openCalls.fetch_add(1, std::memory_order_relaxed);
    openBytes.fetch_add(size, std::memory_order_relaxed);
    bool done = false;
    if (const auto track = tracker.load(std::memory_order_acquire); track != nullptr) {
        bool kept = false;
        done = track(static_cast<std::uintptr_t>(address), static_cast<std::size_t>(size), static_cast<std::uint32_t>(Protection::ReadWrite), &kept);
        if (kept) {
            openHeld.fetch_add(1, std::memory_order_relaxed);
            if (held != nullptr) *held = true;
        }
    } else {
#ifdef _WIN32
        DWORD previous = 0;
        done = VirtualProtect(reinterpret_cast<void*>(address), static_cast<SIZE_T>(size), PAGE_READWRITE, &previous) != 0;
#else
        done = mprotect(reinterpret_cast<void*>(address), static_cast<std::size_t>(size), PROT_READ | PROT_WRITE) == 0;
#endif
    }
    if (!done) openFailures.fetch_add(1, std::memory_order_relaxed);
    return done;
}

bool Protector::protect(std::uint64_t address, std::uint64_t size, Protection protection, bool* held) {
    if (clipsGameImage(address, size, static_cast<std::uint32_t>(protection), "a protection change")) {
        const auto& image = gameImage();
        bool done = true;
        if (address < image.begin) done = protect(address, image.begin - address, protection, held) && done;
        if (address + size > image.end) done = protect(image.end, address + size - image.end, protection, held) && done;
        return done;
    }
    ++counts.calls;
    counts.bytes += size;
    if (const auto track = tracker.load(std::memory_order_acquire); track != nullptr) {
        ++counts.tracked;
        bool kept = false;
        const bool done = track(static_cast<std::uintptr_t>(address), static_cast<std::size_t>(size), static_cast<std::uint32_t>(protection), &kept);
        if (!done) ++counts.failures;
        if (kept) {
            ++counts.held;
            if (held != nullptr) *held = true;
        }
        return done;
    }
#ifdef _WIN32
    const DWORD flags = protection == Protection::ReadWrite ? PAGE_READWRITE : protection == Protection::ReadOnly ? PAGE_READONLY : PAGE_NOACCESS;
    DWORD previous = 0;
    bool done = VirtualProtect(reinterpret_cast<void*>(address), static_cast<SIZE_T>(size), flags, &previous) != 0;
    if (!done) {
        done = true;
        bool any = false;
        const auto end = address + size;
        for (auto cursor = address; cursor < end;) {
            MEMORY_BASIC_INFORMATION memory{};
            if (VirtualQuery(reinterpret_cast<const void*>(cursor), &memory, sizeof(memory)) != sizeof(memory)) {
                done = false;
                break;
            }
            const auto regionEnd = std::min<std::uint64_t>(end, reinterpret_cast<std::uint64_t>(memory.BaseAddress) + memory.RegionSize);
            if (memory.State == MEM_COMMIT) {
                ++counts.splitCalls;
                any = true;
                if (VirtualProtect(reinterpret_cast<void*>(cursor), static_cast<SIZE_T>(regionEnd - cursor), flags, &previous) == 0) done = false;
            } else {
                counts.skippedBytes += regionEnd - cursor;
            }
            cursor = regionEnd;
        }
        done = done && any;
    }
#else
    const int flags = protection == Protection::ReadWrite ? PROT_READ | PROT_WRITE : protection == Protection::ReadOnly ? PROT_READ : PROT_NONE;
    const bool done = mprotect(reinterpret_cast<void*>(address), static_cast<std::size_t>(size), flags) == 0;
#endif
    if (!done) ++counts.failures;
    return done;
}

std::size_t Protector::applyLocked(std::span<const ProtectionChange> changes, bool* held) {
    std::size_t calls = 0;
    for (const auto& change : changes) {
        if (change.size == 0) continue;
        if (change.protection == Protection::ReadWrite) {
            calls += protect(change.address, change.size, change.protection, held) ? 1 : 0;
            continue;
        }
        auto cursor = change.address;
        const auto end = change.address + change.size;
        auto it = excluded.upper_bound(cursor);
        if (it != excluded.begin()) --it;
        for (; cursor < end && it != excluded.end() && it->first < end; ++it) {
            if (it->second <= cursor) continue;
            if (it->first > cursor) calls += protect(cursor, it->first - cursor, change.protection, held) ? 1 : 0;
            const auto skippedEnd = std::min(end, it->second);
            counts.neverArmed += skippedEnd - std::max(cursor, it->first);
            cursor = skippedEnd;
        }
        if (cursor < end) calls += protect(cursor, end - cursor, change.protection, held) ? 1 : 0;
    }
    return calls;
}

std::size_t Protector::Apply(std::span<const ProtectionChange> changes, bool* held) {
    std::lock_guard lock(mutex);
    return applyLocked(changes, held);
}

void Protector::Defer(std::span<const ProtectionChange> changes) {
    std::lock_guard lock(mutex);
    for (const auto& change : changes) {
        ++counts.deferred;
        if (!pending.empty()) {
            auto& last = pending.back();
            if (last.protection == change.protection && last.address + last.size == change.address) {
                last.size += change.size;
                continue;
            }
        }
        pending.push_back(change);
    }
}

std::size_t Protector::Flush() {
    std::lock_guard lock(mutex);
    std::vector<ProtectionChange> taken;
    taken.swap(pending);
    return applyLocked(taken);
}

ProtectorCounts Protector::Counts() const {
    std::lock_guard lock(mutex);
    auto total = counts;
    const auto opened = openCalls.load(std::memory_order_relaxed);
    total.calls += opened;
    total.bytes += openBytes.load(std::memory_order_relaxed);
    total.failures += openFailures.load(std::memory_order_relaxed);
    total.held += openHeld.load(std::memory_order_relaxed);
    if (tracker.load(std::memory_order_acquire) != nullptr) total.tracked += opened;
    return total;
}

}
