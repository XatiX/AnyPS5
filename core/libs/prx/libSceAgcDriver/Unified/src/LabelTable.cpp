#include "prx/libSceAgcDriver/Unified/include/LabelTable.hpp"
#include <algorithm>
#include <cstring>

namespace AgcDriver::Unified::Labels {

namespace {

constexpr std::size_t FirstWords = 4096;

std::uint64_t markOf(std::uint64_t stamp, bool pending) {
    return (stamp << 1u) | (pending ? 1u : 0u);
}

}

void LabelTable::Word::Push(std::uint64_t mark, std::uint32_t value, std::uint64_t writerFloor) {
    if (((mark | marks[0] | marks[1] | marks[2] | marks[3]) & 1u) != 0u) {
        std::shift_right(marks.begin(), marks.end(), 1);
        std::shift_right(values.begin(), values.end(), 1);
    }
    marks[0] = mark;
    values[0] = value;
    floor = std::max(floor, writerFloor);
}

void LabelTable::Word::Drop(std::size_t at) {
    std::shift_left(marks.begin() + static_cast<std::ptrdiff_t>(at), marks.end(), 1);
    std::shift_left(values.begin() + static_cast<std::ptrdiff_t>(at), values.end(), 1);
    marks.back() = 0u;
    values.back() = 0u;
}

std::size_t LabelTable::placeOf(std::uint64_t address) const {
    const auto pairs = words.size() / 2u;
    const auto key = address + 1u;
    const auto half = static_cast<std::size_t>((address >> 2u) & 1u);
    for (auto pair = static_cast<std::size_t>(((address >> 3u) * 0x9e3779b97f4a7c15ull) >> 32u) & (pairs - 1u);; pair = (pair + 1u) & (pairs - 1u)) {
        const auto at = pair * 2u + half;
        if (words[at].key == key || words[at].key == 0u) return at;
    }
}

const LabelTable::Word* LabelTable::find(std::uint64_t address) const {
    if (words.empty()) return nullptr;
    const auto& word = words[placeOf(address)];
    return word.key != 0u ? &word : nullptr;
}

LabelTable::Word& LabelTable::wordAt(std::uint64_t address) {
    if (words.empty()) words.resize(FirstWords);
    auto at = placeOf(address);
    if (words[at].key != 0u) return words[at];
    if ((used + 1u) * 4u > words.size()) {
        std::vector<Word> larger(words.size() * 2u);
        larger.swap(words);
        for (const auto& word : larger) {
            if (word.key != 0u) words[placeOf(word.key - 1u)] = word;
        }
        at = placeOf(address);
    }
    ++used;
    words[at].key = address + 1u;
    return words[at];
}

std::uint64_t LabelTable::Note(std::uint64_t address, std::span<const std::byte> bytes, std::uint64_t floor) {
    std::lock_guard lock(mutex);
    const auto stamp = serial.load(std::memory_order_relaxed) + 1u;
    serial.store(stamp, std::memory_order_release);
    if (bytes.size() > BlockFromBytes) {
        auto& block = blocks[address];
        block.stamp = stamp;
        block.floor = std::max(block.floor, floor);
        block.bytes.assign(bytes.begin(), bytes.end());
        widest = std::max<std::uint64_t>(widest, bytes.size());
        return stamp;
    }
    for (std::size_t offset = 0; offset + sizeof(std::uint32_t) <= bytes.size(); offset += sizeof(std::uint32_t)) {
        std::uint32_t value = 0;
        std::memcpy(&value, bytes.data() + offset, sizeof(value));
        wordAt(address + offset).Push(markOf(stamp, false), value, floor);
    }
    return stamp;
}

void LabelTable::NoteSmallBatch(std::span<const SmallLabel> labels, std::uint64_t floor) {
    if (labels.empty()) return;
    std::lock_guard lock(mutex);
    auto stamp = serial.load(std::memory_order_relaxed);
    for (const auto& label : labels) {
        ++stamp;
        const auto mark = markOf(stamp, false);
        const auto bytes = std::min<std::size_t>(label.size, sizeof(label.value));
        if (bytes == sizeof(std::uint32_t)) {
            wordAt(label.address).Push(mark, static_cast<std::uint32_t>(label.value), floor);
        } else if (bytes == sizeof(std::uint64_t)) {
            wordAt(label.address).Push(mark, static_cast<std::uint32_t>(label.value), floor);
            wordAt(label.address + sizeof(std::uint32_t)).Push(mark, static_cast<std::uint32_t>(label.value >> 32u), floor);
        } else {
            for (std::size_t offset = 0; offset + sizeof(std::uint32_t) <= bytes; offset += sizeof(std::uint32_t)) {
                wordAt(label.address + offset).Push(mark, static_cast<std::uint32_t>(label.value >> (offset * 8u)), floor);
            }
        }
    }
    serial.store(stamp, std::memory_order_release);
}

std::uint64_t LabelTable::ReserveTimestamp(std::uint64_t address, std::size_t bytes, std::uint64_t floor) {
    std::lock_guard lock(mutex);
    const auto stamp = serial.load(std::memory_order_relaxed) + 1u;
    serial.store(stamp, std::memory_order_release);
    for (std::size_t offset = 0; offset < bytes; offset += sizeof(std::uint32_t)) wordAt(address + offset).Push(markOf(stamp, true), 0u, floor);
    return stamp;
}

void LabelTable::FinishTimestamp(std::uint64_t address, std::size_t bytes, std::uint64_t stamp, std::optional<std::uint64_t> value) {
    std::lock_guard lock(mutex);
    if (words.empty()) return;
    for (std::size_t offset = 0; offset < bytes; offset += sizeof(std::uint32_t)) {
        auto& word = words[placeOf(address + offset)];
        const auto at = static_cast<std::size_t>(std::ranges::find(word.marks, markOf(stamp, true)) - word.marks.begin());
        if (word.key == 0u || at == word.marks.size()) continue;
        if (value) {
            word.values[at] = static_cast<std::uint32_t>(*value >> (offset * 8));
            word.marks[at] = markOf(stamp, false);
        } else {
            word.Drop(at);
        }
    }
}

LabelTable::Entry LabelTable::latestOf(std::uint64_t address) const {
    Entry latest;
    if (const auto* const word = find(address); word != nullptr) latest = {word->marks[0] >> 1u, word->floor, word->values[0], (word->marks[0] & 1u) != 0u};
    for (auto block = blocks.upper_bound(address); block != blocks.begin();) {
        --block;
        const auto offset = address - block->first;
        if (offset >= widest) break;
        if (block->second.stamp <= latest.stamp || offset + sizeof(std::uint32_t) > block->second.bytes.size() || offset % sizeof(std::uint32_t) != 0u) continue;
        latest.pending = false;
        latest.floor = std::max(latest.floor, block->second.floor);
        latest.stamp = block->second.stamp;
        std::memcpy(&latest.value, block->second.bytes.data() + offset, sizeof(std::uint32_t));
    }
    return latest;
}

std::optional<Issued> LabelTable::Latest(std::uint64_t address, std::size_t bytes) const {
    if (bytes != sizeof(std::uint32_t) && bytes != sizeof(std::uint64_t)) return std::nullopt;
    std::lock_guard lock(mutex);
    const auto entry = latestOf(address);
    if (entry.stamp == 0u || entry.pending) return std::nullopt;
    std::uint64_t value = entry.value;
    auto floor = entry.floor;
    if (bytes == sizeof(std::uint64_t)) {
        const auto high = latestOf(address + sizeof(std::uint32_t));
        if (high.pending || high.stamp != entry.stamp) return std::nullopt;
        value |= static_cast<std::uint64_t>(high.value) << 32u;
        floor = std::max(floor, high.floor);
    }
    return Issued{entry.stamp, value, floor};
}

void LabelTable::NoteSubmitted(std::uint64_t submission) {
    auto& slot = submitted[submission % SubmittedSlots];
    slot.submission.store(0u, std::memory_order_release);
    slot.stamp.store(Serial(), std::memory_order_release);
    slot.submission.store(submission, std::memory_order_release);
}

bool LabelTable::StoredSinceSubmitted(std::uint64_t submission, std::uint64_t stamp) const {
    const auto& slot = submitted[submission % SubmittedSlots];
    if (submission == 0u || slot.submission.load(std::memory_order_acquire) != submission) return false;
    const auto before = slot.stamp.load(std::memory_order_acquire);
    return slot.submission.load(std::memory_order_acquire) == submission && stamp > before;
}

void LabelTable::Clear() {
    std::lock_guard lock(mutex);
    words.clear();
    used = 0;
    blocks.clear();
    widest = 0;
}

WaitSources::Source* WaitSources::sourceOf(std::uint64_t address) {
    if (const auto found = sources.find(address); found != sources.end()) return &found->second;
    if (sources.size() >= MostAddresses) {
        std::erase_if(sources, [](const auto& entry) { return !entry.second.processor; });
        if (sources.size() >= MostAddresses) return nullptr;
    }
    return &sources[address];
}

bool WaitSources::OwnStore(std::uint64_t address, std::uint64_t guest, const std::optional<Issued>& latest) {
    if (!latest) return false;
    auto* source = sourceOf(address);
    if (source == nullptr) return false;
    if (latest->value != guest) source->processor = true;
    const bool fresh = latest->stamp > source->used;
    source->used = std::max(source->used, latest->stamp);
    return fresh && !source->processor;
}

void WaitSources::Blocked(std::uint64_t address, std::uint64_t guest, const std::optional<Issued>& latest) {
    if (!latest || latest->value == guest) return;
    if (auto* source = sourceOf(address); source != nullptr) source->used = std::max(source->used, latest->stamp);
}

LabelTable& Table() {
    static LabelTable table;
    return table;
}

}
