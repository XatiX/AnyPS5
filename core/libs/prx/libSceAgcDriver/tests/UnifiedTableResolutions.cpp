#include "prx/libSceAgcDriver/Unified/include/TableResolutions.hpp"
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <memory>
#include <thread>
#include <vector>

using namespace AgcDriver::Unified;
using ShaderRecompiler::DescriptorValue;
using ShaderRecompiler::ImageTableColumnSnapshot;
using ShaderRecompiler::ResolvedImageTables;
using ShaderRecompiler::ResourceSnapshot;
using ShaderRecompiler::SharedValues;
using ShaderRecompiler::ShaderInfo;

namespace {

int failures = 0;

void Expect(bool condition, const char* what) {
    if (condition) return;
    std::fprintf(stderr, "FAIL: %s\n", what);
    ++failures;
}

ImageTableColumnSnapshot Column(std::uint32_t word) {
    ImageTableColumnSnapshot column;
    column.base = 0x1000u;
    column.size = 0x100u;
    column.keys = 1u;
    column.codes = SharedValues<std::uint32_t>(std::vector<std::uint32_t>{0u});
    DescriptorValue value;
    value.dwords[0] = word;
    value.dwordCount = 8u;
    column.words = SharedValues<DescriptorValue>(std::vector<DescriptorValue>{value});
    return column;
}

ResourceSnapshot Snapshot(std::uint32_t word) {
    ResourceSnapshot snapshot;
    snapshot.tables.tables.push_back(Column(word));
    return snapshot;
}

struct Counter {
    int calls = 0;
    Tables::TableResolutions::Resolve Resolve() {
        return [this] {
            ++calls;
            return std::make_shared<const ResolvedImageTables>();
        };
    }
};

void testSameColumnsHit() {
    Tables::TableResolutions memo;
    Counter counter;
    const ShaderInfo info;
    const auto snapshot = Snapshot(1u);
    const auto first = memo.Find(info, snapshot, 7u, counter.Resolve());
    const auto second = memo.Find(info, snapshot, 7u, counter.Resolve());
    Expect(first != nullptr && first == second && counter.calls == 1, "the same captured columns reuse the resolution");
    Expect(memo.Counts().hits == 1u && memo.Counts().fresh == 1u, "a first resolution is new and the second a hit");
}

void testContentMatchesNewStorage() {
    Tables::TableResolutions memo;
    Counter counter;
    const ShaderInfo info;
    const auto first = memo.Find(info, Snapshot(1u), 7u, counter.Resolve());
    const auto copy = memo.Find(info, Snapshot(1u), 7u, counter.Resolve());
    Expect(copy == first && counter.calls == 1 && memo.Counts().contentHits == 1u, "a new capture of the same words reuses the resolution");
    Tables::TableResolutions storage(Tables::ResolutionBytes, false);
    static_cast<void>(storage.Find(info, Snapshot(1u), 7u, counter.Resolve()));
    static_cast<void>(storage.Find(info, Snapshot(1u), 7u, counter.Resolve()));
    Expect(counter.calls == 3 && storage.Counts().changed == 1u, "matching by storage alone resolves a new capture again");
}

void testChangedWordsResolveAgain() {
    Tables::TableResolutions memo;
    Counter counter;
    const ShaderInfo info;
    static_cast<void>(memo.Find(info, Snapshot(1u), 7u, counter.Resolve()));
    static_cast<void>(memo.Find(info, Snapshot(2u), 7u, counter.Resolve()));
    static_cast<void>(memo.Find(info, Snapshot(1u), 8u, counter.Resolve()));
    Expect(counter.calls == 3 && memo.Counts().changed == 1u && memo.Counts().fresh == 2u, "changed words and another variant resolve again");
    static_cast<void>(memo.Find(info, Snapshot(1u), 7u, counter.Resolve()));
    Expect(counter.calls == 3, "an earlier resolution of the variant is still held");
}

void testEntriesPerVariantAreBounded() {
    Tables::TableResolutions memo;
    Counter counter;
    const ShaderInfo info;
    for (std::uint32_t word = 0; word < Tables::ResolutionKeyEntries + 4u; ++word) static_cast<void>(memo.Find(info, Snapshot(word), 7u, counter.Resolve()));
    Expect(memo.Counts().held == Tables::ResolutionKeyEntries && memo.Counts().evicted == 4u, "one variant holds a bounded number of resolutions");
    const auto calls = counter.calls;
    static_cast<void>(memo.Find(info, Snapshot(Tables::ResolutionKeyEntries + 3u), 7u, counter.Resolve()));
    Expect(counter.calls == calls, "the most recent resolutions are kept");
    static_cast<void>(memo.Find(info, Snapshot(0u), 7u, counter.Resolve()));
    Expect(counter.calls == calls + 1, "the oldest resolutions are evicted");
}

void testByteBudgetEvictsOldest() {
    Tables::TableResolutions memo(1u << 12u);
    Counter counter;
    const ShaderInfo info;
    for (std::uint64_t key = 1; key <= 64u; ++key) static_cast<void>(memo.Find(info, Snapshot(1u), key, counter.Resolve()));
    Expect(memo.Counts().bytes <= (1u << 12u) && memo.Counts().evicted != 0u, "the byte budget evicts the oldest resolutions");
    const auto calls = counter.calls;
    static_cast<void>(memo.Find(info, Snapshot(1u), 64u, counter.Resolve()));
    Expect(counter.calls == calls, "the newest resolution survives the budget");
    static_cast<void>(memo.Find(info, Snapshot(1u), 1u, counter.Resolve()));
    Expect(counter.calls == calls + 1, "the oldest resolution is evicted by the budget");
}

void testIdleResolutionsAreDropped() {
    Tables::TableResolutions memo(Tables::ResolutionBytes, true, 8u);
    Counter counter;
    const ShaderInfo info;
    static_cast<void>(memo.Find(info, Snapshot(1u), 1u, counter.Resolve()));
    for (int round = 0; round < 32; ++round) static_cast<void>(memo.Find(info, Snapshot(1u), 2u, counter.Resolve()));
    Expect(memo.Counts().held == 1u && memo.Counts().evicted == 1u, "a resolution not returned for the idle span is dropped");
    const auto calls = counter.calls;
    static_cast<void>(memo.Find(info, Snapshot(1u), 2u, counter.Resolve()));
    Expect(counter.calls == calls, "a resolution in use survives the idle check");
    static_cast<void>(memo.Find(info, Snapshot(1u), 1u, counter.Resolve()));
    Expect(counter.calls == calls + 1, "a dropped resolution is resolved again");
    const auto held = memo.Find(info, Snapshot(1u), 3u, counter.Resolve());
    for (int round = 0; round < 32; ++round) static_cast<void>(memo.Find(info, Snapshot(1u), 2u, counter.Resolve()));
    const auto afterHeld = counter.calls;
    Expect(memo.Find(info, Snapshot(1u), 3u, counter.Resolve()) == held && counter.calls == afterHeld, "a resolution held elsewhere survives the idle span");
}

void testIdleResolutionsAreDroppedOneAtATime() {
    Tables::TableResolutions memo(Tables::ResolutionBytes, true, 32u);
    Counter counter;
    const ShaderInfo info;
    std::uint64_t heldWhileFreed = 0;
    int freed = 0;
    const auto resolve = [&] {
        const auto made = counter.Resolve()();
        return std::shared_ptr<const ResolvedImageTables>(made.get(), [&, made](const ResolvedImageTables*) {
            heldWhileFreed = memo.Counts().held;
            ++freed;
        });
    };
    for (std::uint64_t key = 1; key <= 8u; ++key) static_cast<void>(memo.Find(info, Snapshot(1u), key, resolve));
    int most = 0;
    for (int round = 0; round < 64; ++round) {
        const auto before = freed;
        static_cast<void>(memo.Find(info, Snapshot(1u), 9u, counter.Resolve()));
        most = std::max(most, freed - before);
    }
    Expect(freed == 8 && most == 1, "a find drops at most one idle resolution");
    Expect(heldWhileFreed == 1u, "a dropped resolution is freed without the memo's lock");
}

void testKeyBudgetProtectsOtherKeys() {
    Tables::TableResolutions memo(8192u);
    Counter counter;
    const ShaderInfo info;
    const auto keptOther = memo.Find(info, Snapshot(1u), 99u, counter.Resolve());
    for (std::uint32_t word = 0; word < 16u; ++word) static_cast<void>(memo.Find(info, Snapshot(word), 7u, counter.Resolve()));
    const auto callsBefore = counter.calls;
    Expect(memo.Find(info, Snapshot(1u), 99u, counter.Resolve()) == keptOther && counter.calls == callsBefore, "one mutating variant does not evict other active variants");
}

void testConcurrentFindsResolveOnce() {
    Tables::TableResolutions memo;
    const ShaderInfo info;
    std::atomic<int> calls{0};
    std::atomic<int> wrong{0};
    const auto run = [&] {
        for (std::uint32_t round = 0; round < 400u; ++round) {
            const std::uint64_t key = 1u + round % 8u;
            const auto found = memo.Find(info, Snapshot(round % 4u), key, [&] {
                ++calls;
                return std::make_shared<const ResolvedImageTables>();
            });
            if (found == nullptr) ++wrong;
        }
    };
    std::vector<std::thread> threads;
    for (int i = 0; i < 6; ++i) threads.emplace_back(run);
    for (auto& thread : threads) thread.join();
    Expect(wrong == 0 && calls == 8, "threads asking for the same tables share one resolution");
    Expect(memo.Counts().fresh == 8u && memo.Counts().held == 8u, "every resolution is held once");
}

void testDifferentTablesResolveTogether() {
    Tables::TableResolutions memo;
    const ShaderInfo info;
    std::atomic<int> resolving{0};
    std::atomic<int> together{0};
    const auto run = [&](std::uint32_t word) {
        static_cast<void>(memo.Find(info, Snapshot(word), 7u, [&] {
            ++resolving;
            const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(10);
            while (resolving.load() < 2 && std::chrono::steady_clock::now() < until) std::this_thread::yield();
            if (resolving.load() == 2) ++together;
            return std::make_shared<const ResolvedImageTables>();
        }));
    };
    std::thread first(run, 1u);
    std::thread second(run, 2u);
    first.join();
    second.join();
    Expect(together == 2, "one variant's different tables resolve at the same time");
    Expect(memo.Counts().held == 2u, "both resolutions are held");
}

void testConcurrentFindsSurviveEviction() {
    Tables::TableResolutions memo(1u << 12u);
    const ShaderInfo info;
    std::atomic<int> wrong{0};
    std::vector<std::thread> threads;
    for (std::uint32_t i = 0; i < 6u; ++i) threads.emplace_back([&, i] {
        for (std::uint32_t round = 0; round < 400u; ++round) {
            const auto found = memo.Find(info, Snapshot(round), 1u + (round + i) % 32u, [] { return std::make_shared<const ResolvedImageTables>(); });
            if (found == nullptr) ++wrong;
        }
    });
    for (auto& thread : threads) thread.join();
    Expect(wrong == 0 && memo.Counts().bytes <= (1u << 12u) && memo.Counts().evicted != 0u, "threads keep their resolutions while others evict");
}

}

int main() {
    testConcurrentFindsResolveOnce();
    testDifferentTablesResolveTogether();
    testConcurrentFindsSurviveEviction();
    testIdleResolutionsAreDropped();
    testIdleResolutionsAreDroppedOneAtATime();
    testKeyBudgetProtectsOtherKeys();
    testSameColumnsHit();
    testContentMatchesNewStorage();
    testChangedWordsResolveAgain();
    testEntriesPerVariantAreBounded();
    testByteBudgetEvictsOldest();
    if (failures != 0) return 1;
    std::printf("unified table resolution tests passed\n");
    return 0;
}
