#include "prx/libSceAgcDriver/Unified/include/MemoryCore.hpp"
#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <set>
#include <thread>
#include <vector>
#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include "prx/libc/include/General.hpp"
#include "prx/libc/include/GuestArena.hpp"
#elif defined(__linux__)
#include "prx/libSceAgc/Patch/include/QueueEndOfPipeAction.hpp"
#include "prx/libSceAgc/Patch/include/WaitRegMem.hpp"
#include "prx/libSceAgcDriver/Execution/include/GuestMemory.hpp"
#include "prx/libc/include/GuestArena.hpp"
#include "prx/libc/include/specifics/linux/HostMapping.hpp"
#include <span>
#include <stdexcept>
#include <string_view>
#include <sys/mman.h>
#include <unistd.h>
#endif

using namespace AgcDriver::Unified;

namespace {

int failures = 0;

void Expect(bool condition, const char* what) {
    if (condition) return;
    std::fprintf(stderr, "FAIL: %s\n", what);
    ++failures;
}

#ifdef __linux__
enum class PacketKind { Wait, Release, Event };
enum class PacketPage { Writable, ReadOnly, FailedOpen, RemappedReadOnly };

void testPatchDuringLockedOpen(bool reject) {
    auto& core = MemoryCore::Get();
    auto* packet = static_cast<std::uint32_t*>(::mmap(nullptr, PageBytes, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0));
    Expect(packet != MAP_FAILED, "map packet for locked open");
    if (packet == MAP_FAILED) return;
    const auto base = reinterpret_cast<std::uintptr_t>(packet);
    const std::array<std::uint32_t, 8> original{0xc0064900u, 0, 2u << 29u, 0, 0, 7, 8, 9};
    std::copy(original.begin(), original.end(), packet);
    core.Register(base, PageBytes);
    static_cast<void>(core.ConsumeDirty());

    enum class Step { Start, Opening, Resume, Done };
    static std::atomic<Step> step;
    static bool nestedRefused;
    nestedRefused = false;
    step.store(Step::Start);
    core.Protection().Track([](std::uintptr_t at, std::size_t bytes, std::uint32_t mode, bool* held) {
        if (GuestArena::GuestArenaFastHostWrites_nid_no_patch()) {
            GuestArena::HostWrite nested(reinterpret_cast<void*>(at + 64), 4);
            nestedRefused = !nested.Open();
        }
        step.store(Step::Opening);
        step.notify_all();
        step.wait(Step::Opening);
        return GuestArena::GuestArenaTrackProtect_nid_no_patch(at, bytes, mode, held);
    });
    bool prepared = false;
    std::thread opener([&] {
        prepared = core.PrepareHostWrite(base + 128, 4);
        step.store(Step::Done);
        step.notify_all();
    });
    step.wait(Step::Start);
    const auto before = HostMapping::Find(base, "packet pending locked open");
    Expect(step.load() == Step::Opening && before && before->readable && !before->writable &&
           core.Pages().StateOf(base) == PageState::CpuDirty && !core.Pages().OpeningForWrite(base),
           "locked opener publishes dirty before applying the physical change without a fault bit");

    static bool deny;
    static unsigned calls;
    deny = reject;
    calls = 0;
    GuestArena::GuestArenaSetGpuHostWriteGate_nid_no_patch([](std::uintptr_t at, std::size_t bytes) {
        ++calls;
        step.store(Step::Resume);
        step.notify_all();
        return !deny && MemoryCore::Get().PrepareHostWrite(at, bytes);
    });
    bool patched = false;
    bool refused = false;
    try {
        patched = sceAgcQueueEndOfPipeActionPatchAddress(packet, reinterpret_cast<const volatile Label*>(0x123456789ab8ull)) == 0;
    } catch (const std::runtime_error& error) {
        refused = std::string_view(error.what()) == "sceAgcQueueEndOfPipeActionPatchAddress: packet is not writable";
        if (!reject) std::fprintf(stderr, "locked open: %s\n", error.what());
    }
    step.store(Step::Resume);
    step.notify_all();
    opener.join();
    core.Protection().Track(GuestArena::GuestArenaTrackProtect_nid_no_patch);
    GuestArena::GuestArenaSetGpuHostWriteGate_nid_no_patch([](std::uintptr_t at, std::size_t bytes) {
        return MemoryCore::Get().PrepareHostWrite(at, bytes);
    });
    Expect(!GuestArena::GuestArenaFastHostWrites_nid_no_patch() || nestedRefused, "a nested fast write cannot wait for its own locked open");
    auto expected = original;
    if (!reject) {
        expected[3] = 0x56789ab8u;
        expected[4] = 0x1234u;
    }
    const auto opened = HostMapping::Find(base, "packet after locked open");
    Expect(prepared && opened && opened->writable, "first writer completes its own open");
    Expect(calls == 1 && patched == !reject && refused == reject && std::equal(expected.begin(), expected.end(), packet),
           reject ? "locked open honors a rejecting gate without copying" : "packet patch joins a locked open");
    const auto dirty = core.ConsumeDirty();
    const auto rearmed = HostMapping::Find(base, "packet after locked open consume");
    Expect(dirty == std::vector<DirtyRange>{{base, PageBytes}} && rearmed && !rearmed->writable && core.ConsumeDirty().empty(),
           "locked open leaves no pin and reports the dirty page once");
    core.Unregister(base, PageBytes);
    ::munmap(packet, PageBytes);
}

void testPatchDuringOpening(PacketKind command, PacketPage kind) {
    const bool readOnly = kind == PacketPage::ReadOnly || kind == PacketPage::RemappedReadOnly;
    const bool failed = kind == PacketPage::FailedOpen;
    auto& core = MemoryCore::Get();
    auto* packet = static_cast<std::uint32_t*>(::mmap(nullptr, PageBytes, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0));
    Expect(packet != MAP_FAILED, "map command packet");
    if (packet == MAP_FAILED) return;
    const auto base = reinterpret_cast<std::uintptr_t>(packet);
    std::array<std::uint32_t, 14> original{0xc0027904u, 0x342u, 0xc8010000u, 0, 0xc0053c00u, 0x13u, 3, 0xa5fc0000u,
                                                  0, 0xffffffffu, 2, 0xc0017904u, 0x342u, 0xc8000000u};
    if (command == PacketKind::Release) original = {0xc0064900u, 0, 2u << 29u};
    if (command == PacketKind::Event) original = {0xc0044700u, 0, 0, (1u << 29u) | 0x00ab0000u};
    std::copy(original.begin(), original.end(), packet);
    if (kind == PacketPage::ReadOnly) Expect(::mprotect(packet, PageBytes, PROT_READ) == 0, "set guest command packet read-only");
    core.Register(base, PageBytes);
    static_cast<void>(core.ConsumeDirty());
    const bool began = core.Pages().BeginWriteFault(base + 128);
    Expect(began, "first writer starts opening a different word on the packet page");
    if (began && failed) core.Pages().EndWriteFault(base, false);
    if (kind == PacketPage::RemappedReadOnly) {
        const int fd = ::memfd_create("replacement packet", MFD_CLOEXEC);
        Expect(fd >= 0 && ::ftruncate(fd, PageBytes) == 0 &&
               ::pwrite(fd, original.data(), sizeof(original), 0) == static_cast<ssize_t>(sizeof(original)) &&
               GuestArena::GuestArenaRemapDirect_nid_no_patch(base, PageBytes, PROT_READ, fd, 0) == 0,
               "replace the capped mapping with a guest read-only packet");
        if (fd >= 0) ::close(fd);
    }
    const auto before = HostMapping::Find(base, "command packet before copy");
    Expect(before && before->readable && !before->writable && core.Pages().StateOf(base) == PageState::CpuDirty,
           "the packet page is logically dirty before the physical open");
    bool patched = false;
    bool refused = false;
    try {
        constexpr std::uintptr_t target = 0x123456789ab8ull;
        if (command == PacketKind::Wait) patched = sceAgcWaitRegMemPatchAddress(packet, reinterpret_cast<const volatile void*>(target)) == 0;
        else patched = sceAgcQueueEndOfPipeActionPatchAddress(packet, reinterpret_cast<const volatile Label*>(target)) == 0;
    } catch (const std::runtime_error& error) {
        refused = std::string_view(error.what()) == (command == PacketKind::Wait ? "sceAgcWaitRegMemPatchAddress: packet is not writable" :
                                                                                "sceAgcQueueEndOfPipeActionPatchAddress: packet is not writable");
        if (!readOnly && !failed) std::fprintf(stderr, "competing patch opcode=%x: %s\n", original[0], error.what());
    }
    const auto after = HostMapping::Find(base, "command packet after copy");
    Expect(core.Pages().HasOpeningFaults() == !failed, "a competing patch must leave the first writer's opening alone");
    auto expected = original;
    if (readOnly || failed) {
        Expect(refused && !patched && after && !after->writable && std::equal(original.begin(), original.end(), packet),
               "guest read-only and failed openings keep the original packet and protection");
    } else {
        if (command == PacketKind::Wait) {
            expected[2] |= 0x1234u;
            expected[3] = 0x56789ab8u;
            expected[6] = 0x56789abbu;
            expected[7] |= 0x1234u;
        } else if (command == PacketKind::Release) {
            expected[3] = 0x56789ab8u;
            expected[4] = 0x1234u;
        } else {
            expected[2] = 0x56789ab8u;
            expected[3] |= 0x1234u;
        }
        Expect(patched && after && after->writable && std::equal(expected.begin(), expected.end(), packet),
               "a valid packet patch succeeds during a competing page opening");
    }
    if (began && !failed) {
        bool held = false;
        const bool opened = core.Protection().Open(base, PageBytes, &held) && !held;
        core.Pages().EndWriteFault(base, opened);
        Expect(opened != readOnly, "the first opener still respects guest permission");
    }
    const auto dirty = core.ConsumeDirty();
    const auto rearmed = HostMapping::Find(base, "command packet after consume");
    Expect(dirty == std::vector<DirtyRange>{{base, PageBytes}} && rearmed && !rearmed->writable && !core.Pages().HasOpeningFaults(),
           "consume reports the first opening once and rearms the page");
    if (patched) Expect(std::equal(expected.begin(), expected.end(), packet), "packet patch survives consume");
    core.Unregister(base, PageBytes);
    ::munmap(packet, PageBytes);
}

void testReadOnlyRetry(bool mixed) {
    auto& core = MemoryCore::Get();
    auto* memory = static_cast<std::byte*>(::mmap(nullptr, 2 * PageBytes, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0));
    Expect(memory != MAP_FAILED, "map tracked permissions");
    if (memory == MAP_FAILED) return;
    const auto base = reinterpret_cast<std::uintptr_t>(memory);
    auto* second = memory + PageBytes;
    Expect(::mprotect(second, PageBytes, PROT_READ) == 0, "make second guest page read-only");
    core.Register(base, 2 * PageBytes);
    static_cast<void>(core.ConsumeDirty());
    const auto before = core.Counts().hostWritesOpened;
    for (unsigned attempt = 0; attempt < 2; ++attempt) {
        GuestArena::HostWrite write(mixed ? second - 4 : second + 8, 8);
        Expect(!write.Open(), mixed ? "mixed tracked range must reject both attempts" : "tracked read-only page must reject both attempts");
    }
    const auto firstAccess = HostMapping::FindProtection(base, "first tracked page");
    const auto secondAccess = HostMapping::FindProtection(base + PageBytes, "second tracked page");
    const auto dirty = core.ConsumeDirty();
    Expect(firstAccess && !firstAccess->writable && secondAccess && !secondAccess->writable &&
           core.Counts().hostWritesOpened == before && dirty.empty(),
           "reject the whole range before opening any page");
    core.Unregister(base, 2 * PageBytes);
    ::munmap(memory, 2 * PageBytes);
}

void testTrackedLabelWrite() {
    auto& core = MemoryCore::Get();
    auto* memory = static_cast<std::byte*>(::mmap(nullptr, 2 * PageBytes, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0));
    Expect(memory != MAP_FAILED, "map label pages");
    if (memory == MAP_FAILED) return;
    const auto base = reinterpret_cast<std::uintptr_t>(memory);
    const std::uint64_t label = 0x123456789abcdef0ull;
    const auto bytes = std::as_bytes(std::span(&label, 1));
    Expect(::mprotect(memory + PageBytes, PageBytes, PROT_READ) == 0, "set guest read-only permission");
    core.Register(base, PageBytes);
    static_cast<void>(core.ConsumeDirty());
    const auto mapping = HostMapping::Find(base, "tracked label");
    Expect(mapping && mapping->readable && !mapping->writable, "label page must start read-only on the host");
    Expect(!AgcDriver::GuestMemory::Accessible(memory + PageBytes, bytes.size(), true), "guest read-only page must reject writes");
    try {
        AgcDriver::GuestMemory::Write(base + 32, bytes, 1);
        Expect(std::memcmp(memory + 32, bytes.data(), bytes.size()) == 0, "tracked label value must land");
        Expect(core.ConsumeDirty() == std::vector<DirtyRange>{{base, PageBytes}}, "only the label page becomes dirty");
        const auto armed = HostMapping::Find(base, "written label");
        Expect(armed && armed->readable && !armed->writable, "consume must rearm the label page");
        std::puts("tracked guest label written and consumed");
    } catch (const std::runtime_error& error) {
        std::fprintf(stderr, "FAIL: tracked guest label: %s\n", error.what());
        ++failures;
    }
    core.Unregister(base, PageBytes);
    ::munmap(memory, 2 * PageBytes);
}

void testPinnedWriteSurvivesConsume() {
    auto& core = MemoryCore::Get();
    auto* memory = static_cast<std::uint8_t*>(::mmap(nullptr, 2 * PageBytes, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0));
    Expect(memory != MAP_FAILED, "host write pages mapped");
    if (memory == MAP_FAILED) return;
    const auto base = reinterpret_cast<std::uintptr_t>(memory);
    const auto writable = [](std::uintptr_t page) {
        const auto mapping = HostMapping::Find(page, "host write test");
        Expect(mapping && mapping->readable, "host write page remains readable");
        return mapping && mapping->writable;
    };
    const auto opened = [&] { return core.FastHostWriteCounts()[static_cast<std::size_t>(MemoryCore::FastHostWrite::Opened)]; };
    core.Register(base, 2 * PageBytes);
    static_cast<void>(core.ConsumeDirty());
    Expect(!writable(base) && !writable(base + PageBytes), "initial consume armed both pages");
    const auto before = opened();
    const bool fast = GuestArena::GuestArenaFastHostWrites_nid_no_patch();
    {
        GuestArena::HostWrite pin(memory + 16, 1);
        Expect(pin.Open() && writable(base), "host write opened its page");
        const auto first = core.ConsumeDirty();
        Expect(first == std::vector<DirtyRange>{{base, PageBytes}}, "first consume saw only the opened page");
        const bool held = writable(base);
        Expect(held && !writable(base + PageBytes), "consume must leave only the pinned page writable");
        if (held) memory[16] = 0x5a;
    }
    const auto next = core.ConsumeDirty();
    Expect(next == std::vector<DirtyRange>{{base, PageBytes}}, "the consume after unpin must see the later write");
    Expect(memory[16] == 0x5a, "the pinned byte survived");
    Expect(opened() - before == (fast ? 1u : 0u), "host write used the requested preparation path");
    std::printf("linux host write fast=%u opened=%llu byte=%u after_unpin=%zu\n", static_cast<unsigned>(fast),
                static_cast<unsigned long long>(opened() - before), static_cast<unsigned>(memory[16]), next.size());
    core.Unregister(base, 2 * PageBytes);
    ::munmap(memory, 2 * PageBytes);
}
#elif defined(_WIN32)
constexpr std::uint64_t Pages = 64;

std::uint64_t reserve(std::uint64_t pages = Pages) {
    return reinterpret_cast<std::uint64_t>(VirtualAlloc(nullptr, pages * PageBytes, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
}

void release(std::uint64_t base) {
    VirtualFree(reinterpret_cast<void*>(base), 0, MEM_RELEASE);
}

DWORD protectionAt(std::uint64_t address) {
    MEMORY_BASIC_INFORMATION info{};
    VirtualQuery(reinterpret_cast<const void*>(address), &info, sizeof(info));
    return info.Protect;
}

std::uint64_t fastCount(MemoryCore::FastHostWrite kind) {
    return MemoryCore::Get().FastHostWriteCounts()[static_cast<std::size_t>(kind)];
}

std::uint64_t hostCount(GuestArena::HostWriteCount kind) {
    std::array<std::uint64_t, static_cast<std::size_t>(GuestArena::HostWriteCount::Count)> counts{};
    GuestArena::GuestArenaHostWriteCounts_nid_no_patch(counts.data(), counts.size());
    return counts[static_cast<std::size_t>(kind)];
}

bool consumedPage(const std::vector<DirtyRange>& ranges, std::uint64_t page) {
    return std::ranges::any_of(ranges, [&](const DirtyRange& range) { return page >= range.address && page < range.address + range.size; });
}

std::atomic<int> routed{0};

LONG WINAPI routeToGuestArena(EXCEPTION_POINTERS* info) {
    if (!GuestArena::GuestArenaHandleGpuFault_nid_no_patch(info)) {
        const auto* record = info->ExceptionRecord;
        if (record->ExceptionCode != EXCEPTION_ACCESS_VIOLATION || record->NumberParameters < 2) return EXCEPTION_CONTINUE_SEARCH;
        return protectionAt(record->ExceptionInformation[1]) == PAGE_READWRITE ? EXCEPTION_CONTINUE_EXECUTION : EXCEPTION_CONTINUE_SEARCH;
    }
    routed.fetch_add(1);
    return EXCEPTION_CONTINUE_EXECUTION;
}

void testWritablePagesNeedNothing() {
    auto& core = MemoryCore::Get();
    const auto untracked = reserve(4);
    const auto ready = fastCount(MemoryCore::FastHostWrite::Ready);
    Expect(core.TryPrepareHostWrite(untracked + 0x10, 2 * PageBytes), "a host write to untracked memory takes the fast path");
    const auto base = reserve();
    core.Register(base, 4 * PageBytes);
    static_cast<void>(core.ConsumeDirty());
    core.PrepareHostWrite(base + PageBytes, 8);
    Expect(core.Pages().StateOf(base + PageBytes) == PageState::CpuDirty, "the slow host write leaves the page dirty");
    Expect(core.TryPrepareHostWrite(base + PageBytes + 0x40, 0x100), "a host write to a dirty page takes the fast path");
    Expect(fastCount(MemoryCore::FastHostWrite::Ready) == ready + 2u, "both writable writes count as ready");
    Expect(protectionAt(base + PageBytes) == PAGE_READWRITE, "the dirty page stays writable");
    core.Unregister(base, 4 * PageBytes);
    release(base);
    release(untracked);
}

void testFastPathOpensACleanPage() {
    auto& core = MemoryCore::Get();
    const auto base = reserve();
    core.Register(base, 4 * PageBytes);
    static_cast<void>(core.ConsumeDirty());
    Expect(protectionAt(base + 2 * PageBytes) == PAGE_READONLY && core.Pages().StateOf(base + 2 * PageBytes) == PageState::CpuClean, "a consumed page is clean and armed");
    const auto opened = fastCount(MemoryCore::FastHostWrite::Opened);
    Expect(core.TryPrepareHostWrite(base + 2 * PageBytes + 0x20, PageBytes), "a host write to clean pages takes the fast path");
    Expect(fastCount(MemoryCore::FastHostWrite::Opened) == opened + 1u, "the fast write counts as opened");
    Expect(protectionAt(base + 2 * PageBytes) == PAGE_READWRITE && protectionAt(base + 3 * PageBytes) == PAGE_READWRITE, "every clean page the write covers opens");
    Expect(core.Pages().StateOf(base + 2 * PageBytes) == PageState::CpuDirty && core.Pages().StateOf(base + 3 * PageBytes) == PageState::CpuDirty, "the opened pages are dirty");
    *reinterpret_cast<volatile std::uint8_t*>(base + 2 * PageBytes + 0x20) = 7;
    const auto consumed = core.ConsumeDirty();
    Expect(consumedPage(consumed, base + 2 * PageBytes) && consumedPage(consumed, base + 3 * PageBytes) && !consumedPage(consumed, base), "the next consume sees exactly the pages the fast write opened");
    Expect(protectionAt(base + 2 * PageBytes) == PAGE_READONLY, "the consume arms the written page again");
    core.Unregister(base, 4 * PageBytes);
    release(base);
}

void testGpuOwnedAndSharedPagesTakeTheSlowPath() {
    auto& core = MemoryCore::Get();
    const auto base = reserve();
    core.Register(base, 8 * PageBytes);
    static_cast<void>(core.ConsumeDirty());
    core.MarkGpuOwned(base + PageBytes, PageBytes);
    Expect(core.Pages().StateOf(base + PageBytes) == PageState::GpuOwned, "the page is GPU-owned");
    const auto owned = fastCount(MemoryCore::FastHostWrite::GpuOwned);
    Expect(!core.TryPrepareHostWrite(base + PageBytes - 8, 16), "a host write touching a GPU-owned page declines the fast path");
    Expect(fastCount(MemoryCore::FastHostWrite::GpuOwned) == owned + 1u, "the GPU-owned decline is counted");
    Expect(core.Pages().StateOf(base) == PageState::CpuClean && core.Pages().StateOf(base + PageBytes) == PageState::GpuOwned, "a declined fast write changes no page");
    core.TrackGpuShared(base + 4 * PageBytes, PageBytes);
    const auto shared = fastCount(MemoryCore::FastHostWrite::Shared);
    Expect(!core.TryPrepareHostWrite(base + 4 * PageBytes, 8), "a host write to a clean GPU-shared page declines the fast path");
    Expect(fastCount(MemoryCore::FastHostWrite::Shared) == shared + 1u && core.Pages().StateOf(base + 4 * PageBytes) == PageState::CpuClean, "the shared decline is counted and leaves the page clean");
    core.PrepareHostWrite(base + 4 * PageBytes, 8);
    Expect(core.Pages().StateOf(base + 4 * PageBytes) == PageState::CpuDirty, "the slow path opens the shared page");
    Expect(core.TryPrepareHostWrite(base + 4 * PageBytes, 8), "a dirty shared page takes the fast path");
    core.Unregister(base, 8 * PageBytes);
    release(base);
}

void landWithoutAFault(std::uintptr_t page, std::uint8_t value) {
    DWORD previous = 0;
    Expect(VirtualProtect(reinterpret_cast<void*>(page), PageBytes, PAGE_READWRITE, &previous) != 0, "open the page as the kernel's locked pages are");
    std::memset(reinterpret_cast<void*>(page), value, PageBytes);
    Expect(VirtualProtect(reinterpret_cast<void*>(page), PageBytes, previous, &previous) != 0, "restore the page's protection");
}

struct LandingRange {
    std::uintptr_t base = reserve(4);
    explicit LandingRange(bool shared) {
        auto& core = MemoryCore::Get();
        core.Register(base, 2 * PageBytes);
        static_cast<void>(core.ConsumeDirty());
        if (shared) core.TrackGpuShared(base, 2 * PageBytes);
        begin();
    }
    ~LandingRange() { MemoryCore::Get().Unregister(base, 2 * PageBytes); }
    LandingRange(const LandingRange&) = delete;
    LandingRange& operator=(const LandingRange&) = delete;
    void begin() const {
        auto& core = MemoryCore::Get();
        core.NoteHostWriteBegin(base, 2 * PageBytes);
        if (!core.TryPrepareHostWrite(base, 2 * PageBytes)) core.PrepareHostWrite(base, 2 * PageBytes);
    }
    void land() const {
        landWithoutAFault(base, 2);
        landWithoutAFault(base + PageBytes, 2);
        MemoryCore::Get().FinishHostWrite(base, 2 * PageBytes);
    }
};

void testHostWriteLandingAfterAConsume(bool shared) {
    auto& core = MemoryCore::Get();
    const auto reopened = core.HostWritesReopened();
    {
        const LandingRange quiet(shared);
        quiet.land();
        Expect(core.HostWritesReopened() == reopened, "a host write no consume overlapped ends without reopening");
        Expect(!core.ConsumeDirty().empty(), "its bytes reach the next consume");
    }
    {
        const LandingRange overlapped(shared);
        static_cast<void>(core.ConsumeDirty());
        Expect(core.Pages().StateOf(overlapped.base) == PageState::CpuClean, "a consume inside the host write closes its page");
        overlapped.land();
        Expect(core.HostWritesReopened() == reopened + 1u, "the overlapped host write reopens its pages");
        Expect(core.ConsumeDirty() == std::vector<DirtyRange>{{overlapped.base, 2 * PageBytes}}, "bytes that landed after the consume reach the next one whole");
    }
    {
        const LandingRange rewritten(shared);
        static_cast<void>(core.ConsumeDirty());
        landWithoutAFault(rewritten.base, 1);
        if (!core.TryPrepareHostWrite(rewritten.base + 8, 8)) core.PrepareHostWrite(rewritten.base + 8, 8);
        rewritten.land();
        Expect(core.ConsumeDirty() == std::vector<DirtyRange>{{rewritten.base, 2 * PageBytes}}, "a page another write reopened meanwhile is sent whole too");
    }
}

void testPartialLandingInASharedPage() {
    auto& core = MemoryCore::Get();
    const auto base = reserve(4);
    core.Register(base, PageBytes);
    static_cast<void>(core.ConsumeDirty());
    core.TrackGpuShared(base, PageBytes);
    constexpr std::uint64_t Offset = 512;
    constexpr std::uint64_t Bytes = 256;
    core.NoteHostWriteBegin(base + Offset, Bytes);
    if (!core.TryPrepareHostWrite(base + Offset, Bytes)) core.PrepareHostWrite(base + Offset, Bytes);
    static_cast<void>(core.ConsumeDirty());
    core.FinishHostWrite(base + Offset, Bytes);
    Expect(core.ConsumeDirty() == std::vector<DirtyRange>{{base + Offset, Bytes}}, "a load into part of a GPU-shared page sends exactly the bytes it covers");
    core.Unregister(base, PageBytes);
}

void testFastWritesRaceFaultsAndConsumes() {
    auto& core = MemoryCore::Get();
    constexpr std::uint64_t pages = 256;
    constexpr int writers = 4;
    constexpr int faulters = 2;
    constexpr int rounds = 4000;
    const auto base = reserve(pages);
    const auto churn = reserve(16);
    core.Register(base, pages * PageBytes);
    static_cast<void>(core.ConsumeDirty());
    void* handler = AddVectoredExceptionHandler(1, routeToGuestArena);
    std::atomic<bool> stop{false};
    std::vector<std::vector<std::uint64_t>> written(writers + faulters);
    std::set<std::uint64_t> consumed;
    std::thread consumer([&] {
        while (!stop.load()) {
            for (const auto& range : core.ConsumeDirty()) {
                for (auto page = range.address & ~(PageBytes - 1); page < range.address + range.size; page += PageBytes) consumed.insert(page);
            }
        }
    });
    std::thread churner([&] {
        while (!stop.load()) {
            core.Register(churn, 16 * PageBytes);
            std::this_thread::yield();
            core.Unregister(churn, 16 * PageBytes);
        }
    });
    std::vector<std::thread> threads;
    for (int worker = 0; worker < writers + faulters; ++worker) {
        threads.emplace_back([&, worker] {
            std::uint32_t state = 0x9e3779b9u * static_cast<std::uint32_t>(worker + 1);
            for (int round = 0; round < rounds; ++round) {
                state = state * 1664525u + 1013904223u;
                const auto page = base + (state >> 8) % pages * PageBytes;
                const auto offset = (state & 0xff) * 8u;
                if (worker < writers) {
                    if (!core.TryPrepareHostWrite(page + offset, 8)) core.PrepareHostWrite(page + offset, 8);
                    const auto spare = churn + (state >> 16) % 16 * PageBytes;
                    if (!core.TryPrepareHostWrite(spare, 8)) core.PrepareHostWrite(spare, 8);
                    *reinterpret_cast<volatile std::uint64_t*>(spare) = round;
                }
                *reinterpret_cast<volatile std::uint64_t*>(page + offset) = (static_cast<std::uint64_t>(worker) << 32) | static_cast<std::uint32_t>(round);
                written[worker].push_back(page);
            }
        });
    }
    for (auto& thread : threads) thread.join();
    stop.store(true);
    consumer.join();
    churner.join();
    for (const auto& range : core.ConsumeDirty()) {
        for (auto page = range.address & ~(PageBytes - 1); page < range.address + range.size; page += PageBytes) consumed.insert(page);
    }
    RemoveVectoredExceptionHandler(handler);
    bool all = true;
    for (const auto& pagesWritten : written) {
        for (const auto page : pagesWritten) all = all && consumed.contains(page);
    }
    Expect(all, "every page written by a fast host write or a fault reaches a consume");
    core.Unregister(base, pages * PageBytes);
    release(churn);
    release(base);
}

void benchmarkHostWrites() {
    auto& core = MemoryCore::Get();
    const auto base = reserve(4);
    core.Register(base, 4 * PageBytes);
    static_cast<void>(core.ConsumeDirty());
    core.PrepareHostWrite(base, PageBytes);
    constexpr int rounds = 1000000;
    auto start = std::chrono::steady_clock::now();
    for (int round = 0; round < rounds; ++round) static_cast<void>(core.TryPrepareHostWrite(base + 64, 64));
    const auto prepare = std::chrono::duration<double, std::nano>(std::chrono::steady_clock::now() - start).count() / rounds;
    std::vector<std::uint8_t> heap(4096);
    std::uint8_t local[64]{};
    const auto source = std::uint64_t{0x1122334455667788};
    start = std::chrono::steady_clock::now();
    for (int round = 0; round < rounds; ++round) {
        if (GuestArena::GuestArenaBeginHostWrite_nid_postfix(heap.data() + 128, 8)) {
            std::memcpy(heap.data() + 128, &source, 8);
            GuestArena::GuestArenaEndHostWrite_nid_postfix(heap.data() + 128, 8);
        }
    }
    const auto plain = std::chrono::duration<double, std::nano>(std::chrono::steady_clock::now() - start).count() / rounds;
    start = std::chrono::steady_clock::now();
    for (int round = 0; round < rounds; ++round) {
        if (GuestArena::GuestArenaBeginHostWrite_nid_postfix(local + 8, 8)) {
            std::memcpy(local + 8, &source, 8);
            GuestArena::GuestArenaEndHostWrite_nid_postfix(local + 8, 8);
        }
    }
    const auto stack = std::chrono::duration<double, std::nano>(std::chrono::steady_clock::now() - start).count() / rounds;
    std::printf("fast core prepare of a dirty page: %.1f ns; small host write to the heap: %.1f ns; to the own stack: %.1f ns\n", prepare, plain, stack);
    Expect(prepare < 1000.0 && plain < 1000.0 && stack < 1000.0, "one small fast host write takes less than 1 us");
    core.Unregister(base, 4 * PageBytes);
    release(base);
}

void testLibcFastPath() {
    if (!GuestArena::GuestArenaFastHostWrites_nid_no_patch()) {
        std::printf("APS5_RECODE_FAST_HOST_WRITES is off; skipping the guest arena fast path checks\n");
        return;
    }
    auto& core = MemoryCore::Get();
    const auto base = reserve(4);
    core.Register(base, 4 * PageBytes);
    static_cast<void>(core.ConsumeDirty());
    const auto plain = hostCount(GuestArena::HostWriteCount::Plain);
    auto* target = reinterpret_cast<std::uint8_t*>(base + PageBytes + 16);
    Expect(GuestArena::GuestArenaBeginHostWrite_nid_postfix(target, 32), "a host write to a clean tracked page begins");
    Expect(protectionAt(base + PageBytes) == PAGE_READWRITE && core.Pages().StateOf(base + PageBytes) == PageState::CpuDirty, "the fast begin opens the clean page");
    std::memset(target, 0x3c, 32);
    GuestArena::GuestArenaEndHostWrite_nid_postfix(target, 32);
    Expect(hostCount(GuestArena::HostWriteCount::Plain) == plain + 1u, "the write took the plain path");
    Expect(consumedPage(core.ConsumeDirty(), base + PageBytes), "the consume sees the fast host write");
    std::uint8_t local[32]{};
    const auto stack = hostCount(GuestArena::HostWriteCount::Stack);
    Expect(GuestArena::GuestArenaBeginHostWrite_nid_postfix(local, sizeof(local)), "a host write to the own stack begins");
    GuestArena::GuestArenaEndHostWrite_nid_postfix(local, sizeof(local));
    Expect(hostCount(GuestArena::HostWriteCount::Stack) == stack + 1u, "the own stack write is counted");
    core.MarkGpuOwned(base + 3 * PageBytes, PageBytes);
    const auto slowCore = hostCount(GuestArena::HostWriteCount::SlowCore);
    auto* owned = reinterpret_cast<std::uint8_t*>(base + 3 * PageBytes);
    if (GuestArena::GuestArenaBeginHostWrite_nid_postfix(owned, 8)) GuestArena::GuestArenaEndHostWrite_nid_postfix(owned, 8);
    Expect(hostCount(GuestArena::HostWriteCount::SlowCore) == slowCore + 1u, "a host write to a GPU-owned page takes the core's slow path");
    core.Unregister(base, 4 * PageBytes);
    release(base);
}

void testBusyPageRearmSeesWritesOfItsHashEpoch() {
    auto& core = MemoryCore::Get();
    const auto base = reserve(4);
    core.Register(base, 4 * PageBytes);
    static_cast<void>(core.ConsumeDirty());
    auto* bytes = reinterpret_cast<volatile std::uint8_t*>(base + PageBytes);
    for (std::uint8_t round = 1; round <= 3; ++round) {
        core.BumpConsumeEpoch();
        bytes[0x100] = round;
        Expect(consumedPage(core.ConsumeDirty(), base + PageBytes), "each write before the page turns busy is consumed");
    }
    Expect(core.Pages().StateOf(base + PageBytes) == PageState::CpuDirty && protectionAt(base + PageBytes) == PAGE_READWRITE, "a page written on three consumes in a row stays open as busy");
    bytes[0x200] = 0xab;
    bool seen = false;
    for (int round = 0; round < 8 && core.Pages().StateOf(base + PageBytes) != PageState::CpuClean; ++round) seen = consumedPage(core.ConsumeDirty(), base + PageBytes) || seen;
    Expect(core.Pages().StateOf(base + PageBytes) == PageState::CpuClean && protectionAt(base + PageBytes) == PAGE_READONLY, "a busy page left unchanged is armed again");
    Expect(seen, "a write to a busy page in the consume epoch that hashed it is consumed when the page is armed again");
    core.Unregister(base, 4 * PageBytes);
    release(base);
}

void testDeviceWritesKeepOtherCpuBytes() {
    auto& core = MemoryCore::Get();
    const auto base = reserve(16);
    core.Register(base, 16 * PageBytes);
    static_cast<void>(core.ConsumeDirty());
    const auto page = base + PageBytes;
    *reinterpret_cast<volatile std::uint8_t*>(page + 0x800) = 0x5a;
    Expect(core.Pages().StateOf(page) == PageState::CpuDirty, "the CPU write opens the page");
    const auto kept = core.NoteDriverWrite(page, PageBytes, page + 0x40, 8);
    Expect(core.Pages().StateOf(page) == PageState::CpuClean && protectionAt(page) == PAGE_READONLY, "the device write settles the page");
    Expect(kept == std::vector<DirtyRange>{{page, 0x40}, {page + 0x48, PageBytes - 0x48}}, "the settled page's CPU bytes around the stored ones are returned for upload");
    Expect(core.NoteDriverWrite(page, PageBytes, page + 0x40, 8).empty(), "a device write over clean pages returns nothing");
    *reinterpret_cast<volatile std::uint8_t*>(base + 5 * PageBytes) = 1;
    Expect(core.NoteDriverWrite(base, 16 * PageBytes, page + 0x40, 8) == std::vector<DirtyRange>{{base + 5 * PageBytes, PageBytes}}, "a dirty page beside the stored bytes is returned whole");
    Expect(!consumedPage(core.ConsumeDirty(), base + 5 * PageBytes), "a settled page is not consumed again");
    core.Unregister(base, 16 * PageBytes);
    release(base);
}

void testStoreHashesCap() {
    auto& core = MemoryCore::Get();
    constexpr std::uint64_t Pages = 4200u;
    const auto base = reserve(Pages);
    core.Register(base, Pages * PageBytes);
    core.PrepareHostWrite(base, Pages * PageBytes);
    static_cast<void>(core.ConsumeDirty());
    Expect(core.Pages().StateOf(base + 4152u * PageBytes) == PageState::CpuClean, "pages past the storeHashes cap are still armed");
    *reinterpret_cast<volatile std::uint8_t*>(base + 4150u * PageBytes) = 1u;
    *reinterpret_cast<volatile std::uint8_t*>(base + 4151u * PageBytes) = 2u;
    Expect(core.Pages().StateOf(base + 4150u * PageBytes) == PageState::CpuDirty && core.Pages().StateOf(base + 4151u * PageBytes) == PageState::CpuDirty, "adjacent writes past the storeHashes cap open their own pages");
    Expect(core.Pages().StateOf(base + 4152u * PageBytes) == PageState::CpuClean, "unhashed pages past the storeHashes cap are skipped safely by GrowWriteFault");
    *reinterpret_cast<volatile std::uint8_t*>(base) = 3u;
    *reinterpret_cast<volatile std::uint8_t*>(base + PageBytes) = 4u;
    Expect(core.Pages().StateOf(base + 2u * PageBytes) == PageState::CpuDirty, "hashed pages within the storeHashes cap still grow on adjacent faults");
    core.Unregister(base, Pages * PageBytes);
    release(base);
}

void testGuestCopyOutWatchedPages() {
    auto& core = MemoryCore::Get();
    const auto base = reserve(2u);
    core.Register(base, 2u * PageBytes);
    static_cast<void>(core.ConsumeDirty());
    Expect(protectionAt(base) == PAGE_READONLY && protectionAt(base + PageBytes) == PAGE_READONLY, "registered pages are armed read-only");
    const std::array<std::uint32_t, 4> pattern{0x11223344u, 0x55667788u, 0x99aabbccu, 0xddeeff00u};
    Expect(GuestCopyOut_nid_no_patch(reinterpret_cast<void*>(base + 16u), pattern.data(), sizeof(pattern)), "GuestCopyOut succeeds on a watched read-only page");
    Expect(std::memcmp(reinterpret_cast<const void*>(base + 16u), pattern.data(), sizeof(pattern)) == 0, "GuestCopyOut writes expected bytes to watched page");
    const std::array<std::uint8_t, 12> rows{1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12};
    Expect(GuestCopyOutRows_nid_no_patch(reinterpret_cast<void*>(base + PageBytes + 32u), 16u, rows.data(), 4u, 4u, 3u), "GuestCopyOutRows succeeds on a watched read-only page");
    Expect(std::memcmp(reinterpret_cast<const void*>(base + PageBytes + 32u), rows.data(), 4u) == 0 &&
        std::memcmp(reinterpret_cast<const void*>(base + PageBytes + 48u), rows.data() + 4u, 4u) == 0 &&
        std::memcmp(reinterpret_cast<const void*>(base + PageBytes + 64u), rows.data() + 8u, 4u) == 0,
        "GuestCopyOutRows writes expected rows to watched page");
    core.Unregister(base, 2u * PageBytes);
    release(base);

    const auto readOnly = reserve(1u);
    DWORD oldProtect = 0;
    Expect(VirtualProtect(reinterpret_cast<void*>(readOnly), PageBytes, PAGE_READONLY, &oldProtect) != 0, "untracked page marked read-only");
    Expect(!GuestCopyOut_nid_no_patch(reinterpret_cast<void*>(readOnly), pattern.data(), sizeof(pattern)), "GuestCopyOut refuses genuinely read-only untracked memory");
    release(readOnly);
}
#endif

}

int main() {
#ifdef _WIN32
    _putenv_s("APS5_PROTECT_TRACKING", "1");
    auto& core = MemoryCore::Get();
    Expect(core.Install(), "the memory core installs its fault handler");
    testWritablePagesNeedNothing();
    testFastPathOpensACleanPage();
    testGpuOwnedAndSharedPagesTakeTheSlowPath();
    testLibcFastPath();
    testFastWritesRaceFaultsAndConsumes();
    testBusyPageRearmSeesWritesOfItsHashEpoch();
    testDeviceWritesKeepOtherCpuBytes();
    testStoreHashesCap();
    testGuestCopyOutWatchedPages();
    testHostWriteLandingAfterAConsume(false);
    testHostWriteLandingAfterAConsume(true);
    testPartialLandingInASharedPage();
    benchmarkHostWrites();
    core.Uninstall();
#elif defined(__linux__)
    auto& core = MemoryCore::Get();
    if (!core.Install()) {
        std::fprintf(stderr, "memory core installation failed\n");
        return 1;
    }
    for (const auto command : {PacketKind::Wait, PacketKind::Release, PacketKind::Event}) {
        testPatchDuringOpening(command, PacketPage::Writable);
        testPatchDuringOpening(command, PacketPage::ReadOnly);
        testPatchDuringOpening(command, PacketPage::FailedOpen);
        testPatchDuringOpening(command, PacketPage::RemappedReadOnly);
    }
    testTrackedLabelWrite();
    testPinnedWriteSurvivesConsume();
    testReadOnlyRetry(false);
    testReadOnlyRetry(true);
    testPatchDuringLockedOpen(false);
    testPatchDuringLockedOpen(true);
    core.Uninstall();
#endif
    if (failures != 0) {
        std::fprintf(stderr, "%d failure(s)\n", failures);
        return 1;
    }
    std::printf("unified host write tests passed\n");
    return 0;
}
