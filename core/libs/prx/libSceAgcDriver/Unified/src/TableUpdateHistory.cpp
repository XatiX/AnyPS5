#include "prx/libSceAgcDriver/Unified/include/TableUpdates.hpp"
#include "prx/libSceAgcDriver/Execution/include/Pm4.hpp"
#include <algorithm>
#include <cstring>
#include <mutex>
#include <shared_mutex>

namespace AgcDriver::Unified::TableUpdates {

namespace {

constexpr std::array<std::uint32_t, 13> HalfScatterCode{0xd7460000u, 0x04010c0cu, 0xe0302000u, 0x80000400u, 0xbf8c3f70u, 0x7daa08c1u, 0xbf880005u, 0xe0382000u, 0x80010000u, 0xbf8c3f70u, 0xe0782000u, 0x80020004u, 0xbf810000u};
constexpr std::array<std::uint32_t, 19> ScatterCode{0xbfa00001u, 0xd7460004u, 0x04010c0cu, 0xe0302000u, 0x80000804u, 0xbf8c3f70u, 0x7daa10c1u, 0xbf88000au, 0xe0382000u, 0x80010004u, 0xe0382010u, 0x80010404u, 0xbf8c3f71u, 0xe0782000u, 0x80020008u, 0xbf8c3f70u, 0xe0782010u, 0x80020408u, 0xbf810000u};

struct BufferView {
    std::uint64_t address = 0;
    std::uint32_t stride = 0;
    std::uint32_t records = 0;
    bool swizzled = false;
};

BufferView viewOf(std::span<const std::uint32_t> words) {
    return {words[0] | (static_cast<std::uint64_t>(words[1] & 0xffffu) << 32u), (words[1] >> 16u) & 0x3fffu, words[2], (words[1] >> 31u) != 0u};
}

std::uint64_t contentOf(std::size_t unit, std::uint64_t low, std::uint64_t high) {
    auto hash = (static_cast<std::uint64_t>(unit) + 1u) * 0x9e3779b97f4a7c15ull;
    for (const auto word : {low, high}) {
        hash = (hash ^ word) * 0xbf58476d1ce4e5b9ull;
        hash = (hash ^ (hash >> 31u)) * 0x94d049bb133111ebull;
        hash ^= hash >> 29u;
    }
    return hash;
}

template <std::size_t Words>
bool startsWith(std::span<const std::uint32_t> code, const std::array<std::uint32_t, Words>& expected) {
    return code.size() >= Words && std::equal(expected.begin(), expected.end(), code.begin());
}

}

std::uint32_t ScatterEntryBytes(std::span<const std::uint32_t> code) {
    return startsWith(code, ScatterCode) ? 32u : startsWith(code, HalfScatterCode) ? 16u : 0u;
}

std::optional<std::uint32_t> LastTableWrite(const CommandView& view, const std::function<bool(std::uint64_t program)>& writesTable) {
    constexpr std::uint32_t ProgramLow = 0x20c;
    constexpr std::uint32_t ProgramHigh = 0x20d;
    std::optional<std::uint32_t> last;
    std::optional<std::uint32_t> low;
    std::optional<std::uint32_t> high;
    std::size_t conditionalUntil = 0;
    std::uint64_t judged = 0;
    bool writes = true;
    const auto note = [&](std::uint32_t offset, std::uint32_t value, bool conditional) {
        if (offset == ProgramLow) low = conditional ? std::nullopt : std::optional(value);
        else if (offset == ProgramHigh) high = conditional ? std::nullopt : std::optional(value & 0xffu);
    };
    const auto forget = [&] {
        low.reset();
        high.reset();
    };
    for (std::size_t cursor = 0; cursor < view.commands.size();) {
        const auto header = view.commands[cursor];
        const auto words = Pm4::PacketWords(header);
        if (Pm4::FillerPacket(header) || (header >> 30u) != 3u) {
            cursor += words;
            continue;
        }
        if (words > view.commands.size() - cursor) break;
        const auto packet = view.commands.subspan(cursor, words);
        const auto opcode = (header >> 8u) & 0xffu;
        const bool conditional = Pm4::Predicated(header) || cursor < conditionalUntil;
        if (opcode == 0x22u || opcode == 0x3fu) conditionalUntil = std::max(conditionalUntil, view.conditionalEnd(cursor));
        else if (opcode == 0x10u) {
            if (((header >> 2u) & 0x3fu) == 0x09u) forget();
        } else if (opcode == 0x76u) {
            const auto offset = packet[1] & ~0x70000000u;
            for (std::size_t index = 2; index < words; ++index) note(offset + static_cast<std::uint32_t>(index - 2u), packet[index], conditional);
        } else if (opcode == 0x63u) {
            if (const auto* list = view.registerList(cursor); list == nullptr) forget();
            else for (std::size_t index = 0; index + 1u < list->size(); index += 2u) note((*list)[index] & ~0x70000000u, (*list)[index + 1u], conditional);
        } else if (opcode == 0x15u) {
            if (!low.has_value() || !high.has_value()) last = static_cast<std::uint32_t>(cursor);
            else {
                const auto program = (static_cast<std::uint64_t>(*low) << 8u) | (static_cast<std::uint64_t>(*high) << 40u);
                if (program != judged) {
                    judged = program;
                    writes = writesTable(program);
                }
                if (writes) last = static_cast<std::uint32_t>(cursor);
            }
        }
        cursor += words;
    }
    return last;
}

std::optional<Scatter> DecodeScatter(std::span<const std::uint32_t> userData, std::uint32_t groups, std::uint32_t entryBytes) {
    if (userData.size() != 12u || groups == 0u || entryBytes == 0u) return std::nullopt;
    const auto slots = viewOf(userData.subspan(0, 4));
    const auto entries = viewOf(userData.subspan(4, 4));
    const auto table = viewOf(userData.subspan(8, 4));
    const auto count = static_cast<std::uint64_t>(groups) * Scatter::ThreadsPerGroup;
    if (slots.swizzled || entries.swizzled || table.swizzled) return std::nullopt;
    if (slots.stride != 4u || entries.stride != entryBytes || table.stride < entryBytes || table.stride % History::UnitBytes != 0u) return std::nullopt;
    if (count > slots.records || count > entries.records || table.address == 0u || table.address % History::UnitBytes != 0u || table.records == 0u) return std::nullopt;
    const Scatter scatter{slots.address, entries.address, table.address, static_cast<std::uint32_t>(count), table.records, entryBytes, table.stride};
    return scatter.TableBytes() <= History::MaxTableBytes ? std::optional(scatter) : std::nullopt;
}

bool History::sees(const Point& reader, const Point& update) {
    return update.submission < reader.submission || (update.submission == reader.submission && update.queue == reader.queue && update.offset < reader.offset);
}

History::Table::Table(std::uint64_t address, std::uint64_t size)
    : base(address), bytes(size), units(static_cast<std::size_t>(size / UnitBytes)), latest(std::make_unique<std::atomic<std::uint64_t>[]>(static_cast<std::size_t>(size / sizeof(std::uint64_t)))),
      blocks(std::make_unique<Block[]>(static_cast<std::size_t>((size + BlockBytes - 1u) / BlockBytes))), unknown(units.size()) {}

void History::store(Table& table, std::size_t unit, const Point& at, const std::byte* bytes) {
    auto& held = table.units[unit];
    std::array<std::uint64_t, UnitBytes / sizeof(std::uint64_t)> words{};
    std::memcpy(words.data(), bytes, UnitBytes);
    auto* latest = table.latest.get() + unit * words.size();
    auto& block = table.blocks[unit * UnitBytes / BlockBytes];
    const std::array<std::uint64_t, 2> before{latest[0].load(std::memory_order_relaxed), latest[1].load(std::memory_order_relaxed)};
    if (std::ranges::all_of(held.versions, [](const Version& version) { return version.queue == ~0u; })) {
        table.unknown.fetch_sub(1, std::memory_order_relaxed);
    } else if (table.ordered.load(std::memory_order_relaxed) && before == words) {
        return;
    }
    auto& version = held.versions[held.next];
    held.next = (held.next + 1u) % static_cast<std::uint32_t>(Versions);
    version.submission = at.submission;
    version.queue = at.queue;
    version.offset = at.offset;
    std::memcpy(version.bytes.data(), bytes, UnitBytes);
    for (std::size_t word = 0; word < words.size(); ++word) latest[word].store(words[word], std::memory_order_relaxed);
    block.content.store(block.content.load(std::memory_order_relaxed) - contentOf(unit, before[0], before[1]) + contentOf(unit, words[0], words[1]), std::memory_order_relaxed);
    block.submission.store(at.submission, std::memory_order_relaxed);
    block.place.store((static_cast<std::uint64_t>(at.queue) << 32u) | at.offset, std::memory_order_relaxed);
}

History::Table* History::find(const Scatter& scatter) const {
    for (const auto& entry : tables) {
        auto* table = entry.load(std::memory_order_relaxed);
        if (table != nullptr && table->base == scatter.table && table->bytes == scatter.TableBytes()) return table;
    }
    return nullptr;
}

bool History::Holds(const Scatter& scatter) const {
    std::shared_lock lock(mutex);
    return find(scatter) != nullptr;
}

bool History::Note(const Scatter& scatter, const Point& at, std::span<const std::uint32_t> slots, std::span<const std::uint32_t> words, std::span<const std::byte> initial) {
    const auto bytes = scatter.TableBytes();
    if (scatter.entryBytes == 0u || words.size_bytes() != slots.size() * scatter.entryBytes || bytes == 0u || bytes > MaxTableBytes) return false;
    std::lock_guard lock(mutex);
    auto* table = find(scatter);
    if (table == nullptr) {
        const auto end = scatter.table + bytes;
        std::atomic<Table*>* place = nullptr;
        for (auto& entry : tables) {
            const auto* other = entry.load(std::memory_order_relaxed);
            if (other != nullptr && other->base < end && scatter.table < other->End()) entry.store(nullptr, std::memory_order_release);
            if (place == nullptr && entry.load(std::memory_order_relaxed) == nullptr) place = &entry;
        }
        if (place == nullptr || held.size() >= MaxHeldTables) return false;
        table = held.emplace_back(std::make_unique<Table>(scatter.table, bytes)).get();
        if (initial.size() == bytes) {
            for (std::size_t unit = 0; unit < table->units.size(); ++unit) store(*table, unit, {at.queue, 0, 0}, initial.data() + unit * UnitBytes);
        }
        place->store(table, std::memory_order_release);
        lowest.store(std::min(lowest.load(std::memory_order_relaxed), scatter.table), std::memory_order_release);
        highest.store(std::max(highest.load(std::memory_order_relaxed), end), std::memory_order_release);
    }
    table->sequence.fetch_add(1, std::memory_order_acq_rel);
    std::atomic_thread_fence(std::memory_order_release);
    if (table->newest.Present() && (at.submission < table->newest.submission || (at.submission == table->newest.submission && (at.queue != table->newest.queue || at.offset < table->newest.offset)))) table->ordered.store(false, std::memory_order_relaxed);
    else table->newest = at;
    if (at.queue < 64u) writers.fetch_or(std::uint64_t{1} << at.queue, std::memory_order_release);
    const auto* entries = reinterpret_cast<const std::byte*>(words.data());
    for (std::size_t index = 0; index < slots.size(); ++index) {
        if (slots[index] >= scatter.tableSlots) continue;
        const auto first = static_cast<std::size_t>(static_cast<std::uint64_t>(slots[index]) * scatter.slotBytes / UnitBytes);
        for (std::size_t part = 0; part < scatter.entryBytes / UnitBytes; ++part) store(*table, first + part, at, entries + index * scatter.entryBytes + part * UnitBytes);
    }
    table->sequence.fetch_add(1, std::memory_order_release);
    return true;
}

void History::Drop(std::uint64_t address, std::uint64_t bytes) {
    std::lock_guard lock(mutex);
    for (auto& entry : tables) {
        auto* table = entry.load(std::memory_order_relaxed);
        if (table == nullptr || bytes == 0u || address >= table->End() || address + bytes <= table->base) continue;
        const auto first = address <= table->base ? 0u : (address - table->base) / UnitBytes;
        const auto last = std::min<std::uint64_t>(table->units.size(), (address + bytes - table->base + UnitBytes - 1u) / UnitBytes);
        table->sequence.fetch_add(1, std::memory_order_acq_rel);
        std::atomic_thread_fence(std::memory_order_release);
        for (auto index = first; index < last; ++index) {
            auto& unit = table->units[static_cast<std::size_t>(index)];
            if (std::ranges::any_of(unit.versions, [](const Version& version) { return version.queue != ~0u; })) table->unknown.fetch_add(1, std::memory_order_relaxed);
            unit = Unit{};
        }
        table->sequence.fetch_add(1, std::memory_order_release);
    }
}

std::uint64_t History::visibleContent(const Table& table, std::uint64_t from, std::uint64_t to, const Point& at) {
    if (table.unknown.load(std::memory_order_relaxed) != 0u || !table.ordered.load(std::memory_order_relaxed)) return 0;
    std::uint64_t content = 0;
    for (auto index = (from - table.base) / BlockBytes; index <= (to - 1u - table.base) / BlockBytes; ++index) {
        const auto& block = table.blocks[static_cast<std::size_t>(index)];
        const auto place = block.place.load(std::memory_order_relaxed);
        if (!sees(at, {static_cast<std::uint32_t>(place >> 32u), block.submission.load(std::memory_order_relaxed), static_cast<std::uint32_t>(place)})) return 0;
        content += block.content.load(std::memory_order_relaxed);
    }
    return content | (std::uint64_t{1} << 63u);
}

bool History::copyLatest(const Table& table, std::uint64_t from, std::uint64_t to, const Point& at, std::byte* out) {
    const auto sequence = table.sequence.load(std::memory_order_acquire);
    if ((sequence & 1u) != 0u || visibleContent(table, from, to, at) == 0u) return false;
    for (auto cursor = from; cursor < to;) {
        const auto place = cursor - table.base;
        const auto within = place % sizeof(std::uint64_t);
        const auto* next = table.latest.get() + static_cast<std::size_t>(place / sizeof(std::uint64_t));
        if (within == 0u && to - cursor >= sizeof(std::uint64_t)) {
            const auto whole = static_cast<std::size_t>((to - cursor) / sizeof(std::uint64_t));
            auto* target = out + (cursor - from);
            for (std::size_t index = 0; index < whole; ++index) {
                const auto word = next[index].load(std::memory_order_relaxed);
                std::memcpy(target + index * sizeof(word), &word, sizeof(word));
            }
            cursor += whole * sizeof(std::uint64_t);
            continue;
        }
        const auto word = next->load(std::memory_order_relaxed);
        const auto size = std::min<std::uint64_t>(sizeof(word) - within, to - cursor);
        std::memcpy(out + (cursor - from), reinterpret_cast<const std::byte*>(&word) + within, static_cast<std::size_t>(size));
        cursor += size;
    }
    std::atomic_thread_fence(std::memory_order_acquire);
    return table.sequence.load(std::memory_order_relaxed) == sequence;
}

std::uint64_t History::Stamp(std::uint64_t address, std::uint64_t bytes, const Point& at) const {
    if (!at.Present() || bytes == 0u) return 0;
    for (const auto& entry : tables) {
        const auto* table = entry.load(std::memory_order_acquire);
        if (table == nullptr || address < table->base || address + bytes > table->End()) continue;
        const auto sequence = table->sequence.load(std::memory_order_acquire);
        const auto content = visibleContent(*table, address, address + bytes, at);
        std::atomic_thread_fence(std::memory_order_acquire);
        if (content == 0u || (sequence & 1u) != 0u || table->sequence.load(std::memory_order_relaxed) != sequence) return 0;
        return content;
    }
    return 0;
}

bool History::Overlaps(std::uint64_t address, std::uint64_t bytes) const {
    return bytes != 0u && address < highest.load(std::memory_order_acquire) && address + bytes > lowest.load(std::memory_order_acquire);
}

bool History::WrittenByOther(std::uint32_t queue) const {
    return queue < 64u && ((writers.load(std::memory_order_acquire) >> queue) & 1u) != 0u;
}

Cover History::Read(std::uint64_t address, std::uint64_t bytes, const Point& at, std::span<std::byte> out) const {
    if (!at.Present() || !Overlaps(address, bytes)) return Cover::None;
    const auto end = address + bytes;
    std::uint64_t covered = 0;
    for (const auto& entry : tables) {
        const auto* table = entry.load(std::memory_order_acquire);
        if (table == nullptr || address >= table->End() || end <= table->base) continue;
        const auto from = std::max(address, table->base);
        const auto to = std::min(end, table->End());
        if (!out.empty() && copyLatest(*table, from, to, at, out.data() + (from - address))) {
            covered += to - from;
            continue;
        }
        std::shared_lock lock(mutex);
        for (auto cursor = from; cursor < to;) {
            const auto index = (cursor - table->base) / UnitBytes;
            const auto unitAddress = table->base + index * UnitBytes;
            const auto stop = std::min(to, unitAddress + UnitBytes);
            const Version* best = nullptr;
            for (const auto& version : table->units[static_cast<std::size_t>(index)].versions) {
                if (version.queue == ~0u || !sees(at, {version.queue, version.submission, version.offset})) continue;
                if (best == nullptr || version.submission > best->submission || (version.submission == best->submission && version.offset >= best->offset)) best = &version;
            }
            if (best != nullptr) {
                if (out.empty()) return Cover::Some;
                std::memcpy(out.data() + (cursor - address), best->bytes.data() + (cursor - unitAddress), static_cast<std::size_t>(stop - cursor));
                covered += stop - cursor;
            }
            cursor = stop;
        }
    }
    return covered == bytes ? Cover::All : covered != 0u ? Cover::Some : Cover::None;
}

void AppliedPoints::Note(const Point& at) {
    std::lock_guard lock(mutex);
    points[next] = at;
    next = (next + 1u) % Kept;
}

bool AppliedPoints::Contains(const Point& at) const {
    std::shared_lock lock(mutex);
    return at.Present() && std::ranges::find(points, at) != points.end();
}

void DecodeOrder::NotePushed(std::uint32_t queue, std::uint64_t submission, LastWrite lastWrite) {
    if (queue >= Queues) return;
    auto item = std::make_shared<Item>();
    item->submission = submission;
    item->find = std::move(lastWrite);
    auto& lane = lanes[queue];
    std::lock_guard lock(lane.mutex);
    lane.pending.push_back(std::move(item));
    lane.oldest.store(lane.pending.front()->submission, std::memory_order_release);
}

void DecodeOrder::NoteApplied(const Point& at) {
    if (at.queue >= Queues) return;
    auto& lane = lanes[at.queue];
    std::lock_guard lock(lane.mutex);
    for (const auto& item : lane.pending) {
        if (item->submission != at.submission) continue;
        item->applied.store(std::uint64_t{at.offset} + 1u, std::memory_order_release);
        return;
    }
}

void DecodeOrder::NoteDecoded(std::uint32_t queue, std::uint64_t submission) {
    if (queue >= Queues) return;
    auto& lane = lanes[queue];
    std::vector<std::shared_ptr<Item>> finished;
    std::lock_guard lock(lane.mutex);
    while (!lane.pending.empty() && lane.pending.front()->submission <= submission) {
        lane.pending.front()->decoded.store(true, std::memory_order_release);
        finished.push_back(std::move(lane.pending.front()));
        lane.pending.pop_front();
    }
    lane.oldest.store(lane.pending.empty() ? ~std::uint64_t{0} : lane.pending.front()->submission, std::memory_order_release);
}

bool DecodeOrder::EarlierPending(std::uint32_t queue, std::uint64_t submission) const {
    return queue < Queues && lanes[queue].oldest.load(std::memory_order_acquire) < submission;
}

DecodeOrder::Write DecodeOrder::EarlierWrite(std::uint32_t queue, std::uint64_t submission) const {
    if (!EarlierPending(queue, submission)) return {};
    std::vector<std::shared_ptr<Item>> earlier;
    {
        std::lock_guard lock(lanes[queue].mutex);
        for (const auto& item : lanes[queue].pending) {
            if (item->submission < submission) earlier.push_back(item);
        }
    }
    for (auto item = earlier.rbegin(); item != earlier.rend(); ++item) {
        auto& held = **item;
        if (held.decoded.load(std::memory_order_acquire)) return {};
        std::optional<std::uint32_t> last;
        {
            std::lock_guard lock(held.mutex);
            if (held.find) {
                held.last = held.find();
                held.find = {};
            }
            last = held.last;
        }
        if (!last.has_value()) continue;
        const Write write{*item, *last};
        return write.Pending() ? write : Write{};
    }
    return {};
}

}
