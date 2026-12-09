#include "prx/libSceAgcDriver/Unified/include/RecordPlans.hpp"
#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <mutex>
#include <utility>

namespace AgcDriver::Unified::RecordPlans {

namespace {

constexpr std::size_t Misses = static_cast<std::size_t>(Miss::Count);
constexpr std::size_t Counts = static_cast<std::size_t>(Count::Count);

struct Counters {
    std::array<std::atomic<std::uint64_t>, Misses> misses{};
    std::array<std::atomic<std::uint64_t>, Misses> runMisses{};
    std::array<std::atomic<std::uint64_t>, Counts> counts{};
    std::mutex reportMutex;
    std::array<std::uint64_t, Misses> reportedMisses{};
    std::array<std::uint64_t, Misses> reportedRunMisses{};
    std::array<std::uint64_t, Counts> reportedCounts{};
    std::uint64_t reportedFrame = 0;
};

Counters& counters() {
    static auto& shared = *new Counters();
    return shared;
}

std::atomic<std::uint64_t>& frames() {
    static std::atomic<std::uint64_t> shared{1};
    return shared;
}

bool set(const char* value) {
    return value != nullptr && *value != '\0' && std::strcmp(value, "0") != 0;
}

void noteRunMiss(Miss miss) {
    counters().runMisses[static_cast<std::size_t>(miss)].fetch_add(1, std::memory_order_relaxed);
}

std::uint64_t mix(std::uint64_t hash, std::uint64_t value) {
    hash ^= value + 0x9e3779b97f4a7c15ull + (hash << 6u) + (hash >> 2u);
    return hash * 0xff51afd7ed558ccdull;
}

}

bool Enabled() {
    static const bool on = set(std::getenv("APS5_RECODE_RECORD_REPLAY"));
    return on;
}

std::uint32_t VerifyEvery() {
    static const std::uint32_t every = [] {
        const char* value = std::getenv("APS5_RECODE_REPLAY_VERIFY");
        if (value == nullptr || *value == '\0') return 0u;
        return static_cast<std::uint32_t>(std::strtoul(value, nullptr, 10));
    }();
    return every;
}

bool VerifyFrame(std::uint64_t frame) {
    const auto every = VerifyEvery();
    return every != 0u && frame % every == 0u;
}

std::uint64_t Frame() {
    return frames().load(std::memory_order_relaxed);
}

void NoteFlip() {
    frames().fetch_add(1, std::memory_order_relaxed);
}

std::size_t KeyHash::operator()(const Key& key) const noexcept {
    auto hash = mix(0x7265636f7264ull, key.lanePlan);
    hash = mix(hash, (static_cast<std::uint64_t>(key.queue) << 32u) | key.ordinal);
    hash = mix(hash, key.position);
    return static_cast<std::size_t>(hash ^ (hash >> 29u));
}

bool Live(const Plan& plan) {
    return !plan.lanePlan.expired();
}

Miss Check(const Plan& plan, const Generations& now) {
    if (!Live(plan)) return Miss::NoRecordPlan;
    if (plan.generations != now) return Miss::Generation;
    return Miss::None;
}

const char* Difference(std::span<const Command> learned, std::span<const Command> emitted) {
    const auto count = std::min(learned.size(), emitted.size());
    for (std::size_t index = 0; index < count; ++index) {
        const auto& left = learned[index];
        const auto& right = emitted[index];
        if (left.step != right.step) return "command order";
        if (left == right) continue;
        switch (left.step) {
            case Step::Pipeline: return "pipeline";
            case Step::Layout: return "set layout";
            case Step::Sets: return "descriptor sets";
            case Step::Push: return "push constants";
            case Step::Vertex: return "vertex input";
            case Step::Index: return "index input";
            case Step::Draw: return "draw";
            case Step::Dispatch: return "dispatch";
            case Step::Masked: return "masked outputs";
        }
        return "command";
    }
    if (learned.size() != emitted.size()) return "command count";
    return nullptr;
}

void Emit(const Plan& plan, Sink& sink) {
    for (const auto& command : plan.commands) sink.Emit(command);
}

Plan* Store::Find(const Key& key, std::uint64_t frame) {
    const auto at = entries.find(key);
    if (at == entries.end()) return nullptr;
    auto& entry = at->second;
    if (entry.poisonedUntil > frame || !entry.plan.has_value()) return nullptr;
    if (!Live(*entry.plan)) {
        entry.plan.reset();
        --live;
        Note(Count::Dropped);
        if (entry.poisonedUntil <= frame) entries.erase(at);
        return nullptr;
    }
    entry.plan->used = frame;
    return &*entry.plan;
}

bool Store::Poisoned(const Key& key, std::uint64_t frame) const {
    const auto at = entries.find(key);
    return at != entries.end() && at->second.poisonedUntil > frame;
}

Plan& Store::Learn(Plan plan, std::uint64_t frame) {
    if (live >= PlanCap) {
        const auto dropped = EndFrame(frame + IdleFrames + 1u);
        if (dropped == 0u) Clear();
    }
    plan.learned = frame;
    plan.used = frame;
    auto& entry = entries[plan.key];
    if (!entry.plan.has_value()) ++live;
    entry.plan = std::move(plan);
    Note(Count::Learned);
    return *entry.plan;
}

void Store::Poison(const Key& key, std::uint64_t frame) {
    auto& entry = entries[key];
    if (entry.plan.has_value()) {
        entry.plan.reset();
        --live;
    }
    entry.poisonedUntil = frame + PoisonFrames;
    Note(Count::Poisoned);
}

std::size_t Store::EndFrame(std::uint64_t frame) {
    std::size_t dropped = 0;
    for (auto at = entries.begin(); at != entries.end();) {
        auto& entry = at->second;
        if (entry.plan.has_value() && (!Live(*entry.plan) || entry.plan->used + IdleFrames < frame)) {
            entry.plan.reset();
            --live;
            ++dropped;
        }
        if (!entry.plan.has_value() && entry.poisonedUntil <= frame) at = entries.erase(at);
        else ++at;
    }
    if (dropped != 0u) Note(Count::Dropped, dropped);
    return dropped;
}

void Store::Clear() {
    if (live != 0u) Note(Count::Dropped, live);
    entries.clear();
    live = 0;
}

std::size_t Store::Size() const {
    return live;
}

Store& Shared() {
    static auto& shared = *new Store();
    return shared;
}

Runs::Place Runs::Note(std::uint32_t queue, std::uint64_t run, std::uint32_t ordinal, std::uint32_t position, std::uint64_t key) {
    auto& state = queues[queue];
    Place place;
    if (!state.open || run != state.run) {
        const bool newFrame = state.run != ~std::uint64_t{0} && run != state.run && ordinal <= state.ordinal;
        if (state.open) close(state);
        if (newFrame) {
            state.previous = std::move(state.current);
            state.current.clear();
        }
        state.open = true;
        state.run = run;
        state.ordinal = ordinal;
        state.broken = false;
        state.work = 0;
        state.replayed = 0;
        state.first = Miss::None;
        place.starts = true;
    }
    if (state.current.size() <= ordinal) state.current.resize(static_cast<std::size_t>(ordinal) + 1u);
    auto& keys = state.current[ordinal];
    if (keys.size() <= position) keys.resize(static_cast<std::size_t>(position) + 1u, 0u);
    keys[position] = key;
    const bool same = ordinal < state.previous.size() && position < state.previous[ordinal].size() && state.previous[ordinal][position] == key;
    if (!same) state.broken = true;
    place.matches = !state.broken;
    return place;
}

void Runs::Outcome(std::uint32_t queue, Miss miss) {
    const auto found = queues.find(queue);
    if (found == queues.end() || !found->second.open) return;
    auto& state = found->second;
    ++state.work;
    if (miss == Miss::None) ++state.replayed;
    else if (state.first == Miss::None) state.first = miss;
}

void Runs::close(Queue& queue) {
    if (!queue.open) return;
    queue.open = false;
    if (queue.work == 0u) return;
    if (queue.replayed == queue.work) {
        RecordPlans::Note(Count::RunsReplayed);
    } else if (queue.replayed != 0u) {
        RecordPlans::Note(Count::RunsPartly);
    } else {
        RecordPlans::Note(Count::RunsMissed);
        noteRunMiss(queue.first == Miss::None ? Miss::Ineligible : queue.first);
    }
}

void Runs::Close() {
    for (auto& [queue, state] : queues) close(state);
}

Runs& SharedRuns() {
    static auto& shared = *new Runs();
    return shared;
}

Batch PlanBatch(std::vector<StreamRange> ranges, std::uint64_t alignment) {
    Batch batch;
    std::erase_if(ranges, [](const StreamRange& range) { return range.bytes == 0u || range.address + range.bytes < range.address; });
    batch.ranges = ranges.size();
    if (ranges.empty()) return batch;
    alignment = std::max<std::uint64_t>(alignment, 1u);
    std::ranges::sort(ranges, [](const StreamRange& left, const StreamRange& right) { return left.address != right.address ? left.address < right.address : left.bytes > right.bytes; });
    for (const auto& range : ranges) {
        const auto end = range.address + range.bytes;
        if (!batch.spans.empty()) {
            auto& last = batch.spans.back();
            const auto lastEnd = last.address + last.bytes;
            if (range.address <= lastEnd) {
                if (end > lastEnd) last.bytes = end - last.address;
                continue;
            }
        }
        batch.spans.push_back(range);
    }
    batch.offsets.reserve(batch.spans.size());
    std::uint64_t cursor = 0;
    for (const auto& span : batch.spans) {
        const auto phase = span.address % alignment;
        const auto offset = cursor + (phase + alignment - cursor % alignment) % alignment;
        batch.offsets.push_back(offset);
        cursor = offset + span.bytes;
    }
    batch.bytes = cursor;
    return batch;
}

std::optional<std::uint64_t> Locate(const Batch& batch, std::uint64_t address, std::uint64_t bytes) {
    if (batch.spans.empty() || bytes == 0u) return std::nullopt;
    const auto after = std::upper_bound(batch.spans.begin(), batch.spans.end(), address, [](std::uint64_t value, const StreamRange& span) { return value < span.address; });
    if (after == batch.spans.begin()) return std::nullopt;
    const auto at = std::prev(after);
    if (address + bytes > at->address + at->bytes) return std::nullopt;
    return batch.offsets[static_cast<std::size_t>(at - batch.spans.begin())] + (address - at->address);
}

void MergeNotes(std::vector<NoteRange>& notes) {
    std::erase_if(notes, [](const NoteRange& note) { return note.end <= note.begin; });
    if (notes.size() < 2u) return;
    std::ranges::sort(notes, [](const NoteRange& left, const NoteRange& right) {
        if (left.owner != right.owner) return left.owner < right.owner;
        if (left.source != right.source) return std::less<const char*>()(left.source, right.source);
        return left.begin < right.begin;
    });
    std::size_t out = 0;
    for (std::size_t index = 1; index < notes.size(); ++index) {
        auto& last = notes[out];
        const auto& next = notes[index];
        if (next.owner == last.owner && next.source == last.source && next.begin <= last.end) {
            last.end = std::max(last.end, next.end);
            continue;
        }
        notes[++out] = next;
    }
    notes.resize(out + 1u);
}

bool Overlaps(std::span<const NoteRange> notes, std::uint64_t address, std::uint64_t bytes) {
    if (bytes == 0u) return false;
    const auto end = address + bytes;
    return std::ranges::any_of(notes, [&](const NoteRange& note) { return note.begin < end && address < note.end; });
}

void Note(Count count, std::uint64_t amount) {
    counters().counts[static_cast<std::size_t>(count)].fetch_add(amount, std::memory_order_relaxed);
}

void NoteMiss(Miss miss) {
    counters().misses[static_cast<std::size_t>(miss)].fetch_add(1, std::memory_order_relaxed);
}

std::uint64_t Counted(Count count) {
    return counters().counts[static_cast<std::size_t>(count)].load(std::memory_order_relaxed);
}

std::uint64_t Counted(Miss miss) {
    return counters().misses[static_cast<std::size_t>(miss)].load(std::memory_order_relaxed);
}

std::string_view MissName(Miss miss) {
    switch (miss) {
        case Miss::None: return "replayed";
        case Miss::NoLanePlan: return "no lane plan";
        case Miss::NoRecordPlan: return "no record plan";
        case Miss::RunChanged: return "run changed";
        case Miss::Generation: return "generation";
        case Miss::Pipeline: return "pipeline";
        case Miss::Vertex: return "vertex input";
        case Miss::Poisoned: return "poisoned";
        case Miss::Verify: return "verify";
        case Miss::Ineligible: return "ineligible";
        case Miss::Count: break;
    }
    return "?";
}

void ResetCounts() {
    auto& all = counters();
    for (auto& value : all.misses) value.store(0, std::memory_order_relaxed);
    for (auto& value : all.runMisses) value.store(0, std::memory_order_relaxed);
    for (auto& value : all.counts) value.store(0, std::memory_order_relaxed);
    std::lock_guard lock(all.reportMutex);
    all.reportedMisses.fill(0);
    all.reportedRunMisses.fill(0);
    all.reportedCounts.fill(0);
    all.reportedFrame = 0;
}

std::string CensusLine() {
    if (!Enabled()) return {};
    auto& all = counters();
    std::lock_guard lock(all.reportMutex);
    std::array<std::uint64_t, Counts> counts{};
    std::array<std::uint64_t, Misses> misses{};
    std::array<std::uint64_t, Misses> runMisses{};
    for (std::size_t index = 0; index < Counts; ++index) {
        const auto now = all.counts[index].load(std::memory_order_relaxed);
        counts[index] = now - all.reportedCounts[index];
        all.reportedCounts[index] = now;
    }
    for (std::size_t index = 0; index < Misses; ++index) {
        const auto now = all.misses[index].load(std::memory_order_relaxed);
        misses[index] = now - all.reportedMisses[index];
        all.reportedMisses[index] = now;
        const auto runs = all.runMisses[index].load(std::memory_order_relaxed);
        runMisses[index] = runs - all.reportedRunMisses[index];
        all.reportedRunMisses[index] = runs;
    }
    const auto frame = Frame();
    const auto frameCount = frame > all.reportedFrame ? frame - all.reportedFrame : 0u;
    all.reportedFrame = frame;
    const auto get = [&](Count count) { return static_cast<unsigned long long>(counts[static_cast<std::size_t>(count)]); };
    const auto perFrame = [&](std::uint64_t value) { return frameCount == 0u ? 0.0 : static_cast<double>(value) / static_cast<double>(frameCount); };
    const auto runs = counts[static_cast<std::size_t>(Count::RunsReplayed)] + counts[static_cast<std::size_t>(Count::RunsPartly)] + counts[static_cast<std::size_t>(Count::RunsMissed)];
    const auto operations = counts[static_cast<std::size_t>(Count::Operations)];
    const auto replayed = counts[static_cast<std::size_t>(Count::Replayed)];
    char text[512];
    std::snprintf(text, sizeof(text), "[recode-record-replay] %llu frames; runs %.1f a frame: replayed %llu, partly %llu, missed %llu", static_cast<unsigned long long>(frameCount), perFrame(runs), get(Count::RunsReplayed), get(Count::RunsPartly), get(Count::RunsMissed));
    std::string line = text;
    bool any = false;
    for (std::size_t index = 1; index < Misses; ++index) {
        if (runMisses[index] == 0u) continue;
        std::snprintf(text, sizeof(text), "%s%s %llu", any ? ", " : " (", MissName(static_cast<Miss>(index)).data(), static_cast<unsigned long long>(runMisses[index]));
        line += text;
        any = true;
    }
    if (any) line += ")";
    std::snprintf(text, sizeof(text), "; operations %.1f a frame, replayed %llu (%.1f %%)", perFrame(operations), static_cast<unsigned long long>(replayed), operations == 0u ? 0.0 : 100.0 * static_cast<double>(replayed) / static_cast<double>(operations));
    line += text;
    line += "; fallbacks";
    any = false;
    for (std::size_t index = 1; index < Misses; ++index) {
        if (misses[index] == 0u) continue;
        std::snprintf(text, sizeof(text), "%s %s %llu", any ? "," : "", MissName(static_cast<Miss>(index)).data(), static_cast<unsigned long long>(misses[index]));
        line += text;
        any = true;
    }
    if (!any) line += " none";
    std::snprintf(text, sizeof(text), "; plans learned %llu, dropped %llu, poisoned %llu, live %zu; verify compared %llu, mismatched %llu; prologues %llu: ranges %llu in %llu spans, %.1f KiB, served %llu, refused %llu",
        get(Count::Learned), get(Count::Dropped), get(Count::Poisoned), Shared().Size(), get(Count::VerifyCompared), get(Count::VerifyMismatches), get(Count::Prologues), get(Count::PrologueRanges), get(Count::PrologueSpans), static_cast<double>(counts[static_cast<std::size_t>(Count::PrologueBytes)]) / 1024.0, get(Count::PrologueServed), get(Count::PrologueRefused));
    line += text;
    line += '\n';
    return line;
}

}
