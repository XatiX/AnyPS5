#include "prx/libSceAgcDriver/Unified/include/PageTable.hpp"
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <map>
#include <thread>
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

void testRegisteredPagesUploadOnceThenArm() {
    PageTable table;
    static_cast<void>(table.Register(Base, 3 * PageBytes));
    Expect(table.StateOf(Base) == PageState::CpuDirty && table.DirtyPages() == 3, "registered pages start dirty and listed");
    Expect(table.RegionDirty(Base), "the region of a dirty page is flagged");
    std::vector<ProtectionChange> changes;
    const auto ranges = table.ConsumeDirty(changes);
    Expect(ranges.size() == 1 && ranges[0] == DirtyRange{Base, 3 * PageBytes}, "adjacent dirty pages upload as one range");
    Expect(changes.size() == 1 && changes[0] == ProtectionChange{Base, 3 * PageBytes, Protection::ReadOnly}, "consumed pages are armed read-only in one run");
    Expect(table.StateOf(Base + PageBytes) == PageState::CpuClean && table.DirtyPages() == 0 && !table.RegionDirty(Base), "consumed pages are clean and the region flag clears");
    changes.clear();
    Expect(table.ConsumeDirty(changes).empty() && changes.empty(), "nothing is uploaded twice");
}

void testWriteFaultOpensOnePage() {
    PageTable table;
    static_cast<void>(table.Register(Base, 8 * PageBytes));
    std::vector<ProtectionChange> changes;
    static_cast<void>(table.ConsumeDirty(changes));
    changes.clear();
    Expect(table.HandleWrite(Base + 2 * PageBytes + 0x10, changes), "a write to a clean page is handled");
    Expect(changes.size() == 1 && changes[0] == ProtectionChange{Base + 2 * PageBytes, PageBytes, Protection::ReadWrite}, "only the written page opens");
    changes.clear();
    Expect(table.HandleWrite(Base + 2 * PageBytes + 0x20, changes) && changes.empty(), "a second write to an open page needs no change");
    Expect(!table.HandleWrite(Base + 64 * PageBytes, changes), "a write outside tracked memory is not handled");
    Expect(table.Counts().writeFaults == 1, "one write fault counted");
}

void testGapsMergeOnlyOverCpuPages() {
    PageTable table;
    static_cast<void>(table.Register(Base, 16 * PageBytes));
    std::vector<ProtectionChange> changes;
    static_cast<void>(table.ConsumeDirty(changes));
    static_cast<void>(table.MarkGpuOwned(Base + 9 * PageBytes, PageBytes));
    changes.clear();
    for (const std::uint64_t page : {0ull, 3ull, 8ull, 10ull}) static_cast<void>(table.HandleWrite(Base + page * PageBytes, changes));
    changes.clear();
    const auto ranges = table.ConsumeDirty(changes);
    Expect(ranges.size() == 3, "a gap of two clean pages merges, a gap of four does not, a GPU-owned page splits");
    if (ranges.size() == 3) {
        Expect(ranges[0] == DirtyRange{Base, 4 * PageBytes}, "pages 0 and 3 merge over the clean gap");
        Expect(ranges[1] == DirtyRange{Base + 8 * PageBytes, PageBytes}, "page 8 stands alone");
        Expect(ranges[2] == DirtyRange{Base + 10 * PageBytes, PageBytes}, "page 10 is not merged over the GPU-owned page 9");
    }
}

void testBusyPagesStayOpen() {
    PageTable table;
    static_cast<void>(table.Register(Base, PageBytes));
    std::vector<ProtectionChange> changes;
    static_cast<void>(table.ConsumeDirty(changes));
    changes.clear();
    static_cast<void>(table.HandleWrite(Base, changes));
    changes.clear();
    static_cast<void>(table.ConsumeDirty(changes));
    Expect(table.StateOf(Base) == PageState::CpuClean, "a page dirty in two consumes in a row is armed again");
    changes.clear();
    static_cast<void>(table.HandleWrite(Base, changes));
    changes.clear();
    const auto third = table.ConsumeDirty(changes);
    Expect(third.size() == 1 && changes.empty() && table.StateOf(Base) == PageState::CpuDirty, "a page dirty in three consumes in a row stays open");
    Expect(table.Counts().keptBusy == 1, "one page kept busy");
    for (int round = 0; round < PageTable::BusyConsumes - 1; ++round) {
        changes.clear();
        Expect(table.ConsumeDirty(changes).size() == 1 && changes.empty(), "a busy page uploads at every consume without protection calls");
    }
    changes.clear();
    static_cast<void>(table.ConsumeDirty(changes));
    Expect(changes.size() == 1 && changes[0].protection == Protection::ReadOnly && table.StateOf(Base) == PageState::CpuClean, "a busy page is armed again after its consumes run out");
}

void testPagesWrittenInThreeOfEightFramesStayOpen() {
    PageTable table;
    table.SetWindowed(true);
    static_cast<void>(table.Register(Base, PageBytes));
    std::vector<ProtectionChange> changes;
    static_cast<void>(table.ConsumeDirty(changes));
    table.AdvanceFrame();
    table.AdvanceFrame();
    for (int write = 0; write < 2; ++write) {
        changes.clear();
        Expect(table.HandleWrite(Base, changes), "a clean page takes a write");
        changes.clear();
        static_cast<void>(table.ConsumeDirty(changes));
        Expect(table.StateOf(Base) == PageState::CpuClean, "a page written in fewer than three of the last eight frames is armed again");
        table.AdvanceFrame();
        table.AdvanceFrame();
    }
    changes.clear();
    Expect(table.HandleWrite(Base, changes), "the page takes its third write, every third frame");
    changes.clear();
    static_cast<void>(table.ConsumeDirty(changes));
    Expect(changes.empty() && table.StateOf(Base) == PageState::CpuDirty && table.Counts().keptBusy == 1, "a page written in three of the last eight frames stays open");
    Expect(table.Counts().writesByHistory[0] == 1 && table.Counts().writesByHistory[1] == 1 && table.Counts().writesByHistory[2] == 1, "each write is counted by the frames written before it");
    for (int frame = 0; frame < 9; ++frame) table.AdvanceFrame();
    changes.clear();
    static_cast<void>(table.ConsumeDirty(changes, [](std::uint64_t, bool proven) { return proven; }));
    changes.clear();
    static_cast<void>(table.ConsumeDirty(changes, [](std::uint64_t, bool proven) { return proven; }));
    Expect(table.StateOf(Base) == PageState::CpuClean, "an open page left unchanged for eight frames is armed again");
}

void testCleanInNeedsEveryPageArmed() {
    PageTable table;
    static_cast<void>(table.Register(Base, 4 * PageBytes));
    Expect(!table.CleanIn(Base, 4 * PageBytes), "registered pages are not clean before their first consume");
    std::vector<ProtectionChange> changes;
    static_cast<void>(table.ConsumeDirty(changes));
    Expect(table.CleanIn(Base + 0x10, 4 * PageBytes - 0x20), "consumed pages are clean");
    Expect(!table.CleanIn(Base, 5 * PageBytes), "an untracked page is not clean");
    Expect(table.HandleWrite(Base + 3 * PageBytes, changes), "a write to a clean page is handled");
    Expect(!table.CleanIn(Base, 4 * PageBytes) && table.CleanIn(Base, 3 * PageBytes), "a written page makes only its range unclean");
    static_cast<void>(table.MarkGpuOwned(Base, PageBytes));
    Expect(!table.CleanIn(Base, PageBytes), "a GPU-owned page is not clean");
    Expect(!table.CleanIn(Base + PageBytes, 0), "an empty range is not clean");
    Expect(table.CleanIn(Base + PageBytes, PageBytes) && !table.GpuWrittenIn(Base + PageBytes, PageBytes), "an armed page is clean before the GPU writes it");
    table.NoteGpuWritten(Base + PageBytes + 0x20, 0x10);
    Expect(table.GpuWrittenIn(Base, 3 * PageBytes) && !table.CleanIn(Base + PageBytes, PageBytes), "a GPU write makes its page unclean");
    Expect(!table.GpuWrittenIn(Base + 2 * PageBytes, PageBytes) && table.Counts().gpuWrittenPages == 1, "only the written page is marked");
    table.NoteGpuWritten(Base + 3 * RegionBytes + 200 * PageBytes, PageBytes);
    Expect(table.GpuWrittenIn(Base + 2 * PageBytes, 3 * RegionBytes + 199 * PageBytes), "a range over untracked regions finds a written page in its last word");
    Expect(!table.GpuWrittenIn(Base + 2 * PageBytes, 3 * RegionBytes + 198 * PageBytes), "a range ending before the written page does not find it");
    Expect(!table.GpuWrittenIn(Base + 3 * RegionBytes + 201 * PageBytes, 5 * RegionBytes), "a range starting after the written page does not find it");
    Expect(table.GpuWrittenIn(Base + 3 * RegionBytes + 200 * PageBytes + 0x800, 0x10), "a range inside the written page finds it");
}

void testCleanInOverLongRanges() {
    PageTable table;
    const std::uint64_t first = Base + RegionBytes - 21 * PageBytes;
    const std::uint64_t pages = 150;
    static_cast<void>(table.Register(first, pages * PageBytes));
    std::vector<ProtectionChange> changes;
    static_cast<void>(table.ConsumeDirty(changes));
    Expect(table.CleanIn(first, pages * PageBytes) && table.GpuOwnedIn(first, pages * PageBytes).empty(), "a consumed range over two regions is clean");
    Expect(table.CleanIn(first + 3 * PageBytes + 1, 41 * PageBytes) && !table.CleanIn(first - PageBytes, 2 * PageBytes) && !table.CleanIn(first, (pages + 1) * PageBytes), "only the registered pages are clean");
    for (const std::uint64_t written : {std::uint64_t{0}, std::uint64_t{7}, std::uint64_t{20}, std::uint64_t{21}, std::uint64_t{64}, pages - 1}) {
        Expect(table.HandleWrite(first + written * PageBytes, changes), "a write to a clean page of the long range is handled");
        Expect(!table.CleanIn(first, pages * PageBytes), "one written page makes the long range unclean");
        Expect(written == 0 || table.CleanIn(first, written * PageBytes), "the pages before the written one stay clean");
        Expect(written + 1 == pages || table.CleanIn(first + (written + 1) * PageBytes, (pages - written - 1) * PageBytes), "the pages after the written one stay clean");
        static_cast<void>(table.ConsumeDirty(changes));
    }
    Expect(table.CleanIn(first, pages * PageBytes), "the long range is clean again after its consumes");
    static_cast<void>(table.MarkGpuOwned(first + 30 * PageBytes, 2 * PageBytes));
    const auto owned = table.GpuOwnedIn(first, pages * PageBytes);
    Expect(owned.size() == 1 && owned[0] == DirtyRange{first + 30 * PageBytes, 2 * PageBytes} && !table.CleanIn(first, pages * PageBytes), "GPU-owned pages in the second region are found");
    table.NoteGpuWritten(first + 100 * PageBytes, PageBytes);
    Expect(!table.CleanIn(first + 90 * PageBytes, 20 * PageBytes) && table.CleanIn(first + 101 * PageBytes, 40 * PageBytes) && table.CleanIn(first + 40 * PageBytes, 60 * PageBytes), "a GPU-written page makes only the ranges over it unclean");
}

void testGpuOwnedPagesReclaim() {
    PageTable table;
    static_cast<void>(table.Register(Base, 4 * PageBytes));
    auto changes = table.MarkGpuOwned(Base + PageBytes, 2 * PageBytes);
    Expect(changes.size() == 1 && changes[0] == ProtectionChange{Base + PageBytes, 2 * PageBytes, Protection::NoAccess}, "GPU-written pages lose all access");
    Expect(table.DirtyPages() == 2, "GPU-owned pages leave the dirty list");
    const auto owned = table.GpuOwnedIn(Base, 4 * PageBytes);
    Expect(owned.size() == 1 && owned[0] == DirtyRange{Base + PageBytes, 2 * PageBytes}, "the GPU-owned range is found for read-back");
    std::vector<ProtectionChange> none;
    Expect(!table.HandleWrite(Base + PageBytes, none), "a write fault on a GPU-owned page needs a reclaim");
    changes = table.Reclaim(Base + PageBytes, PageBytes, false);
    Expect(changes.size() == 1 && changes[0].protection == Protection::ReadOnly && table.StateOf(Base + PageBytes) == PageState::CpuClean, "a read reclaim leaves the page clean");
    changes = table.Reclaim(Base + 2 * PageBytes, PageBytes, true);
    Expect(changes.size() == 1 && changes[0].protection == Protection::ReadWrite && table.StateOf(Base + 2 * PageBytes) == PageState::CpuDirty, "a write reclaim opens the page and lists it");
    Expect(table.Counts().gpuOwnedPages == 0, "no page is GPU-owned after both reclaims");
    changes = table.Unregister(Base, 4 * PageBytes);
    Expect(changes.size() == 1 && changes[0] == ProtectionChange{Base + PageBytes, PageBytes, Protection::ReadWrite}, "unregistering opens only the armed page");
    Expect(table.StateOf(Base) == PageState::Untracked && table.DirtyPages() == 0, "unregistered pages are untracked and unlisted");
}

}

void testFramePacedPagesStayOpen() {
    PageTable table;
    std::vector<ProtectionChange> changes;
    table.Register(Base, PageBytes);
    table.AdvanceFrame();
    table.ConsumeDirty(changes);
    std::uint64_t faults = 0;
    for (int frame = 0; frame < 4; ++frame) {
        table.AdvanceFrame();
        for (int submission = 0; submission < 10; ++submission) {
            changes.clear();
            if (submission == 3 && table.StateOf(Base) == PageState::CpuClean && table.HandleWrite(Base, changes)) ++faults;
            changes.clear();
            table.ConsumeDirty(changes);
        }
    }
    Expect(faults == 2, "a page written once a frame faults in two frames, then counts as busy at its third");
    Expect(table.StateOf(Base) == PageState::CpuDirty && table.Counts().keptBusy == 1, "a page written in three frames in a row stays open across the submissions of later frames");
}

void testOperationConsumesKeepFramePacedPagesOpen() {
    PageTable table;
    std::vector<ProtectionChange> changes;
    table.Register(Base, 2 * PageBytes);
    table.AdvanceFrame();
    table.ConsumeDirty(changes);
    const std::vector<std::pair<std::uint64_t, std::uint64_t>> span{{Base, PageBytes}};
    bool changed = true;
    int proven = 0;
    const PageTable::WriteCheck written = [&](std::uint64_t, bool isProven) {
        if (isProven) ++proven;
        return isProven || changed;
    };
    std::uint64_t faults = 0;
    for (int frame = 0; frame < 5; ++frame) {
        table.AdvanceFrame();
        changes.clear();
        if (table.StateOf(Base) == PageState::CpuClean && table.HandleWrite(Base, changes)) ++faults;
        for (int draw = 0; draw < 4; ++draw) {
            changes.clear();
            const auto ranges = table.ConsumeDirtyIn(span, changes, written);
            Expect(draw != 0 || ranges.size() == 1, "the first operation of a frame uploads the written page");
            changed = table.StateOf(Base) != PageState::CpuDirty;
        }
        changed = true;
        changes.clear();
        table.ConsumeDirty(changes, written);
    }
    Expect(faults == 2, "a page an operation consumes every frame faults in two frames, then stays open");
    Expect(table.StateOf(Base) == PageState::CpuDirty && table.Counts().keptBusy == 1 && table.Counts().rangedBusy == 1 && proven == 1, "the operation's consume of the third frame makes the page busy and records it as written");
    Expect(table.StateOf(Base + PageBytes) == PageState::CpuClean, "the page beside it stays armed");
    changed = false;
    changes.clear();
    Expect(table.ConsumeDirtyIn(span, changes, written).empty() && changes.empty(), "an unchanged busy page is neither uploaded nor protected by an operation's consume");
}

void testUnchangedBusyPagesAreNotReported() {
    PageTable table;
    std::vector<ProtectionChange> changes;
    table.Register(Base, PageBytes);
    table.ConsumeDirty(changes);
    bool changed = true;
    int proven = 0;
    const PageTable::WriteCheck written = [&](std::uint64_t, bool isProven) {
        if (isProven) ++proven;
        return isProven || changed;
    };
    for (int round = 0; round < 3; ++round) {
        changes.clear();
        table.HandleWrite(Base, changes);
        changes.clear();
        table.ConsumeDirty(changes, written);
    }
    Expect(proven == 1 && table.Counts().keptBusy == 1, "the consume that makes a page busy records it as written");
    changed = false;
    changes.clear();
    Expect(table.ConsumeDirty(changes, written).empty(), "an unchanged busy page is not reported");
    Expect(table.StateOf(Base) == PageState::CpuDirty && changes.empty() && table.Counts().unchangedBusy == 1, "an unchanged busy page stays open");
    changed = true;
    Expect(table.ConsumeDirty(changes, written).size() == 1, "a changed busy page is reported");
    changed = false;
    changes.clear();
    table.ConsumeDirty(changes, written);
    Expect(table.StateOf(Base) == PageState::CpuDirty, "a busy page unchanged for one epoch stays open");
    changes.clear();
    table.ConsumeDirty(changes, written);
    Expect(table.StateOf(Base) == PageState::CpuClean && changes.size() == 1, "a busy page unchanged for two epochs is armed again before its busy window ends");
}

void testReservedPagesStayOpenUntilResident() {
    PageTable table;
    table.Reserve(Base, 4 * PageBytes);
    std::vector<ProtectionChange> changes;
    Expect(table.StateOf(Base) == PageState::Reserved && table.DirtyPages() == 0, "reserved pages are owned but not listed");
    Expect(table.ConsumeDirty(changes).empty() && changes.empty(), "a reserved range uploads and protects nothing");
    Expect(!table.HandleWrite(Base, changes) && changes.empty(), "a write to a reserved page is not the table's fault");
    Expect(table.MarkGpuOwned(Base, PageBytes).empty() && table.StateOf(Base) == PageState::Reserved, "a reserved page does not become GPU-owned");
    static_cast<void>(table.MakeResident(Base + PageBytes, 2 * PageBytes));
    Expect(table.StateOf(Base) == PageState::Reserved && table.StateOf(Base + PageBytes) == PageState::CpuDirty && table.DirtyPages() == 2, "only the pages made resident are listed");
    const auto ranges = table.ConsumeDirty(changes);
    Expect(ranges.size() == 1 && ranges[0] == DirtyRange{Base + PageBytes, 2 * PageBytes}, "resident pages upload once");
    Expect(changes.size() == 1 && changes[0] == ProtectionChange{Base + PageBytes, 2 * PageBytes, Protection::ReadOnly}, "resident pages are armed, reserved ones are not");
    changes = table.Unregister(Base, 4 * PageBytes);
    Expect(changes.size() == 1 && changes[0] == ProtectionChange{Base + PageBytes, 2 * PageBytes, Protection::ReadWrite} && table.StateOf(Base) == PageState::Untracked, "unregistering opens the armed pages and forgets the reserved ones");
}

void testOwnedByNeedsEveryPage() {
    PageTable table;
    table.Reserve(Base, 2 * PageBytes);
    static_cast<void>(table.Register(Base + 2 * PageBytes, PageBytes));
    Expect(table.OwnedBy(Base, 3 * PageBytes), "reserved and resident pages are both owned");
    Expect(!table.OwnedBy(Base, 4 * PageBytes), "a range reaching an unregistered page is not owned");
    Expect(!table.OwnedBy(Base, 0), "an empty range is not owned");
}

void testBusyPagesListed() {
    PageTable table;
    static_cast<void>(table.Register(Base, 2 * PageBytes));
    std::vector<ProtectionChange> changes;
    for (int round = 0; round < 3; ++round) {
        static_cast<void>(table.HandleWrite(Base, changes));
        static_cast<void>(table.ConsumeDirty(changes));
        changes.clear();
    }
    const auto busy = table.BusyPages();
    Expect(busy.size() == 1 && busy[0] == Base / PageBytes, "the page dirty in three consumes is the one busy page listed");
}

void collectInto(void* context, std::uintptr_t begin, std::uintptr_t end) {
    static_cast<std::vector<DirtyRange>*>(context)->push_back({begin, end - begin});
}

std::vector<DirtyRange> collected(PageTable& table, std::uint64_t address, std::uint64_t size) {
    std::vector<DirtyRange> runs;
    table.Collect(address, size, collectInto, &runs);
    return runs;
}

void testCollectReportsWritesOnce() {
    PageTable table;
    table.Reserve(Base, 8 * PageBytes);
    Expect(!table.Covers(Base, PageBytes), "reserved pages are not covered");
    table.MakeResident(Base, 4 * PageBytes);
    Expect(table.Covers(Base, 4 * PageBytes) && !table.Covers(Base, 5 * PageBytes), "resident pages are covered, reserved ones are not");
    Expect(collected(table, Base, 4 * PageBytes) == std::vector<DirtyRange>{{Base, 4 * PageBytes}}, "dirty pages are reported");
    std::vector<ProtectionChange> changes;
    table.ConsumeDirty(changes);
    Expect(collected(table, Base, 4 * PageBytes) == std::vector<DirtyRange>{{Base, 4 * PageBytes}}, "pages armed since the last collect are reported once more");
    Expect(collected(table, Base, 4 * PageBytes).empty(), "clean pages are not reported again");
    changes.clear();
    table.HandleWrite(Base + 2 * PageBytes, changes);
    Expect(collected(table, Base, 4 * PageBytes) == std::vector<DirtyRange>{{Base + 2 * PageBytes, PageBytes}}, "a written page is reported");
    Expect(collected(table, Base, 4 * PageBytes) == std::vector<DirtyRange>{{Base + 2 * PageBytes, PageBytes}}, "a page still open is reported at every collect");
    Expect(collected(table, Base + 3 * PageBytes, PageBytes).empty(), "a collect reports only its range");
    table.ConsumeDirty(changes);
    static_cast<void>(collected(table, Base, 4 * PageBytes));
    static_cast<void>(table.MarkGpuOwned(Base, PageBytes));
    Expect(collected(table, Base, 4 * PageBytes).empty(), "GPU-owned pages are not reported");
    static_cast<void>(table.Reclaim(Base, PageBytes, false));
    Expect(collected(table, Base, 4 * PageBytes) == std::vector<DirtyRange>{{Base, PageBytes}}, "a page read back from the GPU is reported once");
    Expect(collected(table, Base, 4 * PageBytes).empty(), "a read-back page is not reported again");
}

void testCollectChecksOpenPages() {
    PageTable table;
    table.Reserve(Base, 2 * PageBytes);
    table.MakeResident(Base, 2 * PageBytes);
    std::vector<std::uint64_t> contents(2, 0);
    std::vector<std::uint64_t> seen(2, ~0ull);
    std::vector<bool> provenCalls;
    const PageTable::WriteCheck changed = [&](std::uint64_t page, bool proven) {
        provenCalls.push_back(proven);
        const auto index = page - Base / PageBytes;
        const bool differs = proven || seen[index] != contents[index];
        seen[index] = contents[index];
        return differs;
    };
    const auto collect = [&] {
        std::vector<DirtyRange> runs;
        table.Collect(Base, 2 * PageBytes, collectInto, &runs, changed);
        return runs;
    };
    Expect(collect() == std::vector<DirtyRange>{{Base, 2 * PageBytes}} && provenCalls == std::vector<bool>{false, false}, "pages made resident are content-checked, not proven written");
    Expect(collect().empty(), "open pages whose content is unchanged are not reported");
    contents[1] = 7;
    Expect(collect() == std::vector<DirtyRange>{{Base + PageBytes, PageBytes}}, "an open page is reported when its content changed");
    Expect(collect().empty(), "an open page is reported once per change");
    std::vector<ProtectionChange> changes;
    table.ConsumeDirty(changes);
    provenCalls.clear();
    Expect(collect().empty() && provenCalls == std::vector<bool>{false, false}, "pages armed after an upload are checked, not reported unseen");
    table.HandleWrite(Base, changes);
    provenCalls.clear();
    Expect(collect() == std::vector<DirtyRange>{{Base, PageBytes}} && provenCalls == std::vector<bool>{true}, "a write fault is reported without a content check");
}

void testDeviceWrittenPagesReportOnlyCpuWrites() {
    PageTable table;
    table.Reserve(Base, 2 * PageBytes);
    table.MakeResident(Base, 2 * PageBytes);
    std::vector<std::uint64_t> contents(2, 0);
    std::vector<std::uint64_t> seen(2, 0);
    const PageTable::WriteCheck changed = [&](std::uint64_t page, bool proven) {
        const auto index = page - Base / PageBytes;
        const bool differs = proven || seen[index] != contents[index];
        seen[index] = contents[index];
        return differs;
    };
    const auto collect = [&] {
        std::vector<DirtyRange> runs;
        table.Collect(Base, 2 * PageBytes, collectInto, &runs, changed);
        return runs;
    };
    static_cast<void>(collect());
    const auto armed = table.MarkDeviceWritten(Base, 2 * PageBytes);
    Expect(armed == std::vector<ProtectionChange>{{Base, 2 * PageBytes, Protection::ReadOnly}} && table.StateOf(Base) == PageState::CpuClean, "open pages written by the device are armed for CPU writes");
    contents[0] = 5;
    contents[1] = 9;
    Expect(collect().empty(), "device writes are not reported as CPU writes");
    std::vector<ProtectionChange> changes;
    table.HandleWrite(Base + PageBytes, changes);
    contents[1] = 11;
    Expect(collect() == std::vector<DirtyRange>{{Base + PageBytes, PageBytes}}, "a CPU write after the device write is reported");
    contents[1] = 12;
    Expect(collect() == std::vector<DirtyRange>{{Base + PageBytes, PageBytes}}, "a page reopened by the CPU is content-checked again");
}

void armed(PageTable& table, std::uint64_t pages) {
    static_cast<void>(table.Register(Base, pages * PageBytes));
    std::vector<ProtectionChange> changes;
    static_cast<void>(table.ConsumeDirty(changes));
}

void testLockFreeWriteFaultIsReportedAtTheNextConsume() {
    PageTable table;
    armed(table, 4);
    const auto page = Base + PageBytes;
    Expect(table.BeginWriteFault(page + 12), "a write fault on a clean page opens it without the table's lock");
    Expect(table.StateOf(page) == PageState::CpuDirty, "the page is dirty at once");
    table.EndWriteFault(page + 12);
    Expect(!table.BeginWriteFault(page), "a second fault on the open page is not a new opening");
    Expect(!table.BeginWriteFault(Base + 64 * PageBytes), "a fault on a page the table does not follow is refused");
    Expect(table.DirtyPages() == 1 && table.RegionDirty(Base) && table.Counts().writeFaults == 1, "the opening is counted and listed once a lock holder looks");
    std::vector<ProtectionChange> changes;
    const auto ranges = table.ConsumeDirty(changes);
    Expect(ranges.size() == 1 && ranges[0] == DirtyRange{page, PageBytes}, "the next consume reports the page");
    Expect(changes.size() == 1 && changes[0] == ProtectionChange{page, PageBytes, Protection::ReadOnly}, "and arms it again");
    Expect(table.StateOf(page) == PageState::CpuClean && table.DirtyPages() == 0, "the page is clean again");
}

void testGpuTakeSeesAnUndrainedFaultAsDirty() {
    PageTable table;
    armed(table, 4);
    Expect(table.BeginWriteFault(Base + PageBytes), "a clean page opens");
    table.EndWriteFault(Base + PageBytes);
    const auto take = table.TakeForGpu(Base, 4 * PageBytes);
    Expect(take.dirty.size() == 1 && take.dirty[0] == DirtyRange{Base + PageBytes, PageBytes}, "a page opened since the last consume is taken as dirty");
    Expect(take.owned.size() == 1 && take.owned[0] == DirtyRange{Base, 4 * PageBytes} && table.StateOf(Base + PageBytes) == PageState::GpuOwned, "every page of the range is GPU-owned");
    Expect(table.DirtyPages() == 0, "no taken page stays listed");
    PageTable kept;
    armed(kept, 4);
    Expect(kept.BeginWriteFault(Base + PageBytes), "a clean page opens");
    kept.EndWriteFault(Base + PageBytes);
    const auto clean = kept.TakeForGpu(Base, 4 * PageBytes, false);
    Expect(clean.dirty.empty() && kept.StateOf(Base + PageBytes) == PageState::CpuDirty && kept.StateOf(Base) == PageState::GpuOwned, "a take of clean pages only leaves the opened page with the CPU");
    Expect(kept.DirtyPages() == 1, "and it stays listed");
}

void testLockHolderWaitsForAnOpeningPage() {
    PageTable table;
    armed(table, 2);
    Expect(table.BeginWriteFault(Base), "a clean page starts opening");
    std::atomic<bool> marked{false};
    std::thread holder([&] {
        static_cast<void>(table.MarkGpuOwned(Base, PageBytes));
        marked.store(true, std::memory_order_release);
    });
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    Expect(!marked.load(std::memory_order_acquire), "a lock holder does not change a page whose protection is still being opened");
    table.EndWriteFault(Base);
    holder.join();
    Expect(marked.load() && table.StateOf(Base) == PageState::GpuOwned && table.DirtyPages() == 0, "it takes the page once the opening is finished");
    Expect(table.Counts().writeFaults == 1 && table.Counts().gpuOwnedPages == 1, "both changes are counted");
}

void testCompetingWriteFault() {
    PageTable table;
    armed(table, 1);
    Expect(table.BeginWriteFault(Base), "first writer acquires the page");
    Expect(!table.BeginWriteFault(Base + 1), "a competing writer must not acquire the same page");
    table.EndWriteFault(Base);
    Expect(!table.HasOpeningFaults(), "the first writer must finish after a competing fault");
    std::vector<ProtectionChange> changes;
    Expect(table.ConsumeDirty(changes) == std::vector<DirtyRange>{{Base, PageBytes}}, "competing faults must report one dirty page");
}

void testWritersAgainstAConsumer() {
    constexpr std::uint64_t Pages = 512;
    constexpr int Writers = 4;
    PageTable table;
    armed(table, Pages);
    std::vector<std::atomic<int>> pending(Pages);
    std::atomic<bool> stop{false};
    std::atomic<std::uint64_t> opened{0};
    std::vector<std::thread> writers;
    for (int writer = 0; writer < Writers; ++writer) {
        writers.emplace_back([&, writer] {
            std::uint64_t seed = 0x9e3779b97f4a7c15ull * static_cast<std::uint64_t>(writer + 1);
            for (int turn = 0; turn < 20000; ++turn) {
                seed = seed * 6364136223846793005ull + 1442695040888963407ull;
                const auto index = (seed >> 33) % Pages;
                pending[index].store(1, std::memory_order_release);
                if (table.BeginWriteFault(Base + index * PageBytes)) {
                    opened.fetch_add(1, std::memory_order_relaxed);
                    table.EndWriteFault(Base + index * PageBytes);
                }
            }
        });
    }
    const auto consume = [&] {
        std::vector<ProtectionChange> changes;
        for (const auto& range : table.ConsumeDirty(changes)) {
            for (auto at = range.address; at < range.address + range.size; at += PageBytes) pending[(at - Base) / PageBytes].store(0, std::memory_order_release);
        }
    };
    std::thread consumer([&] {
        while (!stop.load(std::memory_order_acquire)) consume();
    });
    for (auto& writer : writers) writer.join();
    stop.store(true, std::memory_order_release);
    consumer.join();
    for (int turn = 0; turn < 400 && table.DirtyPages() != 0; ++turn) consume();
    bool reported = true;
    bool clean = true;
    for (std::uint64_t index = 0; index < Pages; ++index) {
        reported = reported && pending[index].load() == 0;
        clean = clean && table.StateOf(Base + index * PageBytes) == PageState::CpuClean;
    }
    Expect(reported, "every page a writer opened was reported by a consume after it");
    Expect(clean && table.DirtyPages() == 0, "every page ends clean and unlisted");
    Expect(table.Counts().writeFaults == opened.load(), "every opening is counted exactly once");
}

std::uint64_t& unreadablePage() {
    static std::uint64_t page = 0;
    return page;
}

std::map<std::uint64_t, std::uint64_t>& fakeHashes() {
    static std::map<std::uint64_t, std::uint64_t> hashes;
    return hashes;
}

bool fakeHash(std::uint64_t page, std::uint64_t& hash) {
    if (page == unreadablePage()) return false;
    hash = fakeHashes()[page];
    return true;
}

std::uint64_t pageOf(std::uint64_t index) {
    return Base / PageBytes + index;
}

void hashedAndArmed(PageTable& table, std::uint64_t pages) {
    armed(table, pages);
    for (std::uint64_t index = 0; index < pages; ++index) table.StoreHash(pageOf(index), 0);
}

void testFaultOpensItsChunk() {
    PageTable table;
    table.SetHasher(fakeHash);
    hashedAndArmed(table, 32);
    Expect(table.BeginWriteFault(Base + 3 * PageBytes) && table.GrowWriteFault(Base + 3 * PageBytes).empty(), "a lone fault opens only its page");
    table.EndWriteFault(Base + 3 * PageBytes);
    Expect(table.BeginWriteFault(Base + 4 * PageBytes), "the neighbouring page opens");
    const auto runs = table.GrowWriteFault(Base + 4 * PageBytes);
    table.EndWriteFault(Base + 4 * PageBytes);
    table.EndGrow(runs);
    Expect(runs.size() == 2 && runs[0] == DirtyRange{Base, 3 * PageBytes} && runs[1] == DirtyRange{Base + 5 * PageBytes, 11 * PageBytes}, "a fault next to an open page opens the rest of its 64 KiB chunk without hashing it");
    Expect(table.StateOf(Base + 15 * PageBytes) == PageState::CpuDirty && table.StateOf(Base + 16 * PageBytes) == PageState::CpuClean, "the next chunk stays armed");
    fakeHashes()[pageOf(7)] = 0x77;
    std::vector<ProtectionChange> changes;
    const auto ranges = table.ConsumeDirty(changes);
    const auto rearmed = table.TakeRearmedUnproven();
    Expect(ranges.size() == 1 && ranges[0] == DirtyRange{Base + 3 * PageBytes, 5 * PageBytes}, "the faulted page and the changed unproven page are reported (merged across the short gap), the unchanged ones are not");
    Expect(rearmed.size() == 13 && table.Counts().unprovenUnchanged == 13 && table.Counts().unprovenChanged == 1, "thirteen unproven pages were unchanged and are armed again");
    Expect(table.StateOf(Base) == PageState::CpuClean && table.DirtyPages() == 0, "every page is clean again");
    Expect(table.BeginWriteFault(Base + 3 * PageBytes), "a page opens again");
    table.EndWriteFault(Base + 3 * PageBytes);
    Expect(table.BeginWriteFault(Base + 4 * PageBytes) && table.GrowWriteFault(Base + 4 * PageBytes).empty(), "pages armed again have no stored hash until one is stored, so they do not open with a neighbour");
    table.EndWriteFault(Base + 4 * PageBytes);
    fakeHashes().clear();
}

void testImageSourceOpensWhole() {
    PageTable table;
    table.SetHasher(fakeHash);
    hashedAndArmed(table, 64);
    table.OpenWhole(Base + 8 * PageBytes, 40 * PageBytes);
    Expect(table.BeginWriteFault(Base + 20 * PageBytes), "a page of the source opens");
    const auto runs = table.GrowWriteFault(Base + 20 * PageBytes);
    table.EndWriteFault(Base + 20 * PageBytes);
    table.EndGrow(runs);
    Expect(runs.size() == 2 && runs[0] == DirtyRange{Base + 8 * PageBytes, 12 * PageBytes} && runs[1] == DirtyRange{Base + 21 * PageBytes, 27 * PageBytes}, "its first write opens the whole source range");
    Expect(table.StateOf(Base + 7 * PageBytes) == PageState::CpuClean && table.StateOf(Base + 48 * PageBytes) == PageState::CpuClean, "pages outside it stay armed");
    Expect(table.Counts().wholeFaults == 1, "the fault is counted as a whole opening");
}

void testPagesWithoutAStoredHashDoNotGrow() {
    PageTable table;
    table.SetHasher(fakeHash);
    armed(table, 16);
    for (std::uint64_t index = 0; index < 16; ++index) {
        if (index != 9) table.StoreHash(pageOf(index), 0);
    }
    Expect(table.BeginWriteFault(Base + 2 * PageBytes), "a page opens");
    table.EndWriteFault(Base + 2 * PageBytes);
    Expect(table.BeginWriteFault(Base + 3 * PageBytes), "its neighbour opens");
    const auto runs = table.GrowWriteFault(Base + 3 * PageBytes);
    table.EndWriteFault(Base + 3 * PageBytes);
    table.EndGrow(runs);
    Expect(table.StateOf(Base + 9 * PageBytes) == PageState::CpuClean && table.StateOf(Base + 8 * PageBytes) == PageState::CpuDirty && table.StateOf(Base + 10 * PageBytes) == PageState::CpuDirty, "a page with no stored hash is not opened without its own fault");
    table.StoreHash(pageOf(8), 5);
    Expect(table.StateOf(Base + 8 * PageBytes) == PageState::CpuDirty, "a hash stored for an open page is ignored");
}

void testBusyPagesAreHashedOncePerFrame() {
    PageTable table;
    std::vector<ProtectionChange> changes;
    table.Register(Base, PageBytes);
    table.AdvanceFrame();
    table.ConsumeDirty(changes);
    int checks = 0;
    bool changed = true;
    const PageTable::WriteCheck written = [&](std::uint64_t, bool isProven) {
        if (!isProven) ++checks;
        return isProven || changed;
    };
    for (int frame = 0; frame < 3; ++frame) {
        table.AdvanceFrame();
        changes.clear();
        if (table.StateOf(Base) == PageState::CpuClean) table.HandleWrite(Base, changes);
        changes.clear();
        table.ConsumeDirty(changes, written);
    }
    Expect(table.Counts().keptBusy == 1 && table.StateOf(Base) == PageState::CpuDirty, "a page written in three frames is busy");
    table.AdvanceFrame();
    checks = 0;
    changed = false;
    Expect(table.BusyHashDue(), "the first consume of a frame is due to hash the busy pages");
    Expect(table.ConsumeDirty(changes, written).empty() && checks == 1, "the first consume of a frame hashes the busy page");
    Expect(!table.BusyHashDue(), "the later consumes of that frame are not due");
    changed = true;
    Expect(table.ConsumeDirty(changes, written).empty() && checks == 1 && table.Counts().busyLeftForFrame == 1, "a later consume of the frame leaves the busy page unhashed and open");
    const std::vector<std::pair<std::uint64_t, std::uint64_t>> span{{Base, PageBytes}};
    Expect(table.ConsumeDirtyIn(span, changes, written).size() == 1 && checks == 2, "an operation's consume still hashes the busy page it reads");
    table.AdvanceFrame();
    Expect(table.ConsumeDirty(changes, written).size() == 1 && checks == 3, "the next frame's first consume reports the change");
    Expect(table.StateOf(Base) == PageState::CpuDirty, "the busy page stays open");
}

void testNoFaultsInChecksOnlyTheTargetRange() {
    PageTable table;
    std::vector<ProtectionChange> changes;
    table.Register(Base, 4 * PageBytes);
    table.ConsumeDirty(changes);
    Expect(table.NoFaultsIn(Base, 4 * PageBytes), "clean pages have no faults");
    Expect(table.BeginWriteFault(Base + 2 * PageBytes), "fault on page 2 succeeds");
    Expect(table.NoFaultsIn(Base, 2 * PageBytes), "unrelated pages stay fault-free even while another page has a pending fault");
    Expect(!table.NoFaultsIn(Base + 2 * PageBytes, PageBytes), "the faulting page itself reports a fault");
    Expect(!table.NoFaultsIn(Base, 3 * PageBytes), "a range overlapping the faulting page reports a fault");
    table.EndWriteFault(Base + 2 * PageBytes);
    Expect(!table.NoFaultsIn(Base + 2 * PageBytes, PageBytes), "faulted bit stays set until consumed");
    changes.clear();
    const std::vector<std::pair<std::uint64_t, std::uint64_t>> span{{Base + 2 * PageBytes, PageBytes}};
    Expect(table.ConsumeDirtyIn(span, changes).size() == 1, "ranged consume drains the fault");
    Expect(table.NoFaultsIn(Base, 4 * PageBytes), "all pages are fault-free again after consume");
}

void testWriteWatchTracking() {
    PageTable table;
    Expect(!table.QuietIn(Base, PageBytes), "untracked region is never reported quiet");
    std::vector<ProtectionChange> changes;
    table.Register(Base, 4 * PageBytes);
    table.ConsumeDirty(changes);
    Expect(!table.AnyWatched() && table.QuietIn(Base, 4 * PageBytes), "watched: clean pages start unwatched and quiet");
    table.MarkWatched(Base, 3 * PageBytes, 10u);
    Expect(table.AnyWatched() && table.HasWatchedIn(Base, PageBytes) && !table.HasWatchedIn(Base + 3 * PageBytes, PageBytes), "watched: MarkWatched sets bitmap only on target pages");
    Expect(!table.QuietIn(Base, PageBytes) && !table.CleanIn(Base, PageBytes), "watched: QuietIn and CleanIn return false on watched pages");
    const std::array<std::pair<std::uint64_t, std::uint64_t>, 1> watchedSpan{{{Base, 2 * PageBytes}}};
    Expect(!table.NoDirtyIn(watchedSpan, 512u), "watched: NoDirtyIn returns false when watched pages overlap");
    const std::array<std::pair<std::uint64_t, std::uint64_t>, 1> cleanSpan{{{Base + 3 * PageBytes, PageBytes}}};
    Expect(table.NoDirtyIn(cleanSpan, 512u), "watched: NoDirtyIn stays true for unwatched clean pages");
    Expect(table.WatchedRuns() == std::vector<DirtyRange>{{Base, 3 * PageBytes}}, "watched: WatchedRuns coalesces contiguous pages");
    Expect(table.WatchedRunsIn(watchedSpan) == std::vector<DirtyRange>{{Base, 2 * PageBytes}}, "watched: WatchedRunsIn clips to requested spans");
    table.NoteWatchedWrite(Base / PageBytes, 30u);
    const auto demoted = table.DemoteIdleWatched(45u, 32u);
    Expect(demoted == std::vector<ProtectionChange>{{Base + PageBytes, 2 * PageBytes, Protection::ReadOnly}}, "watched: DemoteIdleWatched arms only idle watched pages");
    Expect(table.HasWatchedIn(Base, PageBytes) && !table.HasWatchedIn(Base + PageBytes, 2 * PageBytes), "watched: recently written page stays watched");
    static_cast<void>(table.TakeForGpu(Base, PageBytes, true));
    Expect(!table.AnyWatched(), "watched: TakeForGpu clears watched bit on state transition");
    table.MarkWatched(Base + 3 * PageBytes, PageBytes, 50u);
    static_cast<void>(table.Unregister(Base + 3 * PageBytes, PageBytes));
    Expect(!table.AnyWatched(), "watched: Unregister clears watched bit");
}

void testGpuWrittenGapNotCoalescedAndNeverPromotedBusy() {
    PageTable table;
    std::vector<ProtectionChange> changes;
    static_cast<void>(table.Register(Base, 3 * PageBytes));
    static_cast<void>(table.ConsumeDirty(changes));
    table.NoteGpuWritten(Base + PageBytes, PageBytes);
    changes.clear();
    static_cast<void>(table.HandleWrite(Base, changes));
    static_cast<void>(table.HandleWrite(Base + 2 * PageBytes, changes));
    changes.clear();
    const auto ranges = table.ConsumeDirty(changes);
    Expect(ranges.size() == 2u &&
           ranges[0] == DirtyRange{Base, PageBytes} &&
           ranges[1] == DirtyRange{Base + 2 * PageBytes, PageBytes},
           "ConsumeDirty does not coalesce across a clean GPU-written gap page");
    for (int frame = 0; frame < 6; ++frame) {
        table.AdvanceFrame();
        changes.clear();
        static_cast<void>(table.HandleWrite(Base + PageBytes, changes));
        changes.clear();
        static_cast<void>(table.ConsumeDirty(changes));
        Expect(table.StateOf(Base + PageBytes) == PageState::CpuClean && !table.HasBusyIn(Base + PageBytes, PageBytes),
               "GPU-written page is never promoted to busy and always rearms clean");
    }
}

void testAlreadyCheckedInAndLoopHooks() {
    PageTable table;
    std::vector<ProtectionChange> changes;
    static_cast<void>(table.Register(Base, 2 * PageBytes));
    static_cast<void>(table.ConsumeDirty(changes));
    const std::array<std::pair<std::uint64_t, std::uint64_t>, 1> span0{{{Base, PageBytes}}};
    Expect(table.AlreadyCheckedIn(span0, 10u), "AlreadyCheckedIn is true on clean pages");
    for (int frame = 0; frame < 4; ++frame) {
        table.AdvanceFrame();
        changes.clear();
        static_cast<void>(table.HandleWrite(Base, changes));
        changes.clear();
        static_cast<void>(table.ConsumeDirty(changes));
    }
    Expect(table.HasBusyIn(Base, PageBytes), "AlreadyCheckedIn setup promotes page to busy");
    Expect(!table.AlreadyCheckedIn(span0, 10u), "AlreadyCheckedIn is false before busy page is checked in epoch");
    struct HookState {
        int begins = 0;
        int ends = 0;
        bool returnChanged = false;
    } state{};
    PageTable::ConsumeCallbacks cb{};
    cb.context = &state;
    cb.skipBusyEpoch = 10u;
    cb.written = [](void* ctx, std::uint64_t, bool, std::size_t) -> bool { return static_cast<HookState*>(ctx)->returnChanged; };
    cb.onLoopBegin = [](void* ctx) { ++static_cast<HookState*>(ctx)->begins; };
    cb.onLoopEnd = [](void* ctx) { ++static_cast<HookState*>(ctx)->ends; };
    changes.clear();
    const auto r1 = table.ConsumeDirtyIn(span0, changes, cb);
    Expect(r1.empty() && state.begins == 1 && state.ends == 1, "ConsumeDirtyIn invokes loop hooks once when scanning pages");
    Expect(table.AlreadyCheckedIn(span0, 10u), "AlreadyCheckedIn is true after unchanged busy check in same epoch");
    Expect(!table.AlreadyCheckedIn(span0, 11u), "AlreadyCheckedIn is false for newer epoch");
    changes.clear();
    const auto r2 = table.ConsumeDirtyIn(span0, changes, cb);
    Expect(r2.empty() && state.begins == 1 && state.ends == 1, "ConsumeDirtyIn skips loop hooks when all pages are skipped");
    table.ClearBusyChecked(Base, PageBytes);
    Expect(!table.AlreadyCheckedIn(span0, 10u), "ClearBusyChecked clears AlreadyCheckedIn for range");
    cb.skipBusyEpoch = 12u;
    state.returnChanged = true;
    changes.clear();
    const auto r3 = table.ConsumeDirtyIn(span0, changes, cb);
    Expect(r3.size() == 1u && !table.AlreadyCheckedIn(span0, 12u), "changed busy page stays unchecked in epoch");
    state.returnChanged = false;
    changes.clear();
    static_cast<void>(table.ConsumeDirtyIn(span0, changes, cb));
    Expect(!table.AlreadyCheckedIn(span0, 12u), "busyChangedInEpoch prevents marking busyChecked in same epoch");
    cb.skipBusyEpoch = 13u;
    changes.clear();
    static_cast<void>(table.ConsumeDirtyIn(span0, changes, cb));
    Expect(table.AlreadyCheckedIn(span0, 13u), "AlreadyCheckedIn succeeds in next epoch");
    table.ClearAllBusyChecked();
    Expect(!table.AlreadyCheckedIn(span0, 13u), "ClearAllBusyChecked invalidates AlreadyCheckedIn");
    cb.skipBusyEpoch = 14u;
    changes.clear();
    static_cast<void>(table.ConsumeDirtyIn(span0, changes, cb));
    std::vector<std::pair<std::uint64_t, std::uint64_t>> dirtyOut;
    std::uint64_t quietCount = 0;
    std::uint64_t lockedCount = 0;
    bool skippedBusy = false;
    table.DirtyRangesIn(span0, true, dirtyOut, quietCount, lockedCount, 14u, &skippedBusy);
    Expect(dirtyOut.empty() && quietCount == 1u && lockedCount == 0u && skippedBusy, "DirtyRangesIn skips busy-checked page in matching epoch");
    table.DirtyRangesIn(span0, true, dirtyOut, quietCount, lockedCount, 15u, &skippedBusy);
    Expect(dirtyOut.size() == 1u && lockedCount == 1u && !skippedBusy, "DirtyRangesIn reports busy page dirty in newer epoch");
    changes.clear();
    Expect(table.HandleWrite(Base + PageBytes, changes), "HandleWrite marks sibling page dirty in same region");
    const std::array<std::pair<std::uint64_t, std::uint64_t>, 1> bothSpan{{{Base, 2 * PageBytes}}};
    table.DirtyRangesIn(bothSpan, true, dirtyOut, quietCount, lockedCount, 14u, &skippedBusy);
    Expect(dirtyOut.size() == 1u && !skippedBusy, "DirtyRangesIn reports newly written non-busy sibling page in same region");
}

void testBusyCheckServesEarlierFloors() {
    PageTable table;
    armed(table, 16);
    const std::array<std::pair<std::uint64_t, std::uint64_t>, 1> first{{{Base, PageBytes}}};
    const std::array<std::pair<std::uint64_t, std::uint64_t>, 1> second{{{Base + PageBytes, PageBytes}}};
    std::vector<ProtectionChange> changes;
    for (int frame = 0; frame < 4; ++frame) {
        table.AdvanceFrame();
        static_cast<void>(table.HandleWrite(Base, changes));
        static_cast<void>(table.HandleWrite(Base + PageBytes, changes));
        static_cast<void>(table.ConsumeDirty(changes));
    }
    Expect(table.HasBusyIn(Base, PageBytes) && table.HasBusyIn(Base + PageBytes, PageBytes), "floor setup promotes both pages to busy");
    static int checks = 0;
    checks = 0;
    PageTable::ConsumeCallbacks cb{};
    cb.written = [](void*, std::uint64_t, bool, std::size_t) -> bool { ++checks; return false; };
    cb.skipBusyEpoch = 30u;
    cb.busyFloor = 22u;
    static_cast<void>(table.ConsumeDirtyIn(first, changes, cb));
    Expect(checks == 1 && table.AlreadyCheckedIn(first, 22u) && table.AlreadyCheckedIn(first, 30u), "a check serves every submission made before it");
    Expect(!table.AlreadyCheckedIn(first, 31u), "a check does not serve a later submission");
    cb.skipBusyEpoch = 33u;
    cb.busyFloor = 25u;
    static_cast<void>(table.ConsumeDirtyIn(first, changes, cb));
    static_cast<void>(table.ConsumeDirtyIn(second, changes, cb));
    Expect(checks == 2 && table.AlreadyCheckedIn(first, 25u) && table.AlreadyCheckedIn(second, 25u), "a later check of a neighbour keeps the page checked before it");
    Expect(!table.AlreadyCheckedIn(second, 31u), "a neighbour added to an older check is not newer than it");
    cb.busyFloor = 31u;
    static_cast<void>(table.ConsumeDirtyIn(first, changes, cb));
    Expect(checks == 3 && table.AlreadyCheckedIn(first, 33u) && !table.AlreadyCheckedIn(second, 25u), "a newer floor checks again and starts the region over");
    cb.written = [](void*, std::uint64_t, bool, std::size_t) -> bool { ++checks; return true; };
    cb.skipBusyEpoch = 40u;
    cb.busyFloor = 38u;
    Expect(table.ConsumeDirtyIn(first, changes, cb).size() == 1u && table.AlreadyCheckedIn(first, 38u), "a changed page is uploaded once for the submissions made before the check");
    Expect(table.ConsumeDirtyIn(first, changes, cb).empty() && checks == 4, "the same submissions do not check a changed page twice");
    cb.busyFloor = 41u;
    cb.skipBusyEpoch = 41u;
    Expect(table.ConsumeDirtyIn(first, changes, cb).size() == 1u && checks == 5, "the next submission finds the page's next change");
}

void testUnprovenPageMarkedBusyCheckedInSameEpoch() {
    PageTable table;
    static std::uint64_t hashCalls = 0;
    static std::uint64_t hashValue = 0x1111u;
    hashCalls = 0;
    hashValue = 0x1111u;
    table.SetHasher([](std::uint64_t, std::uint64_t& out) {
        ++hashCalls;
        out = hashValue;
        return true;
    });
    armed(table, 16);
    for (std::uint64_t index = 0; index < 16; ++index) table.StoreHash(pageOf(index), hashValue);
    Expect(table.BeginWriteFault(Base + 2 * PageBytes), "open first fault page");
    table.EndWriteFault(Base + 2 * PageBytes);
    Expect(table.BeginWriteFault(Base + 3 * PageBytes), "open neighbour fault page");
    const auto runs = table.GrowWriteFault(Base + 3 * PageBytes);
    table.EndWriteFault(Base + 3 * PageBytes);
    table.EndGrow(runs);
    const auto unprovenAddr = Base + 8 * PageBytes;
    const std::array<std::pair<std::uint64_t, std::uint64_t>, 1> span{{{unprovenAddr, PageBytes}}};
    std::vector<ProtectionChange> changes;
    PageTable::ConsumeCallbacks cb{};
    cb.skipBusyEpoch = 20u;
    Expect(table.ConsumeDirtyIn(span, changes, cb).empty(), "unchanged unproven page returns no dirty ranges");
    Expect(hashCalls == 1u, "unchanged unproven page hashed once on first check");
    Expect(table.HasBusyCheckedIn(unprovenAddr, PageBytes), "HasBusyCheckedIn sees checked unproven page");
    Expect(table.AlreadyCheckedIn(span, 20u), "unchanged unproven page is skipped by AlreadyCheckedIn in same epoch");
    Expect(table.ConsumeDirtyIn(span, changes, cb).empty() && hashCalls == 1u, "second ConsumeDirtyIn in same epoch skips rehashing unproven page");
    table.ClearBusyChecked(unprovenAddr, PageBytes);
    Expect(!table.HasBusyCheckedIn(unprovenAddr, PageBytes) && !table.AlreadyCheckedIn(span, 20u), "ClearBusyChecked clears unproven page");
    hashValue = 0x2222u;
    const auto changed = table.ConsumeDirtyIn(span, changes, cb);
    Expect(changed.size() == 1u && changed.front() == DirtyRange{unprovenAddr, PageBytes}, "modified unproven page is reported after invalidation");
}

int main() {
    testBusyCheckServesEarlierFloors();
    testUnprovenPageMarkedBusyCheckedInSameEpoch();
    testAlreadyCheckedInAndLoopHooks();
    testGpuWrittenGapNotCoalescedAndNeverPromotedBusy();
    testWriteWatchTracking();
    testNoFaultsInChecksOnlyTheTargetRange();
    testBusyPagesAreHashedOncePerFrame();
    testFaultOpensItsChunk();
    testImageSourceOpensWhole();
    testPagesWithoutAStoredHashDoNotGrow();
    testLockFreeWriteFaultIsReportedAtTheNextConsume();
    testGpuTakeSeesAnUndrainedFaultAsDirty();
    testLockHolderWaitsForAnOpeningPage();
    testCompetingWriteFault();
    testWritersAgainstAConsumer();
    testDeviceWrittenPagesReportOnlyCpuWrites();
    testCollectReportsWritesOnce();
    testCollectChecksOpenPages();
    testReservedPagesStayOpenUntilResident();
    testOwnedByNeedsEveryPage();
    testBusyPagesListed();
    testFramePacedPagesStayOpen();
    testOperationConsumesKeepFramePacedPagesOpen();
    testUnchangedBusyPagesAreNotReported();
    testRegisteredPagesUploadOnceThenArm();
    testWriteFaultOpensOnePage();
    testGapsMergeOnlyOverCpuPages();
    testBusyPagesStayOpen();
    testPagesWrittenInThreeOfEightFramesStayOpen();
    testGpuOwnedPagesReclaim();
    testCleanInNeedsEveryPageArmed();
    testCleanInOverLongRanges();
    if (failures != 0) {
        std::fprintf(stderr, "%d failure(s)\n", failures);
        return 1;
    }
    std::printf("unified page table tests passed\n");
    return 0;
}
