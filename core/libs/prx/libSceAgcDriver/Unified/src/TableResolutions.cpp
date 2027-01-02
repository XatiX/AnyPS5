#include "prx/libSceAgcDriver/Unified/include/TableResolutions.hpp"
#include "prx/libSceAgcDriver/Unified/include/TableMirror.hpp"
#include <algorithm>
#include <array>
#include <cstdio>
#include <cstdlib>
#include <shared_mutex>
#include <string>

namespace AgcDriver::Unified::Tables {

namespace {

std::size_t columnBytes(const std::vector<ShaderRecompiler::ImageTableColumnSnapshot>& columns) {
    std::size_t total = 0;
    for (const auto& column : columns) {
        total += sizeof(column) + column.codes.size() * sizeof(std::uint32_t) + column.words.size() * sizeof(ShaderRecompiler::DescriptorValue) + column.pointers.size() * sizeof(std::uint64_t) + column.readRanges.size() * 16u;
        for (const auto& view : column.resourceViews) total += view.words.size() * sizeof(ShaderRecompiler::DescriptorValue) + view.identities.size() * sizeof(ShaderRecompiler::RegisteredImageView);
    }
    return total;
}

std::size_t resolvedBytes(const ShaderRecompiler::ResolvedImageTables& resolved) {
    return sizeof(resolved) + resolved.map.size() * sizeof(std::uint32_t) + resolved.elements.size() * sizeof(ShaderRecompiler::ImageTableElement) + resolved.samplers.size() * sizeof(ShaderRecompiler::ImageTableSamplerElement) + resolved.poison.size() * sizeof(ShaderRecompiler::ImageTablePoisonRecord);
}

}

namespace {

template <typename T>
bool sameValues(const ShaderRecompiler::SharedValues<T>& left, const ShaderRecompiler::SharedValues<T>& right, bool byContent) {
    if (left.Shares(right)) return true;
    if (!byContent || left.size() != right.size() || left.Hash() != right.Hash()) return false;
    return std::equal(left.begin(), left.end(), right.begin());
}

template <typename T>
bool sameValuesTrack(const ShaderRecompiler::SharedValues<T>& left, const ShaderRecompiler::SharedValues<T>& right, bool byContent, bool& usedContent) {
    if (left.Shares(right)) return true;
    if (!byContent || left.size() != right.size() || left.Hash() != right.Hash()) return false;
    if (!std::equal(left.begin(), left.end(), right.begin())) return false;
    usedContent = true;
    return true;
}

bool sameColumnsOnePass(const std::vector<ShaderRecompiler::ImageTableColumnSnapshot>& left, const std::vector<ShaderRecompiler::ImageTableColumnSnapshot>& right, bool byContent, bool& usedContent) {
    if (left.size() != right.size()) return false;
    for (std::size_t index = 0; index < left.size(); ++index) {
        const auto& a = left[index];
        const auto& b = right[index];
        if (a.base != b.base || a.size != b.size || a.records != b.records || a.keys != b.keys || a.fault != b.fault || a.outside != b.outside || a.nested != b.nested || a.pointerKeyed != b.pointerKeyed) return false;
        if (!sameValuesTrack(a.pointers, b.pointers, byContent, usedContent) || !sameValuesTrack(a.codes, b.codes, byContent, usedContent) || !sameValuesTrack(a.words, b.words, byContent, usedContent) || a.resourceViews != b.resourceViews) return false;
    }
    return true;
}

std::uint64_t contentOf(const std::vector<ShaderRecompiler::ImageTableColumnSnapshot>& tables, const std::vector<ShaderRecompiler::ImageTableColumnSnapshot>& nested) {
    std::uint64_t hash = tables.size();
    const auto mix = [&](std::uint64_t value) {
        hash = (hash ^ value) * 0x9e3779b97f4a7c15ull;
        hash ^= hash >> 32u;
    };
    for (const auto* columns : {&tables, &nested}) {
        for (const auto& column : *columns) {
            mix(column.base);
            mix(column.size);
            mix((static_cast<std::uint64_t>(column.records) << 32u) | column.keys);
            mix(column.pointers.Hash());
            mix(column.codes.Hash());
            mix(column.words.Hash());
            for (const auto& view : column.resourceViews) mix(view.words.Hash());
        }
    }
    return hash;
}

void fillDirectSamplers(const ShaderRecompiler::ShaderInfo& info, const ShaderRecompiler::ResourceSnapshot& snapshot, std::vector<ShaderRecompiler::DescriptorValue>& out) {
    out.clear();
    for (const auto& pair : info.sampledPairs) {
        if (pair.sampler >= info.samplers.size() || info.samplers[pair.sampler].table != ShaderRecompiler::NoTable) continue;
        out.push_back(pair.sampler < snapshot.samplers.size() ? snapshot.samplers[pair.sampler] : ShaderRecompiler::DescriptorValue{});
    }
}

enum class Change { Tables, Base, Size, Keys, Flags, Pointers, Codes, Views, Words, Identities };

Change classifyColumns(const std::vector<ShaderRecompiler::ImageTableColumnSnapshot>& before, const std::vector<ShaderRecompiler::ImageTableColumnSnapshot>& after, bool& moved) {
    if (before.size() != after.size()) return Change::Tables;
    auto worst = Change::Identities;
    for (std::size_t index = 0; index < before.size(); ++index) {
        const auto& a = before[index];
        const auto& b = after[index];
        if (a.base != b.base) moved = true;
        if (a.size != b.size) worst = std::min(worst, Change::Size);
        else if (a.records != b.records || a.keys != b.keys) worst = std::min(worst, Change::Keys);
        else if (a.fault != b.fault || a.outside != b.outside || a.nested != b.nested || a.pointerKeyed != b.pointerKeyed) worst = std::min(worst, Change::Flags);
        if (worst <= Change::Flags) continue;
        if (!sameValues(a.pointers, b.pointers, true)) return Change::Pointers;
        if (!sameValues(a.codes, b.codes, true)) {
            worst = std::min(worst, Change::Codes);
            continue;
        }
        if (a.resourceViews.size() != b.resourceViews.size()) {
            worst = std::min(worst, Change::Views);
            continue;
        }
        bool viewsDiffer = false;
        bool wordsDiffer = !sameValues(a.words, b.words, true);
        for (std::size_t view = 0; view < a.resourceViews.size(); ++view) {
            if (a.resourceViews[view].resource != b.resourceViews[view].resource) viewsDiffer = true;
            else if (!sameValues(a.resourceViews[view].words, b.resourceViews[view].words, true)) wordsDiffer = true;
        }
        if (viewsDiffer) worst = std::min(worst, Change::Views);
        else if (wordsDiffer) worst = std::min(worst, Change::Words);
    }
    return worst;
}

void noteChange(ResolutionCounts& counts, Change change) {
    switch (change) {
    case Change::Tables: counts.changedTables++; break;
    case Change::Base: counts.changedBase++; break;
    case Change::Size: counts.changedSize++; break;
    case Change::Keys: counts.changedKeys++; break;
    case Change::Flags: counts.changedFlags++; break;
    case Change::Pointers: counts.changedPointers++; break;
    case Change::Codes: counts.changedCodes++; break;
    case Change::Views: counts.changedViews++; break;
    case Change::Words: counts.changedWords++; break;
    case Change::Identities: counts.changedIdentities++; break;
    }
}

void addCounts(ResolutionCounts& counts, const ResolutionCounts& added) {
    counts.changedTables += added.changedTables;
    counts.changedBase += added.changedBase;
    counts.changedSize += added.changedSize;
    counts.changedKeys += added.changedKeys;
    counts.changedFlags += added.changedFlags;
    counts.changedPointers += added.changedPointers;
    counts.changedCodes += added.changedCodes;
    counts.changedViews += added.changedViews;
    counts.changedWords += added.changedWords;
    counts.changedIdentities += added.changedIdentities;
    counts.movedOnly += added.movedOnly;
    counts.movedWords += added.movedWords;
    counts.movedMore += added.movedMore;
    counts.movePatched += added.movePatched;
    counts.moveMismatches += added.moveMismatches;
    counts.patchRefused += added.patchRefused;
}

}

bool SameColumns(const std::vector<ShaderRecompiler::ImageTableColumnSnapshot>& left, const std::vector<ShaderRecompiler::ImageTableColumnSnapshot>& right, bool byContent) {
    if (left.size() != right.size()) return false;
    for (std::size_t index = 0; index < left.size(); ++index) {
        const auto& a = left[index];
        const auto& b = right[index];
        if (a.base != b.base || a.size != b.size || a.records != b.records || a.keys != b.keys || a.fault != b.fault || a.outside != b.outside || a.nested != b.nested || a.pointerKeyed != b.pointerKeyed) return false;
        if (!sameValues(a.pointers, b.pointers, byContent) || !sameValues(a.codes, b.codes, byContent) || !sameValues(a.words, b.words, byContent) || a.resourceViews != b.resourceViews) return false;
    }
    return true;
}

TableResolutions::Found TableResolutions::FindPrepared(const ShaderRecompiler::ShaderInfo& info, const ShaderRecompiler::ResourceSnapshot& snapshot, std::uint64_t memoKey, const Resolve& resolve, const Prepare& prepare) {
    std::vector<ShaderRecompiler::DescriptorValue> samplers;
    fillDirectSamplers(info, snapshot, samplers);
    const auto content = contentOf(snapshot.tables.tables, snapshot.tables.nested);
    {
        std::shared_lock lock(mutex);
        const auto nextFinds = finds.load(std::memory_order_relaxed) + 1u;
        const auto tailFound = order.empty() ? 0u : order.back()->found.load(std::memory_order_relaxed);
        const bool needsIdleEvict = idleFinds != 0u && order.size() > 1u && nextFinds > tailFound && nextFinds - tailFound > idleFinds;
        if (!needsIdleEvict) {
            if (const auto found = byKey.find(memoKey); found != byKey.end()) {
                for (const auto& entry : found->second) {
                    if (entry->content != content || entry->samplers != samplers) continue;
                    bool usedContent = false;
                    if (!sameColumnsOnePass(entry->columns->tables, snapshot.tables.tables, false, usedContent)
                        || !sameColumnsOnePass(entry->columns->nested, snapshot.tables.nested, false, usedContent)) continue;
                    const auto entryFound = entry->found.load(std::memory_order_relaxed);
                    const bool needsSplice = entry->held && entry->at != order.begin()
                        && (entry->at == std::prev(order.end()) || (nextFinds > entryFound && nextFinds - entryFound >= 512u));
                    if (!needsSplice) {
                        const auto f = finds.fetch_add(1u, std::memory_order_relaxed) + 1u;
                        const auto c = clock.fetch_add(1u, std::memory_order_relaxed) + 1u;
                        entry->used.store(c, std::memory_order_relaxed);
                        entry->found.store(f, std::memory_order_relaxed);
                        fastHits.fetch_add(1u, std::memory_order_relaxed);
                        return {entry->resolved, entry->prepared};
                    }
                    break;
                }
            }
        }
    }
    Dropped dropped;
    std::lock_guard contentLock(contentLocks[static_cast<std::size_t>(((memoKey ^ content) * 0x9e3779b97f4a7c15ull) >> 56u) % ContentLocks].mutex);
    std::vector<std::pair<std::shared_ptr<Entry>, std::shared_ptr<const Columns>>> matches;
    std::shared_ptr<const Columns> otherSamplers;
    std::shared_ptr<Entry> latest;
    std::shared_ptr<const Columns> latestColumns;
    bool known = false;
    std::uint64_t curFinds = 0;
    {
        std::lock_guard lock(mutex);
        curFinds = finds.fetch_add(1u, std::memory_order_relaxed) + 1u;
        if (idleFinds != 0u && order.size() > 1u) evictIdle(dropped);
        if (const auto found = byKey.find(memoKey); found != byKey.end()) {
            known = !found->second.empty();
            for (const auto& entry : found->second) {
                if (entry->samplers != samplers) {
                    if (entry->content == content) otherSamplers = entry->columns;
                    continue;
                }
                if (entry->content == content) matches.emplace_back(entry, entry->columns);
                if (latest == nullptr || entry->used.load(std::memory_order_relaxed) > latest->used.load(std::memory_order_relaxed)) latest = entry;
            }
        }
        if (latest != nullptr) latestColumns = latest->columns;
    }
    for (const auto& [entry, columns] : matches) {
        bool usedContent = false;
        if (!sameColumnsOnePass(columns->tables, snapshot.tables.tables, comparesContent, usedContent) || !sameColumnsOnePass(columns->nested, snapshot.tables.nested, comparesContent, usedContent)) continue;
        auto renewed = usedContent ? std::make_shared<const Columns>(snapshot.tables.tables, snapshot.tables.nested) : nullptr;
        std::lock_guard lock(mutex);
        if (renewed != nullptr) entry->columns.swap(renewed);
        if (entry->held && entry->at != order.begin()) order.splice(order.begin(), order, entry->at);
        entry->used.store(clock.fetch_add(1u, std::memory_order_relaxed) + 1u, std::memory_order_relaxed);
        entry->found.store(curFinds, std::memory_order_relaxed);
        (usedContent ? counts.contentHits : counts.hits)++;
        return {entry->resolved, entry->prepared};
    }
    const bool samplersOnly = otherSamplers != nullptr && SameColumns(otherSamplers->tables, snapshot.tables.tables, comparesContent) && SameColumns(otherSamplers->nested, snapshot.tables.nested, comparesContent);
    ResolutionCounts noted;
    std::shared_ptr<const ShaderRecompiler::ResolvedImageTables> patched;
    std::vector<std::uint32_t> changedElements;
    bool changesKnown = false;
    const char* refusal = "";
    if (!samplersOnly && latest != nullptr) {
        bool moved = false;
        const auto change = latestColumns->nested.size() != snapshot.tables.nested.size() ? Change::Tables : std::min(classifyColumns(latestColumns->tables, snapshot.tables.tables, moved), classifyColumns(latestColumns->nested, snapshot.tables.nested, moved));
        if (moved) (change == Change::Identities ? noted.movedOnly : change == Change::Words ? noted.movedWords : noted.movedMore)++;
        noteChange(noted, change);
        if (change == Change::Words || change == Change::Identities || change == Change::Codes) {
            patched = ShaderRecompiler::ResourceMaterializer::PatchImageTables(info, snapshot, memoKey, latestColumns->tables, *latest->resolved, refusal, &changedElements);
            changesKnown = patched != nullptr;
            if (patched == nullptr) noted.patchRefused++;
        }
    }
    auto resolved = patched;
    if (patched != nullptr) {
        noted.movePatched++;
    } else {
        resolved = resolve();
    }
    if (resolved == nullptr) return {};
    auto entry = std::make_shared<Entry>();
    entry->memoKey = memoKey;
    entry->content = content;
    entry->columns = std::make_shared<const Columns>(snapshot.tables.tables, snapshot.tables.nested);
    entry->samplers = std::move(samplers);
    entry->resolved = resolved;
    if (prepare) entry->prepared = prepare(*resolved);
    if (entry->prepared != nullptr) entry->prepared->chain = memoKey;
    if (entry->prepared != nullptr && changesKnown) {
        std::ranges::sort(changedElements);
        changedElements.erase(std::unique(changedElements.begin(), changedElements.end()), changedElements.end());
        entry->prepared->parent = latest->resolved;
        entry->prepared->parentElements = latest->resolved->elements.size();
        entry->prepared->changedElements = std::move(changedElements);
    }
    entry->bytes = sizeof(Entry) + columnBytes(entry->columns->tables) + columnBytes(entry->columns->nested) + resolvedBytes(*resolved);
    std::lock_guard lock(mutex);
    addCounts(counts, noted);
    if (noted.patchRefused != 0u) counts.refusals[refusal]++;
    (samplersOnly ? counts.samplersChanged : known ? counts.changed : counts.fresh)++;
    entry->used.store(clock.fetch_add(1u, std::memory_order_relaxed) + 1u, std::memory_order_relaxed);
    entry->found.store(curFinds, std::memory_order_relaxed);
    if (entry->bytes <= budget) insert(entry, dropped);
    return {resolved, entry->prepared};
}

void TableResolutions::insert(const std::shared_ptr<Entry>& entry, Dropped& dropped) {
    auto& keyed = byKey[entry->memoKey];
    std::size_t keyedBytes = 0u;
    for (const auto& held : keyed) keyedBytes += held->bytes;
    const auto keyBudget = budget / 4u;
    while (!keyed.empty() && (keyed.size() >= ResolutionKeyEntries || (keyed.size() >= 4u && keyBudget != 0u && keyedBytes + entry->bytes > keyBudget))) {
        const auto oldest = std::ranges::min_element(keyed, {}, [](const auto& held) { return held->used.load(std::memory_order_relaxed); });
        keyedBytes -= (*oldest)->bytes;
        bytes -= (*oldest)->bytes;
        (*oldest)->held = false;
        order.erase((*oldest)->at);
        dropped.push_back(std::move(*oldest));
        keyed.erase(oldest);
        counts.evicted++;
    }
    bytes += entry->bytes;
    order.push_front(entry);
    entry->at = order.begin();
    entry->held = true;
    keyed.push_back(entry);
    while (bytes > budget && order.size() > 1u) evictEntry(order.back(), dropped);
}

void TableResolutions::evictEntry(const std::shared_ptr<Entry>& target, Dropped& dropped) {
    const auto entry = target;
    auto& keyed = byKey[entry->memoKey];
    std::erase(keyed, entry);
    if (keyed.empty()) byKey.erase(entry->memoKey);
    bytes -= entry->bytes;
    entry->held = false;
    order.erase(entry->at);
    dropped.push_back(entry);
    counts.evicted++;
}

void TableResolutions::evictIdle(Dropped& dropped) {
    const auto curFinds = finds.load(std::memory_order_relaxed);
    const auto& entry = order.back();
    const auto entryFound = entry->found.load(std::memory_order_relaxed);
    if (curFinds <= entryFound || curFinds - entryFound <= idleFinds) return;
    if (entry->resolved.use_count() == 1) return evictEntry(entry, dropped);
    entry->found.store(curFinds, std::memory_order_relaxed);
    order.splice(order.begin(), order, entry->at);
}

ResolutionCounts TableResolutions::Counts() const {
    std::lock_guard lock(mutex);
    auto out = counts;
    out.hits += fastHits.load(std::memory_order_relaxed);
    out.held = order.size();
    out.bytes = bytes;
    return out;
}

}
