#include "prx/libSceAgcDriver/Unified/include/GpuWritten.hpp"
#include "prx/libSceAgcDriver/Unified/include/MemoryCore.hpp"
#include <algorithm>
#include <array>
#include <cstdio>
#include <functional>
#include <memory>
#include <utility>
#include <vector>

using namespace AgcDriver::Unified;

namespace {

int failures = 0;

void Expect(bool condition, const char* what) {
    if (condition) return;
    std::fprintf(stderr, "FAIL: %s\n", what);
    ++failures;
}

struct PlaneHost final : MemoryHost {
    alignas(PageBytes) std::array<std::byte, PageBytes> guest{};
    std::array<std::byte, PageBytes> mirror{};
    const std::uint64_t base = reinterpret_cast<std::uintptr_t>(guest.data());
    std::uint64_t completed = 0;
    unsigned waits = 0;
    bool bypass = false;
    bool failedWait = false;
    bool failedRead = false;
    std::function<void()> afterRead;

    std::uint64_t Completed() override { return completed; }
    bool WaitFor(std::uint64_t serial) override {
        ++waits;
        if (failedWait) return false;
        completed = std::max(completed, serial);
        return true;
    }
    bool ReadMirror(std::uint64_t address, std::span<std::byte> bytes) override {
        if (failedRead || !View(address, bytes.size())) return false;
        std::copy_n(mirror.data() + (address - base), bytes.size(), bytes.data());
        if (auto publish = std::exchange(afterRead, nullptr)) publish();
        return true;
    }
    std::byte* View(std::uint64_t address, std::size_t bytes) override {
        if (address < base || address - base > PageBytes || bytes > PageBytes - (address - base)) return nullptr;
        return guest.data() + (address - base);
    }
    void Upload(std::uint64_t, std::uint64_t) override {}
    bool Bypass() override { return bypass; }
};

void testPlaneReplacement() {
    PlaneHost host;
    auto core = std::make_unique<MemoryCore>();
    core->Protection().Track([](std::uintptr_t, std::size_t, std::uint32_t, bool* held) {
        *held = false;
        return true;
    });
    core->SetHost(&host);
    core->Register(host.base, PageBytes);
    static_cast<void>(core->ConsumeDirty());
    constexpr auto middle = PageBytes / 2;
    constexpr auto count = 16u;
    const auto begin = host.base + middle;
    const auto track = [&](std::uint64_t serial) {
        const auto mark = core->NoteGpuWrite(host.base, PageBytes, serial);
        Expect(mark.owned.size() == 1 && mark.open.empty(), "the plane has a tracked owner");
        host.mirror.fill(std::byte{0x41});
    };
    const auto check = [&](std::byte replacement, const char* message) {
        auto expected = host.mirror;
        expected.fill(std::byte{0x41});
        std::fill_n(expected.data() + middle, count, replacement);
        Expect(host.guest == expected, message);
        Expect(!core->Written().Any(host.base, PageBytes), "completed plane has no pending notes");
    };
    const auto prepare = [&](std::uint64_t address, std::size_t size) {
        core->PrepareHostWrite(address, size);
        return true;
    };
    const auto replace = [&](unsigned serial, unsigned requested, unsigned stored, std::byte value, const char* message) {
        host.guest.fill(std::byte{});
        track(serial);
        const auto offset = requested == PageBytes ? 0u : middle;
        const bool opened = prepare(host.base + offset, requested);
        Expect(opened && host.guest[offset] == std::byte{0x41}, "host sees the completed plane before storing");
        if (opened) std::fill_n(host.guest.data() + offset, stored, value);
        host.completed = serial;
        core->FlushGpuWrites(host.base, PageBytes);
        auto expected = host.mirror;
        std::fill_n(expected.data() + offset, stored, value);
        Expect(host.guest == expected && !core->Written().Any(host.base, PageBytes), message);
        static_cast<void>(core->ConsumeDirty());
    };
    replace(3, count, 0, std::byte{}, "a failed write preserves all GPU bytes");
    replace(4, count, 4, std::byte{0x72}, "a short write preserves the unwritten suffix and both neighbours");
    replace(5, PageBytes, 0, std::byte{}, "a whole-page EOF preserves all GPU bytes");
    replace(6, count, 4, std::byte{}, "a store equal to the old guest value still replaces GPU bytes");
    replace(7, count, count, std::byte{0x72}, "a complete CPU replacement preserves both neighbours");
    track(8);
    static_cast<void>(core->NoteGpuWrite(begin, count, 8));
    std::fill_n(host.mirror.data() + middle, count, std::byte{0x83});
    host.completed = 8;
    core->FlushGpuWrites(host.base, PageBytes);
    check(std::byte{0x83}, "the latest same-batch middle lands with both neighbours");
    track(9);
    static_cast<void>(core->NoteGpuWrite(begin, count, 10));
    std::fill_n(host.mirror.data() + middle, count, std::byte{0x94});
    host.completed = 9;
    core->FlushGpuWrites(host.base, PageBytes);
    Expect(core->Written().Pending(begin, count) == 10, "earlier completion retains the later middle");
    host.completed = 10;
    core->FlushGpuWrites(host.base, PageBytes);
    check(std::byte{0x94}, "a later middle lands with both neighbours");
    const auto race = [&](unsigned first, unsigned second, bool throughHost) {
        static_cast<void>(core->ConsumeDirty());
        host.guest.fill(std::byte{});
        track(first);
        host.completed = first;
        bool published = false;
        host.afterRead = [&] {
            track(second);
            host.mirror.fill(std::byte{0xb2});
            host.completed = second;
            published = true;
        };
        bool opened = false;
        if (throughHost) opened = prepare(begin, count);
        else core->FlushGpuWrites(host.base, PageBytes);
        host.afterRead = nullptr;
        Expect(published, "the mirror snapshots A before publishing and completing B");
        const bool fresh = host.guest == host.mirror && !core->Written().Any(host.base, PageBytes);
        const bool retained = !opened && core->Pages().StateOf(host.base) == PageState::GpuOwned &&
                              core->Written().Pending(host.base, PageBytes) == second &&
                              std::ranges::all_of(host.guest, [](auto byte) { return byte == std::byte{}; });
        Expect(fresh || retained, first == second ? "a same-serial replacement survives the old mirror" :
                                                  "a later completed replacement survives the old mirror");
        if (!opened && throughHost) Expect(prepare(begin, count), "the stable host retry opens B");
        else core->FlushGpuWrites(host.base, PageBytes);
        Expect(published && host.guest == host.mirror && !core->Written().Any(host.base, PageBytes),
               "a stable retry lands every byte of B");
    };
    race(14, 15, false);
    race(16, 16, false);
    core->Unregister(host.base, PageBytes);
    core->SetHost(nullptr);
}

void testNotedBytesArePending() {
    GpuWritten written;
    written.Note(0x1000, 0x40, 7);
    Expect(written.Any(0x1000, 1) && written.Any(0x103f, 1) && !written.Any(0x1040, 0x100) && !written.Any(0xfc0, 0x40), "only the noted bytes are GPU-written");
    Expect(written.Pending(0x1000, 0x1000) == 7 && written.Pending(0x2000, 0x1000) == 0, "a range reports the newest batch that wrote into it");
    const auto counts = written.Counts();
    Expect(counts.pieces == 1 && counts.bytes == 0x40 && counts.noted == 1, "the held bytes are counted");
}

void testTakeWaitsForTheWritingBatch() {
    GpuWritten written;
    written.Note(0x1000, 0x100, 5);
    written.Note(0x1200, 0x100, 9);
    Expect(written.Take(0x1000, 0x1000, 4).empty(), "bytes of a batch that has not completed are not taken");
    const auto first = written.Take(0x1000, 0x1000, 5);
    Expect(first.size() == 1 && first[0] == WrittenRange{0x1000, 0x1100, 5}, "bytes of a completed batch are taken");
    Expect(!written.Any(0x1000, 0x100) && written.Any(0x1200, 0x100), "taken bytes leave the set, the rest stays");
    const auto second = written.Take(0x1000, 0x1000, 9);
    Expect(second.size() == 1 && second[0] == WrittenRange{0x1200, 0x1300, 9} && written.Counts().bytes == 0, "the later batch is taken once it completes");
}

void testTakeClipsToItsWindow() {
    GpuWritten written;
    written.Note(0x1000, 0x3000, 3);
    const auto middle = written.Take(0x2000, 0x1000, 3);
    Expect(middle.size() == 1 && middle[0] == WrittenRange{0x2000, 0x3000, 3}, "a take returns the part inside its window");
    const auto rest = written.In(0, 0x10000);
    Expect(rest.size() == 2 && rest[0] == WrittenRange{0x1000, 0x2000, 3} && rest[1] == WrittenRange{0x3000, 0x4000, 3}, "the parts outside the window stay");
    Expect(written.Counts().bytes == 0x2000, "held bytes follow the split");
}

void testLaterWriteSupersedesEarlier() {
    GpuWritten written;
    written.Note(0x1000, 0x100, 2);
    written.Note(0x1080, 0x100, 6);
    const auto pieces = written.In(0x1000, 0x1000);
    Expect(pieces.size() == 2 && pieces[0] == WrittenRange{0x1000, 0x1080, 2} && pieces[1] == WrittenRange{0x1080, 0x1180, 6}, "overlapped bytes carry the later batch");
    Expect(written.Counts().bytes == 0x180, "overlapping notes do not count bytes twice");
    const auto early = written.Take(0x1000, 0x1000, 2);
    Expect(early.size() == 1 && early[0].end == 0x1080, "only the bytes whose last writer completed are taken");
}

void testAdjacentNotesOfOneBatchMerge() {
    GpuWritten written;
    written.Note(0x1000, 0x40, 4);
    written.Note(0x1040, 0x40, 4);
    written.Note(0x0fc0, 0x40, 4);
    written.Note(0x1080, 0x40, 5);
    Expect(written.Counts().pieces == 2, "adjacent ranges of one batch are one piece, another batch stays apart");
    const auto pieces = written.In(0, 0x10000);
    Expect(pieces.size() == 2 && pieces[0] == WrittenRange{0x0fc0, 0x1080, 4}, "the merged piece spans the three notes");
}

void testDiscardDropsBytesTheCpuOverwrote() {
    GpuWritten written;
    written.Note(0x1000, 0x100, 8);
    Expect(written.Discard(0x1040, 0x20) == 0x20, "a discard reports the bytes it dropped");
    const auto pieces = written.In(0x1000, 0x100);
    Expect(pieces.size() == 2 && pieces[0].end == 0x1040 && pieces[1].begin == 0x1060, "the discarded bytes are no longer GPU-written");
    Expect(written.Discard(0x2000, 0x100) == 0 && written.Counts().discardedBytes == 0x20, "a discard outside the set changes nothing");
}

}

int main() {
    testPlaneReplacement();
    testNotedBytesArePending();
    testTakeWaitsForTheWritingBatch();
    testTakeClipsToItsWindow();
    testLaterWriteSupersedesEarlier();
    testAdjacentNotesOfOneBatchMerge();
    testDiscardDropsBytesTheCpuOverwrote();
    if (failures != 0) {
        std::fprintf(stderr, "%d failure(s)\n", failures);
        return 1;
    }
    std::printf("unified GPU-written tests passed\n");
    return 0;
}
