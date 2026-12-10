#include "prx/libSceAgcDriver/Unified/include/PageTable.hpp"
#include "prx/libSceAgcDriver/Unified/include/StreamMemory.hpp"
#include <algorithm>
#include <array>
#include <cstdint>
#include <cstdio>
#include <cstring>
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

constexpr std::uint64_t Base = 0x200000000ull;
constexpr std::uint64_t Half = StreamRegionBytes;

void writeFrame(PageTable& table, std::uint64_t address) {
    table.AdvanceFrame();
    std::vector<ProtectionChange> changes;
    static_cast<void>(table.HandleWrite(address, changes));
    changes.clear();
    static_cast<void>(table.ConsumeDirty(changes));
}

std::vector<ProtectionChange> promoteAfterWrites(PageTable& table, std::uint64_t address, int frames) {
    std::vector<ProtectionChange> last;
    for (int frame = 0; frame < frames; ++frame) {
        writeFrame(table, address);
        last = table.PromoteStream();
    }
    return last;
}

bool hasEvent(const std::vector<StreamEvent>& events, std::uint64_t region, StreamReason reason, bool stream) {
    return std::ranges::any_of(events, [&](const StreamEvent& event) { return event.region == region && event.reason == reason && event.stream == stream; });
}

void testRegionWrittenInSixOfEightFramesBecomesStream() {
    PageTable table;
    table.SetStreamMemory(true);
    static_cast<void>(table.Register(Base, 2 * Half));
    std::vector<ProtectionChange> changes;
    static_cast<void>(table.ConsumeDirty(changes));
    for (int frame = 0; frame < 5; ++frame) {
        writeFrame(table, Base + 0x40);
        static_cast<void>(table.PromoteStream());
        Expect(!table.StreamIn(Base, 4), "a region written in fewer than six frames is not stream memory");
    }
    writeFrame(table, Base + 0x40);
    const auto opened = table.PromoteStream();
    Expect(table.StreamIn(Base, 4) && table.AnyStream(), "the sixth written frame makes the region stream memory");
    Expect(!table.StreamIn(Base + Half, 4), "the other half of the page table region is not stream memory");
    const auto regions = table.StreamRegions();
    Expect(regions.size() == 1u && regions[0] == DirtyRange{Base, Half}, "the stream region is the written 2 MiB");
    Expect(!opened.empty() && std::ranges::all_of(opened, [](const ProtectionChange& change) { return change.protection == Protection::ReadWrite && change.address >= Base && change.address + change.size <= Base + Half; }), "promotion opens the clean pages of the region read-write");
    Expect(table.StateOf(Base + 100 * PageBytes) == PageState::CpuDirty, "every page of a stream region stays CPU-dirty");
    Expect(hasEvent(table.TakeStreamEvents(), Base, StreamReason::Promoted, true), "the promotion is reported");
}

void testSkippedFramesKeepARegionOut() {
    PageTable table;
    table.SetStreamMemory(true);
    static_cast<void>(table.Register(Base, Half));
    std::vector<ProtectionChange> changes;
    static_cast<void>(table.ConsumeDirty(changes));
    for (int frame = 0; frame < 16; ++frame) {
        if (frame % 2 == 0) {
            writeFrame(table, Base);
        } else {
            table.AdvanceFrame();
        }
        static_cast<void>(table.PromoteStream());
    }
    Expect(!table.AnyStream(), "a region written every other frame is never stream memory");
}

void testStreamPagesAreLeftOutOfConsumes() {
    PageTable table;
    table.SetStreamMemory(true);
    static_cast<void>(table.Register(Base, 2 * Half));
    std::vector<ProtectionChange> changes;
    static_cast<void>(table.ConsumeDirty(changes));
    static_cast<void>(promoteAfterWrites(table, Base, 6));
    Expect(table.AnyStream(), "the region was promoted");
    const auto faultsBefore = table.Counts().writeFaults;
    changes.clear();
    Expect(table.HandleWrite(Base + 7 * PageBytes, changes) && changes.empty(), "a CPU write to stream memory needs no protection change");
    Expect(table.Counts().writeFaults == faultsBefore, "a CPU write to stream memory is not a fault");
    changes.clear();
    static_cast<void>(table.HandleWrite(Base + Half + PageBytes, changes));
    changes.clear();
    const auto ranges = table.ConsumeDirty(changes);
    Expect(ranges.size() == 1u && ranges[0] == DirtyRange{Base + Half + PageBytes, PageBytes}, "the global consume takes only the tracked page");
    const std::array spans{std::pair<std::uint64_t, std::uint64_t>{Base, Half}};
    changes.clear();
    Expect(table.ConsumeDirtyIn(spans, changes).empty() && changes.empty(), "a ranged consume over stream memory takes nothing");
    Expect(!table.QuietIn(Base, 64) && !table.CleanIn(Base, 64), "stream memory is never reported quiet or clean");
}

void testGpuWriteDemotesForGood() {
    PageTable table;
    table.SetStreamMemory(true);
    static_cast<void>(table.Register(Base, Half));
    std::vector<ProtectionChange> changes;
    static_cast<void>(table.ConsumeDirty(changes));
    static_cast<void>(promoteAfterWrites(table, Base, 6));
    static_cast<void>(table.TakeStreamEvents());
    Expect(table.AnyStream(), "the region was promoted");
    StreamProgram() = 0x1234;
    table.NoteGpuWritten(Base + 3 * PageBytes, 256);
    StreamProgram() = 0;
    Expect(!table.StreamIn(Base, Half) && !table.AnyStream(), "a GPU write demotes the region at once");
    Expect(table.StreamDemotedPending(), "the demoted region waits for a consume");
    const auto demoted = table.TakeStreamDemoted();
    Expect(demoted.size() == 1u && demoted[0] == DirtyRange{Base, Half}, "the whole region is handed back to be consumed");
    const auto events = table.TakeStreamEvents();
    Expect(events.size() == 1u && events[0].reason == StreamReason::GpuWrite && events[0].program == 0x1234 && events[0].stream, "the demotion names its reason and program");
    changes.clear();
    const auto ranges = table.ConsumeDirty(changes);
    Expect(!ranges.empty() && ranges.front().address == Base, "the demoted pages are consumed again");
    static_cast<void>(promoteAfterWrites(table, Base, 10));
    Expect(!table.AnyStream(), "a demoted region is never promoted again");
}

void testGpuOwnedPageDemotes() {
    PageTable table;
    table.SetStreamMemory(true);
    static_cast<void>(table.Register(Base, Half));
    std::vector<ProtectionChange> changes;
    static_cast<void>(table.ConsumeDirty(changes));
    static_cast<void>(promoteAfterWrites(table, Base, 6));
    static_cast<void>(table.MarkGpuOwned(Base + Half - PageBytes, PageBytes));
    Expect(!table.AnyStream(), "a page taken by the GPU demotes the region");
    Expect(hasEvent(table.TakeStreamEvents(), Base, StreamReason::GpuOwned, true), "the GPU-owned demotion is reported");
}

void testUnresolvedReadDemotes() {
    PageTable table;
    table.SetStreamMemory(true);
    static_cast<void>(table.Register(Base, Half));
    std::vector<ProtectionChange> changes;
    static_cast<void>(table.ConsumeDirty(changes));
    static_cast<void>(promoteAfterWrites(table, Base, 6));
    static_cast<void>(table.TakeStreamEvents());
    {
        const StreamMemory::ProgramScope scope(0xbeef);
        table.DemoteStream(Base + 0x1000, 64, StreamReason::ComputedAddress);
    }
    Expect(StreamProgram() == 0u, "the program scope restores the previous program");
    Expect(!table.AnyStream(), "a read through a computed address demotes the region");
    const auto events = table.TakeStreamEvents();
    Expect(events.size() == 1u && events[0].reason == StreamReason::ComputedAddress && events[0].program == 0xbeef, "the unresolved read is reported with its program");
    static_cast<void>(promoteAfterWrites(table, Base, 10));
    Expect(!table.AnyStream(), "an unresolved read keeps the region out for good");
}

void testCandidateWithGpuWritesIsRefused() {
    PageTable table;
    table.SetStreamMemory(true);
    static_cast<void>(table.Register(Base, Half));
    std::vector<ProtectionChange> changes;
    static_cast<void>(table.ConsumeDirty(changes));
    for (int frame = 0; frame < 5; ++frame) {
        writeFrame(table, Base);
        static_cast<void>(table.PromoteStream());
    }
    table.NoteGpuWritten(Base + 9 * PageBytes, 16);
    writeFrame(table, Base);
    static_cast<void>(table.PromoteStream());
    Expect(!table.AnyStream(), "a region the GPU wrote is never promoted");
    static_cast<void>(promoteAfterWrites(table, Base, 8));
    Expect(!table.AnyStream(), "the GPU-written region stays out");
}

void testBlockedCandidateIsCounted() {
    PageTable table;
    table.SetStreamMemory(true);
    static_cast<void>(table.Register(Base, Half));
    std::vector<ProtectionChange> changes;
    static_cast<void>(table.ConsumeDirty(changes));
    for (int frame = 0; frame < 6; ++frame) writeFrame(table, Base);
    Expect(table.AnyStreamOrCandidate() && table.StreamOrCandidateIn(Base, 8) && !table.StreamIn(Base, 8), "a region written in six frames is a candidate before the promotion");
    table.DemoteStream(Base, 8, StreamReason::BufferRead);
    Expect(table.StreamBlockedCandidates() == 1u && !table.AnyStreamOrCandidate(), "an unresolved read refuses the candidate");
    Expect(hasEvent(table.TakeStreamEvents(), Base, StreamReason::BufferRead, false), "the refusal is reported as a candidate refusal");
    static_cast<void>(table.PromoteStream());
    Expect(!table.AnyStream(), "a refused candidate is not promoted");
}

void testCensusOnlyChangesNothing() {
    PageTable table;
    table.SetStreamMemory(true, false);
    static_cast<void>(table.Register(Base, Half));
    std::vector<ProtectionChange> changes;
    static_cast<void>(table.ConsumeDirty(changes));
    const auto opened = promoteAfterWrites(table, Base, 6);
    Expect(opened.empty() && !table.AnyStream(), "the census never promotes");
    Expect(hasEvent(table.TakeStreamEvents(), Base, StreamReason::Promoted, false), "the census reports the eligible region");
    changes.clear();
    static_cast<void>(table.HandleWrite(Base, changes));
    changes.clear();
    Expect(!table.ConsumeDirty(changes).empty(), "census memory is still consumed");
}

void testOffChangesNothing() {
    PageTable table;
    static_cast<void>(table.Register(Base, Half));
    std::vector<ProtectionChange> changes;
    static_cast<void>(table.ConsumeDirty(changes));
    Expect(promoteAfterWrites(table, Base, 8).empty() && !table.AnyStreamOrCandidate(), "with the switch off nothing is classified");
    Expect(table.TakeStreamEvents().empty(), "with the switch off nothing is reported");
}

void testPointersIntoStreamMemoryAreFound() {
    PageTable table;
    table.SetStreamMemory(true);
    static_cast<void>(table.Register(Base, 2 * Half));
    std::vector<ProtectionChange> changes;
    static_cast<void>(table.ConsumeDirty(changes));
    static_cast<void>(promoteAfterWrites(table, Base, 6));
    const auto pointer = Base + 0x340;
    std::vector<std::uint64_t> found;
    const std::array<std::uint32_t, 4> plain{0x11u, static_cast<std::uint32_t>(pointer), static_cast<std::uint32_t>(pointer >> 32u), 0x22u};
    StreamMemory::PointedRegions(table, std::span<const std::uint32_t>(plain), found);
    Expect(found.size() == 1u && found[0] == Base, "a 64-bit pointer into stream memory is found");
    found.clear();
    const std::array<std::uint32_t, 2> descriptor{static_cast<std::uint32_t>(pointer), static_cast<std::uint32_t>(pointer >> 32u) | (16u << 16u)};
    StreamMemory::PointedRegions(table, std::span<const std::uint32_t>(descriptor), found);
    Expect(found.size() == 1u && found[0] == Base, "a buffer descriptor base into stream memory is found");
    found.clear();
    const auto other = Base + Half + 0x10;
    const std::array<std::uint32_t, 2> outside{static_cast<std::uint32_t>(other), static_cast<std::uint32_t>(other >> 32u)};
    StreamMemory::PointedRegions(table, std::span<const std::uint32_t>(outside), found);
    Expect(found.empty(), "a pointer into tracked memory is not a stream pointer");
    std::array<std::byte, 64> bytes{};
    std::memcpy(bytes.data() + 20, &pointer, sizeof(pointer));
    StreamMemory::PointedRegions(table, std::span<const std::byte>(bytes), found);
    Expect(found.size() == 1u, "a pointer stored at a 4-byte offset in guest bytes is found");
}

void testServeDecisions() {
    PageTable table;
    table.SetStreamMemory(true);
    static_cast<void>(table.Register(Base, 2 * Half));
    std::vector<ProtectionChange> changes;
    static_cast<void>(table.ConsumeDirty(changes));
    static_cast<void>(promoteAfterWrites(table, Base, 6));
    Expect(StreamMemory::ServeRead(table, Base + 0x100, 0x400) == StreamMemory::Serve::Copy, "a small stream read is served as a copy");
    Expect(StreamMemory::ServeRead(table, Base, StreamMemory::CopyLimitBytes + 1u) == StreamMemory::Serve::Demote, "a stream read past the copy limit demotes");
    Expect(StreamMemory::ServeRead(table, Base + Half, 0x400) == StreamMemory::Serve::Tracked, "a tracked read stays tracked");
    Expect(StreamMemory::ServeRead(table, Base + Half - 0x10, 0x20) == StreamMemory::Serve::Copy, "a read across the region edge is served as a copy");
    const std::array spans{std::pair<std::uint64_t, std::uint64_t>{Base + 0x1000, 0x100}};
    Expect(StreamMemory::Covered(spans, Base + 0x1010, 0x20), "a read inside a resolved span is covered");
    Expect(!StreamMemory::Covered(spans, Base + 0x10f0, 0x20), "a read past a resolved span is not covered");
}

void testCopiesComeFromGuestBytes() {
    const auto storage = std::make_unique<std::byte[]>(static_cast<std::size_t>(3 * Half));
    const auto address = (reinterpret_cast<std::uintptr_t>(storage.get()) + Half - 1u) & ~static_cast<std::uintptr_t>(Half - 1u);
    auto* guest = reinterpret_cast<std::byte*>(address);
    PageTable table;
    table.SetStreamMemory(true);
    static_cast<void>(table.Register(address, Half));
    std::vector<ProtectionChange> changes;
    static_cast<void>(table.ConsumeDirty(changes));
    for (std::uint32_t frame = 0; frame < 6; ++frame) {
        std::memcpy(guest + 0x80, &frame, sizeof(frame));
        writeFrame(table, address + 0x80);
        static_cast<void>(table.PromoteStream());
    }
    Expect(table.StreamIn(address, 4), "the guest region became stream memory");
    const std::uint32_t latest = 0xcafe;
    std::memcpy(guest + 0x80, &latest, sizeof(latest));
    changes.clear();
    Expect(table.ConsumeDirty(changes).empty(), "the latest write is not consumed into the mirror");
    Expect(StreamMemory::ServeRead(table, address + 0x80, sizeof(latest)) == StreamMemory::Serve::Copy, "the read of the latest write is served as a copy");
    std::uint32_t copied = 0;
    std::memcpy(&copied, reinterpret_cast<const void*>(address + 0x80), sizeof(copied));
    Expect(copied == latest, "the copy holds the guest bytes of the latest write");
}

void testFinalRefusal() {
    PageTable table;
    table.SetStreamMemory(true);
    table.SetStreamFinalRefusal(true);
    static_cast<void>(table.Register(Base, 2 * Half));
    std::vector<ProtectionChange> changes;
    static_cast<void>(table.ConsumeDirty(changes));
    for (int i = 0; i < 6; ++i) writeFrame(table, Base);
    Expect(table.AnyStreamOrCandidate(), "final refusal: first candidate created");
    table.AdvanceFrame();
    table.AdvanceFrame();
    static_cast<void>(table.PromoteStream());
    Expect(!table.AnyStreamOrCandidate() && table.StreamCounts().droppedStale == 1u, "final refusal: first stale drop clears candidate");
    for (int i = 0; i < 6; ++i) writeFrame(table, Base);
    Expect(table.AnyStreamOrCandidate() && table.StreamCounts().candidatesRecreated == 1u, "final refusal: second candidate allowed");
    table.AdvanceFrame();
    table.AdvanceFrame();
    static_cast<void>(table.PromoteStream());
    Expect(!table.AnyStreamOrCandidate() && table.StreamCounts().droppedStale == 2u, "final refusal: second stale drop blocks candidate");
    for (int i = 0; i < 6; ++i) writeFrame(table, Base);
    Expect(!table.AnyStreamOrCandidate() && table.StreamCounts().candidatesRecreated == 1u, "final refusal: blocked half does not become a candidate again");
    table.DemoteStream(Base, Half, StreamReason::Unmapped);
    for (int i = 0; i < 6; ++i) writeFrame(table, Base);
    Expect(table.AnyStreamOrCandidate(), "final refusal: unmap clears final refusal");

    PageTable offTable;
    offTable.SetStreamMemory(true);
    offTable.SetStreamFinalRefusal(false);
    static_cast<void>(offTable.Register(Base, 2 * Half));
    static_cast<void>(offTable.ConsumeDirty(changes));
    for (int round = 0; round < 3; ++round) {
        for (int i = 0; i < 6; ++i) writeFrame(offTable, Base);
        Expect(offTable.AnyStreamOrCandidate(), "final refusal off: candidate created in round");
        offTable.AdvanceFrame();
        offTable.AdvanceFrame();
        static_cast<void>(offTable.PromoteStream());
    }
}

void testWindowShrinksAndGateCloses() {
    PageTable table;
    table.SetStreamMemory(true);
    const auto farBase = Base + 16 * Half;
    static_cast<void>(table.Register(Base, Half));
    static_cast<void>(table.Register(farBase, Half));
    std::vector<ProtectionChange> changes;
    static_cast<void>(table.ConsumeDirty(changes));
    for (int i = 0; i < 6; ++i) {
        table.AdvanceFrame();
        std::vector<ProtectionChange> step;
        static_cast<void>(table.HandleWrite(Base, step));
        static_cast<void>(table.HandleWrite(farBase, step));
        static_cast<void>(table.ConsumeDirty(step));
    }
    const auto [wideLow, wideHigh] = table.StreamWindow();
    Expect(wideLow == Base && wideHigh == farBase + Half, "window: covers both distant candidates");
    table.DemoteStream(farBase, Half, StreamReason::TableRead);
    const auto [shrunkLow, shrunkHigh] = table.StreamWindow();
    Expect(shrunkLow == Base && shrunkHigh == Base + Half, "window: shrinks after far candidate is refused");
    table.DemoteStream(Base, Half, StreamReason::TableRead);
    const auto [emptyLow, emptyHigh] = table.StreamWindow();
    Expect(!table.AnyStreamOrCandidate() && emptyLow >= emptyHigh, "window: gate closes after all candidates are refused");
    std::vector<std::uint64_t> found;
    const std::array<std::uint32_t, 4> words{static_cast<std::uint32_t>(Base), static_cast<std::uint32_t>(Base >> 32u), 0u, 0u};
    StreamMemory::PointedRegions(table, words, found);
    Expect(found.empty(), "window: PointedRegions skips checks when gate is closed");
}

void testIdleStreamRegionDemotesAfterQuietFrames() {
    PageTable table;
    table.SetStreamMemory(true);
    table.SetStreamIdleDemote(true);
    static_cast<void>(table.Register(Base, Half));
    std::vector<ProtectionChange> changes;
    static_cast<void>(table.ConsumeDirty(changes));
    static_cast<void>(promoteAfterWrites(table, Base, 6));
    static_cast<void>(table.TakeStreamEvents());
    Expect(table.AnyStream(), "idle: region promoted");

    for (std::uint32_t frame = 0; frame + 1u < PageTable::StreamIdleFrames; ++frame) {
        table.AdvanceFrame();
        static_cast<void>(table.PromoteStream());
    }
    Expect(table.AnyStream(), "idle: region stays promoted before StreamIdleFrames");

    table.NoteStreamCopy(Base + 0x100, PageTable::StreamIdleMinBytes);
    table.AdvanceFrame();
    static_cast<void>(table.PromoteStream());
    Expect(table.AnyStream(), "idle: active NoteStreamCopy >= StreamIdleMinBytes resets idle timer");

    for (std::uint32_t frame = 0; frame < PageTable::StreamIdleFrames; ++frame) {
        table.NoteStreamCopy(Base + 0x100, 64);
        table.AdvanceFrame();
        static_cast<void>(table.PromoteStream());
    }
    Expect(!table.AnyStream() && !table.AnyStreamOrCandidate(), "idle: region demotes after StreamIdleFrames when copied bytes stay below floor");
    const auto [low, high] = table.StreamWindow();
    Expect(low >= high, "idle: StreamWindow collapses after idle demotion");
    Expect(table.StreamDemotedPending(), "idle: demoted region waits for consume");
    static_cast<void>(table.TakeStreamDemoted());
    Expect(hasEvent(table.TakeStreamEvents(), Base, StreamReason::Idle, true), "idle: demotion reports StreamReason::Idle");

    static_cast<void>(promoteAfterWrites(table, Base, 8));
    Expect(!table.AnyStreamOrCandidate(), "idle: demoted region stays blocked until unmap");
    static_cast<void>(table.Unregister(Base, Half));
    static_cast<void>(table.Register(Base, Half));
    static_cast<void>(table.ConsumeDirty(changes));
    static_cast<void>(promoteAfterWrites(table, Base, 6));
    Expect(table.AnyStream(), "idle: unmap clears idle block");

    table.SetStreamIdleDemote(false);
    for (std::uint32_t frame = 0; frame < PageTable::StreamIdleFrames + 4u; ++frame) {
        table.AdvanceFrame();
        static_cast<void>(table.PromoteStream());
    }
    Expect(table.AnyStream(), "idle: disabled idle demote keeps region active");
}

}

int main() {
    testRegionWrittenInSixOfEightFramesBecomesStream();
    testSkippedFramesKeepARegionOut();
    testStreamPagesAreLeftOutOfConsumes();
    testGpuWriteDemotesForGood();
    testGpuOwnedPageDemotes();
    testUnresolvedReadDemotes();
    testCandidateWithGpuWritesIsRefused();
    testBlockedCandidateIsCounted();
    testCensusOnlyChangesNothing();
    testOffChangesNothing();
    testPointersIntoStreamMemoryAreFound();
    testServeDecisions();
    testCopiesComeFromGuestBytes();
    testFinalRefusal();
    testWindowShrinksAndGateCloses();
    testIdleStreamRegionDemotesAfterQuietFrames();
    if (failures != 0) {
        std::fprintf(stderr, "%d failures\n", failures);
        return 1;
    }
    std::printf("unified stream memory tests passed\n");
    return 0;
}
