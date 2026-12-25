#include "prx/libSceAgcDriver/Unified/include/TableMirror.hpp"
#include "ImageTableAbi.hpp"
#include "RuntimeAbi.hpp"
#include <algorithm>
#include <array>
#include <cstdlib>
#include <cstring>
#include <unordered_set>

namespace AgcDriver::Unified::Tables {

bool ElementRequests(const ShaderRecompiler::ResolvedImageTables& tables, std::vector<Heap::SlotRequest>& requests, std::string& reason) {
    requests.clear();
    if (tables.map.size() < ShaderRecompiler::ImageTableAbi::HeaderWords) {
        reason = "image table map without a header";
        return false;
    }
    if (tables.map[ShaderRecompiler::ImageTableAbi::HeaderElementCount] != tables.elements.size() || tables.map[ShaderRecompiler::ImageTableAbi::HeaderSamplerCount] != tables.samplers.size()) {
        reason = "image table header disagrees with its elements";
        return false;
    }
    requests.reserve(tables.elements.size() + tables.samplers.size());
    for (const auto& element : tables.elements) {
        const auto kind = static_cast<std::uint32_t>(element.kind);
        if (kind < Heap::FirstImageKind || kind > Heap::LastStorageKind) {
            reason = "image table element without an image kind";
            return false;
        }
        Heap::SlotRequest request{kind, 0u, element.words};
        if (kind > Heap::LastSampledKind) {
            request.flags = Heap::RequestFlag::Storage | Heap::RequestFlag::Written | (((element.words[3] >> 12u) & 0xfu) << Heap::RequestFlag::MipShift);
            if (element.atomic64) request.flags |= Heap::RequestFlag::Atomic64;
            else if (element.atomic) request.flags |= Heap::RequestFlag::Atomic;
            if (ShaderRecompiler::RuntimeAbi::UintStorageImageBinding(kind)) request.flags |= Heap::RequestFlag::UintView;
        }
        if (Heap::NullImageWords(element.words)) request.flags = Heap::RequestFlag::Inactive;
        requests.push_back(request);
    }
    for (const auto& sampler : tables.samplers) {
        Heap::SlotRequest request{static_cast<std::uint32_t>(ShaderRecompiler::DescriptorBindingKind::Samplers), Heap::RequestFlag::Sampler, {}};
        std::copy_n(sampler.words.begin(), 4u, request.words.begin());
        if (sampler.compare) request.flags |= Heap::RequestFlag::Compare;
        if (sampler.point) {
            request.words[2] = Heap::PointFilterWord(request.words[2]);
            request.flags |= Heap::RequestFlag::Point;
        }
        requests.push_back(request);
    }
    return true;
}

std::vector<std::uint32_t> MirrorMap(std::span<const std::uint32_t> map, std::span<const std::uint32_t> slots) {
    std::vector<std::uint32_t> out;
    out.reserve(map.size() + slots.size());
    out.assign(map.begin(), map.end());
    out[ShaderRecompiler::ImageTableAbi::HeaderElementBase] = static_cast<std::uint32_t>(map.size());
    out.insert(out.end(), slots.begin(), slots.end());
    return out;
}

std::vector<std::pair<std::uint64_t, std::uint64_t>> CoalescedSpans(std::span<const Heap::ImageUse> uses) {
    std::vector<std::pair<std::uint64_t, std::uint64_t>> spans;
    spans.reserve(uses.size());
    for (const auto& use : uses) {
        if (use.memory.bytes != 0u) spans.emplace_back(use.memory.address, use.memory.address + use.memory.bytes);
    }
    std::sort(spans.begin(), spans.end());
    std::size_t kept = 0;
    for (const auto& span : spans) {
        if (kept != 0u && span.first <= spans[kept - 1].second) spans[kept - 1].second = std::max(spans[kept - 1].second, span.second);
        else spans[kept++] = span;
    }
    spans.resize(kept);
    return spans;
}

std::vector<std::pair<std::uint64_t, std::uint64_t>> BoundedSpans(std::span<const std::pair<std::uint64_t, std::uint64_t>> spans, std::size_t limit) {
    std::vector<std::pair<std::uint64_t, std::uint64_t>> bounded(spans.begin(), spans.end());
    if (limit == 0u || bounded.size() <= limit) return bounded;
    std::vector<std::size_t> gaps(bounded.size() - 1u);
    for (std::size_t index = 0; index < gaps.size(); ++index) gaps[index] = index;
    std::sort(gaps.begin(), gaps.end(), [&](std::size_t left, std::size_t right) {
        const auto leftGap = bounded[left + 1u].first - bounded[left].second;
        const auto rightGap = bounded[right + 1u].first - bounded[right].second;
        return leftGap != rightGap ? leftGap < rightGap : left < right;
    });
    std::vector<bool> merged(gaps.size(), false);
    for (std::size_t index = 0; index < bounded.size() - limit; ++index) merged[gaps[index]] = true;
    std::size_t kept = 0;
    for (std::size_t index = 1; index < bounded.size(); ++index) {
        if (merged[index - 1u]) bounded[kept].second = std::max(bounded[kept].second, bounded[index].second);
        else bounded[++kept] = bounded[index];
    }
    bounded.resize(kept + 1u);
    return bounded;
}

std::vector<std::pair<std::uint64_t, std::uint64_t>> Outside(std::pair<std::uint64_t, std::uint64_t> span, std::vector<std::pair<std::uint64_t, std::uint64_t>> holes) {
    std::sort(holes.begin(), holes.end());
    std::vector<std::pair<std::uint64_t, std::uint64_t>> pieces;
    auto cursor = span.first;
    for (const auto& [begin, end] : holes) {
        if (end <= cursor || begin >= span.second) continue;
        if (begin > cursor) pieces.emplace_back(cursor, begin);
        cursor = std::max(cursor, end);
        if (cursor >= span.second) break;
    }
    if (cursor < span.second) pieces.emplace_back(cursor, span.second);
    return pieces;
}

namespace {

std::uint32_t addressHashSlot(std::uint64_t address, std::uint32_t mask) noexcept {
    std::uint64_t x = address ^ (address >> 30u);
    x *= 0xbf58476d1ce4e5b9ull;
    x ^= x >> 27u;
    x *= 0x94d049bb133111ebull;
    x ^= x >> 31u;
    return static_cast<std::uint32_t>(x) & mask;
}

}

void ElementIndex::Update(std::span<const Heap::Span> elementMemory, std::span<const std::size_t> positions) {
    static const bool rebuilds = std::getenv("APS5_RECODE_TABLE_INDEX_REBUILD") != nullptr;
    if (rebuilds || elementMemory.size() != memory.size()) {
        Build(elementMemory);
        return;
    }
    for (const auto position : positions) {
        if (position >= memory.size()) continue;
        const auto& next = elementMemory[position];
        const auto prev = memory[position];
        if (next.address == prev.address && next.bytes == prev.bytes) continue;
        memory[position] = next;
        const auto elem = static_cast<std::uint32_t>(position);
        const bool wasMoved = isMoved[position] != 0u;
        if (!wasMoved) {
            isMoved[position] = 1u;
            moved.push_back(elem);
        } else if (prev.bytes != 0u && prev.address != 0u) {
            const auto oldPair = std::pair<std::uint64_t, std::uint32_t>{prev.address, elem};
            const auto it = std::lower_bound(movedAddresses.begin(), movedAddresses.end(), oldPair);
            if (it != movedAddresses.end() && *it == oldPair) movedAddresses.erase(it);
        }
        if (next.bytes != 0u && next.address != 0u) {
            const auto newPair = std::pair<std::uint64_t, std::uint32_t>{next.address, elem};
            const auto it = std::lower_bound(movedAddresses.begin(), movedAddresses.end(), newPair);
            if (it == movedAddresses.end() || *it != newPair) movedAddresses.insert(it, newPair);
        }
    }
    if (moved.size() * 8u > memory.size() + 8u) Build(elementMemory);
}

void ElementIndex::Build(std::span<const Heap::Span> elementMemory) {
    memory.assign(elementMemory.begin(), elementMemory.end());
    moved.clear();
    movedAddresses.clear();
    isMoved.assign(memory.size(), 0u);
    std::size_t nonZeroCount = 0;
    for (const auto& span : memory) {
        if (span.bytes != 0u && span.address != 0u) ++nonZeroCount;
    }
    addrBuckets.clear();
    addrNext.assign(memory.size(), NoSpan);
    addrMask = 0u;
    if (nonZeroCount != 0u) {
        std::size_t cap = 16u;
        while (cap < nonZeroCount * 2u) cap <<= 1u;
        addrBuckets.assign(cap, AddressBucket{});
        addrMask = static_cast<std::uint32_t>(cap - 1u);
        for (std::size_t idx = memory.size(); idx != 0u; --idx) {
            const auto element = idx - 1u;
            const auto& span = memory[element];
            if (span.bytes == 0u || span.address == 0u) continue;
            auto slot = addressHashSlot(span.address, addrMask);
            while (addrBuckets[slot].address != 0u && addrBuckets[slot].address != span.address) {
                slot = (slot + 1u) & addrMask;
            }
            if (addrBuckets[slot].address == 0u) {
                addrBuckets[slot].address = span.address;
                addrBuckets[slot].head = static_cast<std::uint32_t>(element);
            } else {
                addrNext[element] = addrBuckets[slot].head;
                addrBuckets[slot].head = static_cast<std::uint32_t>(element);
            }
        }
    }
    spans.clear();
    spans.reserve(memory.size());
    for (const auto& span : memory) {
        if (span.bytes != 0u && span.address + span.bytes >= span.address) {
            spans.emplace_back(span.address, span.address + span.bytes);
        }
    }
    std::sort(spans.begin(), spans.end());
    if (!spans.empty()) {
        std::size_t kept = 0;
        for (std::size_t index = 1; index < spans.size(); ++index) {
            if (spans[index].first <= spans[kept].second) spans[kept].second = std::max(spans[kept].second, spans[index].second);
            else spans[++kept] = spans[index];
        }
        spans.resize(kept + 1u);
    }
    struct ElementIndexBuildScratch {
        std::vector<std::uint32_t> spanOf;
        std::vector<std::uint32_t> cursor;
        std::vector<std::pair<std::uint32_t, std::uint32_t>> regionSpan;
        std::vector<std::uint32_t> touched;
    };
    static FastTls<ElementIndexBuildScratch> buildScratchTls;
    auto& buildScratch = buildScratchTls.Get();
    auto& spanOf = buildScratch.spanOf;
    spanOf.assign(memory.size(), NoSpan);
    spanStarts.assign(spans.size() + 1u, 0u);
    for (std::size_t element = 0; element < memory.size(); ++element) {
        if (memory[element].bytes == 0u) continue;
        const auto next = std::upper_bound(spans.begin(), spans.end(), memory[element].address, [](std::uint64_t address, const auto& span) { return address < span.first; });
        if (next == spans.begin()) continue;
        spanOf[element] = static_cast<std::uint32_t>(std::prev(next) - spans.begin());
        spanStarts[spanOf[element] + 1u]++;
    }
    for (std::size_t span = 0; span < spans.size(); ++span) spanStarts[span + 1u] += spanStarts[span];
    spanElements.assign(spanStarts.back(), 0u);
    auto& cursor = buildScratch.cursor;
    cursor.assign(spanStarts.begin(), spanStarts.end());
    for (std::size_t element = 0; element < memory.size(); ++element) {
        if (spanOf[element] != NoSpan) spanElements[cursor[spanOf[element]]++] = static_cast<std::uint32_t>(element);
    }
    auto& regionSpan = buildScratch.regionSpan;
    regionSpan.clear();
    regionSpan.reserve(spans.size() * 2u);
    auto& touched = buildScratch.touched;
    for (std::size_t span = 0; span < spans.size(); ++span) {
        touched.clear();
        Events::ChangeLog::AppendRegions(spans[span].first, spans[span].second - spans[span].first, touched);
        for (const auto region : touched) regionSpan.emplace_back(region, static_cast<std::uint32_t>(span));
    }
    std::sort(regionSpan.begin(), regionSpan.end());
    regionSpan.erase(std::unique(regionSpan.begin(), regionSpan.end()), regionSpan.end());
    regions.clear();
    regionStarts.clear();
    regionSpans.clear();
    for (const auto& [region, span] : regionSpan) {
        if (regions.empty() || regions.back() != region) {
            regions.push_back(region);
            regionStarts.push_back(static_cast<std::uint32_t>(regionSpans.size()));
        }
        regionSpans.push_back(span);
    }
    regionStarts.push_back(static_cast<std::uint32_t>(regionSpans.size()));
}

void ElementIndex::Changed(const Events::ChangeLog& shared, std::uint64_t sharedStamp, const Events::ChangeLog& images, std::uint64_t imagesStamp, std::vector<std::uint32_t>& elements) const {
    std::vector<std::uint32_t> candidates;
    Changed(shared, sharedStamp, images, imagesStamp, elements, candidates);
}

void ElementIndex::Changed(const Events::ChangeLog& shared, std::uint64_t sharedStamp, const Events::ChangeLog& images, std::uint64_t imagesStamp, std::vector<std::uint32_t>& elements, std::vector<std::uint32_t>& candidates) const {
    const bool sharedMoved = sharedStamp != shared.Serial();
    const bool imagesMoved = imagesStamp != images.Serial();
    if (!sharedMoved && !imagesMoved) return;
    std::array<std::pair<std::uint64_t, std::uint64_t>, 256> recentRanges;
    std::size_t recentCount = 0;
    bool recentOk = true;
    if (sharedMoved) recentOk = shared.RecentRangesSince(sharedStamp, recentRanges, recentCount, 128u);
    if (recentOk && imagesMoved) recentOk = images.RecentRangesSince(imagesStamp, recentRanges, recentCount, 128u);
    if (recentOk) {
        if (recentCount == 0u) return;
        const auto startSize = elements.size();
        for (std::size_t idx = 0; idx < recentCount; ++idx) {
            const auto [begin, end] = recentRanges[idx];
            for (const auto element : moved) {
                const auto& piece = memory[element];
                if (piece.bytes != 0u && piece.address < end && begin < piece.address + piece.bytes) elements.push_back(element);
            }
            if (spans.empty()) continue;
            auto it = std::lower_bound(spans.begin(), spans.end(), begin, [](const auto& span, std::uint64_t addr) { return span.second <= addr; });
            for (; it != spans.end() && it->first < end; ++it) {
                const auto spanIdx = static_cast<std::size_t>(it - spans.begin());
                for (auto at = spanStarts[spanIdx]; at < spanStarts[spanIdx + 1u]; ++at) {
                    const auto element = spanElements[at];
                    if (isMoved[element] != 0u) continue;
                    const auto& piece = memory[element];
                    if (piece.bytes != 0u && piece.address < end && begin < piece.address + piece.bytes) elements.push_back(element);
                }
            }
        }
        if (recentCount > 1u && elements.size() - startSize > 1u) {
            std::sort(elements.begin() + static_cast<std::ptrdiff_t>(startSize), elements.end());
            elements.erase(std::unique(elements.begin() + static_cast<std::ptrdiff_t>(startSize), elements.end()), elements.end());
        }
        return;
    }
    const auto changedPiece = [&](const Heap::Span& piece) {
        return (sharedMoved && shared.ChangedSince(piece.address, piece.bytes, sharedStamp)) || (imagesMoved && images.ChangedSince(piece.address, piece.bytes, imagesStamp));
    };
    for (const auto element : moved) {
        const auto& piece = memory[element];
        if (piece.bytes != 0u && changedPiece(piece)) elements.push_back(element);
    }
    candidates.clear();
    std::size_t matchedRegions = 0;
    for (std::size_t position = 0; position < regions.size(); ++position) {
        if ((!sharedMoved || !shared.RegionChangedSince(regions[position], sharedStamp)) && (!imagesMoved || !images.RegionChangedSince(regions[position], imagesStamp))) continue;
        matchedRegions++;
        candidates.insert(candidates.end(), regionSpans.begin() + regionStarts[position], regionSpans.begin() + regionStarts[position + 1u]);
    }
    if (candidates.empty()) return;
    if (matchedRegions > 1u) {
        std::sort(candidates.begin(), candidates.end());
        candidates.erase(std::unique(candidates.begin(), candidates.end()), candidates.end());
    }
    for (const auto span : candidates) {
        const auto& [begin, end] = spans[span];
        if ((!sharedMoved || !shared.ChangedSince(begin, end - begin, sharedStamp)) && (!imagesMoved || !images.ChangedSince(begin, end - begin, imagesStamp))) continue;
        for (auto at = spanStarts[span]; at < spanStarts[span + 1u]; ++at) {
            const auto element = spanElements[at];
            if (isMoved[element] != 0u) continue;
            const auto& piece = memory[element];
            if (changedPiece(piece)) elements.push_back(element);
        }
    }
}

void ElementIndex::AtAddress(std::uint64_t address, std::vector<std::uint32_t>& elements) const {
    if (address == 0u) return;
    if (!movedAddresses.empty()) {
        auto it = std::lower_bound(movedAddresses.begin(), movedAddresses.end(), address, [](const auto& entry, std::uint64_t addr) { return entry.first < addr; });
        for (; it != movedAddresses.end() && it->first == address; ++it) {
            const auto element = it->second;
            if (memory[element].bytes != 0u && memory[element].address == address) elements.push_back(element);
        }
    }
    if (addrBuckets.empty()) return;
    auto slot = addressHashSlot(address, addrMask);
    while (addrBuckets[slot].address != 0u) {
        if (addrBuckets[slot].address == address) {
            for (auto element = addrBuckets[slot].head; element != NoSpan; element = addrNext[element]) {
                if (isMoved[element] != 0u) continue;
                if (memory[element].bytes != 0u && memory[element].address == address) elements.push_back(element);
            }
            return;
        }
        slot = (slot + 1u) & addrMask;
    }
}

namespace {

std::uint64_t mapKey(std::span<const std::uint32_t> map) {
    constexpr std::uint64_t Prime = 0x9e3779b97f4a7c15ull;
    std::array<std::uint64_t, 4> lanes{map.size(), 1u, 2u, 3u};
    std::size_t at = 0;
    for (; at + 8u <= map.size(); at += 8u) {
        std::array<std::uint64_t, 4> pairs;
        std::memcpy(pairs.data(), map.data() + at, sizeof(pairs));
        for (std::size_t lane = 0; lane < 4u; ++lane) {
            const auto mixed = (lanes[lane] ^ pairs[lane]) * Prime;
            lanes[lane] = mixed ^ (mixed >> 32u);
        }
    }
    auto hash = lanes[0];
    for (std::size_t lane = 1; lane < 4u; ++lane) hash = (hash ^ lanes[lane]) * Prime;
    for (; at < map.size(); ++at) hash = (hash ^ map[at]) * Prime;
    return hash ^ (hash >> 32u);
}

bool mirrorsMap(const std::shared_ptr<const Mirror>& mirror, std::span<const std::uint32_t> map) {
    constexpr std::size_t Base = ShaderRecompiler::ImageTableAbi::HeaderElementBase;
    if (mirror == nullptr || map.size() <= Base || mirror->slotBase != map.size() || mirror->map.size() < map.size()) return false;
    const std::span held(mirror->map.data(), map.size());
    return std::memcmp(held.data(), map.data(), Base * sizeof(std::uint32_t)) == 0 && std::memcmp(held.data() + Base + 1u, map.data() + Base + 1u, (map.size() - Base - 1u) * sizeof(std::uint32_t)) == 0;
}

std::uint64_t shapeKey(std::span<const std::uint32_t> map) {
    namespace Abi = ShaderRecompiler::ImageTableAbi;
    std::uint64_t hash = 0xcbf29ce484222325ull;
    const auto mix = [&](std::uint64_t value) {
        hash = (hash ^ value) * 0x100000001b3ull;
    };
    if (map.size() < Abi::HeaderWords) {
        mix(map.size());
        return hash;
    }
    const auto tableCount = map[Abi::HeaderTableCount];
    mix(tableCount);
    mix(map[Abi::HeaderSamplerCount]);
    for (std::uint32_t t = 0; t < tableCount; ++t) {
        const auto header = Abi::HeaderWords + t * Abi::TableWords;
        if (header + Abi::TableWords > map.size()) break;
        mix(map[header + Abi::TableMapStart]);
        mix(map[header + Abi::TableKeyCount]);
        mix(map[header + Abi::TableSizeLow]);
        mix(map[header + Abi::TableSizeHigh]);
        mix(map[header + Abi::TableOutsideCode]);
        mix(map[header + Abi::TableFault]);
    }
    return hash;
}

bool refillsInPlace() {
    static const bool inPlace = std::getenv("APS5_RECODE_FULL_MIRROR_REFILL") == nullptr;
    return inPlace;
}

bool refillsWholeSpans() {
    static const bool whole = std::getenv("APS5_RECODE_REFILL_WHOLE_SPANS") != nullptr;
    return whole;
}

bool preparesUploads() {
    static const bool prepares = std::getenv("APS5_RECODE_TABLE_UPLOAD_AT_RECORD") == nullptr;
    return prepares;
}

bool boundsUses() {
    static const bool bounds = std::getenv("APS5_RECODE_EXACT_TABLE_USES") == nullptr;
    return bounds;
}

bool sameRequest(const Heap::SlotRequest& left, const Heap::SlotRequest& right) {
    return left.kind == right.kind && left.flags == right.flags && left.words == right.words;
}

std::uint64_t requestHash(const Heap::SlotRequest& request) noexcept {
    std::uint64_t hash = 0xcbf29ce484222325ull ^ request.kind ^ (static_cast<std::uint64_t>(request.flags) << 32u);
    for (std::size_t i = 0; i < 8u; i += 2u) {
        const std::uint64_t pair = static_cast<std::uint64_t>(request.words[i]) | (static_cast<std::uint64_t>(request.words[i + 1u]) << 32u);
        hash = (hash ^ pair) * 0x9e3779b97f4a7c15ull;
    }
    return hash ^ (hash >> 29u);
}

bool overlapsAny(const Heap::Span& memory, std::span<const std::pair<std::uint64_t, std::uint64_t>> spans) {
    if (memory.bytes == 0u || spans.empty()) return false;
    const auto end = memory.address + memory.bytes;
    auto next = std::upper_bound(spans.begin(), spans.end(), memory.address, [](std::uint64_t address, const auto& span) { return address < span.first; });
    if (next != spans.begin() && std::prev(next)->second > memory.address) return true;
    return next != spans.end() && next->first < end;
}

}

void WriteMap(const Mirror& mirror, std::span<std::byte> out, bool headWritten, std::vector<std::uint32_t>& scratch) {
    const auto& held = mirror.source != nullptr ? *mirror.source : mirror;
    const std::span<const std::uint32_t> words(held.map);
    const auto split = std::min<std::size_t>(held.slotBase, words.size());
    if (!headWritten && split != 0u) std::memcpy(out.data(), words.data(), split * sizeof(std::uint32_t));
    auto slots = mirror.tail.size() == words.size() - split ? std::span<const std::uint32_t>(mirror.tail) : words.subspan(split);
    if (std::ranges::any_of(mirror.overrides, [&](const auto& change) { return change.first >= split; })) {
        scratch.assign(slots.begin(), slots.end());
        for (const auto& [position, slot] : mirror.overrides) {
            if (position >= split && position < words.size()) scratch[position - split] = slot;
        }
        slots = scratch;
    }
    for (const auto& [position, slot] : mirror.overrides) {
        if (position < split) std::memcpy(out.data() + position * sizeof(std::uint32_t), &slot, sizeof(slot));
    }
    if (!slots.empty()) std::memcpy(out.data() + split * sizeof(std::uint32_t), slots.data(), slots.size_bytes());
}

void MapDelta(std::span<const std::uint32_t> words, std::span<const std::pair<std::uint32_t, std::uint32_t>> overrides, std::size_t slotBase, std::span<const std::uint32_t> held, MapTail& scratch, const MapChange& changed) {
    constexpr std::size_t Chunk = 64;
    const auto compare = [&](const std::uint32_t* wanted, std::size_t from, std::size_t to) {
        std::size_t at = from;
        while (at < to) {
            if (to - at >= Chunk && std::memcmp(wanted + at, held.data() + at, Chunk * sizeof(std::uint32_t)) == 0) {
                at += Chunk;
                continue;
            }
            const auto end = std::min(at + Chunk, to);
            while (at < end) {
                while (at < end && wanted[at] == held[at]) ++at;
                const auto start = at;
                while (at < end && wanted[at] != held[at]) ++at;
                if (at != start) changed(start, {wanted + start, at - start});
            }
        }
    };
    const auto base = std::min(slotBase, words.size());
    scratch.words.assign(words.begin() + static_cast<std::ptrdiff_t>(base), words.end());
    scratch.early.clear();
    for (const auto& [position, slot] : overrides) {
        if (position >= words.size()) continue;
        if (position >= base) scratch.words[position - base] = slot;
        else scratch.early.emplace_back(position, slot);
    }
    std::ranges::stable_sort(scratch.early, {}, [](const auto& entry) { return entry.first; });
    std::size_t from = 0;
    for (std::size_t index = 0; index < scratch.early.size(); ++index) {
        const auto& [position, slot] = scratch.early[index];
        if (index + 1u < scratch.early.size() && scratch.early[index + 1u].first == position) continue;
        compare(words.data(), from, position);
        if (held[position] != slot) changed(position, {&slot, 1u});
        from = position + 1u;
    }
    compare(words.data(), from, base);
    for (std::size_t at = base; at < words.size(); ++at) {
        const auto& wanted = scratch.words[at - base];
        if (wanted != held[at]) changed(at, {&wanted, 1u});
    }
}

std::shared_ptr<PreparedTables> PrepareTables(const ShaderRecompiler::ResolvedImageTables& tables) {
    auto prepared = std::make_shared<PreparedTables>();
    std::string reason;
    if (!ElementRequests(tables, prepared->requests, reason)) return nullptr;
    prepared->key = mapKey(tables.map);
    prepared->shape = shapeKey(tables.map);
    prepared->map.reserve(tables.map.size() + prepared->requests.size());
    prepared->map.assign(tables.map.begin(), tables.map.end());
    if (preparesUploads() && tables.map.size() >= PreparedUploadWords) {
        prepared->upload = Uploads::Get().Prepare(tables.map, prepared->requests.size(), ShaderRecompiler::ImageTableAbi::HeaderElementBase, static_cast<std::uint32_t>(tables.map.size()));
    }
    return prepared;
}

bool TableMirror::regionsQuiet(const Cached& cached) const {
    return !shared.RegionsChangedSince(cached.regions, cached.sharedStamp) && !images.RegionsChangedSince(cached.regions, cached.imagesStamp);
}

bool TableMirror::unchanged(const Cached& cached) const {
    if (regionsQuiet(cached)) return true;
    return std::none_of(cached.spans.begin(), cached.spans.end(), [&](const auto& span) {
        const auto bytes = span.second - span.first;
        return shared.ChangedSince(span.first, bytes, cached.sharedStamp) || images.ChangedSince(span.first, bytes, cached.imagesStamp);
    });
}

std::vector<std::pair<std::uint64_t, std::uint64_t>> TableMirror::changedSpans(const Cached& cached) const {
    std::vector<std::pair<std::uint64_t, std::uint64_t>> changed;
    if (regionsQuiet(cached)) return changed;
    for (const auto& span : cached.spans) {
        const auto bytes = span.second - span.first;
        if (shared.ChangedSince(span.first, bytes, cached.sharedStamp) || images.ChangedSince(span.first, bytes, cached.imagesStamp)) changed.push_back(span);
    }
    return changed;
}

bool TableMirror::fill(const Cached* base, Cached& out, std::string& reason) {
    const auto changed = base != nullptr ? changedSpans(*base) : std::vector<std::pair<std::uint64_t, std::uint64_t>>{};
    const auto count = out.requests.size();
    out.slots.assign(count, 0u);
    out.memory.assign(count, {});
    out.owners.assign(count, nullptr);
    out.placeholders.assign(count, false);
    out.deferred.assign(count, false);
    out.complete = true;
    for (std::size_t index = 0; index < count; ++index) {
        const auto& request = out.requests[index];
        const bool keptDeferred = deferredStable && base != nullptr && index < base->deferred.size() && base->deferred[index] && (request.flags & Heap::RequestFlag::Written) == 0u;
        if (base != nullptr && index < base->requests.size() && !base->placeholders[index] && sameRequest(request, base->requests[index]) && (keptDeferred || !overlapsAny(base->memory[index], changed))) {
            out.slots[index] = base->slots[index];
            out.memory[index] = base->memory[index];
            out.owners[index] = base->owners[index];
            out.deferred[index] = base->deferred[index];
            counts.kept++;
            continue;
        }
        const auto placeholders = refill.Counts().placeholders;
        bool deferred = false;
        const auto slot = refill.FillOne(request, reason, out.memory[index], out.owners[index], &deferred);
        if (slot == Heap::NoSlot) return false;
        out.slots[index] = slot;
        out.deferred[index] = deferred;
        if (refill.Counts().placeholders != placeholders) {
            out.placeholders[index] = true;
            out.complete = false;
        }
        counts.elements++;
    }
    index(out);
    return true;
}

void TableMirror::index(Cached& out) {
    const auto count = out.requests.size();
    out.uses.clear();
    for (std::size_t element = 0; element < count; ++element) {
        if (out.memory[element].bytes != 0u) out.uses.push_back({out.memory[element], false});
    }
    const auto allSpans = CoalescedSpans(out.uses);
    out.uses.clear();
    for (const auto& [begin, end] : boundsUses() ? BoundedSpans(allSpans, TableUseSpans) : allSpans) out.uses.push_back({{begin, end - begin}, false});
    std::vector<Heap::ImageUse> written;
    for (std::size_t element = 0; element < count; ++element) {
        if (out.memory[element].bytes != 0u && (out.requests[element].flags & Heap::RequestFlag::Written) != 0u) written.push_back({out.memory[element], true});
    }
    for (const auto& [begin, end] : CoalescedSpans(written)) out.uses.push_back({{begin, end - begin}, true});
    const auto stableDeferred = [&](std::size_t element) {
        return deferredStable && out.deferred[element] && (out.requests[element].flags & Heap::RequestFlag::Written) == 0u;
    };
    if (deferredStable) {
        std::vector<Heap::ImageUse> watched;
        watched.reserve(count);
        for (std::size_t element = 0; element < count; ++element) {
            if (out.memory[element].bytes != 0u && !stableDeferred(element)) watched.push_back({out.memory[element], false});
        }
        out.spans = CoalescedSpans(watched);
    } else {
        out.spans = allSpans;
    }
    out.regions.clear();
    for (const auto& [begin, end] : out.spans) Events::ChangeLog::AppendRegions(begin, end - begin, out.regions);
    std::sort(out.regions.begin(), out.regions.end());
    out.regions.erase(std::unique(out.regions.begin(), out.regions.end()), out.regions.end());
    std::vector<std::uint32_t> spanOf(count, NoSpan);
    out.spanStarts.assign(out.spans.size() + 1u, 0u);
    out.pending.clear();
    for (std::size_t element = 0; element < count; ++element) {
        if (out.placeholders[element]) out.pending.push_back(static_cast<std::uint32_t>(element));
        const auto& memory = out.memory[element];
        if (memory.bytes == 0u || stableDeferred(element)) continue;
        const auto next = std::upper_bound(out.spans.begin(), out.spans.end(), memory.address, [](std::uint64_t address, const auto& span) { return address < span.first; });
        if (next == out.spans.begin()) continue;
        const auto span = static_cast<std::uint32_t>(std::prev(next) - out.spans.begin());
        spanOf[element] = span;
        out.spanStarts[span + 1u]++;
    }
    for (std::size_t span = 0; span < out.spans.size(); ++span) out.spanStarts[span + 1u] += out.spanStarts[span];
    out.spanElements.assign(out.spanStarts.back(), 0u);
    auto cursor = out.spanStarts;
    for (std::size_t element = 0; element < count; ++element) {
        if (spanOf[element] != NoSpan) out.spanElements[cursor[spanOf[element]]++] = static_cast<std::uint32_t>(element);
    }
    std::vector<std::pair<std::uint32_t, std::uint32_t>> regionSpan;
    std::vector<std::uint32_t> touched;
    for (std::size_t span = 0; span < out.spans.size(); ++span) {
        touched.clear();
        Events::ChangeLog::AppendRegions(out.spans[span].first, out.spans[span].second - out.spans[span].first, touched);
        for (const auto region : touched) {
            const auto position = std::lower_bound(out.regions.begin(), out.regions.end(), region) - out.regions.begin();
            regionSpan.emplace_back(static_cast<std::uint32_t>(position), static_cast<std::uint32_t>(span));
        }
    }
    std::sort(regionSpan.begin(), regionSpan.end());
    regionSpan.erase(std::unique(regionSpan.begin(), regionSpan.end()), regionSpan.end());
    out.regionStarts.assign(out.regions.size() + 1u, 0u);
    for (const auto& [position, span] : regionSpan) out.regionStarts[position + 1u]++;
    for (std::size_t position = 0; position < out.regions.size(); ++position) out.regionStarts[position + 1u] += out.regionStarts[position];
    out.regionSpans.resize(regionSpan.size());
    for (std::size_t index = 0; index < regionSpan.size(); ++index) out.regionSpans[index] = regionSpan[index].second;
}

TableMirror::SpanScan TableMirror::scanSpans(const Cached& entry) const {
    SpanScan scan{shared.Serial(), images.Serial(), {}};
    for (std::size_t position = 0; position < entry.regions.size(); ++position) {
        const auto region = entry.regions[position];
        if (!shared.RegionChangedSince(region, entry.sharedStamp) && !images.RegionChangedSince(region, entry.imagesStamp)) continue;
        for (auto index = entry.regionStarts[position]; index < entry.regionStarts[position + 1u]; ++index) scan.spans.push_back(entry.regionSpans[index]);
    }
    if (scan.spans.empty()) return scan;
    std::sort(scan.spans.begin(), scan.spans.end());
    scan.spans.erase(std::unique(scan.spans.begin(), scan.spans.end()), scan.spans.end());
    std::erase_if(scan.spans, [&](std::uint32_t span) {
        const auto& [begin, end] = entry.spans[span];
        return !shared.ChangedSince(begin, end - begin, entry.sharedStamp) && !images.ChangedSince(begin, end - begin, entry.imagesStamp);
    });
    return scan;
}

bool TableMirror::refillInPlace(Cached& entry, const SpanScan& scan, std::string& reason, bool& slotsChanged, std::span<const std::uint32_t> differing) {
    std::vector<std::uint32_t> targets = entry.pending;
    targets.insert(targets.end(), differing.begin(), differing.end());
    for (const auto span : scan.spans) {
        for (auto position = entry.spanStarts[span]; position < entry.spanStarts[span + 1u]; ++position) {
            const auto element = entry.spanElements[position];
            const auto& memory = entry.memory[element];
            if (!refillsWholeSpans() && !shared.ChangedSince(memory.address, memory.bytes, entry.sharedStamp) && !images.ChangedSince(memory.address, memory.bytes, entry.imagesStamp)) continue;
            targets.push_back(element);
        }
    }
    std::sort(targets.begin(), targets.end());
    targets.erase(std::unique(targets.begin(), targets.end()), targets.end());
    bool memoryMoved = false;
    slotsChanged = false;
    entry.complete = true;
    for (const auto element : targets) {
        Heap::Span memory{};
        std::shared_ptr<const void> owner;
        const auto placeholders = refill.Counts().placeholders;
        bool deferred = false;
        const auto slot = refill.FillOne(entry.requests[element], reason, memory, owner, &deferred);
        if (slot == Heap::NoSlot) return false;
        const bool deferredChanged = deferred != entry.deferred[element];
        if (slot != entry.slots[element] || deferredChanged || (deferred && std::binary_search(differing.begin(), differing.end(), element))) slotsChanged = true;
        entry.deferred[element] = deferred;
        if (memory.address != entry.memory[element].address || memory.bytes != entry.memory[element].bytes || (deferredStable && deferredChanged)) memoryMoved = true;
        entry.slots[element] = slot;
        entry.memory[element] = memory;
        entry.owners[element] = std::move(owner);
        entry.placeholders[element] = refill.Counts().placeholders != placeholders;
        counts.elements++;
    }
    counts.kept += entry.requests.size() - targets.size();
    entry.sharedStamp = scan.sharedStamp;
    entry.imagesStamp = scan.imagesStamp;
    if (memoryMoved) {
        index(entry);
    } else {
        entry.pending.clear();
        for (std::size_t element = 0; element < entry.placeholders.size(); ++element) {
            if (entry.placeholders[element]) entry.pending.push_back(static_cast<std::uint32_t>(element));
        }
    }
    entry.complete = entry.pending.empty();
    return true;
}

std::shared_ptr<const Mirror> TableMirror::Build(const std::shared_ptr<const ShaderRecompiler::ResolvedImageTables>& tables, std::string& reason, std::vector<Heap::ImageUse>* uses, PreparedTables* prepared) {
    if (tables == nullptr) {
        reason = "image tables not resolved";
        return nullptr;
    }
    auto found = cache.find(tables.get());
    const bool same = found != cache.end() && found->second.tables.lock() == tables;
    if (same && refillsInPlace()) {
        auto& entry = found->second;
        const auto scan = scanSpans(entry);
        if (scan.spans.empty() && entry.complete) {
            entry.sharedStamp = scan.sharedStamp;
            entry.imagesStamp = scan.imagesStamp;
            counts.unchanged++;
            if (uses != nullptr) uses->insert(uses->end(), entry.uses.begin(), entry.uses.end());
            return entry.mirror;
        }
        bool slotsChanged = false;
        if (!refillInPlace(entry, scan, reason, slotsChanged)) return nullptr;
        return publish(entry, *tables, slotsChanged, uses);
    }
    if (same && found->second.complete && unchanged(found->second)) {
        counts.unchanged++;
        if (uses != nullptr) uses->insert(uses->end(), found->second.uses.begin(), found->second.uses.end());
        return found->second.mirror;
    }
    if (prepared != nullptr && prepared->taken.exchange(true, std::memory_order_acq_rel)) prepared = nullptr;
    const struct Release {
        PreparedTables* prepared;
        ~Release() {
            if (prepared != nullptr) prepared->upload.reset();
        }
    } release{prepared};
    const auto key = prepared != nullptr ? prepared->key : mapKey(tables->map);
    const auto shape = prepared != nullptr ? prepared->shape : shapeKey(tables->map);
    if (!same && refillsInPlace()) {
        std::shared_ptr<const Mirror> inherited;
        if (inherit(tables, key, shape, reason, inherited, uses, prepared)) return inherited;
    }
    const Cached* base = same ? &found->second : nullptr;
    if (base == nullptr) {
        if (const auto previous = predecessors.find(key); previous != predecessors.end()) {
            if (const auto entry = cache.find(previous->second); entry != cache.end() && mirrorsMap(entry->second.mirror, tables->map)) {
                base = &entry->second;
                counts.inherited++;
            }
        }
    }
    Cached next;
    next.tables = tables;
    next.sharedStamp = shared.Serial();
    next.imagesStamp = images.Serial();
    if (prepared != nullptr && !prepared->requests.empty()) next.requests = std::move(prepared->requests);
    else if (!ElementRequests(*tables, next.requests, reason)) return nullptr;
    if (!fill(base, next, reason)) return nullptr;
    if (uses != nullptr) uses->insert(uses->end(), next.uses.begin(), next.uses.end());
    if (base != nullptr && base->slots == next.slots && mirrorsMap(base->mirror, tables->map) && base->deferred == next.deferred && std::ranges::none_of(next.deferred, [](bool deferred) { return deferred; })) {
        next.mirror = base->mirror;
        counts.reused++;
    } else {
        next.mirror = makeMirror(next, tables->map, base != nullptr ? base->mirror.get() : nullptr, prepared);
        counts.built++;
    }
    auto mirror = next.mirror;
    if (!same && cache.size() >= MirrorCacheBound) {
        cache.clear();
        predecessors.clear();
        shapePredecessors.clear();
        counts.clears++;
    }
    cache[tables.get()] = std::move(next);
    predecessors[key] = tables.get();
    recordShapePredecessor(shape, tables.get());
    if (cache.size() >= pruneAt) prune();
    return mirror;
}

std::shared_ptr<Mirror> TableMirror::makeMirror(const Cached& entry, std::span<const std::uint32_t> map, const Mirror* previous, PreparedTables* prepared) {
    auto mirror = std::make_shared<Mirror>();
    mirror->id = nextId++;
    mirror->lineage = previous != nullptr ? previous->lineage : mirror->id;
    if (prepared != nullptr && map.size() > ShaderRecompiler::ImageTableAbi::HeaderElementBase && prepared->map.size() == map.size()) {
        mirror->map = std::move(prepared->map);
        mirror->map[ShaderRecompiler::ImageTableAbi::HeaderElementBase] = static_cast<std::uint32_t>(map.size());
        mirror->map.insert(mirror->map.end(), entry.slots.begin(), entry.slots.end());
        if (prepared->upload != nullptr && prepared->upload->Words() == mirror->map.size()) mirror->upload = std::move(prepared->upload);
    } else {
        mirror->map = MirrorMap(map, entry.slots);
    }
    mirror->slotBase = static_cast<std::uint32_t>(map.size());
    for (const auto& owner : entry.owners) {
        if (owner != nullptr) mirror->owners.push_back(owner);
    }
    for (std::size_t element = 0; element < entry.deferred.size(); ++element) {
        if (entry.deferred[element]) mirror->deferred.push_back({static_cast<std::uint32_t>(element), entry.requests[element]});
    }
    return mirror;
}

std::shared_ptr<const Mirror> TableMirror::publish(Cached& entry, const ShaderRecompiler::ResolvedImageTables& tables, bool slotsChanged, std::vector<Heap::ImageUse>* uses, PreparedTables* prepared) {
    if (slotsChanged || entry.mirror == nullptr) {
        entry.mirror = makeMirror(entry, tables.map, entry.mirror.get(), prepared);
        counts.built++;
    } else {
        counts.reused++;
    }
    counts.inPlace++;
    if (uses != nullptr) uses->insert(uses->end(), entry.uses.begin(), entry.uses.end());
    return entry.mirror;
}

void TableMirror::recordShapePredecessor(std::uint64_t shape, const void* tables, const void* replaced) {
    auto& list = shapePredecessors[shape];
    std::erase_if(list, [&](const void* ptr) { return ptr == tables || ptr == replaced || !cache.contains(ptr); });
    list.push_back(tables);
    if (list.size() > ShapePredecessorsPerKey) list.erase(list.begin(), list.begin() + static_cast<std::ptrdiff_t>(list.size() - ShapePredecessorsPerKey));
}

bool TableMirror::inherit(const std::shared_ptr<const ShaderRecompiler::ResolvedImageTables>& tables, std::uint64_t key, std::uint64_t shape, std::string& reason, std::shared_ptr<const Mirror>& out, std::vector<Heap::ImageUse>* uses, PreparedTables* prepared) {
    auto base = cache.end();
    if (const auto previous = predecessors.find(key); previous != predecessors.end()) {
        const auto found = cache.find(previous->second);
        if (found != cache.end() && mirrorsMap(found->second.mirror, tables->map)) base = found;
    }
    const auto shapeIt = shapePredecessors.find(shape);
    const bool hasShapeCandidates = shapeIt != shapePredecessors.end() && std::ranges::any_of(shapeIt->second, [&](const void* ptr) { return cache.contains(ptr); });
    if (base == cache.end() && !hasShapeCandidates) return false;
    std::vector<Heap::SlotRequest> computed;
    if (prepared == nullptr && !ElementRequests(*tables, computed, reason)) {
        out = nullptr;
        return true;
    }
    auto& requests = prepared != nullptr ? prepared->requests : computed;
    const auto elementDiff = [&](const Cached& candidate, std::size_t limit) {
        const auto candOld = candidate.requests.size();
        const auto candNew = requests.size();
        const auto candCommon = std::min(candOld, candNew);
        std::size_t diff = candOld > candNew ? candOld - candNew : candNew - candOld;
        for (std::size_t element = 0; element < candCommon && diff < limit; ++element) {
            if (!sameRequest(requests[element], candidate.requests[element])) ++diff;
        }
        return diff;
    };
    std::size_t bestDiff = base != cache.end() ? elementDiff(base->second, ~std::size_t{0}) : ~std::size_t{0};
    if (bestDiff > 0u && shapeIt != shapePredecessors.end()) {
        for (auto it = shapeIt->second.rbegin(); it != shapeIt->second.rend(); ++it) {
            const auto found = cache.find(*it);
            if (found == cache.end() || found == base) continue;
            const auto diff = elementDiff(found->second, bestDiff);
            if (diff < bestDiff) {
                bestDiff = diff;
                base = found;
                if (bestDiff == 0u) break;
            }
        }
    }
    if (base == cache.end()) return false;
    const auto oldCount = base->second.requests.size();
    const auto newCount = requests.size();
    const auto common = std::min(oldCount, newCount);
    std::vector<std::uint32_t> differing;
    for (std::size_t element = 0; element < common; ++element) {
        if (!sameRequest(requests[element], base->second.requests[element])) differing.push_back(static_cast<std::uint32_t>(element));
    }
    for (std::size_t element = common; element < newCount; ++element) {
        differing.push_back(static_cast<std::uint32_t>(element));
    }
    if (differing.size() <= 64u || differing.size() * 4u <= newCount) {
        const void* replaced = base->second.tables.expired() ? base->first : nullptr;
        Cached entry;
        if (replaced != nullptr) entry = std::move(cache.extract(base).mapped());
        else {
            auto held = std::move(base->second.requests);
            entry = base->second;
            base->second.requests = std::move(held);
        }
        entry.tables = tables;
        entry.requests = std::move(requests);
        if (newCount < oldCount) {
            entry.slots.resize(newCount);
            entry.memory.resize(newCount);
            entry.owners.resize(newCount);
            entry.placeholders.resize(newCount);
            entry.deferred.resize(newCount);
            index(entry);
        } else if (newCount > oldCount) {
            entry.slots.resize(newCount, 0u);
            entry.memory.resize(newCount);
            entry.owners.resize(newCount);
            entry.placeholders.resize(newCount, false);
            entry.deferred.resize(newCount, false);
        }
        bool slotsChanged = false;
        if (!refillInPlace(entry, scanSpans(entry), reason, slotsChanged, differing)) {
            out = nullptr;
            return true;
        }
        if (newCount != oldCount || !differing.empty() || (!slotsChanged && !mirrorsMap(entry.mirror, tables->map))) slotsChanged = true;
        counts.inherited++;
        auto& stored = cache[tables.get()];
        stored = std::move(entry);
        predecessors[key] = tables.get();
        recordShapePredecessor(shape, tables.get(), replaced);
        out = publish(stored, *tables, slotsChanged, uses, prepared);
        if (cache.size() >= pruneAt) prune();
        return true;
    }
    const auto matchByHash = [&](const Cached& candidate, std::vector<std::uint32_t>& outMatches) -> std::size_t {
        const auto candCount = candidate.requests.size();
        if (candCount == 0u) return 0u;
        std::size_t cap = 16u;
        const auto minCap = std::max<std::size_t>(16u, candCount * 2u);
        while (cap < minCap) cap <<= 1u;
        requestHashScratch.assign(cap, ~std::uint32_t{0});
        const auto mask = cap - 1u;
        for (std::size_t oldIdx = 0; oldIdx < candCount; ++oldIdx) {
            if (candidate.placeholders[oldIdx]) continue;
            const auto& req = candidate.requests[oldIdx];
            auto slot = static_cast<std::size_t>(requestHash(req)) & mask;
            while (requestHashScratch[slot] != ~std::uint32_t{0}) {
                if (sameRequest(candidate.requests[requestHashScratch[slot]], req)) break;
                slot = (slot + 1u) & mask;
            }
            if (requestHashScratch[slot] == ~std::uint32_t{0}) requestHashScratch[slot] = static_cast<std::uint32_t>(oldIdx);
        }
        outMatches.assign(newCount, ~std::uint32_t{0});
        std::size_t matched = 0;
        for (std::size_t newIdx = 0; newIdx < newCount; ++newIdx) {
            const auto& req = requests[newIdx];
            if (newIdx < candCount && !candidate.placeholders[newIdx] && sameRequest(req, candidate.requests[newIdx])) {
                outMatches[newIdx] = static_cast<std::uint32_t>(newIdx);
                matched++;
                continue;
            }
            auto slot = static_cast<std::size_t>(requestHash(req)) & mask;
            while (requestHashScratch[slot] != ~std::uint32_t{0}) {
                const auto oldIdx = requestHashScratch[slot];
                if (sameRequest(candidate.requests[oldIdx], req)) {
                    outMatches[newIdx] = oldIdx;
                    matched++;
                    break;
                }
                slot = (slot + 1u) & mask;
            }
        }
        return matched;
    };
    auto bestBase = base;
    std::size_t bestMatched = matchByHash(base->second, matchScratch);
    if (bestMatched < newCount && shapeIt != shapePredecessors.end()) {
        for (auto it = shapeIt->second.rbegin(); it != shapeIt->second.rend(); ++it) {
            const auto found = cache.find(*it);
            if (found == cache.end() || found == base) continue;
            const auto matched = matchByHash(found->second, candidateMatchScratch);
            if (matched > bestMatched) {
                bestMatched = matched;
                bestBase = found;
                matchScratch.swap(candidateMatchScratch);
                if (bestMatched == newCount) break;
            }
        }
    }
    if (bestMatched == 0u || bestMatched * 2u < newCount) return false;
    base = bestBase;
    const auto changed = changedSpans(base->second);
    Cached next;
    next.tables = tables;
    next.requests = std::move(requests);
    next.sharedStamp = shared.Serial();
    next.imagesStamp = images.Serial();
    next.slots.assign(newCount, 0u);
    next.memory.assign(newCount, {});
    next.owners.assign(newCount, nullptr);
    next.placeholders.assign(newCount, false);
    next.deferred.assign(newCount, false);
    next.mirror = base->second.mirror;
    next.complete = true;
    for (std::size_t newIdx = 0; newIdx < newCount; ++newIdx) {
        const auto oldIdx = matchScratch[newIdx];
        const bool keptDeferred = deferredStable && oldIdx != ~std::uint32_t{0} && base->second.deferred[oldIdx] && (next.requests[newIdx].flags & Heap::RequestFlag::Written) == 0u;
        if (oldIdx != ~std::uint32_t{0} && (keptDeferred || !overlapsAny(base->second.memory[oldIdx], changed))) {
            next.slots[newIdx] = base->second.slots[oldIdx];
            next.memory[newIdx] = base->second.memory[oldIdx];
            next.owners[newIdx] = base->second.owners[oldIdx];
            next.deferred[newIdx] = base->second.deferred[oldIdx];
            counts.kept++;
            continue;
        }
        const auto placeholders = refill.Counts().placeholders;
        bool deferred = false;
        const auto slot = refill.FillOne(next.requests[newIdx], reason, next.memory[newIdx], next.owners[newIdx], &deferred);
        if (slot == Heap::NoSlot) {
            out = nullptr;
            return true;
        }
        next.slots[newIdx] = slot;
        next.deferred[newIdx] = deferred;
        if (refill.Counts().placeholders != placeholders) {
            next.placeholders[newIdx] = true;
            next.complete = false;
        }
        counts.elements++;
    }
    index(next);
    const void* replaced = nullptr;
    if (base->second.tables.expired()) {
        replaced = base->first;
        cache.erase(base);
    }
    counts.inherited++;
    auto& stored = cache[tables.get()];
    stored = std::move(next);
    predecessors[key] = tables.get();
    recordShapePredecessor(shape, tables.get(), replaced);
    out = publish(stored, *tables, true, uses, prepared);
    if (cache.size() >= pruneAt) prune();
    return true;
}

std::size_t TableMirror::Expired() const {
    return static_cast<std::size_t>(std::ranges::count_if(cache, [](const auto& entry) { return entry.second.tables.expired(); }));
}

void TableMirror::prune() {
    std::unordered_set<const void*> named;
    for (auto it = shapePredecessors.begin(); it != shapePredecessors.end();) {
        std::erase_if(it->second, [&](const void* ptr) { return !cache.contains(ptr); });
        if (it->second.empty()) {
            it = shapePredecessors.erase(it);
            continue;
        }
        for (const void* ptr : it->second) named.insert(ptr);
        ++it;
    }
    std::erase_if(predecessors, [&](const auto& entry) {
        if (named.contains(entry.second)) return false;
        const auto found = cache.find(entry.second);
        return found == cache.end() || found->second.tables.expired();
    });
    const auto before = cache.size();
    std::erase_if(cache, [&](const auto& entry) { return entry.second.tables.expired() && !named.contains(entry.first); });
    counts.dropped += before - cache.size();
    pruneAt = cache.size() + MirrorPruneFloor;
}

}
