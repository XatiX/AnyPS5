#include "prx/libSceAgcDriver/Unified/include/Protector.hpp"
#include <algorithm>
#include <array>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <shared_mutex>
#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <psapi.h>
#else
#include <cerrno>
#if defined(__linux__)
#include <fcntl.h>
#include <link.h>
#include "prx/libc/include/GuestArena.hpp"
#include <linux/fs.h>
#include <sys/ioctl.h>
#endif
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

#if defined(__linux__)
struct LinuxVma {
    std::uint64_t start = 0;
    std::uint64_t end = 0;
    bool readable = false;
    bool writable = false;
    bool executable = false;
    bool shared = false;
    std::uint64_t inode = 0;
};

int linuxMapsFd() {
    static const int fd = ::open("/proc/self/maps", O_RDONLY | O_CLOEXEC);
    return fd;
}

bool linuxScanProcMaps(std::uint64_t queryAddr, bool coveringOrNext, LinuxVma& out) {
    auto* file = std::fopen("/proc/self/maps", "r");
    if (file == nullptr) return false;
    char line[512];
    bool found = false;
    while (std::fgets(line, sizeof(line), file) != nullptr) {
        char* endPtr = nullptr;
        const std::uint64_t start = std::strtoull(line, &endPtr, 16);
        if (endPtr == line || *endPtr != '-') continue;
        char* dashPtr = endPtr + 1;
        const std::uint64_t stop = std::strtoull(dashPtr, &endPtr, 16);
        if (endPtr == dashPtr || stop <= queryAddr) continue;
        if (!coveringOrNext && start > queryAddr) break;
        while (*endPtr == ' ') ++endPtr;
        const char r = endPtr[0];
        const char w = r != '\0' ? endPtr[1] : '\0';
        const char x = w != '\0' ? endPtr[2] : '\0';
        const char s = x != '\0' ? endPtr[3] : '\0';
        if (r == '\0' || w == '\0' || x == '\0' || s == '\0') break;
        endPtr += 4;
        (void)std::strtoull(endPtr, &endPtr, 16);
        while (*endPtr == ' ') ++endPtr;
        while (*endPtr != '\0' && *endPtr != ' ') ++endPtr;
        const std::uint64_t ino = std::strtoull(endPtr, &endPtr, 10);
        out = {start, stop, r == 'r', w == 'w', x == 'x', s == 's', ino};
        found = true;
        break;
    }
    std::fclose(file);
    return found;
}

bool linuxQueryVma(std::uint64_t queryAddr, bool coveringOrNext, LinuxVma& out) {
#ifdef PROCMAP_QUERY
    static std::atomic<int> ioctlMode{0};
    const int mode = ioctlMode.load(std::memory_order_relaxed);
    if (mode >= 0) {
        const int fd = linuxMapsFd();
        if (fd >= 0) {
            procmap_query query{};
            query.size = sizeof(query);
            query.query_flags = coveringOrNext ? PROCMAP_QUERY_COVERING_OR_NEXT_VMA : 0u;
            query.query_addr = queryAddr;
            if (::ioctl(fd, PROCMAP_QUERY, &query) == 0) {
                if (mode == 0) ioctlMode.store(1, std::memory_order_relaxed);
                out.start = query.vma_start;
                out.end = query.vma_end;
                out.readable = (query.vma_flags & PROCMAP_QUERY_VMA_READABLE) != 0;
                out.writable = (query.vma_flags & PROCMAP_QUERY_VMA_WRITABLE) != 0;
                out.executable = (query.vma_flags & PROCMAP_QUERY_VMA_EXECUTABLE) != 0;
                out.shared = (query.vma_flags & PROCMAP_QUERY_VMA_SHARED) != 0;
                out.inode = query.inode;
                return true;
            }
            if (errno == ENOENT) {
                if (mode == 0) ioctlMode.store(1, std::memory_order_relaxed);
                return false;
            }
            if (errno == ENOTTY || errno == EINVAL || errno == EOPNOTSUPP) ioctlMode.store(-1, std::memory_order_relaxed);
        }
    }
#endif
    return linuxScanProcMaps(queryAddr, coveringOrNext, out);
}
#endif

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
#elif defined(__linux__)
        dl_iterate_phdr([](dl_phdr_info* info, std::size_t, void* data) -> int {
            if (info->dlpi_name != nullptr && info->dlpi_name[0] != '\0') return 0;
            auto* out = static_cast<ImageRange*>(data);
            std::uint64_t low = ~std::uint64_t{0};
            std::uint64_t high = 0;
            for (std::uint32_t i = 0; i < info->dlpi_phnum; ++i) {
                const auto& phdr = info->dlpi_phdr[i];
                if (phdr.p_type != PT_LOAD || phdr.p_memsz == 0) continue;
                const std::uint64_t start = static_cast<std::uint64_t>(info->dlpi_addr) + phdr.p_vaddr;
                const std::uint64_t stop = start + phdr.p_memsz;
                low = std::min(low, pageDown(start));
                high = std::max(high, pageUp(stop));
            }
            if (low < high) {
                out->begin = low;
                out->end = high;
            }
            return 1;
        }, &found);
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
    std::shared_lock lock(mutex);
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
    return probe(address, nullptr, nullptr);
#endif
}

#ifndef _WIN32
bool Protector::probe(std::uint64_t address, ProbeWalk* walk, std::uint64_t* pidCalls) {
    std::byte probe{};
    const iovec local{&probe, 1};
    const iovec remote{reinterpret_cast<void*>(static_cast<std::uintptr_t>(address)), 1};
    int pid = 0;
#ifdef __linux__
    if (walk) pid = walk->pid;
#endif
    if (pid <= 0) {
        pid = ::getpid();
        if (pidCalls) ++*pidCalls;
        if (walk && pid > 0) walk->pid = pid;
    }
    return ::process_vm_readv(pid, &local, 1, &remote, 1, 0) == 1;
}
#endif

void Protector::QueryReadableBatch(std::span<const std::uint64_t> addresses, std::vector<std::uint8_t>& readable) {
    readable.resize(addresses.size());
    if (addresses.empty()) return;
#ifdef _WIN32
    constexpr std::size_t ChunkPages = 1024u;
    std::array<PSAPI_WORKING_SET_EX_INFORMATION, ChunkPages> info;
    const auto process = GetCurrentProcess();
    std::uint64_t vmaBegin = 0;
    std::uint64_t vmaEnd = 0;
    std::uint8_t vmaReadable = 0;
    for (std::size_t base = 0; base < addresses.size(); base += ChunkPages) {
        const auto count = std::min(ChunkPages, addresses.size() - base);
        bool allCached = vmaBegin < vmaEnd;
        for (std::size_t k = 0; k < count; ++k) {
            const auto aligned = pageDown(addresses[base + k]);
            if (aligned < vmaBegin || aligned >= vmaEnd) allCached = false;
            info[k].VirtualAddress = reinterpret_cast<PVOID>(static_cast<std::uintptr_t>(aligned));
            info[k].VirtualAttributes.Flags = 0;
        }
        if (allCached) {
            std::fill_n(readable.begin() + static_cast<std::ptrdiff_t>(base), count, vmaReadable);
            continue;
        }
        const bool ok = K32QueryWorkingSetEx(process, info.data(), static_cast<DWORD>(count * sizeof(PSAPI_WORKING_SET_EX_INFORMATION))) != 0;
        for (std::size_t k = 0; k < count; ++k) {
            if (ok && info[k].VirtualAttributes.Valid != 0) {
                const auto protection = static_cast<DWORD>(info[k].VirtualAttributes.Win32Protection);
                const auto held = protection & 0xffu;
                readable[base + k] = ((protection & PAGE_GUARD) == 0 && held != PAGE_NOACCESS && held != 0) ? 1u : 0u;
            } else {
                const auto addr = pageDown(addresses[base + k]);
                if (addr < vmaBegin || addr >= vmaEnd) {
                    MEMORY_BASIC_INFORMATION memory{};
                    if (VirtualQuery(reinterpret_cast<const void*>(static_cast<std::uintptr_t>(addr)), &memory, sizeof(memory)) == sizeof(memory)) {
                        vmaBegin = reinterpret_cast<std::uint64_t>(memory.BaseAddress);
                        vmaEnd = vmaBegin + memory.RegionSize;
                        const auto access = memory.Protect & 0xffu;
                        vmaReadable = (memory.State == MEM_COMMIT && (memory.Protect & PAGE_GUARD) == 0 && access != PAGE_NOACCESS && access != 0) ? 1u : 0u;
                    } else {
                        vmaBegin = addr;
                        vmaEnd = addr + PageBytes;
                        vmaReadable = 0u;
                    }
                }
                readable[base + k] = vmaReadable;
            }
        }
    }
#elif defined(__linux__)
    std::uint64_t vmaBegin = 0;
    std::uint64_t vmaEnd = 0;
    std::uint8_t vmaReadable = 0;
    for (std::size_t i = 0; i < addresses.size(); ++i) {
        const auto addr = pageDown(addresses[i]);
        if (addr < vmaBegin || addr >= vmaEnd) {
            LinuxVma vma{};
            if (!linuxQueryVma(addr, true, vma)) {
                vmaBegin = addr;
                vmaEnd = ~std::uint64_t{0};
                vmaReadable = 0u;
            } else if (vma.start > addr) {
                vmaBegin = addr;
                vmaEnd = vma.start;
                vmaReadable = 0u;
            } else {
                vmaBegin = vma.start;
                vmaEnd = vma.end;
                vmaReadable = vma.readable ? 1u : 0u;
            }
        }
        readable[i] = vmaReadable;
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
#elif defined(__linux__)
    LinuxVma vma{};
    if (!linuxQueryVma(address, false, vma)) return "free";
    if (!vma.readable && !vma.writable && !vma.executable) return "reserved";
    if (vma.shared) return "mapped";
    if (vma.inode != 0u) return "image";
    return "private";
#else
    static_cast<void>(address);
    return "unknown";
#endif
}

bool Protector::SectionBacked(std::uint64_t address) {
#ifdef _WIN32
    MEMORY_BASIC_INFORMATION memory{};
    return VirtualQuery(reinterpret_cast<const void*>(address), &memory, sizeof(memory)) == sizeof(memory) && memory.State == MEM_COMMIT && memory.Type == MEM_MAPPED;
#elif defined(__linux__)
    LinuxVma vma{};
    return linuxQueryVma(address, false, vma) && (vma.readable || vma.writable || vma.executable) && vma.shared;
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
#elif defined(__linux__)
    const auto end = address + size;
    for (auto cursor = address; cursor < end;) {
        LinuxVma vma{};
        if (!linuxQueryVma(cursor, true, vma) || vma.start >= end) break;
        const auto from = std::max(cursor, vma.start);
        const auto stop = std::min(end, vma.end);
        if (vma.readable && from < stop) {
            if (!readable.empty() && readable.back().address + readable.back().size == from) readable.back().size += stop - from;
            else readable.push_back({from, stop - from});
        }
        cursor = stop;
    }
#else
    const auto end = address + size;
    for (auto cursor = address; cursor < end;) {
        const auto stop = std::min<std::uint64_t>(end, pageDown(cursor) + PageBytes);
        if (Readable(cursor)) {
            if (!readable.empty() && readable.back().address + readable.back().size == cursor) readable.back().size += stop - cursor;
            else readable.push_back({cursor, stop - cursor});
        }
        cursor = stop;
    }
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
#elif defined(__linux__)
    LinuxVma vma{};
    if (!linuxQueryVma(pageDown(address), false, vma) || !vma.readable) return false;
    begin = vma.start;
    end = vma.end;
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
    bool done = mprotect(reinterpret_cast<void*>(address), static_cast<std::size_t>(size), flags) == 0;
    if (!done && errno == ENOMEM) {
        done = true;
        bool any = false;
        const auto end = address + size;
#if defined(__linux__)
        for (auto cursor = address; cursor < end;) {
            LinuxVma vma{};
            if (!linuxQueryVma(cursor, true, vma) || vma.start >= end) {
                counts.skippedBytes += end - cursor;
                break;
            }
            if (vma.start > cursor) {
                counts.skippedBytes += vma.start - cursor;
                cursor = vma.start;
            }
            const auto stop = std::min(end, vma.end);
            ++counts.splitCalls;
            any = true;
            if (mprotect(reinterpret_cast<void*>(cursor), static_cast<std::size_t>(stop - cursor), flags) != 0) done = false;
            cursor = stop;
        }
#else
        for (auto cursor = address; cursor < end;) {
            const auto stop = std::min<std::uint64_t>(end, pageDown(cursor) + PageBytes);
            if (mprotect(reinterpret_cast<void*>(cursor), static_cast<std::size_t>(stop - cursor), flags) == 0) {
                ++counts.splitCalls;
                any = true;
            } else if (errno == ENOMEM) {
                counts.skippedBytes += stop - cursor;
            } else {
                done = false;
            }
            cursor = stop;
        }
#endif
        done = done && any;
    }
#endif
    if (!done) ++counts.failures;
    return done;
}

void Protector::KeepStacksDirty(PageTable& pages, StackQuery query, std::function<void()> reopened) {
    std::lock_guard lock(mutex);
    stackPages = &pages;
    stackQuery = query;
    stackReopened = std::move(reopened);
}

void Protector::reopenStacks(const ProtectionChange& change) {
    std::vector<ProtectionChange> opened;
    bool dirtied = false;
    const auto limit = change.address + change.size;
    std::uintptr_t begin = 0;
    std::uintptr_t end = 0;
    for (std::uintptr_t at = change.address; at < limit && stackQuery(at, limit - at, &begin, &end); at = end) {
        for (auto page = std::max<std::uint64_t>(begin, change.address) & ~(PageBytes - 1); page < std::min<std::uint64_t>(end, limit); page += PageBytes) {
            dirtied = stackPages->HandleWrite(page, opened) || dirtied;
        }
    }
    for (const auto& run : opened) static_cast<void>(protect(run.address, run.size, run.protection, nullptr));
    if (dirtied) stackReopened();
}

std::size_t Protector::applyLocked(std::span<const ProtectionChange> changes, bool* held) {
    std::size_t calls = 0;
    for (const auto& change : changes) {
        if (change.size == 0) continue;
        if (change.protection == Protection::ReadWrite) {
            calls += protect(change.address, change.size, change.protection, held) ? 1 : 0;
            continue;
        }
        bool kept = false;
        auto cursor = change.address;
        const auto end = change.address + change.size;
        auto it = excluded.upper_bound(cursor);
        if (it != excluded.begin()) --it;
        for (; cursor < end && it != excluded.end() && it->first < end; ++it) {
            if (it->second <= cursor) continue;
            if (it->first > cursor) calls += protect(cursor, it->first - cursor, change.protection, &kept) ? 1 : 0;
            const auto skippedEnd = std::min(end, it->second);
            counts.neverArmed += skippedEnd - std::max(cursor, it->first);
            cursor = skippedEnd;
        }
        if (cursor < end) calls += protect(cursor, end - cursor, change.protection, &kept) ? 1 : 0;
        if (!kept) continue;
        if (held != nullptr) *held = true;
        if (stackQuery != nullptr) reopenStacks(change);
    }
    return calls;
}

bool Protector::ArmPlanes(std::span<const ProtectionChange> prior) {
    std::lock_guard lock(mutex);
    for (const auto& change : prior) {
        const auto address = change.address;
        const auto size = change.size;
        const auto end = address + size;
        if (!size || end < address || ((address | size) & (PageBytes - 1u)) != 0u ||
            clipsGameImage(address, size, static_cast<std::uint32_t>(Protection::NoAccess), "a plane")) return false;
        const auto it = excluded.lower_bound(end);
        if (it != excluded.begin() && std::prev(it)->second > address) return false;
#ifdef _WIN32
        for (auto cursor = address; cursor < end;) {
            MEMORY_BASIC_INFORMATION memory{};
            if (VirtualQuery(reinterpret_cast<const void*>(cursor), &memory, sizeof(memory)) != sizeof(memory) ||
                memory.State != MEM_COMMIT) return false;
            cursor = reinterpret_cast<std::uintptr_t>(memory.BaseAddress) + memory.RegionSize;
        }
#endif
    }
#if defined(__linux__)
    const auto track = tracker.load(std::memory_order_acquire);
    if (track == nullptr) return false;
    if (track == GuestArena::GuestArenaTrackProtect_nid_no_patch) {
        try {
            std::vector<GuestArena::PlaneSpan> planes;
            planes.reserve(prior.size());
            for (const auto& change : prior) planes.push_back({change.address, change.size});
            const bool armed = GuestArena::GuestArenaTryArmPlanes_nid_no_patch(planes.data(), planes.size());
            ++counts.calls;
            ++counts.tracked;
            for (const auto& change : prior) counts.bytes += change.size;
            if (!armed) ++counts.failures;
            return armed;
        } catch (...) {
            ++counts.failures;
            return false;
        }
    }
#endif
    for (std::size_t index = 0; index < prior.size(); ++index) {
        const auto& change = prior[index];
        const auto skipped = counts.skippedBytes;
        bool held = false;
        if (protect(change.address, change.size, Protection::NoAccess, &held) && !held && counts.skippedBytes == skipped) continue;
        for (const auto& undo : prior.first(index + 1)) {
            const auto before = counts.skippedBytes;
            if (!protect(undo.address, undo.size, undo.protection, nullptr) || counts.skippedBytes != before) {
                std::fprintf(stderr, "[recode-protect] failed to restore plane protection at 0x%llx+0x%llx\n",
                             static_cast<unsigned long long>(undo.address), static_cast<unsigned long long>(undo.size));
            }
        }
        return false;
    }
    return !prior.empty();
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
    std::shared_lock lock(mutex);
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
