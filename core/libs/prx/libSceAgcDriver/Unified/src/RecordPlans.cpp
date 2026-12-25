#include "prx/libSceAgcDriver/Unified/include/RecordPlans.hpp"
#include "prx/libSceAgcDriver/Unified/include/CpuCacheProfile.hpp"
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
constexpr std::size_t Kinds = static_cast<std::size_t>(Kind::Count);
constexpr std::size_t Hits = static_cast<std::size_t>(Hit::Count);
constexpr std::size_t Flushes = static_cast<std::size_t>(Flush::Count);
constexpr std::size_t KindHits = Kinds * Hits;
constexpr std::size_t KindMisses = Kinds * Misses;
constexpr std::size_t PassChecks = static_cast<std::size_t>(PassCheck::Count);
constexpr std::size_t RunChecks = static_cast<std::size_t>(RunCheck::Count);
constexpr std::size_t EmitMisses = static_cast<std::size_t>(EmitMiss::Count);
constexpr std::size_t Pieces = static_cast<std::size_t>(Piece::Count);
constexpr std::size_t IndirectHits = IndirectClasses * Hits;

struct Counters {
    std::array<std::atomic<std::uint64_t>, Kinds> emits{};
    std::array<std::atomic<std::uint64_t>, EmitMisses> emitMisses{};
    std::array<std::atomic<std::uint64_t>, Pieces> pieces{};
    std::array<std::uint64_t, Kinds> reportedEmits{};
    std::array<std::uint64_t, EmitMisses> reportedEmitMisses{};
    std::array<std::uint64_t, Pieces> reportedPieces{};
    std::array<std::atomic<std::uint64_t>, Misses> misses{};
    std::array<std::atomic<std::uint64_t>, Misses> runMisses{};
    std::array<std::atomic<std::uint64_t>, Counts> counts{};
    std::array<std::atomic<std::uint64_t>, KindHits> hits{};
    std::array<std::atomic<std::uint64_t>, KindMisses> kindMisses{};
    std::array<std::atomic<std::uint64_t>, Flushes> flushes{};
    std::array<std::atomic<std::uint64_t>, PassChecks> passFailures{};
    std::array<std::atomic<std::uint64_t>, RunChecks> runChecks{};
    std::array<std::atomic<std::uint64_t>, IndirectHits> indirectHits{};
    std::array<std::atomic<std::uint64_t>, IndirectClasses> indirectIneligible{};
    std::array<std::uint64_t, IndirectHits> reportedIndirectHits{};
    std::array<std::uint64_t, IndirectClasses> reportedIndirectIneligible{};
    std::mutex reportMutex;
    std::array<std::uint64_t, Misses> reportedMisses{};
    std::array<std::uint64_t, Misses> reportedRunMisses{};
    std::array<std::uint64_t, Counts> reportedCounts{};
    std::array<std::uint64_t, KindHits> reportedHits{};
    std::array<std::uint64_t, KindMisses> reportedKindMisses{};
    std::array<std::uint64_t, Flushes> reportedFlushes{};
    std::array<std::uint64_t, PassChecks> reportedPassFailures{};
    std::array<std::uint64_t, RunChecks> reportedRunChecks{};
    std::uint64_t reportedFrame = 0;
};

std::atomic<std::uint64_t>& tapeEpochs() {
    static std::atomic<std::uint64_t> shared{1};
    return shared;
}

std::uint64_t fnv(std::span<const std::byte> bytes) {
    std::uint64_t hash = 0xcbf29ce484222325ull;
    for (const auto value : bytes) hash = (hash ^ static_cast<std::uint64_t>(value)) * 0x100000001b3ull;
    return hash;
}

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
    static const bool on = [] {
        const char* value = std::getenv("APS5_RECODE_RECORD_REPLAY");
        return value == nullptr || *value == '\0' || std::strcmp(value, "0") != 0;
    }();
    return on;
}

bool TapeEnabled() {
    static const bool on = Enabled() && [] {
        const char* value = std::getenv("APS5_RECODE_RECORD_TAPE");
        return value == nullptr || *value == '\0' || std::strcmp(value, "0") != 0;
    }();
    return on;
}

bool RunNotesEnabled() {
    static const bool on = TapeEnabled() && [] {
        const char* value = std::getenv("APS5_RECODE_RECORD_RUN_NOTES");
        return value == nullptr || *value == '\0' || std::strcmp(value, "0") != 0;
    }();
    return on;
}

bool PlansByContentEnabled() {
    static const bool on = Enabled() && [] {
        const char* value = std::getenv("APS5_RECODE_RECORD_PLANS_BY_CONTENT");
        return value == nullptr || *value == '\0' || std::strcmp(value, "0") != 0;
    }();
    return on;
}

std::uint64_t TapeEpoch() {
    return tapeEpochs().load(std::memory_order_acquire);
}

void BumpTapeEpoch() {
    tapeEpochs().fetch_add(1, std::memory_order_acq_rel);
}

RunCheck CheckRun(const RunStamp& learned, const RunStamp& now) {
    if (now.diagnostics) return RunCheck::Diagnostics;
    if (learned.heap != now.heap) return RunCheck::Heap;
    if (learned.tapeEpoch != now.tapeEpoch) return RunCheck::TapeEpoch;
    return RunCheck::None;
}

bool KnownPathsCurrent(const RunStamp& learned, const RunStamp& now) {
    return learned.removals == now.removals && learned.allocations == now.allocations && learned.mapRetireEpoch == now.mapRetireEpoch;
}

bool RunCut(const RunStamp& opened, const RunStamp& now) {
    return opened.consumeEpoch != now.consumeEpoch || opened.residencyFrame != now.residencyFrame || opened.heap != now.heap || opened.tapeEpoch != now.tapeEpoch;
}

void NoteRunCheck(RunCheck check) {
    counters().runChecks[static_cast<std::size_t>(check)].fetch_add(1, std::memory_order_relaxed);
}

std::uint64_t Counted(RunCheck check) {
    return counters().runChecks[static_cast<std::size_t>(check)].load(std::memory_order_relaxed);
}

std::string_view RunCheckName(RunCheck check) {
    switch (check) {
        case RunCheck::None: return "none";
        case RunCheck::Diagnostics: return "diagnostics";
        case RunCheck::Heap: return "heap";
        case RunCheck::TapeEpoch: return "tape epoch";
        case RunCheck::Count: break;
    }
    return "?";
}

bool RecordsCurrent(std::span<const LearnedRecord> records) {
    for (const auto& learned : records) {
        const auto record = learned.record.lock();
        if (record == nullptr || !Images::Current(*record, learned.generation)) return false;
    }
    return true;
}

void Decisions::Add(Field field, std::uint32_t index, std::uint64_t value) {
    items.push_back({field, index, value});
    mask |= 1u << static_cast<std::uint32_t>(field);
}

void Decisions::Cover(Field field) {
    mask |= 1u << static_cast<std::uint32_t>(field);
}

bool Decisions::Covers(Field field) const {
    return (mask & (1u << static_cast<std::uint32_t>(field))) != 0u;
}

void Decisions::Clear() {
    items.clear();
    mask = 0;
}

std::string_view FieldName(Field field) {
    switch (field) {
        case Field::Pre: return "write-back and hand-over";
        case Field::Layout: return "set layout";
        case Field::Pipeline: return "pipeline";
        case Field::Sets: return "descriptor sets";
        case Field::Push: return "push constants";
        case Field::Known: return "known buffers";
        case Field::Copies: return "copied bytes";
        case Field::Barrier: return "barriers";
        case Field::Dispatch: return "dispatch";
        case Field::Notes: return "write notes";
        case Field::Records: return "own records";
        case Field::Keep: return "keep";
        case Field::Slots: return "slots";
        case Field::Targets: return "pass targets";
        case Field::RenderPass: return "render pass";
        case Field::Pass: return "pass decisions";
        case Field::Vertex: return "vertex inputs";
        case Field::Index: return "index input";
        case Field::Draw: return "draw";
        case Field::Count: break;
    }
    return "?";
}

const char* Compare(const Decisions& predicted, const Decisions& actual) {
    thread_local std::vector<Decision> left;
    thread_local std::vector<Decision> right;
    const auto order = [](const Decision& a, const Decision& b) { return a.index != b.index ? a.index < b.index : a.value < b.value; };
    for (std::uint32_t field = 0; field < static_cast<std::uint32_t>(Field::Count); ++field) {
        const auto which = static_cast<Field>(field);
        if (!predicted.Covers(which)) continue;
        left.clear();
        right.clear();
        for (const auto& item : predicted.items) {
            if (item.field == which) left.push_back(item);
        }
        for (const auto& item : actual.items) {
            if (item.field == which) right.push_back(item);
        }
        std::ranges::sort(left, order);
        std::ranges::sort(right, order);
        if (left != right) return FieldName(which).data();
    }
    return nullptr;
}

std::uint64_t BytesValue(std::span<const std::byte> bytes) {
    return mix(fnv(bytes), bytes.size());
}

std::uint64_t SpanValue(std::uint64_t address, std::uint64_t bytes) {
    return mix(mix(0x7370616eull, address), bytes);
}

std::uint64_t MirrorValue(std::uint64_t guestAddress) {
    return mix(0x6d6972726f72ull, guestAddress);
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
    hash = mix(hash, (static_cast<std::uint64_t>(key.queue) << 32u) | key.position);
    hash = mix(hash, key.prefix);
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

Miss Admit(const Plan* plan, bool dispatch, bool runMatches, bool byContent, const Generations& now) {
    if (plan == nullptr) return Miss::NoRecordPlan;
    if (!runMatches && !byContent) return Miss::RunChanged;
    if (plan->dispatch != dispatch) return Miss::Ineligible;
    return Check(*plan, now);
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
    static const std::uint32_t prefetch = CpuCacheProfile::CacheLocalityEnabled() ? CpuCacheProfile::Current().prefetchDistance : 0u;
    const std::size_t count = plan.commands.size();
    const auto* commands = plan.commands.data();
    for (std::size_t index = 0; index < count; ++index) {
        if (prefetch != 0u && index + prefetch < count) CpuCacheProfile::PrefetchRead(commands + index + prefetch);
        sink.Emit(commands[index]);
    }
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

Runs::Runs(bool byContent) : byContent(byContent) {}

Runs::Place Runs::Note(std::uint32_t queue, std::uint64_t run, std::uint32_t ordinal, std::uint32_t position, std::uint64_t key) {
    auto& state = queues[queue];
    Place place;
    if (!state.open || run != state.run) {
        const bool newFrame = state.run != ~std::uint64_t{0} && run != state.run && ordinal <= state.ordinal;
        if (state.open) close(state);
        if (newFrame) {
            if (!byContent) {
                state.previous = std::move(state.current);
                state.current.clear();
            }
            std::swap(state.previousPrefixes, state.currentPrefixes);
            state.currentPrefixes.Clear();
        }
        state.open = true;
        state.run = run;
        state.ordinal = ordinal;
        state.prefix = 0x72756e70726566ull;
        state.broken = false;
        state.ordinalBroken = false;
        state.work = 0;
        state.replayed = 0;
        state.first = Miss::None;
        place.starts = true;
    }
    state.prefix = mix(mix(state.prefix, position), key);
    if (state.currentPrefixes.Size() < PrefixCap) state.currentPrefixes.Insert(state.prefix);
    if (!byContent) {
        if (ordinal < 16384u && position < 4096u) {
            if (state.current.size() <= ordinal) state.current.resize(static_cast<std::size_t>(ordinal) + 1u);
            auto& keys = state.current[ordinal];
            if (keys.size() <= position) keys.resize(static_cast<std::size_t>(position) + 1u, 0u);
            keys[position] = key;
        }
        const bool ordinalSame = ordinal < state.previous.size() && position < state.previous[ordinal].size() && state.previous[ordinal][position] == key;
        if (!ordinalSame) state.ordinalBroken = true;
    }
    const bool contentSame = state.previousPrefixes.Contains(state.prefix);
    if (!contentSame) {
        state.broken = true;
        if (byContent) RecordPlans::Note(Count::PrefixMisses);
    }
    if (byContent) {
        place.matches = !state.broken;
        place.prefix = state.prefix;
    } else {
        place.matches = !state.ordinalBroken;
        place.prefix = ordinal;
    }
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
    if (!queue.broken) RecordPlans::Note(Count::RunsMatchedContent);
    if (!byContent && !queue.ordinalBroken) RecordPlans::Note(Count::RunsMatchedOrdinal);
    RecordPlans::Note(Count::RunOperations, queue.work);
    RecordPlans::Note(queue.work <= 1u ? Count::RunLength1 : queue.work <= 4u ? Count::RunLength4 : queue.work <= 16u ? Count::RunLength16 : queue.work <= 64u ? Count::RunLength64 : Count::RunLengthMore);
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

std::uint64_t NotesValue(std::vector<NoteRange> notes) {
    MergeNotes(notes);
    std::uint64_t hash = 0x6e6f746573ull;
    for (const auto& note : notes) {
        hash = mix(hash, note.begin);
        hash = mix(hash, note.end);
        hash = mix(hash, note.owner);
    }
    return mix(hash, notes.size());
}

void RunNotes::Open(std::uint32_t queue, std::uint64_t run) {
    openQueue = queue;
    openRun = run;
    opened = true;
    operations = 0;
}

void RunNotes::Add(std::uint64_t begin, std::uint64_t end, std::uintptr_t owner, const char* source) {
    if (end <= begin) return;
    notes.push_back({begin, end, owner, source});
    const auto first = begin / Images::OccupancyBlockBytes;
    const auto last = (end - 1u) / Images::OccupancyBlockBytes;
    firstBlock = std::min(firstBlock, first);
    lastBlock = std::max(lastBlock, last);
    if (last - first >= FilterBits) {
        filter.fill(~std::uint64_t{0});
    } else {
        for (auto block = first; block <= last; ++block) {
            const auto bit = filterOf(block);
            filter[bit / 64u] |= std::uint64_t{1} << (bit % 64u);
        }
    }
    RecordPlans::Note(Count::NotesNoted);
}

bool RunNotes::Touches(std::uint64_t address, std::uint64_t bytes) const {
    if (notes.empty() || bytes == 0u) return false;
    const auto first = address / Images::OccupancyBlockBytes;
    const auto last = (address + bytes - 1u) / Images::OccupancyBlockBytes;
    if (last < firstBlock || first > lastBlock) return false;
    bool maybe = last - first >= FilterBits;
    for (auto block = first; !maybe && block <= last; ++block) {
        const auto bit = filterOf(block);
        maybe = (filter[bit / 64u] & (std::uint64_t{1} << (bit % 64u))) != 0u;
    }
    if (!maybe) return false;
    return std::ranges::any_of(notes, [&](const NoteRange& note) {
        const auto noteFirst = note.begin / Images::OccupancyBlockBytes;
        const auto noteLast = (note.end - 1u) / Images::OccupancyBlockBytes;
        return noteFirst <= last && first <= noteLast;
    });
}

bool RunNotes::TouchesAny(std::span<const std::pair<std::uint64_t, std::uint64_t>> ranges) const {
    if (notes.empty()) return false;
    return std::ranges::any_of(ranges, [&](const auto& range) { return Touches(range.first, range.second); });
}

std::size_t RunNotes::Drain(Flush cause, Events::ChangeLog& log) {
    if (notes.empty()) return 0u;
    MergeNotes(notes);
    for (const auto& note : notes) static_cast<void>(log.Note(note.begin, note.end - note.begin, note.owner, note.source));
    const auto flushed = notes.size();
    RecordPlans::Note(Count::NotesFlushed, flushed);
    NoteFlush(cause);
    notes.clear();
    filter.fill(0u);
    firstBlock = ~std::uint64_t{0};
    lastBlock = 0;
    return flushed;
}

void SpanIndex::Assign(std::vector<std::pair<std::uint64_t, std::uint64_t>> spans) {
    std::erase_if(spans, [](const auto& span) { return span.second <= span.first; });
    std::ranges::sort(spans);
    begins.clear();
    ends.clear();
    reach.clear();
    std::uint64_t farthest = 0;
    for (const auto& [begin, end] : spans) {
        begins.push_back(begin);
        ends.push_back(end);
        farthest = std::max(farthest, end);
        reach.push_back(farthest);
    }
}

bool SpanIndex::Overlaps(std::uint64_t address, std::uint64_t bytes) const {
    if (begins.empty() || bytes == 0u) return false;
    const auto end = address + bytes;
    auto at = static_cast<std::size_t>(std::lower_bound(begins.begin(), begins.end(), end) - begins.begin());
    while (at != 0u) {
        --at;
        if (reach[at] <= address) return false;
        if (ends[at] > address) return true;
    }
    return false;
}

bool PreClear(const Images::SurfaceTable& table, const SpanIndex& depth, GuestRanges readers, GuestRanges writers) {
    if (PreciseTapeChecksEnabled()) {
        if ((table.OccupiedIn(readers) && table.HasStaleOverlapping(readers)) || (table.OccupiedIn(writers) && table.HasGpuNewerOverlapping(writers))) return false;
    } else if (table.OccupiedIn(readers) || table.OccupiedIn(writers)) {
        return false;
    }
    if (depth.Empty()) return true;
    const auto touches = [&](GuestRanges ranges) { return std::ranges::any_of(ranges, [&](const auto& range) { return depth.Overlaps(range.first, range.second); }); };
    return !touches(readers) && !touches(writers);
}

std::uint64_t DispatchValue(bool indirect, const std::array<std::uint32_t, 3>& groups) {
    if (indirect) return 1u;
    return 0x100000000000000ull ^ static_cast<std::uint64_t>(groups[0]) ^ (static_cast<std::uint64_t>(groups[1]) << 20u) ^ (static_cast<std::uint64_t>(groups[2]) << 40u);
}

void PredictDispatch(const Decisions& learned, const DispatchPatch& patch, Decisions& out) {
    out.Clear();
    constexpr std::array learnedFields{Field::Layout, Field::Pipeline, Field::Sets, Field::Push, Field::Barrier};
    for (const auto field : learnedFields) {
        if (!learned.Covers(field)) continue;
        out.Cover(field);
        for (const auto& item : learned.items) {
            if (item.field == field) out.Add(item.field, item.index, item.value);
        }
    }
    if (patch.preClear) out.Add(Field::Pre, 0u, 0u);
    out.Add(Field::Dispatch, 0u, patch.dispatch);
    if (patch.knownPredicted && learned.Covers(Field::Known)) {
        out.Cover(Field::Known);
        for (const auto& item : learned.items) {
            if (item.field != Field::Known || item.index >= patch.known.size()) continue;
            out.Add(Field::Known, item.index, SpanValue(patch.known[item.index].first, patch.known[item.index].second));
        }
    }
    out.Cover(Field::Copies);
    out.Add(Field::Keep, 0u, patch.keeps);
    out.Add(Field::Records, 0u, patch.records);
    out.Add(Field::Notes, 0u, patch.notes);
}

std::uint64_t FactsValue(const PassFacts& facts) {
    const auto fact = [](std::uint64_t hash, const TargetFact& one) {
        hash = mix(hash, one.format);
        hash = mix(hash, one.samples);
        hash = mix(hash, one.viewClass);
        return mix(hash, one.metadata ? 1u : 0u);
    };
    auto hash = mix(0x7461726765747300ull, facts.colors.size());
    for (const auto& color : facts.colors) hash = fact(hash, color);
    hash = mix(hash, facts.hasDepth ? 1u : 0u);
    if (facts.hasDepth) hash = fact(hash, facts.depth);
    return mix(hash, facts.shape);
}

PassCheck CheckPass(const PassFacts& learned, const PassFacts& now) {
    if (learned.colors.size() != now.colors.size() || learned.hasDepth != now.hasDepth) return PassCheck::Slots;
    if (learned.shape != now.shape) return PassCheck::Shape;
    const auto slot = [](const TargetFact& left, const TargetFact& right) {
        if (left.format != right.format) return PassCheck::Format;
        if (left.samples != right.samples) return PassCheck::Samples;
        if (left.viewClass != right.viewClass) return PassCheck::ViewClass;
        if (left.metadata != right.metadata) return PassCheck::Metadata;
        return PassCheck::None;
    };
    for (std::size_t index = 0; index < learned.colors.size(); ++index) {
        if (const auto check = slot(learned.colors[index], now.colors[index]); check != PassCheck::None) return check;
    }
    if (learned.hasDepth) return slot(learned.depth, now.depth);
    return PassCheck::None;
}

std::string_view PassCheckName(PassCheck check) {
    switch (check) {
        case PassCheck::None: return "none";
        case PassCheck::Slots: return "slots";
        case PassCheck::Format: return "format";
        case PassCheck::Samples: return "samples";
        case PassCheck::ViewClass: return "view class";
        case PassCheck::Shape: return "key shape";
        case PassCheck::Metadata: return "metadata";
        case PassCheck::Count: break;
    }
    return "?";
}

bool IndirectTapeEnabled() {
    static const bool on = [] {
        const char* value = std::getenv("APS5_RECODE_INDIRECT_PLANS");
        return value == nullptr || *value == '\0' || std::strcmp(value, "0") != 0;
    }();
    return on;
}

bool PreciseTapeChecksEnabled() {
    static const bool on = [] {
        const char* value = std::getenv("APS5_RECODE_PRECISE_TAPE_CHECKS");
        return value == nullptr || *value == '\0' || std::strcmp(value, "0") != 0;
    }();
    return on;
}

bool TapesIndirect(Indirect indirect, bool gpuWritten) {
    if (indirect == Indirect::None || indirect == Indirect::Snapshot) return true;
    return gpuWritten && (indirect == Indirect::Mirror || indirect == Indirect::Patched || (PreciseTapeChecksEnabled() && indirect == Indirect::Prepatched));
}

std::string_view IndirectName(Indirect indirect) {
    switch (indirect) {
        case Indirect::None: return "direct";
        case Indirect::Snapshot: return "snapshot";
        case Indirect::Prepatched: return "prepatched";
        case Indirect::Patched: return "patched";
        case Indirect::Mirror: return "mirror";
        case Indirect::Count: return "count";
        case Indirect::Mesh: return "mesh";
    }
    return "?";
}

std::uint64_t IndirectRules::Value() const {
    auto hash = mix(0x696e646972656374ull, static_cast<std::uint64_t>(indirect));
    hash = mix(hash, (indexed ? 1u : 0u) | (checked ? 2u : 0u) | (vertexConstant ? 4u : 0u) | (instanceConstant ? 8u : 0u));
    return mix(hash, (static_cast<std::uint64_t>(recordBytes) << 32u) | stride);
}

IndirectCheck CheckIndirect(const IndirectRules& learned, const IndirectRules& now) {
    if (learned.indirect != now.indirect) return IndirectCheck::Class;
    return learned == now ? IndirectCheck::Holds : IndirectCheck::Rules;
}

std::uint64_t PassInputs::Value() const {
    std::uint64_t bits = 0;
    const std::array flags{merges, complete, feedback, storesImages, argumentPatch, meshPatch, indirectProbe, indirect, snapshot, indirectCount, depth};
    for (std::size_t index = 0; index < flags.size(); ++index) bits |= static_cast<std::uint64_t>(flags[index] ? 1u : 0u) << index;
    return bits | (static_cast<std::uint64_t>(indirectClass) << 16u);
}

std::uint64_t PassDecision::Value() const {
    return (forced ? 1u : 0u) | (fenced ? 2u : 0u) | (snapshot ? 4u : 0u) | (static_cast<std::uint64_t>(indirect) << 8u);
}

PassDecision DecidePass(const PassInputs& inputs, bool continueIndirect) {
    PassDecision decision;
    const bool common = !inputs.merges || !inputs.complete || inputs.feedback || inputs.storesImages || inputs.meshPatch;
    decision.forced = continueIndirect ? common || inputs.argumentPatch || inputs.indirectProbe : common || (inputs.indirect && !inputs.snapshot) || inputs.indirectCount;
    decision.fenced = inputs.depth;
    decision.snapshot = inputs.snapshot;
    decision.indirect = inputs.indirectClass;
    return decision;
}

bool EmitEnabled() {
    static const bool on = TapeEnabled() && [] {
        const char* value = std::getenv("APS5_RECODE_RECORD_EMIT");
        return value == nullptr || *value == '\0' || std::strcmp(value, "0") != 0;
    }();
    return on;
}

void CommandList::Clear() {
    commands.clear();
    operands.clear();
}

bool CommandList::Add(Op op, std::span<const Operand> added) {
    if (added.size() > EmitOperands) return false;
    commands.push_back({op, static_cast<std::uint32_t>(operands.size()), static_cast<std::uint32_t>(added.size())});
    operands.insert(operands.end(), added.begin(), added.end());
    return true;
}

std::uint32_t CommandList::BatchSlots() const {
    std::uint32_t slots = 0;
    for (const auto& operand : operands) {
        if (operand.source == Source::Batch) slots = std::max<std::uint32_t>(slots, operand.slot + 1u);
    }
    return slots;
}

std::uint32_t CommandList::PatchSlots() const {
    std::uint32_t slots = 0;
    for (const auto& operand : operands) {
        if (operand.source == Source::Patched) slots = std::max<std::uint32_t>(slots, operand.slot + 1u);
    }
    return slots;
}

bool CommandList::Uses(Op op) const {
    return std::ranges::any_of(commands, [&](const Encoded& command) { return command.op == op; });
}

std::size_t CommandList::Leading(Op op) const {
    std::size_t count = 0;
    while (count < commands.size() && commands[count].op == op) ++count;
    return count;
}

std::span<const Operand> CommandList::OperandsOf(const Encoded& command) const {
    if (command.first + command.count > operands.size()) return {};
    return std::span<const Operand>(operands).subspan(command.first, command.count);
}

EmitStop EmitList(const CommandList& list, const EmitValues& values, CommandSink& sink, std::size_t first, std::size_t end) {
    end = std::min(end, list.commands.size());
    if (list.Empty() || first >= end) return EmitStop::Empty;
    const auto commands = std::span<const Encoded>(list.commands).subspan(first, end - first);
    for (const auto& command : commands) {
        for (const auto& operand : list.OperandsOf(command)) {
            if (operand.source == Source::Batch && operand.slot >= values.batch.size()) return EmitStop::Batch;
            if (operand.source == Source::Patched && operand.slot >= values.patch.size()) return EmitStop::Patch;
        }
    }
    std::array<std::uint64_t, EmitOperands> resolved{};
    for (const auto& command : commands) {
        const auto operands = list.OperandsOf(command);
        if (operands.size() != command.count) return EmitStop::Patch;
        for (std::size_t index = 0; index < operands.size(); ++index) {
            const auto& operand = operands[index];
            resolved[index] = operand.source == Source::Plan ? operand.value : operand.source == Source::Batch ? values.batch[operand.slot] : values.patch[operand.slot];
        }
        const Issued issued{command.op, std::span<const std::uint64_t>(resolved.data(), operands.size()), command.op == Op::Push ? values.bytes : std::span<const std::byte>{}};
        if (!sink.Issue(issued)) return EmitStop::Sink;
    }
    return EmitStop::None;
}

bool IssuedLog::Issue(const Issued& command) {
    entries.push_back({command.op, static_cast<std::uint32_t>(values.size()), static_cast<std::uint32_t>(command.values.size()), command.bytes.empty() ? 0u : BytesValue(command.bytes)});
    values.insert(values.end(), command.values.begin(), command.values.end());
    return true;
}

void IssuedLog::Clear() {
    entries.clear();
    values.clear();
}

std::string_view OpName(Op op) {
    switch (op) {
        case Op::Pass: return "pass";
        case Op::Pipeline: return "pipeline";
        case Op::Sets: return "descriptor sets";
        case Op::Push: return "push constants";
        case Op::Vertex: return "vertex buffers";
        case Op::Index: return "index buffer";
        case Op::Draw: return "draw";
        case Op::DrawIndexed: return "indexed draw";
        case Op::DrawIndirect: return "indirect draw";
        case Op::DrawIndexedIndirect: return "indexed indirect draw";
        case Op::Dispatch: return "dispatch";
        case Op::DispatchIndirect: return "indirect dispatch";
        case Op::ArgumentPatch: return "argument patch";
        case Op::Count: break;
    }
    return "?";
}

const char* DifferenceIn(const IssuedLog& expected, const IssuedLog& actual) {
    thread_local std::string text;
    const auto count = std::min(expected.entries.size(), actual.entries.size());
    char line[128];
    for (std::size_t index = 0; index < count; ++index) {
        const auto& left = expected.entries[index];
        const auto& right = actual.entries[index];
        if (left.op != right.op) {
            std::snprintf(line, sizeof(line), "command %zu: %s where %s was emitted", index, OpName(right.op).data(), OpName(left.op).data());
            text = line;
            return text.c_str();
        }
        if (left.count != right.count) {
            std::snprintf(line, sizeof(line), "command %zu (%s): %u operands where %u were emitted", index, OpName(left.op).data(), right.count, left.count);
            text = line;
            return text.c_str();
        }
        for (std::uint32_t operand = 0; operand < left.count; ++operand) {
            if (expected.values[left.first + operand] == actual.values[right.first + operand]) continue;
            std::snprintf(line, sizeof(line), "command %zu (%s) operand %u", index, OpName(left.op).data(), operand);
            text = line;
            return text.c_str();
        }
        if (left.bytes != right.bytes) {
            std::snprintf(line, sizeof(line), "command %zu (%s) bytes", index, OpName(left.op).data());
            text = line;
            return text.c_str();
        }
    }
    if (expected.entries.size() != actual.entries.size()) {
        std::snprintf(line, sizeof(line), "command count %zu where %zu were emitted", actual.entries.size(), expected.entries.size());
        text = line;
        return text.c_str();
    }
    return nullptr;
}

KnownReplay ReplayKnown(KnownPath learned, const KnownNow& now) {
    const bool empty = now.address == 0u || now.bytes == 0u;
    if (learned == KnownPath::Zero) return empty ? KnownReplay::Zero : KnownReplay::Derive;
    if (empty || now.written || !now.noGpuOwned || now.gpuPending) return KnownReplay::Derive;
    if (learned != KnownPath::Stream && learned != KnownPath::Copied) return KnownReplay::Derive;
    if (now.stream && now.bytes <= now.streamLimit) return KnownReplay::Stream;
    return now.bytes <= now.copyLimit ? KnownReplay::Copy : KnownReplay::Derive;
}

std::string_view KnownPathName(KnownPath path) {
    switch (path) {
        case KnownPath::Zero: return "zero";
        case KnownPath::Copied: return "copied";
        case KnownPath::Stream: return "stream copy";
        case KnownPath::Owned: return "owned";
        case KnownPath::Mapped: return "mapped";
        case KnownPath::WriteMirror: return "write mirror";
        case KnownPath::Refused: return "refused";
        case KnownPath::Count: break;
    }
    return "?";
}

void PatchKnownWords(std::span<std::byte> block, std::span<const KnownWord> known) {
    for (const auto& word : known) {
        const std::array<std::uint32_t, 3> values{static_cast<std::uint32_t>(word.device), static_cast<std::uint32_t>(word.device >> 32u), static_cast<std::uint32_t>(std::min<std::uint64_t>(word.bytes, 0xffffffffu))};
        for (std::size_t index = 0; index < values.size(); ++index) {
            const auto offset = (static_cast<std::size_t>(word.dword) + index) * sizeof(std::uint32_t);
            if (offset + sizeof(std::uint32_t) <= block.size()) std::memcpy(block.data() + offset, &values[index], sizeof(std::uint32_t));
        }
    }
}

bool ReplaysInput(std::uint64_t learnedClass, std::uint64_t writtenClass, const InputNow& now) {
    if (learnedClass != writtenClass || now.bytes == 0u || now.bytes > now.copyLimit) return false;
    if (!now.noGpuOwned || now.gpuPending) return false;
    return now.stream || !now.gpuWritten;
}

EmitMiss CheckEmit(const EmitState& state) {
    if (!state.listLearned) return EmitMiss::NoList;
    if (!state.recordsCurrent) return EmitMiss::Records;
    if (!state.objectsLive) return EmitMiss::Objects;
    if (!state.staticSetCurrent) return EmitMiss::StaticSet;
    if (!state.inputClassesHold) return EmitMiss::InputClass;
    if (!state.knownPathsHold) return EmitMiss::KnownPath;
    if (!state.ringSpace) return EmitMiss::RingFull;
    if (!state.passInputsHold) return EmitMiss::Pass;
    return EmitMiss::None;
}

std::string_view EmitMissName(EmitMiss miss) {
    switch (miss) {
        case EmitMiss::None: return "emitted";
        case EmitMiss::NoList: return "no command list";
        case EmitMiss::Records: return "record generation";
        case EmitMiss::Objects: return "learned object gone";
        case EmitMiss::StaticSet: return "static set key";
        case EmitMiss::InputClass: return "input class";
        case EmitMiss::KnownPath: return "known path";
        case EmitMiss::RingFull: return "ring full";
        case EmitMiss::Pass: return "pass inputs";
        case EmitMiss::List: return "command list";
        case EmitMiss::Count: break;
    }
    return "?";
}

std::string_view PieceName(Piece piece) {
    switch (piece) {
        case Piece::Known: return "known buffers";
        case Piece::Input: return "inputs";
        case Piece::Images: return "images";
        case Piece::Indirect: return "indirect arguments";
        case Piece::Count: break;
    }
    return "?";
}

void NoteEmit(Kind kind) {
    counters().emits[static_cast<std::size_t>(kind)].fetch_add(1, std::memory_order_relaxed);
}

void NoteEmitMiss(EmitMiss miss) {
    counters().emitMisses[static_cast<std::size_t>(miss)].fetch_add(1, std::memory_order_relaxed);
}

void NoteDerived(Piece piece) {
    counters().pieces[static_cast<std::size_t>(piece)].fetch_add(1, std::memory_order_relaxed);
}

std::uint64_t CountedEmit(Kind kind) {
    return counters().emits[static_cast<std::size_t>(kind)].load(std::memory_order_relaxed);
}

std::uint64_t Counted(EmitMiss miss) {
    return counters().emitMisses[static_cast<std::size_t>(miss)].load(std::memory_order_relaxed);
}

std::uint64_t Counted(Piece piece) {
    return counters().pieces[static_cast<std::size_t>(piece)].load(std::memory_order_relaxed);
}

bool LearnedSetCurrent(const LearnedSet& learned, const LearnedSet& now) {
    if (learned.set == 0u || learned.flags != now.flags) return false;
    if ((learned.flags & SetTableMap) != 0u && (learned.tableMapBuffer == 0u || learned.tableMapBuffer != now.tableMapBuffer || learned.tableMapEpoch != now.tableMapEpoch)) return false;
    if (learned.ring != now.ring || learned.epoch != now.epoch) return false;
    if ((learned.flags & SetPageTable) != 0u && (now.pageTable == 0u || learned.pageTable != now.pageTable)) return false;
    return (learned.flags & SetFault) == 0u || (now.fault != 0u && learned.fault == now.fault);
}

std::optional<KnownPath> LearnedKnownPath(const Plan& plan, std::uint32_t index) {
    for (const auto& [learned, path] : plan.knownPaths) {
        if (learned == index) return path;
    }
    return std::nullopt;
}

std::uint64_t DrawValue(bool indexed, bool indirect, std::uint32_t indexSize, std::uint32_t count, std::uint32_t instances, std::uint32_t firstVertex, std::uint32_t firstInstance) {
    auto hash = mix(0x64726177ull, (indexed ? 1u : 0u) | (indirect ? 2u : 0u) | (static_cast<std::uint64_t>(indexSize) << 8u));
    hash = mix(hash, count);
    hash = mix(hash, instances);
    hash = mix(hash, firstVertex);
    return mix(hash, firstInstance);
}

void PredictDraw(const Decisions& learned, const DrawPatch& patch, Decisions& out) {
    out.Clear();
    constexpr std::array learnedFields{Field::Layout, Field::Pipeline, Field::Sets, Field::Push, Field::Barrier, Field::Targets, Field::Pass, Field::Vertex, Field::Index};
    for (const auto field : learnedFields) {
        if (!learned.Covers(field)) continue;
        out.Cover(field);
        for (const auto& item : learned.items) {
            if (item.field == field) out.Add(item.field, item.index, item.value);
        }
    }
    if (patch.preClear) out.Add(Field::Pre, 0u, 0u);
    out.Add(Field::Draw, 0u, patch.draw);
    if (patch.knownPredicted && learned.Covers(Field::Known)) {
        out.Cover(Field::Known);
        for (const auto& item : learned.items) {
            if (item.field != Field::Known) continue;
            const auto found = std::ranges::find_if(patch.known, [&](const KnownSpan& span) { return span.index == item.index; });
            if (found != patch.known.end()) out.Add(Field::Known, item.index, SpanValue(found->address, found->bytes));
        }
    }
    out.Cover(Field::Copies);
    if (patch.renderPassPredicted) out.Add(Field::RenderPass, 0u, patch.renderPass);
    out.Add(Field::Keep, 0u, patch.keeps);
    out.Add(Field::Records, 0u, patch.records);
    out.Add(Field::Notes, 0u, patch.notes);
}

bool ReadsPending(const RunNotes& notes, const OperationReads& reads) {
    if (!notes.Pending()) return false;
    return notes.TouchesAny(reads.readers) || notes.TouchesAny(reads.writers) || notes.TouchesAny(reads.decode) || notes.TouchesAny(reads.known) || notes.TouchesAny(reads.inputs);
}

bool PassFeedback(bool passOpen, std::span<const std::pair<std::uint64_t, std::uint64_t>> reads, std::span<const std::pair<std::uint64_t, std::uint64_t>> targets) {
    if (!passOpen) return false;
    for (const auto& [begin, end] : reads) {
        for (const auto& [otherBegin, otherEnd] : targets) {
            if (begin < otherEnd && otherBegin < end) return true;
        }
    }
    return false;
}

bool TargetsClear(const Images::SurfaceTable& table, GuestRanges targets, std::span<const Images::Surface* const> own) {
    const bool precise = PreciseTapeChecksEnabled();
    for (const auto& [address, bytes] : targets) {
        if (bytes == 0u || !table.Occupied(address, bytes)) continue;
        const auto first = precise ? address : address / Images::OccupancyBlockBytes * Images::OccupancyBlockBytes;
        const auto span = precise ? bytes : (address + bytes - 1u) / Images::OccupancyBlockBytes * Images::OccupancyBlockBytes + Images::OccupancyBlockBytes - first;
        for (const auto& record : table.Overlapping(first, span)) {
            if (record == nullptr || record->retired) continue;
            if (std::ranges::find(own, record.get()) == own.end()) return false;
        }
    }
    return true;
}

void PassTargets::Open(const PassId& id, PassFacts resolved) {
    if (opened && id == current && resolved == facts) return;
    current = id;
    opened = true;
    facts = std::move(resolved);
    value = FactsValue(facts);
    checked.clear();
    counted = false;
    failed = false;
    keys.clear();
    framebuffers.clear();
    clearKnown = false;
}

void PassTargets::Follow(const PassId& id) {
    if (!opened || id == current) return;
    if (id.serial != current.serial || id.recorder != current.recorder || id.depthReleases != current.depthReleases) framebuffers.clear();
    if (id.retirements != current.retirements) clearKnown = false;
    current = id;
}

void PassTargets::Close() {
    opened = false;
    checked.clear();
    keys.clear();
    framebuffers.clear();
    clearKnown = false;
}

PassCheck PassTargets::Check(const PassFacts& learned, std::uint64_t learnedValue) {
    for (const auto& entry : checked) {
        if (entry.value == learnedValue) return entry.result;
    }
    const auto result = learnedValue == value ? PassCheck::None : CheckPass(learned, facts);
    if (checked.size() >= CacheEntries) checked.erase(checked.begin());
    checked.push_back({learnedValue, result});
    if (!counted) {
        counted = true;
        Note(Count::PassesChecked);
    }
    if (result != PassCheck::None && !failed) {
        failed = true;
        counters().passFailures[static_cast<std::size_t>(result)].fetch_add(1, std::memory_order_relaxed);
    }
    return result;
}

void PassTargets::Seed(std::uint64_t learnedValue, PassCheck result) {
    if (!opened) return;
    for (const auto& entry : checked) {
        if (entry.value == learnedValue) return;
    }
    if (checked.size() >= CacheEntries) checked.erase(checked.begin());
    checked.push_back({learnedValue, result});
    if (!counted) {
        counted = true;
        Note(Count::PassesChecked);
    }
    if (result != PassCheck::None && !failed) {
        failed = true;
        counters().passFailures[static_cast<std::size_t>(result)].fetch_add(1, std::memory_order_relaxed);
    }
}

void NotePassCheck(PassCheck result) {
    Note(Count::PassesChecked);
    if (result != PassCheck::None) counters().passFailures[static_cast<std::size_t>(result)].fetch_add(1, std::memory_order_relaxed);
}

std::optional<std::uint64_t> PassTargets::Key(std::uint64_t shape) const {
    for (const auto& entry : keys) {
        if (entry.shape == shape) return entry.key;
    }
    return std::nullopt;
}

void PassTargets::RememberKey(std::uint64_t shape, std::uint64_t key) {
    if (!opened) return;
    for (auto& entry : keys) {
        if (entry.shape != shape) continue;
        entry.key = key;
        return;
    }
    if (keys.size() >= CacheEntries) keys.erase(keys.begin());
    keys.push_back({shape, key});
}

std::shared_ptr<void> PassTargets::Framebuffer(std::uintptr_t pipeline, std::uint64_t extent) const {
    for (const auto& entry : framebuffers) {
        if (entry.pipeline == pipeline && entry.extent == extent) return entry.framebuffer;
    }
    return nullptr;
}

void PassTargets::RememberFramebuffer(std::uintptr_t pipeline, std::uint64_t extent, std::shared_ptr<void> framebuffer) {
    if (!opened || framebuffer == nullptr) return;
    for (auto& entry : framebuffers) {
        if (entry.pipeline != pipeline || entry.extent != extent) continue;
        entry.framebuffer = std::move(framebuffer);
        return;
    }
    if (framebuffers.size() >= CacheEntries) framebuffers.erase(framebuffers.begin());
    framebuffers.push_back({pipeline, extent, std::move(framebuffer)});
}

bool PassTargets::TargetsClearFor(const Images::SurfaceTable& table, GuestRanges targets, std::span<const Images::Surface* const> own) {
    const auto creations = table.Creations();
    const auto retirements = table.Retirements();
    if (clearKnown && creations == clearCreations && retirements == clearRetirements) return clear;
    clear = TargetsClear(table, targets, own);
    clearKnown = opened;
    clearCreations = creations;
    clearRetirements = retirements;
    return clear;
}

std::uint64_t Counted(PassCheck check) {
    return counters().passFailures[static_cast<std::size_t>(check)].load(std::memory_order_relaxed);
}

void NoteHit(Kind kind, Hit hit, Miss miss) {
    auto& all = counters();
    all.hits[static_cast<std::size_t>(kind) * Hits + static_cast<std::size_t>(hit)].fetch_add(1, std::memory_order_relaxed);
    if (hit == Hit::Miss) all.kindMisses[static_cast<std::size_t>(kind) * Misses + static_cast<std::size_t>(miss)].fetch_add(1, std::memory_order_relaxed);
}

void NoteIndirect(Indirect indirect, Hit hit, Miss miss) {
    const auto at = static_cast<std::size_t>(indirect);
    if (at >= IndirectClasses) return;
    auto& all = counters();
    all.indirectHits[at * Hits + static_cast<std::size_t>(hit)].fetch_add(1, std::memory_order_relaxed);
    if (hit == Hit::Miss && miss == Miss::Ineligible) all.indirectIneligible[at].fetch_add(1, std::memory_order_relaxed);
}

std::uint64_t CountedIndirect(Indirect indirect, Hit hit) {
    const auto at = static_cast<std::size_t>(indirect);
    return at < IndirectClasses ? counters().indirectHits[at * Hits + static_cast<std::size_t>(hit)].load(std::memory_order_relaxed) : 0u;
}

std::uint64_t CountedIndirectIneligible(Indirect indirect) {
    const auto at = static_cast<std::size_t>(indirect);
    return at < IndirectClasses ? counters().indirectIneligible[at].load(std::memory_order_relaxed) : 0u;
}

void NoteFlush(Flush cause) {
    counters().flushes[static_cast<std::size_t>(cause)].fetch_add(1, std::memory_order_relaxed);
}

std::uint64_t Counted(Kind kind, Hit hit) {
    return counters().hits[static_cast<std::size_t>(kind) * Hits + static_cast<std::size_t>(hit)].load(std::memory_order_relaxed);
}

std::uint64_t Counted(Flush cause) {
    return counters().flushes[static_cast<std::size_t>(cause)].load(std::memory_order_relaxed);
}

std::string_view FlushName(Flush cause) {
    switch (cause) {
        case Flush::RunEnd: return "run end";
        case Flush::Fallback: return "fallback";
        case Flush::Reader: return "reader";
        case Flush::Images: return "images";
        case Flush::Records: return "own records";
        case Flush::Partial: return "partial";
        case Flush::PassFeedback: return "pass feedback";
        case Flush::Limit: return "run limit";
        case Flush::Frame: return "frame";
        case Flush::Idle: return "idle";
        case Flush::Count: break;
    }
    return "?";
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
        case Miss::Records: return "record generation";
        case Miss::RunCheck: return "run check";
        case Miss::Targets: return "pass targets";
        case Miss::IndirectClass: return "indirect class";
        case Miss::Count: break;
    }
    return "?";
}

void ResetCounts() {
    auto& all = counters();
    for (auto& value : all.misses) value.store(0, std::memory_order_relaxed);
    for (auto& value : all.runMisses) value.store(0, std::memory_order_relaxed);
    for (auto& value : all.counts) value.store(0, std::memory_order_relaxed);
    for (auto& value : all.hits) value.store(0, std::memory_order_relaxed);
    for (auto& value : all.kindMisses) value.store(0, std::memory_order_relaxed);
    for (auto& value : all.flushes) value.store(0, std::memory_order_relaxed);
    for (auto& value : all.passFailures) value.store(0, std::memory_order_relaxed);
    for (auto& value : all.runChecks) value.store(0, std::memory_order_relaxed);
    for (auto& value : all.emits) value.store(0, std::memory_order_relaxed);
    for (auto& value : all.emitMisses) value.store(0, std::memory_order_relaxed);
    for (auto& value : all.pieces) value.store(0, std::memory_order_relaxed);
    for (auto& value : all.indirectHits) value.store(0, std::memory_order_relaxed);
    for (auto& value : all.indirectIneligible) value.store(0, std::memory_order_relaxed);
    std::lock_guard lock(all.reportMutex);
    all.reportedIndirectHits.fill(0);
    all.reportedIndirectIneligible.fill(0);
    all.reportedEmits.fill(0);
    all.reportedEmitMisses.fill(0);
    all.reportedPieces.fill(0);
    all.reportedMisses.fill(0);
    all.reportedRunMisses.fill(0);
    all.reportedCounts.fill(0);
    all.reportedHits.fill(0);
    all.reportedKindMisses.fill(0);
    all.reportedFlushes.fill(0);
    all.reportedPassFailures.fill(0);
    all.reportedRunChecks.fill(0);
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
    std::array<std::uint64_t, KindHits> hits{};
    std::array<std::uint64_t, KindMisses> kindMisses{};
    std::array<std::uint64_t, Flushes> flushes{};
    for (std::size_t index = 0; index < KindHits; ++index) {
        const auto now = all.hits[index].load(std::memory_order_relaxed);
        hits[index] = now - all.reportedHits[index];
        all.reportedHits[index] = now;
    }
    for (std::size_t index = 0; index < KindMisses; ++index) {
        const auto now = all.kindMisses[index].load(std::memory_order_relaxed);
        kindMisses[index] = now - all.reportedKindMisses[index];
        all.reportedKindMisses[index] = now;
    }
    for (std::size_t index = 0; index < Flushes; ++index) {
        const auto now = all.flushes[index].load(std::memory_order_relaxed);
        flushes[index] = now - all.reportedFlushes[index];
        all.reportedFlushes[index] = now;
    }
    std::array<std::uint64_t, PassChecks> passFailures{};
    for (std::size_t index = 0; index < PassChecks; ++index) {
        const auto now = all.passFailures[index].load(std::memory_order_relaxed);
        passFailures[index] = now - all.reportedPassFailures[index];
        all.reportedPassFailures[index] = now;
    }
    std::array<std::uint64_t, RunChecks> runChecks{};
    for (std::size_t index = 0; index < RunChecks; ++index) {
        const auto now = all.runChecks[index].load(std::memory_order_relaxed);
        runChecks[index] = now - all.reportedRunChecks[index];
        all.reportedRunChecks[index] = now;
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
    std::snprintf(text, sizeof(text), ", content match %llu (ordinal %llu), prefix misses %llu", get(Count::RunsMatchedContent), get(Count::RunsMatchedOrdinal), get(Count::PrefixMisses));
    line += text;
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
    if (TapeEnabled()) {
        static constexpr std::array<const char*, Kinds> kindNames{"draws", "dispatches"};
        line += "; tape";
        for (std::size_t kind = 0; kind < Kinds; ++kind) {
            const auto full = hits[kind * Hits + static_cast<std::size_t>(Hit::Full)];
            const auto partial = hits[kind * Hits + static_cast<std::size_t>(Hit::Partial)];
            const auto missed = hits[kind * Hits + static_cast<std::size_t>(Hit::Miss)];
            const auto total = full + partial + missed;
            const auto share = [&](std::uint64_t value) { return total == 0u ? 0.0 : 100.0 * static_cast<double>(value) / static_cast<double>(total); };
            std::snprintf(text, sizeof(text), "%s %s full %llu (%.1f %%), partial %llu (%.1f %%), missed %llu", kind == 0u ? "" : ";", kindNames[kind], static_cast<unsigned long long>(full), share(full), static_cast<unsigned long long>(partial), share(partial), static_cast<unsigned long long>(missed));
            line += text;
            bool causes = false;
            for (std::size_t index = 1; index < Misses; ++index) {
                const auto value = kindMisses[kind * Misses + index];
                if (value == 0u) continue;
                std::snprintf(text, sizeof(text), "%s%s %.1f %%", causes ? ", " : " (", MissName(static_cast<Miss>(index)).data(), share(value));
                line += text;
                causes = true;
            }
            if (causes) line += ")";
        }
        const auto runCount = get(Count::RunLength1) + get(Count::RunLength4) + get(Count::RunLength16) + get(Count::RunLength64) + get(Count::RunLengthMore);
        std::snprintf(text, sizeof(text), "; run length %.1f (1: %llu, 2-4: %llu, 5-16: %llu, 17-64: %llu, more: %llu); notes merged %llu of %llu noted, %llu direct, epilogues %llu; flushes",
            runCount == 0u ? 0.0 : static_cast<double>(get(Count::RunOperations)) / static_cast<double>(runCount), get(Count::RunLength1), get(Count::RunLength4), get(Count::RunLength16), get(Count::RunLength64), get(Count::RunLengthMore), get(Count::NotesFlushed), get(Count::NotesNoted), get(Count::NotesImmediate), get(Count::Epilogues));
        line += text;
        bool anyFlush = false;
        for (std::size_t index = 0; index < Flushes; ++index) {
            if (flushes[index] == 0u) continue;
            std::snprintf(text, sizeof(text), "%s %s %llu", anyFlush ? "," : "", FlushName(static_cast<Flush>(index)).data(), static_cast<unsigned long long>(flushes[index]));
            line += text;
            anyFlush = true;
        }
        if (!anyFlush) line += " none";
        line += "; run checks failed";
        bool anyCheck = false;
        for (std::size_t index = 1; index < RunChecks; ++index) {
            if (runChecks[index] == 0u) continue;
            std::snprintf(text, sizeof(text), "%s %s %llu", anyCheck ? "," : "", RunCheckName(static_cast<RunCheck>(index)).data(), static_cast<unsigned long long>(runChecks[index]));
            line += text;
            anyCheck = true;
        }
        if (!anyCheck) line += " none";
        std::uint64_t failed = 0;
        for (const auto value : passFailures) failed += value;
        std::snprintf(text, sizeof(text), "; passes checked %llu, failed %llu", get(Count::PassesChecked), static_cast<unsigned long long>(failed));
        line += text;
        bool anyCause = false;
        for (std::size_t index = 1; index < PassChecks; ++index) {
            if (passFailures[index] == 0u) continue;
            std::snprintf(text, sizeof(text), "%s%s %llu", anyCause ? ", " : " (", PassCheckName(static_cast<PassCheck>(index)).data(), static_cast<unsigned long long>(passFailures[index]));
            line += text;
            anyCause = true;
        }
        if (anyCause) line += ")";
        std::snprintf(text, sizeof(text), ", draws on pass targets %llu, pass inputs changed %llu; indirect draws", get(Count::PassDraws), get(Count::PassInputsChanged));
        line += text;
        bool firstClass = true;
        for (const auto indirect : {Indirect::Snapshot, Indirect::Mirror, Indirect::Patched, Indirect::Count, Indirect::Mesh, Indirect::Prepatched}) {
            const auto at = static_cast<std::size_t>(indirect);
            std::array<std::uint64_t, Hits> classHits{};
            for (std::size_t hit = 0; hit < Hits; ++hit) {
                const auto now = all.indirectHits[at * Hits + hit].load(std::memory_order_relaxed);
                classHits[hit] = now - all.reportedIndirectHits[at * Hits + hit];
                all.reportedIndirectHits[at * Hits + hit] = now;
            }
            const auto ineligibleNow = all.indirectIneligible[at].load(std::memory_order_relaxed);
            const auto ineligible = std::min(ineligibleNow - all.reportedIndirectIneligible[at], classHits[static_cast<std::size_t>(Hit::Miss)]);
            all.reportedIndirectIneligible[at] += ineligible;
            if (indirect == Indirect::Prepatched && classHits[0] + classHits[1] + classHits[2] == 0u) continue;
            std::snprintf(text, sizeof(text), "%s %s full %llu, partial %llu, ineligible %llu, missed %llu", firstClass ? "" : ";", IndirectName(indirect).data(), static_cast<unsigned long long>(classHits[static_cast<std::size_t>(Hit::Full)]), static_cast<unsigned long long>(classHits[static_cast<std::size_t>(Hit::Partial)]), static_cast<unsigned long long>(ineligible), static_cast<unsigned long long>(classHits[static_cast<std::size_t>(Hit::Miss)] - ineligible));
            line += text;
            firstClass = false;
        }
    }
    if (EmitEnabled()) {
        const auto delta = [](auto& now, auto& reported, std::size_t index) {
            const auto value = now[index].load(std::memory_order_relaxed);
            const auto change = value - reported[index];
            reported[index] = value;
            return static_cast<unsigned long long>(change);
        };
        const auto draws = delta(all.emits, all.reportedEmits, static_cast<std::size_t>(Kind::Draw));
        const auto dispatches = delta(all.emits, all.reportedEmits, static_cast<std::size_t>(Kind::Dispatch));
        std::snprintf(text, sizeof(text), "; emitted draws %llu, dispatches %llu (%.1f a frame); emit fallbacks", draws, dispatches, perFrame(draws + dispatches));
        line += text;
        bool anyMiss = false;
        for (std::size_t index = 1; index < EmitMisses; ++index) {
            const auto value = delta(all.emitMisses, all.reportedEmitMisses, index);
            if (value == 0u) continue;
            std::snprintf(text, sizeof(text), "%s %s %llu", anyMiss ? "," : "", EmitMissName(static_cast<EmitMiss>(index)).data(), value);
            line += text;
            anyMiss = true;
        }
        if (!anyMiss) line += " none";
        line += "; derived on emitted";
        bool anyPiece = false;
        for (std::size_t index = 0; index < Pieces; ++index) {
            const auto value = delta(all.pieces, all.reportedPieces, index);
            if (value == 0u) continue;
            std::snprintf(text, sizeof(text), "%s %s %llu", anyPiece ? "," : "", PieceName(static_cast<Piece>(index)).data(), value);
            line += text;
            anyPiece = true;
        }
        if (!anyPiece) line += " none";
    }
    line += '\n';
    return line;
}

}
