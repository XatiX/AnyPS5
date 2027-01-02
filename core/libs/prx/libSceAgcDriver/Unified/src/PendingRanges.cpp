#include "prx/libSceAgcDriver/Unified/include/PendingRanges.hpp"
#include <algorithm>
#include <mutex>

namespace AgcDriver::Unified::Labels {

void PendingRanges::hold(std::uint32_t bucket, const Range& range) {
    for (auto index = heads[bucket]; index != None; index = nodes[index].next) {
        if (nodes[index].range == range) {
            ++nodes[index].refs;
            return;
        }
    }
    auto index = spare;
    if (index != None) {
        spare = nodes[index].next;
    } else {
        index = static_cast<std::uint32_t>(nodes.size());
        nodes.emplace_back();
    }
    nodes[index] = {range, heads[bucket], 1u};
    if (heads[bucket] == None) {
        auto& word = filter[bucket >> 6u];
        word.store(word.load(std::memory_order_relaxed) | std::uint64_t{1} << (bucket & 63u), std::memory_order_release);
    }
    heads[bucket] = index;
}

bool PendingRanges::release(std::uint32_t bucket, const Range& range) {
    for (auto* link = &heads[bucket]; *link != None; link = &nodes[*link].next) {
        const auto index = *link;
        if (nodes[index].range != range) continue;
        if (--nodes[index].refs != 0u) return true;
        *link = nodes[index].next;
        nodes[index] = {{}, spare, 0u};
        spare = index;
        if (heads[bucket] == None) {
            auto& word = filter[bucket >> 6u];
            word.store(word.load(std::memory_order_relaxed) & ~(std::uint64_t{1} << (bucket & 63u)), std::memory_order_release);
        }
        return true;
    }
    return false;
}

void PendingRanges::Note(std::uint64_t address, std::uint64_t bytes) {
    if (bytes == 0u) return;
    const Range range{address, address + bytes};
    std::lock_guard lock(mutex);
    if (isWide(range)) {
        wide.push_back(range);
        wideCount.store(wide.size(), std::memory_order_release);
    } else {
        const auto last = (range.end - 1u) / UnitBytes;
        for (auto unit = range.begin / UnitBytes; unit <= last; ++unit) hold(bucketOf(unit), range);
    }
    count.store(count.load(std::memory_order_relaxed) + 1u, std::memory_order_release);
}

void PendingRanges::NoteBatch(std::span<const std::pair<std::uint64_t, std::uint64_t>> ranges) {
    if (ranges.empty()) return;
    std::lock_guard lock(mutex);
    std::size_t added = 0;
    bool addedWide = false;
    for (const auto& [address, bytes] : ranges) {
        if (bytes == 0u) continue;
        const Range range{address, address + bytes};
        if (isWide(range)) {
            wide.push_back(range);
            addedWide = true;
        } else {
            const auto last = (range.end - 1u) / UnitBytes;
            for (auto unit = range.begin / UnitBytes; unit <= last; ++unit) hold(bucketOf(unit), range);
        }
        ++added;
    }
    if (addedWide) wideCount.store(wide.size(), std::memory_order_release);
    if (added != 0u) count.store(count.load(std::memory_order_relaxed) + added, std::memory_order_release);
}

bool PendingRanges::Drop(std::uint64_t address, std::uint64_t bytes) {
    if (bytes == 0u) return false;
    std::lock_guard lock(mutex);
    return drop({address, address + bytes});
}

void PendingRanges::Drop(std::span<const std::pair<std::uint64_t, std::uint64_t>> dropped) {
    if (dropped.empty()) return;
    std::lock_guard lock(mutex);
    for (const auto& [address, bytes] : dropped) {
        if (bytes != 0u) static_cast<void>(drop({address, address + bytes}));
    }
}

bool PendingRanges::drop(const Range& range) {
    if (isWide(range)) {
        const auto found = std::ranges::find(wide, range);
        if (found == wide.end()) return false;
        *found = wide.back();
        wide.pop_back();
        wideCount.store(wide.size(), std::memory_order_release);
    } else {
        const auto last = (range.end - 1u) / UnitBytes;
        for (auto unit = range.begin / UnitBytes; unit <= last; ++unit) {
            if (!release(bucketOf(unit), range)) return false;
        }
    }
    count.store(count.load(std::memory_order_relaxed) - 1u, std::memory_order_release);
    return true;
}

bool PendingRanges::Overlaps(std::uint64_t address, std::uint64_t bytes) const {
    if (bytes == 0u || count.load(std::memory_order_acquire) == 0u) return false;
    const Range asked{address, address + bytes};
    const auto first = asked.begin / UnitBytes;
    const auto last = (asked.end - 1u) / UnitBytes;
    const bool everywhere = isWide(asked);
    if (!everywhere && wideCount.load(std::memory_order_acquire) == 0u) {
        bool held = false;
        for (auto unit = first; unit <= last && !held; ++unit) held = marked(bucketOf(unit));
        if (!held) return false;
    }
    std::lock_guard lock(mutex);
    if (std::ranges::any_of(wide, [&](const Range& range) { return range.Meets(asked); })) return true;
    if (everywhere) return std::ranges::any_of(nodes, [&](const Node& node) { return node.range.Meets(asked); });
    for (auto unit = first; unit <= last; ++unit) {
        for (auto index = heads[bucketOf(unit)]; index != None; index = nodes[index].next) {
            if (nodes[index].range.Meets(asked)) return true;
        }
    }
    return false;
}

}
