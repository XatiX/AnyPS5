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
    static const int slots[5] = {};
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

}

int main() {
    testItemsComeOutInOrder();
    testPopWaitsForAPush();
    testCloseEndsAWait();
    testCollectLeadingDraws();
    if (failures != 0) return 1;
    std::printf("agc_unified_record_queue_tests passed\n");
    return 0;
}
