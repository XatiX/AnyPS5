#include "prx/libSceAgcDriver/Unified/include/TableResolutions.hpp"
#include <algorithm>
#include <array>
#include <cstdio>
#include <cstdlib>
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

void fillDirectSamplers(const ShaderRecompiler::ShaderInfo& info, const ShaderRecompiler::ResourceSnapshot& snapshot, std::vector<ShaderRecompiler::DescriptorValue>& out) {
    out.clear();
    for (const auto& pair : info.sampledPairs) {
        if (pair.sampler >= info.samplers.size() || info.samplers[pair.sampler].table != ShaderRecompiler::NoTable) continue;
        out.push_back(pair.sampler < snapshot.samplers.size() ? snapshot.samplers[pair.sampler] : ShaderRecompiler::DescriptorValue{});
    }
}

std::shared_ptr<const ShaderRecompiler::ResolvedImageTables> movedResolution(const ShaderRecompiler::ResolvedImageTables& previous, const ShaderRecompiler::ResourceSnapshot& snapshot) {
    namespace Abi = ShaderRecompiler::ImageTableAbi;
    if (!snapshot.tables.nested.empty()) return nullptr;
    for (const auto& column : snapshot.tables.tables) {
        if (column.nested || column.pointerKeyed) return nullptr;
    }
    auto moved = std::make_shared<ShaderRecompiler::ResolvedImageTables>(previous);
    for (std::uint32_t table = 0; table < snapshot.tables.tables.size(); ++table) {
        const auto header = Abi::TableHeader(table);
        if (header + Abi::TableBaseHigh >= moved->map.size()) return nullptr;
        const auto base = snapshot.tables.tables[table].base;
        moved->map[header + Abi::TableBaseLow] = static_cast<std::uint32_t>(base);
        moved->map[header + Abi::TableBaseHigh] = static_cast<std::uint32_t>(base >> 32u);
    }
    return moved;
}

std::pair<std::uint64_t, std::uint64_t> differingWords(const std::vector<ShaderRecompiler::ImageTableColumnSnapshot>& before, const std::vector<ShaderRecompiler::ImageTableColumnSnapshot>& after) {
    std::uint64_t differing = 0;
    std::uint64_t total = 0;
    for (std::size_t index = 0; index < before.size() && index < after.size(); ++index) {
        const auto& a = before[index].words;
        const auto& b = after[index].words;
        total += b.size();
        if (a.Shares(b) || a.size() != b.size()) {
            if (a.size() != b.size()) differing += b.size();
            continue;
        }
        for (std::size_t word = 0; word < b.size(); ++word) {
            if (!(a[word].dwords == b[word].dwords) || a[word].dwordCount != b[word].dwordCount) differing++;
        }
    }
    return {differing, total};
}

bool sameResolution(const ShaderRecompiler::ResolvedImageTables& left, const ShaderRecompiler::ResolvedImageTables& right) {
    if (left.map != right.map || left.faults != right.faults || left.elements.size() != right.elements.size() || left.samplers.size() != right.samplers.size() || left.poison.size() != right.poison.size()) return false;
    for (std::size_t index = 0; index < left.elements.size(); ++index) {
        const auto& a = left.elements[index];
        const auto& b = right.elements[index];
        if (a.words != b.words || a.dimension != b.dimension || a.depthCompare != b.depthCompare || a.kind != b.kind || a.samplers != b.samplers || a.atomic != b.atomic || a.atomic64 != b.atomic64) return false;
    }
    for (std::size_t index = 0; index < left.samplers.size(); ++index) {
        if (left.samplers[index].words != right.samplers[index].words || left.samplers[index].compare != right.samplers[index].compare || left.samplers[index].point != right.samplers[index].point) return false;
    }
    return true;
}

void reportPoison(const ShaderRecompiler::ResolvedImageTables& resolved, std::uint64_t memoKey) {
    namespace Abi = ShaderRecompiler::ImageTableAbi;
    static const bool enabled = std::getenv("APS5_RECODE_TABLE_POISON") != nullptr;
    static std::size_t largest = 8;
    static std::uint32_t lines = 0;
    static const std::uint32_t wanted = enabled ? static_cast<std::uint32_t>(std::strtoul(std::getenv("APS5_RECODE_TABLE_POISON"), nullptr, 16)) : 0u;
    static std::uint32_t matches = 0;
    if (wanted > 1u && matches < 12u) {
        for (const auto& record : resolved.poison) {
            if ((record.words[0] != wanted && (wanted >= 0x200u || ((record.words[1] >> 20u) & 0x1ffu) != wanted)) || matches >= 12u) continue;
            matches++;
            std::fprintf(stderr, "[recode-table-poison] key %016llx resource %u %s: %u words %08x %08x %08x %08x %08x %08x %08x %08x\n", static_cast<unsigned long long>(memoKey), record.resource, std::string(Abi::PoisonReasonName(record.reason)).c_str(), record.dwordCount, record.words[0], record.words[1], record.words[2], record.words[3], record.words[4], record.words[5], record.words[6], record.words[7]);
        }
    }
    if (!enabled || resolved.poison.size() <= largest || lines >= 60u) return;
    largest = resolved.poison.size();
    lines++;
    std::array<std::uint32_t, static_cast<std::size_t>(Abi::PoisonReason::Count)> reasons{};
    for (const auto& record : resolved.poison) reasons[std::min(static_cast<std::size_t>(record.reason), reasons.size() - 1u)]++;
    std::string text;
    for (std::size_t reason = 0; reason < reasons.size(); ++reason) {
        if (reasons[reason] != 0u) text += " " + std::string(Abi::PoisonReasonName(static_cast<Abi::PoisonReason>(reason))) + "=" + std::to_string(reasons[reason]);
    }
    std::fprintf(stderr, "[recode-table-poison] key %016llx: %zu poison records:%s\n", static_cast<unsigned long long>(memoKey), resolved.poison.size(), text.c_str());
    for (std::size_t index = resolved.poison.size() - std::min<std::size_t>(resolved.poison.size(), 4u); index < resolved.poison.size(); ++index) {
        const auto& record = resolved.poison[index];
        std::fprintf(stderr, "[recode-table-poison]   %zu resource %u %s: %u words %08x %08x %08x %08x %08x %08x %08x %08x\n", index, record.resource, std::string(Abi::PoisonReasonName(record.reason)).c_str(), record.dwordCount, record.words[0], record.words[1], record.words[2], record.words[3], record.words[4], record.words[5], record.words[6], record.words[7]);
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
    counts.wordsDiffering += added.wordsDiffering;
    counts.wordsCompared += added.wordsCompared;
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

std::vector<ShaderRecompiler::DescriptorValue> DirectSamplers(const ShaderRecompiler::ShaderInfo& info, const ShaderRecompiler::ResourceSnapshot& snapshot) {
    std::vector<ShaderRecompiler::DescriptorValue> samplers;
    fillDirectSamplers(info, snapshot, samplers);
    return samplers;
}

TableResolutions::Found TableResolutions::FindPrepared(const ShaderRecompiler::ShaderInfo& info, const ShaderRecompiler::ResourceSnapshot& snapshot, std::uint64_t memoKey, const Resolve& resolve, const Prepare& prepare) {
    std::vector<ShaderRecompiler::DescriptorValue> samplers;
    fillDirectSamplers(info, snapshot, samplers);
    std::lock_guard keyLock(keyLocks[static_cast<std::size_t>((memoKey * 0x9e3779b97f4a7c15ull) >> 58u) % KeyLocks]);
    std::vector<std::shared_ptr<Entry>> candidates;
    std::shared_ptr<Entry> latest;
    {
        std::lock_guard lock(mutex);
        ++finds;
        if (idleFinds != 0u && finds >= idleCheck) evictIdle();
        if (const auto found = byKey.find(memoKey); found != byKey.end()) candidates = found->second;
        for (const auto& entry : candidates) {
            if (entry->samplers == samplers && (latest == nullptr || entry->used > latest->used)) latest = entry;
        }
    }
    const bool known = !candidates.empty();
    for (std::size_t i = candidates.size(); i-- > 0;) {
        const auto& entry = candidates[i];
        if (entry->samplers != samplers) continue;
        bool usedContent = false;
        if (!sameColumnsOnePass(entry->tables, snapshot.tables.tables, comparesContent, usedContent) || !sameColumnsOnePass(entry->nested, snapshot.tables.nested, comparesContent, usedContent)) continue;
        if (usedContent) {
            entry->tables = snapshot.tables.tables;
            entry->nested = snapshot.tables.nested;
        }
        std::lock_guard lock(mutex);
        if (entry->held) {
            if (i + 1u < candidates.size()) {
                auto& keyed = byKey[memoKey];
                std::erase(keyed, entry);
                keyed.push_back(entry);
            }
            if (entry->at != order.begin()) order.splice(order.begin(), order, entry->at);
        }
        entry->used = ++clock;
        entry->found = finds;
        (usedContent ? counts.contentHits : counts.hits)++;
        return {entry->resolved, entry->prepared};
    }
    const bool samplersOnly = std::ranges::any_of(candidates, [&](const auto& entry) {
        return entry->samplers != samplers && SameColumns(entry->tables, snapshot.tables.tables, comparesContent) && SameColumns(entry->nested, snapshot.tables.nested, comparesContent);
    });
    ResolutionCounts noted;
    std::shared_ptr<const ShaderRecompiler::ResolvedImageTables> patched;
    const char* refusal = "";
    if (!samplersOnly && latest != nullptr) {
        bool moved = false;
        const auto change = latest->nested.size() != snapshot.tables.nested.size() ? Change::Tables : std::min(classifyColumns(latest->tables, snapshot.tables.tables, moved), classifyColumns(latest->nested, snapshot.tables.nested, moved));
        if (moved) (change == Change::Identities ? noted.movedOnly : change == Change::Words ? noted.movedWords : noted.movedMore)++;
        noteChange(noted, change);
        if (change == Change::Words) {
            const auto [differing, total] = differingWords(latest->tables, snapshot.tables.tables);
            noted.wordsDiffering += differing;
            noted.wordsCompared += total;
        }
        static const bool patchesMoves = std::getenv("APS5_RECODE_TABLE_MOVE_PATCH") != nullptr;
        static const bool patchesWords = std::getenv("APS5_RECODE_TABLE_PATCH_OFF") == nullptr;
        if (patchesWords && (change == Change::Words || change == Change::Identities || change == Change::Codes)) {
            patched = ShaderRecompiler::ResourceMaterializer::PatchImageTables(info, snapshot, memoKey, latest->tables, *latest->resolved, refusal);
            if (patched == nullptr) noted.patchRefused++;
        } else if (patchesMoves && moved && change == Change::Identities) {
            patched = movedResolution(*latest->resolved, snapshot);
        }
    }
    auto resolved = patched;
    if (patched != nullptr) {
        static const bool verifiesMoves = std::getenv("APS5_RECODE_TABLE_MOVE_VERIFY") != nullptr || std::getenv("APS5_RECODE_TABLE_PATCH_VERIFY") != nullptr;
        noted.movePatched++;
        if (verifiesMoves) {
            const auto full = resolve();
            if (full != nullptr && !sameResolution(*full, *patched)) {
                noted.moveMismatches++;
                resolved = full;
            }
        }
    } else {
        resolved = resolve();
    }
    if (resolved == nullptr) return {};
    auto entry = std::make_shared<Entry>();
    entry->memoKey = memoKey;
    entry->tables = snapshot.tables.tables;
    entry->nested = snapshot.tables.nested;
    entry->samplers = std::move(samplers);
    entry->resolved = resolved;
    if (prepare) entry->prepared = prepare(*resolved);
    entry->bytes = sizeof(Entry) + columnBytes(entry->tables) + columnBytes(entry->nested) + resolvedBytes(*resolved);
    std::lock_guard lock(mutex);
    reportPoison(*resolved, memoKey);
    addCounts(counts, noted);
    if (noted.patchRefused != 0u) counts.refusals[refusal]++;
    (samplersOnly ? counts.samplersChanged : known ? counts.changed : counts.fresh)++;
    entry->used = ++clock;
    entry->found = finds;
    if (entry->bytes <= budget) insert(entry);
    return {resolved, entry->prepared};
}

void TableResolutions::insert(const std::shared_ptr<Entry>& entry) {
    auto& keyed = byKey[entry->memoKey];
    std::size_t keyedBytes = 0u;
    for (const auto& held : keyed) keyedBytes += held->bytes;
    const auto keyBudget = budget / 4u;
    while (!keyed.empty() && (keyed.size() >= ResolutionKeyEntries || (keyed.size() >= 4u && keyBudget != 0u && keyedBytes + entry->bytes > keyBudget))) {
        const auto oldest = std::ranges::min_element(keyed, {}, [](const auto& held) { return held->used; });
        keyedBytes -= (*oldest)->bytes;
        bytes -= (*oldest)->bytes;
        (*oldest)->held = false;
        order.erase((*oldest)->at);
        keyed.erase(oldest);
        counts.evicted++;
    }
    bytes += entry->bytes;
    order.push_front(entry);
    entry->at = order.begin();
    entry->held = true;
    keyed.push_back(entry);
    while (bytes > budget && order.size() > 1u) evictOldest();
}

void TableResolutions::evictEntry(const std::shared_ptr<Entry>& target) {
    const auto entry = target;
    auto& keyed = byKey[entry->memoKey];
    std::erase(keyed, entry);
    if (keyed.empty()) byKey.erase(entry->memoKey);
    bytes -= entry->bytes;
    entry->held = false;
    order.erase(entry->at);
    counts.evicted++;
}

void TableResolutions::evictOldest() {
    evictEntry(order.back());
}

void TableResolutions::evictIdle() {
    idleCheck = finds + std::max<std::uint64_t>(idleFinds / ResolutionIdleChecks, 1u);
    auto it = order.end();
    while (it != order.begin() && order.size() > 1u) {
        --it;
        const auto entry = *it;
        if (finds - entry->found <= idleFinds) break;
        if (entry->resolved.use_count() > 1) {
            entry->found = finds;
            continue;
        }
        ++it;
        evictEntry(entry);
    }
}

ResolutionCounts TableResolutions::Counts() const {
    std::lock_guard lock(mutex);
    auto out = counts;
    out.held = order.size();
    out.bytes = bytes;
    return out;
}

}
