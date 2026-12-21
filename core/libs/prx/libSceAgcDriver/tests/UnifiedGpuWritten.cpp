#include "prx/libc/include/GuestArena.hpp"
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
        const std::array ranges{DirtyRange{host.base, PageBytes}};
        Expect(core->TryNotePlaneWrites(ranges, serial) && core->Pages().StateOf(host.base) == PageState::GpuOwned, "the plane has a tracked owner");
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
        return core->PrepareHostWrite(address, size);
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
    static_cast<void>(core->ConsumeDirty());
    host.guest.fill(std::byte{});
    track(11);
    static_cast<void>(core->NoteDriverWrite(begin, count, begin, count));
    std::fill_n(host.guest.data() + middle, count, std::byte{0xa5});
    host.completed = 11;
    core->FlushGpuWrites(host.base, PageBytes);
    check(std::byte{0xa5}, "a landed driver write survives the older plane with both neighbours");
    static_cast<void>(core->ConsumeDirty());
    host.guest.fill(std::byte{});
    track(12);
    const auto waits = host.waits;
    host.bypass = true;
    Expect(!prepare(begin, count) && waits == host.waits, "the recording thread never waits on its own plane");
    host.bypass = false;
    host.failedWait = true;
    Expect(!prepare(begin, count) && core->Written().Pending(host.base, PageBytes) == 12, "a failed wait leaves all notes");
    host.failedWait = false;
    host.failedRead = true;
    Expect(!prepare(begin, count) && core->Written().Pending(host.base, PageBytes) == 12, "an unavailable mirror cannot open the plane");
    Expect(core->Pages().StateOf(host.base) == PageState::GpuOwned && host.guest[middle] == std::byte{}, "failed preparation keeps ownership");
    host.failedRead = false;
    Expect(prepare(begin, count) && host.guest == host.mirror && !core->Written().Any(host.base, PageBytes), "a successful retry opens fresh bytes");
    static_cast<void>(core->ConsumeDirty());
    const std::array partial{DirtyRange{begin, count}};
    Expect(!core->TryNotePlaneWrites(partial, 13) && !core->Written().Any(host.base, PageBytes), "a partial page leaves no speculative note");
    const std::array full{DirtyRange{host.base, PageBytes}};
    core->Pages().MarkUnchangedOpen(host.base);
    Expect(!core->TryNotePlaneWrites(full, 13) && !core->Written().Any(host.base, PageBytes), "an open page leaves no speculative note");
    static_cast<void>(core->Pages().ClearUnchangedOpen(host.base, PageBytes));
    core->Pages().MarkWatched(host.base, PageBytes, 1);
    Expect(!core->TryNotePlaneWrites(full, 13) && !core->Written().Any(host.base, PageBytes), "a watched page leaves no speculative note");
    core->Pages().ClearWatched(host.base, PageBytes);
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
    race(17, 18, true);
    race(19, 19, true);
    static_cast<void>(core->ConsumeDirty());
    std::vector<std::byte> staged(MemoryCore::WriteBackSlots * PageBytes, std::byte{0x41});
    core->SetWriteBackStaging(staged.data(), {});
    track(24);
    host.completed = 24;
    host.failedRead = true;
    core->FlushGpuWrites(host.base, PageBytes);
    host.failedRead = false;
    const auto copies = core->TakeWriteBacks(24);
    Expect(copies.size() == 1 && copies.front().page == host.base, "the original plane has staged bytes");
    track(24);
    host.mirror.fill(std::byte{0xca});
    Expect(prepare(begin, count) && host.guest == host.mirror && !core->Written().Any(host.base, PageBytes),
           "a replacement invalidates the older staged copy even at the same serial");
    core->SetWriteBackStaging(nullptr, {});
    core->Unregister(host.base, PageBytes);
    core->SetHost(nullptr);
}

void testPlaneProtection() {
    struct Host final : MemoryHost {
        alignas(PageBytes) std::array<std::byte, 2 * PageBytes> guest{};
        const std::uint64_t base = reinterpret_cast<std::uintptr_t>(guest.data());
        std::uint64_t Completed() override { return 0; }
        bool WaitFor(std::uint64_t) override { return false; }
        bool ReadMirror(std::uint64_t, std::span<std::byte>) override { return false; }
        std::byte* View(std::uint64_t address, std::size_t bytes) override {
            if (address < base || address - base > guest.size() || bytes > guest.size() - (address - base)) return nullptr;
            return guest.data() + (address - base);
        }
        void Upload(std::uint64_t, std::uint64_t) override {}
        bool Bypass() override { return false; }
    } host;
    static std::array<Protection, 2> actual;
    static std::uint64_t start;
    static bool failSecond;
    start = host.base;
    actual.fill(Protection::ReadWrite);
    failSecond = false;
    auto core = std::make_unique<MemoryCore>();
    core->Protection().Track([](std::uintptr_t address, std::size_t bytes, std::uint32_t protection, bool* held) {
        *held = false;
        const auto next = static_cast<Protection>(protection);
        for (auto at = address; at < address + bytes; at += PageBytes) {
            const auto index = (at - start) / PageBytes;
            if (index >= actual.size()) return false;
            actual[index] = next;
            if (index == 1 && failSecond && next == Protection::NoAccess) return false;
        }
        return true;
    });
    core->SetHost(&host);
    core->Register(start, 2 * PageBytes);
    static_cast<void>(core->ConsumeDirty());
    const auto second = start + PageBytes;
    const std::array planes{DirtyRange{start, PageBytes}, DirtyRange{second, PageBytes}};
    const auto unchanged = [&] {
        return !core->Written().Any(start, 2 * PageBytes) && core->Pages().StateOf(start) == PageState::CpuClean &&
               core->Pages().StateOf(second) == PageState::CpuDirty &&
               actual == std::array{Protection::ReadOnly, Protection::ReadWrite};
    };
    Expect(core->PrepareHostWrite(second, PageBytes) && unchanged(), "mixed clean and dirty protection is established");
    core->Protection().NeverArm(second, PageBytes);
    Expect(!core->TryNotePlaneWrites(planes, 20) && unchanged(), "an excluded second plane prevents either take");
    core->Protection().AllowArm(second, PageBytes);
    failSecond = true;
    Expect(!core->TryNotePlaneWrites(planes, 21) && unchanged(), "partial protection failure restores both prior states and protections");
    failSecond = false;
    Expect(core->TryNotePlaneWrites(planes, 22) && actual == std::array{Protection::NoAccess, Protection::NoAccess},
           "a successful retry protects both planes");
    core->Protection().NeverArm(second, PageBytes);
    Expect(!core->TryNotePlaneWrites(planes, 23) && core->Written().Pending(start, PageBytes) == 22 &&
           core->Written().Pending(second, PageBytes) == 22, "an already owned excluded page preserves its previous writer");
    core->Protection().AllowArm(second, PageBytes);
    core->Unregister(start, 2 * PageBytes);
    core->SetHost(nullptr);
}

void testHostGateRefusal() {
    auto block = std::make_unique<std::byte[]>(16);
    static bool gated = false;
    static bool notified = false;
    GuestArena::GuestArenaSetGpuHostWriteGate_nid_no_patch([](std::uintptr_t, std::size_t) {
        gated = true;
        return false;
    });
    GuestArena::GuestArenaSetHostWriteHook_nid_no_patch([](std::uintptr_t, std::size_t) { notified = true; });
    {
        const GuestArena::HostWrite open(block.get(), 16);
        Expect(gated && !open.Open() && !notified, "a declined plane write stops before exposing the destination");
    }
    GuestArena::GuestArenaSetHostWriteHook_nid_no_patch(nullptr);
    GuestArena::GuestArenaSetGpuHostWriteGate_nid_no_patch(nullptr);
}

void testWholePlaneOwnership() {
    PageTable pages;
    constexpr std::uint64_t base = 0x40000000u;
    static_cast<void>(pages.Register(base, 2 * PageBytes));
    std::vector<ProtectionChange> changes;
    static_cast<void>(pages.ConsumeDirty(changes));
    bool armed = false;
    const auto arm = [&](std::span<const ProtectionChange> prior) {
        armed = prior.size() == 1 && prior.front() == ProtectionChange{base, 2 * PageBytes, Protection::ReadOnly};
        return armed;
    };
    const std::array ranges{DirtyRange{base, PageBytes}, DirtyRange{base + PageBytes, PageBytes}};
    pages.MarkUnchangedOpen(base + PageBytes);
    Expect(!pages.TryOwnPlanes(ranges, arm) && !armed && pages.StateOf(base) == PageState::CpuClean, "second plane refusal leaves the first untouched");
    static_cast<void>(pages.ClearUnchangedOpen(base + PageBytes, PageBytes));
    Expect(pages.TryOwnPlanes(ranges, arm) && armed && pages.StateOf(base) == PageState::GpuOwned &&
           pages.StateOf(base + PageBytes) == PageState::GpuOwned, "both eligible planes move to GPU ownership");
}

void testHostSettleScope() {
    GpuWritten written;
    written.Note(0x1000, 0x100, 5, WritePolicy::SettleBeforeHostWrite);
    const auto snapshot = written.Capture(5);
    written.Note(0x1100, 0x100, 5, WritePolicy::SettleBeforeHostWrite);
    Expect(!written.TakeForRead(0x1000, 0x200, snapshot), "a merged same-serial plane is newer than the read");
    written.Discard(0x1100, 0x100);
    const auto packet = written.Note(0x1040, 0x20, 5);
    Expect(written.NeedsHostSettle(0x1000, 0x40) && written.NeedsHostSettle(0x1060, 0xa0) &&
           !written.NeedsHostSettle(0x1040, 0x20), "only the two surviving plane spans require settlement");
    Expect(!written.TakeForRead(0x1000, 0x40, snapshot), "a split plane keeps its newer merged note");
    Expect(written.TakeNoted(0x1040, 0x20, packet) == 0x20, "same-batch packet keeps its own sequence");
    written.Note(0x2000, 0x40, 8, WritePolicy::SettleBeforeHostWrite);
    written.Note(0x2000, 0x40, 9);
    Expect(!written.NeedsHostSettle(0x2000, 0x40) && written.Pending(0x2000, 0x40) == 9, "exact replacement resets the host policy");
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

void testNoteReportsEarlierWrite() {
    GpuWritten written;
    bool earlier = true;
    written.Note(0x1000, 0x100, 1, WritePolicy::Normal, &earlier);
    Expect(!earlier, "first write reports no earlier write");
    earlier = false;
    written.Note(0x1000, 0x100, 2, WritePolicy::Normal, &earlier);
    Expect(earlier, "exact repeat reports earlier write");
    earlier = false;
    written.Note(0x1080, 0x200, 3, WritePolicy::Normal, &earlier);
    Expect(earlier, "partial overlap reports earlier write");
    earlier = true;
    written.Note(0x2000, 0x100, 4, WritePolicy::Normal, &earlier);
    Expect(!earlier, "disjoint write reports no earlier write");
    written.Take(0x1000, 0x300, 3);
    earlier = true;
    written.Note(0x1000, 0x100, 5, WritePolicy::Normal, &earlier);
    Expect(!earlier, "write after take reports no earlier write");
}

void testLockFreePieceWriteFastPath() {
    struct SplitHost final : MemoryHost {
        alignas(PageBytes) std::array<std::byte, PageBytes * 3> guest{};
        const std::uint64_t base = reinterpret_cast<std::uintptr_t>(guest.data());
        std::uint64_t viewedPiecesCalls = 0;

        std::uint64_t Completed() override { return 0; }
        bool WaitFor(std::uint64_t) override { return true; }
        bool ReadMirror(std::uint64_t, std::span<std::byte>) override { return true; }
        std::byte* View(std::uint64_t address, std::size_t bytes) override {
            if (address < base || address + bytes > base + guest.size()) return nullptr;
            if (address < base + PageBytes && address + bytes > base + PageBytes) return nullptr;
            return guest.data() + (address - base);
        }
        std::vector<DirtyRange> ViewedPieces(std::uint64_t address, std::uint64_t size) override {
            ++viewedPiecesCalls;
            std::vector<DirtyRange> out;
            const auto split = base + PageBytes;
            const auto end = address + size;
            if (address < split) out.push_back({address, std::min(end, split) - address});
            if (end > split) out.push_back({std::max(address, split), end - std::max(address, split)});
            return out;
        }
        bool FullyViewed(std::uint64_t address, std::uint64_t size) override {
            return address >= base && address + size <= base + guest.size();
        }
        void Upload(std::uint64_t, std::uint64_t) override {}
        bool Bypass() override { return false; }
    };

    SplitHost host;
    auto core = std::make_unique<MemoryCore>();
    core->Protection().Track([](std::uintptr_t, std::size_t, std::uint32_t, bool* held) {
        *held = false;
        return true;
    });
    core->SetHost(&host);
    core->Register(host.base, PageBytes * 3);
    static_cast<void>(core->ConsumeDirty());
    core->MarkGpuOwned(host.base, PageBytes * 3);

    const auto start = host.base + 0x200u;
    const auto span = PageBytes * 2u;
    const auto first = core->NoteGpuWrite(start, span, 1);
    Expect(!first.hadEarlierWrite, "first multi-view quiet write has no earlier write");
    Expect(host.viewedPiecesCalls == 0u, "lock-free quiet piece write skips ViewedPieces allocation");
    Expect(first.open.size() == 2u && first.open[0] == DirtyRange{start, PageBytes - 0x200u} && first.open[1] == DirtyRange{host.base + PageBytes * 2u, 0x200u}, "multi-view quiet write splits edge open ranges accurately");
    Expect(first.owned.size() == 1u && first.owned[0] == DirtyRange{host.base + PageBytes, PageBytes}, "multi-view quiet write owns middle whole page");

    const auto second = core->NoteGpuWrite(start, span, 2);
    Expect(second.hadEarlierWrite, "second multi-view quiet write reports earlier write");
    Expect(host.viewedPiecesCalls == 0u, "repeat multi-view quiet write still avoids ViewedPieces");
    Expect(core->Counts().pieceWrites >= 2u && core->Counts().quietOwnedTakes >= 2u, "piece write fast path tallies pieceWrites and quietOwnedTakes");

    core->Unregister(host.base, PageBytes * 3);
    core->SetHost(nullptr);
}

}

int main() {
    testPlaneProtection();
    testHostGateRefusal();
    testWholePlaneOwnership();
    testHostSettleScope();
    testPlaneReplacement();
    testNotedBytesArePending();
    testTakeWaitsForTheWritingBatch();
    testTakeClipsToItsWindow();
    testLaterWriteSupersedesEarlier();
    testAdjacentNotesOfOneBatchMerge();
    testDiscardDropsBytesTheCpuOverwrote();
    testNoteReportsEarlierWrite();
    testLockFreePieceWriteFastPath();
    if (failures != 0) {
        std::fprintf(stderr, "%d failure(s)\n", failures);
        return 1;
    }
    std::printf("unified GPU-written tests passed\n");
    return 0;
}
