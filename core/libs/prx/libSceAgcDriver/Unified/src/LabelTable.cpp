#include "prx/libSceAgcDriver/Unified/include/LabelTable.hpp"
#include <algorithm>
#include <cstring>

namespace AgcDriver::Unified::Labels {

std::uint64_t LabelTable::Note(std::uint64_t address, std::span<const std::byte> bytes, std::uint32_t queue) {
    std::lock_guard lock(mutex);
    const auto stamp = serial.fetch_add(1, std::memory_order_acq_rel) + 1u;
    if (bytes.size() > BlockFromBytes) {
        auto& block = blocks[address];
        block.stamp = stamp;
        block.queue = queue;
        block.bytes.assign(bytes.begin(), bytes.end());
        widest = std::max<std::uint64_t>(widest, bytes.size());
        return stamp;
    }
    for (std::size_t offset = 0; offset + sizeof(std::uint32_t) <= bytes.size(); offset += sizeof(std::uint32_t)) {
        auto& history = words[address + offset];
        std::shift_right(history.begin(), history.end(), 1);
        history[0].stamp = stamp;
        history[0].queue = queue;
        std::memcpy(&history[0].value, bytes.data() + offset, sizeof(std::uint32_t));
    }
    return stamp;
}

std::vector<Entry> LabelTable::storesOf(std::uint64_t address) const {
    std::vector<Entry> stores;
    if (const auto found = words.find(address); found != words.end()) {
        for (const auto& entry : found->second) {
            if (entry.stamp != 0u) stores.push_back(entry);
        }
    }
    for (auto block = blocks.upper_bound(address); block != blocks.begin();) {
        --block;
        const auto offset = address - block->first;
        if (offset >= widest) break;
        if (offset + sizeof(std::uint32_t) > block->second.bytes.size() || offset % sizeof(std::uint32_t) != 0u) continue;
        Entry entry{block->second.stamp, 0u, block->second.queue};
        std::memcpy(&entry.value, block->second.bytes.data() + offset, sizeof(std::uint32_t));
        stores.push_back(entry);
    }
    std::sort(stores.begin(), stores.end(), [](const Entry& left, const Entry& right) { return left.stamp > right.stamp; });
    return stores;
}

std::optional<Issued> LabelTable::IssuedAfter(std::uint64_t address, std::size_t bytes, std::uint64_t after, const std::function<bool(std::uint64_t value)>& compares) const {
    std::lock_guard lock(mutex);
    const auto low = storesOf(address);
    if (low.empty()) return std::nullopt;
    const auto high = bytes == 8u ? storesOf(address + 4u) : std::vector<Entry>{};
    if (bytes == 8u && high.empty()) return std::nullopt;
    for (const auto& entry : low) {
        if (entry.stamp <= after) continue;
        std::uint64_t value = entry.value;
        if (bytes == 8u) {
            const auto upper = std::find_if(high.begin(), high.end(), [&](const Entry& other) { return other.stamp == entry.stamp; });
            if (upper == high.end()) continue;
            value |= static_cast<std::uint64_t>(upper->value) << 32u;
        }
        if (compares(value)) return Issued{entry.stamp, entry.queue, value};
    }
    return std::nullopt;
}

Entry LabelTable::latestOf(std::uint64_t address) const {
    Entry latest;
    if (const auto found = words.find(address); found != words.end()) latest = found->second[0];
    for (auto block = blocks.upper_bound(address); block != blocks.begin();) {
        --block;
        const auto offset = address - block->first;
        if (offset >= widest) break;
        if (block->second.stamp <= latest.stamp || offset + sizeof(std::uint32_t) > block->second.bytes.size() || offset % sizeof(std::uint32_t) != 0u) continue;
        latest.stamp = block->second.stamp;
        latest.queue = block->second.queue;
        std::memcpy(&latest.value, block->second.bytes.data() + offset, sizeof(std::uint32_t));
    }
    return latest;
}

std::optional<Issued> LabelTable::Latest(std::uint64_t address, std::size_t bytes) const {
    if (bytes != sizeof(std::uint32_t) && bytes != sizeof(std::uint64_t)) return std::nullopt;
    std::lock_guard lock(mutex);
    const auto entry = latestOf(address);
    if (entry.stamp == 0u) return std::nullopt;
    std::uint64_t value = entry.value;
    if (bytes == sizeof(std::uint64_t)) {
        const auto high = latestOf(address + sizeof(std::uint32_t));
        if (high.stamp != entry.stamp) return std::nullopt;
        value |= static_cast<std::uint64_t>(high.value) << 32u;
    }
    return Issued{entry.stamp, entry.queue, value};
}

void LabelTable::Clear() {
    std::lock_guard lock(mutex);
    words.clear();
    blocks.clear();
    widest = 0;
}

LabelTable& Table() {
    static LabelTable table;
    return table;
}

}
