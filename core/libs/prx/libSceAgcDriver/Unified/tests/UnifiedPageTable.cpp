#include "prx/libSceAgcDriver/Unified/include/PageHashes.hpp"
#include "prx/libSceAgcDriver/Unified/include/PageTable.hpp"
#include <array>
#include <atomic>
#include <mutex>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <algorithm>
#include <map>
#include <random>
#include <span>
#include <thread>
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

std::vector<DirtyRange> consumeIn(PageTable& pages, std::span<const std::pair<std::uint64_t, std::uint64_t>> spans, std::vector<ProtectionChange>& changes, const PageTable::WriteCheck& written = {}) {
    PageTable::ConsumeCallbacks callbacks;
    callbacks.context = const_cast<PageTable::WriteCheck*>(&written);
    if (written) callbacks.written = [](void* context, std::uint64_t page, bool proven, std::size_t) { return (*static_cast<const PageTable::WriteCheck*>(context))(page, proven); };
    return pages.ConsumeDirtyIn(spans, changes, callbacks);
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
            const auto ranges = consumeIn(table, span, changes, written);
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
    Expect(consumeIn(table, span, changes, written).empty() && changes.empty(), "an unchanged busy page is neither uploaded nor protected by an operation's consume");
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
    Expect(consumeIn(table, span, changes, written).size() == 1 && checks == 2, "an operation's consume still hashes the busy page it reads");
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
    Expect(consumeIn(table, span, changes).size() == 1, "ranged consume drains the fault");
    Expect(table.NoFaultsIn(Base, 4 * PageBytes), "all pages are fault-free again after consume");
}

void testOpenGpuWritesChangeNothing() {
    constexpr std::uint64_t Pages = 24;
    std::mt19937 random(60u);
    std::size_t open = 0;
    std::size_t closed = 0;
    bool same = true;
    for (int round = 0; round < 400 && same; ++round) {
        PageTable table;
        std::vector<ProtectionChange> changes;
        static_cast<void>(table.Register(Base + PageBytes, (Pages - 2u) * PageBytes));
        static_cast<void>(table.ConsumeDirty(changes));
        for (int step = 0; step < 12; ++step) {
            const auto page = Base + (1u + random() % (Pages - 2u)) * PageBytes;
            const auto count = (1u + random() % 4u) * PageBytes;
            changes.clear();
            switch (random() % 4u) {
                case 0: static_cast<void>(table.HandleWrite(page, changes)); break;
                case 1: static_cast<void>(table.TakeForGpu(page, std::min(count, Base + (Pages - 1u) * PageBytes - page), true)); break;
                case 2: table.MarkWatched(page, PageBytes, 10u); break;
                default:
                    if (table.BeginWriteFault(page)) table.EndWriteFault(page);
                    break;
            }
        }
        for (int look = 0; look < 60 && same; ++look) {
            const auto begin = Base + random() % (Pages * PageBytes);
            const auto bytes = 1u + random() % (random() % 2u == 0u ? 0x300u : 5u * PageBytes);
            if (!table.OpenForGpu(begin, bytes)) {
                ++closed;
                continue;
            }
            ++open;
            const auto firstWhole = (begin + PageBytes - 1u) & ~(PageBytes - 1u);
            const auto lastWhole = (begin + bytes) & ~(PageBytes - 1u);
            const bool isWhole = firstWhole < lastWhole;
            const auto take = table.TakeForGpu(begin, bytes, true);
            std::uint64_t opened = 0;
            for (const auto& range : take.open) opened += range.size;
            same = take.changes.empty() && take.dirty.empty() && opened == bytes - (isWhole ? lastWhole - firstWhole : 0u) &&
                (isWhole ? take.owned == std::vector<DirtyRange>{{firstWhole, lastWhole - firstWhole}} : take.owned.empty()) && table.Register(begin, bytes).empty();
        }
    }
    PageTable opening;
    armed(opening, 4);
    static_cast<void>(opening.TakeForGpu(Base, 2u * PageBytes));
    Expect(opening.OpenForGpu(Base + 2u * PageBytes + 64u, 64u) && opening.OpenForGpu(Base, 2u * PageBytes) && !opening.OpenForGpu(Base, 3u * PageBytes), "a whole page of the CPU is not open for the GPU");
    Expect(opening.BeginWriteFault(Base + 2u * PageBytes) && opening.OpenForGpu(Base + 2u * PageBytes + 64u, 64u) && !opening.OpenForGpu(Base + 2u * PageBytes, PageBytes), "a page that is being opened takes a write into a part of it");
    opening.EndWriteFault(Base + 2u * PageBytes);
    Expect(!opening.OpenForGpu(Base + 64u * PageBytes, 64u), "a page the table does not follow is not open");
    Expect(same, "a GPU write that is called open takes no page, uploads nothing and changes no protection");
    Expect(open > 1000u && closed > 1000u, "the looks cover open and other writes");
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

void testDrawnPagesCloseAtEveryConsume() {
    for (const bool ranged : {false, true}) {
        PageTable table;
        static_cast<void>(table.Register(Base, 2 * PageBytes));
        std::vector<ProtectionChange> changes;
        static_cast<void>(table.ConsumeDirty(changes));
        Expect(table.MarkDrawn(Base, PageBytes) && !table.MarkDrawn(Base, PageBytes), "a page is marked drawn once");
        const std::array<std::pair<std::uint64_t, std::uint64_t>, 1> spans{{{Base, 2 * PageBytes}}};
        const auto writeAndConsume = [&] {
            table.AdvanceFrame();
            changes.clear();
            static_cast<void>(table.HandleWrite(Base, changes));
            static_cast<void>(table.HandleWrite(Base + PageBytes, changes));
            changes.clear();
            const auto ranges = ranged ? consumeIn(table, spans, changes) : table.ConsumeDirty(changes);
            Expect(ranges == std::vector<DirtyRange>{{Base, 2 * PageBytes}}, "both written pages are reported");
        };
        for (int frame = 0; frame < 6; ++frame) {
            writeAndConsume();
            Expect(table.StateOf(Base) == PageState::CpuClean && !table.HasBusyIn(Base, PageBytes), "a page under a drawn target closes at every consume");
        }
        Expect(table.StateOf(Base + PageBytes) == PageState::CpuDirty, "the page beside the target stays open");
        table.ClearDrawn(Base, PageBytes);
        for (int frame = 0; frame < 4; ++frame) writeAndConsume();
        Expect(table.StateOf(Base) == PageState::CpuDirty, "a page no longer under a target stays open again");
    }
}

void testSharedPagesStayOpenWhileWritten() {
    PageTable table;
    table.SetWindowed(true);
    table.AdvanceFrame();
    std::vector<ProtectionChange> changes;
    static_cast<void>(table.Register(Base, 2 * PageBytes));
    static_cast<void>(table.ConsumeDirty(changes));
    table.NoteGpuWritten(Base, PageBytes);
    static_cast<void>(table.MarkShared(Base, PageBytes));
    for (std::uint32_t frame = 0; frame < PageTable::HistoryFrames; ++frame) table.AdvanceFrame();
    std::uint32_t hashed = 0;
    const PageTable::WriteCheck written = [&](std::uint64_t, bool) {
        ++hashed;
        return true;
    };
    const std::array<std::uint64_t, 1> page{Base};
    const std::vector<DirtyRange> whole{{Base, PageBytes}};
    const auto open = [&] {
        for (std::uint32_t frame = 0; frame < PageTable::BusyAfterWrites; ++frame) {
            table.AdvanceFrame();
            changes.clear();
            Expect(table.HandleWrite(Base, changes), "a closed page faults");
            changes.clear();
            Expect(table.ConsumeDirty(changes, written) == whole && table.TakeWriteProof(Base) && !table.TakeWriteProof(Base), "a fault proves one write");
        }
        Expect(table.StateOf(Base) == PageState::CpuDirty && changes.empty() && table.HasBusyIn(Base, PageBytes), "a shared page written in three frames stays open");
    };
    open();
    Expect(table.BusyPages().empty() && hashed == 0u, "a shared page is never settled by a hash");
    for (std::uint32_t frame = 0; frame < 2u * PageTable::BusyConsumes; ++frame) {
        table.AdvanceFrame();
        Expect(table.ConsumeDirty(changes, written) == whole && !table.TakeWriteProof(Base) && changes.empty(), "an open shared page is reported at every look, to be compared");
        table.NoteChanged(page);
    }
    std::uint32_t quiet = 0;
    for (; quiet < 2u * PageTable::HistoryFrames && table.StateOf(Base) == PageState::CpuDirty; ++quiet) {
        table.AdvanceFrame();
        Expect(table.ConsumeDirty(changes, written) == whole, "a quiet page is still compared, also when it closes");
    }
    Expect(quiet == PageTable::HistoryFrames && changes.size() == 1u && changes[0] == ProtectionChange{Base, PageBytes, Protection::ReadOnly} && !table.TakeWriteProof(Base), "a shared page without changes closes after the frames of its history");
    open();
    const std::array<std::pair<std::uint64_t, std::uint64_t>, 1> span{{{Base, 64u}}};
    changes.clear();
    Expect(consumeIn(table, span, changes, written) == whole && !table.TakeWriteProof(Base) && changes.empty() && table.StateOf(Base) == PageState::CpuDirty, "an operation that reads the page has it compared and leaves it open");
    table.NoteWriteProof(Base);
    Expect(table.TakeWriteProof(Base), "a load into an open page is noted as well");
    const auto take = table.TakeForGpu(Base, PageBytes);
    Expect(take.owned.empty() && take.open == whole && take.dirty.empty(), "the card's results come into an open page piece by piece");
    table.NoteMirrorAhead(Base, PageBytes);
    Expect(table.ConsumeDirty(changes, written) == whole && table.StateOf(Base) == PageState::CpuClean && changes.size() == 1u, "a page whose newest bytes only the card has closes at once");
    changes.clear();
    static_cast<void>(table.HandleWrite(Base, changes));
    static_cast<void>(table.ConsumeDirty(changes, written));
    for (std::uint32_t frame = 0; frame < 6u; ++frame) {
        table.AdvanceFrame();
        static_cast<void>(table.HandleWrite(Base, changes));
        static_cast<void>(table.ConsumeDirty(changes, written));
        Expect(table.StateOf(Base) == PageState::CpuClean, "and never stays open while that lasts");
    }
    Expect(table.TakeMirrorAhead(Base), "the note is left for the content check");
    for (std::uint32_t frame = 0; frame < PageTable::HistoryFrames; ++frame) table.AdvanceFrame();
    open();
    Expect(hashed == 0u, "no look asked for a hash");
}

void testPageHashesAgreeWithAMap() {
    PageHashes hashes;
    std::map<std::uint64_t, std::pair<bool, std::uint64_t>> held;
    std::mt19937_64 random(41u);
    const auto pageOf = [&] { return random() % 4u == 0u ? random() % 64u : 0x1181400u + random() % 30000u; };
    bool same = true;
    for (std::uint32_t step = 0; step < 300000u && same; ++step) {
        const auto page = pageOf();
        switch (random() % 8u) {
        case 0:
        case 1:
        case 2: {
            const auto [entry, added] = hashes.Insert(page);
            same = added == held.try_emplace(page).second && entry->Page() == page && (!added || !entry->HasHash());
            break;
        }
        case 3: {
            const auto hash = random() % 5u;
            if (auto* const entry = hashes.Find(page); entry != nullptr) {
                entry->Set(hash);
                held[page] = {true, hash};
            }
            break;
        }
        case 4:
            if (auto* const entry = hashes.Find(page); entry != nullptr) {
                entry->Forget();
                held[page].first = false;
            }
            break;
        case 5: same = hashes.Erase(page) == (held.erase(page) != 0u); break;
        case 6:
            if (random() % 500u == 0u) {
                hashes.EraseIn(page, page + 900u);
                held.erase(held.lower_bound(page), held.upper_bound(page + 900u));
            }
            break;
        default:
            if (random() % 60000u == 0u) {
                hashes.Clear();
                held.clear();
            }
            break;
        }
        const auto asked = pageOf();
        const auto found = held.find(asked);
        const auto* const entry = std::as_const(hashes).Find(asked);
        same = same && hashes.Size() == held.size() && (entry != nullptr) == (found != held.end());
        if (same && entry != nullptr) same = entry->HasHash() == found->second.first && entry->Is(3u) == (found->second.first && found->second.second == 3u);
    }
    Expect(same && !held.empty(), "the table of page hashes answers like a map");
    for (const auto& [page, state] : held) same = same && hashes.Find(page) != nullptr && hashes.Find(page)->HasHash() == state.first;
    Expect(same, "every page is still found at the end");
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
    const std::array<std::pair<std::uint64_t, std::uint64_t>, 1> span1{{{Base + PageBytes, PageBytes}}};
    table.DirtyRangesIn(span1, true, dirtyOut, quietCount, lockedCount, 14u, &skippedBusy);
    Expect(dirtyOut.empty() && quietCount == 2u && lockedCount == 0u && !skippedBusy, "DirtyRangesIn ignores busy-checked sibling page outside queried range");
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

void testLaterWritesNeedNoCheck() {
    PageTable table;
    std::vector<ProtectionChange> changes;
    static_cast<void>(table.Register(Base, 4 * PageBytes));
    static_cast<void>(table.ConsumeDirty(changes));
    const auto spanOf = [](std::uint64_t index) { return std::array<std::pair<std::uint64_t, std::uint64_t>, 1>{{{Base + index * PageBytes, PageBytes}}}; };
    const auto write = [&](std::uint64_t index, std::uint64_t epoch) {
        const bool opened = table.BeginWriteFault(Base + index * PageBytes, epoch);
        table.EndWriteFault(Base + index * PageBytes);
        return opened;
    };
    table.StoreHash(Base / PageBytes, 1);
    table.StoreHash(Base / PageBytes + 2u, 1);
    Expect(write(0, 20u) && write(1, 20u) && write(2, 20u), "three clean pages are written in epoch 20");
    Expect(table.AlreadyCheckedIn(spanOf(0), 20u) && table.AlreadyCheckedIn(spanOf(0), 12u), "a page first written after a submission needs no check for it");
    Expect(!table.AlreadyCheckedIn(spanOf(0), 21u), "a later submission needs the write");
    Expect(!table.AlreadyCheckedIn(spanOf(0), 20u, 262144u, false), "a check without its own submission takes the write");
    Expect(!table.AlreadyCheckedIn(spanOf(1), 20u), "a page whose last upload is not known to be done is always checked");
    std::vector<std::pair<std::uint64_t, std::uint64_t>> dirty;
    std::uint64_t quiet = 0;
    std::uint64_t locked = 0;
    bool skipped = false;
    table.DirtyRangesIn(spanOf(0), true, dirty, quiet, locked, 20u, &skipped);
    Expect(dirty.empty() && skipped, "the scan passes a later write over and says so");
    table.DirtyRangesIn(spanOf(0), true, dirty, quiet, locked, 21u, &skipped);
    Expect(dirty.size() == 1u && !skipped, "the scan reports it for a later submission");
    PageTable::ConsumeCallbacks cb{};
    cb.skipBusyEpoch = 25u;
    cb.busyFloor = 20u;
    changes.clear();
    Expect(table.ConsumeDirtyIn(spanOf(0), changes, cb).empty() && changes.empty() && table.StateOf(Base) == PageState::CpuDirty, "the page stays open for the submission that follows");
    table.NoteHostWrite(Base + 2u * PageBytes + 8u, 4u, 22u);
    Expect(!table.AlreadyCheckedIn(spanOf(2), 20u) && !table.AlreadyCheckedIn(spanOf(0), 20u), "a write of the driver itself makes the submissions before it check its pages");
    cb.busyFloor = 21u;
    Expect(table.ConsumeDirtyIn(spanOf(0), changes, cb).size() == 1u && table.StateOf(Base) == PageState::CpuClean, "a later submission takes the page");
    Expect(write(0, 30u) && !table.AlreadyCheckedIn(spanOf(0), 30u), "the page is checked again until its new upload is known to be done");
    table.NoteGpuWritten(Base + 2u * PageBytes, PageBytes);
    Expect(!table.AlreadyCheckedIn(spanOf(2), 20u), "a page the GPU writes too is always checked");
    table.StoreHash(Base / PageBytes + 3u, 1);
    Expect(table.BeginWriteFault(Base + 3u * PageBytes, 40u), "a page starts to open for a write");
    Expect(table.AlreadyCheckedIn(spanOf(3), 40u) && !table.AlreadyCheckedIn(spanOf(3), 41u), "a page that is still opening follows the same rule");
    table.DirtyRangesIn(spanOf(3), true, dirty, quiet, locked, 40u, &skipped);
    Expect(dirty.empty() && skipped, "so does the scan");
    table.EndWriteFault(Base + 3u * PageBytes);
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

void testSlicesTakeEveryPageOnce() {
    PageTable table;
    std::vector<ProtectionChange> changes;
    table.Register(Base, 10u * PageBytes);
    const auto consumes = table.Counts().consumes;
    ConsumeSlice slice{4u};
    Expect(table.ConsumeDirty(changes, {}, {}, &slice) == std::vector<DirtyRange>{{Base, 4u * PageBytes}} && slice.more, "the first slice returns its own pages");
    Expect(table.StateOf(Base + 4u * PageBytes) == PageState::CpuDirty && table.StateOf(Base) == PageState::CpuClean, "pages of a later slice stay open");
    Expect(table.HandleWrite(Base + PageBytes, changes), "a page behind the cursor is written again");
    const std::vector<std::pair<std::uint64_t, std::uint64_t>> taken{{Base + 5u * PageBytes, PageBytes}};
    Expect(consumeIn(table, taken, changes) == std::vector<DirtyRange>{{Base + 5u * PageBytes, PageBytes}}, "an operation takes a page the walk has not reached");
    Expect(table.ConsumeDirty(changes, {}, {}, &slice) == std::vector<DirtyRange>{{Base + 4u * PageBytes, 4u * PageBytes}} && slice.more, "the second slice passes over the page taken in between");
    Expect(table.ConsumeDirty(changes, {}, {}, &slice) == std::vector<DirtyRange>{{Base + 8u * PageBytes, 2u * PageBytes}} && !slice.more, "the last slice returns the rest");
    Expect(table.Counts().consumes == consumes + 1u, "the slices count as one consume");
    Expect(table.ConsumeDirty(changes) == std::vector<DirtyRange>{{Base + PageBytes, PageBytes}}, "the page written behind the cursor is left for the next consume");
}

void testWholeConsumeTakesOverAWalk() {
    PageTable table;
    std::vector<ProtectionChange> changes;
    table.Register(Base, 6u * PageBytes);
    ConsumeSlice slice{2u};
    static_cast<void>(table.ConsumeDirty(changes, {}, {}, &slice));
    Expect(slice.more, "four pages are left after the first slice");
    Expect(table.ConsumeDirty(changes) == std::vector<DirtyRange>{{Base + 2u * PageBytes, 4u * PageBytes}}, "a whole consume returns the pages the walk had left");
    Expect(table.HandleWrite(Base + 3u * PageBytes, changes), "a page is written after the whole consume");
    Expect(table.ConsumeDirty(changes, {}, {}, &slice).empty() && !slice.more, "the walk that was taken over ends");
    Expect(table.ConsumeDirty(changes) == std::vector<DirtyRange>{{Base + 3u * PageBytes, PageBytes}}, "the later write is still found");
}

void testSlicesHashEveryBusyPage() {
    constexpr std::uint64_t Pages = 5u;
    PageTable table;
    std::vector<ProtectionChange> changes;
    for (std::uint64_t page = 0; page < Pages; ++page) table.Register(Base + page * 32u * PageBytes, PageBytes);
    table.AdvanceFrame();
    static_cast<void>(table.ConsumeDirty(changes));
    std::vector<std::uint64_t> checked;
    const PageTable::WriteCheck written = [&](std::uint64_t page, bool isProven) {
        if (!isProven) checked.push_back(page);
        return true;
    };
    for (int frame = 0; frame < 3; ++frame) {
        table.AdvanceFrame();
        for (std::uint64_t page = 0; page < Pages; ++page) {
            if (table.StateOf(Base + page * 32u * PageBytes) == PageState::CpuClean) table.HandleWrite(Base + page * 32u * PageBytes, changes);
        }
        static_cast<void>(table.ConsumeDirty(changes, written));
    }
    Expect(table.BusyPages().size() == Pages, "every page written in three frames is busy");
    table.AdvanceFrame();
    checked.clear();
    ConsumeSlice slice{2u};
    Expect(table.ConsumeDirty(changes, written, {}, &slice).size() == 2u && checked.size() == 2u, "the first slice hashes two busy pages");
    Expect(table.BusyPages().size() == Pages && table.BusyHashDue(), "pages the walk has not reached still count as busy and due");
    Expect(table.ConsumeDirty(changes, written).size() == Pages, "a whole consume reports the busy pages the walk had left");
    for (std::uint64_t page = 0; page < Pages; ++page) {
        Expect(std::ranges::find(checked, Base / PageBytes + page * 32u) != checked.end(), "no busy page goes unhashed when a walk is taken over");
    }
    Expect(!table.BusyHashDue(), "the busy pages are done for this frame");
    checked.clear();
    static_cast<void>(table.ConsumeDirty(changes, written));
    Expect(checked.empty(), "a later consume of the frame leaves them alone");
}

struct SleepBench {
    using Spans = std::vector<std::pair<std::uint64_t, std::uint64_t>>;

    PageTable table;
    std::vector<ProtectionChange> changes;
    PageTable::WriteCheck written = [](std::uint64_t, bool) { return true; };

    static constexpr std::uint32_t Restless = 512;
    static constexpr std::uint32_t Woken = 64;

    SleepBench(std::uint64_t pages, bool sleeps = true, std::uint32_t worthwhile = 0, int afterWrites = 3) {
        table.SetSleeping(sleeps, {.restlessFrames = Restless, .wokenFrames = Woken, .worthwhilePages = worthwhile, .afterWrites = afterWrites});
        static_cast<void>(table.Register(Base, pages * PageBytes));
        static_cast<void>(table.ConsumeDirty(changes, written));
    }

    void Write(std::uint64_t page) {
        changes.clear();
        if (table.StateOf(Base + page * PageBytes) == PageState::CpuClean) static_cast<void>(table.HandleWrite(Base + page * PageBytes, changes));
    }

    std::vector<DirtyRange> Submission() {
        changes.clear();
        return table.ConsumeDirty(changes, written);
    }

    std::vector<DirtyRange> Read(std::uint64_t page, std::uint64_t pages = 1) {
        const Spans span{{Base + page * PageBytes, pages * PageBytes}};
        if (table.NoDirtyIn(span, 1024u)) return {};
        changes.clear();
        return consumeIn(table, span, changes, written);
    }

    void Frames(std::uint32_t count) {
        for (std::uint32_t frame = 0; frame < count; ++frame) {
            table.AdvanceFrame();
            Write(0);
            Write(1);
            static_cast<void>(Submission());
            static_cast<void>(Read(1));
        }
    }

    [[nodiscard]] static bool Holds(std::span<const DirtyRange> ranges, std::uint64_t page) {
        const auto address = Base + page * PageBytes;
        return std::ranges::any_of(ranges, [&](const DirtyRange& range) { return range.address <= address && address < range.address + range.size; });
    }

    [[nodiscard]] bool Sleeps(std::uint64_t page) const { return table.SleepingIn(Base + page * PageBytes, PageBytes); }
};

void testUnreadPagesFallAsleep() {
    SleepBench bench(3);
    bench.Frames(PageTable::UnreadFrames);
    Expect(!bench.Sleeps(0) && !bench.table.AnySleeping(), "a page registered a moment ago does not sleep");
    bench.Frames(PageTable::UnreadFrames * 2u);
    Expect(bench.Sleeps(0) && bench.table.SleepingCount() == 1, "a page that is written every frame and never read falls asleep");
    Expect(!bench.Sleeps(1), "a page an operation reads every frame stays awake");
    Expect(!bench.Sleeps(2) && bench.table.StateOf(Base + 2 * PageBytes) == PageState::CpuClean, "a page nobody writes stays armed");
    const auto faults = bench.table.Counts().writeFaults;
    for (int frame = 0; frame < 5; ++frame) {
        bench.table.AdvanceFrame();
        bench.Write(0);
        Expect(!SleepBench::Holds(bench.Submission(), 0) && std::ranges::none_of(bench.changes, [](const ProtectionChange& change) { return change.address <= Base; }), "a sleeping page is neither reported nor protected");
    }
    Expect(bench.table.Counts().writeFaults == faults && bench.table.StateOf(Base) == PageState::CpuDirty, "a sleeping page stays open and does not fault");
    std::vector<std::pair<std::uint64_t, std::uint64_t>> asleep;
    bench.table.AppendSleeping(Base + 16u, 2 * PageBytes, asleep);
    Expect(asleep.size() == 1 && asleep.front() == std::pair{Base + 16u, Base + PageBytes}, "the sleeping part of a range is listed for the change log");
    const std::vector<std::pair<std::uint64_t, std::uint64_t>> span{{Base, PageBytes}};
    Expect(!bench.table.NoDirtyIn(span, 16u) && !bench.table.AlreadyCheckedIn(span, 1u, 16u) && !bench.table.CleanIn(Base, PageBytes), "every question about a sleeping page says it may have changed");
}

void testSleepingPagesWakeForReads() {
    SleepBench bench(4);
    bench.Frames(PageTable::UnreadFrames * 3u);
    Expect(bench.Sleeps(0), "the unread page sleeps");
    const auto read = bench.Read(0);
    Expect(read.size() == 1 && read.front() == DirtyRange{Base, PageBytes}, "the first operation that reads a sleeping page gets its bytes");
    Expect(!bench.Sleeps(0) && !bench.table.AnySleeping(), "a page that was read is awake");
    bench.table.AdvanceFrame();
    bench.Write(0);
    const auto after = bench.Submission();
    Expect(SleepBench::Holds(after, 0), "the next collection reports the woken page again");
    bench.Frames(PageTable::UnreadFrames * 4u);
    Expect(!bench.Sleeps(0), "a page a read had to wake does not sleep again at once");
    bench.Frames(SleepBench::Woken + PageTable::UnreadFrames * 3u);
    Expect(bench.Sleeps(0), "a page nobody reads any more falls asleep again");
    static_cast<void>(bench.table.MarkGpuOwned(Base, PageBytes));
    Expect(!bench.table.AnySleeping(), "a page the GPU takes over does not sleep");
}

void testSharedMarksAreExact() {
    constexpr std::uint64_t Page = 0x4320010000ull;
    constexpr std::uint64_t Apart = std::uint64_t{4} << 30u;
    PageTable pages;
    Expect(!pages.SharedPage(Page), "a page nobody marked is not shared");
    Expect(pages.MarkShared(Page, PageBytes) == 1u && pages.MarkShared(Page, PageBytes) == 0u, "a page is counted once");
    Expect(pages.SharedPage(Page) && pages.SharedPage(Page + 8u), "a marked page is shared");
    Expect(!pages.SharedPage(Page + PageBytes) && !pages.SharedPage(Page + Apart) && !pages.SharedPage(Page - Apart) && !pages.SharedPage(Page + 16u * Apart), "neither its neighbour nor a page 4 GiB away is taken for it");
    constexpr std::uint64_t Pages = 1200;
    const auto first = Page - 3u * PageBytes;
    Expect(pages.MarkShared(first + 5u, Pages * PageBytes - 5u) == Pages - 1u, "a range marks every page it touches once");
    for (std::uint64_t page = 0; page < Pages; ++page) Expect(pages.SharedPage(first + page * PageBytes), "each page of the range is shared");
    Expect(!pages.SharedPage(first - PageBytes) && !pages.SharedPage(first + Pages * PageBytes), "the pages around the range are not");
}

void testAskedPagesStayAwake() {
    SleepBench bench(2);
    std::vector<std::uint64_t> noted;
    bench.table.SetWakeNote([&](std::uint64_t address) {
        Expect(bench.table.SleepingIn(address, PageBytes), "a page still counts as asleep while its waking is noted");
        noted.push_back(address);
    });
    bench.Frames(PageTable::UnreadFrames * 3u);
    Expect(bench.table.AskedAsleep(Base, PageBytes) && !bench.table.AskedAsleep(Base + PageBytes, PageBytes), "whoever asks about a sleeping page hears that it may have changed");
    Expect(noted.empty(), "asking does not wake a page by itself");
    static_cast<void>(bench.Read(0));
    Expect(noted.size() == 1 && noted.front() == Base, "a page that wakes is noted once");
    for (std::uint32_t frame = 0; frame < PageTable::UnreadFrames * 4u; ++frame) {
        bench.Frames(1);
        Expect(!bench.table.AskedAsleep(Base, PageBytes), "a page somebody asks about every frame does not fall asleep");
    }
    bench.table.Watch(Base, PageBytes);
    bench.Frames(PageTable::UnreadFrames * 4u);
    Expect(!bench.table.AnySleeping(), "a page with a standing reader never sleeps");
}

void testOpenPagesLeftForTheFrame() {
    SleepBench bench(3);
    const auto page = Base + PageBytes;
    const auto collect = [&] {
        const bool found = SleepBench::Holds(bench.Submission(), 1);
        bench.table.ForgetLeft();
        return found;
    };
    const auto frames = [&](std::uint32_t count) {
        for (std::uint32_t frame = 0; frame < count; ++frame) {
            bench.table.AdvanceFrame();
            bench.Write(1);
            Expect(collect(), "the first collection of a frame looks at every open page");
            static_cast<void>(bench.Read(1));
        }
    };
    const auto leaves = [&] {
        frames(1);
        return !collect();
    };
    frames(PageTable::BusyAfterWrites + 1u);
    Expect(bench.table.StateOf(page) == PageState::CpuDirty && !bench.table.AnySleeping(), "a page that is written and read in every frame stays open and awake");
    const auto generation = bench.table.SleepGeneration();
    Expect(collect() && bench.table.SleepGeneration() != generation && bench.table.UnseenHalf(Base + 0x1234u) == Base, "before the first page of its 2 MiB is left, readers of unknown addresses can know of it");
    Expect(!collect() && !collect() && bench.table.Counts().busyLeftForFrame != 0u, "then later collections of the frame leave it");
    SleepBench::Spans unseen;
    bench.table.AppendSleeping(page, PageBytes, unseen);
    Expect(unseen.size() == 1u && unseen.front().first == page, "a list of changes names the page that was left");
    Expect(SleepBench::Holds(bench.Read(1), 1), "an operation that names the page gets it");
    Expect(bench.table.AskedAsleep(page, PageBytes) && !bench.table.AskedAsleep(Base, PageBytes), "a page that was left counts as changed for whoever asks");
    frames(1);
    Expect(!bench.table.AskedAsleep(page, PageBytes), "the next frame's first collection has seen it");
    Expect(collect(), "a page somebody asks about is collected every time");
    frames(PageTable::UnreadFrames * 2u);
    Expect(leaves(), "without a question it is left again");
    frames(1);
    bench.table.NoteMirrorAhead(page, PageBytes);
    Expect(collect(), "a page the mirror is ahead of is not left");
    static_cast<void>(bench.table.TakeMirrorAhead(page));
    frames(PageTable::BusyAfterWrites + 1u);
    Expect(leaves(), "afterwards it is");
    bench.table.KeepAwake(Base);
    Expect(bench.table.UnseenHalf(Base) == 0u && !leaves(), "memory near pointers of unknown reach is collected every time");
}

void testAWatchedPageIsNeverLeft() {
    SleepBench bench(2);
    const auto twice = [&] {
        bench.table.AdvanceFrame();
        bench.Write(1);
        static_cast<void>(bench.Submission());
        bench.table.ForgetLeft();
        static_cast<void>(bench.Read(1));
        static_cast<void>(bench.Submission());
        return SleepBench::Holds(bench.Submission(), 1);
    };
    for (std::uint32_t frame = 0; frame <= PageTable::BusyAfterWrites; ++frame) static_cast<void>(twice());
    Expect(!twice(), "an open page is left");
    bench.table.Watch(Base + PageBytes, PageBytes);
    Expect(twice() && twice(), "one whose changes somebody follows is not");
}

void testRegionsKeptAwake() {
    SleepBench bench(2);
    bench.Frames(PageTable::UnreadFrames * 3u);
    Expect(bench.table.UnseenHalf(Base + 0x123456u) == Base && bench.table.UnseenHalf(Base + HalfRegionBytes) == 0u, "a pointer finds the 2 MiB with sleeping pages it points into");
    bench.table.KeepAwake(Base + 0x123456u);
    static_cast<void>(bench.Read(0));
    bench.Frames(PageTable::UnreadFrames * 3u);
    Expect(!bench.table.AnySleeping(), "pages beside memory with unknown readers never sleep");
    SleepBench plain(2, false);
    plain.Frames(PageTable::UnreadFrames * 3u);
    Expect(!plain.table.AnySleeping(), "nothing sleeps unless it is switched on");
}

void testMemoryWrittenNowAndThenStaysAwake() {
    SleepBench bench(3);
    for (std::uint32_t frame = 0; frame < PageTable::UnreadFrames * 12u; ++frame) {
        bench.table.AdvanceFrame();
        if (frame % 4u == 0u) bench.Write(0);
        bench.Write(1);
        const auto found = bench.Submission();
        if (frame % 4u == 0u) Expect(SleepBench::Holds(found, 0), "a page written in every fourth frame goes over with the collection of its frame");
    }
    Expect(!bench.Sleeps(0) && bench.Sleeps(1), "only a page changed in several of the last frames falls asleep");
}

void testSleepPausesWhereLittleSleeps() {
    SleepBench bench(3, true, 100);
    bench.Frames(PageTable::UnreadFrames * 3u);
    Expect(bench.Sleeps(0), "a page sleeps at first");
    const auto rounds = PageTable::UnreadFrames * (PageTable::PoorSleepRounds + 2u);
    bool reported = false;
    for (std::uint32_t frame = 0; frame < rounds; ++frame) {
        bench.table.AdvanceFrame();
        bench.Write(0);
        const auto slept = bench.Sleeps(0);
        const auto found = bench.Submission();
        if (slept && !bench.Sleeps(0)) reported = SleepBench::Holds(found, 0);
    }
    Expect(reported && !bench.table.AnySleeping(), "where few pages sleep they all wake with a collection that takes them");
    bench.Frames(PageTable::UnreadFrames * 4u);
    Expect(!bench.table.AnySleeping(), "and nothing sleeps for a while");
    bench.Frames(PageTable::RestFrames);
    Expect(bench.table.AnySleeping(), "after the pause it is tried again");
}

void testFilterNeverHidesASleeper() {
    constexpr std::uint64_t Far = Base + (std::uint64_t{4096} << 21u);
    PageTable table;
    table.SetSleeping(true);
    std::vector<ProtectionChange> changes;
    const PageTable::WriteCheck written = [](std::uint64_t, bool) { return true; };
    static_cast<void>(table.Register(Base, PageBytes));
    static_cast<void>(table.Register(Far, PageBytes));
    static_cast<void>(table.ConsumeDirty(changes, written));
    const auto write = [&](std::uint64_t address) {
        changes.clear();
        if (table.StateOf(address) == PageState::CpuClean) static_cast<void>(table.HandleWrite(address, changes));
    };
    for (std::uint32_t frame = 0; frame < PageTable::UnreadFrames * 4u; ++frame) {
        table.AdvanceFrame();
        write(Base);
        write(Far);
        changes.clear();
        static_cast<void>(table.ConsumeDirty(changes, written));
    }
    Expect(table.SleepingIn(Base, PageBytes) && table.SleepingIn(Far, PageBytes) && table.SleepingCount() == 2u, "two pages that share a place in the filter both sleep");
    Expect(table.SleepingIn(Base, std::uint64_t{16384} << 21u) && !table.SleepingIn(Base + HalfRegionBytes, HalfRegionBytes), "a range wider than the filter is searched, a block without a sleeper is not");
    const std::vector<std::pair<std::uint64_t, std::uint64_t>> span{{Base, PageBytes}};
    changes.clear();
    static_cast<void>(consumeIn(table, span, changes, written));
    Expect(!table.SleepingIn(Base, PageBytes) && table.SleepingIn(Far, PageBytes) && table.UnseenHalf(Far) == Far && table.UnseenHalf(Base) == 0u, "waking one leaves the other asleep");
}

void testMemoryWrittenEveryThirdFrameFallsAsleep() {
    const auto sleeps = [](int afterWrites) {
        SleepBench bench(1, true, 0, afterWrites);
        for (std::uint32_t frame = 0; frame < PageTable::UnreadFrames * 6u; ++frame) {
            bench.table.AdvanceFrame();
            if (frame % 3u == 0u) bench.Write(0);
            static_cast<void>(bench.Submission());
        }
        return bench.Sleeps(0);
    };
    Expect(sleeps(2), "a page of three sets that take turns falls asleep if two writes in eight frames are enough");
    Expect(!sleeps(3), "with three writes in eight frames asked for it stays awake");
}

void testPagesWokenAheadMaySleepAgain() {
    const auto sleepsAgain = [](bool ahead) {
        SleepBench bench(1);
        const auto quietFrames = [&](std::uint32_t frames) {
            for (std::uint32_t frame = 0; frame < frames; ++frame) {
                bench.table.AdvanceFrame();
                bench.Write(0);
                static_cast<void>(bench.Submission());
            }
        };
        quietFrames(PageTable::UnreadFrames * 3u);
        Expect(bench.Sleeps(0), "the page sleeps before it is read");
        if (ahead) {
            const PageTable::WakesAhead helper;
            Expect(!bench.Read(0).empty(), "a read ahead of the recorder reports the page");
        } else {
            Expect(!bench.Read(0).empty(), "the recorder's read reports the page");
        }
        Expect(!bench.Sleeps(0), "a read wakes it either way");
        quietFrames(PageTable::UnreadFrames * 3u);
        return bench.Sleeps(0);
    };
    Expect(sleepsAgain(true), "a page a helper woke may sleep again once it goes unread");
    Expect(!sleepsAgain(false), "a page the recorder had to wake stays awake for longer");
}

void testPagesWokenOftenStayAwakeLonger() {
    SleepBench bench(2);
    std::uint32_t frames = 0;
    std::vector<std::uint32_t> woken;
    const auto step = [&](bool reads) {
        bench.table.AdvanceFrame();
        ++frames;
        bench.Write(0);
        static_cast<void>(bench.Submission());
        if (!reads || !bench.Sleeps(0)) return;
        static_cast<void>(bench.Read(0));
        woken.push_back(frames);
    };
    while (frames < SleepBench::Restless) step(frames % (PageTable::UnreadFrames * 4u) == 0u);
    Expect(woken.size() == 2u, "a page that is read again and again is woken twice, then it stays awake");
    const auto count = woken.size();
    while (frames < SleepBench::Restless * 2u) step(frames % (SleepBench::Woken * 3u) == 0u);
    Expect(woken.size() >= count + 2u, "a page that is read once in a while sleeps in between");
}

void testEachHalfWithItsFirstSleeperIsNoticed() {
    constexpr std::uint64_t Other = HalfRegionBytes / PageBytes;
    SleepBench bench(2 * Other);
    const auto frames = [&](bool both) {
        for (std::uint32_t frame = 0; frame < PageTable::UnreadFrames * 3u; ++frame) {
            bench.table.AdvanceFrame();
            bench.Write(0);
            if (both) bench.Write(Other);
            static_cast<void>(bench.Submission());
        }
    };
    const auto none = bench.table.SleepGeneration();
    frames(false);
    const auto one = bench.table.SleepGeneration();
    Expect(bench.Sleeps(0) && !bench.Sleeps(Other) && one != none, "the first sleeper of a half is noticed");
    Expect(bench.table.UnseenHalf(Base) == Base && bench.table.UnseenHalf(Base + HalfRegionBytes) == 0u, "the other half has none");
    frames(true);
    Expect(bench.Sleeps(Other) && bench.table.SleepGeneration() != one && bench.table.UnseenHalf(Base + HalfRegionBytes) == Base + HalfRegionBytes, "and so is the first of the other half beside it");
}

void testAQuestionAboutACopyIsNoRead() {
    const auto sleeps = [](bool reads) {
        SleepBench bench(1);
        const SleepBench::Spans span{{Base, PageBytes}};
        for (std::uint32_t frame = 0; frame < PageTable::UnreadFrames * 6u; ++frame) {
            bench.table.AdvanceFrame();
            bench.Write(0);
            static_cast<void>(bench.Submission());
            static_cast<void>(bench.table.AlreadyCheckedIn(span, 1u, 1024u, true, reads));
        }
        return bench.Sleeps(0);
    };
    Expect(!sleeps(true), "a question on behalf of a read keeps a page awake");
    Expect(sleeps(false), "a question that only chooses between a copy and the mirror does not");
}

void testUnregisteredPagesLeaveNoSleeper() {
    SleepBench bench(2);
    bench.Frames(PageTable::UnreadFrames * 3u);
    Expect(bench.Sleeps(0), "the page sleeps before it is unmapped");
    static_cast<void>(bench.table.Unregister(Base, 2 * PageBytes));
    Expect(!bench.table.AnySleeping() && bench.Submission().empty(), "unmapped memory leaves no sleeping page behind");
}

void testReadersNeverMissAWrite() {
    constexpr std::uint32_t Pages = 24;
    constexpr std::uint32_t Rounds = 60000;
    PageTable table;
    table.SetSleeping(true, {.restlessFrames = 16u});
    std::vector<ProtectionChange> first;
    static_cast<void>(table.Register(Base, Pages * PageBytes));
    std::array<std::atomic<std::uint32_t>, Pages> memory{};
    std::array<std::atomic<std::uint32_t>, Pages> mirror{};
    const PageTable::WriteCheck written = [&](std::uint64_t page, bool proven) {
        const auto slot = page - Base / PageBytes;
        return proven || memory[slot].load(std::memory_order_acquire) != mirror[slot].load(std::memory_order_acquire);
    };
    std::mutex copies;
    const auto upload = [&](const std::vector<DirtyRange>& ranges) {
        for (const auto& range : ranges) {
            for (auto address = range.address; address < range.address + range.size; address += PageBytes) {
                const auto slot = (address - Base) / PageBytes;
                if (slot < Pages) mirror[slot].store(memory[slot].load(std::memory_order_acquire), std::memory_order_release);
            }
        }
    };
    {
        std::lock_guard lock(copies);
        upload(table.ConsumeDirty(first, written));
    }
    std::atomic<bool> stops{false};
    std::thread lane([&] {
        while (!stops.load(std::memory_order_acquire)) {
            std::vector<ProtectionChange> changes;
            {
                std::lock_guard lock(copies);
                upload(table.ConsumeDirty(changes, written));
            }
            std::this_thread::yield();
        }
    });
    std::mt19937 random(11);
    std::uint64_t stale = 0;
    std::uint64_t asleep = 0;
    for (std::uint32_t round = 0; round < Rounds; ++round) {
        const auto slot = random() % (round % 8u == 0u ? Pages : 2u);
        const auto address = Base + slot * PageBytes;
        {
            std::lock_guard lock(copies);
            std::vector<ProtectionChange> changes;
            if (round % 8u == 0u) {
                table.AdvanceFrame();
                upload(table.ConsumeDirty(changes, written));
                changes.clear();
            }
            if (table.StateOf(address) == PageState::CpuClean) static_cast<void>(table.HandleWrite(address, changes));
            memory[slot].store(round + 1u, std::memory_order_release);
        }
        if (random() % 256u != 0u) continue;
        const auto wanted = random() % 2u;
        const std::vector<std::pair<std::uint64_t, std::uint64_t>> span{{Base + wanted * PageBytes, PageBytes}};
        std::lock_guard lock(copies);
        asleep += table.SleepingIn(span.front().first, PageBytes) ? 1u : 0u;
        if (!table.NoDirtyIn(span, 16u)) {
            std::vector<ProtectionChange> changes;
            upload(consumeIn(table, span, changes, written));
        }
        if (mirror[wanted].load(std::memory_order_acquire) != memory[wanted].load(std::memory_order_acquire)) ++stale;
    }
    stops.store(true, std::memory_order_release);
    lane.join();
    Expect(stale == 0, "an operation never reads bytes from before a write to a sleeping page");
    Expect(table.Counts().fellAsleep > Pages && asleep > Pages, "pages fall asleep and are read asleep during the test");
}

void testPagesCheckedEarlyCostNoSlice() {
    constexpr std::uint64_t Pages = 40u;
    PageTable table;
    std::vector<ProtectionChange> changes;
    const auto addressOf = [](std::uint64_t page) { return Base + page * 32u * PageBytes; };
    for (std::uint64_t page = 0; page < Pages; ++page) table.Register(addressOf(page), PageBytes);
    table.AdvanceFrame();
    static_cast<void>(table.ConsumeDirty(changes));
    for (int frame = 0; frame < 3; ++frame) {
        table.AdvanceFrame();
        for (std::uint64_t page = 0; page < Pages; ++page) {
            if (table.StateOf(addressOf(page)) == PageState::CpuClean) table.HandleWrite(addressOf(page), changes);
        }
        static_cast<void>(table.ConsumeDirty(changes, [](std::uint64_t, bool) { return true; }));
    }
    table.NoteGpuWritten(addressOf(3u), PageBytes);
    table.AdvanceFrame();
    EarlyChecks early;
    early.pages = table.BusyPages();
    Expect(early.pages.size() == Pages, "every page written in three frames is busy");
    if (early.pages.size() != Pages) return;
    early.results.assign(Pages, EarlyCheck::Same);
    early.results[7] = EarlyCheck::Changed;
    early.results[30] = EarlyCheck::Unknown;
    std::vector<std::uint64_t> asked;
    std::vector<std::uint64_t> announced;
    const PageTable::WriteCheck written = [&](std::uint64_t page, bool isProven) {
        if (!isProven) asked.push_back(page);
        return true;
    };
    const TakeNotice notice{&announced, [](void* context, std::span<const std::uint64_t> pages) {
        auto& seen = *static_cast<std::vector<std::uint64_t>*>(context);
        seen.insert(seen.end(), pages.begin(), pages.end());
    }};
    const std::vector<std::uint64_t> needed{early.pages[3], early.pages[7], early.pages[30]};
    ConsumeSlice slice{3u};
    slice.early = &early;
    Expect(table.ConsumeDirty(changes, written, notice, &slice).size() == 3u && asked == needed && announced == needed, "a slice takes only pages not known to be unchanged, and those the GPU wrote");
    Expect(slice.more, "the pages behind the last one taken are left");
    Expect(table.ConsumeDirty(changes, written, notice, &slice).empty() && !slice.more && asked == needed && announced == needed, "unchanged pages are passed over in one step");
    Expect(table.StateOf(addressOf(20u)) == PageState::CpuDirty && !table.BusyHashDue(), "unchanged pages stay open and are done for this frame");
    asked.clear();
    int frames = 0;
    for (; frames < 16 && !table.BusyPages().empty(); ++frames) {
        table.AdvanceFrame();
        early.pages = table.BusyPages();
        early.results.assign(early.pages.size(), EarlyCheck::Same);
        ConsumeSlice whole;
        whole.early = &early;
        static_cast<void>(table.ConsumeDirty(changes, [](std::uint64_t, bool) { return false; }, {}, &whole));
    }
    Expect(table.BusyPages().empty() && table.StateOf(addressOf(20u)) == PageState::CpuClean, "pages that stay unchanged are watched by faults again");
}

struct BusyTable {
    static constexpr std::uint64_t Pages = 6u;
    PageTable table;
    std::vector<ProtectionChange> changes;
    EarlyChecks early;

    static std::uint64_t AddressOf(std::uint64_t page) { return Base + page * 32u * PageBytes; }
    static std::vector<std::pair<std::uint64_t, std::uint64_t>> SpanOf(std::uint64_t page) { return {{AddressOf(page), PageBytes}}; }

    explicit BusyTable(bool sleeps = false) {
        table.SetSleeping(sleeps);
        for (std::uint64_t page = 0; page < Pages; ++page) table.Register(AddressOf(page), PageBytes);
        table.AdvanceFrame();
        static_cast<void>(table.ConsumeDirty(changes));
        for (int frame = 0; frame < 3; ++frame) {
            table.AdvanceFrame();
            for (std::uint64_t page = 0; page < Pages; ++page) {
                if (table.StateOf(AddressOf(page)) == PageState::CpuClean) table.HandleWrite(AddressOf(page), changes);
            }
            static_cast<void>(table.ConsumeDirty(changes, [](std::uint64_t, bool) { return true; }));
        }
        Expect(table.BusyPages().size() == Pages, "every page written in three frames is busy");
    }

    std::vector<DirtyRange> Collect(std::uint64_t epoch, std::vector<EarlyCheck> results) {
        early.pages.clear();
        for (std::uint64_t page = 0; page < Pages; ++page) early.pages.push_back(AddressOf(page) / PageBytes);
        early.results = std::move(results);
        ConsumeSlice slice;
        slice.early = &early;
        slice.checkedEpoch = epoch;
        std::size_t at = 0;
        return table.ConsumeDirty(changes, [&](std::uint64_t page, bool) { return early.Of(page, at) == EarlyCheck::Changed; }, {}, &slice);
    }
};

void testChecksOfTheCollectionCount() {
    using enum EarlyCheck;
    BusyTable busy;
    auto& table = busy.table;
    table.AdvanceFrame();
    Expect(busy.Collect(40u, {Same, Changed, Unknown, Same, Same, Same}).size() == 1u, "the first collection of a frame hands on what changed");
    Expect(table.AlreadyCheckedIn(BusyTable::SpanOf(0u), 40u) && table.AlreadyCheckedIn(BusyTable::SpanOf(1u), 40u), "its pages count as checked for submissions made before it, unchanged or handed on");
    Expect(!table.AlreadyCheckedIn(BusyTable::SpanOf(2u), 40u), "a page it could not judge does not");
    Expect(!table.AlreadyCheckedIn(BusyTable::SpanOf(0u), 41u) && !table.AlreadyCheckedIn(BusyTable::SpanOf(1u), 41u), "a later submission needs its own check");
    Expect(busy.Collect(50u, {Same, Unknown, Unknown, Changed, Unknown, Unknown}) == std::vector<DirtyRange>{{BusyTable::AddressOf(3u), PageBytes}}, "a later collection of the frame hands on a page it knows changed");
    Expect(table.AlreadyCheckedIn(BusyTable::SpanOf(0u), 50u) && table.AlreadyCheckedIn(BusyTable::SpanOf(3u), 50u) && !table.AlreadyCheckedIn(BusyTable::SpanOf(4u), 50u), "it counts for the pages it checked");
    Expect(table.BusyPages().size() == BusyTable::Pages, "all of them stay open");
    const PageTable::ConsumeCallbacks operation{nullptr, [](void*, std::uint64_t, bool, std::size_t) { return false; }, nullptr, 60u, 60u};
    static_cast<void>(table.ConsumeDirtyIn(BusyTable::SpanOf(5u), busy.changes, operation));
    Expect(table.AlreadyCheckedIn(BusyTable::SpanOf(5u), 60u), "an operation checks a page for a later submission");
    static_cast<void>(busy.Collect(55u, {Unknown, Unknown, Unknown, Unknown, Same, Unknown}));
    Expect(!table.AlreadyCheckedIn(BusyTable::SpanOf(4u), 60u) && table.AlreadyCheckedIn(BusyTable::SpanOf(5u), 60u), "a collection that began before that adds nothing to the later checks");
}

void testReadsAnsweredByChecksKeepPagesAwake() {
    using enum EarlyCheck;
    BusyTable busy(true);
    auto& table = busy.table;
    std::vector<std::pair<std::uint64_t, std::uint64_t>> dirty;
    std::uint64_t quiet = 0;
    std::uint64_t locked = 0;
    bool answered = true;
    for (std::uint64_t frame = 1; frame <= 6u * PageTable::UnreadFrames; ++frame) {
        table.AdvanceFrame();
        for (std::uint64_t page = 0; page < BusyTable::Pages; ++page) {
            if (table.StateOf(BusyTable::AddressOf(page)) == PageState::CpuClean) table.HandleWrite(BusyTable::AddressOf(page), busy.changes);
        }
        static_cast<void>(busy.Collect(100u + frame, std::vector<EarlyCheck>(BusyTable::Pages, Changed)));
        const std::vector<std::pair<std::uint64_t, std::uint64_t>> read{{BusyTable::AddressOf(1u) + 16u, 64u}};
        table.DirtyRangesIn(read, true, dirty, quiet, locked, 100u + frame);
        answered = answered && dirty.empty();
    }
    Expect(answered, "a check of the collection answers the operation that reads the page");
    Expect(!table.SleepingIn(BusyTable::AddressOf(1u), PageBytes), "a page whose reads are answered that way stays awake");
    Expect(table.SleepingIn(BusyTable::AddressOf(4u), PageBytes), "a page nobody reads falls asleep");
}

void testUnregisterClearsGpuWrittenAndShared() {
    PageTable table;
    std::vector<ProtectionChange> changes;
    static_cast<void>(table.Register(Base, 2 * PageBytes));
    static_cast<void>(table.ConsumeDirty(changes));
    table.NoteGpuWritten(Base, PageBytes);
    static_cast<void>(table.MarkShared(Base, PageBytes));
    const auto epochBefore = table.GpuWrittenEpoch();
    Expect(table.GpuWrittenIn(Base, PageBytes) && table.SharedPage(Base), "page starts marked gpu-written and shared");
    const auto reopen = table.Unregister(Base, PageBytes);
    Expect(reopen == std::vector<ProtectionChange>{{Base, PageBytes, Protection::ReadWrite}}, "unregister reopens clean pages to read-write");
    Expect(table.StateOf(Base) == PageState::Untracked && table.StateOf(Base + PageBytes) == PageState::CpuClean, "unregister resets only the requested span");
    Expect(!table.GpuWrittenIn(Base, PageBytes) && !table.SharedPage(Base) && table.GpuWrittenEpoch() != epochBefore, "unregister clears gpu-written and shared bits and bumps epoch");
    static_cast<void>(table.Register(Base, PageBytes));
    Expect(table.StateOf(Base) == PageState::CpuDirty, "re-registering after unregister marks the page dirty for fresh upload");
    changes.clear();
    const auto dirty = table.ConsumeDirty(changes);
    Expect(dirty == std::vector<DirtyRange>{{Base, PageBytes}} && table.StateOf(Base) == PageState::CpuClean, "the remapped page uploads once and rearms clean");
}

int main() {
    testUnregisterClearsGpuWrittenAndShared();
    testUnreadPagesFallAsleep();
    testSleepingPagesWakeForReads();
    testOpenPagesLeftForTheFrame();
    testAWatchedPageIsNeverLeft();
    testRegionsKeptAwake();
    testSharedMarksAreExact();
    testAskedPagesStayAwake();
    testMemoryWrittenNowAndThenStaysAwake();
    testSleepPausesWhereLittleSleeps();
    testFilterNeverHidesASleeper();
    testMemoryWrittenEveryThirdFrameFallsAsleep();
    testAQuestionAboutACopyIsNoRead();
    testPagesWokenAheadMaySleepAgain();
    testPagesWokenOftenStayAwakeLonger();
    testEachHalfWithItsFirstSleeperIsNoticed();
    testUnregisteredPagesLeaveNoSleeper();
    testReadersNeverMissAWrite();
    testOpenGpuWritesChangeNothing();
    testSlicesTakeEveryPageOnce();
    testWholeConsumeTakesOverAWalk();
    testSlicesHashEveryBusyPage();
    testPagesCheckedEarlyCostNoSlice();
    testChecksOfTheCollectionCount();
    testReadsAnsweredByChecksKeepPagesAwake();
    testBusyCheckServesEarlierFloors();
    testLaterWritesNeedNoCheck();
    testUnprovenPageMarkedBusyCheckedInSameEpoch();
    testSharedPagesStayOpenWhileWritten();
    testDrawnPagesCloseAtEveryConsume();
    testPageHashesAgreeWithAMap();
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
