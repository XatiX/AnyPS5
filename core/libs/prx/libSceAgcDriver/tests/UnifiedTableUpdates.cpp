#include "prx/libSceAgcDriver/Unified/include/TableUpdates.hpp"
#include <array>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <thread>
#include <vector>

using namespace AgcDriver::Unified::TableUpdates;

namespace {

int failures = 0;

void Expect(bool condition, const char* what) {
    if (condition) return;
    std::fprintf(stderr, "FAIL: %s\n", what);
    ++failures;
}

constexpr std::uint64_t Base = 0x3f00000000ull;
constexpr std::uint32_t Slots = 256;

std::vector<std::uint32_t> view(std::uint64_t address, std::uint32_t stride, std::uint32_t records) {
    return {static_cast<std::uint32_t>(address), static_cast<std::uint32_t>(address >> 32u) | (stride << 16u), records, 0u};
}

std::vector<std::uint32_t> userData(std::uint32_t slotRecords, std::uint32_t tableStride) {
    auto words = view(0x1000, 4, slotRecords);
    for (const auto word : view(0x2000, 32, slotRecords)) words.push_back(word);
    for (const auto word : view(Base, tableStride, Slots)) words.push_back(word);
    return words;
}

void note(History& history, std::uint32_t slot, std::uint32_t value, const Point& at) {
    const std::vector<std::uint32_t> slots{slot, Scatter::Skipped};
    std::vector<std::uint32_t> words(16u, 0xdeadbeefu);
    std::fill_n(words.begin(), 8, value);
    Expect(history.Note({0x1000, 0x2000, Base, 2, Slots}, at, slots, words), "an update is noted");
}

std::uint32_t wordAt(const History& history, std::uint32_t slot, const Point& at) {
    std::uint32_t value = 0;
    return history.Read(Base + slot * 32ull + 4u, 4u, at, std::as_writable_bytes(std::span(&value, 1))) == Cover::All ? value : 0u;
}

void testDecode() {
    const auto scatter = DecodeScatter(userData(64, 32), 1, 32);
    Expect(scatter && scatter->table == Base && scatter->slots == 0x1000u && scatter->entries == 0x2000u && scatter->count == 64u && scatter->tableSlots == Slots, "a scatter's three buffers decode");
    Expect(!DecodeScatter(userData(64, 32), 2, 32), "groups past the slot buffer are refused");
    Expect(!DecodeScatter(userData(64, 16), 1, 32), "another table stride is refused");
    Expect(!DecodeScatter(userData(64, 32), 0, 32), "no groups are refused");
    Expect(ScatterEntryBytes(std::vector<std::uint32_t>(19u, 0xbf810000u)) == 0u, "other code is not a scatter");
}

void testStreamOrder() {
    History history;
    Expect(wordAt(history, 5, {0, 100, 0}) == 0u, "an empty history serves nothing");
    note(history, 5, 11, {0, 100, 40});
    note(history, 5, 22, {0, 200, 40});
    Expect(wordAt(history, 5, {0, 100, 40}) == 0u, "an update does not see itself");
    Expect(wordAt(history, 5, {0, 100, 41}) == 11u, "a later packet of the submission sees the update");
    Expect(wordAt(history, 5, {0x30, 100, 41}) == 0u, "another queue does not share the submission");
    Expect(wordAt(history, 5, {0x30, 150, 0}) == 11u, "another queue between two updates sees the first");
    Expect(wordAt(history, 5, {0x30, 201, 0}) == 22u, "another queue after both sees the last");
    Expect(wordAt(history, 5, {0, 200, 8}) == 11u, "a packet before the second update still sees the first");
    Expect(wordAt(history, 6, {0, 201, 0}) == 0u, "an untouched slot falls back to memory");
    note(history, 5, 23, {0, 200, 60});
    Expect(wordAt(history, 5, {0, 200, 61}) == 23u, "two updates of a submission apply in packet order");
    for (std::uint32_t step = 0; step < History::Versions; ++step) note(history, 5, 30 + step, {0, 300ull + step, 0});
    Expect(wordAt(history, 5, {0, 250, 0}) == 0u, "a reader older than every kept version falls back");
    Expect(wordAt(history, 5, {0, 999, 0}) == 33u, "the newest version stays");
}

void testCover() {
    History history;
    note(history, 0, 7, {0, 10, 0});
    note(history, 1, 8, {0, 10, 1});
    std::vector<std::byte> out(64);
    const Point after{0x30, 11, 0};
    Expect(history.Read(Base, 64, after, out) == Cover::All, "two known slots cover their bytes");
    std::uint32_t second = 0;
    std::memcpy(&second, out.data() + 32, sizeof(second));
    Expect(second == 8u, "bytes land at their own slot");
    out.resize(96);
    Expect(history.Read(Base, 96, after, out) == Cover::Some, "an unknown slot leaves the range partly covered");
    Expect(history.Read(Base, 4096, after, {}) == Cover::Some, "a page holding a known slot is reported");
    Expect(history.Read(Base + 4096, 4096, after, {}) == Cover::None, "a page without one is not");
    Expect(history.Read(Base - 64, 64, after, {}) == Cover::None && !history.Overlaps(Base + Slots * 32ull, 32), "outside the table nothing is tracked");
    Expect(history.WrittenByOther(0) && !history.WrittenByOther(0x30), "the writing queue is known");
    history.Drop(Base + 40, 4);
    Expect(wordAt(history, 1, after) == 0u && wordAt(history, 0, after) == 7u, "another writer drops only the slots it touches");
}

void testInitialAndHalfEntries() {
    History history;
    const Scatter whole{0x1000, 0x2000, Base, 1, Slots};
    const Scatter half{0x1000, 0x2000, Base, 1, Slots * 2u, 16, 16};
    std::vector<std::uint32_t> initial(Slots * 8u, 5u);
    Expect(!history.Holds(whole), "a table is unknown before its first update");
    Expect(history.Note(whole, {0, 10, 0}, std::vector<std::uint32_t>{3u}, std::vector<std::uint32_t>(8u, 9u), std::as_bytes(std::span(initial))), "the first update takes the starting contents");
    Expect(history.Holds(whole) && history.Holds(half), "both entry sizes name the same table");
    Expect(wordAt(history, 100, {0x30, 10, 0}) == 5u && wordAt(history, 3, {0x30, 10, 0}) == 5u, "a reader before the update sees the starting contents");
    Expect(wordAt(history, 100, {0x30, 11, 0}) == 5u && wordAt(history, 3, {0x30, 11, 0}) == 9u, "a reader after it sees both");
    Expect(history.Note(half, {0, 12, 0}, std::vector<std::uint32_t>{7u}, std::vector<std::uint32_t>(4u, 6u)), "a half entry is noted");
    std::array<std::uint32_t, 8> slot{};
    Expect(history.Read(Base + 96u, 32, {0x30, 13, 0}, std::as_writable_bytes(std::span(slot))) == Cover::All && slot[3] == 9u && slot[4] == 6u, "a half entry replaces only its half of a slot");
    Expect(history.Read(Base + 96u, 32, {0x30, 12, 0}, std::as_writable_bytes(std::span(slot))) == Cover::All && slot[4] == 9u, "a reader before it sees the whole older slot");
    history.Drop(Base, 16);
    Expect(history.Read(Base, 32, {0x30, 13, 0}, std::as_writable_bytes(std::span(slot))) == Cover::Some, "a dropped unit is unknown again");
}

void testStamps() {
    History history;
    const Scatter whole{0x1000, 0x2000, Base, 1, Slots};
    const std::vector<std::uint32_t> initial(Slots * 8u, 5u);
    const auto write = [&](std::uint32_t slot, std::uint32_t value, const Point& at) {
        Expect(history.Note(whole, at, std::vector<std::uint32_t>{slot}, std::vector<std::uint32_t>(8u, value), std::as_bytes(std::span(initial))), "an update is noted");
    };
    write(3, 9, {0, 10, 0});
    const auto near = history.Stamp(Base, 256, {0x30, 11, 0});
    const auto far = history.Stamp(Base + 1024, 256, {0x30, 11, 0});
    Expect(near != 0u && far != 0u && near != far, "blocks changed at different times have their own stamps");
    Expect(history.Stamp(Base, 256, {0x30, 10, 0}) == 0u && history.Stamp(Base + 1024, 256, {0x30, 10, 0}) == far, "a reader before an update gets a stamp only where it saw everything");
    write(3, 9, {0, 12, 0});
    Expect(history.Stamp(Base, 256, {0x30, 13, 0}) == near, "writing the same bytes changes nothing");
    write(4, 9, {0, 14, 0});
    Expect(history.Stamp(Base, 256, {0x30, 15, 0}) != near && history.Stamp(Base + 1024, 256, {0x30, 15, 0}) == far, "new bytes change only their block");
    write(4, 5, {0, 16, 0});
    Expect(history.Stamp(Base, 256, {0x30, 17, 0}) == near, "the same bytes again have the same stamp");
    Expect(history.Stamp(Base + Slots * 32ull - 16u, 32, {0x30, 15, 0}) == 0u, "a range past the table has no stamp");
    history.Drop(Base, 16);
    Expect(history.Stamp(Base + 1024, 256, {0x30, 15, 0}) == 0u, "a table with unknown bytes has no stamps");
}

void testReadsDuringUpdates() {
    History history;
    const Scatter whole{0x1000, 0x2000, Base, 1, Slots};
    std::vector<std::uint32_t> initial(Slots * 8u, 0u);
    const std::vector<std::uint32_t> slots{0u, 1u, 2u, 3u};
    Expect(history.Note(whole, {0, 1, 0}, slots, std::vector<std::uint32_t>(32u, 1u), std::as_bytes(std::span(initial))), "an update is noted");
    std::atomic<std::uint32_t> done{1};
    std::atomic<int> torn{0};
    std::thread reader([&] {
        for (std::uint32_t seen = 1; seen < 20000u;) {
            seen = done.load(std::memory_order_acquire);
            std::array<std::uint32_t, 32> words{};
            const auto cover = history.Read(Base, 128, {0x30, seen + 1ull, 0}, std::as_writable_bytes(std::span(words)));
            if (cover != Cover::All) continue;
            for (const auto word : words) {
                if (word != seen) torn.fetch_add(1);
            }
        }
    });
    for (std::uint32_t value = 2; value <= 20000u; ++value) {
        static_cast<void>(history.Note(whole, {0, value, 0}, slots, std::vector<std::uint32_t>(32u, value)));
        done.store(value, std::memory_order_release);
    }
    reader.join();
    Expect(torn.load() == 0, "a reader beside updates sees exactly its own version or none");
}

void testDecodeOrder() {
    DecodeOrder order;
    Expect(!order.EarlierPending(0, 100), "an idle lane has nothing pending");
    order.NotePushed(0, 90);
    order.NotePushed(0, 110);
    Expect(order.EarlierPending(0, 100) && !order.EarlierPending(0, 90), "an earlier submission is pending, the same one is not");
    order.NoteDecoded(0, 90);
    Expect(!order.EarlierPending(0, 100) && order.EarlierPending(0, 120), "decoding clears it and leaves the later one");
    order.NotePushed(0, 130);
    order.NoteDecoded(0, 130);
    Expect(!order.EarlierPending(0, ~0ull), "a submission that never ended is cleared by the next");
}

}

int main() {
    testDecode();
    testStreamOrder();
    testCover();
    testInitialAndHalfEntries();
    testStamps();
    testReadsDuringUpdates();
    testDecodeOrder();
    if (failures == 0) std::puts("table updates: all passed");
    return failures == 0 ? 0 : 1;
}
