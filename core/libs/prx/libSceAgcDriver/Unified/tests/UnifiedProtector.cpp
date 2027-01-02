#include "prx/libSceAgcDriver/Unified/include/Protector.hpp"
#include "prx/libSceAgcDriver/Unified/include/CpuCacheProfile.hpp"
#include "prx/libSceAgcDriver/Unified/include/MemoryCore.hpp"
#include "prx/libSceAgcDriver/Unified/include/PageHash.hpp"
#include <algorithm>
#include <array>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <string_view>
#include <cstring>
#include <latch>
#include <span>
#include <thread>
#include <unordered_set>
#include <vector>
#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include "prx/libc/include/GuestAllocations.hpp"
#include "prx/libc/include/GuestArena.hpp"
#else
#include <sys/mman.h>
#ifdef __linux__
#include <cerrno>
#include <sys/wait.h>
#include <unistd.h>
#endif
#include "prx/libc/include/GuestArena.hpp"
#endif

using namespace AgcDriver::Unified;

namespace {

int failures = 0;

void Expect(bool condition, const char* what) {
    if (condition) return;
    std::fprintf(stderr, "FAIL: %s\n", what);
    ++failures;
}

std::vector<DirtyRange> consumeIn(PageTable& pages, std::span<const std::pair<std::uint64_t, std::uint64_t>> spans, const PageTable::ConsumeCallbacks& callbacks = {}) {
    std::vector<ProtectionChange> changes;
    return pages.ConsumeDirtyIn(spans, changes, callbacks);
}

struct TrackedCall {
    std::uintptr_t address;
    std::size_t bytes;
    std::uint32_t protection;
};

std::vector<TrackedCall> trackedCalls;

bool fakeTracker(std::uintptr_t address, std::size_t bytes, std::uint32_t protection, bool* held) {
    trackedCalls.push_back({address, bytes, protection});
    *held = protection == static_cast<std::uint32_t>(Protection::ReadWrite) && address == 0x20000;
    return true;
}

#ifdef __linux__
void testGuardedCopyStopsAtUnreadablePages() {
    auto* data = static_cast<std::byte*>(::mmap(nullptr, 4u * PageBytes, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0));
    Expect(data != MAP_FAILED, "guarded copy fixture mapped");
    if (data == MAP_FAILED) return;
    const auto base = reinterpret_cast<std::uintptr_t>(data);
    std::memset(data, 0x3c, PageBytes);
    std::memset(data + PageBytes, 0xa5, PageBytes);
    std::vector<std::byte> copied(PageBytes + 137u);
    Expect(MemoryCore::TryCopyGuest(base + 17u, copied.data(), copied.size()), "a copy across two readable pages");
    Expect(copied.front() == std::byte{0x3c} && copied.back() == std::byte{0xa5}, "the copied bytes");
    Expect(::mprotect(data + 2u * PageBytes, PageBytes, PROT_NONE) == 0, "take the third page's access");
    Expect(!MemoryCore::TryCopyGuest(base + 2u * PageBytes, copied.data(), 64u), "no copy from a page without access");
    Expect(!MemoryCore::TryCopyGuest(base + PageBytes + 100u, copied.data(), PageBytes), "no copy that runs into a page without access");
    Expect(::munmap(data + 3u * PageBytes, PageBytes) == 0, "unmap the fourth page");
    Expect(!MemoryCore::TryCopyGuest(base + 3u * PageBytes, copied.data(), PageBytes), "no copy from an unmapped page");
    Expect(::mprotect(data + 2u * PageBytes, PageBytes, PROT_READ) == 0, "give the third page's access back");
    Expect(MemoryCore::TryCopyGuest(base + 2u * PageBytes, copied.data(), PageBytes), "a copy once the page is readable again");
    ::munmap(data, 3u * PageBytes);
}

void testRepeatedVertexHashes() {
    auto* data = static_cast<unsigned char*>(::mmap(nullptr, PageBytes, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0));
    Expect(data != MAP_FAILED, "vertex hash fixture mapped");
    if (data == MAP_FAILED) return;
    const auto base = reinterpret_cast<std::uintptr_t>(data);
    auto& core = MemoryCore::Get();
    core.Pages().SetWindowed(true);
    core.Register(base, PageBytes);
    for (unsigned i = 0; i < PageTable::BusyAfterWrites; ++i) {
        core.AdvanceFrame();
        core.PrepareHostWrite(base, PageBytes);
        Expect(!core.ConsumeDirty().empty(), "vertex promotion write reported");
    }
    const bool busy = core.Pages().HasBusyIn(base, PageBytes);
    Expect(busy, "vertex page remains writable during repeated consumes");
    if (busy) {
        VertexPageHashes cache;
        const std::array<std::pair<std::uint64_t, std::uint64_t>, 1> span{{{base, PageBytes}}};
        const auto consume = [&](bool changed) {
            core.BumpConsumeEpoch();
            const auto ranges = core.ConsumeDirtyIn(span, &cache);
            Expect(changed ? ranges.size() == 1 && ranges.front() == DirtyRange{base, PageBytes} : ranges.empty(),
                "vertex consume reports exactly the changed input");
        };
        for (unsigned i = 0; i < 32; ++i) consume(false);
        const auto initial = cache.hashed;
        Expect(initial + cache.reused == 32 && cache.failed == 0, "every busy vertex visit sampled");
        for (const auto at : std::array<std::size_t, 3>{0, PageBytes / 2, PageBytes - 1}) {
            data[at] = 73;
            consume(true);
            consume(false);
            data[at] = 0;
            consume(true);
        }
        Expect(cache.hashed + cache.reused == 41, "changed and restored bytes still sampled");
        const auto before = cache.hashed;
        ++cache.generation.mapping;
        consume(false);
        ++cache.generation.allocation;
        consume(false);
        ++cache.generation.residency;
        consume(false);
        Expect(cache.hashed == before + 3, "mapping, allocation and binding changes recompute the hash");
        const auto prior = cache.hashed;
        Expect(::mprotect(data, PageBytes, PROT_NONE) == 0, "vertex page made unreadable");
        consume(false);
        Expect(cache.failed == 1 && cache.hashed == prior, "failed sample cannot reuse a hash");
        const bool restored = ::mprotect(data, PageBytes, PROT_READ | PROT_WRITE) == 0;
        if (restored) {
            consume(false);
            Expect(cache.hashed == prior + 1, "failed sample invalidates the prior copy");
            data[PageBytes - 1] = 18;
            core.BumpConsumeEpoch();
            Expect(!core.ConsumeDirtyIn(span).empty(), "uncached consume sees a change");
            data[PageBytes - 1] = 0;
            consume(true);
        } else {
            Expect(false, "vertex page restored");
        }
        Expect(initial == 1 && cache.reused >= 31, "32 equal vertex reads require only one hash");
        if (restored) {
            core.BumpConsumeEpoch();
            Expect(core.ConsumeDirtyIn(span).empty(), "a probe keeps an equal page clean");
            data[0] = 41;
            core.BumpConsumeEpoch();
            Expect(core.ConsumeDirtyIn(span) == std::vector<DirtyRange>{{base, PageBytes}}, "a probe reports a changed page");
            Expect(::mprotect(data, PageBytes, PROT_NONE) == 0, "the page is made unreadable");
            core.BumpConsumeEpoch();
            Expect(core.ConsumeDirtyIn(span).empty(), "an unreadable page is not reported");
            Expect(::mprotect(data, PageBytes, PROT_READ | PROT_WRITE) == 0, "the page is made readable again");
            core.BumpConsumeEpoch();
            static_cast<void>(core.ConsumeDirtyIn(span));
            data[0] = 91;
            Expect(core.ConsumeDirtyIn(span).empty(), "same-epoch write is skipped");
            core.BumpConsumeEpoch();
            Expect(core.ConsumeDirtyIn(span) == std::vector<DirtyRange>{{base, PageBytes}}, "bumped epoch detects same-epoch write");
            data[0] = 0;
            consume(true);
        }
    }
    core.Unregister(base, PageBytes);
    core.Pages().SetWindowed(false);
    ::munmap(data, PageBytes);
}
#endif

void testTrackerTakesEveryChange() {
    Protector protector;
    protector.Track(fakeTracker);
    protector.NeverArm(0x11000, PageBytes);
    const std::vector<ProtectionChange> arm{{0x10000, 3 * PageBytes, Protection::ReadOnly}};
    bool held = false;
    Expect(protector.Apply(arm, &held) == 2 && !held, "arming around a never-armed page makes two tracked calls");
    Expect(trackedCalls.size() == 2 && trackedCalls[0].address == 0x10000 && trackedCalls[0].bytes == PageBytes && trackedCalls[1].address == 0x12000 && trackedCalls[1].protection == static_cast<std::uint32_t>(Protection::ReadOnly), "the tracker sees the armed pieces only");
    const std::vector<ProtectionChange> open{{0x20000, PageBytes, Protection::ReadWrite}};
    Expect(protector.Apply(open, &held) == 1 && held, "an open the tracker keeps protected is reported as held");
    Expect(protector.Counts().tracked == 3 && protector.Counts().held == 1, "tracked and held calls are counted");
    protector.Track(nullptr);
    trackedCalls.clear();
}

bool stackRefusingTracker(std::uintptr_t address, std::size_t bytes, std::uint32_t protection, bool* held) {
    *held = protection != static_cast<std::uint32_t>(Protection::ReadWrite) && address < 0x42000 && address + bytes > 0x41000;
    return true;
}

bool fakeStackQuery(std::uintptr_t address, std::size_t bytes, std::uintptr_t* begin, std::uintptr_t* end) {
    if (address >= 0x42000 || address + bytes <= 0x41000) return false;
    *begin = 0x41000;
    *end = 0x42000;
    return true;
}

void testRefusedArmKeepsStackPagesDirty() {
    PageTable pages;
    Protector protector;
    int reopened = 0;
    protector.Track(stackRefusingTracker);
    protector.KeepStacksDirty(pages, fakeStackQuery, [&] { ++reopened; });
    bool held = false;
    protector.Apply(pages.Register(0x40000, 3 * PageBytes), &held);
    std::vector<ProtectionChange> changes;
    static_cast<void>(pages.ConsumeDirty(changes));
    protector.Apply(changes, &held);
    Expect(held && reopened != 0, "a refused arm is reported and reopens the stack page");
    Expect(pages.StateOf(0x41000) == PageState::CpuDirty && pages.StateOf(0x40000) == PageState::CpuClean, "only the stack page stays dirty");
    changes.clear();
    const auto ranges = pages.ConsumeDirty(changes);
    Expect(ranges.size() == 1 && ranges[0].address == 0x41000 && ranges[0].size == PageBytes, "a write to a stack page after a refused arm is seen");
}

#ifdef __linux__
std::vector<std::pair<std::uintptr_t, std::size_t>> hostWrites;

void testNoteStackReportsLiftedPagesAsWritten() {
    void* const mapped = ::mmap(nullptr, 3 * PageBytes, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    Expect(mapped != MAP_FAILED, "stack pages reserved");
    if (mapped == MAP_FAILED) return;
    const auto base = reinterpret_cast<std::uintptr_t>(mapped);
    GuestArena::GuestArenaSetGpuHostWriteHook_nid_no_patch([](std::uintptr_t address, std::size_t bytes) { hostWrites.emplace_back(address, bytes); });
    bool held = false;
    Expect(GuestArena::GuestArenaTrackProtect_nid_no_patch(base + PageBytes, PageBytes, 1, &held) && !held, "the page is armed");
    GuestArena::GuestArenaNoteStack_nid_postfix(mapped, 3 * PageBytes);
    Expect(hostWrites.size() == 1 && hostWrites[0].first == base + PageBytes && hostWrites[0].second == PageBytes, "lifting an arm under a new stack reports the page written");
    GuestArena::GuestArenaForgetStack_nid_postfix(mapped, 3 * PageBytes);
    GuestArena::GuestArenaSetGpuHostWriteHook_nid_no_patch(nullptr);
    ::munmap(mapped, 3 * PageBytes);
}
#endif

void testReadableRangesSkipsNoAccessPages() {
#ifdef _WIN32
    auto* mapped = VirtualAlloc(nullptr, 4 * PageBytes, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    Expect(mapped != nullptr, "readable-ranges pages reserved");
    if (mapped == nullptr) return;
    const auto base = reinterpret_cast<std::uint64_t>(mapped);
#else
    void* mapped = ::mmap(nullptr, 4 * PageBytes, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    Expect(mapped != MAP_FAILED, "readable-ranges pages reserved");
    if (mapped == MAP_FAILED) return;
    const auto base = reinterpret_cast<std::uint64_t>(mapped);
#endif
    Protector protector;
    const std::vector<ProtectionChange> changes{
        {base + PageBytes, PageBytes, Protection::NoAccess},
        {base + 3 * PageBytes, PageBytes, Protection::NoAccess},
    };
    Expect(protector.Apply(changes) == 2, "two pages marked no-access");
    const auto ranges = Protector::ReadableRanges(base, 4 * PageBytes);
    Expect(ranges.size() == 2 && ranges[0].address == base && ranges[0].size == PageBytes && ranges[1].address == base + 2 * PageBytes && ranges[1].size == PageBytes, "ReadableRanges skips no-access pages");
    const std::vector<ProtectionChange> reopen{{base, 4 * PageBytes, Protection::ReadWrite}};
    protector.Apply(reopen);
#ifdef _WIN32
    VirtualFree(mapped, 0, MEM_RELEASE);
#else
    ::munmap(mapped, 4 * PageBytes);
#endif
}

void testQueryReadableBatchAcrossLargeUnfaultedSpans() {
    constexpr std::size_t TotalPages = 2500u;
    constexpr std::size_t ReadablePages = 1500u;
#ifdef _WIN32
    auto* reserved = VirtualAlloc(nullptr, TotalPages * PageBytes, MEM_RESERVE, PAGE_NOACCESS);
    Expect(reserved != nullptr, "batch span reserved");
    if (reserved == nullptr) return;
    const auto base = reinterpret_cast<std::uint64_t>(reserved);
    Expect(VirtualAlloc(reserved, ReadablePages * PageBytes, MEM_COMMIT, PAGE_READWRITE) != nullptr, "batch readable prefix committed");
#else
    void* reserved = ::mmap(nullptr, TotalPages * PageBytes, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    Expect(reserved != MAP_FAILED, "batch span reserved");
    if (reserved == MAP_FAILED) return;
    const auto base = reinterpret_cast<std::uint64_t>(reserved);
    Expect(::mprotect(reserved, ReadablePages * PageBytes, PROT_READ | PROT_WRITE) == 0, "batch readable prefix opened");
#endif
    *reinterpret_cast<volatile std::uint8_t*>(base) = 1u;
    Protector protector;
    const std::vector<ProtectionChange> blocked{{base + 10u * PageBytes, PageBytes, Protection::NoAccess}};
    Expect(protector.Apply(blocked) == 1, "one page inside committed prefix marked no-access");
    std::vector<std::uint64_t> addresses(TotalPages);
    for (std::size_t i = 0; i < TotalPages; ++i) addresses[i] = base + i * PageBytes;
    std::vector<std::uint8_t> out;
    Protector::QueryReadableBatch(addresses, out);
    bool exact = out.size() == TotalPages;
    for (std::size_t i = 0; i < TotalPages && exact; ++i) {
        const std::uint8_t expected = (i < ReadablePages && i != 10u) ? 1u : 0u;
        if (out[i] != expected) exact = false;
    }
    Expect(exact, "QueryReadableBatch classifies resident, demand-zero, no-access, and reserved pages across chunks");
    const std::vector<ProtectionChange> reopen{{base + 10u * PageBytes, PageBytes, Protection::ReadWrite}};
    protector.Apply(reopen);
#ifdef _WIN32
    VirtualFree(reserved, 0, MEM_RELEASE);
#else
    ::munmap(reserved, TotalPages * PageBytes);
#endif
}

#ifdef _WIN32
constexpr std::uint64_t Pages = 16;

std::uint64_t reserve() {
    return reinterpret_cast<std::uint64_t>(VirtualAlloc(nullptr, Pages * PageBytes, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
}

void release(std::uint64_t base) {
    VirtualFree(reinterpret_cast<void*>(base), 0, MEM_RELEASE);
}

DWORD protectionAt(std::uint64_t address) {
    MEMORY_BASIC_INFORMATION info{};
    VirtualQuery(reinterpret_cast<const void*>(address), &info, sizeof(info));
    return info.Protect;
}

void testApplySkipsNeverArmedPages() {
    const auto base = reserve();
    Expect(base != 0, "host pages are reserved");
    if (base == 0) return;
    Protector protector;
    protector.NeverArm(base + 2 * PageBytes, PageBytes);
    protector.NeverArm(base + 3 * PageBytes + 0x10, 0x20);
    Expect(protector.NeverArmed(base + 3 * PageBytes) && !protector.NeverArmed(base + 4 * PageBytes), "adjacent never-arm ranges merge to whole pages");
    const std::vector<ProtectionChange> changes{{base, 6 * PageBytes, Protection::ReadOnly}};
    Expect(protector.Apply(changes) == 2, "one armed run before and one after the excluded pages");
    Expect(protectionAt(base) == PAGE_READONLY && protectionAt(base + PageBytes) == PAGE_READONLY, "pages before the exclusion are read-only");
    Expect(protectionAt(base + 2 * PageBytes) == PAGE_READWRITE && protectionAt(base + 3 * PageBytes) == PAGE_READWRITE, "excluded pages stay open");
    Expect(protectionAt(base + 5 * PageBytes) == PAGE_READONLY && protectionAt(base + 6 * PageBytes) == PAGE_READWRITE, "the run after ends where the change ends");
    Expect(protector.Counts().neverArmed == 2 * PageBytes, "two excluded pages counted");
    const std::vector<ProtectionChange> open{{base, 6 * PageBytes, Protection::ReadWrite}};
    Expect(protector.Apply(open) == 1 && protectionAt(base) == PAGE_READWRITE, "opening ignores exclusions and takes one call");
    protector.AllowArm(base + 2 * PageBytes, PageBytes);
    Expect(!protector.NeverArmed(base + 2 * PageBytes) && protector.NeverArmed(base + 3 * PageBytes), "allowing one page keeps the rest excluded");
    release(base);
}

void testDeferredChangesFlushAsRuns() {
    const auto base = reserve();
    if (base == 0) return;
    Protector protector;
    for (std::uint64_t page = 0; page < 4; ++page) {
        const ProtectionChange change{base + page * PageBytes, PageBytes, Protection::NoAccess};
        protector.Defer(std::span(&change, 1));
    }
    Expect(protectionAt(base) == PAGE_READWRITE, "deferred changes are not applied yet");
    Expect(protector.Flush() == 1, "four adjacent deferred pages flush in one call");
    Expect(protectionAt(base) == PAGE_NOACCESS && protectionAt(base + 3 * PageBytes) == PAGE_NOACCESS && protectionAt(base + 4 * PageBytes) == PAGE_READWRITE, "the flushed run covers exactly the deferred pages");
    Expect(protector.Flush() == 0, "a second flush has nothing to do");
    Expect(protector.Counts().failures == 0, "no protection call failed");
    release(base);
}

std::atomic<int> routed{0};
std::atomic<int> recoveredReads{0};

LONG WINAPI routeToGuestArena(EXCEPTION_POINTERS* info) {
    if (GuestArena::GuestArenaHandleGpuFault_nid_no_patch(info)) {
        routed.fetch_add(1);
        return EXCEPTION_CONTINUE_EXECUTION;
    }
    if (GuestArena::GuestArenaRecoverRead_nid_no_patch(info)) {
        recoveredReads.fetch_add(1);
        return EXCEPTION_CONTINUE_EXECUTION;
    }
    return EXCEPTION_CONTINUE_SEARCH;
}

void testWriteFaultOpensACleanPage() {
    const auto base = reserve();
    if (base == 0) return;
    auto& core = MemoryCore::Get();
    core.Register(base, 4 * PageBytes);
    const auto first = core.ConsumeDirty();
    Expect(first.size() == 1 && first[0].size == 4 * PageBytes, "the registered range uploads once");
    Expect(protectionAt(base + PageBytes) == PAGE_READONLY, "consumed pages are armed");
    _putenv_s("APS5_PROTECT_TRACKING", "");
    Expect(!core.Install(), "an image without the framed mark refuses write faults");
    _putenv_s("APS5_PROTECT_TRACKING", "1");
    _putenv_s("APS5_NO_PROTECT_TRACKING", "1");
    Expect(!core.Install(), "the off switch refuses write faults even when forced");
    _putenv_s("APS5_NO_PROTECT_TRACKING", "");
    Expect(core.Install(), "forcing write faults installs the handler");
    void* handler = AddVectoredExceptionHandler(1, routeToGuestArena);
    auto* bytes = reinterpret_cast<volatile std::uint8_t*>(base + PageBytes + 8);
    *bytes = 0x5a;
    RemoveVectoredExceptionHandler(handler);
    core.Uninstall();
    Expect(*bytes == 0x5a, "the faulting write completes after the page opens");
    Expect(routed.load() >= 1 && core.Counts().writesOpened == 1, "the write fault goes through the guest arena to the memory core");
    Expect(protectionAt(base + PageBytes) == PAGE_READWRITE && protectionAt(base) == PAGE_READONLY, "only the written page opens");
    Expect(core.Pages().StateOf(base + PageBytes) == PageState::CpuDirty, "the written page is dirty");
    const auto second = core.ConsumeDirty();
    Expect(second.size() == 1 && second[0].address == base + PageBytes && second[0].size == PageBytes, "the next consume uploads only the written page");
    Expect(protectionAt(base + 2 * PageBytes) == PAGE_READONLY, "an untouched page stays armed");
    core.PrepareHostWrite(base + 2 * PageBytes + 0x10, PageBytes);
    Expect(protectionAt(base + 2 * PageBytes) == PAGE_READWRITE && protectionAt(base + 3 * PageBytes) == PAGE_READWRITE, "a host write opens every clean page it covers before it runs");
    Expect(core.Counts().hostWritesOpened == 2, "both pages are counted as opened by the host write");
    const auto third = core.ConsumeDirty();
    Expect(third.size() == 1 && third[0].address == base + 2 * PageBytes && third[0].size == 2 * PageBytes, "the pages the host wrote are uploaded at the next consume");
    Expect(protectionAt(base) == PAGE_READONLY, "an untouched page stays armed before import");
    Expect(core.OpenCleanForImport(base, PageBytes), "open clean for import reopens an armed page");
    Expect(protectionAt(base) == PAGE_READWRITE, "the clean page opened for import is writable");
    Expect(!core.OpenCleanForImport(base, PageBytes), "reopening an already dirty page reports no clean change");
    core.Unregister(base, 4 * PageBytes);
    Expect(protectionAt(base) == PAGE_READWRITE, "unregistering opens the pages");
    release(base);
}

void testRangedConsumeAnnouncesBeforeItCleans() {
    const auto base = reserve();
    if (base == 0) return;
    auto& core = MemoryCore::Get();
    core.Register(base, 4 * PageBytes);
    struct Seen {
        std::uint64_t page = 0;
        unsigned calls = 0;
        bool dirty = true;
    } seen{base + PageBytes, 0u, true};
    const ConsumeHooks hooks{&seen, [](void* context) {
        auto& held = *static_cast<Seen*>(context);
        ++held.calls;
        held.dirty = held.dirty && MemoryCore::Get().Pages().StateOf(held.page) == PageState::CpuDirty;
    }};
    const std::array<std::pair<std::uint64_t, std::uint64_t>, 1> span{{{base + PageBytes, PageBytes}}};
    const auto first = core.ConsumeDirtyIn(span, nullptr, nullptr, 0u, hooks);
    Expect(first == std::vector<DirtyRange>{{base + PageBytes, PageBytes}}, "a ranged consume takes the dirty page of its range");
    Expect(seen.calls == 1u && seen.dirty, "it announces itself while the page is still dirty");
    Expect(core.Pages().StateOf(base) == PageState::CpuDirty, "a page beside its range stays dirty");
    static_cast<void>(core.ConsumeDirtyIn(span, nullptr, nullptr, 0u, hooks));
    Expect(seen.calls <= 2u, "each consume announces itself at most once");
    core.Unregister(base, 4 * PageBytes);
    release(base);
}

void testCoreMutexReentrancyDeclinesFault() {
    const auto base = reserve();
    if (base == 0) return;
    auto& core = MemoryCore::Get();
    core.Register(base, PageBytes);
    static_cast<void>(core.ConsumeDirty());
    Expect(!CoreMutex::HeldByThisThread(), "core mutex is not held initially");
    CoreMutex lock;
    lock.lock();
    Expect(CoreMutex::HeldByThisThread(), "locking core mutex marks it held on this thread");
    Expect(!core.HandleFault(base, false), "HandleFault declines immediately instead of self-deadlocking while the core mutex is held");
    lock.unlock();
    Expect(!CoreMutex::HeldByThisThread(), "unlocking core mutex clears the thread hold flag");
    Expect(lock.try_lock() && CoreMutex::HeldByThisThread(), "try_lock also tracks the thread hold flag");
    lock.unlock();
    Expect(!CoreMutex::HeldByThisThread(), "unlocking after try_lock clears the thread hold flag");
    core.Unregister(base, PageBytes);
    release(base);
}

std::uint64_t noAccessTargetPage = 0;

bool protectAndBlockTargetPage(std::uintptr_t address, std::size_t bytes, std::uint32_t protection, bool* held) {
    if (held != nullptr) *held = false;
    const DWORD flags = protection == static_cast<std::uint32_t>(Protection::ReadWrite) ? PAGE_READWRITE
        : protection == static_cast<std::uint32_t>(Protection::ReadOnly) ? PAGE_READONLY : PAGE_NOACCESS;
    DWORD previous = 0;
    const bool ok = VirtualProtect(reinterpret_cast<void*>(address), bytes, flags, &previous) != 0;
    if (noAccessTargetPage != 0 && protection == static_cast<std::uint32_t>(Protection::ReadOnly)
        && address <= noAccessTargetPage && address + bytes >= noAccessTargetPage + PageBytes) {
        VirtualProtect(reinterpret_cast<void*>(noAccessTargetPage), PageBytes, PAGE_NOACCESS, &previous);
    }
    return ok;
}

void testRearmedUnprovenPageMadeNoAccessDoesNotDeadlock() {
    const auto base = reserve();
    if (base == 0) return;
    auto& core = MemoryCore::Get();
    _putenv_s("APS5_NO_PROTECT_TRACKING", "");
    _putenv_s("APS5_PROTECT_TRACKING", "1");
    Expect(core.Install(), "write faults installed for rearmed-unproven test");
    core.Protection().Track(nullptr);
    core.Register(base, Pages * PageBytes);
    static_cast<void>(core.ConsumeDirty());
    void* handler = AddVectoredExceptionHandler(1, routeToGuestArena);
    *reinterpret_cast<volatile std::uint8_t*>(base + 8) = 0x11;
    *reinterpret_cast<volatile std::uint8_t*>(base + PageBytes + 8) = 0x22;
    Expect(protectionAt(base + 2 * PageBytes) == PAGE_READWRITE, "adjacent write faults grew into page 2 as unproven");
    noAccessTargetPage = base + 2 * PageBytes;
    core.Protection().Track(protectAndBlockTargetPage);
    const auto unreadableBefore = core.Counts().unreadableHashes;
    static_cast<void>(core.ConsumeDirty());
    core.Protection().Track(nullptr);
    noAccessTargetPage = 0;
    RemoveVectoredExceptionHandler(handler);
    core.Uninstall();
    Expect(core.Counts().unreadableHashes > unreadableBefore, "rearmed unproven page turned PAGE_NOACCESS during protector.Apply is skipped without deadlocking");
    DWORD previous = 0;
    VirtualProtect(reinterpret_cast<void*>(base + 2 * PageBytes), PageBytes, PAGE_READWRITE, &previous);
    core.Unregister(base, Pages * PageBytes);
    release(base);
}

void testGuardedReadRecoversUnderCoreMutexAndPreApplyMapGen() {
    const auto base = reserve();
    if (base == 0) return;
    auto& core = MemoryCore::Get();
    _putenv_s("APS5_NO_PROTECT_TRACKING", "");
    _putenv_s("APS5_PROTECT_TRACKING", "1");
    Expect(core.Install(), "write faults installed for guarded-read recovery test");
    core.Protection().Track(nullptr);
    void* handler = AddVectoredExceptionHandler(1, routeToGuestArena);

    *reinterpret_cast<std::uint64_t*>(base) = 0x1122334455667788ull;
    std::uint64_t copied = 0;
    Expect(GuestArena::GuestArenaCopyGuarded_nid_no_patch(base, &copied, sizeof(copied)) && copied == 0x1122334455667788ull, "GuestArenaCopyGuarded copies readable memory");
    DWORD previous = 0;
    Expect(VirtualProtect(reinterpret_cast<void*>(base + 4 * PageBytes), PageBytes, PAGE_NOACCESS, &previous) != 0, "probe page marked no-access");
    const auto recoveredBeforeCopy = recoveredReads.load();
    Expect(!GuestArena::GuestArenaCopyGuarded_nid_no_patch(base + 4 * PageBytes, &copied, sizeof(copied)), "GuestArenaCopyGuarded returns false on PAGE_NOACCESS");
    Expect(recoveredReads.load() > recoveredBeforeCopy, "GuestArenaCopyGuarded fault was recovered by GuestArenaRecoverRead");
    VirtualProtect(reinterpret_cast<void*>(base + 4 * PageBytes), PageBytes, PAGE_READWRITE, &previous);

    void* allocPage = reinterpret_cast<void*>(base + 8 * PageBytes);
    {
        GuestAllocations::Mutation mutation;
        mutation.Add(allocPage, PageBytes, true, true, true);
    }
    const auto mapGenBefore = GuestAllocations::GuestAllocationsMapGeneration_nid_postfix();
    std::uint64_t mapGenInsideProtect = 0;
    {
        GuestAllocations::Mutation mutation;
        mutation.Protect(allocPage, PageBytes, false, false, false, [&] {
            mapGenInsideProtect = GuestAllocations::GuestAllocationsMapGeneration_nid_postfix();
            DWORD oldProt = 0;
            VirtualProtect(allocPage, PageBytes, PAGE_NOACCESS, &oldProt);
        });
    }
    const auto mapGenAfter = GuestAllocations::GuestAllocationsMapGeneration_nid_postfix();
    Expect(mapGenInsideProtect > mapGenBefore && mapGenAfter > mapGenInsideProtect, "GuestAllocations::Protect advances mapGeneration both before apply() and at mutation end");
    {
        GuestAllocations::Mutation mutation;
        mutation.Unmap(allocPage, PageBytes, [&](const void*, std::size_t, const void*, bool) {
            DWORD oldProt = 0;
            VirtualProtect(allocPage, PageBytes, PAGE_READWRITE, &oldProt);
        });
    }

    core.Register(base, 2 * PageBytes);
    static_cast<void>(core.ConsumeDirty());
    for (int round = 0; round < 3; ++round) {
        *reinterpret_cast<volatile std::uint8_t*>(base + 16) = static_cast<std::uint8_t>(round + 1);
        static_cast<void>(core.ConsumeDirty());
    }
    Expect(core.Pages().StateOf(base) == PageState::CpuDirty, "page 0 stays busy and dirty after repeated writes");
    const std::array<std::pair<std::uint64_t, std::uint64_t>, 1> span{{{base, PageBytes}}};
    Expect(core.ConsumeDirtyIn(span).empty(), "first ConsumeDirtyIn checks unchanged busy page in current consumeEpoch");
    *reinterpret_cast<volatile std::uint32_t*>(base + 32) = 0x11223344u;
    const auto sameEpochRewrite = core.ConsumeDirtyIn(span);
    Expect(sameEpochRewrite.empty(), "ConsumeDirtyIn does not rehash busy page mid-submission within same consumeEpoch");
    core.BumpConsumeEpoch();
    const auto nextEpochRewrite = core.ConsumeDirtyIn(span);
    Expect(nextEpochRewrite.size() == 1u && nextEpochRewrite[0].address == base && nextEpochRewrite[0].size == PageBytes, "ConsumeDirtyIn detects rewrite to busy page after consumeEpoch advances");
    core.BumpConsumeEpoch();
    const auto unchangedRewrite = core.ConsumeDirtyIn(span);
    Expect(unchangedRewrite.empty(), "ConsumeDirtyIn reports empty when busy page is unchanged in new consumeEpoch");
    core.BumpConsumeEpoch();
    Expect(VirtualProtect(reinterpret_cast<void*>(base), PageBytes, PAGE_NOACCESS, &previous) != 0, "busy page forced PAGE_NOACCESS without advancing mapGeneration");
    const auto unreadableBefore = core.Counts().unreadableHashes;
    const auto recoveredBeforeConsume = recoveredReads.load();
    static_cast<void>(core.ConsumeDirtyIn(span));
    Expect(core.Counts().unreadableHashes > unreadableBefore && recoveredReads.load() > recoveredBeforeConsume, "ConsumeDirtyIn recovers from a hardware fault under MemoryCore::mutex when readablePageFast is stale");

    RemoveVectoredExceptionHandler(handler);
    core.Uninstall();
    VirtualProtect(reinterpret_cast<void*>(base), PageBytes, PAGE_READWRITE, &previous);
    core.Unregister(base, 2 * PageBytes);
    release(base);
}
#endif

void testCpuDirtyTrackedIn() {
    PageTable table;
    constexpr std::uint64_t Base = 0x200000000ull;
    Expect(!table.CpuDirtyTrackedIn(Base, PageBytes), "Untracked page returns false for CpuDirtyTrackedIn");
    table.Reserve(Base, 4u * PageBytes);
    Expect(!table.CpuDirtyTrackedIn(Base, PageBytes), "Reserved page returns false for CpuDirtyTrackedIn");
    static_cast<void>(table.MakeResident(Base, 3u * PageBytes));
    std::vector<ProtectionChange> changes;
    static_cast<void>(table.ConsumeDirty(changes));
    Expect(!table.CpuDirtyTrackedIn(Base, PageBytes), "CpuClean page returns false for CpuDirtyTrackedIn");
    Expect(table.HandleWrite(Base, changes), "HandleWrite marks page 0 CpuDirty");
    Expect(table.CpuDirtyTrackedIn(Base, PageBytes), "CpuDirty page returns true for CpuDirtyTrackedIn");
    Expect(table.CpuDirtyTrackedIn(Base, 2u * PageBytes), "Mixed CpuDirty + CpuClean returns true for CpuDirtyTrackedIn");
    Expect(!table.CpuDirtyTrackedIn(Base, 4u * PageBytes), "Mixed CpuDirty + Reserved returns false for CpuDirtyTrackedIn");
    static_cast<void>(table.MarkGpuOwned(Base + PageBytes, PageBytes));
    Expect(!table.CpuDirtyTrackedIn(Base + PageBytes, PageBytes), "GpuOwned page returns false for CpuDirtyTrackedIn");
    Expect(!table.CpuDirtyTrackedIn(Base, 2u * PageBytes), "Mixed CpuDirty + GpuOwned returns false for CpuDirtyTrackedIn");
    Expect(!table.CpuDirtyTrackedIn(Base, 0u), "Zero bytes returns false for CpuDirtyTrackedIn");
}

void testNoFaultsInRejectsWatchedPages() {
    PageTable pages;
    const std::uint64_t base = 0x50000000ull;
    const std::uint64_t size = 16u * 1024u;
    pages.NoteGpuWritten(base, size);
    Expect(pages.NoFaultsIn(base, size, 32768u), "NoFaultsIn clean range");
    pages.MarkWatched(base, size, 1u);
    Expect(!pages.NoFaultsIn(base, size, 32768u), "NoFaultsIn rejects watched range");
    pages.ClearWatched(base, size);
    Expect(pages.NoFaultsIn(base, size, 32768u), "NoFaultsIn restored after ClearWatched");

    const std::uint64_t largeBase = 0x51000000ull;
    const std::uint64_t largeSize = 512u * 4096u;
    pages.NoteGpuWritten(largeBase, largeSize);
    Expect(pages.NoFaultsIn(largeBase, largeSize, 32768u), "NoFaultsIn clean 2 MiB range");
    pages.MarkWatched(largeBase, largeSize, 1u);
    Expect(!pages.NoFaultsIn(largeBase, largeSize, 32768u), "NoFaultsIn rejects watched 2 MiB range");
    pages.ClearWatched(largeBase, largeSize);
    Expect(pages.NoFaultsIn(largeBase, largeSize, 32768u), "NoFaultsIn 2 MiB restored after ClearWatched");
}

void testNoFreshDirtyInAndFaultDrainToListed() {
    PageTable pages;
    const std::uint64_t base = 0x60000000ull;
    const std::uint64_t size = 16u * 1024u;
    pages.NoteGpuWritten(base, size);
    Expect(pages.NoFreshDirtyIn(base, size), "NoFreshDirtyIn clean range");
    pages.MarkWatched(base, size, 1u);
    Expect(!pages.NoFaultsIn(base, size), "NoFaultsIn rejects watched range");
    Expect(!pages.NoFreshDirtyIn(base, size), "NoFreshDirtyIn defaults to rejecting watched range");
    Expect(pages.NoFreshDirtyIn(base, size, 262144u, false), "NoFreshDirtyIn allows watched range when includeWatched=false");
    Expect(!pages.NoFreshDirtyIn(base, size, 262144u, true), "NoFreshDirtyIn rejects watched range when includeWatched=true");
    const std::array<std::pair<std::uint64_t, std::uint64_t>, 1> watchedSpan{{{base, size}}};
    Expect(!pages.NoDirtyIn(watchedSpan, 262144u), "NoDirtyIn rejects watched range when dirtyPages==0");
    std::vector<std::pair<std::uint64_t, std::uint64_t>> watchedDirtyOut;
    std::uint64_t watchedQuiet = 0;
    std::uint64_t watchedLocked = 0;
    pages.DirtyRangesIn(watchedSpan, true, watchedDirtyOut, watchedQuiet, watchedLocked);
    Expect(watchedDirtyOut.size() == 1u && watchedDirtyOut[0].first == base, "DirtyRangesIn reports watched range dirty when dirtyPages==0");
    pages.ClearWatched(base, size);

    constexpr std::uint64_t trackedBase = 0x220000000ull;
    pages.Reserve(trackedBase, 4u * PageBytes);
    static_cast<void>(pages.MakeResident(trackedBase, 4u * PageBytes));
    std::vector<ProtectionChange> changes;
    static_cast<void>(pages.ConsumeDirty(changes));
    Expect(pages.NoFreshDirtyIn(trackedBase, 4u * PageBytes), "NoFreshDirtyIn clean resident range");

    const auto epochBeforeFault = pages.DirtyMutationEpoch();
    Expect(pages.BeginWriteFault(trackedBase), "BeginWriteFault on P0 succeeds");
    Expect(pages.DirtyMutationEpoch() > epochBeforeFault, "BeginWriteFault bumps DirtyMutationEpoch");
    Expect(pages.HasPendingFaults(), "HasPendingFaults true while opening");
    Expect(!pages.NoFreshDirtyIn(trackedBase, 4u * PageBytes), "NoFreshDirtyIn rejects opening/faulted page");

    std::vector<std::pair<std::uint64_t, std::uint64_t>> dirtyOut;
    std::uint64_t quietCount = 0;
    std::uint64_t lockedCount = 0;
    const std::array<std::pair<std::uint64_t, std::uint64_t>, 1> r0{{{trackedBase, PageBytes}}};
    pages.DirtyRangesIn(r0, true, dirtyOut, quietCount, lockedCount);
    Expect(dirtyOut.size() == 1u && dirtyOut[0].first == trackedBase, "DirtyRangesIn reports opening page dirty");

    pages.EndWriteFault(trackedBase);
    Expect(pages.HasPendingFaults(), "HasPendingFaults true while faulted bit still set");
    Expect(!pages.NoFreshDirtyIn(trackedBase, PageBytes), "NoFreshDirtyIn rejects faulted P0");

    const std::array<std::pair<std::uint64_t, std::uint64_t>, 1> r1{{{trackedBase + PageBytes, PageBytes}}};
    static_cast<void>(consumeIn(pages, r1));
    Expect(!pages.HasPendingFaults(), "Sibling ConsumeDirtyIn on P1 drained P0 fault into listed");
    Expect(!pages.NoFreshDirtyIn(trackedBase, PageBytes), "NoFreshDirtyIn STILL rejects P0 after fault drained to listed");

    const std::array<std::pair<std::uint64_t, std::uint64_t>, 1> r0Exact{{{trackedBase, PageBytes}}};
    static_cast<void>(consumeIn(pages, r0Exact));
    Expect(pages.NoFreshDirtyIn(trackedBase, 4u * PageBytes), "NoFreshDirtyIn restored after ConsumeDirtyIn consumes P0");

    pages.AdvanceFrame();
    for (std::uint8_t w = 0; w < PageTable::BusyAfterWrites; ++w) {
        Expect(pages.HandleWrite(trackedBase + 2u * PageBytes, changes), "HandleWrite on P2 succeeds");
        static_cast<void>(consumeIn(pages, std::array<std::pair<std::uint64_t, std::uint64_t>, 1>{{{trackedBase + 2u * PageBytes, PageBytes}}}));
    }
    Expect(pages.HasBusyIn(trackedBase, 4u * PageBytes), "HasBusyIn true while P2 is busy");
    Expect(pages.NoFreshDirtyIn(trackedBase, 4u * PageBytes, 262144u, false), "NoFreshDirtyIn allows busy P2 when no fresh dirty pages");
    Expect(pages.HandleWrite(trackedBase + 3u * PageBytes, changes), "HandleWrite on P3 succeeds");
    Expect(!pages.NoFreshDirtyIn(trackedBase, 4u * PageBytes, 262144u, false), "NoFreshDirtyIn rejects range when sibling P3 is fresh dirty beside busy P2");
    for (std::uint32_t f = 0; f < PageTable::QuietEpochs; ++f) pages.AdvanceFrame();
    static_cast<void>(pages.ConsumeDirty(changes, [](std::uint64_t, bool) { return false; }));
    Expect(!pages.HasBusyIn(trackedBase, 4u * PageBytes), "HasBusyIn false after ConsumeDirty rearms");

    const std::uint64_t hugeBase = 0x800000000ull;
    const std::uint64_t hugeSize = 256ull * 1024ull * 1024ull;
    Expect(pages.NoFreshDirtyIn(hugeBase, hugeSize), "NoFreshDirtyIn supports 256 MiB under default pageLimit");
}

void testConsumeDirtyInOverlappingUnsortedSpans() {
    PageTable pages;
    constexpr std::uint64_t base = 0x240000000ull;
    pages.Reserve(base, 8u * PageBytes);
    static_cast<void>(pages.MakeResident(base, 8u * PageBytes));
    std::vector<ProtectionChange> changes;
    static_cast<void>(pages.ConsumeDirty(changes));

    Expect(pages.HandleWrite(base + 0u * PageBytes, changes), "HandleWrite page 0");
    Expect(pages.HandleWrite(base + 1u * PageBytes, changes), "HandleWrite page 1");
    Expect(pages.HandleWrite(base + 4u * PageBytes, changes), "HandleWrite page 4");
    Expect(pages.HandleWrite(base + 5u * PageBytes, changes), "HandleWrite page 5");

    const std::array<std::pair<std::uint64_t, std::uint64_t>, 4> spans{{
        {base + 4u * PageBytes, 3u * PageBytes},
        {base + 0u * PageBytes, 3u * PageBytes},
        {base + 1u * PageBytes, 4u * PageBytes},
        {base + 4u * PageBytes, 2u * PageBytes},
    }};
    const auto dirty = consumeIn(pages, spans);
    Expect(dirty.size() == 2u, "ConsumeDirtyIn merges overlapping unsorted spans into two coalesced runs");
    if (dirty.size() == 2u) {
        Expect(dirty[0].address == base && dirty[0].size == 2u * PageBytes, "first coalesced dirty run matches pages 0..1");
        Expect(dirty[1].address == base + 4u * PageBytes && dirty[1].size == 2u * PageBytes, "second coalesced dirty run matches pages 4..5");
    }
}

#ifdef _WIN32
void testListedDirtyTransitionsBumpDirtyEpoch() {
    const auto base = reinterpret_cast<std::uint64_t>(VirtualAlloc(nullptr, 2u * PageBytes, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
    Expect(base != 0u, "VirtualAlloc for dirtyEpoch test");
    if (base == 0u) return;
    auto& core = MemoryCore::Get();
    const auto dirtyEpoch = [&] { return core.WriteFaultEpoch() + core.Pages().DirtyMutationEpoch(); };
    const auto d0 = dirtyEpoch();
    core.Register(base, PageBytes);
    const auto d1 = dirtyEpoch();
    Expect(d1 > d0, "MemoryCore::Register bumps dirty epoch");
    Expect(!core.Pages().NoFreshDirtyIn(base, PageBytes), "NoFreshDirtyIn rejects registered dirty page");

    core.Reserve(base + PageBytes, PageBytes);
    core.MakeResident(base + PageBytes, PageBytes);
    const auto d2 = dirtyEpoch();
    Expect(d2 > d1, "MemoryCore::MakeResident bumps dirty epoch");
    Expect(!core.Pages().NoFreshDirtyIn(base + PageBytes, PageBytes), "NoFreshDirtyIn rejects resident dirty page");

    static_cast<void>(core.ConsumeDirtyQuick());
    const auto cBefore = core.ConsumeEpoch();
    const auto d3 = dirtyEpoch();
    Expect(core.OpenCleanForImport(base, PageBytes), "OpenCleanForImport opens CpuClean page");
    const auto d4 = dirtyEpoch();
    Expect(core.ConsumeEpoch() > cBefore, "MemoryCore::OpenCleanForImport bumps ConsumeEpoch");
    Expect(d4 > d3, "MemoryCore::OpenCleanForImport bumps dirty epoch");
    Expect(!core.Pages().NoFreshDirtyIn(base, PageBytes), "NoFreshDirtyIn rejects OpenCleanForImport dirty page");

    static_cast<void>(core.ConsumeDirtyQuick());
    const auto cHostBefore = core.ConsumeEpoch();
    const auto dHostBefore = dirtyEpoch();
    Expect(core.TryPrepareHostWrite(base, PageBytes), "TryPrepareHostWrite on clean page succeeds");
    Expect(core.ConsumeEpoch() > cHostBefore, "TryPrepareHostWrite bumps ConsumeEpoch");
    Expect(dirtyEpoch() > dHostBefore, "TryPrepareHostWrite bumps dirty epoch");
    Expect(!core.Pages().NoFreshDirtyIn(base, PageBytes), "NoFreshDirtyIn rejects TryPrepareHostWrite dirty page");

    core.Unregister(base, 2u * PageBytes);
    VirtualFree(reinterpret_cast<void*>(base), 0, MEM_RELEASE);
}

void testHostWriteScopedBusyInvalidation() {
    const auto base = reinterpret_cast<std::uint64_t>(VirtualAlloc(nullptr, 3u * PageBytes, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
    Expect(base != 0u, "VirtualAlloc for testHostWriteScopedBusyInvalidation");
    if (base == 0u) return;
    auto& core = MemoryCore::Get();
    core.SetStagedHashes(true);
    core.Register(base, 3u * PageBytes);
    const auto pageA = base;
    const auto pageB = base + PageBytes;
    const auto pageC = base + 2u * PageBytes;
    auto* bytesA = reinterpret_cast<volatile std::uint8_t*>(pageA);
    auto* bytesB = reinterpret_cast<volatile std::uint8_t*>(pageB);
    auto* bytesC = reinterpret_cast<volatile std::uint8_t*>(pageC);
    static_cast<void>(core.ConsumeDirty());
    for (std::uint8_t round = 1; round <= PageTable::BusyAfterWrites; ++round) {
        core.AdvanceFrame();
        Expect(core.TryPrepareHostWrite(pageA, PageBytes) && core.TryPrepareHostWrite(pageB, PageBytes), "prepare pages A and B for busy promotion");
        *bytesA = round;
        *bytesB = static_cast<std::uint8_t>(round + 10u);
        static_cast<void>(core.ConsumeDirty());
    }
    Expect(core.Pages().HasBusyIn(pageA, PageBytes) && core.Pages().HasBusyIn(pageB, PageBytes), "pages A and B are promoted to busy");
    std::vector<std::byte> stagedA(PageBytes);
    std::vector<std::byte> stagedB(PageBytes);
    std::memcpy(stagedA.data(), reinterpret_cast<const void*>(pageA), PageBytes);
    std::memcpy(stagedB.data(), reinterpret_cast<const void*>(pageB), PageBytes);
    core.StageBusy(pageA, stagedA);
    core.StageBusy(pageB, stagedB);
    const std::array<std::pair<std::uint64_t, std::uint64_t>, 1> spanA{{{pageA, PageBytes}}};
    const std::array<std::pair<std::uint64_t, std::uint64_t>, 1> spanB{{{pageB, PageBytes}}};
    core.BumpConsumeEpoch();
    Expect(core.ConsumeDirtyIn(spanA).empty(), "initial busy check on page A is unchanged");
    Expect(core.ConsumeDirtyIn(spanB).empty(), "initial busy check on page B is unchanged");
    const auto epochBefore = core.BusyCheckEpoch();
    Expect(core.Pages().AlreadyCheckedIn(spanA, epochBefore, 262144u) && core.Pages().AlreadyCheckedIn(spanB, epochBefore, 262144u), "both busy pages are marked checked");
    Expect(core.TryPrepareHostWrite(pageC, 64u), "TryPrepareHostWrite on unrelated page C succeeds");
    *bytesC = 0x42u;
    Expect(core.BusyCheckEpoch() == epochBefore, "TryPrepareHostWrite on unrelated page preserves BusyCheckEpoch");
    Expect(core.Pages().AlreadyCheckedIn(spanA, epochBefore, 262144u) && core.Pages().AlreadyCheckedIn(spanB, epochBefore, 262144u), "unrelated host write keeps pages A and B checked");
    const std::array<std::pair<std::uint64_t, std::uint64_t>, 1> spanC{{{pageC, PageBytes}}};
    static_cast<void>(core.ConsumeDirtyIn(spanC));
    Expect(core.TryPrepareHostWrite(pageA, 64u), "TryPrepareHostWrite on busy page A succeeds");
    *bytesA = 0x77u;
    Expect(core.BusyCheckEpoch() == epochBefore, "TryPrepareHostWrite on busy page A avoids global BusyCheckEpoch bump");
    Expect(!core.Pages().AlreadyCheckedIn(spanA, epochBefore, 262144u), "busy page A is cleared from busyChecked");
    Expect(core.Pages().AlreadyCheckedIn(spanB, epochBefore, 262144u), "unrelated busy page B stays checked");
    const auto dirtyA = core.ConsumeDirtyIn(spanA);
    Expect(dirtyA.size() == 1u && dirtyA[0].address == pageA && dirtyA[0].size == PageBytes, "ConsumeDirtyIn detects host write to busy page A");
    std::memcpy(stagedA.data(), reinterpret_cast<const void*>(pageA), PageBytes);
    core.StageBusy(pageA, stagedA);
    core.NoteSubmissionEpoch(71u);
    Expect(core.ConsumeDirtyIn(spanB).empty(), "page B is unchanged after submission 71");
    core.NoteSubmissionEpoch(72u);
    {
        const MemoryCore::RecordingSubmission recording(71u);
        Expect(core.Pages().AlreadyCheckedIn(spanB, core.BusyCheckFloor()), "a later submission leaves the check good for submission 71");
    }
    Expect(core.BusyCheckFloor() == core.BusyCheckEpoch(), "outside a recorded operation the floor is the current epoch");
    {
        const MemoryCore::RecordingSubmission recording(72u);
        Expect(!core.Pages().AlreadyCheckedIn(spanB, core.BusyCheckFloor()), "submission 72 checks page B again");
    }
    {
        const MemoryCore::RecordingSubmission recording(73u);
        Expect(core.BusyCheckFloor() == core.BusyCheckEpoch(), "an unknown submission uses the current epoch");
    }
    {
        const MemoryCore::RecordingSubmission recording(71u);
        core.BumpConsumeEpoch();
        Expect(!core.Pages().AlreadyCheckedIn(spanB, core.BusyCheckFloor()), "a finished wait makes submission 71 check page B again");
    }
    core.BumpConsumeEpoch();
    Expect(core.ConsumeDirtyIn(spanA).empty() && core.ConsumeDirtyIn(spanB).empty(), "re-mark pages A and B checked before StageBusy and ForgetBusy");
    const auto epochMid = core.BusyCheckEpoch();
    Expect(core.Pages().AlreadyCheckedIn(spanA, epochMid, 262144u) && core.Pages().AlreadyCheckedIn(spanB, epochMid, 262144u), "pages A and B checked before partial StageBusy");
    const std::array<std::byte, 64> partialBytes{};
    core.StageBusy(pageA, partialBytes);
    Expect(core.BusyCheckEpoch() == epochMid, "partial StageBusy preserves global BusyCheckEpoch");
    Expect(!core.Pages().AlreadyCheckedIn(spanA, epochMid, 262144u), "partial StageBusy clears page A busyChecked");
    Expect(core.Pages().AlreadyCheckedIn(spanB, epochMid, 262144u), "partial StageBusy keeps unrelated page B checked");
    core.StageBusy(pageA, stagedA);
    Expect(core.ConsumeDirtyIn(spanA).empty(), "re-check page A before ForgetBusy");
    Expect(core.Pages().AlreadyCheckedIn(spanA, epochMid, 262144u), "page A checked before ForgetBusy");
    core.ForgetBusy(pageA, PageBytes);
    Expect(core.BusyCheckEpoch() == epochMid, "ForgetBusy preserves global BusyCheckEpoch");
    Expect(!core.Pages().AlreadyCheckedIn(spanA, epochMid, 262144u), "ForgetBusy clears page A busyChecked");
    Expect(core.Pages().AlreadyCheckedIn(spanB, epochMid, 262144u), "ForgetBusy keeps unrelated page B checked");
    core.AdvanceFrame();
    const auto consumeClean = core.ConsumeDirty();
    const bool bClean = std::none_of(consumeClean.begin(), consumeClean.end(), [&](const DirtyRange& r) { return r.address <= pageB && r.address + r.size > pageB; });
    Expect(bClean, "precomputed ConsumeDirty skips unchanged busy page B");
    *bytesB = 0x99u;
    core.AdvanceFrame();
    const auto consumeModified = core.ConsumeDirty();
    const bool bDirty = std::any_of(consumeModified.begin(), consumeModified.end(), [&](const DirtyRange& r) { return r.address <= pageB && r.address + r.size > pageB; });
    Expect(bDirty, "precomputed ConsumeDirty detects modified busy page B");
    core.SetStagedHashes(false);
    core.Unregister(base, 3u * PageBytes);
    VirtualFree(reinterpret_cast<void*>(base), 0, MEM_RELEASE);
}

void testWritesAfterASubmissionWaitForTheNext() {
    const auto page = reinterpret_cast<std::uint64_t>(VirtualAlloc(nullptr, PageBytes, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
    Expect(page != 0u, "VirtualAlloc for testWritesAfterASubmissionWaitForTheNext");
    if (page == 0u) return;
    auto& core = MemoryCore::Get();
    core.Register(page, PageBytes);
    static_cast<void>(core.ConsumeDirty());
    const std::array<std::pair<std::uint64_t, std::uint64_t>, 1> span{{{page, PageBytes}}};
    const auto needsCheck = [&](std::uint64_t submission) {
        const MemoryCore::RecordingSubmission recording(submission);
        return !core.Pages().AlreadyCheckedIn(span, core.BusyCheckFloor());
    };
    core.NoteSubmissionEpoch(81u);
    Expect(core.Pages().StateOf(page) == PageState::CpuClean && core.HandleFault(page, true), "the game writes a page after submission 81");
    core.NoteSubmissionEpoch(82u);
    Expect(!needsCheck(81u) && needsCheck(82u), "only submission 82 needs that write");
    {
        const MemoryCore::RecordingSubmission recording(81u);
        Expect(core.ConsumeDirtyIn(span, nullptr, nullptr, core.BusyCheckFloor()).empty() && core.Pages().StateOf(page) == PageState::CpuDirty, "submission 81 leaves the page to submission 82");
    }
    {
        const auto handed = core.SubmissionEpochOf(82u);
        const MemoryCore::RecordingSubmission recording(81u, handed);
        Expect(handed > core.SubmissionEpochOf(81u) && core.BusyCheckFloor() == handed && !core.Pages().AlreadyCheckedIn(span, core.BusyCheckFloor()), "a signal of submission 82 makes submission 81 take the write");
    }
    {
        const MemoryCore::RecordingSubmission recording(82u, core.SubmissionEpochOf(81u));
        Expect(core.BusyCheckFloor() == core.SubmissionEpochOf(82u), "a signal of an earlier submission changes nothing");
    }
    Expect(core.SubmissionEpochOf(0u) == 0u && core.SubmissionEpochOf(80u) == 0u, "an unknown submission has no floor of its own");
    core.BumpConsumeEpoch();
    Expect(needsCheck(81u), "a finished wait makes submission 81 take the write as well");
    core.AdvanceFrame();
    Expect(core.ConsumeDirtyIn(span).size() == 1u && core.Pages().StateOf(page) == PageState::CpuClean, "the write is taken");
    core.NoteSubmissionEpoch(83u);
    Expect(core.HandleFault(page, true) && !needsCheck(83u), "the game writes the page after submission 83");
    Expect(core.TryPrepareHostWrite(page, 64u) && needsCheck(83u), "a write of the driver in that page has to reach submission 83");
    core.AdvanceFrame();
    static_cast<void>(core.ConsumeDirtyIn(span));
    core.NoteSubmissionEpoch(84u);
    {
        const MemoryCore::RecordingSubmission recording(84u);
        Expect(core.Pages().StateOf(page) != PageState::CpuClean || core.HandleFault(page, true), "a thread that records an operation writes the page");
    }
    Expect(needsCheck(84u), "its own submission has to see that write");
    core.Unregister(page, PageBytes);
    VirtualFree(reinterpret_cast<void*>(page), 0, MEM_RELEASE);
}

void testPageHashGuarded() {
    const auto base = reinterpret_cast<std::uint64_t>(VirtualAlloc(nullptr, 2u * PageBytes, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
    Expect(base != 0u, "VirtualAlloc for testPageHashGuarded");
    if (base == 0u) return;

    std::memset(reinterpret_cast<void*>(base), 0x5a, PageBytes);
    std::array<std::uint64_t, 4> lanesA{1u, 2u, 3u, 4u};
    std::array<std::uint64_t, 4> lanesB = lanesA;
    Expect(GuestArena::GuestArenaPageHashGuarded_nid_no_patch(base, lanesA.data(), PageBytes), "GuestArenaPageHashGuarded hashes committed page");
    Expect(GuestArena::GuestArenaPageHashGuarded_nid_no_patch(base, lanesB.data(), PageBytes), "GuestArenaPageHashGuarded second hash succeeds");
    Expect(lanesA == lanesB, "GuestArenaPageHashGuarded is deterministic");

    *reinterpret_cast<volatile std::uint8_t*>(base + 123u) = 0x11u;
    std::array<std::uint64_t, 4> lanesC{1u, 2u, 3u, 4u};
    Expect(GuestArena::GuestArenaPageHashGuarded_nid_no_patch(base, lanesC.data(), PageBytes), "GuestArenaPageHashGuarded hashes modified page");
    Expect(lanesC != lanesA, "GuestArenaPageHashGuarded detects single-byte change");

    std::unordered_set<std::uint64_t> fills;
    std::size_t hashed = 0;
    std::uint32_t value = 0x9e3779b9u;
    for (std::size_t fill = 0; fill < 4000u; ++fill) {
        value = value * 1664525u + 1013904223u;
        auto* const words = reinterpret_cast<std::uint32_t*>(base);
        for (std::size_t word = 0; word < PageBytes / sizeof(std::uint32_t); ++word) words[word] = value;
        std::array<std::uint64_t, 4> lanes{0x9e3779b97f4a7c15ull, 0xc2b2ae3d27d4eb4full, 0x165667b19e3779f9ull, 0x27d4eb2f165667c5ull};
        if (GuestArena::GuestArenaPageHashGuarded_nid_no_patch(base, lanes.data(), PageBytes)) ++hashed;
        fills.insert(PageHash::Fold(lanes));
    }
    Expect(hashed == 4000u, "every filled page is hashed");
    Expect(fills.size() == hashed, "pages filled with different values have different hashes");

    DWORD oldProtect = 0;
    Expect(VirtualProtect(reinterpret_cast<void*>(base + PageBytes), PageBytes, PAGE_NOACCESS, &oldProtect) != 0, "VirtualProtect PAGE_NOACCESS succeeds");
    std::array<std::uint64_t, 4> lanesGuard{7u, 8u, 9u, 10u};
    const auto savedGuard = lanesGuard;
    Expect(!GuestArena::GuestArenaPageHashGuarded_nid_no_patch(base + PageBytes, lanesGuard.data(), PageBytes), "GuestArenaPageHashGuarded rejects PAGE_NOACCESS page");
    Expect(lanesGuard == savedGuard, "GuestArenaPageHashGuarded leaves lanes untouched on fault");

    VirtualFree(reinterpret_cast<void*>(base), 0, MEM_RELEASE);
}

void testTryCopyGuestAndStageBusyFilter() {
    const auto base = reinterpret_cast<std::uint64_t>(VirtualAlloc(nullptr, 4u * PageBytes, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
    Expect(base != 0u, "VirtualAlloc for testTryCopyGuestAndStageBusyFilter");
    if (base == 0u) return;

    std::memset(reinterpret_cast<void*>(base), 0x3cu, PageBytes);
    std::memset(reinterpret_cast<void*>(base + PageBytes), 0xa5u, PageBytes);
    std::vector<std::byte> copied(PageBytes + 137u);
    Expect(MemoryCore::TryCopyGuest(base + 17u, copied.data(), copied.size()), "TryCopyGuest copies across readable page boundary");
    Expect(copied.front() == std::byte{0x3cu} && copied.back() == std::byte{0xa5u}, "TryCopyGuest preserves copied bytes");

    DWORD oldProtect = 0;
    Expect(VirtualProtect(reinterpret_cast<void*>(base + 2u * PageBytes), PageBytes, PAGE_NOACCESS, &oldProtect) != 0, "VirtualProtect PAGE_NOACCESS for TryCopyGuest");
    Expect(!MemoryCore::TryCopyGuest(base + 2u * PageBytes, copied.data(), 64u), "TryCopyGuest returns false on PAGE_NOACCESS");
    Expect(!MemoryCore::TryCopyGuest(base + PageBytes + 100u, copied.data(), PageBytes), "TryCopyGuest returns false when copy crosses into PAGE_NOACCESS");
    Expect(VirtualProtect(reinterpret_cast<void*>(base + 2u * PageBytes), PageBytes, PAGE_READWRITE, &oldProtect) != 0, "restore PAGE_READWRITE");

    auto& core = MemoryCore::Get();
    core.SetStagedHashes(true);
    core.Register(base, 2u * PageBytes);
    static_cast<void>(core.ConsumeDirty());
    std::vector<std::byte> scratch(PageBytes, std::byte{0x77u});
    core.StageBusy(base + 3u * PageBytes, scratch);

    _putenv_s("APS5_NO_PROTECT_TRACKING", "");
    _putenv_s("APS5_PROTECT_TRACKING", "1");
    Expect(core.Install(), "install write faults for StageBusy filter test");
    core.Protection().Track(nullptr);
    void* handler = AddVectoredExceptionHandler(1, routeToGuestArena);
    for (int round = 0; round < 6; ++round) {
        *reinterpret_cast<volatile std::uint8_t*>(base + 16u) = static_cast<std::uint8_t>(0x10u + round);
        static_cast<void>(core.ConsumeDirty());
    }
    const bool becameBusy = core.Pages().StateOf(base) == PageState::CpuDirty;
    if (becameBusy) {
        std::memcpy(scratch.data(), reinterpret_cast<const void*>(base), PageBytes);
        core.StageBusy(base, scratch);
        core.BumpConsumeEpoch();
        const auto afterStaged = core.ConsumeDirty();
        const bool reuploaded = std::any_of(afterStaged.begin(), afterStaged.end(), [&](const DirtyRange& r) { return r.address <= base && r.address + r.size > base; });
        Expect(!reuploaded, "StageBusy updates busy hash through filter so unchanged page is not re-uploaded");
        *reinterpret_cast<volatile std::uint8_t*>(base + 16u) = 0xeeu;
        core.BumpConsumeEpoch();
        const auto afterWrite = core.ConsumeDirty();
        const bool dirtyAgain = std::any_of(afterWrite.begin(), afterWrite.end(), [&](const DirtyRange& r) { return r.address <= base && r.address + r.size > base; });
        Expect(dirtyAgain, "modified busy page is detected after StageBusy");
    }
    RemoveVectoredExceptionHandler(handler);
    core.Uninstall();
    core.Unregister(base, 2u * PageBytes);
    core.SetStagedHashes(false);
    VirtualFree(reinterpret_cast<void*>(base), 0, MEM_RELEASE);
}

void testHelpersFindEveryChangedPage() {
    constexpr std::uint64_t Pages = 1200u;
    constexpr std::uint64_t Rounds = 400u;
    auto* block = VirtualAlloc(nullptr, Pages * PageBytes, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    Expect(block != nullptr, "VirtualAlloc for the helper test");
    if (block == nullptr) return;
    const auto base = reinterpret_cast<std::uintptr_t>(block);
    const auto wordOf = [&](std::uint64_t page) { return reinterpret_cast<volatile std::uint64_t*>(base + page * PageBytes + (page % 500u) * 8u); };
    std::vector<std::byte> mirror(Pages * PageBytes);
    auto& core = MemoryCore::Get();
    core.SetStagedHashes(true);
    core.Register(base, Pages * PageBytes);
    _putenv_s("APS5_NO_PROTECT_TRACKING", "");
    _putenv_s("APS5_PROTECT_TRACKING", "1");
    Expect(core.Install(), "install write faults for the helper test");
    core.Pages().SetSleeping(false);
    core.Protection().Track(nullptr);
    void* handler = AddVectoredExceptionHandler(1, routeToGuestArena);
    const auto publish = [&](const std::vector<DirtyRange>& ranges) {
        for (const auto& range : ranges) {
            const auto part = std::span(mirror).subspan(static_cast<std::size_t>(range.address - base), static_cast<std::size_t>(range.size));
            Expect(MemoryCore::TryCopyGuest(range.address, part.data(), part.size()), "a changed page can be read");
            core.StageBusy(range.address, part);
        }
    };
    const auto held = [&](std::uint64_t page) {
        std::uint64_t value = 0;
        std::memcpy(&value, mirror.data() + page * PageBytes + (page % 500u) * 8u, sizeof(value));
        return value;
    };
    for (std::uint64_t frame = 1; frame <= 6u; ++frame) {
        core.AdvanceFrame();
        for (std::uint64_t page = 0; page < Pages; ++page) *wordOf(page) = frame;
        publish(core.ConsumeDirty());
    }
    std::uint64_t busy = 0;
    for (std::uint64_t page = 0; page < Pages; ++page) busy += core.Pages().StateOf(base + page * PageBytes) == PageState::CpuDirty ? 1u : 0u;
    Expect(busy == Pages, "pages written in every frame stay open");
    std::uint64_t missed = 0;
    for (std::uint64_t round = 0; round < 40u; ++round) {
        core.AdvanceFrame();
        for (std::uint64_t page = round % 7u; page < Pages; page += 7u) *wordOf(page) = 100u + round;
        publish(core.ConsumeDirty());
        for (std::uint64_t page = round % 7u; page < Pages; page += 7u) missed += held(page) == 100u + round ? 0u : 1u;
    }
    Expect(missed == 0u, "every page written before a consume is found by it");
    core.AdvanceFrame();
    Expect(core.ConsumeDirty().empty(), "nothing is found when nothing was written");
    std::atomic<bool> stops{false};
    std::thread writer([&] {
        for (std::uint64_t step = 1; !stops.load(std::memory_order_acquire); ++step) *wordOf(step * 131u % Pages) = 1000u + step;
    });
    for (std::uint64_t round = 0; round < Rounds; ++round) {
        core.AdvanceFrame();
        publish(core.ConsumeDirty());
    }
    stops.store(true, std::memory_order_release);
    writer.join();
    core.AdvanceFrame();
    publish(core.ConsumeDirty());
    std::uint64_t stale = 0;
    for (std::uint64_t page = 0; page < Pages; ++page) stale += held(page) == *wordOf(page) ? 0u : 1u;
    Expect(stale == 0u, "writes beside a running consume are found by the next one at the latest");
    RemoveVectoredExceptionHandler(handler);
    core.Uninstall();
    core.Unregister(base, Pages * PageBytes);
    core.SetStagedHashes(false);
    VirtualFree(block, 0, MEM_RELEASE);
}

void testConsumeAnnouncesWhatItReturns() {
    auto* block = VirtualAlloc(nullptr, 4u * PageBytes, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    Expect(block != nullptr, "VirtualAlloc for the consume announcement test");
    if (block == nullptr) return;
    const auto base = reinterpret_cast<std::uintptr_t>(block);
    std::memset(block, 0x33, 4u * PageBytes);
    auto& core = MemoryCore::Get();
    core.SetStagedHashes(false);
    core.Register(base, 4u * PageBytes);
    struct Taken {
        std::unordered_set<std::uint64_t> pages;
        std::vector<DirtyRange> ranges;
        unsigned begun = 0;
        bool afterBegin = true;
    } taken;
    const ConsumeHooks hooks{
        &taken,
        [](void* context) { ++static_cast<Taken*>(context)->begun; },
        [](void* context, std::span<const std::uint64_t> pages) {
            auto& seen = *static_cast<Taken*>(context);
            seen.afterBegin = seen.afterBegin && seen.begun == 1u;
            seen.pages.insert(pages.begin(), pages.end());
        },
        [](void* context, std::span<const DirtyRange> ranges) { static_cast<Taken*>(context)->ranges.assign(ranges.begin(), ranges.end()); },
    };
    const auto covers = [&](const DirtyRange& range) {
        for (auto page = range.address / PageBytes; page < (range.address + range.size) / PageBytes; ++page) {
            if (!taken.pages.contains(page)) return false;
        }
        return true;
    };
    const auto returned = core.ConsumeDirty(nullptr, hooks);
    Expect(!returned.empty() && std::ranges::all_of(returned, covers), "every range a consume returns was announced page by page");
    Expect(taken.begun == 1u && taken.afterBegin, "the publish begins before its first announcement");
    Expect(!taken.ranges.empty(), "the ranges a consume returns are announced before its lock is released");
    core.Unregister(base, 4u * PageBytes);
    VirtualFree(block, 0, MEM_RELEASE);
}

void testConsumeDirtyDoesNotPoisonConsumeDirtyIn() {
    auto* block = VirtualAlloc(nullptr, 2u * PageBytes, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    Expect(block != nullptr, "VirtualAlloc for ConsumeDirty isolation test");
    if (block == nullptr) return;
    const auto base = reinterpret_cast<std::uintptr_t>(block);
    std::memset(block, 0x21, 2u * PageBytes);

    auto& core = MemoryCore::Get();
    core.SetStagedHashes(false);
    core.Register(base, 2u * PageBytes);
    core.AdvanceFrame();
    const std::array<std::pair<std::uint64_t, std::uint64_t>, 1> span{{{base, PageBytes}}};
    for (unsigned step = 0; step < PageTable::BusyAfterWrites; ++step) {
        core.AdvanceFrame();
        std::vector<ProtectionChange> changes;
        Expect(core.Pages().HandleWrite(base, changes), "HandleWrite promotes page to busy for isolation test");
        core.Protection().Apply(changes);
        *reinterpret_cast<volatile std::uint8_t*>(base + 8u) = static_cast<std::uint8_t>(0x30u + step);
        core.BumpConsumeEpoch();
        static_cast<void>(core.ConsumeDirtyIn(span));
    }
    Expect(core.Pages().HasBusyIn(base, PageBytes), "page became busy before ConsumeDirty");
    core.BumpConsumeEpoch();
    static_cast<void>(core.ConsumeDirty());
    *reinterpret_cast<volatile std::uint8_t*>(base + 8u) = 0xfau;
    const auto dirty = core.ConsumeDirtyIn(span);
    Expect(dirty.size() == 1u && dirty.front() == DirtyRange{base, PageBytes}, "ConsumeDirty does not poison same-epoch ConsumeDirtyIn for a modified busy page");

    core.Unregister(base, 2u * PageBytes);
    VirtualFree(block, 0, MEM_RELEASE);
}

void testConsumeDirtyMarksUnchangedAndPromotedBusyCollected() {
    auto* block = VirtualAlloc(nullptr, 2u * PageBytes, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    Expect(block != nullptr, "VirtualAlloc for ConsumeDirty busy-collected test");
    if (block == nullptr) return;
    const auto base = reinterpret_cast<std::uintptr_t>(block);
    std::memset(block, 0x11, 2u * PageBytes);

    auto& core = MemoryCore::Get();
    core.SetStagedHashes(true);
    core.Register(base, 2u * PageBytes);
    core.AdvanceFrame();
    const std::array<std::pair<std::uint64_t, std::uint64_t>, 1> span{{{base, PageBytes}}};
    for (unsigned step = 0; step < PageTable::BusyAfterWrites; ++step) {
        core.AdvanceFrame();
        std::vector<ProtectionChange> changes;
        Expect(core.Pages().HandleWrite(base, changes), "HandleWrite steps page toward busy");
        core.Protection().Apply(changes);
        *reinterpret_cast<volatile std::uint8_t*>(base + 8u) = static_cast<std::uint8_t>(0x20u + step);
        core.BumpConsumeEpoch();
        static_cast<void>(core.ConsumeDirty());
    }
    Expect(core.Pages().HasBusyIn(base, PageBytes), "page promoted to busy during ConsumeDirty");
    const auto promotedEpoch = core.BusyCheckEpoch();
    Expect(core.Pages().AlreadyCheckedIn(span, promotedEpoch, 16u, false), "newly promoted busy page is marked collected for its epoch");

    core.BumpConsumeEpoch();
    const auto unchangedEpoch = core.BusyCheckEpoch();
    Expect(!core.Pages().AlreadyCheckedIn(span, unchangedEpoch, 16u, false), "bumped epoch invalidates earlier busy check");
    static_cast<void>(core.ConsumeDirty());
    Expect(core.Pages().AlreadyCheckedIn(span, unchangedEpoch, 16u, false), "unchanged busy page hashed in ConsumeDirty is marked collected for its epoch");

    core.Unregister(base, 2u * PageBytes);
    VirtualFree(block, 0, MEM_RELEASE);
}
#endif

void testAnyBitSetAndNot64() {
    for (std::size_t count = 0; count <= 20u; ++count) {
        std::array<std::uint64_t, 20> bits{};
        std::array<std::uint64_t, 20> mask{};
        for (std::size_t i = 0; i < count; ++i) {
            bits[i] = 0xaaaaaaaaaaaaaaaaull ^ (static_cast<std::uint64_t>(i) * 0x101010101ull);
            mask[i] = bits[i];
        }
        Expect(!CpuCacheProfile::AnyBitSetAndNot64With(bits.data(), mask.data(), count, false), "AnyBitSetAndNot64 scalar returns false when masked out");
        Expect(!CpuCacheProfile::AnyBitSetAndNot64With(bits.data(), mask.data(), count, true), "AnyBitSetAndNot64 avx2 returns false when masked out");
        for (std::size_t target = 0; target < count; ++target) {
            for (std::size_t i = 0; i < count; ++i) mask[i] = bits[i];
            bits[target] |= std::uint64_t{1} << ((target * 7u) % 64u);
            mask[target] &= ~(std::uint64_t{1} << ((target * 7u) % 64u));
            Expect(CpuCacheProfile::AnyBitSetAndNot64With(bits.data(), mask.data(), count, false), "AnyBitSetAndNot64 scalar detects unmasked bit");
            Expect(CpuCacheProfile::AnyBitSetAndNot64With(bits.data(), mask.data(), count, true), "AnyBitSetAndNot64 avx2 detects unmasked bit");
        }
    }
}

void testPageTableFastScansAndConsumeCallbacks() {
    PageTable table;
    constexpr std::uint64_t base = 0x270000000ull;
    constexpr std::size_t pageCount = 512u;
    constexpr std::uint64_t bytes = pageCount * PageBytes;
    const auto target = base + 300u * PageBytes;
    table.Reserve(base, bytes);
    static_cast<void>(table.MakeResident(base, bytes));
    std::vector<ProtectionChange> changes;
    static_cast<void>(table.ConsumeDirty(changes));

    const std::array<std::pair<std::uint64_t, std::uint64_t>, 1> fullSpan{{{base, bytes}}};
    std::atomic<std::uint64_t> window{0};
    std::atomic<bool> stopReader{false};
    std::latch firstSweep{1};
    std::array<unsigned, 4> samples{};
    std::array<unsigned, 4> badClean{};
    std::thread reader([&] {
        std::vector<std::pair<std::uint64_t, std::uint64_t>> out;
        bool started = false;
        while (!stopReader.load(std::memory_order_acquire)) {
            const auto probe = [&](std::size_t index, auto&& looksClean) {
                const auto before = window.load(std::memory_order_acquire);
                if ((before & 1u) == 0u) return;
                const bool clean = looksClean();
                if (window.load(std::memory_order_acquire) != before) return;
                ++samples[index];
                if (clean) ++badClean[index];
            };
            probe(0, [&] { return table.NoDirtyIn(fullSpan, 262144u); });
            probe(1, [&] { return table.NoFreshDirtyIn(base, bytes, 262144u, true); });
            probe(2, [&] { return table.NoFaultsIn(base, bytes, 262144u); });
            probe(3, [&] {
                std::uint64_t q = 0;
                std::uint64_t l = 0;
                table.DirtyRangesIn(fullSpan, true, out, q, l);
                return q != 0u;
            });
            if (!started && samples[0] != 0u) {
                started = true;
                firstSweep.count_down();
            }
        }
    });

    for (int iter = 0; iter < 20000; ++iter) {
        Expect(table.BeginWriteFault(target), "DAG stress BeginWriteFault succeeds");
        window.fetch_add(1u, std::memory_order_release);
        if (iter == 0) firstSweep.wait();
        table.EndWriteFault(target);
        table.MarkWatched(target, PageBytes, 1u);
        window.fetch_add(1u, std::memory_order_release);
        table.ClearWatched(target, PageBytes);
        changes.clear();
        static_cast<void>(table.ConsumeDirty(changes));
    }
    stopReader.store(true, std::memory_order_release);
    reader.join();
    std::printf("dirty scans samples=%u,%u,%u,%u false_clean=%u,%u,%u,%u\n",
                samples[0], samples[1], samples[2], samples[3], badClean[0], badClean[1], badClean[2], badClean[3]);
    for (auto count : samples) Expect(count != 0u, "each concurrent dirty query must be sampled");
    Expect(badClean == std::array<unsigned, 4>{}, "zero false-clean results across concurrent DAG transitions");

    const std::array<std::pair<std::uint64_t, std::uint64_t>, 1> targetSpan{{{target, PageBytes}}};
    table.AdvanceFrame();
    for (unsigned step = 0; step < PageTable::BusyAfterWrites; ++step) {
        table.AdvanceFrame();
        changes.clear();
        Expect(table.HandleWrite(target, changes), "HandleWrite promotes target to busy");
        static_cast<void>(table.ConsumeDirty(changes));
        if (step + 1u == PageTable::BusyAfterWrites) {
            Expect(!table.NoDirtyIn(targetSpan, 262144u), "ConsumeDirty keeps busy page listed continuously");
        }
    }
    Expect(table.HasBusyIn(base, bytes), "HasBusyIn detects busy page in region");

    struct TestCbState {
        std::size_t prepareCalls = 0;
        std::size_t writtenCalls = 0;
        std::uint64_t lastPage = 0;
        std::size_t lastIndex = ~std::size_t{0};
    } cbState{};
    PageTable::ConsumeCallbacks cb{};
    cb.context = &cbState;
    cb.prepare = [](void* context, std::span<const std::uint64_t> pages, std::span<const std::uint8_t>) {
        auto* s = static_cast<TestCbState*>(context);
        ++s->prepareCalls;
        if (!pages.empty()) s->lastPage = pages.front();
    };
    cb.written = [](void* context, std::uint64_t page, bool, std::size_t pageIndex) -> bool {
        auto* s = static_cast<TestCbState*>(context);
        ++s->writtenCalls;
        s->lastPage = page;
        s->lastIndex = pageIndex;
        return false;
    };
    changes.clear();
    static_cast<void>(consumeIn(table, targetSpan, cb));
    Expect(cbState.writtenCalls == 1u && cbState.lastIndex == 0u && cbState.lastPage == target / PageBytes, "ConsumeCallbacks.written receives matching page and index");
    Expect(!table.NoDirtyIn(targetSpan, 262144u), "NoDirtyIn still sees busy listed page");
    Expect(table.HasBusyIn(base, bytes), "HasBusyIn stays true after unchanged busy consume");

    static_cast<void>(table.MarkGpuOwned(target, PageBytes));
    Expect(!table.HasBusyIn(base, bytes), "MarkGpuOwned clears busy");
}

void testBusyChangedInEpochStaysUnchecked() {
    PageTable table;
    constexpr std::uint64_t base = 0x280000000ull;
    constexpr std::uint64_t bytes = 2u * PageBytes;
    const auto page0 = base;
    const auto page1 = base + PageBytes;
    table.Reserve(base, bytes);
    static_cast<void>(table.MakeResident(base, bytes));
    std::vector<ProtectionChange> changes;
    static_cast<void>(table.ConsumeDirty(changes));
    table.AdvanceFrame();
    for (unsigned step = 0; step < PageTable::BusyAfterWrites; ++step) {
        table.AdvanceFrame();
        changes.clear();
        Expect(table.HandleWrite(page0, changes) && table.HandleWrite(page1, changes), "HandleWrite promotes both pages to busy");
        static_cast<void>(table.ConsumeDirty(changes));
    }
    const std::array<std::pair<std::uint64_t, std::uint64_t>, 1> span{{{base, bytes}}};
    struct State {
        bool page0Changed = false;
        std::size_t p0Calls = 0;
        std::size_t p1Calls = 0;
        std::uint64_t p0Index = 0;
    } state{true, 0u, 0u, page0 / PageBytes};
    PageTable::ConsumeCallbacks cb{};
    cb.context = &state;
    cb.skipBusyEpoch = 10u;
    cb.written = [](void* ctx, std::uint64_t page, bool, std::size_t) -> bool {
        auto* s = static_cast<State*>(ctx);
        if (page == s->p0Index) {
            ++s->p0Calls;
            return s->page0Changed;
        }
        ++s->p1Calls;
        return false;
    };

    changes.clear();
    const auto first = consumeIn(table, span, cb);
    Expect(first.size() == 1u && first.front() == DirtyRange{page0, PageBytes}, "epoch 10 first pass detects page0 change");
    Expect(state.p0Calls == 1u && state.p1Calls == 1u, "epoch 10 first pass checks both busy pages");

    state.page0Changed = false;
    changes.clear();
    Expect(consumeIn(table, span, cb).empty(), "epoch 10 second pass sees no change");
    Expect(state.p0Calls == 2u && state.p1Calls == 1u, "epoch 10 second pass skips unchanged page1 but rechecks page0");

    state.page0Changed = true;
    changes.clear();
    const auto third = consumeIn(table, span, cb);
    Expect(third.size() == 1u && third.front() == DirtyRange{page0, PageBytes}, "epoch 10 third pass still catches subsequent write to page0");
    Expect(state.p0Calls == 3u && state.p1Calls == 1u, "busyChangedInEpoch keeps mutated page0 unchecked for remainder of epoch");

    cb.skipBusyEpoch = 11u;
    state.page0Changed = false;
    changes.clear();
    Expect(consumeIn(table, span, cb).empty(), "epoch 11 first pass rechecks both pages");
    Expect(state.p0Calls == 4u && state.p1Calls == 2u, "new epoch resets busyChangedInEpoch and busyChecked");
    changes.clear();
    Expect(consumeIn(table, span, cb).empty(), "epoch 11 second pass skips both unchanged pages");
    Expect(state.p0Calls == 4u && state.p1Calls == 2u, "once quiet in new epoch both pages skip cleanly");
}

void testRegionFaultIsolationAndDirtyRangesNarrowing() {
    PageTable table;
    const std::uint64_t base = 0x900000000ull;
    const std::uint64_t totalBytes = 8u * RegionBytes;
    table.Register(base, totalBytes);
    table.Reserve(base, totalBytes);
    static_cast<void>(table.MakeResident(base, totalBytes));
    std::vector<ProtectionChange> initChanges;
    static_cast<void>(table.ConsumeDirty(initChanges));
    const std::uint64_t region4 = base + 4u * RegionBytes;
    const std::array<std::pair<std::uint64_t, std::uint64_t>, 1> r4Span{{{region4, RegionBytes}}};
    const std::array<std::pair<std::uint64_t, std::uint64_t>, 1> fullSpan{{{base, totalBytes}}};

    Expect(table.BeginWriteFault(base), "BeginWriteFault in region 0");
    Expect(table.HasPendingFaults(), "global HasPendingFaults true while region 0 opening");
    Expect(table.NoDirtyIn(r4Span, RegionPages), "per-region openingPages isolates clean region 4 in NoDirtyIn");
    Expect(table.NoFreshDirtyIn(region4, RegionBytes), "per-region openingPages isolates clean region 4 in NoFreshDirtyIn");
    Expect(table.NoFaultsIn(region4, RegionBytes), "per-region openingPages isolates clean region 4 in NoFaultsIn");

    std::vector<std::pair<std::uint64_t, std::uint64_t>> dirtyOut;
    std::uint64_t quiet = 0;
    std::uint64_t locked = 0;
    table.DirtyRangesIn(r4Span, true, dirtyOut, quiet, locked);
    Expect(dirtyOut.empty() && quiet == 1u, "DirtyRangesIn skips clean region 4 while region 0 opening");

    table.DirtyRangesIn(fullSpan, true, dirtyOut, quiet, locked);
    Expect(dirtyOut.size() == 1u && dirtyOut[0].first == base && dirtyOut[0].second == RegionBytes, "DirtyRangesIn narrows 16 MiB span to dirty region 0 only");

    table.EndWriteFault(base);
    Expect(table.BeginWriteFault(base + RegionBytes), "BeginWriteFault in region 1");
    table.EndWriteFault(base + RegionBytes);
    table.DirtyRangesIn(fullSpan, true, dirtyOut, quiet, locked);
    Expect(dirtyOut.size() == 1u && dirtyOut[0].first == base && dirtyOut[0].second == 2u * RegionBytes, "DirtyRangesIn coalesces adjacent dirty regions 0 and 1");
}

}

namespace AgcDriver::Unified {

struct PageTableScanTest {
    static void run() {
        PageTable table;
        constexpr std::uint64_t base = 0x270000000ull;
        constexpr std::size_t slot = 300u;
        constexpr auto target = base + slot * PageBytes;
        table.Reserve(base, RegionBytes);
        static_cast<void>(table.MakeResident(base, RegionBytes));
        std::vector<ProtectionChange> changes;
        static_cast<void>(table.ConsumeDirty(changes));
        const auto* region = table.tracked(target / PageBytes);
        Expect(region != nullptr, "scan transition has a resident region");
        if (region == nullptr) return;

        using Scan = PageTable::DirtyScan;
        const auto detected = [](const Scan& scan) {
            return scan.any(0, RegionPages) && scan.any(slot, slot + 1u);
        };
        Expect(table.BeginWriteFault(target), "start opening to watched transition");
        const Scan all(*region, Scan::Mode::All);
        Expect(all.opening && detected(all), "opening visible before transition");
        table.EndWriteFault(target);
        const Scan faults(*region, Scan::Mode::Faults);
        Expect(!faults.opening && faults.faulted && detected(faults), "fault visible before transition");
        table.MarkWatched(target, PageBytes, 1u);
        const bool fromOpening = detected(all);
        const bool fromFault = detected(faults);
        Expect(!table.HasPendingFaults() && !table.NoFaultsIn(target, PageBytes, 1u), "watched replaces the fault");
        Expect(!all.any(0, slot) && !all.any(slot + 1u, RegionPages), "scan excludes both adjacent ranges");

        table.ClearWatched(target, PageBytes);
        Expect(table.BeginWriteFault(target), "start listed to watched transition");
        table.EndWriteFault(target);
        static_cast<void>(table.Counts());
        const Scan fresh(*region, Scan::Mode::Fresh);
        const Scan ignoreWatched(*region, Scan::Mode::Fresh, false);
        Expect(!fresh.faulted && fresh.listed && detected(fresh) && detected(ignoreWatched), "listed before transition");
        table.MarkWatched(target, PageBytes, 2u);
        const bool fromListed = detected(fresh);
        Expect(!ignoreWatched.any(0, RegionPages), "explicit watched exclusion survives transition");
        std::printf("watched transitions opening=%d fault=%d listed=%d\n", fromOpening, fromFault, fromListed);
        Expect(fromOpening, "opening scan must follow a move to watched");
        Expect(fromFault, "fault scan must follow a move to watched");
        Expect(fromListed, "listed scan must follow a move to watched");
    }
};

#ifdef __linux__
void testRangedProbes() {
    constexpr auto bytes = 3 * PageBytes;
    const int fd = memfd_create("ranged", MFD_CLOEXEC);
    if (fd < 0 || ftruncate(fd, bytes) != 0) {
        Expect(false, "backing for ranged probes");
        if (fd >= 0) close(fd);
        return;
    }
    const auto map = [fd] { return static_cast<std::uint8_t*>(mmap(nullptr, bytes, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0)); };
    auto* memory = map();
    auto* alias = map();
    close(fd);
    if (memory == MAP_FAILED || alias == MAP_FAILED) {
        Expect(false, "two shared mappings");
        if (memory != MAP_FAILED) munmap(memory, bytes);
        if (alias != MAP_FAILED) munmap(alias, bytes);
        return;
    }
    const auto base = reinterpret_cast<std::uintptr_t>(memory);
    auto& core = MemoryCore::Get();
    core.Register(base, bytes);
    const std::array<std::pair<std::uint64_t, std::uint64_t>, 1> all{{{base, bytes}}};
    for (unsigned round = 0; round < PageTable::BusyAfterWrites; ++round) {
        core.AdvanceFrame();
        for (auto offset = 0u; offset < bytes; offset += PageBytes) {
            std::vector<ProtectionChange> changes;
            Expect(core.Pages().HandleWrite(base + offset, changes), "write tracked page");
            core.Protection().Apply(changes);
            ++alias[offset];
        }
        static_cast<void>(core.ConsumeDirtyIn(all));
    }
    const auto consume = [&](unsigned dirty) {
        core.BumpConsumeEpoch();
        unsigned mask = 0;
        for (const auto& range : core.ConsumeDirtyIn(all)) {
            for (unsigned i = 0; i < 3; ++i) {
                const auto address = base + i * PageBytes;
                if (address >= range.address && address < range.address + range.size) mask |= 1u << i;
            }
        }
        Expect(mask == dirty, "dirty pages match writes");
    };
    Expect(core.ConsumeDirtyIn({}).empty(), "empty walk has no dirty ranges");
    consume(0);
    const auto child = fork();
    if (child == 0) {
        core.BumpConsumeEpoch();
        _exit(core.ConsumeDirtyIn(all).empty() ? 0 : 1);
    }
    if (child > 0) {
        int status = 0;
        pid_t waited;
        do {
            waited = waitpid(child, &status, 0);
        } while (waited < 0 && errno == EINTR);
        Expect(waited == child && WIFEXITED(status) && WEXITSTATUS(status) == 0, "a child process reads its own pages");
    } else Expect(false, "fork between completed walks");
    ++alias[0];
    ++alias[bytes - 1];
    consume(5);
    consume(0);
    ++alias[PageBytes];
    auto* middle = memory + PageBytes;
    if (mprotect(middle, PageBytes, PROT_NONE) == 0) {
        ++alias[bytes - 1];
        consume(4);
        Expect(mprotect(middle, PageBytes, PROT_READ | PROT_WRITE) == 0, "restore access for retry");
        consume(2);
    } else Expect(false, "protect middle page");
    if (mmap(middle, PageBytes, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0) == middle) {
        consume(2);
        ++alias[PageBytes];
        consume(0);
    } else Expect(false, "replace owned middle mapping");
    core.Protection().Apply(core.Pages().MarkGpuOwned(base + PageBytes, PageBytes));
    ++alias[0];
    consume(1);
    core.Unregister(base, bytes);
    munmap(memory, bytes);
    munmap(alias, bytes);
}
#endif

}

int main() {
#ifdef __linux__
    testRangedProbes();
#endif
    testTrackerTakesEveryChange();
    testRefusedArmKeepsStackPagesDirty();
#ifdef __linux__
    testNoteStackReportsLiftedPagesAsWritten();
#endif
    testReadableRangesSkipsNoAccessPages();
    testQueryReadableBatchAcrossLargeUnfaultedSpans();
    testCpuDirtyTrackedIn();
    testNoFaultsInRejectsWatchedPages();
    testNoFreshDirtyInAndFaultDrainToListed();
    testConsumeDirtyInOverlappingUnsortedSpans();
    testAnyBitSetAndNot64();
    PageTableScanTest::run();
    testPageTableFastScansAndConsumeCallbacks();
    testBusyChangedInEpochStaysUnchecked();
    testRegionFaultIsolationAndDirtyRangesNarrowing();
#ifdef __linux__
    testGuardedCopyStopsAtUnreadablePages();
    testRepeatedVertexHashes();
#endif
#ifdef _WIN32
    testApplySkipsNeverArmedPages();
    testDeferredChangesFlushAsRuns();
    testWriteFaultOpensACleanPage();
    testRangedConsumeAnnouncesBeforeItCleans();
    testCoreMutexReentrancyDeclinesFault();
    testRearmedUnprovenPageMadeNoAccessDoesNotDeadlock();
    testGuardedReadRecoversUnderCoreMutexAndPreApplyMapGen();
    testListedDirtyTransitionsBumpDirtyEpoch();
    testPageHashGuarded();
    testTryCopyGuestAndStageBusyFilter();
    testHelpersFindEveryChangedPage();
    testConsumeAnnouncesWhatItReturns();
    testConsumeDirtyDoesNotPoisonConsumeDirtyIn();
    testConsumeDirtyMarksUnchangedAndPromotedBusyCollected();
    testHostWriteScopedBusyInvalidation();
    testWritesAfterASubmissionWaitForTheNext();
#endif
    if (failures != 0) {
        std::fprintf(stderr, "%d failure(s)\n", failures);
        return 1;
    }
    std::printf("unified protector tests passed\n");
    return 0;
}
