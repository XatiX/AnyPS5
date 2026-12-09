#include "prx/libSceAgcDriver/Unified/include/RecordPlans.hpp"
#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <map>
#include <memory>
#include <random>
#include <set>
#include <string>
#include <string_view>
#include <tuple>
#include <vector>

using namespace AgcDriver::Unified;
using namespace AgcDriver::Unified::RecordPlans;

namespace {

int failures = 0;

void Expect(bool condition, const std::string& what) {
    if (condition) return;
    std::fprintf(stderr, "FAIL: %s\n", what.c_str());
    ++failures;
}

class Tape final : public Sink {
public:
    void Emit(const Command& command) override {
        commands.push_back(command);
        ++emitted;
    }

    std::vector<Command> commands;
    std::uint64_t emitted = 0;
};

struct Lane {
    int id = 0;
};

std::vector<Command> drawCommands(std::uint64_t pipeline, std::uint64_t layout) {
    return {{Step::Layout, layout, 0u, 0u}, {Step::Layout, 0u, 1u, 0u}, {Step::Vertex, 0x1234u, 1u, 2u}, {Step::Pipeline, pipeline, 0u, 0u}, {Step::Masked, 3u, 0u, 0u}, {Step::Sets, 0u, 0u, 1u}, {Step::Push, 0x11u, 0u, 0u}, {Step::Draw, 0u, 0u, 0u}};
}

Plan makePlan(const std::shared_ptr<const Lane>& lane, std::uint32_t position, const Generations& generations, std::uint64_t pipeline = 0xabc0u) {
    Plan plan;
    plan.key = {reinterpret_cast<std::uintptr_t>(lane.get()), 0u, 0u, position};
    plan.lanePlan = lane;
    plan.commands = drawCommands(pipeline, 0x500u + position);
    plan.generations = generations;
    plan.pipelineHash = pipeline;
    return plan;
}

void testLearnThenReplay() {
    Store store;
    auto lane = std::make_shared<const Lane>();
    const Generations generations{2u, 7u};
    auto learned = makePlan(lane, 3u, generations);
    const auto key = learned.key;
    const auto commands = learned.commands;
    store.Learn(std::move(learned), 1u);
    Expect(store.Size() == 1u, "one plan is live after learning");
    auto* found = store.Find(key, 2u);
    Expect(found != nullptr, "the learned plan is found on the next frame");
    if (found == nullptr) return;
    Expect(Check(*found, generations) == Miss::None, "an unchanged plan passes its checks");
    Tape tape;
    Emit(*found, tape);
    Expect(tape.commands == commands, "a replayed plan emits the learned commands");
    Expect(Difference(found->commands, tape.commands) == nullptr, "replayed and learned commands do not differ");
    Expect(found->used == 2u, "finding a plan stamps its use");
    Expect(store.Find({key.lanePlan, 1u, key.ordinal, key.position}, 2u) == nullptr, "another queue has no plan");
}

void testGenerationFallback() {
    Store store;
    auto lane = std::make_shared<const Lane>();
    const Generations before{4u, 9u};
    for (std::uint32_t position = 0; position < 4u; ++position) store.Learn(makePlan(lane, position, before), 1u);
    const Generations heapChanged{4u, 10u};
    const Generations epochChanged{6u, 9u};
    std::uint32_t replayed = 0;
    std::uint32_t fellBack = 0;
    for (std::uint32_t position = 0; position < 4u; ++position) {
        auto* plan = store.Find({reinterpret_cast<std::uintptr_t>(lane.get()), 0u, 0u, position}, 2u);
        Expect(plan != nullptr, "every position keeps its plan");
        if (plan == nullptr) continue;
        const auto& now = position == 2u ? heapChanged : position == 3u ? epochChanged : before;
        const auto miss = Check(*plan, now);
        if (miss == Miss::None) ++replayed;
        else {
            Expect(miss == Miss::Generation, "a changed input generation is a generation miss");
            ++fellBack;
            store.Learn(makePlan(lane, position, now), 2u);
        }
    }
    Expect(replayed == 2u && fellBack == 2u, "only the operations whose generation changed fall back");
    auto* relearned = store.Find({reinterpret_cast<std::uintptr_t>(lane.get()), 0u, 0u, 2u}, 3u);
    Expect(relearned != nullptr && Check(*relearned, heapChanged) == Miss::None, "a fallen-back operation replays after relearning");
}

void testPassOrTargetChange() {
    Runs runs;
    const auto frame = [&](std::uint64_t firstRun, const std::vector<std::vector<std::uint64_t>>& keys, std::vector<std::vector<bool>>& matches) {
        matches.clear();
        for (std::uint32_t ordinal = 0; ordinal < keys.size(); ++ordinal) {
            matches.emplace_back();
            for (std::uint32_t position = 0; position < keys[ordinal].size(); ++position) matches.back().push_back(runs.Note(0u, firstRun + ordinal, ordinal, position, keys[ordinal][position]).matches);
        }
    };
    std::vector<std::vector<bool>> matches;
    frame(10u, {{1u, 2u, 3u}, {4u, 5u}}, matches);
    Expect(std::ranges::none_of(matches[0], [](bool value) { return value; }), "the first frame has no run to match");
    frame(20u, {{1u, 2u, 3u}, {4u, 5u}}, matches);
    Expect(std::ranges::all_of(matches[0], [](bool value) { return value; }) && std::ranges::all_of(matches[1], [](bool value) { return value; }), "an unchanged frame matches every run");
    frame(30u, {{1u, 9u, 3u}, {4u, 5u}}, matches);
    Expect(matches[0][0] && !matches[0][1] && !matches[0][2], "a changed pass breaks its run from the changed operation on");
    Expect(matches[1][0] && matches[1][1], "a pass change leaves the other runs matching");
    Store store;
    auto lane = std::make_shared<const Lane>();
    const auto key = makePlan(lane, 0u, {}).key;
    store.Learn(makePlan(lane, 0u, {}), 1u);
    lane.reset();
    Expect(store.Find(key, 2u) == nullptr, "a target change that evicts the lane plan drops its record plan");
    Expect(store.Size() == 0u, "the dropped plan is no longer live");
}

void testStreamBatch() {
    std::mt19937_64 random(5u);
    std::vector<std::byte> guest(1u << 20u);
    for (auto& value : guest) value = static_cast<std::byte>(random() & 0xffu);
    const std::uint64_t base = 0x200000000ull;
    std::vector<StreamRange> ranges;
    for (int index = 0; index < 200; ++index) {
        const auto offset = (random() % ((1u << 20u) - 0x4000u)) & ~std::uint64_t{3};
        ranges.push_back({base + offset, 4u + (random() % 0x3000u)});
    }
    ranges.push_back(ranges[5]);
    ranges.push_back({ranges[7].address + 4u, 8u});
    const auto batch = PlanBatch(ranges);
    Expect(batch.ranges == ranges.size(), "the batch counts every range");
    Expect(batch.spans.size() < ranges.size(), "overlapping ranges share spans");
    std::vector<std::byte> ring(batch.bytes);
    for (std::size_t index = 0; index < batch.spans.size(); ++index) {
        const auto& span = batch.spans[index];
        Expect(batch.offsets[index] % BatchAlignment == span.address % BatchAlignment, "a span keeps its address phase");
        if (index > 0u) Expect(batch.offsets[index] >= batch.offsets[index - 1u] + batch.spans[index - 1u].bytes, "spans do not overlap in the batch");
        std::memcpy(ring.data() + batch.offsets[index], guest.data() + (span.address - base), static_cast<std::size_t>(span.bytes));
    }
    bool covered = true;
    bool equal = true;
    for (const auto& range : ranges) {
        const auto offset = Locate(batch, range.address, range.bytes);
        if (!offset.has_value()) {
            covered = false;
            continue;
        }
        if (std::memcmp(ring.data() + *offset, guest.data() + (range.address - base), static_cast<std::size_t>(range.bytes)) != 0) equal = false;
    }
    Expect(covered, "the stream batch covers every range");
    Expect(equal, "every range reads the same bytes from the batch as from guest memory");
    Expect(!Locate(batch, base + (1u << 20u) + 0x1000u, 4u).has_value(), "an address outside the batch is not located");
    Expect(PlanBatch({}).bytes == 0u && PlanBatch({{base, 0u}}).spans.empty(), "empty ranges make an empty batch");
}

void testMergedNotes() {
    std::mt19937_64 random(11u);
    static const char* sources[] = {"draw writes", "dispatch writes"};
    std::vector<NoteRange> perOperation;
    for (int index = 0; index < 300; ++index) {
        const auto begin = 0x1000u + (random() % 0x10000u);
        perOperation.push_back({begin, begin + 1u + (random() % 0x400u), static_cast<std::uintptr_t>(random() % 3u), sources[random() % 2u]});
    }
    perOperation.push_back({0x500u, 0x500u, 0u, sources[0]});
    auto merged = perOperation;
    MergeNotes(merged);
    Expect(merged.size() < perOperation.size(), "merging folds overlapping notes");
    using Owner = std::tuple<std::uintptr_t, const char*>;
    const auto bytesOf = [](const std::vector<NoteRange>& notes) {
        std::map<Owner, std::set<std::uint64_t>> bytes;
        for (const auto& note : notes) {
            for (auto at = note.begin; at < note.end; ++at) bytes[{note.owner, note.source}].insert(at);
        }
        return bytes;
    };
    Expect(bytesOf(merged) == bytesOf(perOperation), "merged notes cover the same bytes per owner and source as the per-operation notes");
    bool disjoint = true;
    for (std::size_t index = 1; index < merged.size(); ++index) {
        const auto& left = merged[index - 1u];
        const auto& right = merged[index];
        if (left.owner == right.owner && left.source == right.source && right.begin <= left.end) disjoint = false;
    }
    Expect(disjoint, "merged notes of one owner and source neither overlap nor touch");
    Expect(Overlaps(merged, perOperation[3].begin, 1u), "a noted byte overlaps the merged notes");
    Expect(!Overlaps(merged, 0x900000u, 16u), "an unnoted range does not overlap");
}

void testVerifyPoisons() {
    Store store;
    auto lane = std::make_shared<const Lane>();
    auto plan = makePlan(lane, 1u, {});
    const auto key = plan.key;
    const auto learned = plan.commands;
    store.Learn(std::move(plan), 1u);
    auto emitted = learned;
    emitted[0].handle ^= 0x40u;
    const auto* field = Difference(learned, emitted);
    Expect(field != nullptr && std::string_view(field) == "set layout", "a different layout is named");
    emitted = learned;
    emitted[3].handle = 0xdead0u;
    field = Difference(learned, emitted);
    Expect(field != nullptr && std::string_view(field) == "pipeline", "a different pipeline is named");
    emitted = learned;
    emitted[4].first = 1u;
    field = Difference(learned, emitted);
    Expect(field != nullptr && std::string_view(field) == "masked outputs", "a different masked state is named");
    store.Poison(key, 5u);
    Expect(store.Poisoned(key, 5u) && store.Poisoned(key, 5u + PoisonFrames - 1u), "a mismatch poisons the plan for 30 frames");
    Expect(store.Find(key, 6u) == nullptr, "a poisoned plan is not replayed");
    Expect(!store.Poisoned(key, 5u + PoisonFrames), "the poison ends after 30 frames");
    store.Learn(makePlan(lane, 1u, {}), 5u + PoisonFrames);
    Expect(store.Find(key, 6u + PoisonFrames) != nullptr, "the plan is learned again after the poison");
}

void testOrder() {
    auto lane = std::make_shared<const Lane>();
    auto plan = makePlan(lane, 0u, {});
    Tape tape;
    Emit(plan, tape);
    Emit(plan, tape);
    bool ordered = tape.commands.size() == plan.commands.size() * 2u;
    for (std::size_t index = 0; ordered && index < tape.commands.size(); ++index) ordered = tape.commands[index] == plan.commands[index % plan.commands.size()];
    Expect(ordered, "replay emits commands in the learned order, one operation after another");
    auto swapped = plan.commands;
    std::swap(swapped[2], swapped[3]);
    const auto* field = Difference(plan.commands, swapped);
    Expect(field != nullptr && std::string_view(field) == "command order", "a reordered command stream is a mismatch");
    auto shorter = plan.commands;
    shorter.pop_back();
    field = Difference(plan.commands, shorter);
    Expect(field != nullptr && std::string_view(field) == "command count", "a missing command is a mismatch");
}

void testLifetime() {
    Store store;
    auto lane = std::make_shared<const Lane>();
    const auto key = makePlan(lane, 0u, {}).key;
    store.Learn(makePlan(lane, 0u, {}), 1u);
    Expect(store.EndFrame(1u + IdleFrames) == 0u, "a plan used within the idle window stays");
    Expect(store.EndFrame(2u + IdleFrames) == 1u, "an idle plan is dropped");
    Expect(store.Find(key, 3u + IdleFrames) == nullptr, "a dropped plan is gone");
}

void microBenchmark() {
    constexpr std::uint32_t Operations = 2000;
    constexpr int Frames = 200;
    Store store;
    Runs runs;
    std::vector<std::shared_ptr<const Lane>> lanes;
    for (std::uint32_t index = 0; index < Operations; ++index) lanes.push_back(std::make_shared<const Lane>(Lane{static_cast<int>(index)}));
    const Generations generations{1u, 1u};
    for (std::uint32_t index = 0; index < Operations; ++index) {
        auto plan = makePlan(lanes[index], index % 50u, generations);
        plan.key.ordinal = index / 50u;
        store.Learn(std::move(plan), 1u);
    }
    Tape tape;
    std::uint64_t replayed = 0;
    std::vector<StreamRange> ranges;
    for (int index = 0; index < 50; ++index) ranges.push_back({0x100000u + static_cast<std::uint64_t>(index) * 0x300u, 0x100u + static_cast<std::uint64_t>(index % 7) * 0x40u});
    const auto started = std::chrono::steady_clock::now();
    std::uint64_t located = 0;
    for (int frame = 0; frame < Frames; ++frame) {
        const auto now = static_cast<std::uint64_t>(frame) + 2u;
        for (std::uint32_t index = 0; index < Operations; ++index) {
            tape.commands.clear();
            const Key key{reinterpret_cast<std::uintptr_t>(lanes[index].get()), 0u, index / 50u, index % 50u};
            const auto place = runs.Note(0u, static_cast<std::uint64_t>(frame) * 100u + index / 50u, index / 50u, index % 50u, KeyHash{}(key));
            auto* plan = store.Find(key, now);
            const auto miss = plan == nullptr ? Miss::NoRecordPlan : Check(*plan, generations);
            if (plan != nullptr && miss == Miss::None && (place.matches || frame == 0)) {
                Emit(*plan, tape);
                ++replayed;
            }
            runs.Outcome(0u, miss);
            if (index % 50u == 0u) {
                const auto batch = PlanBatch(ranges);
                for (const auto& range : ranges) located += Locate(batch, range.address, range.bytes).has_value() ? 1u : 0u;
            }
        }
        runs.Close();
        static_cast<void>(store.EndFrame(now));
    }
    const auto spent = std::chrono::duration<double, std::micro>(std::chrono::steady_clock::now() - started).count();
    const auto operations = static_cast<double>(Operations) * Frames;
    const auto perRun = spent / (static_cast<double>(Operations / 50u) * Frames);
    std::printf("record replay micro-benchmark: %.3f us an operation (plan lookup, checks, run match, emit), %.2f us a run including a 50-range batch plan, %llu of %.0f replayed, %llu ranges located\n", spent / operations, perRun, static_cast<unsigned long long>(replayed), operations, static_cast<unsigned long long>(located));
    Expect(replayed + Operations >= static_cast<std::uint64_t>(operations), "the benchmark replays every operation after the first frame");
    Expect(located == static_cast<std::uint64_t>(ranges.size()) * (Operations / 50u) * Frames, "every benchmark range is located");
}

}

int main() {
    testLearnThenReplay();
    testGenerationFallback();
    testPassOrTargetChange();
    testStreamBatch();
    testMergedNotes();
    testVerifyPoisons();
    testOrder();
    testLifetime();
    microBenchmark();
    if (failures != 0) {
        std::fprintf(stderr, "%d record replay checks failed\n", failures);
        return 1;
    }
    std::printf("record replay checks passed\n");
    return 0;
}
