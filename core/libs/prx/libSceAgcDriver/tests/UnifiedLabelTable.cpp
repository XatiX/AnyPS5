#include "prx/libSceAgcDriver/Unified/include/LabelTable.hpp"
#include <array>
#include <cstdio>
#include <cstring>

using namespace AgcDriver::Unified::Labels;

namespace {

int failures = 0;

void Expect(bool condition, const char* what) {
    if (condition) return;
    std::fprintf(stderr, "FAIL: %s\n", what);
    ++failures;
}

std::array<std::byte, 8> bytesOf(std::uint64_t value) {
    std::array<std::byte, 8> bytes{};
    std::memcpy(bytes.data(), &value, sizeof(value));
    return bytes;
}

void testTimestampOrder() {
    LabelTable table;
    const auto first = table.Note(0x1000, bytesOf(1), 0);
    const auto pending = table.ReserveTimestamp(0x1000, 8, 0);
    Expect(!table.Latest(0x1000, 4) && !table.Latest(0x1004, 4), "a pending timestamp exposed stale words");
    Expect(!table.IssuedAfter(0x1000, 8, first, [](auto) { return true; }), "a pending timestamp exposed a guessed value");
    const auto later = table.Note(0x1000, bytesOf(2), 0);
    table.FinishTimestamp(0x1000, 8, pending, 0x123456789abcdef0ull);
    const auto latest = table.Latest(0x1000, 8);
    Expect(latest && latest->stamp == later && latest->value == 2, "a late timestamp overtook a later write");
    const auto found = table.IssuedAfter(0x1000, 8, first, [](auto value) { return value == 0x123456789abcdef0ull; });
    Expect(found && found->stamp == pending, "a completed timestamp lost its place in history");
    const auto discarded = table.ReserveTimestamp(0x1000, 4, 0);
    table.FinishTimestamp(0x1000, 4, discarded, std::nullopt);
    Expect(table.Latest(0x1000, 8).value_or(Issued{}).stamp == later, "a discarded query masked the earlier write");
}

void testIssuedAfterFindsALaterStore() {
    LabelTable table;
    const auto value = bytesOf(5u);
    const auto stamp = table.Note(0x1000, std::span(value).first(4), 0);
    const auto found = table.IssuedAfter(0x1000, 4, 0, [](std::uint64_t seen) { return seen == 5u; });
    Expect(found.has_value() && found->stamp == stamp && found->queue == 0 && found->value == 5u, "a store issued after the wait's point satisfies it");
    const auto earlier = table.IssuedAfter(0x1000, 4, stamp, [](std::uint64_t seen) { return seen == 5u; });
    Expect(!earlier.has_value(), "a store issued before the wait's point does not satisfy it");
}

void testCompareSelectsTheMatchingStore() {
    LabelTable table;
    const auto one = bytesOf(1u);
    const auto two = bytesOf(2u);
    static_cast<void>(table.Note(0x2000, std::span(one).first(4), 1));
    static_cast<void>(table.Note(0x2000, std::span(two).first(4), 0));
    const auto found = table.IssuedAfter(0x2000, 4, 0, [](std::uint64_t seen) { return seen == 1u; });
    Expect(found.has_value() && found->queue == 1 && found->value == 1u, "the older store that matches is found behind a newer one");
    const auto none = table.IssuedAfter(0x2000, 4, 0, [](std::uint64_t seen) { return seen == 3u; });
    Expect(!none.has_value(), "no store matches a value never written");
}

void testEightByteLabelsJoinBothWords() {
    LabelTable table;
    const auto wide = bytesOf(0x0000000700000009ull);
    static_cast<void>(table.Note(0x3000, wide, 0));
    const auto found = table.IssuedAfter(0x3000, 8, 0, [](std::uint64_t seen) { return seen == 0x0000000700000009ull; });
    Expect(found.has_value(), "an 8-byte label compares both words of one store");
    const auto narrow = table.IssuedAfter(0x3004, 4, 0, [](std::uint64_t seen) { return seen == 7u; });
    Expect(narrow.has_value(), "the upper word of an 8-byte store is found alone");
}

void testHistoryKeepsTheLastStores() {
    LabelTable table;
    for (std::uint64_t value = 1; value <= History + 1u; ++value) {
        const auto bytes = bytesOf(value);
        static_cast<void>(table.Note(0x4000, std::span(bytes).first(4), 0));
    }
    const auto oldest = table.IssuedAfter(0x4000, 4, 0, [](std::uint64_t seen) { return seen == 1u; });
    Expect(!oldest.has_value(), "a store older than the history is forgotten");
    const auto newest = table.IssuedAfter(0x4000, 4, 0, [](std::uint64_t seen) { return seen == History + 1u; });
    Expect(newest.has_value(), "the newest store is kept");
}

void testLatestReturnsOnlyTheNewestStore() {
    LabelTable table;
    Expect(!table.Latest(0x5000, 4).has_value(), "unknown address has no latest store");
    const auto one = bytesOf(1u);
    const auto zero = bytesOf(0u);
    static_cast<void>(table.Note(0x5000, std::span(one).first(4), 0));
    const auto resetStamp = table.Note(0x5000, std::span(zero).first(4), 0);
    const auto latest = table.Latest(0x5000, 4);
    Expect(latest.has_value() && latest->stamp == resetStamp && latest->value == 0u, "latest returns only the newest store after a binary label reset");
    const auto wide = bytesOf(0x0000001200000034ull);
    const auto wideStamp = table.Note(0x6000, wide, 1);
    const auto latestWide = table.Latest(0x6000, 8);
    Expect(latestWide.has_value() && latestWide->stamp == wideStamp && latestWide->queue == 1u && latestWide->value == 0x0000001200000034ull, "latest combines both words of the newest 8-byte store");
}

void testLargeStoresAreFoundByWord() {
    LabelTable table;
    std::array<std::uint32_t, 64> dump{};
    for (std::size_t index = 0; index < dump.size(); ++index) dump[index] = 0x100u + static_cast<std::uint32_t>(index);
    const auto dumpStamp = table.Note(0x7000, std::as_bytes(std::span(dump)), 2);
    const auto inside = table.Latest(0x7000 + 40 * 4, 4);
    Expect(inside.has_value() && inside->stamp == dumpStamp && inside->queue == 2u && inside->value == 0x128u, "a word inside a large store is its latest store");
    const auto pair = table.Latest(0x7000 + 62 * 4, 8);
    Expect(pair.has_value() && pair->value == 0x0000013f0000013eull, "the last two words of a large store join");
    Expect(!table.Latest(0x7000 + 64 * 4, 4).has_value() && !table.Latest(0x7000 + 63 * 4, 8).has_value() && !table.Latest(0x7000 + 2, 4).has_value(), "words past the store or off its grid are not found");
    const auto one = bytesOf(1u);
    const auto labelStamp = table.Note(0x7000 + 40 * 4, std::span(one).first(4), 0);
    const auto newer = table.Latest(0x7000 + 40 * 4, 4);
    Expect(newer.has_value() && newer->stamp == labelStamp && newer->value == 1u, "a later label over a large store's word wins");
    const auto older = table.IssuedAfter(0x7000 + 40 * 4, 4, 0, [](std::uint64_t seen) { return seen == 0x128u; });
    Expect(older.has_value() && older->stamp == dumpStamp, "the large store stays in the word's history");
    Expect(!table.Latest(0x7000 + 40 * 4, 8).has_value(), "a label and a large store do not join into one 8-byte value");
    std::array<std::uint32_t, 32> second{};
    second.fill(0x777u);
    const auto secondStamp = table.Note(0x7000 + 32 * 4, std::as_bytes(std::span(second)), 1);
    const auto overlapped = table.Latest(0x7000 + 40 * 4, 4);
    Expect(overlapped.has_value() && overlapped->stamp == secondStamp && overlapped->value == 0x777u, "a later large store over the word wins");
    const auto before = table.Latest(0x7000 + 8 * 4, 4);
    Expect(before.has_value() && before->stamp == dumpStamp && before->value == 0x108u, "words outside the later store keep the earlier one");
    table.Clear();
    Expect(!table.Latest(0x7000, 4).has_value(), "a cleared table has no stores");
}

}

int main() {
    testTimestampOrder();
    testLargeStoresAreFoundByWord();
    testIssuedAfterFindsALaterStore();
    testCompareSelectsTheMatchingStore();
    testEightByteLabelsJoinBothWords();
    testHistoryKeepsTheLastStores();
    testLatestReturnsOnlyTheNewestStore();
    if (failures != 0) return 1;
    std::printf("agc_unified_label_table_tests passed\n");
    return 0;
}
