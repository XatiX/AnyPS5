#include "prx/libc/include/WindowsMappings.hpp"
#include <algorithm>
#include <array>
#include <atomic>
#include <cstdio>
#include <set>
#include <source_location>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

static void Require(bool value, std::source_location location = std::source_location::current()) {
    if (!value) throw std::runtime_error("Windows mappings plain host write regression at " + std::to_string(location.line()));
}

static constexpr std::size_t Granule = GuestArena::WindowsMappings::PlainGranuleBytes;

static std::set<std::uintptr_t> Collected(GuestArena::WindowsMappings& mappings, std::uintptr_t address, std::size_t bytes) {
    std::vector<void*> pages(bytes / 4096 + 64);
    std::size_t count = pages.size();
    Require(mappings.Collect(address, bytes, pages.data(), &count, true));
    std::set<std::uintptr_t> result;
    for (std::size_t index = 0; index < count; ++index) result.insert(reinterpret_cast<std::uintptr_t>(pages[index]) & ~std::uintptr_t{4095});
    return result;
}

static std::set<std::uintptr_t> KnownZeroPages(GuestArena::WindowsMappings& mappings, std::uintptr_t address, std::size_t bytes) {
    std::set<std::uintptr_t> zero;
    mappings.KnownZero(address, bytes, [](void* context, std::uintptr_t begin, std::uintptr_t end) {
        for (auto page = begin; page < end; page += 4096) static_cast<std::set<std::uintptr_t>*>(context)->insert(page);
    }, &zero);
    return zero;
}

struct Region {
    unsigned char* reserved = nullptr;
    std::uintptr_t start = 0;
    std::size_t bytes = 0;
};

static Region ReserveAligned(GuestArena::WindowsMappings& mappings, std::size_t bytes) {
    Region region;
    region.bytes = bytes;
    region.reserved = static_cast<unsigned char*>(mappings.Reserve(nullptr, 2 * bytes));
    Require(region.reserved != nullptr);
    region.start = (reinterpret_cast<std::uintptr_t>(region.reserved) + bytes - 1) & ~static_cast<std::uintptr_t>(bytes - 1);
    return region;
}

static void ReleaseRegion(GuestArena::WindowsMappings& mappings, const Region& region) {
    mappings.Reset(reinterpret_cast<void*>(region.start), region.bytes);
    Require(VirtualFree(region.reserved, 2 * region.bytes, MEM_RELEASE | MEM_COALESCE_PLACEHOLDERS));
    Require(VirtualFree(region.reserved, 0, MEM_RELEASE));
}

static void CheckPrivateMemoryIsPlain() {
    auto& mappings = GuestArena::WindowsMappings::Get();
    auto* memory = static_cast<unsigned char*>(VirtualAlloc(nullptr, 4 * Granule, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
    Require(memory != nullptr);
    const auto address = reinterpret_cast<std::uintptr_t>(memory) + 100;
    Require(!mappings.PlainInterest(address, 64));
    Require(mappings.TryBeginPlainHostWrite(address, 64));
    Require(mappings.PlainWriteOpen(address + 32, 4) && !mappings.PlainWriteOpen(address + 64, 4));
    memory[100] = 5;
    Require(mappings.EndPlainHostWrite(address, 64));
    Require(!mappings.PlainWriteOpen(address, 64));
    Require(!mappings.EndPlainHostWrite(address, 64));
    std::array<std::uintptr_t, GuestArena::WindowsMappings::PlainDepth + 1> nested{};
    std::size_t opened = 0;
    for (std::size_t index = 0; index < nested.size(); ++index) {
        nested[index] = address + 256 * (index + 1);
        if (mappings.TryBeginPlainHostWrite(nested[index], 8)) ++opened;
    }
    Require(opened == GuestArena::WindowsMappings::PlainDepth);
    for (std::size_t index = 0; index < opened; ++index) Require(mappings.EndPlainHostWrite(nested[index], 8));
    Require(!mappings.TryBeginPlainHostWrite(address, (GuestArena::WindowsMappings::PlainGranulesAtMost + 1) * Granule));
    Require(VirtualFree(memory, 0, MEM_RELEASE));
}

static void CheckViewsAreInterest() {
    auto& mappings = GuestArena::WindowsMappings::Get();
    const auto region = ReserveAligned(mappings, 4 * Granule);
    const auto section = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0, 4 * Granule, nullptr);
    Require(section != nullptr);
    auto* base = reinterpret_cast<unsigned char*>(region.start);
    mappings.Map(base, 2 * Granule, section, 0, PAGE_READWRITE, true, true);
    Require(mappings.PlainInterest(region.start + 8, 8));
    Require(!mappings.TryBeginPlainHostWrite(region.start + 8, 8));
    Require(!mappings.PlainWriteOpen(region.start, 2 * Granule));
    Require(mappings.BeginHostWrite(region.start + 8, 8));
    base[8] = 1;
    mappings.EndHostWrite(region.start + 8, 8);
    Require(mappings.PlainInterest(region.start + 8, 8));
    mappings.Reset(base, 2 * Granule);
    mappings.Commit(base, 2 * Granule, PAGE_READWRITE, Granule, true);
    Require(mappings.PlainInterest(region.start + 8, 8));
    Require(mappings.BeginHostWrite(region.start + 8, 8));
    base[8] = 2;
    mappings.EndHostWrite(region.start + 8, 8);
    Require(!mappings.PlainInterest(region.start + 8, 8));
    Require(mappings.TryBeginPlainHostWrite(region.start + 8, 8));
    base[8] = 3;
    Require(mappings.EndPlainHostWrite(region.start + 8, 8));
    ReleaseRegion(mappings, region);
    mappings.ForgetSection(section);
    CloseHandle(section);
}

static std::set<DWORD> ProtectionsIn(std::uintptr_t start, std::size_t bytes) {
    std::set<DWORD> found;
    for (auto page = start; page < start + bytes; page += 4096) {
        MEMORY_BASIC_INFORMATION memory{};
        Require(VirtualQuery(reinterpret_cast<const void*>(page), &memory, sizeof(memory)) == sizeof(memory));
        found.insert(memory.Protect);
    }
    return found;
}

static void CheckTrackedProtectionCoversViews(bool resident) {
    constexpr std::size_t View = 0x4000;
    auto& mappings = GuestArena::WindowsMappings::Get();
    const auto region = ReserveAligned(mappings, 8 * Granule);
    const auto section = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_EXECUTE_READWRITE, 0, 8 * Granule, nullptr);
    Require(section != nullptr);
    auto* base = reinterpret_cast<unsigned char*>(region.start);
    mappings.Map(base, 2 * Granule, section, 0, PAGE_READWRITE, true, resident);
    mappings.Map(base + 2 * Granule, 2 * Granule, section, 2 * Granule, PAGE_READWRITE, true, resident);
    mappings.Commit(base + 4 * Granule, 2 * Granule, PAGE_READWRITE, 2 * Granule, true);
    const auto bytes = 6 * Granule;
    bool held = true;
    Require(mappings.TrackProtect(region.start, bytes, GuestArena::WindowsMappings::CapReadOnly, &held) && !held);
    Require(ProtectionsIn(region.start, bytes) == std::set<DWORD>{PAGE_READONLY});
    const auto hole = region.start + View + 4096;
    Require(mappings.TrackProtect(hole, 2 * View, GuestArena::WindowsMappings::CapNoAccess, &held));
    Require(ProtectionsIn(hole, 2 * View) == std::set<DWORD>{PAGE_NOACCESS});
    Require(ProtectionsIn(region.start, hole - region.start) == std::set<DWORD>{PAGE_READONLY});
    Require(ProtectionsIn(hole + 2 * View, region.start + bytes - hole - 2 * View) == std::set<DWORD>{PAGE_READONLY});
    mappings.SetProtection(region.start + 2 * Granule, View, PAGE_READONLY);
    Require(mappings.TrackProtect(region.start, bytes, GuestArena::WindowsMappings::CapNone, &held) && held);
    Require(ProtectionsIn(region.start, 2 * Granule) == std::set<DWORD>{PAGE_READWRITE});
    Require(ProtectionsIn(region.start + 2 * Granule, View) == std::set<DWORD>{PAGE_READONLY});
    Require(ProtectionsIn(region.start + 2 * Granule + View, bytes - 2 * Granule - View) == std::set<DWORD>{PAGE_READWRITE});
    ReleaseRegion(mappings, region);
    mappings.ForgetSection(section);
    CloseHandle(section);
}

static void CheckZeroMarksAndCollect() {
    auto& mappings = GuestArena::WindowsMappings::Get();
    const auto region = ReserveAligned(mappings, 4 * Granule);
    auto* base = reinterpret_cast<unsigned char*>(region.start);
    Require(mappings.BeginHostWrite(region.start, 4 * Granule));
    mappings.EndHostWrite(region.start, 4 * Granule);
    mappings.Commit(base, 4 * Granule, PAGE_READWRITE, 4 * Granule, true);
    Require(!mappings.PlainInterest(region.start, 4 * Granule));
    Require(KnownZeroPages(mappings, region.start, 4 * Granule).size() == 4 * Granule / 4096);
    Collected(mappings, region.start, 4 * Granule);
    const auto page = region.start + Granule + 4096;
    Require(mappings.TryBeginPlainHostWrite(page + 16, 16));
    const auto whileOpen = KnownZeroPages(mappings, region.start, 4 * Granule);
    Require(!whileOpen.contains(page) && whileOpen.contains(page + 4096));
    Require(Collected(mappings, region.start, 4 * Granule).contains(page));
    base[page - region.start + 16] = 9;
    Require(mappings.EndPlainHostWrite(page + 16, 16));
    const auto after = KnownZeroPages(mappings, region.start, 4 * Granule);
    Require(!after.contains(page) && after.contains(page + 4096));
    Require(Collected(mappings, region.start, 4 * Granule).contains(page));
    Require(Collected(mappings, region.start, 4 * Granule).empty());
    ReleaseRegion(mappings, region);
}

static void CheckOwnedArmingRacesPlainWrites() {
    auto& mappings = GuestArena::WindowsMappings::Get();
    const auto region = ReserveAligned(mappings, 4 * Granule);
    auto* base = reinterpret_cast<unsigned char*>(region.start);
    mappings.Commit(base, 4 * Granule, PAGE_READWRITE, 4 * Granule, true);
    const auto block = region.start + Granule;
    std::uint64_t word = 0;
    Require(mappings.TryBeginPlainHostWrite(block + 64, 8));
    Require(!mappings.ArmOwned(block, GuestArena::WindowsMappings::PlainGranuleBytes, &word, 1, GuestArena::WindowsMappings::OwnedPrivate));
    Require(mappings.EndPlainHostWrite(block + 64, 8));
    Require(mappings.ArmOwned(block, Granule, &word, 1, GuestArena::WindowsMappings::OwnedPrivate));
    Require(mappings.OwnedUnchanged(block, Granule, &word, 1));
    Require(mappings.PlainInterest(block + 64, 8) && !mappings.TryBeginPlainHostWrite(block + 64, 8));
    Require(mappings.BeginHostWrite(block + 64, 8));
    base[Granule + 64] = 4;
    mappings.EndHostWrite(block + 64, 8);
    Require(!mappings.OwnedUnchanged(block, Granule, &word, 1));
    Require(!mappings.PlainInterest(block + 64, 8));
    Require(mappings.TryBeginPlainHostWrite(block + 64, 8));
    Require(mappings.EndPlainHostWrite(block + 64, 8));
    ReleaseRegion(mappings, region);
}

static void CheckStress() {
    constexpr std::size_t granules = 32;
    constexpr std::size_t privateBytes = Granule - 0x4000;
    constexpr int writers = 4;
    constexpr int rounds = 3000;
    auto& mappings = GuestArena::WindowsMappings::Get();
    const auto region = ReserveAligned(mappings, granules * Granule);
    for (std::size_t granule = 0; granule < granules; ++granule) mappings.Commit(reinterpret_cast<void*>(region.start + granule * Granule), privateBytes, PAGE_READWRITE, 0x4000, true);
    const auto collectPrivate = [&](std::set<std::uintptr_t>& into) {
        for (std::size_t granule = 0; granule < granules; ++granule) {
            for (const auto page : Collected(mappings, region.start + granule * Granule, privateBytes)) into.insert(page);
        }
    };
    std::set<std::uintptr_t> ignored;
    collectPrivate(ignored);
    std::atomic<bool> stop{false};
    std::atomic<std::size_t> failures{0};
    std::atomic<std::size_t> plainWrites{0};
    std::atomic<std::size_t> mapped{0};
    std::array<std::vector<std::uintptr_t>, writers> written;
    std::set<std::uintptr_t> collected;
    std::thread mutator([&] {
        std::uint32_t state = 77;
        while (!stop.load()) {
            state = state * 1664525u + 1013904223u;
            const auto granule = region.start + (state >> 8) % granules * Granule;
            auto* view = reinterpret_cast<void*>(granule + privateBytes);
            const auto section = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0, 0x4000, nullptr);
            if (section == nullptr) {
                ++failures;
                return;
            }
            mappings.Map(view, 0x4000, section, 0, PAGE_READWRITE, true, true);
            ++mapped;
            std::uint64_t word = 0;
            if (mappings.ArmOwned(granule, Granule, &word, 1, GuestArena::WindowsMappings::OwnedPrivate) && !mappings.OwnedUnchanged(granule, Granule, &word, 1)) std::this_thread::yield();
            collectPrivate(collected);
            mappings.Reset(view, 0x4000);
            mappings.ForgetSection(section);
            CloseHandle(section);
        }
    });
    std::vector<std::thread> threads;
    for (int worker = 0; worker < writers; ++worker) {
        threads.emplace_back([&, worker] {
            std::uint32_t state = 0x9e3779b9u * static_cast<std::uint32_t>(worker + 1);
            for (int round = 0; round < rounds; ++round) {
                state = state * 1664525u + 1013904223u;
                const auto granule = region.start + (state >> 8) % granules * Granule;
                const auto address = granule + ((state >> 4) % (privateBytes / 64)) * 64 + static_cast<std::size_t>(worker) * 8;
                const bool plain = mappings.TryBeginPlainHostWrite(address, 8);
                if (!plain && !mappings.BeginHostWrite(address, 8)) {
                    ++failures;
                    continue;
                }
                const auto value = (static_cast<std::uint64_t>(worker) << 32) | static_cast<std::uint32_t>(round);
                *reinterpret_cast<volatile std::uint64_t*>(address) = value;
                if (*reinterpret_cast<volatile std::uint64_t*>(address) != value) ++failures;
                if (plain) {
                    ++plainWrites;
                    if (!mappings.EndPlainHostWrite(address, 8)) ++failures;
                } else {
                    mappings.EndHostWrite(address, 8);
                }
                written[worker].push_back(address & ~std::uintptr_t{4095});
            }
        });
    }
    for (auto& thread : threads) thread.join();
    stop.store(true);
    mutator.join();
    collectPrivate(collected);
    Require(failures.load() == 0);
    Require(plainWrites.load() != 0 && mapped.load() != 0);
    for (const auto& pages : written) {
        for (const auto page : pages) Require(collected.contains(page));
    }
    for (std::size_t granule = 0; granule < granules; ++granule) Require(!mappings.PlainWriteOpen(region.start + granule * Granule, Granule));
    ReleaseRegion(mappings, region);
}

static void CheckThreadExitReleasesPlainSlot() {
    auto& mappings = GuestArena::WindowsMappings::Get();
    auto* memory = static_cast<unsigned char*>(VirtualAlloc(nullptr, 2 * Granule, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
    Require(memory != nullptr);
    const auto address = reinterpret_cast<std::uintptr_t>(memory) + 64;
    const std::size_t threadsToRun = GuestArena::WindowsMappings::PlainThreads + 32;
    std::atomic<std::size_t> successes{0};
    for (std::size_t index = 0; index < threadsToRun; ++index) {
        std::thread worker([&] {
            if (mappings.TryBeginPlainHostWrite(address, 16)) {
                if (mappings.PlainWriteOpen(address, 16) && mappings.EndPlainHostWrite(address, 16)) {
                    successes.fetch_add(1, std::memory_order_relaxed);
                }
            }
        });
        worker.join();
    }
    Require(successes.load() == threadsToRun);
    Require(!mappings.PlainWriteOpen(address, 16));
    Require(VirtualFree(memory, 0, MEM_RELEASE));
}

int main() {
    try {
        CheckPrivateMemoryIsPlain();
        CheckViewsAreInterest();
        CheckTrackedProtectionCoversViews(true);
        CheckTrackedProtectionCoversViews(false);
        CheckZeroMarksAndCollect();
        CheckOwnedArmingRacesPlainWrites();
        CheckThreadExitReleasesPlainSlot();
        CheckStress();
    } catch (const std::exception& error) {
        std::fprintf(stderr, "%s\n", error.what());
        return 1;
    }
    std::puts("Windows mappings plain host write tests passed");
    return 0;
}
