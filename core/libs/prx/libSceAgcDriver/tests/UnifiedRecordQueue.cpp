#include "prx/libSceAgcDriver/Unified/include/DepthExpand.hpp"
#include "prx/libSceAgcDriver/Unified/include/RecordQueue.hpp"
#include <chrono>
#include <cstdio>
#include <memory>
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

Loop::Item itemOf(std::uint64_t sequence, OpKind kind) {
    Loop::Item item;
    item.operation.sequence = sequence;
    item.operation.kind = kind;
    return item;
}

void testDepthBackingAliases() {
    const Images::DepthBacking source{{{0x10000, 0x10000}, {0x30000, 0x10000}, {0x50000, 0x8000}}};
    const Images::DepthBacking separate{{{0x20000, 0x10000}, {0x40000, 0x10000}, {0x58000, 0x8000}}};
    Expect(!Images::AliasesDepth(source, separate), "adjacent depth and metadata ranges remain distinct");
    for (const auto& plane : source) {
        auto alias = separate;
        alias[2].address = plane.address + plane.bytes - 1u;
        Expect(Images::AliasesDepth(source, alias), "a source plane must avoid another record's HTILE");
        Expect(Images::AliasesDepth(alias, source), "source HTILE must avoid another record's planes");
    }
    auto absent = separate;
    absent[2] = {0u, 0x100000};
    Expect(!Images::AliasesDepth(source, absent), "a zero metadata address is absent");
}

void testFailedExpandSeed() {
    struct Source {
        unsigned pending = 0;
        bool initialized = false;
        bool usable = true;
        bool CanExpand() const { return usable; }
        unsigned Aspects() const { return 3u; }
        bool Initialized() const { return initialized; }
        unsigned TakePlaneWrites() {
            const auto mask = pending;
            pending = 0;
            return mask;
        }
        void NotePlaneWrites(unsigned mask) { pending |= mask; }
        bool HasPendingUpdates() const { return pending != 0u; }
    } source;
    unsigned calls = 0;
    const auto fail = [&](unsigned mask) {
        ++calls;
        Expect(mask == 3u, "a fresh plane needs both aspects");
        return false;
    };
    Expect(!Images::SeedForExpand(source, fail) && !source.initialized && source.pending == 3u, "a refused fresh seed cannot create a clear");
    Expect(!Images::SeedForExpand(source, fail) && calls == 2, "a second expand retries a refused fresh seed");
    source.initialized = true;
    source.pending = 1;
    const auto refuseUpdate = [&](unsigned mask) {
        ++calls;
        Expect(mask == 1u, "only the pending plane is reseeded");
        return false;
    };
    Expect(!Images::SeedForExpand(source, refuseUpdate) && source.pending == 1u, "a failed reseed preserves its pending aspect");
    Expect(!Images::SeedForExpand(source, refuseUpdate) && calls == 4, "an initialized stale image cannot pass on reuse");
    Expect(!Images::SeedForExpand(source, [&](unsigned) {
        source.NotePlaneWrites(2u);
        return false;
    }) && source.pending == 3u, "retry retains concurrent writes to other aspects");
    Expect(!Images::SeedForExpand(source, [&](unsigned mask) {
        Expect(mask == 3u, "retry covers both writes");
        source.NotePlaneWrites(1u);
        return true;
    }), "a new write during a seed blocks the expand");
    Expect(Images::SeedForExpand(source, [](unsigned mask) { return mask == 1u; }), "a fresh retry permits expansion");
    source.usable = false;
    Expect(!Images::SeedForExpand(source, fail) && calls == 4, "a prior failed owner transfer blocks reuse");
}

void testItemsComeOutInOrder() {
    Loop::RecordQueue queue;
    queue.Push(itemOf(1, OpKind::Draw));
    queue.Push(itemOf(2, OpKind::LabelStore));
    queue.Push(itemOf(3, OpKind::Wait));
    const auto first = queue.Pop(std::chrono::milliseconds(0));
    const auto second = queue.Pop(std::chrono::milliseconds(0));
    const auto third = queue.Pop(std::chrono::milliseconds(0));
    Expect(first && first->operation.sequence == 1 && first->operation.kind == OpKind::Draw, "the first pushed item comes out first");
    Expect(second && second->operation.sequence == 2 && second->operation.kind == OpKind::LabelStore, "the second pushed item comes out second");
    Expect(third && third->operation.sequence == 3 && third->operation.kind == OpKind::Wait, "the third pushed item comes out third");
    Expect(!queue.Pop(std::chrono::milliseconds(0)).has_value(), "an empty queue gives nothing");
    const auto counts = queue.Counts();
    Expect(counts.pushed == 3 && counts.popped == 3 && counts.deepest == 3, "pushes, pops and depth are counted");
}

void testPopWaitsForAPush() {
    Loop::RecordQueue queue;
    std::thread producer([&] {
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
        queue.Push(itemOf(7, OpKind::Dispatch));
    });
    const auto item = queue.Pop(std::chrono::milliseconds(2000));
    producer.join();
    Expect(item && item->operation.sequence == 7, "a pop waits until an item is pushed");
}

std::shared_ptr<const Resolve::ResolvedDraw> standIn(const int& slot) {
    return std::shared_ptr<const Resolve::ResolvedDraw>(reinterpret_cast<const Resolve::ResolvedDraw*>(&slot), [](const Resolve::ResolvedDraw*) {});
}

void testCollectLeadingDraws() {
    static const int slots[7] = {};
    Loop::RecordQueue queue;
    auto first = itemOf(1, OpKind::Draw);
    first.resolved = standIn(slots[0]);
    auto dispatch = itemOf(2, OpKind::Dispatch);
    dispatch.resolved = standIn(slots[1]);
    auto unresolved = itemOf(3, OpKind::Draw);
    auto metadata = itemOf(4, OpKind::Draw);
    metadata.resolved = standIn(slots[2]);
    metadata.colorMetadataPass = std::shared_ptr<const AgcDriver::Graphics::ColorMetadataPass>(reinterpret_cast<const AgcDriver::Graphics::ColorMetadataPass*>(&slots[3]), [](const AgcDriver::Graphics::ColorMetadataPass*) {});
    auto last = itemOf(5, OpKind::Draw);
    last.resolved = standIn(slots[4]);
    auto expand = itemOf(8, OpKind::Draw);
    expand.resolved = standIn(slots[5]);
    expand.depthExpandPass = std::shared_ptr<const AgcDriver::Graphics::DepthExpandPass>(reinterpret_cast<const AgcDriver::Graphics::DepthExpandPass*>(&slots[6]), [](const AgcDriver::Graphics::DepthExpandPass*) {});
    Loop::RecordQueue expands;
    expands.Push(std::move(expand));
    std::vector<std::shared_ptr<const Resolve::ResolvedDraw>> draws;
    std::vector<std::pair<bool, std::shared_ptr<const Resolve::ResolvedDraw>>> operations;
    Expect(expands.CollectLeadingDraws(0, 16, draws) == 1 && draws.empty() && expands.CollectLeadingPipelineOps(0, 16, operations) == 1 && operations.empty(), "a depth expand pass is not collected as a draw");
    queue.Push(std::move(first));
    queue.Push(std::move(dispatch));
    queue.Push(std::move(unresolved));
    queue.Push(std::move(metadata));
    queue.Push(std::move(last));
    queue.Push(itemOf(6, OpKind::LabelStore));
    std::vector<std::shared_ptr<const Resolve::ResolvedDraw>> found;
    Expect(queue.CollectLeadingDraws(0, 16, found) == 6, "a scan within the limit looks at every queued operation");
    Expect(found.size() == 2 && found[0].get() == reinterpret_cast<const Resolve::ResolvedDraw*>(&slots[0]) && found[1].get() == reinterpret_cast<const Resolve::ResolvedDraw*>(&slots[4]), "only resolved draws that are not metadata passes are collected, in queue order");
    found.clear();
    Expect(queue.CollectLeadingDraws(1, 3, found) == 3 && found.empty(), "a scan starts after the skipped operations and stops at the limit");
    Expect(queue.CollectLeadingDraws(4, 16, found) == 2 && found.size() == 1 && found[0].get() == reinterpret_cast<const Resolve::ResolvedDraw*>(&slots[4]), "a later scan continues where the last one stopped");
    found.clear();
    Expect(queue.CollectLeadingDraws(6, 16, found) == 0 && found.empty(), "a scan past the end looks at nothing");
    auto pushed = itemOf(7, OpKind::DrawIndirect);
    pushed.resolved = standIn(slots[1]);
    queue.Push(std::move(pushed));
    Expect(queue.CollectLeadingDraws(6, 16, found) == 1 && found.size() == 1 && found[0].get() == reinterpret_cast<const Resolve::ResolvedDraw*>(&slots[1]), "an operation pushed after a scan is found by the next one");
    Expect(queue.Counts().popped == 0 && queue.Size() == 7, "scans do not take operations off the queue");
}

void testCloseEndsAWait() {
    Loop::RecordQueue queue;
    std::thread closer([&] {
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
        queue.Close();
    });
    const auto started = std::chrono::steady_clock::now();
    const auto item = queue.Pop(std::chrono::milliseconds(5000));
    closer.join();
    Expect(!item.has_value() && std::chrono::steady_clock::now() - started < std::chrono::milliseconds(2000), "closing the queue ends a waiting pop");
}

void testExpectedSubmissionsEndInOrder() {
    Loop::RecordQueue queue;
    const auto take = [&](std::uint64_t submission, OpKind kind) {
        auto item = itemOf(0, kind);
        item.operation.submission = submission;
        queue.Push(std::move(item));
        static_cast<void>(queue.TryPop());
    };
    Expect(!queue.ExpectedSubmission().has_value(), "a queue nobody submitted to expects nothing");
    queue.Expect(7);
    queue.Expect(9);
    Expect(queue.ExpectedSubmission() == 7u, "the oldest submission is expected first");
    take(7, OpKind::Dispatch);
    Expect(queue.ExpectedSubmission() == 7u, "a submission stays expected until its end is taken");
    take(7, OpKind::SubmissionEnd);
    Expect(queue.ExpectedSubmission() == 9u, "the end of a submission uncovers the next one");
    take(9, OpKind::SubmissionEnd);
    Expect(!queue.ExpectedSubmission().has_value(), "nothing is expected once every submission ended");
}

void testEarlierWorkIsHeldForABoundedTime() {
    using std::chrono::microseconds;
    const std::chrono::steady_clock::time_point start{};
    Loop::EarlierWork earlier(microseconds(100));
    Expect(earlier.Holds(5, start), "newer work waits for an earlier submission");
    Expect(earlier.Holds(5, start + microseconds(60)), "the wait goes on inside the limit");
    earlier.Clear();
    Expect(earlier.Holds(5, start + microseconds(500)), "time without a wait does not count");
    Expect(!earlier.Holds(5, start + microseconds(540)), "a submission holds others for the limit in all");
    Expect(!earlier.Holds(5, start + microseconds(550)), "a submission given up on holds nobody again");
    Expect(earlier.Holds(6, start + microseconds(560)), "the next submission gets its own limit");
    Expect(earlier.Holding() == 3u && earlier.GivenUp() == 1u, "waits and give-ups are counted");
    Loop::EarlierWork off(microseconds(0));
    Expect(!off.Holds(5, start), "a zero limit never holds");
}

}

int main() {
    testDepthBackingAliases();
    testFailedExpandSeed();
    testItemsComeOutInOrder();
    testPopWaitsForAPush();
    testCloseEndsAWait();
    testCollectLeadingDraws();
    testExpectedSubmissionsEndInOrder();
    testEarlierWorkIsHeldForABoundedTime();
    if (failures != 0) return 1;
    std::printf("agc_unified_record_queue_tests passed\n");
    return 0;
}
