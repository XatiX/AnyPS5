#include "prx/libSceAgcDriver/Unified/include/Protector.hpp"
#include "prx/libSceAgcDriver/Unified/include/MemoryCore.hpp"
#include <array>
#include <atomic>
#include <cstdint>
#include <cstdio>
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
#endif

using namespace AgcDriver::Unified;

namespace {

int failures = 0;

void Expect(bool condition, const char* what) {
    if (condition) return;
    std::fprintf(stderr, "FAIL: %s\n", what);
    ++failures;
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
    *reinterpret_cast<volatile std::uint32_t*>(base + 32) = 0x11223344u;
    const auto sameEpochRewrite = core.ConsumeDirtyIn(span, true);
    Expect(sameEpochRewrite.empty(), "ConsumeDirtyIn does not rehash busy page mid-submission within same consumeEpoch");
    core.BumpConsumeEpoch();
    const auto nextEpochRewrite = core.ConsumeDirtyIn(span, true);
    Expect(nextEpochRewrite.size() == 1u && nextEpochRewrite[0].address == base && nextEpochRewrite[0].size == PageBytes, "ConsumeDirtyIn detects rewrite to busy page after consumeEpoch advances");
    core.BumpConsumeEpoch();
    const auto unchangedRewrite = core.ConsumeDirtyIn(span, true);
    Expect(unchangedRewrite.empty(), "ConsumeDirtyIn reports empty when busy page is unchanged in new consumeEpoch");
    core.BumpConsumeEpoch();
    Expect(VirtualProtect(reinterpret_cast<void*>(base), PageBytes, PAGE_NOACCESS, &previous) != 0, "busy page forced PAGE_NOACCESS without advancing mapGeneration");
    const auto unreadableBefore = core.Counts().unreadableHashes;
    const auto recoveredBeforeConsume = recoveredReads.load();
    static_cast<void>(core.ConsumeDirtyIn(span, true));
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

}

int main() {
    testTrackerTakesEveryChange();
    testReadableRangesSkipsNoAccessPages();
    testQueryReadableBatchAcrossLargeUnfaultedSpans();
    testCpuDirtyTrackedIn();
    testNoFaultsInRejectsWatchedPages();
#ifdef _WIN32
    testApplySkipsNeverArmedPages();
    testDeferredChangesFlushAsRuns();
    testWriteFaultOpensACleanPage();
    testCoreMutexReentrancyDeclinesFault();
    testRearmedUnprovenPageMadeNoAccessDoesNotDeadlock();
    testGuardedReadRecoversUnderCoreMutexAndPreApplyMapGen();
#endif
    if (failures != 0) {
        std::fprintf(stderr, "%d failure(s)\n", failures);
        return 1;
    }
    std::printf("unified protector tests passed\n");
    return 0;
}
