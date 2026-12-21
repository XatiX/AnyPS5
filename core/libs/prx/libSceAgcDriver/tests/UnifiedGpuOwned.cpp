#include "prx/libc/include/GuestAllocations.hpp"
#include "prx/libSceAgcDriver/Execution/include/GuestMemory.hpp"
#include "prx/libSceAgcDriver/Execution/include/ShaderMemory.hpp"
#include "prx/libSceAgcDriver/Unified/include/MemoryCore.hpp"
#include "prx/libSceAgcDriver/Unified/include/MirrorHost.hpp"
#include "prx/libSceAgcDriver/Unified/include/RecordLoop.hpp"
#include <algorithm>
#include <array>
#include <atomic>
#include <condition_variable>
#include <memory>
#include <mutex>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <functional>
#include <thread>
#include <vector>
#ifdef __linux__
#include <sys/mman.h>
#endif
#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include "prx/libc/include/GuestArena.hpp"
#endif

namespace AgcDriver {

struct ShaderMemoryReadTest {
    static bool Fetch(ShaderMemory& memory, std::uint64_t address, std::span<std::uint32_t> words) {
        if (words.size() == 1) return ShaderMemory::read(&memory, address, words.data());
        return ShaderMemory::readWords(&memory, address, words.data(), words.size());
    }
    // True when the capture holds the word's block as read (so a retry would not read it again).
    static bool Valid(ShaderMemory& memory, std::uint64_t address) {
        const auto& page = memory.page(address & ~static_cast<std::uint64_t>(ShaderMemory::PageBytes - 1u));
        return page.valid.Test(static_cast<std::size_t>((address % ShaderMemory::PageBytes) / sizeof(std::uint32_t)));
    }
};

}

using namespace AgcDriver::Unified;

namespace {

int failures = 0;

void Expect(bool condition, const char* what) {
    if (condition) return;
    std::fprintf(stderr, "FAIL: %s\n", what);
    ++failures;
}

void testDiffHistoryAcrossReplacement() {
    constexpr std::size_t size = 3 * PageBytes;
    constexpr std::uintptr_t address = 0x71000000;
    struct Host final : MemoryHost {
        std::vector<std::byte> data = std::vector<std::byte>(3 * PageBytes, std::byte{0x10});
        std::size_t uploads = 0;
        std::uint64_t Completed() override { return 20; }
        bool WaitFor(std::uint64_t) override { return true; }
        bool ReadMirror(std::uint64_t, std::span<std::byte>) override { return false; }
        std::byte* View(std::uint64_t at, std::size_t bytes) override {
            if (at != address || bytes != data.size()) return nullptr;
            return data.data();
        }
        void Upload(std::uint64_t, std::uint64_t) override { ++uploads; }
        bool Bypass() override { return false; }
    } host;
    auto& core = MemoryCore::Get();
    core.SetHost(&host);
    const std::vector<std::byte> before(size, std::byte{0x10});
    auto first = before;
    first[0] = first[PageBytes] = first[2 * PageBytes - 1] = first[2 * PageBytes] = std::byte{0x20};
    core.LandDiff(address, before, first, 1);
    Expect(host.data == first, "completed writes reach all three original pages");
    GuestAllocations::GuestAllocationsInvalidate_nid_postfix(address + PageBytes, PageBytes);
    host.data[PageBytes + 1] = std::byte{0x33};
    auto next = before;
    next[PageBytes + 2] = std::byte{0x44};
    core.LandDiff(address, before, next, 2);
    Expect(host.data[0] == before[0] && host.data[2 * PageBytes] == before[2 * PageBytes], "both surviving pages still chain");
    Expect(host.data[PageBytes] == first[PageBytes] && host.data[2 * PageBytes - 1] == first[2 * PageBytes - 1], "replacement bytes matching old results are preserved");
    Expect(host.data[PageBytes + 1] == std::byte{0x33} && host.data[PageBytes + 2] == std::byte{0x44}, "preserve foreign CPU data and land a new GPU change");
    Expect(host.uploads != 0, "stale mirror requests a fresh upload");

    auto replacement = next;
    host.data.swap(replacement);
    core.LandDiff(address, before, before, 3);
    Expect(host.data[PageBytes + 2] == std::byte{0x44}, "a different host view cannot inherit an older landing");

    host.data = before;
    core.LandDiff(address, before, first, 4);
    GuestAllocations::GuestAllocationsInvalidate_nid_postfix(address + size, PageBytes);
    core.LandDiff(address, before, before, 5);
    Expect(host.data == before, "an adjacent invalidation preserves the chain");
    core.SetHost(nullptr);
}

void testTakeForGpuSplitsWholePagesFromEdges() {
    PageTable table;
    const std::uint64_t base = 0x40000000;
    static_cast<void>(table.Register(base, 8 * PageBytes));
    std::vector<ProtectionChange> changes;
    static_cast<void>(table.ConsumeDirty(changes));
    static_cast<void>(table.HandleWrite(base + 3 * PageBytes, changes));
    const auto take = table.TakeForGpu(base + 0x800, 5 * PageBytes);
    Expect(take.owned.size() == 1 && take.owned[0].address == base + PageBytes && take.owned[0].size == 4 * PageBytes, "the whole pages inside a write become GPU-owned");
    Expect(take.open.size() == 2 && take.open[0].address == base + 0x800 && take.open[0].size == 0x800 && take.open[1].address == base + 5 * PageBytes && take.open[1].size == 0x800, "the partial head and tail stay open as byte ranges");
    Expect(take.dirty.size() == 1 && take.dirty[0].address == base + 3 * PageBytes && take.dirty[0].size == PageBytes, "a page the CPU had written is reported for upload");
    Expect(table.StateOf(base + PageBytes) == PageState::GpuOwned && table.StateOf(base) == PageState::CpuClean && table.StateOf(base + 5 * PageBytes) == PageState::CpuClean, "only the whole pages change state");
    Expect(take.changes.size() == 1 && take.changes[0].protection == Protection::NoAccess && take.changes[0].size == 4 * PageBytes, "the owned pages are closed in one change");
    const auto small = table.TakeForGpu(base + 6 * PageBytes + 0x10, 0x20);
    Expect(small.owned.empty() && small.open.size() == 1 && small.open[0].size == 0x20, "a write inside one page takes no page");
    const auto unknown = table.TakeForGpu(base + 64 * PageBytes, 2 * PageBytes);
    Expect(unknown.owned.empty() && unknown.open.size() == 1 && unknown.open[0].size == 2 * PageBytes, "untracked pages are left open");
}

void testTakeForGpuAfterCompletionLeavesDirtyPagesOpen() {
    PageTable table;
    const std::uint64_t base = 0x50000000;
    static_cast<void>(table.Register(base, 4 * PageBytes));
    std::vector<ProtectionChange> changes;
    static_cast<void>(table.ConsumeDirty(changes));
    static_cast<void>(table.HandleWrite(base + PageBytes, changes));
    const auto take = table.TakeForGpu(base, 3 * PageBytes, false);
    Expect(take.dirty.empty() && take.owned.size() == 2 && take.owned[0].address == base && take.owned[1].address == base + 2 * PageBytes, "clean pages are owned around a dirty one");
    Expect(take.open.size() == 1 && take.open[0].address == base + PageBytes && take.open[0].size == PageBytes, "a page the CPU wrote after the batch stays open for a byte-wise landing");
    Expect(table.StateOf(base + PageBytes) == PageState::CpuDirty, "the dirty page keeps its state");
}

constexpr std::uint64_t Pages = 16;

#ifdef _WIN32

std::uint64_t reserve() {
    return reinterpret_cast<std::uint64_t>(VirtualAlloc(nullptr, Pages * PageBytes, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
}

DWORD protectionAt(std::uint64_t address) {
    MEMORY_BASIC_INFORMATION info{};
    VirtualQuery(reinterpret_cast<const void*>(address), &info, sizeof(info));
    return info.Protect;
}

#endif

class FakeHost final : public MemoryHost {
public:
    std::uint64_t base = 0;
    std::vector<std::byte> mirror = std::vector<std::byte>(Pages * PageBytes);
    std::vector<std::byte> shadow = std::vector<std::byte>(Pages * PageBytes);
    std::byte* alias = nullptr;
    std::atomic<std::uint64_t> completed{0};
    std::atomic<std::uint64_t> waits{0};
    std::atomic<std::uint64_t> uploads{0};
    std::atomic<bool> bypass{false};
    std::atomic<bool> hidden{false};
    std::atomic<bool> viewBusy{false};
    std::atomic<std::uint64_t> split{0};
    std::function<void()> onReadMirror;
    std::atomic<unsigned> reads{0};
    std::atomic<std::uint64_t> removals{0};
    bool requireRecorder = false;
    bool failWait = false;
    bool failRead = false;
    bool failWide = false;

    Mapping CurrentMapping() override {
        return {GuestAllocations::GuestAllocationsMapGeneration_nid_postfix(), removals.load()};
    }
    std::uint64_t Completed() override { return completed.load(); }
    bool WaitFor(std::uint64_t serial) override {
        waits.fetch_add(1);
        if (failWait) return false;
        auto seen = completed.load();
        while (seen < serial && !completed.compare_exchange_weak(seen, serial)) {
        }
        return true;
    }
    bool ReadFaultMirror(std::uint64_t address, std::span<std::byte> out) override {
        if (!requireRecorder) return ReadMirror(address, out);
        std::unique_lock lock(Loop::RecordMutex(), std::defer_lock);
        return lock.try_lock_for(std::chrono::milliseconds(200) / MemoryCore::ResolveAttempts) && ReadMirror(address, out);
    }
    bool ReadMirror(std::uint64_t address, std::span<std::byte> out) override {
        ++reads;
        std::memcpy(out.data(), mirror.data() + (address - base), out.size());
        if (onReadMirror) onReadMirror();
        return !failRead && (!failWide || out.size() == PageBytes);
    }
    std::byte* View(std::uint64_t address, std::size_t bytes) override {
        if (viewBusy.load()) return nullptr;
        const auto boundary = split.load();
        if (hidden.load() || (address < boundary && address + bytes > boundary)) return nullptr;
        return (alias != nullptr ? alias : shadow.data()) + (address - base);
    }
    std::byte* PatientView(std::uint64_t address, std::size_t bytes) override {
        const auto boundary = split.load();
        if (hidden.load() || (address < boundary && address + bytes > boundary)) return nullptr;
        return (alias != nullptr ? alias : shadow.data()) + (address - base);
    }
    std::vector<DirtyRange> ViewedPieces(std::uint64_t address, std::uint64_t size) override {
        const auto boundary = split.load();
        if (hidden.load()) return {};
        if (address >= boundary || address + size <= boundary) return {{address, size}};
        return {{address, boundary - address}, {boundary, address + size - boundary}};
    }
    std::mutex uploadMutex;
    std::vector<DirtyRange> uploadedRanges;
    void Upload(std::uint64_t address, std::uint64_t size) override {
        uploads.fetch_add(1);
        std::lock_guard lock(uploadMutex);
        uploadedRanges.push_back({address, size});
    }
    bool Bypass() override { return bypass.load(); }
};

struct FaultFixture {
    alignas(PageBytes) std::array<std::byte, 2 * PageBytes> guest{};
    FakeHost host;
    std::unique_ptr<MemoryCore> core = std::make_unique<MemoryCore>();

    FaultFixture() {
        host.base = reinterpret_cast<std::uintptr_t>(guest.data());
        core->Protection().Track([](std::uintptr_t, std::size_t, std::uint32_t, bool* held) {
            *held = false;
            return true;
        });
        core->SetHost(&host);
        core->Register(host.base, guest.size());
        static_cast<void>(core->ConsumeDirty());
    }

    ~FaultFixture() {
        core->Unregister(host.base, guest.size());
        core->SetHost(nullptr);
    }

    void note(std::uint64_t serial, int pattern, std::size_t offset = 0, std::size_t size = PageBytes) {
        static_cast<void>(core->NoteGpuWrite(host.base + offset, size, serial));
        std::memset(host.mirror.data() + offset, pattern, size);
    }

    bool held(std::uint64_t serial, std::size_t offset = 0) const {
        return core->Pages().StateOf(host.base + offset) == PageState::GpuOwned &&
               core->Written().Pending(host.base + offset, PageBytes) == serial;
    }

    bool fresh(bool write, std::size_t offset = 0) const {
        return core->Pages().StateOf(host.base + offset) == (write ? PageState::CpuDirty : PageState::CpuClean) &&
               !core->Written().Any(host.base + offset, PageBytes) &&
               std::memcmp(host.shadow.data() + offset, host.mirror.data() + offset, PageBytes) == 0;
    }
};

void testShaderReadAfterDeclinedFault() {
    using AgcDriver::ShaderMemory;
    using AgcDriver::ShaderMemoryReadTest;
    constexpr std::size_t words = PageBytes / sizeof(std::uint32_t);
    alignas(PageBytes) static std::array<std::uint32_t, words> page;
    const auto base = reinterpret_cast<std::uintptr_t>(page.data());
    auto& core = MemoryCore::Get();
    FakeHost host;
    host.base = base;
    host.alias = reinterpret_cast<std::byte*>(page.data());
    core.Protection().Track([](std::uintptr_t, std::size_t, std::uint32_t, bool* held) {
        *held = false;
        return true;
    });
    core.SetHost(&host);
    AgcDriver::GuestMemory::SetMirrorFlushHook([](std::uint64_t address, std::size_t size) {
        MemoryCore::Get().FlushGpuWrites(address, size);
    });
    AgcDriver::GuestMemory::SetMirrorReadHook([](std::uint64_t address, std::size_t size, bool resolve) {
        auto& owner = MemoryCore::Get();
        return resolve ? owner.PrepareHostRead(address, size) : owner.Pages().NoGpuOwnedIn(address, size);
    });
    for (unsigned mode = 0; mode < 3; ++mode) {
        const auto serial = mode + 41u;
        const auto address = mode == 2 ? base : base + 128;
        page.fill(0x11111111u);
        core.Register(base, PageBytes);
        static_cast<void>(core.ConsumeDirty());
        ShaderMemory memory({});
        std::array<std::uint32_t, words> result{};
        auto output = std::span(result).first(mode == 2 ? words : 1);
        if (mode == 1) {
            Expect(ShaderMemoryReadTest::Fetch(memory, base, output) && result.front() == page.front(), "prime a different shader block");
        }
        const auto mark = core.NoteGpuWrite(base, PageBytes, serial);
        std::fill_n(host.mirror.begin(), PageBytes, std::byte{0x22});
        host.completed.store(serial);
        host.failRead = true;
        const auto prior = host.reads.load();
        Expect(mark.owned.size() == 1 && !core.HandleFault(address, false) && host.reads.load() > prior, "decline a real owned fault on failed mirror read");
        result.fill(0x33333333u);
        const bool read = ShaderMemoryReadTest::Fetch(memory, address, output);
        Expect(core.Pages().StateOf(base) == PageState::GpuOwned && core.Written().Pending(base, PageBytes) == serial, "failed shader read kept its GPU writer");
        Expect(!read && std::ranges::all_of(output, [](auto value) { return value == 0x33333333u; }), "shader capture copied a declined GPU page");
        Expect(!ShaderMemoryReadTest::Valid(memory, address) && !ShaderMemoryReadTest::Valid(memory, address + (output.size() - 1u) * sizeof(std::uint32_t)), "failed shader read marked its block valid");
        host.failRead = false;
        core.FlushGpuWrites(base, PageBytes);
        Expect(core.Pages().StateOf(base) != PageState::GpuOwned && !core.Written().Any(base, PageBytes) &&
               std::ranges::all_of(page, [](auto value) { return value == 0x22222222u; }), "retry landed the GPU page");
        const bool retried = ShaderMemoryReadTest::Fetch(memory, address, output);
        std::printf("shader read mode=%u accepted=%d retry=%d first=%08x last=%08x\n", mode, read, retried, output.front(), output.back());
        Expect(retried && std::ranges::all_of(output, [](auto value) { return value == 0x22222222u; }), "shader retry reused a declined block");
        core.Unregister(base, PageBytes);
    }
    constexpr std::size_t blockWords = 16;
    // A writer claimed after block 0 was captured: block 1 was never read and must not come from the stale page,
    // while block 0 stays captured and the retry reads only block 1 from the landed page.
    {
        page.fill(0x11111111u);
        core.Register(base, PageBytes);
        static_cast<void>(core.ConsumeDirty());
        ShaderMemory memory({});
        std::array<std::uint32_t, 2 * blockWords> pair{};
        Expect(ShaderMemoryReadTest::Fetch(memory, base, std::span(pair).first(1)) && pair.front() == 0x11111111u, "capture block 0 before a writer claims the page");
        static_cast<void>(core.NoteGpuWrite(base, PageBytes, 61u));
        std::fill_n(host.mirror.begin(), PageBytes, std::byte{0x22});
        host.completed.store(61u);
        host.failRead = true;
        pair.fill(0x33333333u);
        const bool read = ShaderMemoryReadTest::Fetch(memory, base, pair);
        Expect(!read && std::ranges::all_of(pair, [](auto value) { return value == 0x33333333u; }), "bulk read took a stale block after a writer claimed the page");
        Expect(ShaderMemoryReadTest::Valid(memory, base) && !ShaderMemoryReadTest::Valid(memory, base + blockWords * sizeof(std::uint32_t)), "failed bulk read changed which blocks are captured");
        host.failRead = false;
        core.FlushGpuWrites(base, PageBytes);
        const bool retried = ShaderMemoryReadTest::Fetch(memory, base, pair);
        Expect(retried && std::ranges::all_of(std::span(pair).first(blockWords), [](auto value) { return value == 0x11111111u; }) &&
               std::ranges::all_of(std::span(pair).last(blockWords), [](auto value) { return value == 0x22222222u; }), "bulk retry lost the captured block or reused the stale one");
        core.Unregister(base, PageBytes);
    }
    // A page the GPU wrote and that can be served normally still reads, with the landed bytes.
    for (unsigned bulk = 0; bulk < 2; ++bulk) {
        page.fill(0x11111111u);
        core.Register(base, PageBytes);
        static_cast<void>(core.ConsumeDirty());
        ShaderMemory memory({});
        std::array<std::uint32_t, blockWords> block{};
        Expect(ShaderMemoryReadTest::Fetch(memory, base, std::span(block).first(1)), "capture block 0 of a page that will be served");
        static_cast<void>(core.NoteGpuWrite(base, PageBytes, 71u + bulk));
        std::fill_n(host.mirror.begin(), PageBytes, std::byte{0x22});
        host.completed.store(71u + bulk);
        host.failRead = false;
        block.fill(0x33333333u);
        const bool served = ShaderMemoryReadTest::Fetch(memory, base + 128, std::span<std::uint32_t>(block).first(bulk != 0 ? blockWords : 1u));
        Expect(served && block.front() == 0x22222222u && (bulk == 0 || block.back() == 0x22222222u), "a servable GPU page no longer reads");
        Expect(core.Pages().StateOf(base) != PageState::GpuOwned, "a servable GPU page was left owned");
        core.Unregister(base, PageBytes);
    }
    // A page that is not tracked at all reads as before.
    {
        alignas(PageBytes) static std::array<std::uint32_t, words> loose;
        loose.fill(0x44444444u);
        ShaderMemory memory({});
        std::array<std::uint32_t, blockWords> block{};
        Expect(ShaderMemoryReadTest::Fetch(memory, reinterpret_cast<std::uintptr_t>(loose.data()), std::span(block).first(1)) && block.front() == 0x44444444u, "an untracked word no longer reads");
        Expect(ShaderMemoryReadTest::Fetch(memory, reinterpret_cast<std::uintptr_t>(loose.data()) + 256, block) && block.back() == 0x44444444u, "an untracked block no longer reads");
    }
#ifdef __linux__
    // The same refusal on a page that really is unreadable: the capture must not touch it. Last, because
    // code that does touch it ends the process.
    {
        host.alias = nullptr;
        page.fill(0x11111111u);
        core.Register(base, PageBytes);
        static_cast<void>(core.ConsumeDirty());
        ShaderMemory memory({});
        std::array<std::uint32_t, 1> word{};
        Expect(ShaderMemoryReadTest::Fetch(memory, base, word) && word.front() == 0x11111111u, "capture block 0 before the page is protected");
        static_cast<void>(core.NoteGpuWrite(base, PageBytes, 81u));
        std::fill_n(host.mirror.begin(), PageBytes, std::byte{0x22});
        host.completed.store(81u);
        host.failRead = true;
        word.fill(0x33333333u);
        bool read = true;
        const bool locked = mprotect(page.data(), PageBytes, PROT_NONE) == 0;
        Expect(locked, "protect the GPU-owned page");
        if (locked) read = ShaderMemoryReadTest::Fetch(memory, base + 128, word);
        static_cast<void>(mprotect(page.data(), PageBytes, PROT_READ | PROT_WRITE));
        Expect(!read && word.front() == 0x33333333u && !ShaderMemoryReadTest::Valid(memory, base + 128), "a read of an unreadable GPU page was not refused");
        host.failRead = false;
        core.Unregister(base, PageBytes);
    }
#endif
    AgcDriver::GuestMemory::SetMirrorReadHook(nullptr);
    AgcDriver::GuestMemory::SetMirrorFlushHook(nullptr);
    core.SetHost(nullptr);
    core.Protection().Track(nullptr);
}

void testRecordHandoff() {
    using namespace std::chrono_literals;
    auto& recorder = Loop::RecordMutex();
    FaultFixture f;
    f.host.requireRecorder = true;
    std::atomic<bool> copied{false};
    f.host.onReadMirror = [&] { copied.store(recorder.HeldByThisThread()); };
    unsigned overtaken = 0;
    for (unsigned turn = 1; turn <= 12; ++turn) {
        f.note(turn, 0x40 + turn);
        f.host.completed.store(turn);
        copied.store(false);
        std::unique_lock burst(recorder);
        bool handled = false;
        std::thread fault([&] { handled = f.core->HandleFault(f.host.base, false); });
        const auto deadline = std::chrono::steady_clock::now() + 2s;
        while (!recorder.Waiters() && std::chrono::steady_clock::now() < deadline) std::this_thread::yield();
        Expect(recorder.Waiters() != 0, "the reader must request a recording break");
        {
            std::unique_lock nested(recorder, std::defer_lock);
            Expect(nested.try_lock_for(0ms) && recorder.DepthOnThisThread() == 2, "a pending mirror must allow recursive recording");
        }
        burst.unlock();
        if (turn % 2 == 0) burst.lock();
        else static_cast<void>(burst.try_lock());
        if (burst.owns_lock()) {
            if (!copied.load()) ++overtaken;
            burst.unlock();
        }
        fault.join();
        Expect(handled && copied.load() && f.fresh(false) && recorder.Waiters() == 0, "the completed writer must reach the CPU intact");
    }
    std::printf("record handoff: %u of 12 reader requests overtaken\n", overtaken);
    Expect(overtaken == 0, "a new burst overtook an already waiting mirror read");

    f.note(13, 0x6e);
    f.host.completed.store(13);
    copied.store(false);
    const auto before = f.host.shadow;
    std::unique_lock held(recorder);
    bool handled = true;
    std::thread blocked([&] { handled = f.core->HandleFault(f.host.base, false); });
    blocked.join();
    Expect(!handled && !copied.load() && f.held(13) && f.host.shadow == before && recorder.Waiters() == 0,
           "a continuous hold must decline without changing bytes or leaking a waiter");
    held.unlock();
    Expect(f.core->HandleFault(f.host.base, false) && f.fresh(false), "a later fault must recover after timeout");
}

void testFailedFaultsStayOwned() {
    for (bool parked : {false, true}) {
        for (bool write : {false, true}) {
            FaultFixture f;
            f.note(5, 0x6d);
            if (!parked) f.host.completed.store(5);
            f.host.failRead = true;
            const auto before = f.core->Counts();
            const auto handled = f.core->HandleFault(f.host.base + 8, write);
            const auto after = f.core->Counts();
            Expect(after.faultsParked == before.faultsParked + (parked ? 1u : 0u), "expected the selected direct or parked resolver");
            Expect(!handled && f.held(5), "a failed mirror copy must decline and retain the protected writer");
            Expect(after.faultsResolved == before.faultsResolved && after.faultsOpenedStale == before.faultsOpenedStale,
                   "failed copies do not count as resolved or open old bytes");
            Expect(f.host.reads > 0 && f.host.reads <= MemoryCore::ResolveAttempts && f.host.shadow[8] == std::byte{},
                   "bounded failure leaves the CPU view untouched");
            f.host.failRead = false;
            Expect(f.core->HandleFault(f.host.base + 8, write) && f.fresh(write), "a later read recovers every byte after failed copy");
        }
    }
    {
        FaultFixture f;
        f.note(7, 0x74);
        f.host.failWait = true;
        Expect(!f.core->HandleFault(f.host.base, false) && f.held(7) && f.host.reads == 0, "a failed batch wait leaves the writer protected");
        f.host.failWait = false;
        Expect(f.core->HandleFault(f.host.base, false) && f.fresh(false), "the pending batch can be waited again");
    }
    {
        FaultFixture f;
        f.note(8, 0x81);
        f.host.completed.store(8);
        f.host.hidden.store(true);
        Expect(!f.core->HandleFault(f.host.base, true) && f.held(8), "a missing alias cannot discard a completed write");
        f.host.hidden.store(false);
        Expect(f.core->HandleFault(f.host.base, true) && f.fresh(true), "the recovered alias receives the completed bytes");
    }
}

void testFaultMappingChanges() {
    for (bool write : {false, true}) {
        FaultFixture f;
        f.note(15, 0x51, 0, 2 * PageBytes);
        f.host.completed.store(15);
        f.host.onReadMirror = [&] {
            GuestAllocations::GuestAllocationsInvalidate_nid_postfix(f.host.base + PageBytes, 1);
        };
        Expect(f.core->HandleFault(f.host.base, write) && f.fresh(write) && f.held(15, PageBytes) &&
               f.host.shadow[PageBytes] == std::byte{},
               write ? "a write fault survives repeated remaps of a neighboring page" :
                       "a read fault survives repeated remaps of a neighboring page");
    }
    {
        FaultFixture f;
        f.note(16, 0x61);
        f.host.completed.store(16);
        f.host.onReadMirror = [&] {
            GuestAllocations::GuestAllocationsInvalidate_nid_postfix(f.host.base + PageBytes, PageBytes);
            if (f.host.reads != 2) return;
            GuestAllocations::GuestAllocationsInvalidate_nid_postfix(f.host.base + PageBytes - 1, 2);
            std::memset(f.host.mirror.data(), 0x62, PageBytes);
        };
        Expect(f.core->HandleFault(f.host.base, false) && f.fresh(false) && f.host.reads == 3,
               "a same-address remap during retry rejects stale bytes despite a stable alias");
    }
    for (bool unbind : {false, true}) {
        FaultFixture f;
        f.note(17, 0x71);
        f.host.completed.store(17);
        f.host.onReadMirror = [&] {
            GuestAllocations::GuestAllocationsInvalidate_nid_postfix(f.host.base + PageBytes, 1);
            if (unbind) ++f.host.removals;
            else GuestAllocations::GuestAllocationsInvalidate_nid_postfix(f.host.base - 1, 2);
        };
        Expect(!f.core->HandleFault(f.host.base, true) && f.held(17) && f.host.shadow[0] == std::byte{},
               "overlapping remaps or residency changes keep the writer and leave the alias untouched");
    }
}

void testFreshFaultCopies() {
    {
        FaultFixture f;
        f.note(10, 0x11, 0, 2 * PageBytes);
        f.host.completed.store(10);
        f.host.failWide = true;
        Expect(f.core->HandleFault(f.host.base, false) && f.fresh(false) && f.held(10, PageBytes) && f.host.reads == 2,
               "an incomplete read-around retries just the demanded page");
    }
    for (bool sameSerial : {false, true}) {
        FaultFixture f;
        f.note(11, 0x11, 0, 2 * PageBytes);
        f.host.completed.store(11);
        const auto serial = sameSerial ? 11u : 12u;
        f.host.onReadMirror = [&] {
            if (f.host.reads != 1) return;
            f.note(serial, 0x22, PageBytes - 32, 64);
            f.host.completed.store(serial);
        };
        Expect(f.core->HandleFault(f.host.base, false) && f.fresh(false) && f.host.reads == 2,
               "a replacement across the page boundary invalidates the fault copy even at equal serial");
        Expect(f.held(serial, PageBytes), "the neighboring writer survives the obsolete wide copy");
        Expect(f.core->HandleFault(f.host.base + PageBytes, false) && f.fresh(false, PageBytes), "the neighbor receives its own replacement");
    }
    {
        FaultFixture f;
        f.note(12, 0x20);
        f.host.completed.store(12);
        std::vector<std::byte> previous(f.host.shadow.size());
        f.host.onReadMirror = [&] {
            if (f.host.reads != 1) return;
            previous.swap(f.host.shadow);
            std::memset(f.host.mirror.data(), 0x21, PageBytes);
        };
        Expect(f.core->HandleFault(f.host.base, false) && f.fresh(false) && f.host.reads == 2 &&
               std::ranges::all_of(previous, [](std::byte b) { return b == std::byte{}; }),
               "a changed alias rejects the old copy without writing the retired view");
    }
    {
        FaultFixture f;
        f.note(13, 0x31);
        f.host.completed.store(13);
        f.host.onReadMirror = [&] { f.note(13, 0x31 + f.host.reads); };
        Expect(!f.core->HandleFault(f.host.base, false) && f.held(13) && f.host.reads == MemoryCore::ResolveAttempts,
               "continuous completed replacements cannot expose the final obsolete copy");
        f.host.onReadMirror = {};
        Expect(f.core->HandleFault(f.host.base, false) && f.fresh(false), "the latest stable writer lands after contention");
    }
    for (int replacement : {0, 1, 2, 3, 4}) {
        FaultFixture f;
        std::vector<std::byte> staging(MemoryCore::WriteBackSlots * PageBytes, std::byte{0x41});
        std::vector<std::byte> previous(f.host.shadow.size());
        const auto swapView = [&] {
            previous.swap(f.host.shadow);
            std::memset(f.host.mirror.data(), 0x43, PageBytes);
        };
        unsigned invalidations = 0;
        f.core->SetWriteBackStaging(staging.data(), [&] {
            if (++invalidations != 1) return;
            if (replacement == 3) swapView();
            if (replacement == 2) {
                static_cast<void>(f.core->NoteWrittenBytes(f.host.base, PageBytes, 15));
                std::memset(f.host.mirror.data(), 0x42, PageBytes);
            }
        });
        f.note(14, 0x40);
        f.host.completed.store(14);
        Expect(f.core->HandleFault(f.host.base, false) && f.fresh(false), "prime staged writeback");
        f.note(15, 0x41);
        Expect(f.core->TakeWriteBacks(15).size() == 1, "a staging slot captured the first writer");
        if (replacement == 1) f.note(15, 0x42);
        if (replacement == 4) swapView();
        f.host.completed.store(15);
        Expect(f.core->HandleFault(f.host.base, false) && f.fresh(false), "a staged copy cannot hide an equal-serial replacement");
        if (replacement >= 3) {
            Expect(invalidations <= 1 && f.host.reads >= 2 && f.host.shadow[0] == std::byte{0x43} &&
                   std::all_of(previous.begin(), previous.begin() + PageBytes, [](std::byte b) { return b == std::byte{0x40}; }),
                   "a changed staging alias receives fresh bytes without touching the retired view");
        } else {
            Expect(f.host.reads == (replacement == 0 ? 1u : 2u), "only a current staging slot saves a mirror read");
        }
        f.core->SetWriteBackStaging(nullptr, {});
    }
}

#ifdef _WIN32
LONG WINAPI routeToGuestArena(EXCEPTION_POINTERS* info) {
    if (!GuestArena::GuestArenaHandleGpuFault_nid_no_patch(info)) return EXCEPTION_CONTINUE_SEARCH;
    return EXCEPTION_CONTINUE_EXECUTION;
}

void testOwnedPagesLandOnFault() {
    const auto base = reserve();
    Expect(base != 0, "host pages are reserved");
    if (base == 0) return;
    auto& core = MemoryCore::Get();
    FakeHost fake;
    fake.base = base;
    core.Register(base, Pages * PageBytes);
    static_cast<void>(core.ConsumeDirty());
    _putenv_s("APS5_PROTECT_TRACKING", "1");
    Expect(core.Install(), "forcing write faults installs the handler");
    core.SetHost(&fake);
    void* handler = AddVectoredExceptionHandler(1, routeToGuestArena);

    const auto mark = core.NoteGpuWrite(base + 2 * PageBytes, 3 * PageBytes, 5);
    Expect(mark.owned.size() == 1 && mark.owned[0].size == 3 * PageBytes && mark.open.empty() && mark.upload.empty(), "a write over whole clean pages owns them");
    Expect(protectionAt(base + 2 * PageBytes) == PAGE_NOACCESS && protectionAt(base + 5 * PageBytes) == PAGE_READONLY, "GPU-owned pages are closed, their neighbours are not");
    std::memset(fake.mirror.data() + 2 * PageBytes, 0x5c, 3 * PageBytes);
    std::uint8_t seen = 0;
    std::thread reader([&] { seen = *reinterpret_cast<volatile std::uint8_t*>(base + 2 * PageBytes + 0x40); });
    reader.join();
    Expect(fake.waits.load() == 1 && fake.completed.load() == 5, "the fault waits for the batch that wrote the page");
    Expect(fake.shadow[2 * PageBytes + 0x40] == std::byte{0x5c} && fake.shadow[4 * PageBytes + 0x40] == std::byte{0x5c}, "the faulting page and the owned pages after it are landed through the view");
    Expect(core.Pages().StateOf(base + 2 * PageBytes) == PageState::CpuClean && protectionAt(base + 2 * PageBytes) == PAGE_READONLY, "a read fault leaves the page clean and readable");
    Expect(!core.Written().Any(base + 2 * PageBytes, 3 * PageBytes), "landed bytes leave the written set");
    Expect(core.Counts().faultsParked == 1 && core.Counts().faultsResolved == 1 && core.Counts().readAheadPages == 2, "one parked fault resolved three pages");
    static_cast<void>(seen);

    static_cast<void>(core.NoteGpuWrite(base + 8 * PageBytes, PageBytes, 6));
    std::memset(fake.mirror.data() + 8 * PageBytes, 0x33, PageBytes);
    std::thread writer([&] { *reinterpret_cast<volatile std::uint8_t*>(base + 8 * PageBytes + 4) = 0x77; });
    writer.join();
    Expect(core.Pages().StateOf(base + 8 * PageBytes) == PageState::CpuDirty && protectionAt(base + 8 * PageBytes) == PAGE_READWRITE, "a write fault lands the page and leaves it dirty");
    Expect(*reinterpret_cast<std::uint8_t*>(base + 8 * PageBytes + 4) == 0x77, "the faulting write completes");

    static_cast<void>(core.NoteGpuWrite(base + 10 * PageBytes, PageBytes, 9));
    std::memset(fake.shadow.data() + 10 * PageBytes, 0x11, PageBytes);
    std::memset(fake.mirror.data() + 10 * PageBytes, 0x11, PageBytes);
    fake.mirror[10 * PageBytes + 8] = std::byte{0x99};
    fake.bypass.store(true);
    const auto before = *reinterpret_cast<volatile std::uint8_t*>(base + 10 * PageBytes);
    static_cast<void>(before);
    Expect(core.Counts().faultsBypassed == 1 && protectionAt(base + 10 * PageBytes) == PAGE_READWRITE && core.Written().Any(base + 10 * PageBytes, PageBytes), "a thread that must not park gets the page opened with its GPU bytes still pending");
    fake.bypass.store(false);
    fake.shadow[10 * PageBytes + 16] = std::byte{0x42};
    fake.completed.store(9);
    core.FlushGpuWrites(base + 10 * PageBytes, PageBytes);
    Expect(fake.shadow[10 * PageBytes + 8] == std::byte{0x99} && fake.shadow[10 * PageBytes + 16] == std::byte{0x42}, "only the bytes the GPU changed are landed over a page that was opened early");
    Expect(!core.Written().Any(base + 10 * PageBytes, PageBytes) && fake.uploads.load() >= 1, "the opened page's pieces are taken and the page is uploaded again");

    static_cast<void>(core.NoteGpuWrite(base + 11 * PageBytes, PageBytes, 10));
    std::memset(fake.shadow.data() + 11 * PageBytes, 0x21, PageBytes);
    std::memset(fake.mirror.data() + 11 * PageBytes, 0x65, PageBytes);
    fake.bypass.store(true);
    const auto early = *reinterpret_cast<volatile std::uint8_t*>(base + 11 * PageBytes);
    static_cast<void>(early);
    fake.bypass.store(false);
    fake.completed.store(10);
    core.FlushGpuWrites(base + 11 * PageBytes + 0x200, 8);
    Expect(fake.shadow[11 * PageBytes + 0x200] == std::byte{0x65} && fake.shadow[11 * PageBytes + 0x207] == std::byte{0x65} && fake.shadow[11 * PageBytes + 0x208] == std::byte{0x21}, "a small read lands only the bytes it asked for");
    Expect(!core.Written().Any(base + 11 * PageBytes + 0x200, 8) && core.Written().Any(base + 11 * PageBytes + 0x208, 8), "a small read takes only its own bytes from the written set");
    Expect(core.Counts().smallReads == 1 && core.Counts().smallReadBytes == 8, "the small read is counted");
    core.FlushGpuWrites(base + 11 * PageBytes, PageBytes);
    Expect(fake.shadow[11 * PageBytes + 0x208] == std::byte{0x65} && !core.Written().Any(base + 11 * PageBytes, PageBytes), "a page-sized read lands the rest of the page");

    const std::vector<std::byte> pre(0x40, std::byte{0x01});
    std::vector<std::byte> post(0x40, std::byte{0x01});
    post[4] = std::byte{0xaa};
    post[5] = std::byte{0xab};
    core.Written().Note(base + 12 * PageBytes + 0x100, 0x40, 11);
    std::memset(fake.shadow.data() + 12 * PageBytes + 0x100, 0x02, 0x40);
    core.LandDiff(base + 12 * PageBytes + 0x100, pre, post, 11);
    Expect(fake.shadow[12 * PageBytes + 0x104] == std::byte{0xaa} && fake.shadow[12 * PageBytes + 0x105] == std::byte{0xab} && fake.shadow[12 * PageBytes + 0x106] == std::byte{0x02}, "a diff lands only the bytes the GPU changed");
    Expect(!core.Written().Any(base + 12 * PageBytes, PageBytes) && core.Counts().diffLandedBytes >= 2, "a landed diff leaves the written set");

    const std::vector<DirtyRange> dirty{{base + 13 * PageBytes, PageBytes}};
    core.Written().Note(base + 13 * PageBytes + 0x80, 0x80, 12);
    const auto kept = core.WithoutGpuWritten(dirty);
    Expect(kept.size() == 2 && kept[0].size == 0x80 && kept[1].address == base + 13 * PageBytes + 0x100, "an upload skips the bytes the GPU wrote and has not landed");

    const auto chainedAt = 12 * PageBytes + 0x400;
    const std::vector<std::byte> snapshot(8, std::byte{0x10});
    std::vector<std::byte> firstResult(8, std::byte{0x10});
    firstResult[2] = std::byte{0x20};
    const std::vector<std::byte> secondResult(8, std::byte{0x10});
    std::memset(fake.shadow.data() + chainedAt, 0x10, 8);
    const auto chainedBefore = core.Counts();
    core.LandDiff(base + chainedAt, snapshot, firstResult, 20);
    Expect(fake.shadow[chainedAt + 2] == std::byte{0x20}, "the first of two landings lands the byte it changed");
    core.LandDiff(base + chainedAt, snapshot, secondResult, 21);
    Expect(fake.shadow[chainedAt + 2] == std::byte{0x10} && core.Counts().diffChainedBytes == chainedBefore.diffChainedBytes + 1, "a landing whose snapshot was taken before an older landing brings that byte up to the mirror");
    fake.shadow[chainedAt + 5] = std::byte{0x77};
    core.LandDiff(base + chainedAt, snapshot, secondResult, 22);
    Expect(fake.shadow[chainedAt + 5] == std::byte{0x77} && core.Counts().diffForeignBytes == chainedBefore.diffForeignBytes + 1, "a byte the CPU wrote since the last landing is left alone");

    fake.split.store(base + 15 * PageBytes);
    const auto pieceWrites = core.Counts().pieceWrites;
    const auto spanning = core.NoteGpuWrite(base + 14 * PageBytes, 2 * PageBytes, 13);
    Expect(spanning.owned.size() == 2 && spanning.open.empty() && core.Counts().pieceWrites == pieceWrites + 1, "a write over two views is taken piece by piece");
    Expect(protectionAt(base + 14 * PageBytes) == PAGE_NOACCESS && protectionAt(base + 15 * PageBytes) == PAGE_NOACCESS, "the pages of both views become GPU-owned");
    const std::vector<std::byte> across(0x40, std::byte{0x01});
    std::vector<std::byte> acrossAfter(0x40, std::byte{0x01});
    acrossAfter[0x10] = std::byte{0xaa};
    acrossAfter[0x30] = std::byte{0xbb};
    std::memset(fake.shadow.data() + 15 * PageBytes - 0x20, 0x02, 0x40);
    core.LandDiff(base + 15 * PageBytes - 0x20, across, acrossAfter, 13);
    Expect(fake.shadow[15 * PageBytes - 0x10] == std::byte{0xaa} && fake.shadow[15 * PageBytes + 0x10] == std::byte{0xbb} && fake.shadow[15 * PageBytes] == std::byte{0x02}, "a diff over two views lands through both");

    fake.hidden.store(true);
    const auto unviewedBefore = core.Counts();
    const auto unviewed = core.NoteGpuWrite(base + 14 * PageBytes, PageBytes, 14);
    fake.hidden.store(false);
    Expect(unviewed.owned.empty() && unviewed.open.empty() && core.Written().Any(base + 14 * PageBytes, PageBytes), "a write that finds no view keeps its note on a page the GPU already owns");
    Expect(core.Counts().ownedUnviewedBytes == unviewedBefore.ownedUnviewedBytes + PageBytes && core.Counts().gpuOnlyBytes == unviewedBefore.gpuOnlyBytes, "such a write is not counted as lost");
    fake.split.store(0);

    static_cast<void>(core.NoteGpuWrite(base + 2 * PageBytes, PageBytes, 15));
    fake.completed.store(15);
    std::vector<std::byte> aheadPiece(PageBytes, std::byte{0x9d});
    const auto due = core.TakeLandAheadPages();
    Expect(std::ranges::find(due, base + 2 * PageBytes) != due.end(), "hot GpuOwned page is scheduled for batched land-ahead");
    const std::array aheadPieces{MemoryCore::MirrorPiece{base + 2 * PageBytes, aheadPiece}};
    core.ApplyLandAhead(due, aheadPieces);
    Expect(fake.shadow[2 * PageBytes + 7] == std::byte{0x9d} && core.Pages().StateOf(base + 2 * PageBytes) == PageState::CpuClean && !core.Written().Any(base + 2 * PageBytes, PageBytes), "batched ApplyLandAhead lands the hot page from the mirror piece");

    const auto staleBefore = core.Counts().faultsOpenedStale;
    static_cast<void>(core.NoteGpuWrite(base + 6 * PageBytes, PageBytes, 16));
    std::memset(fake.shadow.data() + 6 * PageBytes, 0x00, PageBytes);
    std::memset(fake.mirror.data() + 6 * PageBytes, 0xa5, PageBytes);
    fake.completed.store(16);
    fake.viewBusy.store(true);
    std::thread busyReader([&] {
        const auto v = *reinterpret_cast<volatile std::uint8_t*>(base + 6 * PageBytes + 0x10);
        static_cast<void>(v);
    });
    busyReader.join();
    Expect(fake.shadow[6 * PageBytes + 0x10] == std::byte{0xa5} && core.Pages().StateOf(base + 6 * PageBytes) == PageState::CpuClean && !core.Written().Any(base + 6 * PageBytes, PageBytes) && core.Counts().faultsOpenedStale == staleBefore, "resolvePage lands via PatientView when View() is contended");

    static_cast<void>(core.NoteGpuWrite(base + 7 * PageBytes, PageBytes, 17));
    std::memset(fake.shadow.data() + 7 * PageBytes, 0x00, PageBytes);
    std::memset(fake.mirror.data() + 7 * PageBytes, 0x5a, PageBytes);
    fake.completed.store(17);
    core.FlushGpuWrites(base + 7 * PageBytes, PageBytes);
    fake.viewBusy.store(false);
    Expect(fake.shadow[7 * PageBytes + 0x20] == std::byte{0x5a} && core.Pages().StateOf(base + 7 * PageBytes) == PageState::CpuClean && !core.Written().Any(base + 7 * PageBytes, PageBytes), "FlushGpuWrites lands via PatientView when View() is contended");

    static_cast<void>(core.NoteGpuWrite(base + 9 * PageBytes, PageBytes, 20));
    std::memset(fake.shadow.data() + 9 * PageBytes, 0x00, PageBytes);
    std::memset(fake.mirror.data() + 9 * PageBytes, 0xc3, PageBytes);
    fake.completed.store(20);
    std::uint64_t nextSerial = 20;
    fake.onReadMirror = [&] {
        static_cast<void>(core.NoteGpuWrite(base + 9 * PageBytes, PageBytes, ++nextSerial));
    };
    const auto raced = base + 9 * PageBytes;
    Expect(!core.HandleFault(raced + 0x10, false), "continuous replacements must decline the fault");
    fake.onReadMirror = {};
    Expect(core.Pages().StateOf(raced) == PageState::GpuOwned && protectionAt(raced) == PAGE_NOACCESS &&
           core.Written().Pending(raced, PageBytes) == nextSerial, "an exhausted fault retains the latest pending writer and protection");
    std::thread contendedReader([&] {
        const auto v = *reinterpret_cast<volatile std::uint8_t*>(raced + 0x10);
        static_cast<void>(v);
    });
    contendedReader.join();
    Expect(fake.shadow[9 * PageBytes + 0x10] == std::byte{0xc3} && !core.Written().Any(raced, PageBytes),
           "the actual read fault lands the stable writer");

    RemoveVectoredExceptionHandler(handler);
    core.SetHost(nullptr);
    core.Uninstall();
    core.Unregister(base, Pages * PageBytes);
    VirtualFree(reinterpret_cast<void*>(base), 0, MEM_RELEASE);
}

std::atomic<int> resolverCalls{0};
std::atomic<int> resolverBusyCalls{0};
std::atomic<std::uint8_t*> resolverView{nullptr};

std::uint8_t* busyResolver(std::uintptr_t, std::size_t) {
    return resolverCalls.fetch_add(1) < resolverBusyCalls.load() ? nullptr : resolverView.load();
}

void testAViewLookupWaitsOutABusyResolver() {
    const HANDLE section = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0, static_cast<DWORD>(PageBytes), nullptr);
    auto* guest = section != nullptr ? static_cast<std::uint8_t*>(MapViewOfFile(section, FILE_MAP_ALL_ACCESS, 0, 0, PageBytes)) : nullptr;
    auto* alias = section != nullptr ? static_cast<std::uint8_t*>(MapViewOfFile(section, FILE_MAP_ALL_ACCESS, 0, 0, PageBytes)) : nullptr;
    Expect(guest != nullptr && alias != nullptr, "a section is mapped twice");
    if (guest == nullptr || alias == nullptr) return;
    GuestArena::GuestArenaSetViewResolver_nid_no_patch(&busyResolver);
    resolverView.store(alias);
    resolverBusyCalls.store(5);
    resolverCalls.store(0);
    const auto before = Mirror::ViewWaits();
    Expect(Mirror::PatientView(reinterpret_cast<std::uint64_t>(guest), 64) == reinterpret_cast<std::byte*>(alias), "a lookup that finds the resolver busy is repeated until the view is there");
    const auto waited = Mirror::ViewWaits();
    Expect(resolverCalls.load() == 7 && waited.waited == before.waited + 1 && waited.found == before.found + 1, "the repeated lookup is counted as one wait that found its view");
    resolverBusyCalls.store(0);
    resolverCalls.store(0);
    Expect(Mirror::PatientView(reinterpret_cast<std::uint64_t>(guest), 64) == reinterpret_cast<std::byte*>(alias) && resolverCalls.load() == 1 && Mirror::ViewWaits().waited == waited.waited, "a lookup that answers at once does not wait");
    const auto unmapped = reserve();
    resolverView.store(nullptr);
    resolverCalls.store(0);
    Expect(Mirror::PatientView(unmapped, 64) == nullptr && resolverCalls.load() == 1 && Mirror::ViewWaits().waited == waited.waited, "memory that is not a mapped section is not waited for");
    Expect(Mirror::PatientView(reinterpret_cast<std::uint64_t>(guest), 64) == nullptr && Mirror::ViewWaits().waited == waited.waited + 1 && Mirror::ViewWaits().found == waited.found, "a mapped section that never gets a view is waited for once");
    resolverCalls.store(0);
    Expect(Mirror::PatientView(reinterpret_cast<std::uint64_t>(guest), 64) == nullptr && resolverCalls.load() == 1 && Mirror::ViewWaits().waited == waited.waited + 1, "and is remembered, so the next lookup there returns at once");
    GuestArena::GuestArenaSetViewResolver_nid_no_patch(nullptr);
    VirtualFree(reinterpret_cast<void*>(unmapped), 0, MEM_RELEASE);
    UnmapViewOfFile(alias);
    UnmapViewOfFile(guest);
    CloseHandle(section);
}

std::atomic<std::uint64_t> piecesBase{0};
std::atomic<std::uint8_t*> piecesAlias{nullptr};

std::uint8_t* twoMappingResolver(std::uintptr_t address, std::size_t bytes) {
    const auto base = piecesBase.load();
    if (address < base) return nullptr;
    const auto offset = address - base;
    for (const std::uint64_t first : {std::uint64_t{0}, 2 * PageBytes}) {
        if (offset >= first && offset + bytes <= first + 2 * PageBytes) return piecesAlias.load() + offset;
    }
    return nullptr;
}

void testAWriteOverTwoMappingsIsSplitAtTheirBoundary() {
    const HANDLE section = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0, static_cast<DWORD>(8 * PageBytes), nullptr);
    auto* guest = section != nullptr ? static_cast<std::uint8_t*>(MapViewOfFile(section, FILE_MAP_ALL_ACCESS, 0, 0, 8 * PageBytes)) : nullptr;
    auto* alias = section != nullptr ? static_cast<std::uint8_t*>(MapViewOfFile(section, FILE_MAP_ALL_ACCESS, 0, 0, 8 * PageBytes)) : nullptr;
    Expect(guest != nullptr && alias != nullptr, "a section of eight pages is mapped twice");
    if (guest == nullptr || alias == nullptr) return;
    const auto base = reinterpret_cast<std::uint64_t>(guest);
    piecesBase.store(base);
    piecesAlias.store(alias);
    GuestArena::GuestArenaSetViewResolver_nid_no_patch(&twoMappingResolver);
    Expect(Mirror::PatientView(base + 0x800, 3 * PageBytes) == nullptr, "a range over two mappings has no single view");
    const auto pieces = Mirror::ViewedPieces(base + 0x800, 3 * PageBytes);
    Expect(pieces.size() == 2 && pieces[0].address == base + 0x800 && pieces[0].size == 2 * PageBytes - 0x800 && pieces[1].address == base + 2 * PageBytes && pieces[1].size == PageBytes + 0x800, "the range is split where the first mapping ends");
    const auto inside = Mirror::ViewedPieces(base + 2 * PageBytes, 2 * PageBytes);
    Expect(inside.size() == 1 && inside[0].address == base + 2 * PageBytes && inside[0].size == 2 * PageBytes, "a range inside one mapping is one piece");
    const auto past = Mirror::ViewedPieces(base + 3 * PageBytes, 2 * PageBytes);
    Expect(past.size() == 1 && past[0].address == base + 3 * PageBytes && past[0].size == PageBytes, "pages that never get a view are left out");
    GuestArena::GuestArenaSetViewResolver_nid_no_patch(nullptr);
    UnmapViewOfFile(alias);
    UnmapViewOfFile(guest);
    CloseHandle(section);
}
#endif

void testConcurrentFlushCoalescesReadBacks() {
    FaultFixture fixture;
    std::ranges::fill(fixture.host.mirror, std::byte{0x5A});
    std::ranges::fill(fixture.host.shadow, std::byte{0x00});
    static_cast<void>(fixture.core->NoteGpuWrite(fixture.host.base, 2 * PageBytes, 1));
    fixture.host.completed.store(1);

    std::mutex gateMutex;
    std::condition_variable gateCv;
    bool enteredRead = false;
    bool releaseRead = false;
    fixture.host.onReadMirror = [&] {
        std::unique_lock lock(gateMutex);
        enteredRead = true;
        gateCv.notify_all();
        gateCv.wait_for(lock, std::chrono::seconds(2), [&] { return releaseRead; });
    };

    std::atomic<int> waitersStarted{0};
    std::thread first([&] { fixture.core->FlushGpuWrites(fixture.host.base, 2 * PageBytes); });
    {
        std::unique_lock lock(gateMutex);
        gateCv.wait_for(lock, std::chrono::seconds(2), [&] { return enteredRead; });
    }
    Expect(enteredRead, "first thread entered ReadMirror");

    std::vector<std::thread> waiters;
    for (int i = 0; i < 3; ++i) {
        waiters.emplace_back([&] {
            waitersStarted.fetch_add(1, std::memory_order_release);
            fixture.core->FlushGpuWrites(fixture.host.base, 2 * PageBytes);
        });
    }
    while (waitersStarted.load(std::memory_order_acquire) < 3) std::this_thread::yield();
    std::this_thread::sleep_for(std::chrono::milliseconds(15));
    {
        std::lock_guard lock(gateMutex);
        releaseRead = true;
    }
    gateCv.notify_all();

    first.join();
    for (auto& worker : waiters) worker.join();

    Expect(fixture.host.reads.load() == 1u, "four concurrent flushes share a single mirror readback");
    Expect(fixture.core->Pages().StateOf(fixture.host.base) == PageState::CpuClean && fixture.core->Pages().StateOf(fixture.host.base + PageBytes) == PageState::CpuClean, "all flushed pages become CpuClean");
    Expect(fixture.host.shadow[0] == std::byte{0x5A} && fixture.host.shadow[2 * PageBytes - 1] == std::byte{0x5A}, "landed mirror bytes are visible after coalesced flush");

    fixture.host.onReadMirror = nullptr;
    static_cast<void>(fixture.core->NoteGpuWrite(fixture.host.base, 2 * PageBytes, 2));
    fixture.core->FlushGpuWrites(fixture.host.base, 2 * PageBytes);
    Expect(fixture.host.reads.load() == 1u, "pending GPU-owned pages are skipped without mirror readback");
    Expect(fixture.core->Pages().StateOf(fixture.host.base) == PageState::GpuOwned, "pending page remains GpuOwned");
}

void testFlushLandsPageOpenedDuringCoalesceWait() {
    FaultFixture fixture;
    std::ranges::fill(fixture.host.mirror, std::byte{0x7C});
    std::ranges::fill(fixture.host.shadow, std::byte{0x11});
    static_cast<void>(fixture.core->NoteGpuWrite(fixture.host.base, PageBytes, 1));
    fixture.host.completed.store(1);

    std::mutex gateMutex;
    std::condition_variable gateCv;
    bool enteredRead = false;
    bool releaseRead = false;
    std::atomic<int> readCalls{0};
    fixture.host.onReadMirror = [&] {
        if (readCalls.fetch_add(1) != 0) return;
        std::unique_lock lock(gateMutex);
        enteredRead = true;
        gateCv.notify_all();
        gateCv.wait_for(lock, std::chrono::seconds(2), [&] { return releaseRead; });
    };

    std::thread first([&] { fixture.core->FlushGpuWrites(fixture.host.base, PageBytes); });
    {
        std::unique_lock lock(gateMutex);
        gateCv.wait_for(lock, std::chrono::seconds(2), [&] { return enteredRead; });
    }
    Expect(enteredRead, "first flush entered mirror readback");

    std::atomic<bool> waiterStarted{false};
    std::thread waiter([&] {
        waiterStarted.store(true, std::memory_order_release);
        fixture.core->FlushGpuWrites(fixture.host.base, PageBytes);
    });
    while (!waiterStarted.load(std::memory_order_acquire)) std::this_thread::yield();
    std::this_thread::sleep_for(std::chrono::milliseconds(15));

    {
        MemoryCore::OpensOwnedReads opens;
        Expect(fixture.core->HandleFault(fixture.host.base, false), "bypass fault opens GPU-owned page with pre-image during in-flight flush");
    }
    Expect(fixture.core->Pages().StateOf(fixture.host.base) == PageState::CpuDirty, "opened page left GpuOwned state with unlanded pieces");
    Expect(fixture.core->Written().Any(fixture.host.base, PageBytes), "unlanded GPU write still tracked after pre-image open");

    {
        std::lock_guard lock(gateMutex);
        releaseRead = true;
    }
    gateCv.notify_all();

    first.join();
    waiter.join();

    Expect(!fixture.core->Written().Any(fixture.host.base, PageBytes), "flush lands open pieces when page transitions out of GpuOwned mid-flush");
    Expect(fixture.host.shadow[0] == std::byte{0x7C} && fixture.host.shadow[PageBytes - 1] == std::byte{0x7C}, "mirror bytes landed onto opened page");
}

void testOverlappingLandDiffChainsWithoutSplice() {
    FaultFixture fixture;
    const auto base = fixture.host.base;
    std::ranges::fill(fixture.host.shadow, std::byte{0x00});
    const std::vector<std::byte> before1(0x400, std::byte{0x00});
    auto after1 = before1;
    after1[0xc0] = std::byte{0x00};
    after1[0xc1] = std::byte{0x9b};
    after1[0xc2] = std::byte{0xed};
    after1[0xc3] = std::byte{0xc4};
    fixture.core->LandDiff(base, before1, after1, 100);
    Expect(fixture.host.shadow[0xc1] == std::byte{0x9b} && fixture.host.shadow[0xc3] == std::byte{0xc4}, "first overlapping diff lands into view");

    const std::vector<std::byte> before2(PageBytes - 0xc0, std::byte{0x00});
    auto after2 = before2;
    after2[0] = std::byte{0x02};
    const auto countsBefore = fixture.core->Counts();
    fixture.core->LandDiff(base + 0xc0, before2, after2, 101);
    const auto countsAfter = fixture.core->Counts();
    Expect(fixture.host.shadow[0xc0] == std::byte{0x02} && fixture.host.shadow[0xc1] == std::byte{0x00} &&
           fixture.host.shadow[0xc2] == std::byte{0x00} && fixture.host.shadow[0xc3] == std::byte{0x00},
           "overlapping diff at different base address chains instead of splicing stale bytes");
    Expect(countsAfter.diffForeignBytes == countsBefore.diffForeignBytes && countsAfter.diffChainedBytes == countsBefore.diffChainedBytes + 3u,
           "overlapping diff counts chained bytes and zero foreign bytes");
    Expect(fixture.host.uploads.load() == 0u, "overlapping chained diff requests no upload");
}

void testLandDiffChainsAfterWholePageFlush() {
    FaultFixture fixture;
    const auto base = fixture.host.base;
    std::ranges::fill(fixture.host.shadow, std::byte{0x00});
    std::ranges::fill(fixture.host.mirror, std::byte{0x00});
    fixture.host.mirror[0xc1] = std::byte{0x9b};
    fixture.host.mirror[0xc2] = std::byte{0xed};
    fixture.host.mirror[0xc3] = std::byte{0xc4};
    static_cast<void>(fixture.core->NoteGpuWrite(base, PageBytes, 10));
    fixture.host.completed.store(10);
    fixture.core->FlushGpuWrites(base, PageBytes);
    Expect(fixture.host.shadow[0xc3] == std::byte{0xc4}, "whole-page flush lands first batch bytes");

    const std::vector<std::byte> before(PageBytes - 0xc0, std::byte{0x00});
    auto after = before;
    after[0] = std::byte{0x02};
    const auto countsBefore = fixture.core->Counts();
    fixture.core->LandDiff(base + 0xc0, before, after, 11);
    const auto countsAfter = fixture.core->Counts();
    Expect(fixture.host.shadow[0xc0] == std::byte{0x02} && fixture.host.shadow[0xc1] == std::byte{0x00} &&
           fixture.host.shadow[0xc2] == std::byte{0x00} && fixture.host.shadow[0xc3] == std::byte{0x00},
           "diff landing chains cleanly against a prior whole-page GPU landing");
    Expect(countsAfter.diffForeignBytes == countsBefore.diffForeignBytes && fixture.host.uploads.load() == 0u,
           "diff chaining after whole-page flush leaves zero foreign bytes and zero uploads");
}

void testOutOfOrderLandDiffDoesNotClobberNewerBatch() {
    FaultFixture fixture;
    const auto base = fixture.host.base;
    std::ranges::fill(fixture.host.shadow, std::byte{0x00});
    const std::vector<std::byte> beforeNew(0x40, std::byte{0x00});
    std::vector<std::byte> afterNew(0x40, std::byte{0x00});
    afterNew[0] = std::byte{0xaa};
    afterNew[1] = std::byte{0xbb};
    afterNew[2] = std::byte{0xcc};
    afterNew[3] = std::byte{0xdd};
    fixture.core->LandDiff(base + 0xc0, beforeNew, afterNew, 200);

    const std::vector<std::byte> beforeOld(0x200, std::byte{0x00});
    const std::vector<std::byte> afterOld(0x200, std::byte{0x55});
    const auto countsBefore = fixture.core->Counts();
    fixture.core->LandDiff(base, beforeOld, afterOld, 195);
    const auto countsAfter = fixture.core->Counts();
    Expect(fixture.host.shadow[0x00] == std::byte{0x55} && fixture.host.shadow[0xbf] == std::byte{0x55} &&
           fixture.host.shadow[0x100] == std::byte{0x55},
           "non-superseded bytes of delayed diff still land");
    Expect(fixture.host.shadow[0xc0] == std::byte{0xaa} && fixture.host.shadow[0xc1] == std::byte{0xbb} &&
           fixture.host.shadow[0xc2] == std::byte{0xcc} && fixture.host.shadow[0xc3] == std::byte{0xdd},
           "delayed diff does not clobber bytes landed by a newer batch");
    Expect(countsAfter.diffForeignBytes == countsBefore.diffForeignBytes && fixture.host.uploads.load() == 0u,
           "superseded bytes do not trigger foreign uploads");
}

void testLandDiffUploadsOnlyForeignBytes() {
    FaultFixture fixture;
    const auto base = fixture.host.base;
    std::ranges::fill(fixture.host.shadow, std::byte{0x10});
    const std::vector<std::byte> baseBytes(0x100, std::byte{0x10});
    fixture.core->LandDiff(base, baseBytes, baseBytes, 10);
    fixture.host.shadow[0x20] = std::byte{0x77};
    fixture.host.shadow[0x21] = std::byte{0x88};
    auto after = baseBytes;
    after[0x40] = std::byte{0x99};
    fixture.core->LandDiff(base, baseBytes, after, 11);
    Expect(fixture.host.shadow[0x20] == std::byte{0x77} && fixture.host.shadow[0x21] == std::byte{0x88} &&
           fixture.host.shadow[0x40] == std::byte{0x99},
           "foreign CPU bytes are preserved while GPU diff byte lands");
    Expect(fixture.host.uploadedRanges.size() == 1u &&
           fixture.host.uploadedRanges[0].address == base + 0x20 &&
           fixture.host.uploadedRanges[0].size == 2u,
           "diff landing uploads only the foreign byte run");
}

void testLandOpenPiecesUploadsOnlyCpuModifiedBytes() {
    FaultFixture fixture;
    const auto base = fixture.host.base;
    std::ranges::fill(fixture.host.shadow, std::byte{0x11});
    std::ranges::fill(fixture.host.mirror, std::byte{0x11});
    fixture.host.mirror[8] = std::byte{0x99};
    fixture.host.mirror[PageBytes + 8] = std::byte{0x99};
    static_cast<void>(fixture.core->NoteGpuWrite(base, 2 * PageBytes, 1));
    {
        MemoryCore::OpensOwnedReads opens;
        Expect(fixture.core->HandleFault(base, false), "first page opens with pre-image");
        Expect(fixture.core->HandleFault(base + PageBytes, false), "second page opens with pre-image");
    }
    fixture.host.shadow[PageBytes + 16] = std::byte{0x42};
    fixture.host.completed.store(1);
    fixture.core->FlushGpuWrites(base, 2 * PageBytes);
    Expect(fixture.host.shadow[8] == std::byte{0x99} && fixture.host.shadow[PageBytes + 8] == std::byte{0x99} &&
           fixture.host.shadow[PageBytes + 16] == std::byte{0x42},
           "opened pages land GPU changes while preserving CPU writes");
    Expect(fixture.host.uploadedRanges.size() == 1u &&
           fixture.host.uploadedRanges[0].address == base + PageBytes + 16 &&
           fixture.host.uploadedRanges[0].size == 1u,
           "landOpenPieces uploads zero bytes when clean and only CPU-modified bytes when dirty");
}

void testOutOfOrderLandGpuWriteDoesNotClobberNewerBatch() {
    FaultFixture fixture;
    const auto base = fixture.host.base;
    std::ranges::fill(fixture.host.shadow, std::byte{0x00});
    const std::vector<std::byte> beforeNew(0x40, std::byte{0x00});
    std::vector<std::byte> afterNew(0x40, std::byte{0x00});
    afterNew[0] = std::byte{0xaa};
    afterNew[1] = std::byte{0xbb};
    afterNew[2] = std::byte{0xcc};
    afterNew[3] = std::byte{0xdd};
    fixture.core->LandDiff(base + 0xc0, beforeNew, afterNew, 200);

    const std::vector<std::byte> staleCopy(0x200, std::byte{0x55});
    fixture.core->LandGpuWrite(base, staleCopy, nullptr, 195);
    Expect(fixture.host.shadow[0x00] == std::byte{0x55} && fixture.host.shadow[0xbf] == std::byte{0x55} &&
           fixture.host.shadow[0x100] == std::byte{0x55},
           "non-superseded bytes of delayed LandGpuWrite still land");
    Expect(fixture.host.shadow[0xc0] == std::byte{0xaa} && fixture.host.shadow[0xc1] == std::byte{0xbb} &&
           fixture.host.shadow[0xc2] == std::byte{0xcc} && fixture.host.shadow[0xc3] == std::byte{0xdd},
           "delayed LandGpuWrite does not clobber bytes landed by a newer batch");
}

void testPipelinedLandDiffPreservesCpuWriteAndUploads() {
    FaultFixture fixture;
    const auto base = fixture.host.base;
    std::ranges::fill(fixture.host.shadow, std::byte{0x00});
    const std::vector<std::byte> before1(0x100, std::byte{0x00});
    auto after1 = before1;
    after1[0x00] = std::byte{0x11};
    static_cast<void>(fixture.core->NoteGpuWrite(base, 0x100, 10));
    fixture.host.shadow[0x20] = std::byte{0x33};
    const std::vector<std::byte> before2(fixture.host.shadow.begin(), fixture.host.shadow.begin() + 0x100);
    static_cast<void>(fixture.core->NoteGpuWrite(base, 0x100, 11));
    fixture.core->LandDiff(base, before1, after1, 10, false);
    Expect(fixture.host.shadow[0x00] == std::byte{0x11} && fixture.host.shadow[0x20] == std::byte{0x33},
           "first pipelined diff lands GPU byte and preserves CPU byte");
    Expect(fixture.host.uploadedRanges.empty(), "foreign upload from S1 is deferred while S2 is still unlanded");

    auto after2 = after1;
    after2[0x04] = std::byte{0x22};
    fixture.core->LandDiff(base, before2, after2, 11, true);
    Expect(fixture.host.shadow[0x00] == std::byte{0x11} && fixture.host.shadow[0x04] == std::byte{0x22} &&
           fixture.host.shadow[0x20] == std::byte{0x33},
           "pipelined S2 diff lands its byte without clobbering CPU write that missed upload");
    Expect(fixture.host.uploadedRanges.size() == 1u &&
           fixture.host.uploadedRanges[0].address == base + 0x20 &&
           fixture.host.uploadedRanges[0].size == 1u,
           "pipelined S2 diff uploads preserved CPU byte once S2 retires");

    fixture.host.uploadedRanges.clear();
    fixture.host.shadow[0x40] = std::byte{0x55};
    auto before3 = after2;
    before3[0x40] = std::byte{0x55};
    auto after3 = before3;
    after3[0x40] = std::byte{0x00};
    fixture.core->LandDiff(base, before3, after3, 12, false);
    Expect(fixture.host.shadow[0x40] == std::byte{0x00},
           "non-pipelined diff still lands a genuine GPU revert to a previously landed byte");
}

void testUnwrittenOwnedReadAndSubpageOffset() {
    {
        FaultFixture f;
        f.host.shadow[0x200] = std::byte{0x5a};
        f.host.shadow[0x201] = std::byte{0xa5};
        f.host.shadow[0x202] = std::byte{0x3c};
        f.host.shadow[0x203] = std::byte{0xc3};
        f.core->Register(f.host.base, PageBytes);
        static_cast<void>(f.core->ConsumeDirty());
        static_cast<void>(f.core->NoteGpuWrite(f.host.base, PageBytes, 40));
        f.core->NoteLandedGpuWrite(f.host.base + 0x200, 4, 40);
        Expect(f.core->Pages().StateOf(f.host.base) == PageState::GpuOwned, "page stays GPU-owned");
        Expect(!f.core->Written().Any(f.host.base + 0x200, 4), "sub-range [0x200..0x204) is unwritten");
        Expect(f.core->Written().Any(f.host.base, 4), "sub-range [0..4) is still GPU-written");

        std::uint32_t out = 0;
        const auto readsBefore = f.host.reads.load();
        const auto waitsBefore = f.host.waits.load();
        const auto okUnwritten = f.core->TryReadUnwrittenOwned(f.host.base + 0x200, &out, sizeof(out));
        Expect(okUnwritten && out == 0xc33ca55au, "TryReadUnwrittenOwned reads exact bytes from unwritten sub-range");
        Expect(f.host.reads.load() == readsBefore && f.host.waits.load() == waitsBefore, "TryReadUnwrittenOwned performs zero GPU waits or mirror reads");
        Expect(f.core->Pages().StateOf(f.host.base) == PageState::GpuOwned, "TryReadUnwrittenOwned leaves page GPU-owned");

        std::uint32_t writtenOut = 0xdeadbeefu;
        Expect(!f.core->TryReadUnwrittenOwned(f.host.base, &writtenOut, sizeof(writtenOut)), "TryReadUnwrittenOwned declines a GPU-written sub-range");
    }
    {
        FaultFixture f;
        f.host.shadow.assign(f.host.shadow.size(), std::byte{0x11});
        f.host.mirror.assign(f.host.mirror.size(), std::byte{0x11});
        const auto beforePromos = f.core->Counts().unchangedOpenPromotions;
        for (std::uint64_t serial = 50; serial <= 51; ++serial) {
            f.note(serial, 0x11);
            f.host.mirror[0] = static_cast<std::byte>(0x70 + serial);
            f.host.mirror[0x200] = std::byte{0x11};
            f.host.completed.store(serial - 1u);
            Expect(f.core->PrepareHostRead(f.host.base + 0x200, 4), "PrepareHostRead resolves non-zero sub-page offset");
        }
        Expect(f.core->Counts().unchangedOpenPromotions == beforePromos,
               "PrepareHostRead does not promote whole page to UnchangedOpen when another sub-page offset changed");
        f.note(52, 0x11);
        f.host.mirror[0] = std::byte{0xaa};
        f.host.completed.store(52);
        Expect(f.core->SettleGpuWrites(f.host.base, 4), "SettleGpuWrites lands GPU-written offset after sub-page PrepareHostRead");
        Expect(f.host.shadow[0] == std::byte{0xaa}, "SettleGpuWrites lands updated byte at offset 0");
    }
    {
        FaultFixture f;
        f.host.shadow.assign(f.host.shadow.size(), std::byte{0x11});
        f.host.mirror.assign(f.host.mirror.size(), std::byte{0x11});
        for (std::uint64_t serial = 60; serial <= 61; ++serial) {
            f.note(serial, 0x11);
            f.host.mirror[0] = static_cast<std::byte>(0x80 + serial);
            f.host.mirror[0x200] = std::byte{0x11};
            f.host.completed.store(serial - 1u);
            Expect(f.core->HandleFault(f.host.base + 0x200, false), "VEH fault resolves non-zero sub-page offset");
        }
        Expect(f.core->Pages().UnchangedOpenIn(f.host.base, PageBytes), "VEH fault promotes subpageUnchangedOpen");
        f.note(62, 0x11);
        f.host.mirror[0] = std::byte{0xbb};
        f.host.completed.store(62);
        Expect(f.core->SettleGpuWrites(f.host.base, 4), "SettleGpuWrites revokes UnchangedOpen and lands pending GPU write");
        Expect(f.host.shadow[0] == std::byte{0xbb}, "SettleGpuWrites lands updated byte even after UnchangedOpen");
        Expect(!f.core->Pages().UnchangedOpenIn(f.host.base, PageBytes), "SettleGpuWrites revokes UnchangedOpen on settled page");
    }
}

void testConsumeDirtyDefersPostWork() {
    FaultFixture fixture;
    const auto base = fixture.host.base;
    fixture.core->Register(base, PageBytes);
    Expect(fixture.core->HandleFault(base, true), "write fault opens page");
    MemoryCore::DeferredConsumeWork deferred;
    const auto ranges = fixture.core->ConsumeDirty(&deferred);
    Expect(ranges.size() == 1u && ranges[0].address == base && ranges[0].size == PageBytes,
           "deferred ConsumeDirty returns dirty range immediately");
    Expect(!deferred.changes.empty() && !deferred.notifyRanges.empty(),
           "deferred ConsumeDirty captures post-publish work for FinishConsume");
    fixture.core->FinishConsume(deferred);
}

void testLargeSpanFlushEnrollsWriteBacksAndBatchesReadMirrorRanges() {
    constexpr std::size_t SpanPages = 32;
    constexpr std::uint64_t Base = 0x76000000;
    struct Host final : MemoryHost {
        std::vector<std::byte> viewBytes = std::vector<std::byte>(SpanPages * PageBytes, std::byte{0x10});
        std::vector<std::byte> mirrorBytes = std::vector<std::byte>(SpanPages * PageBytes, std::byte{0x10});
        std::atomic<std::uint64_t> completed{0};
        std::atomic<std::uint32_t> readMirrorCalls{0};
        std::atomic<std::uint32_t> readMirrorRangeCalls{0};
        std::uint64_t Completed() override { return completed.load(); }
        bool WaitFor(std::uint64_t) override { return true; }
        bool ReadMirror(std::uint64_t at, std::span<std::byte> out) override {
            readMirrorCalls.fetch_add(1);
            if (at < Base || at + out.size() > Base + mirrorBytes.size()) return false;
            std::memcpy(out.data(), mirrorBytes.data() + (at - Base), out.size());
            return true;
        }
        bool ReadMirrorRanges(std::span<const DirtyRange> ranges, std::span<std::byte> out) override {
            readMirrorRangeCalls.fetch_add(1);
            std::size_t offset = 0;
            for (const auto& range : ranges) {
                if (range.address < Base || range.address + range.size > Base + mirrorBytes.size() || offset + range.size > out.size()) return false;
                std::memcpy(out.data() + offset, mirrorBytes.data() + (range.address - Base), static_cast<std::size_t>(range.size));
                offset += static_cast<std::size_t>(range.size);
            }
            return true;
        }
        std::byte* View(std::uint64_t at, std::size_t bytes) override {
            if (at < Base || at + bytes > Base + viewBytes.size()) return nullptr;
            return viewBytes.data() + (at - Base);
        }
        void Upload(std::uint64_t, std::uint64_t) override {}
        bool Bypass() override { return false; }
    } host;
    MemoryCore core;
    core.SetHost(&host);
    std::vector<std::byte> staging(static_cast<std::size_t>(MemoryCore::WriteBackSlots) * PageBytes, std::byte{0});
    core.SetWriteBackStaging(staging.data(), {});
    core.Register(Base, SpanPages * PageBytes);
    static_cast<void>(core.ConsumeDirty());

    const auto p0 = Base + 1u * PageBytes;
    const auto p1 = Base + 10u * PageBytes;
    const auto p2 = Base + 24u * PageBytes;
    host.mirrorBytes[1u * PageBytes] = std::byte{0x41};
    host.mirrorBytes[10u * PageBytes] = std::byte{0x42};
    host.mirrorBytes[24u * PageBytes] = std::byte{0x43};
    static_cast<void>(core.NoteGpuWrite(p0, PageBytes, 1u));
    static_cast<void>(core.NoteGpuWrite(p1, PageBytes, 1u));
    static_cast<void>(core.NoteGpuWrite(p2, PageBytes, 1u));
    host.completed.store(1u);
    core.FlushGpuWrites(Base, SpanPages * PageBytes);
    Expect(host.readMirrorRangeCalls.load() == 1u && host.readMirrorCalls.load() == 0u,
           "large-span FlushGpuWrites batches non-contiguous GpuOwned pages into one ReadMirrorRanges call");
    Expect(host.viewBytes[1u * PageBytes] == std::byte{0x41} && host.viewBytes[10u * PageBytes] == std::byte{0x42} && host.viewBytes[24u * PageBytes] == std::byte{0x43},
           "batched ReadMirrorRanges lands every non-contiguous GpuOwned page");

    host.mirrorBytes[1u * PageBytes] = std::byte{0x51};
    host.mirrorBytes[10u * PageBytes] = std::byte{0x52};
    host.mirrorBytes[24u * PageBytes] = std::byte{0x53};
    static_cast<void>(core.NoteGpuWrite(p0, PageBytes, 2u));
    static_cast<void>(core.NoteGpuWrite(p1, PageBytes, 2u));
    static_cast<void>(core.NoteGpuWrite(p2, PageBytes, 2u));
    const auto copies = core.TakeWriteBacks(2u);
    Expect(copies.size() == 3u, "large-span FlushGpuWrites (> 64 KiB) enrolled touched pages into write-back staging");
    for (const auto& copy : copies) {
        std::memcpy(staging.data() + static_cast<std::size_t>(copy.slot) * PageBytes, host.mirrorBytes.data() + (copy.page - Base), PageBytes);
    }
    host.completed.store(2u);
    const auto beforeRangeReads = host.readMirrorRangeCalls.load();
    const auto beforeSingleReads = host.readMirrorCalls.load();
    core.FlushGpuWrites(Base, SpanPages * PageBytes);
    Expect(host.readMirrorRangeCalls.load() == beforeRangeReads && host.readMirrorCalls.load() == beforeSingleReads,
           "subsequent large-span FlushGpuWrites lands enrolled pages from write-back staging with zero mirror reads");
    Expect(host.viewBytes[1u * PageBytes] == std::byte{0x51} && host.viewBytes[10u * PageBytes] == std::byte{0x52} && host.viewBytes[24u * PageBytes] == std::byte{0x53},
           "write-back staging lands updated bytes on subsequent large-span flush");

    core.SetHost(nullptr);
}

void testWriteBackSlotsEvictCompletedLruAndProtectInFlight() {
    constexpr std::uint64_t Base = 0x3b20000000ull;
    constexpr std::size_t TotalPages = static_cast<std::size_t>(MemoryCore::WriteBackSlots) + 2u;
    struct LruHost : MemoryHost {
        std::atomic<std::uint64_t> completed{0};
        std::vector<std::byte> viewBytes = std::vector<std::byte>(TotalPages * PageBytes, std::byte{0});
        std::vector<std::byte> mirrorBytes = std::vector<std::byte>(TotalPages * PageBytes, std::byte{0x22});
        std::uint64_t Completed() override { return completed.load(); }
        bool WaitFor(std::uint64_t serial) override {
            completed.store(std::max(completed.load(), serial));
            return true;
        }
        bool ReadMirror(std::uint64_t at, std::span<std::byte> out) override {
            if (at < Base || at + out.size() > Base + mirrorBytes.size()) return false;
            std::memcpy(out.data(), mirrorBytes.data() + (at - Base), out.size());
            return true;
        }
        std::byte* View(std::uint64_t at, std::size_t bytes) override {
            if (at < Base || at + bytes > Base + viewBytes.size()) return nullptr;
            return viewBytes.data() + (at - Base);
        }
        void Upload(std::uint64_t, std::uint64_t) override {}
        bool Bypass() override { return false; }
    } host;
    MemoryCore core;
    core.SetHost(&host);
    std::vector<std::byte> staging(static_cast<std::size_t>(MemoryCore::WriteBackSlots) * PageBytes, std::byte{0});
    core.SetWriteBackStaging(staging.data(), {});
    core.Register(Base, TotalPages * PageBytes);
    static_cast<void>(core.ConsumeDirty());

    host.completed.store(1u);
    for (std::size_t i = 0; i < MemoryCore::WriteBackSlots; ++i) {
        const auto page = Base + i * PageBytes;
        static_cast<void>(core.NoteGpuWrite(page, PageBytes, 1u));
        core.FlushGpuWrites(page, PageBytes);
    }
    Expect(core.WriteBackCounts().slotsUsed == MemoryCore::WriteBackSlots, "write-back table fills to WriteBackSlots");

    const auto oldestPage = Base;
    const auto secondOldestPage = Base + PageBytes;
    static_cast<void>(core.NoteGpuWrite(oldestPage, PageBytes, 2u));
    const auto inFlight = core.TakeWriteBacks(2u);
    Expect(inFlight.size() == 1u && inFlight.front().page == oldestPage, "oldest page has an in-flight write-back");

    const auto freshPage = Base + static_cast<std::size_t>(MemoryCore::WriteBackSlots) * PageBytes;
    static_cast<void>(core.NoteGpuWrite(freshPage, PageBytes, 1u));
    core.FlushGpuWrites(freshPage, PageBytes);

    static_cast<void>(core.NoteGpuWrite(oldestPage, PageBytes, 3u));
    static_cast<void>(core.NoteGpuWrite(secondOldestPage, PageBytes, 3u));
    static_cast<void>(core.NoteGpuWrite(freshPage, PageBytes, 3u));
    const auto afterEvict = core.TakeWriteBacks(3u);
    bool sawOldest = false;
    bool sawSecondOldest = false;
    bool sawFresh = false;
    for (const auto& copy : afterEvict) {
        if (copy.page == oldestPage) sawOldest = true;
        if (copy.page == secondOldestPage) sawSecondOldest = true;
        if (copy.page == freshPage) sawFresh = true;
    }
    Expect(sawOldest, "in-flight write-back slot is protected from LRU eviction");
    Expect(!sawSecondOldest, "oldest completed write-back slot is evicted when full");
    Expect(sawFresh, "new hot page receives the evicted write-back slot immediately");

    core.SetWriteBackStaging(nullptr, {});
    core.SetHost(nullptr);
}

}

int main() {
    testDiffHistoryAcrossReplacement();
    testTakeForGpuSplitsWholePagesFromEdges();
    testTakeForGpuAfterCompletionLeavesDirtyPagesOpen();
    testRecordHandoff();
    testFailedFaultsStayOwned();
    testFaultMappingChanges();
    testFreshFaultCopies();
    testShaderReadAfterDeclinedFault();
    testConcurrentFlushCoalescesReadBacks();
    testFlushLandsPageOpenedDuringCoalesceWait();
    testOverlappingLandDiffChainsWithoutSplice();
    testLandDiffChainsAfterWholePageFlush();
    testOutOfOrderLandDiffDoesNotClobberNewerBatch();
    testLandDiffUploadsOnlyForeignBytes();
    testLandOpenPiecesUploadsOnlyCpuModifiedBytes();
    testOutOfOrderLandGpuWriteDoesNotClobberNewerBatch();
    testPipelinedLandDiffPreservesCpuWriteAndUploads();
    testConsumeDirtyDefersPostWork();
    testLargeSpanFlushEnrollsWriteBacksAndBatchesReadMirrorRanges();
    testWriteBackSlotsEvictCompletedLruAndProtectInFlight();
    testUnwrittenOwnedReadAndSubpageOffset();
#ifdef _WIN32
    testOwnedPagesLandOnFault();
    testAViewLookupWaitsOutABusyResolver();
    testAWriteOverTwoMappingsIsSplitAtTheirBoundary();
#endif
    if (failures != 0) {
        std::fprintf(stderr, "%d failure(s)\n", failures);
        return 1;
    }
    std::printf("unified GPU-owned tests passed\n");
    return 0;
}
