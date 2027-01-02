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
    static_cast<void>(table.Note(0x1000, bytesOf(1)));
    const auto pending = table.ReserveTimestamp(0x1000, 8);
    Expect(!table.Latest(0x1000, 4) && !table.Latest(0x1004, 4), "a pending timestamp exposed stale words");
    const auto later = table.Note(0x1000, bytesOf(2));
    table.FinishTimestamp(0x1000, 8, pending, 0x123456789abcdef0ull);
    const auto latest = table.Latest(0x1000, 8);
    Expect(latest && latest->stamp == later && latest->value == 2, "a late timestamp overtook a later write");
    const auto last = table.ReserveTimestamp(0x1000, 8);
    table.FinishTimestamp(0x1000, 8, last, 0x123456789abcdef0ull);
    Expect(table.Latest(0x1000, 8).value_or(Issued{}).stamp == last && table.Latest(0x1000, 8)->value == 0x123456789abcdef0ull, "a completed timestamp is the latest write");
    const auto discarded = table.ReserveTimestamp(0x1000, 4);
    table.FinishTimestamp(0x1000, 4, discarded, std::nullopt);
    Expect(table.Latest(0x1000, 8).value_or(Issued{}).stamp == last, "a discarded query masked the earlier write");
}

void testEightByteLabelsJoinBothWords() {
    LabelTable table;
    const auto wide = bytesOf(0x0000000700000009ull);
    static_cast<void>(table.Note(0x3000, wide));
    const auto found = table.Latest(0x3000, 8);
    Expect(found.has_value() && found->value == 0x0000000700000009ull, "an 8-byte label joins both words of one store");
    const auto narrow = table.Latest(0x3004, 4);
    Expect(narrow.has_value() && narrow->value == 7u, "the upper word of an 8-byte store is found alone");
}

void testLatestReturnsOnlyTheNewestStore() {
    LabelTable table;
    Expect(!table.Latest(0x5000, 4).has_value(), "unknown address has no latest store");
    const auto one = bytesOf(1u);
    const auto zero = bytesOf(0u);
    static_cast<void>(table.Note(0x5000, std::span(one).first(4)));
    const auto resetStamp = table.Note(0x5000, std::span(zero).first(4));
    const auto latest = table.Latest(0x5000, 4);
    Expect(latest.has_value() && latest->stamp == resetStamp && latest->value == 0u, "latest returns only the newest store after a binary label reset");
    const auto wide = bytesOf(0x0000001200000034ull);
    const auto wideStamp = table.Note(0x6000, wide);
    const auto latestWide = table.Latest(0x6000, 8);
    Expect(latestWide.has_value() && latestWide->stamp == wideStamp && latestWide->value == 0x0000001200000034ull, "latest combines both words of the newest 8-byte store");
}

void testLargeStoresAreFoundByWord() {
    LabelTable table;
    std::array<std::uint32_t, 64> dump{};
    for (std::size_t index = 0; index < dump.size(); ++index) dump[index] = 0x100u + static_cast<std::uint32_t>(index);
    const auto dumpStamp = table.Note(0x7000, std::as_bytes(std::span(dump)));
    const auto inside = table.Latest(0x7000 + 40 * 4, 4);
    Expect(inside.has_value() && inside->stamp == dumpStamp && inside->value == 0x128u, "a word inside a large store is its latest store");
    const auto pair = table.Latest(0x7000 + 62 * 4, 8);
    Expect(pair.has_value() && pair->value == 0x0000013f0000013eull, "the last two words of a large store join");
    Expect(!table.Latest(0x7000 + 64 * 4, 4).has_value() && !table.Latest(0x7000 + 63 * 4, 8).has_value() && !table.Latest(0x7000 + 2, 4).has_value(), "words past the store or off its grid are not found");
    const auto one = bytesOf(1u);
    const auto labelStamp = table.Note(0x7000 + 40 * 4, std::span(one).first(4));
    const auto newer = table.Latest(0x7000 + 40 * 4, 4);
    Expect(newer.has_value() && newer->stamp == labelStamp && newer->value == 1u, "a later label over a large store's word wins");
    Expect(!table.Latest(0x7000 + 40 * 4, 8).has_value(), "a label and a large store do not join into one 8-byte value");
    std::array<std::uint32_t, 32> second{};
    second.fill(0x777u);
    const auto secondStamp = table.Note(0x7000 + 32 * 4, std::as_bytes(std::span(second)));
    const auto overlapped = table.Latest(0x7000 + 40 * 4, 4);
    Expect(overlapped.has_value() && overlapped->stamp == secondStamp && overlapped->value == 0x777u, "a later large store over the word wins");
    const auto before = table.Latest(0x7000 + 8 * 4, 4);
    Expect(before.has_value() && before->stamp == dumpStamp && before->value == 0x108u, "words outside the later store keep the earlier one");
    table.Clear();
    Expect(!table.Latest(0x7000, 4).has_value(), "a cleared table has no stores");
}

void testManyLabelsKeepTheirStores() {
    LabelTable table;
    constexpr std::uint64_t Labels = 40000;
    const auto addressOf = [](std::uint64_t index) { return 0x200000000ull + index * 0x1000u + (index % 3u) * 8u; };
    std::uint64_t first = 0;
    for (std::uint64_t index = 0; index < Labels; ++index) {
        const auto value = bytesOf((index << 32u) | (index ^ 0x5555u));
        const auto stamp = table.Note(addressOf(index), index % 2u == 0u ? std::span<const std::byte>(value) : std::span<const std::byte>(value).first(4));
        if (index == 0u) first = stamp;
    }
    bool kept = true;
    for (std::uint64_t index = 0; index < Labels; ++index) {
        const auto wide = table.Latest(addressOf(index), 8);
        const auto low = table.Latest(addressOf(index), 4);
        kept = kept && low.has_value() && low->stamp == first + index && low->value == (index ^ 0x5555u);
        kept = kept && wide.has_value() == (index % 2u == 0u) && (!wide.has_value() || wide->value == ((index << 32u) | (index ^ 0x5555u)));
        kept = kept && !table.Latest(addressOf(index) + 0x100u, 4).has_value();
    }
    Expect(kept, "every label keeps its latest store while the table grows");
    const auto pending = table.ReserveTimestamp(addressOf(7), 8);
    Expect(!table.Latest(addressOf(7), 4).has_value(), "a pending timestamp hides the store before it");
    table.FinishTimestamp(addressOf(7), 8, pending, std::nullopt);
    Expect(table.Latest(addressOf(7), 4).value_or(Issued{}).stamp == first + 7u, "a dropped timestamp gives the store before it back");
    table.FinishTimestamp(addressOf(9), 8, pending, 5u);
    Expect(table.Latest(addressOf(9), 4).value_or(Issued{}).stamp == first + 9u, "a timestamp that was not reserved changes nothing");
}

void testASignalCarriesTheFloorOfItsWriter() {
    LabelTable table;
    const auto one = bytesOf(1u);
    const auto floorOf = [&](std::uint64_t address, std::size_t bytes) { return table.Latest(address, bytes).value_or(Issued{}).floor; };
    static_cast<void>(table.Note(0x9000, std::span(one).first(4), 7u));
    Expect(floorOf(0x9000, 4) == 7u, "a signal carries the floor of its writer");
    static_cast<void>(table.Note(0x9000, std::span(one).first(4), 5u));
    Expect(floorOf(0x9000, 4) == 7u, "a writer with an older floor takes nothing back");
    static_cast<void>(table.Note(0x9000, one, 9u));
    static_cast<void>(table.Note(0x9000, one, 8u));
    Expect(floorOf(0x9000, 8) == 9u && floorOf(0x9004, 4) == 9u, "both words of a wide signal carry the floor");
    const auto pending = table.ReserveTimestamp(0x9100, 8, 11u);
    table.FinishTimestamp(0x9100, 8, pending, 5u);
    Expect(floorOf(0x9100, 8) == 11u, "a timestamp carries the floor of its writer");
    std::array<std::uint32_t, 64> large{};
    static_cast<void>(table.Note(0x9000, std::as_bytes(std::span(large)), 13u));
    Expect(floorOf(0x9000, 4) == 13u && floorOf(0x9000 + 63 * 4, 4) == 13u, "a large store carries the floor of its writer");
    static_cast<void>(table.Note(0x9000, std::span(one).first(4), 12u));
    Expect(floorOf(0x9000, 4) >= 12u, "a signal over a large store carries at least its own floor");
}

void testStoresAfterASubmission() {
    LabelTable table;
    const auto one = bytesOf(1u);
    const auto before = table.Note(0xa000, std::span(one).first(4));
    table.NoteSubmitted(12u);
    Expect(!table.StoredSinceSubmitted(12u, before), "a signal from before the submission does not count for it");
    const auto after = table.Note(0xa000, std::span(one).first(4));
    Expect(table.StoredSinceSubmitted(12u, after), "a signal sent after the submission counts for it");
    table.NoteSubmitted(13u);
    Expect(!table.StoredSinceSubmitted(13u, after) && table.StoredSinceSubmitted(12u, after), "every submission has its own point in time");
    Expect(!table.StoredSinceSubmitted(0u, after) && !table.StoredSinceSubmitted(14u, after), "an unknown submission has none");
    table.NoteSubmitted(12u + 4096u);
    Expect(!table.StoredSinceSubmitted(12u, after), "a submission whose place was taken has none");
}

void testWaitOnAFreshStoreNeedsNoCheck() {
    LabelTable table;
    WaitSources sources;
    const auto one = bytesOf(1u);
    const auto note = [&] { static_cast<void>(table.Note(0x8000, std::span(one).first(4))); };
    const auto latest = [&] { return table.Latest(0x8000, 4); };
    Expect(!sources.OwnStore(0x8000, 1u, latest()), "a label no store is known for is the processor's");
    note();
    Expect(sources.OwnStore(0x8000, 1u, latest()), "a wait that finds the GPU's fresh store needs no check");
    Expect(!sources.OwnStore(0x8000, 1u, latest()), "the same store does not answer a second wait, the processor may have reset and set the label");
    note();
    Expect(sources.OwnStore(0x8000, 1u, latest()), "the next store answers the next wait");
    note();
    sources.Blocked(0x8000, 0u, latest());
    Expect(!sources.OwnStore(0x8000, 1u, latest()), "a store the processor was seen to overwrite does not answer the wait");
    note();
    sources.Blocked(0x8000, 1u, latest());
    Expect(sources.OwnStore(0x8000, 1u, latest()), "a wait held by the store's own value leaves the store fresh");
    note();
    Expect(!sources.OwnStore(0x8000, 2u, latest()), "a value the GPU did not store is the processor's");
    note();
    Expect(!sources.OwnStore(0x8000, 1u, latest()), "a label the processor answered once is always checked");
    for (std::uint64_t index = 0; index < WaitSources::MostAddresses + 8u; ++index) {
        static_cast<void>(table.Note(0x100000 + index * 8u, std::span(one).first(4)));
        Expect(sources.OwnStore(0x100000 + index * 8u, 1u, table.Latest(0x100000 + index * 8u, 4)), "many labels keep being answered");
    }
    note();
    Expect(!sources.OwnStore(0x8000, 1u, latest()), "the processor's label is remembered when others are dropped");
}

void testSmallBatchMatchesSequentialNotes() {
    LabelTable table;
    const std::array<SmallLabel, 4> batch{{
        {0xb000, 0x11111111u, 4u},
        {0xb008, 0x0000002200000033ull, 8u},
        {0xb000, 0x44444444u, 4u},
        {0xb00c, 0x55555555u, 4u},
    }};
    const auto before = table.Serial();
    table.NoteSmallBatch(batch, 19u);
    Expect(table.Serial() == before + batch.size(), "small batch advances serial once per label");
    const auto first = table.Latest(0xb000, 4);
    Expect(first && first->value == 0x44444444u && first->floor == 19u && first->stamp == before + 3u, "repeated address keeps newest batch value and stamp");
    const auto low = table.Latest(0xb008, 4);
    const auto high = table.Latest(0xb00c, 4);
    Expect(low && low->value == 0x33u && high && high->value == 0x55555555u && high->stamp == before + 4u, "later 4-byte overwrite splits an earlier 8-byte batch label");
    Expect(!table.Latest(0xb008, 8).has_value(), "split 8-byte label does not rejoin mismatched stamps");
    const std::array<SmallLabel, 1> intact{{0xb020, 0x0000007700000088ull, 8u}};
    table.NoteSmallBatch(intact, 21u);
    const auto wide = table.Latest(0xb020, 8);
    Expect(wide && wide->value == 0x0000007700000088ull && wide->floor == 21u, "8-byte batch label joins both words with writer floor");
}

}

int main() {
    testSmallBatchMatchesSequentialNotes();
    testASignalCarriesTheFloorOfItsWriter();
    testStoresAfterASubmission();
    testWaitOnAFreshStoreNeedsNoCheck();
    testTimestampOrder();
    testManyLabelsKeepTheirStores();
    testLargeStoresAreFoundByWord();
    testEightByteLabelsJoinBothWords();
    testLatestReturnsOnlyTheNewestStore();
    if (failures != 0) return 1;
    std::printf("agc_unified_label_table_tests passed\n");
    return 0;
}
