#include "prx/libSceAgcDriver/Unified/include/Templates.hpp"
#include <algorithm>
#include <vector>

namespace AgcDriver::Unified::Resolve {

TemplateTable::TemplateTable(std::uint64_t budgetBytes) : budget(budgetBytes) {}

std::shared_ptr<const ShaderRecompiler::ResultTemplate> TemplateTable::Find(std::uint64_t key) {
    std::lock_guard lock(mutex);
    const auto found = entries.find(key);
    if (found == entries.end()) return nullptr;
    found->second.used = ++clock;
    counts.hits++;
    return found->second.shape;
}

std::shared_ptr<const ShaderRecompiler::ResultTemplate> TemplateTable::Store(std::uint64_t key, std::shared_ptr<const ShaderRecompiler::ResultTemplate> entry, bool replace) {
    std::lock_guard lock(mutex);
    auto& slot = entries[key];
    if (!replace && slot.shape != nullptr) {
        slot.used = ++clock;
        return slot.shape;
    }
    const auto bytes = ShaderRecompiler::ResultTemplateBytes(*entry);
    heldBytes -= slot.bytes;
    slot = {entry, bytes, ++clock};
    heldBytes += bytes;
    if (budget != 0 && heldBytes > budget) evict();
    return entry;
}

void TemplateTable::CountBuild(bool rebuild) {
    std::lock_guard lock(mutex);
    counts.builds++;
    if (rebuild) counts.rebuilds++;
}

std::uint64_t TemplateTable::HeldBytes() const {
    std::lock_guard lock(mutex);
    return heldBytes;
}

std::size_t TemplateTable::Size() const {
    std::lock_guard lock(mutex);
    return entries.size();
}

TemplateTable::Counts TemplateTable::TakeCounts() {
    std::lock_guard lock(mutex);
    const auto taken = counts;
    counts = {};
    return taken;
}

void TemplateTable::evict() {
    std::vector<std::pair<std::uint64_t, std::uint64_t>> order;
    order.reserve(entries.size());
    for (const auto& [key, entry] : entries) order.emplace_back(entry.used, key);
    std::ranges::sort(order);
    const auto target = budget - budget / 8u;
    for (const auto& [used, key] : order) {
        if (heldBytes <= target || entries.size() <= 1u) break;
        const auto found = entries.find(key);
        heldBytes -= found->second.bytes;
        entries.erase(found);
        counts.evictions++;
    }
}

}
