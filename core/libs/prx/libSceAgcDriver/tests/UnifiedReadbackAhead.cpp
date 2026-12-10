#include "prx/libSceAgcDriver/Unified/include/ReadbackAhead.hpp"
#include "prx/libSceAgcDriver/Unified/include/DrawRecorder.hpp"
#include "prx/libSceAgcDriver/Unified/include/MemoryCore.hpp"
#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <thread>
#include <vector>
#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include "prx/libc/include/GuestArena.hpp"
#endif

using namespace AgcDriver::Unified;
using ReadbackAhead::Fence;
using ReadbackAhead::FenceKind;
using ReadbackAhead::Learner;

namespace {

int failures = 0;

void Expect(bool condition, const char* what) {
    if (condition) return;
    std::fprintf(stderr, "FAIL: %s\n", what);
    ++failures;
}

constexpr std::uint64_t Block = ReadbackAhead::BlockBytes;
constexpr std::uint64_t Region = 0x5000000000ull;

Fence label(std::uint64_t address, std::uint32_t opcode, std::uint64_t value) {
    return {FenceKind::Label, opcode, address, value};
}

const Fence flip{FenceKind::Flip, 0, 0, 0};

struct Calls {
    std::vector<std::vector<std::uint64_t>> blocks;
    std::vector<std::uint64_t> budgets;
};

ReadbackAhead::Lander recording(Calls& calls) {
    return [&calls](std::span<const std::uint64_t> blocks, std::uint64_t budget) {
        calls.blocks.emplace_back(blocks.begin(), blocks.end());
        calls.budgets.push_back(budget);
        ReadbackAhead::LandResult result;
        for (const auto block : blocks) {
            if (result.bytes + Block > budget) {
                ++result.overBudget;
                continue;
            }
            result.blocks.push_back(block);
            result.bytes += Block;
        }
        return result;
    };
}

void testFenceKeysAreStableAcrossFrames() {
    const auto first = label(0x2000, 0x49, 1);
    const auto next = label(0x2000, 0x49, 2);
    Expect(ReadbackAhead::KeyOf(first) == ReadbackAhead::KeyOf(next), "a label's key does not depend on the value it stores");
    Expect(ReadbackAhead::KeyOf(first) != ReadbackAhead::KeyOf(label(0x2008, 0x49, 1)) && ReadbackAhead::KeyOf(first) != ReadbackAhead::KeyOf(label(0x2000, 0x37, 1)), "the label address and the operation that writes it are part of the key");
    const Fence interrupt{FenceKind::Interrupt, 3, 0x10, 0};
    const Fence queueFlip{FenceKind::Flip, 0, 0x10, 0};
    Expect(ReadbackAhead::KeyOf(interrupt) != ReadbackAhead::KeyOf(queueFlip) && ReadbackAhead::KeyOf(Fence{}) == 0u && ReadbackAhead::KeyOf(interrupt) != 0u, "end-of-pipe events and flips have keys of their own; no fence has none");
    Expect(ReadbackAhead::Describe(first).find("label 0x2000 op 0x49") != std::string::npos, "a label fence is described by address and opcode");

    Learner learner;
    learner.Released(first);
    learner.NoteFault(Region + 0x1234, false, 1000, "RenderThread");
    learner.Released(flip);
    learner.Released(next);
    Expect(learner.Learned(next, Region + 0x1000) && learner.LearnedBlocks(next) == 1u, "a fault after the fence is learned for the same fence in the next frame");
    const auto planned = learner.Plan(std::array{next});
    Expect(planned.size() == 1u && planned[0] == Region, "the next frame's fence plans the learned block");
    Expect(learner.Plan(std::array{label(0x2008, 0x49, 2)}).empty(), "another label plans nothing");
}

void testLearnedBlocksLandBeforeTheFence() {
    Learner learner;
    const auto fence = label(0x3000, 0x49, 10);
    learner.Released(fence);
    learner.NoteFault(Region + 3 * Block + 0x40, false, 1000, "RenderThread");
    learner.NoteFault(Region + Block + 0x10, true, 1000, "RenderThread");
    learner.Released(flip);
    Calls calls;
    const auto landed = learner.LandFor(std::array{label(0x3000, 0x49, 11)}, recording(calls));
    Expect(calls.blocks.size() == 1u && calls.blocks[0] == std::vector<std::uint64_t>{Region + Block, Region + 3 * Block}, "the fence's learned blocks are landed, in address order");
    Expect(landed == 2 * Block && learner.FrameBytes() == 2 * Block, "the landed bytes count against the frame");
    learner.Released(label(0x3000, 0x49, 11));
    for (int frame = 0; frame < 3; ++frame) learner.Released(flip);
    auto census = learner.TakeCensus();
    Expect(census.landedBlocks == 2u && census.landedBytes == 2 * Block && census.releasesHeld == 1u, "blocks and bytes landed ahead are counted");
    Expect(census.hits == 2u && census.misses == 0u, "landed blocks the CPU did not fault on are hits");
    Expect(learner.LearnedBlocks(fence) == 2u, "landing keeps the learned blocks alive although they no longer fault");

    learner.Released(fence);
    static_cast<void>(learner.LandFor(std::array{fence}, recording(calls)));
    learner.NoteFault(Region + Block + 0x20, false, 1000, "RenderThread");
    census = learner.TakeCensus();
    Expect(census.misses == 1u && census.faults == 1u, "a fault on a block landed ahead is a miss");
}

void testBoundsOnBlocksFencesAndBytes() {
    ReadbackAhead::Settings settings;
    settings.maxBlocksPerFence = 4;
    settings.landBlocksPerFence = 2;
    settings.bytesPerFrame = 3 * Block;
    settings.maxFences = 2;
    Learner learner(settings);
    const auto fence = label(0x4000, 0x37, 0);
    learner.Released(fence);
    for (std::uint64_t index = 0; index < 6; ++index) learner.NoteFault(Region + index * Block, false, 0, "RenderThread");
    Expect(learner.LearnedBlocks(fence) == 4u, "a fence learns at most its block bound");
    learner.Released(flip);
    std::uint64_t budget = 0;
    const auto planned = learner.Plan(std::array{fence}, &budget);
    Expect(planned.size() == 2u && budget == 3 * Block, "a fence lands at most its per-fence block bound and the whole frame budget is open");
    Calls calls;
    Expect(learner.LandFor(std::array{fence}, recording(calls)) == 2 * Block, "the first landing takes two blocks");
    Expect(learner.LandFor(std::array{fence}, recording(calls)) == Block && calls.budgets.back() == Block, "the second landing is cut at the frame's byte budget");
    const auto landers = calls.blocks.size();
    Expect(learner.LandFor(std::array{fence}, recording(calls)) == 0u && calls.blocks.size() == landers, "a spent frame budget lands nothing and does not read back");
    const auto census = learner.TakeCensus();
    Expect(census.overBudget == 3u, "blocks left out by the byte budget are counted");
    learner.Released(flip);
    static_cast<void>(learner.Plan(std::array{fence}, &budget));
    Expect(budget == 3 * Block, "the byte budget is per frame");

    const auto second = label(0x4100, 0x37, 0);
    const auto third = label(0x4200, 0x37, 0);
    learner.Released(second);
    learner.NoteFault(Region + 0x100000, false, 0, "RenderThread");
    learner.Released(third);
    learner.NoteFault(Region + 0x200000, false, 0, "RenderThread");
    Expect(learner.LearnedBlocks(fence) == 0u && learner.LearnedBlocks(second) == 1u && learner.LearnedBlocks(third) == 1u, "past the fence bound the least recently used fence is dropped");
}

void testBlocksAgeOutAndAreProbed() {
    ReadbackAhead::Settings settings;
    settings.ageFrames = 8;
    settings.probeFrames = 3;
    {
        Learner learner(settings);
        const auto fence = label(0x5000, 0x49, 0);
        learner.Released(fence);
        learner.NoteFault(Region, false, 0, "RenderThread");
        for (int frame = 0; frame < 8; ++frame) learner.Released(flip);
        Expect(learner.LearnedBlocks(fence) == 1u, "a block is kept for its age bound");
        learner.Released(flip);
        Expect(learner.LearnedBlocks(fence) == 0u, "a block not faulted or landed for more frames than the bound ages out");
    }
    Learner learner(settings);
    const auto fence = label(0x5100, 0x49, 0);
    learner.Released(fence);
    learner.NoteFault(Region, false, 0, "RenderThread");
    for (int frame = 0; frame < 3; ++frame) learner.Released(flip);
    Calls calls;
    Expect(learner.LandFor(std::array{fence}, recording(calls)) == Block, "a block within the probe bound is landed");
    learner.Released(flip);
    Expect(learner.Plan(std::array{fence}).empty() && learner.LearnedBlocks(fence) == 1u, "a block not faulted for more frames than the probe bound is left to fault once, but kept");
    Expect(learner.TakeCensus().probes == 1u, "the probe skip is counted");
    learner.Released(fence);
    learner.NoteFault(Region + 0x80, false, 0, "RenderThread");
    Expect(learner.Plan(std::array{fence}).size() == 1u, "a probed block that faults again is landed again");
}

void testCensusCounts() {
    Learner learner;
    const auto fence = label(0x6000, 0x49, 0);
    learner.NoteFault(Region, false, 2000000, "RenderThread");
    learner.Released(fence);
    learner.NoteFault(Region + 0x10, false, 1000000, "RenderThread");
    learner.NoteFault(Region + Block, true, 3000000, "Worker");
    learner.Released(flip);
    learner.Released(fence);
    learner.NoteFault(Region + 0x20, false, 1000000, "RenderThread");
    const auto census = learner.TakeCensus();
    Expect(census.frames == 1u && census.faults == 4u && census.reads == 3u && census.writes == 1u && census.parkNanoseconds == 7000000u, "faults, reads, writes and park time are counted");
    Expect(census.unfenced == 1u && census.repeated == 1u && census.releases == 3u, "faults before any fence and faults repeated after the same fence in an earlier frame are counted");
    Expect(!census.threads.empty() && census.threads[0].name == "RenderThread" && census.threads[0].faults == 3u && census.threads[0].nanoseconds == 4000000u, "threads are ranked by faults");
    Expect(!census.blocks.empty() && census.blocks[0].faults == 3u && census.blocks[0].name == "0x5000000000", "blocks are ranked by faults");
    Expect(census.fences.size() == 1u && census.fences[0].faults == 3u && census.fences[0].name.find("label 0x6000") != std::string::npos, "faults are tallied under the last fence released before them");
    Expect(census.learnedFences == 1u && census.learnedBlocks == 2u, "learned fences and blocks are reported");
    const auto line = ReadbackAhead::Line(census);
    Expect(line.find("[recode-owned]") == 0u && line.find("RenderThread 3") != std::string::npos && line.find("4.0 a frame") != std::string::npos, "the census line carries the counts");
    Expect(learner.TakeCensus().faults == 0u, "taking the census starts a new window");
}

#ifdef _WIN32
constexpr std::uint64_t Pages = 32;

std::uint64_t reserve() {
    return reinterpret_cast<std::uint64_t>(VirtualAlloc(nullptr, Pages * PageBytes, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
}

DWORD protectionAt(std::uint64_t address) {
    MEMORY_BASIC_INFORMATION info{};
    VirtualQuery(reinterpret_cast<const void*>(address), &info, sizeof(info));
    return info.Protect;
}

class FakeHost final : public MemoryHost {
public:
    std::uint64_t base = 0;
    std::vector<std::byte> mirror = std::vector<std::byte>(Pages * PageBytes);
    std::vector<std::byte> shadow = std::vector<std::byte>(Pages * PageBytes);
    std::atomic<std::uint64_t> completed{0};
    std::atomic<std::uint64_t> reads{0};

    std::uint64_t Completed() override { return completed.load(); }
    bool WaitFor(std::uint64_t serial) override {
        auto seen = completed.load();
        while (seen < serial && !completed.compare_exchange_weak(seen, serial)) {
        }
        return true;
    }
    bool ReadMirror(std::uint64_t address, std::span<std::byte> out) override {
        reads.fetch_add(1);
        std::memcpy(out.data(), mirror.data() + (address - base), out.size());
        return true;
    }
    std::byte* View(std::uint64_t address, std::size_t) override { return shadow.data() + (address - base); }
    void Upload(std::uint64_t, std::uint64_t) override {}
    bool Bypass() override { return false; }
};

LONG WINAPI routeToGuestArena(EXCEPTION_POINTERS* info) {
    if (!GuestArena::GuestArenaHandleGpuFault_nid_no_patch(info)) return EXCEPTION_CONTINUE_SEARCH;
    return EXCEPTION_CONTINUE_EXECUTION;
}

void readOn(const char* name, std::uint64_t address) {
    std::thread reader([&] {
        std::wstring wide(name, name + std::strlen(name));
        SetThreadDescription(GetCurrentThread(), wide.c_str());
        static_cast<void>(*reinterpret_cast<volatile std::uint8_t*>(address));
    });
    reader.join();
}

void testLandAheadThroughTheCore() {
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
    ReadbackAhead::Configure(true, true);
    auto& learner = ReadbackAhead::Shared();
    static_cast<void>(learner.TakeCensus());
    const auto page = base + 2 * PageBytes;
    const auto offset = static_cast<std::size_t>(page - base);

    static_cast<void>(core.NoteGpuWrite(page, 2 * PageBytes, 5));
    std::memset(fake.mirror.data() + offset, 0x5c, 2 * PageBytes);
    fake.completed.store(5);
    ReadbackAhead::Released(label(0x7000, 0x49, 1));
    readOn("ReadbackReader", page + 0x40);
    Expect(fake.shadow[offset + 0x40] == std::byte{0x5c} && learner.Learned(label(0x7000, 0x49, 1), page), "an on-demand landing after the fence teaches the fence its block");

    ReadbackAhead::Released(flip);
    static_cast<void>(core.NoteGpuWrite(page, PageBytes, 7));
    Expect(core.Pages().StateOf(page) == PageState::GpuOwned && protectionAt(page) == PAGE_NOACCESS, "the GPU's next write owns the page again");
    std::memset(fake.mirror.data() + offset, 0x6d, PageBytes);
    fake.completed.store(7);
    std::atomic<bool> earlier{false};
    bool sawEarlier = false;
    PageState stateAtRelease = PageState::Untracked;
    std::byte byteAtRelease{};
    Record::AfterLandings([&] {
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
        earlier.store(true);
    });
    const auto nextFence = label(0x7000, 0x49, 2);
    Record::AfterLandings([&] {
        ReadbackAhead::BeforeRelease(std::span(&nextFence, 1));
        sawEarlier = earlier.load();
        stateAtRelease = core.Pages().StateOf(page);
        byteAtRelease = fake.shadow[offset + 0x40];
        ReadbackAhead::Released(nextFence);
    });
    Record::DrainHostCopies();
    Expect(sawEarlier, "the release still runs after the landings queued before it");
    Expect(stateAtRelease == PageState::CpuClean && byteAtRelease == std::byte{0x6d}, "the learned block lands before the fence is released");
    const auto faultsBefore = core.Counts().gpuOwnedFaults;
    readOn("ReadbackReader", page + 0x80);
    Expect(core.Counts().gpuOwnedFaults == faultsBefore && core.Counts().aheadLandedPages >= 1u, "the CPU's read after the fence finds the block without a fault");

    static_cast<void>(core.NoteGpuWrite(page, PageBytes, 9));
    Expect(core.Pages().StateOf(page) == PageState::GpuOwned && protectionAt(page) == PAGE_NOACCESS, "a block landed ahead goes back to GPU-owned when the GPU writes it again");
    std::memset(fake.mirror.data() + offset, 0x7e, PageBytes);
    const auto readsBefore = fake.reads.load();
    ReadbackAhead::LandBeforeRelease(std::span(&nextFence, 1));
    Expect(core.Pages().StateOf(page) == PageState::GpuOwned && fake.shadow[offset + 0x40] == std::byte{0x6d} && fake.reads.load() == readsBefore, "bytes of GPU work that has not completed are not landed ahead");
    fake.completed.store(9);
    readOn("ReadbackReader", page + 0x40);
    Expect(fake.shadow[offset + 0x40] == std::byte{0x7e} && core.Pages().StateOf(page) == PageState::CpuClean, "the fault still lands the page on demand");

    ReadbackAhead::Configure(false, true);
    static_cast<void>(core.NoteGpuWrite(page, PageBytes, 11));
    std::memset(fake.mirror.data() + offset, 0x11, PageBytes);
    fake.completed.store(11);
    PageState stateWhenOff = PageState::Untracked;
    Record::AfterLandings([&] {
        ReadbackAhead::BeforeRelease(std::span(&nextFence, 1));
        stateWhenOff = core.Pages().StateOf(page);
    });
    Record::DrainHostCopies();
    Expect(stateWhenOff == PageState::GpuOwned, "with the switch off nothing lands ahead");
    readOn("ReadbackReader", page);
    Expect(fake.shadow[offset] == std::byte{0x11}, "with the switch off the fault lands the page");

    const auto census = learner.TakeCensus();
    Expect(census.faults == 3u && census.landedBlocks == 1u && census.releasesHeld == 2u && census.hits + census.misses <= 1u, "the shared census counts the faults and the landing ahead");
    Expect(!census.threads.empty() && census.threads[0].name == "ReadbackReader" && census.threads[0].faults == 3u, "faults are counted under the faulting thread's name");
    ReadbackAhead::Configure(false, false);

    RemoveVectoredExceptionHandler(handler);
    core.SetHost(nullptr);
    core.Uninstall();
    core.Unregister(base, Pages * PageBytes);
    VirtualFree(reinterpret_cast<void*>(base), 0, MEM_RELEASE);
}
#endif

}

int main() {
#ifdef _WIN32
    _putenv_s("APS5_RECODE_HOST_COPY_THREAD", "1");
#endif
    testFenceKeysAreStableAcrossFrames();
    testLearnedBlocksLandBeforeTheFence();
    testBoundsOnBlocksFencesAndBytes();
    testBlocksAgeOutAndAreProbed();
    testCensusCounts();
#ifdef _WIN32
    testLandAheadThroughTheCore();
#endif
    if (failures != 0) {
        std::fprintf(stderr, "%d failure(s)\n", failures);
        return 1;
    }
    std::printf("unified readback ahead tests passed\n");
    return 0;
}
