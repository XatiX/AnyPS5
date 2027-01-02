#include "prx/libSceAgcDriver/Unified/include/PendingRanges.hpp"
#include <algorithm>
#include <array>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <random>
#include <span>
#include <thread>
#include <utility>
#include <vector>

using AgcDriver::Unified::Labels::PendingRanges;

namespace {

int failures = 0;

void Expect(bool condition, const char* what) {
    if (condition) return;
    std::fprintf(stderr, "FAIL: %s\n", what);
    ++failures;
}

void testEdges() {
    PendingRanges pending;
    Expect(!pending.Overlaps(0x1000, 8), "nothing pending overlaps nothing");
    pending.Note(0x1000, 8);
    Expect(pending.Overlaps(0x1000, 8) && pending.Overlaps(0x0fff, 2) && pending.Overlaps(0x1007, 1), "a pending range is found from every side");
    Expect(!pending.Overlaps(0x0ff8, 8) && !pending.Overlaps(0x1008, 8), "a neighbour in the same unit is not an overlap");
    Expect(!pending.Overlaps(0x1000, 0), "an empty question has no overlap");
    pending.Note(0x103c, 8);
    Expect(pending.Overlaps(0x103c, 1) && pending.Overlaps(0x1043, 1) && !pending.Overlaps(0x1044, 4), "a range over two units is found in both");
    Expect(!pending.Drop(0x1000, 4), "a range of another size is not dropped");
    Expect(pending.Drop(0x1000, 8) && !pending.Overlaps(0x1000, 8) && pending.Overlaps(0x1040, 1), "dropping one range keeps the other");
    Expect(pending.Drop(0x103c, 8) && pending.Size() == 0u, "the list ends empty");
    pending.Note(0x1000, 0);
    Expect(pending.Size() == 0u && !pending.Drop(0x1000, 0), "an empty range is never held");
}

void testEqualRanges() {
    PendingRanges pending;
    pending.Note(0x2000, 4);
    pending.Note(0x2000, 4);
    Expect(pending.Size() == 2u && pending.Drop(0x2000, 4) && pending.Overlaps(0x2000, 4), "an equal range pending twice stays after one drop");
    Expect(pending.Drop(0x2000, 4) && !pending.Overlaps(0x2000, 4) && !pending.Drop(0x2000, 4), "and is gone after the second");
}

void testWideRanges() {
    PendingRanges pending;
    constexpr auto Wide = PendingRanges::UnitBytes * PendingRanges::NarrowUnits * 4u;
    pending.Note(0x100000, Wide);
    Expect(pending.Overlaps(0x100000 + Wide - 1u, 1) && !pending.Overlaps(0x100000 + Wide, 1), "a wide range is found by a small question");
    pending.Note(0x900010, 4);
    Expect(pending.Overlaps(0x800000, 0x200000) && !pending.Overlaps(0xa00000, 0x200000), "a wide question finds a small range");
    Expect(pending.Drop(0x100000, Wide) && !pending.Overlaps(0x100000, 64) && pending.Overlaps(0x900010, 4), "dropping the wide range keeps the small one");
    Expect(pending.Drop(0x900010, 4) && !pending.Overlaps(0, ~std::uint64_t{0} / 2u), "nothing is left for the widest question");
}

void testAgainstList() {
    PendingRanges pending;
    std::vector<std::pair<std::uint64_t, std::uint64_t>> list;
    std::mt19937_64 random(20261227);
    constexpr std::array<std::uint64_t, 8> Sizes{1, 4, 8, 12, 64, 256, 4096, 70000};
    const auto size = [&] { return Sizes[random() % Sizes.size()]; };
    const auto address = [&] { return 0x10000u + random() % 0x40000u; };
    bool same = true;
    for (int step = 0; step < 200000 && same; ++step) {
        const auto choice = random() % 4u;
        if (choice == 0u && list.size() < 400u) {
            list.emplace_back(address(), size());
            pending.Note(list.back().first, list.back().second);
        } else if (choice == 1u && list.size() > 8u && random() % 8u == 0u) {
            const auto many = 1u + random() % 8u;
            pending.Drop(std::span(list).last(many));
            list.resize(list.size() - many);
        } else if (choice == 1u && !list.empty()) {
            const auto index = random() % list.size();
            same = pending.Drop(list[index].first, list[index].second);
            list[index] = list.back();
            list.pop_back();
        } else {
            const auto asked = address();
            const auto bytes = size();
            const bool expected = std::ranges::any_of(list, [&](const auto& range) { return range.first < asked + bytes && range.first + range.second > asked; });
            same = pending.Overlaps(asked, bytes) == expected;
        }
        same = same && pending.Size() == list.size();
    }
    Expect(same, "answers equal a plain list");
    for (const auto& [begin, bytes] : list) pending.Drop(begin, bytes);
    Expect(pending.Size() == 0u && !pending.Overlaps(0, ~std::uint64_t{0} / 2u), "every range can be dropped again");
}

void testStoreIsSeen() {
    PendingRanges pending;
    constexpr int Rounds = 100000;
    constexpr std::uint64_t Label = 0x5000;
    int value = 0;
    std::atomic<int> noted{0};
    std::atomic<int> read{0};
    std::thread writer([&] {
        for (int round = 1; round <= Rounds; ++round) {
            while (read.load(std::memory_order_acquire) != round - 1) std::this_thread::yield();
            pending.Note(Label, 4);
            noted.store(round, std::memory_order_release);
            value = round;
            pending.Drop(Label, 4);
        }
    });
    bool seen = true;
    for (int round = 1; round <= Rounds; ++round) {
        while (noted.load(std::memory_order_acquire) != round) std::this_thread::yield();
        while (pending.Overlaps(Label, 4)) std::this_thread::yield();
        seen = seen && value == round;
        read.store(round, std::memory_order_release);
    }
    writer.join();
    Expect(seen, "a range that is no longer pending has its store visible");
}

void testNoteBatch() {
    PendingRanges pending;
    constexpr auto Wide = PendingRanges::UnitBytes * PendingRanges::NarrowUnits * 2u;
    const std::array<std::pair<std::uint64_t, std::uint64_t>, 5> batch{{
        {0x3000, 4},
        {0x3000, 4},
        {0x303c, 8},
        {0x3000, 0},
        {0x200000, Wide},
    }};
    pending.NoteBatch(batch);
    Expect(pending.Size() == 4u, "batch skips empty ranges and counts duplicates");
    Expect(pending.Overlaps(0x3000, 4) && pending.Overlaps(0x3040, 4) && pending.Overlaps(0x200000 + Wide - 1u, 1), "batch notes narrow, straddling, and wide ranges");
    Expect(pending.Drop(0x3000, 4) && pending.Overlaps(0x3000, 4) && pending.Drop(0x3000, 4) && !pending.Overlaps(0x3000, 4), "duplicate batch ranges refcount cleanly");
    Expect(pending.Drop(0x303c, 8) && pending.Drop(0x200000, Wide) && pending.Size() == 0u, "all batched ranges drop cleanly");
}

}

int main() {
    testNoteBatch();
    testEdges();
    testEqualRanges();
    testWideRanges();
    testAgainstList();
    testStoreIsSeen();
    if (failures != 0) return 1;
    std::puts("agc_unified_pending_ranges_tests passed");
    return 0;
}
