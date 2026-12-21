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

std::shared_ptr<const ShaderRecompiler::ResolvedImageTables> TableResolutions::Find(const ShaderRecompiler::ShaderInfo& info, const ShaderRecompiler::ResourceSnapshot& snapshot, std::uint64_t memoKey, const Resolve& resolve) {
    if (idleFinds != 0u && ++finds >= idleCheck) evictIdle();
    fillDirectSamplers(info, snapshot, samplersScratch);
    bool known = false;
    bool samplersOnly = false;
    const Entry* latest = nullptr;
    if (const auto found = byKey.find(memoKey); found != byKey.end()) {
        known = !found->second.empty();
        for (std::size_t i = found->second.size(); i-- > 0;) {
            const auto entry = found->second[i];
            if (entry->samplers != samplersScratch) continue;
            bool usedContent = false;
            const bool columns = sameColumnsOnePass(entry->tables, snapshot.tables.tables, comparesContent, usedContent) && sameColumnsOnePass(entry->nested, snapshot.tables.nested, comparesContent, usedContent);
            if (columns) {
                if (i + 1u < found->second.size()) {
                    found->second.erase(found->second.begin() + static_cast<std::ptrdiff_t>(i));
                    found->second.push_back(entry);
                }
                if (entry != order.begin()) order.splice(order.begin(), order, entry);
                entry->used = ++clock;
                entry->found = finds;
                if (usedContent) {
                    entry->tables = snapshot.tables.tables;
                    entry->nested = snapshot.tables.nested;
                    counts.contentHits++;
                } else {
                    counts.hits++;
                }
                return entry->resolved;
            }
        }
        for (const auto entry : found->second) {
            if (entry->samplers == samplersScratch) {
                if (latest == nullptr || entry->used > latest->used) latest = &*entry;
            } else if (!samplersOnly) {
                if (SameColumns(entry->tables, snapshot.tables.tables, false) && SameColumns(entry->nested, snapshot.tables.nested, false)) {
                    samplersOnly = true;
                } else if (comparesContent && SameColumns(entry->tables, snapshot.tables.tables, true) && SameColumns(entry->nested, snapshot.tables.nested, true)) {
                    samplersOnly = true;
                }
            }
        }
    }
    std::shared_ptr<const ShaderRecompiler::ResolvedImageTables> patched;
    if (known && !samplersOnly && latest != nullptr) {
        bool moved = false;
        const auto change = latest->nested.size() != snapshot.tables.nested.size() ? Change::Tables : std::min(classifyColumns(latest->tables, snapshot.tables.tables, moved), classifyColumns(latest->nested, snapshot.tables.nested, moved));
        if (moved) {
            if (change == Change::Identities) counts.movedOnly++;
            else if (change == Change::Words) counts.movedWords++;
            else counts.movedMore++;
        }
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
        if (change == Change::Words) {
            const auto [differing, total] = differingWords(latest->tables, snapshot.tables.tables);
            counts.wordsDiffering += differing;
            counts.wordsCompared += total;
        }
        static const bool patchesMoves = std::getenv("APS5_RECODE_TABLE_MOVE_PATCH") != nullptr;
        static const bool patchesWords = std::getenv("APS5_RECODE_TABLE_PATCH_OFF") == nullptr;
        if (patchesWords && (change == Change::Words || change == Change::Identities || change == Change::Codes)) {
            const char* refusal = "";
            patched = ShaderRecompiler::ResourceMaterializer::PatchImageTables(info, snapshot, memoKey, latest->tables, *latest->resolved, refusal);
            if (patched == nullptr) {
                counts.patchRefused++;
                counts.refusals[refusal]++;
            }
        } else if (patchesMoves && moved && change == Change::Identities) {
            patched = movedResolution(*latest->resolved, snapshot);
        }
    }
    std::shared_ptr<const ShaderRecompiler::ResolvedImageTables> resolved;
    if (patched != nullptr) {
        static const bool verifiesMoves = std::getenv("APS5_RECODE_TABLE_MOVE_VERIFY") != nullptr || std::getenv("APS5_RECODE_TABLE_PATCH_VERIFY") != nullptr;
        resolved = patched;
        counts.movePatched++;
        if (verifiesMoves) {
            const auto full = resolve();
            if (full != nullptr && !sameResolution(*full, *patched)) {
                counts.moveMismatches++;
                resolved = full;
            }
        }
    } else {
        resolved = resolve();
    }
    if (resolved == nullptr) return resolved;
    reportPoison(*resolved, memoKey);
    if (samplersOnly) counts.samplersChanged++;
    else if (known) counts.changed++;
    else counts.fresh++;
    Entry entry{memoKey, snapshot.tables.tables, snapshot.tables.nested, samplersScratch, resolved, 0u, ++clock, finds};
    entry.bytes = sizeof(Entry) + columnBytes(entry.tables) + columnBytes(entry.nested) + resolvedBytes(*resolved);
    if (entry.bytes <= budget) insert(std::move(entry));
    return resolved;
}

void TableResolutions::insert(Entry entry) {
    auto& keyed = byKey[entry.memoKey];
    std::size_t keyedBytes = 0u;
    for (const auto it : keyed) keyedBytes += it->bytes;
    const auto keyBudget = budget / 4u;
    while (!keyed.empty() && (keyed.size() >= ResolutionKeyEntries || (keyed.size() >= 4u && keyBudget != 0u && keyedBytes + entry.bytes > keyBudget))) {
        const auto oldest = std::min_element(keyed.begin(), keyed.end(), [](Order::iterator left, Order::iterator right) { return left->used < right->used; });
        keyedBytes -= (*oldest)->bytes;
        bytes -= (*oldest)->bytes;
        order.erase(*oldest);
        keyed.erase(oldest);
        counts.evicted++;
    }
    bytes += entry.bytes;
    order.push_front(std::move(entry));
    keyed.push_back(order.begin());
    while (bytes > budget && order.size() > 1u) evictOldest();
}

void TableResolutions::evictEntry(Order::iterator target) {
    auto& keyed = byKey[target->memoKey];
    std::erase(keyed, target);
    if (keyed.empty()) byKey.erase(target->memoKey);
    bytes -= target->bytes;
    order.erase(target);
    counts.evicted++;
}

void TableResolutions::evictOldest() {
    evictEntry(std::prev(order.end()));
}

void TableResolutions::evictIdle() {
    idleCheck = finds + std::max<std::uint64_t>(idleFinds / ResolutionIdleChecks, 1u);
    auto it = order.end();
    while (it != order.begin() && order.size() > 1u) {
        --it;
        if (finds - it->found <= idleFinds) break;
        if (it->resolved.use_count() > 1) {
            it->found = finds;
            continue;
        }
        const auto victim = it;
        ++it;
        evictEntry(victim);
    }
}

ResolutionCounts TableResolutions::Counts() const {
    auto out = counts;
    out.held = order.size();
    out.bytes = bytes;
    return out;
}

}
