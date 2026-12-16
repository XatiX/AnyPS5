#include "prx/libSceAgcDriver/Unified/include/MemoryCore.hpp"
#include "prx/libc/include/GuestArena.hpp"
#include "prx/libc/include/specifics/linux/HostMapping.hpp"
#include "prx/libkernel/include/Api.hpp"
#include <algorithm>
#include <array>
#include <cstdint>
#include <cstdio>
#include <stdexcept>
#include <sys/mman.h>
#include <unistd.h>
#include <vector>

using namespace AgcDriver::Unified;

namespace {

int failures = 0;

void Expect(bool ok, const char* message) {
    if (ok) return;
    std::fprintf(stderr, "FAIL: %s\n", message);
    ++failures;
}

bool tracked(std::uintptr_t page) {
    const auto mapping = HostMapping::Find(page, "host write recovery");
    std::uintptr_t end = 0;
    bool readable = false;
    bool writable = false;
    const bool owned = GuestArena::GuestArenaArmedProtection_nid_no_patch(page, &end, &readable, &writable);
    return mapping && mapping->readable && !mapping->writable && owned && readable && writable &&
           end >= page + PageBytes && MemoryCore::Get().Pages().StateOf(page) == PageState::CpuClean;
}

bool noAccess(std::uintptr_t page) {
    const auto mapping = HostMapping::Find(page, "plane protection");
    std::uintptr_t end = 0;
    bool readable = false;
    bool writable = false;
    return mapping && !mapping->readable && !mapping->writable && !mapping->executable &&
           GuestArena::GuestArenaArmedProtection_nid_no_patch(page, &end, &readable, &writable) &&
           readable && writable && end >= page + PageBytes;
}

bool publishPlanes(MemoryCore& core, std::uintptr_t first) {
    const auto second = first + PageBytes;
    const std::array prior{ProtectionChange{first, PageBytes, Protection::ReadOnly},
                           ProtectionChange{second, PageBytes, Protection::NoAccess}};
    if (!core.Protection().ArmPlanes(prior)) return false;
    static_cast<void>(core.Pages().MarkGpuOwned(first, PageBytes));
    core.Written().Note(first, 2 * PageBytes, 42);
    return true;
}

void stackOverPlane(MemoryCore& core) {
    const int fd = ::memfd_create("stack plane", MFD_CLOEXEC);
    if (fd < 0 || ::ftruncate(fd, PageBytes) != 0) {
        if (fd >= 0) ::close(fd);
        Expect(false, "allocate stack backing");
        return;
    }
    void* memory = ::mmap(nullptr, PageBytes, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    void* alias = ::mmap(nullptr, PageBytes, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    ::close(fd);
    if (memory == MAP_FAILED || alias == MAP_FAILED) {
        if (memory != MAP_FAILED) ::munmap(memory, PageBytes);
        if (alias != MAP_FAILED) ::munmap(alias, PageBytes);
        Expect(false, "map stack backing and driver view");
        return;
    }
    struct Host final : MemoryHost {
        std::uintptr_t page = 0;
        std::byte* view = nullptr;
        unsigned waits = 0;
        std::uint64_t completed = 0;
        std::uint64_t Completed() override { return completed; }
        bool WaitFor(std::uint64_t serial) override {
            const GuestArena::PlaneSpan plane{page, PageBytes};
            Expect(noAccess(page), "the stack remains inaccessible during the wait");
            Expect(!GuestArena::GuestArenaTryArmPlanes_nid_no_patch(&plane, 1), "stack preparation excludes a new plane");
            if (++waits == 1) return false;
            completed = serial;
            return true;
        }
        bool ReadMirror(std::uint64_t address, std::span<std::byte> out) override {
            if (address != page || out.size() != PageBytes) return false;
            std::fill(out.begin(), out.end(), std::byte{0x5a});
            return true;
        }
        std::byte* View(std::uint64_t address, std::size_t bytes) override {
            return address == page && bytes == PageBytes ? view : nullptr;
        }
        void Upload(std::uint64_t, std::uint64_t) override {}
        bool Bypass() override { return false; }
    } host;
    const auto page = reinterpret_cast<std::uintptr_t>(memory);
    host.page = page;
    host.view = static_cast<std::byte*>(alias);
    Protector untracked;
    const std::array prior{ProtectionChange{page, PageBytes, Protection::ReadWrite}};
    const bool armed = untracked.ArmPlanes(prior);
    const auto initial = HostMapping::Find(page, "untracked plane");
    Expect(!armed && initial && initial->writable, "without the Linux owner a plane cannot bypass stack exclusion");
    if (armed) Expect(::mprotect(memory, PageBytes, PROT_READ | PROT_WRITE) == 0, "restore the test mapping");
    core.SetHost(&host);
    core.Register(page, PageBytes);
    static_cast<void>(core.ConsumeDirty());
    const std::array planes{DirtyRange{page, PageBytes}};
    Expect(core.TryNotePlaneWrites(planes, 51) && noAccess(page), "a depth plane owns the future stack");
    auto* guest = static_cast<std::byte*>(memory);
    auto* stack = guest + 16;
    const auto registerStack = [&] {
        try {
            GuestArena::GuestArenaNoteStack_nid_postfix(stack, PageBytes - 32);
            return true;
        } catch (const std::runtime_error&) {
            return false;
        }
    };
    std::uintptr_t begin = 0;
    std::uintptr_t end = 0;
    const auto registered = [&] { return GuestArena::GuestArenaStackIn_nid_postfix(page, PageBytes, &begin, &end); };
    const bool first = registerStack();
    Expect(!first && host.waits == 1 && !registered() && noAccess(page) && core.Pages().StateOf(page) == PageState::GpuOwned &&
           core.Written().Pending(page, PageBytes) == 51, "a failed stack wait retains protection, ownership and the writer");
    if (first) GuestArena::GuestArenaForgetStack_nid_postfix(stack, PageBytes - 32);
    const bool retry = registerStack();
    const auto access = HostMapping::Find(page, "stack after wait");
    const bool ready = retry && host.waits == 2 && registered() && access && access->readable && access->writable &&
                       core.Pages().StateOf(page) == PageState::CpuDirty && !core.Written().Any(page, PageBytes);
    Expect(ready && std::all_of(guest, guest + PageBytes, [](auto b) { return b == std::byte{0x5a}; }),
           "the retry registers a writable stack with the entire completed plane");
    if (ready) {
        *stack = std::byte{0x73};
        core.FlushGpuWrites(page, PageBytes);
        Expect(*stack == std::byte{0x73} && !core.TryNotePlaneWrites(planes, 52), "the live stack retains its store and refuses rearming");
    }
    if (retry) GuestArena::GuestArenaForgetStack_nid_postfix(stack, PageBytes - 32);
    Expect(!registered() && core.TryNotePlaneWrites(planes, 53), "forgetting the stack releases the exclusion");
    core.Written().Discard(page, PageBytes);
    core.Unregister(page, PageBytes);
    core.SetHost(nullptr);
    ::munmap(alias, PageBytes);
    ::munmap(memory, PageBytes);
}

void heldPlane(MemoryCore& core) {
    constexpr auto bytes = 2 * PageBytes;
    const int fd = ::memfd_create("plane backing", MFD_CLOEXEC);
    if (fd < 0 || ::ftruncate(fd, bytes) != 0) {
        if (fd >= 0) ::close(fd);
        Expect(false, "allocate plane backing");
        return;
    }
    void* memory = ::mmap(nullptr, bytes, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (memory == MAP_FAILED) {
        ::close(fd);
        Expect(false, "map plane backing");
        return;
    }
    std::array<std::byte, bytes> expected{};
    std::fill_n(expected.begin(), PageBytes, std::byte{0x35});
    std::fill_n(expected.begin() + PageBytes, PageBytes, std::byte{0x79});
    std::copy(expected.begin(), expected.end(), static_cast<std::byte*>(memory));
    const auto first = reinterpret_cast<std::uintptr_t>(memory);
    const auto second = first + PageBytes;
    core.Register(first, bytes);
    static_cast<void>(core.ConsumeDirty());
    core.MarkGpuOwned(second, PageBytes);
    core.Written().Note(second, PageBytes, 41);
    Expect(tracked(first) && noAccess(second), "the original owner starts with actual no access");
    const auto serial = GuestArena::GuestArenaArmSerial_nid_no_patch();
    static bool called;
    called = false;
    GuestArena::GuestArenaSetGpuHostWriteFastHook_nid_no_patch(nullptr);
    GuestArena::GuestArenaSetGpuHostWriteGate_nid_no_patch([](std::uintptr_t address, std::size_t) {
        auto& core = MemoryCore::Get();
        const auto owned = address & ~(PageBytes - 1);
        called = true;
        Expect(!publishPlanes(core, owned - PageBytes), "a pinned owner refuses the two-span arm");
        Expect(noAccess(owned), "held refusal must keep the original plane inaccessible while pinned");
        return false;
    });
    {
        GuestArena::HostWrite pin(static_cast<std::byte*>(memory) + PageBytes + 17, 3);
        Expect(called && !pin.Open(), "the rejecting gate runs with a pin and refuses host access");
    }
    GuestArena::GuestArenaSetGpuHostWriteGate_nid_no_patch(nullptr);
    Expect(GuestArena::GuestArenaArmSerial_nid_no_patch() == serial, "a pinned second span must refuse before arming the first");
    Expect(noAccess(second), "held rollback must preserve actual no access after unpin");
    Expect(tracked(first) && core.Pages().StateOf(second) == PageState::GpuOwned &&
           core.Written().In(first, bytes) == std::vector<WrittenRange>{{second, second + PageBytes, 41}},
           "a held arm preserves the original writer without a new note on either span");
    std::array<std::byte, bytes> observed{};
    Expect(::pread(fd, observed.data(), bytes, 0) == static_cast<ssize_t>(bytes) && observed == expected,
           "both spans retain their bytes on refusal");
    Expect(publishPlanes(core, first) && noAccess(first) && noAccess(second) &&
           core.Written().In(first, bytes) == std::vector<WrittenRange>{{first, first + bytes, 42}},
           "after unpin both spans accept the new writer");
    core.Written().Discard(first, bytes);
    core.Unregister(first, bytes);
    ::munmap(memory, bytes);
    ::close(fd);
}

struct TestError {};

void interruptedWrites(MemoryCore& core) {
    void* memory = ::mmap(nullptr, 2 * PageBytes, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    Expect(memory != MAP_FAILED, "map test pages");
    if (memory == MAP_FAILED) return;
    const auto first = reinterpret_cast<std::uintptr_t>(memory);
    const auto second = first + PageBytes;
    core.Register(first, 2 * PageBytes);
    static_cast<void>(core.ConsumeDirty());
    Expect(tracked(first) && tracked(second), "both pages initially tracked");
    GuestArena::GuestArenaSetGpuHostWriteFastHook_nid_no_patch([](std::uintptr_t, std::size_t) -> bool { throw TestError{}; });
    try {
        GuestArena::HostWrite write(memory, 1);
        Expect(false, "quick hook must throw");
    } catch (const TestError&) {
    }
    GuestArena::GuestArenaSetGpuHostWriteFastHook_nid_no_patch(nullptr);
    Expect(tracked(first), "failed quick preparation must leave the clean page armed");
    bool held = false;
    Expect(GuestArena::GuestArenaTrackProtect_nid_no_patch(first, PageBytes, static_cast<std::uint32_t>(Protection::ReadOnly), &held) && !held,
           "failed preparation must release its pin");

    core.Protection().Track([](std::uintptr_t, std::size_t, std::uint32_t, bool*) -> bool { throw TestError{}; });
    try {
        static_cast<void>(core.TryPrepareHostWrite(second, 1));
        Expect(false, "tracker must throw during open");
    } catch (const TestError&) {
    }
    core.Protection().Track(GuestArena::GuestArenaTrackProtect_nid_no_patch);
    const bool opening = core.Pages().HasOpeningFaults();
    Expect(!opening, "failed tracker open must finish its write fault");
    if (opening) core.Pages().EndWriteFault(second);
    const auto dirty = core.ConsumeDirty();
    Expect(!core.Pages().HasPendingFaults(), "consume must drain the interrupted write");
    Expect(dirty == std::vector<DirtyRange>{{second, PageBytes}} && tracked(second), "interrupted write must be consumed and rearmed");
    GuestArena::GuestArenaSetGpuHostWriteFastHook_nid_no_patch([](std::uintptr_t address, std::size_t bytes) {
        return MemoryCore::Get().TryPrepareHostWrite(address, bytes);
    });
    core.Protection().Track([](std::uintptr_t, std::size_t, std::uint32_t, bool*) { return false; });
    const auto opened = core.Counts().hostWritesOpened;
    const auto quick = core.FastHostWriteCounts()[static_cast<std::size_t>(MemoryCore::FastHostWrite::Opened)];
    {
        GuestArena::HostWrite write(reinterpret_cast<void*>(second), 1);
        Expect(!write.Open(), "a refused tracker open must reject the host write");
    }
    Expect(core.Counts().hostWritesOpened == opened &&
           core.FastHostWriteCounts()[static_cast<std::size_t>(MemoryCore::FastHostWrite::Opened)] == quick,
           "a refused tracker open must not count as opened");
    core.Protection().Track(GuestArena::GuestArenaTrackProtect_nid_no_patch);
    const bool stillOpening = core.Pages().HasOpeningFaults();
    Expect(!stillOpening, "a refused tracker open must finish its write fault");
    if (stillOpening) core.Pages().EndWriteFault(second);
    {
        GuestArena::HostWrite retry(reinterpret_cast<void*>(second), 1);
        const auto mapping = HostMapping::Find(second, "retry before consume");
        Expect(!retry.Open() || (mapping && mapping->writable), "a retry must not report a protected page as writable");
    }
    const auto before = core.Pages().Counts().keptBusy;
    const bool reported = core.ConsumeDirty() == std::vector<DirtyRange>{{second, PageBytes}};
    const auto kept = core.Pages().Counts().keptBusy - before;
    const bool busy = core.Pages().HasBusyIn(second, PageBytes);
    const auto access = HostMapping::Find(second, "refused write");
    const bool armed = tracked(second);
    std::printf("refused write reported=%d busy=%d kept=%llu read_only=%d tracked=%d\n", reported, busy,
                static_cast<unsigned long long>(kept), access && access->readable && !access->writable, armed);
    Expect(!busy && kept == 0, "failed openings must not promote a page to busy");
    Expect(reported && armed, "refused write must rearm without a leaked pin");
    {
        GuestArena::HostWrite retry(reinterpret_cast<void*>(second), 1);
        const auto mapping = HostMapping::Find(second, "retry after consume");
        const bool ready = retry.Open() && mapping && mapping->writable;
        Expect(ready, "write after a refused open must recover");
        if (ready) *reinterpret_cast<volatile std::uint8_t*>(second) = 0x5a;
    }
    Expect(core.ConsumeDirty() == std::vector<DirtyRange>{{second, PageBytes}} && tracked(second) &&
           *reinterpret_cast<volatile std::uint8_t*>(second) == 0x5a, "recovered write must survive consumption");
    core.Unregister(first, 2 * PageBytes);
    ::munmap(memory, 2 * PageBytes);
}

void refusedInFrame(MemoryCore& core) {
    void* memory = ::mmap(nullptr, PageBytes, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    Expect(memory != MAP_FAILED, "map frame test page");
    if (memory == MAP_FAILED) return;
    const auto page = reinterpret_cast<std::uintptr_t>(memory);
    const std::array<std::pair<std::uint64_t, std::uint64_t>, 1> span{{{page, PageBytes}}};
    core.Register(page, PageBytes);
    static_cast<void>(core.ConsumeDirty());
    core.AdvanceFrame();
    for (unsigned i = 0; i < PageTable::BusyAfterWrites; ++i) {
        core.Protection().Track([](std::uintptr_t, std::size_t, std::uint32_t, bool*) { return false; });
        const bool opened = core.TryPrepareHostWrite(page, 1);
        core.Protection().Track(GuestArena::GuestArenaTrackProtect_nid_no_patch);
        Expect(!opened, "same-frame tracker refusal must reach the caller");
        const auto dirty = core.ConsumeDirtyIn(span);
        const bool rearmed = tracked(page) && !core.Pages().HasBusyIn(page, PageBytes);
        Expect(dirty == std::vector<DirtyRange>{{page, PageBytes}} && rearmed, "ranged consume must rearm same-frame refusals");
        if (!rearmed) break;
    }
    if (tracked(page)) {
        for (unsigned i = 1; i <= PageTable::BusyAfterWrites; ++i) {
            const bool opened = core.TryPrepareHostWrite(page, 1);
            const auto access = HostMapping::Find(page, "same-frame write");
            const bool ready = opened && access && access->writable;
            Expect(ready, "same-frame write must recover");
            if (!ready) break;
            *static_cast<volatile std::uint8_t*>(memory) = static_cast<std::uint8_t>(i);
            Expect(core.ConsumeDirtyIn(span) == std::vector<DirtyRange>{{page, PageBytes}}, "same-frame write must be reported");
            Expect(core.Pages().HasBusyIn(page, PageBytes) == (i == PageTable::BusyAfterWrites), "only successful writes count toward busy promotion");
        }
    }
    core.Unregister(page, PageBytes);
    ::munmap(memory, PageBytes);
}

void sameOffset(MemoryCore& core) {
    constexpr std::size_t bytes = 0x10000;
    std::int64_t physical = 0;
    if (sceKernelAllocateDirectMemory(0, INT64_MAX, bytes, bytes, 0, &physical) != 0) {
        Expect(false, "allocate direct pages");
        return;
    }
    void* memory = nullptr;
    if (sceKernelMapDirectMemory(&memory, bytes, 3, 0, physical, bytes) != 0) {
        Expect(false, "map direct pages");
    } else {
        const auto base = reinterpret_cast<std::uintptr_t>(memory);
        const auto page = base + PageBytes;
        core.Register(page, PageBytes);
        static_cast<void>(core.ConsumeDirty());
        Expect(tracked(page), "initial direct page tracked");
        void* again = memory;
        Expect(sceKernelMapDirectMemory(&again, bytes, 3, 0x10, physical, bytes) == 0 && again == memory, "same-offset fixed map");
        const bool armed = tracked(page);
        Expect(armed, "same-offset direct remap must preserve clean tracking");
        const auto neighbor = HostMapping::Find(base, "direct neighbor");
        Expect(neighbor && neighbor->writable, "untracked neighbor must stay writable");
        if (armed) {
            GuestArena::HostWrite write(reinterpret_cast<void*>(page), 1);
            const auto after = HostMapping::Find(page, "direct write");
            const bool ready = write.Open() && after && after->writable;
            Expect(ready, "host write after remap must open the page");
            if (ready) *reinterpret_cast<volatile std::uint8_t*>(page) = 0x5a;
        }
        if (armed) {
            Expect(core.ConsumeDirty() == std::vector<DirtyRange>{{page, PageBytes}}, "first write after remap must be consumed");
            Expect(*reinterpret_cast<volatile std::uint8_t*>(page) == 0x5a, "direct write must survive");
        }
        core.Unregister(page, PageBytes);
        Expect(sceKernelMunmap(base, bytes) == 0, "unmap direct pages");
    }
    Expect(sceKernelReleaseDirectMemory(physical, bytes) == 0, "release direct pages");
}

}

int main() {
    auto& core = MemoryCore::Get();
    if (!core.Install()) return 1;
    sameOffset(core);
    interruptedWrites(core);
    refusedInFrame(core);
    stackOverPlane(core);
    heldPlane(core);
    core.Uninstall();
    if (failures != 0) return 1;
    std::puts("host write recovery and direct remap passed");
    return 0;
}
