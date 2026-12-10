#include "prx/libSceAgcDriver/Unified/include/RecordTape.hpp"

#include <algorithm>
#include <array>
#include <cstdio>
#include <functional>
#include <vector>
#include <cstdlib>
#include <mutex>
#include <unordered_map>

namespace AgcDriver::Unified::RecordTape {

namespace {

struct KindCounts {
    std::uint64_t full = 0;
    std::uint64_t partial = 0;
    std::uint64_t miss = 0;
    std::uint64_t imagesOnly = 0;
    std::uint64_t targetsOnly = 0;
};

struct Census {
    std::mutex mutex;
    std::unordered_map<std::uint64_t, std::uint64_t> keys;
    std::unordered_map<std::uint64_t, std::uint64_t> combos;
    std::unordered_map<std::uint64_t, std::uint64_t> imageCombos;
    std::unordered_map<std::uint64_t, std::uint64_t> targetCombos;
    std::unordered_map<std::uint64_t, std::uint64_t> lastTarget;
    std::unordered_map<std::int64_t, std::uint64_t> targetDeltas;
    std::uint64_t frame = 3;
    KindCounts draws;
    KindCounts dispatches;
    std::unordered_map<std::uint32_t, std::uint64_t> streaks;
    std::array<std::uint64_t, 4> runOperations{};
    std::uint64_t runs = 0;
};

Census& census() {
    static Census state;
    return state;
}

std::uint64_t mix(std::uint64_t hash, std::uint64_t value) {
    hash ^= value + 0x9e3779b97f4a7c15ull + (hash << 6u) + (hash >> 2u);
    return hash * 0xff51afd7ed558ccdull;
}

std::uint64_t pointerBits(const void* pointer) {
    return static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(pointer));
}

std::size_t runBucket(std::uint64_t length) {
    if (length < 2u) return 0;
    if (length < 8u) return 1;
    if (length < 32u) return 2;
    return 3;
}

void endStreak(Census& state, std::uint32_t queue) {
    auto found = state.streaks.find(queue);
    if (found == state.streaks.end() || found->second == 0u) return;
    state.runOperations[runBucket(found->second)] += found->second;
    state.runs++;
    found->second = 0;
}

}

std::uint64_t window() {
    static const std::uint64_t frames = [] {
        const char* value = std::getenv("APS5_RECODE_TAPE_CENSUS");
        const auto parsed = value != nullptr ? std::strtoull(value, nullptr, 10) : 0ull;
        return parsed >= 2ull ? parsed : 2ull;
    }();
    return frames;
}

bool CensusActive() {
    static const bool on = std::getenv("APS5_RECODE_TAPE_CENSUS") != nullptr;
    return on;
}

void NoteOperation(const Resolve::ResolvedDraw& resolved, bool dispatch) {
    std::uint64_t key = dispatch ? 0x5bd1e995u : 0x27d4eb2du;
    std::uint64_t images = 0x165667b1u;
    std::uint64_t targets = 0x85ebca6bu;
    for (const auto& stage : resolved.stages) {
        key = mix(key, stage.program.codeAddress);
        key = mix(key, pointerBits(stage.program.result.get()));
        key = mix(key, pointerBits(stage.program.variant.get()));
        key = mix(key, pointerBits(stage.program.shape.get()));
        images = mix(images, pointerBits(stage.tableMap.get()));
        for (const auto& image : stage.deferredImages) {
            images = mix(images, image.index);
            images = mix(images, (static_cast<std::uint64_t>(image.request.kind) << 32u) | image.request.flags);
            for (const auto word : image.request.words) images = mix(images, word);
        }
    }
    key = mix(key, resolved.uses.size());
    std::uint64_t writes = 0;
    for (std::size_t index = 0; index < resolved.uses.size() && index < 64u; ++index) {
        if (resolved.uses[index].write) writes |= std::uint64_t{1} << index;
    }
    key = mix(key, writes);
    key = mix(key, (static_cast<std::uint64_t>(resolved.targetBegin) << 40u) | (static_cast<std::uint64_t>(resolved.targetEnd) << 20u) | resolved.imageBegin);
    for (std::size_t index = resolved.targetBegin; index < resolved.targetEnd && index < resolved.uses.size(); ++index) {
        targets = mix(targets, resolved.uses[index].address);
        targets = mix(targets, resolved.uses[index].size);
    }
    auto& state = census();
    std::lock_guard lock(state.mutex);
    auto& counts = dispatch ? state.dispatches : state.draws;
    const auto recent = [&](std::unordered_map<std::uint64_t, std::uint64_t>& map, std::uint64_t value) {
        auto& seen = map[value];
        const bool hit = seen != 0u && seen + window() >= state.frame;
        seen = state.frame;
        return hit;
    };
    const bool keyHit = recent(state.keys, key);
    const bool imageHit = recent(state.imageCombos, mix(key, images));
    const bool targetHit = recent(state.targetCombos, mix(key, targets));
    const bool full = recent(state.combos, mix(mix(key, images), targets)) && keyHit;
    const auto queue = resolved.operation.queue;
    if (full) {
        counts.full++;
    } else if (keyHit) {
        counts.partial++;
        if (targetHit && !imageHit) counts.imagesOnly++;
        if (imageHit && !targetHit) {
            counts.targetsOnly++;
            if (resolved.targetBegin < resolved.targetEnd && resolved.targetBegin < resolved.uses.size()) {
                const auto address = resolved.uses[resolved.targetBegin].address;
                auto& last = state.lastTarget[key];
                if (last != 0u && state.targetDeltas.size() < 4096u) state.targetDeltas[static_cast<std::int64_t>(address - last)]++;
                last = address;
            }
        }
    } else {
        counts.miss++;
    }
    if (full) state.streaks[queue]++;
    else endStreak(state, queue);
}

void NoteFrame() {
    auto& state = census();
    std::lock_guard lock(state.mutex);
    state.frame++;
    if ((state.frame & 63u) != 0u) return;
    for (auto* map : {&state.keys, &state.combos, &state.imageCombos, &state.targetCombos}) {
        for (auto it = map->begin(); it != map->end();) {
            if (it->second + window() + 8u < state.frame) it = map->erase(it);
            else ++it;
        }
    }
}

std::string CensusLine() {
    auto& state = census();
    std::lock_guard lock(state.mutex);
    const auto share = [](std::uint64_t part, const KindCounts& counts) {
        const auto total = counts.full + counts.partial + counts.miss;
        return total == 0u ? 0.0 : 100.0 * static_cast<double>(part) / static_cast<double>(total);
    };
    std::uint64_t inRuns = 0;
    for (const auto value : state.runOperations) inRuns += value;
    char text[640];
    std::snprintf(text, sizeof(text), "[recode-tape-census] draws full %llu (%.1f %%) partial %llu (%.1f %%; images only %llu, targets only %llu) miss %llu; dispatches full %llu (%.1f %%) partial %llu (%.1f %%; images only %llu, targets only %llu) miss %llu; keys %zu, combinations %zu; full-hit runs %llu holding %llu ops (length 1: %llu, 2-7: %llu, 8-31: %llu, 32+: %llu)",
        static_cast<unsigned long long>(state.draws.full), share(state.draws.full, state.draws), static_cast<unsigned long long>(state.draws.partial), share(state.draws.partial, state.draws), static_cast<unsigned long long>(state.draws.imagesOnly), static_cast<unsigned long long>(state.draws.targetsOnly), static_cast<unsigned long long>(state.draws.miss),
        static_cast<unsigned long long>(state.dispatches.full), share(state.dispatches.full, state.dispatches), static_cast<unsigned long long>(state.dispatches.partial), share(state.dispatches.partial, state.dispatches), static_cast<unsigned long long>(state.dispatches.imagesOnly), static_cast<unsigned long long>(state.dispatches.targetsOnly), static_cast<unsigned long long>(state.dispatches.miss),
        state.keys.size(), state.combos.size(), static_cast<unsigned long long>(state.runs), static_cast<unsigned long long>(inRuns),
        static_cast<unsigned long long>(state.runOperations[0]), static_cast<unsigned long long>(state.runOperations[1]), static_cast<unsigned long long>(state.runOperations[2]), static_cast<unsigned long long>(state.runOperations[3]));
    std::vector<std::pair<std::uint64_t, std::int64_t>> deltas;
    for (const auto& [delta, count] : state.targetDeltas) deltas.emplace_back(count, delta);
    std::sort(deltas.begin(), deltas.end(), std::greater<>());
    std::string line = text;
    line += "; target moves";
    for (std::size_t index = 0; index < deltas.size() && index < 8u; ++index) {
        char part[64];
        std::snprintf(part, sizeof(part), " %s0x%llx x%llu", deltas[index].second < 0 ? "-" : "+", static_cast<unsigned long long>(deltas[index].second < 0 ? -deltas[index].second : deltas[index].second), static_cast<unsigned long long>(deltas[index].first));
        line += part;
    }
    state.targetDeltas.clear();
    state.draws = {};
    state.dispatches = {};
    state.runOperations = {};
    state.runs = 0;
    return line;
}

}
