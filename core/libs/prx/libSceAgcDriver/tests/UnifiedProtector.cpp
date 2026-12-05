#include "prx/libSceAgcDriver/Unified/include/Protector.hpp"
#include "prx/libSceAgcDriver/Unified/include/MemoryCore.hpp"
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <vector>
#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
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

LONG WINAPI routeToGuestArena(EXCEPTION_POINTERS* info) {
    if (!GuestArena::GuestArenaHandleGpuFault_nid_no_patch(info)) return EXCEPTION_CONTINUE_SEARCH;
    routed.fetch_add(1);
    return EXCEPTION_CONTINUE_EXECUTION;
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
#endif

}

int main() {
    testTrackerTakesEveryChange();
    testReadableRangesSkipsNoAccessPages();
    testQueryReadableBatchAcrossLargeUnfaultedSpans();
#ifdef _WIN32
    testApplySkipsNeverArmedPages();
    testDeferredChangesFlushAsRuns();
    testWriteFaultOpensACleanPage();
#endif
    if (failures != 0) {
        std::fprintf(stderr, "%d failure(s)\n", failures);
        return 1;
    }
    std::printf("unified protector tests passed\n");
    return 0;
}
