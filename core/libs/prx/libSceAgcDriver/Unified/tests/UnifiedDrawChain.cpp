#include "prx/libSceAgcDriver/Graphics/include/PassHazards.hpp"
#include "prx/libSceAgcDriver/Graphics/include/State.hpp"
#include "prx/libSceAgcDriver/Unified/include/DrawChain.hpp"
#include "prx/libSceAgcDriver/Unified/include/DrawPacks.hpp"
#include "prx/libSceAgcDriver/Unified/include/GpuWritten.hpp"
#include "prx/libSceAgcDriver/Unified/include/RecordQueue.hpp"
#include "prx/libSceAgcDriver/Unified/include/Sleepers.hpp"
#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <memory>
#include <random>
#include <set>
#include <string>
#include <utility>
#include <vector>

using namespace AgcDriver;
using namespace AgcDriver::Unified;
using DrawChain::CheckedRanges;
using DrawChain::Level;
using DrawChain::Miss;
using DrawChain::Served;

namespace {

int failures = 0;

void Expect(bool condition, const char* what) {
    if (condition) return;
    std::fprintf(stderr, "FAIL: %s\n", what);
    ++failures;
}

constexpr std::uint64_t Page = CheckedRanges::Page;
constexpr std::uint64_t Base = 0x4000000000ull;

struct DrawParts {
    std::shared_ptr<const ShaderRecompiler::RecompileResult> vertex = std::make_shared<ShaderRecompiler::RecompileResult>();
    std::shared_ptr<const ShaderRecompiler::RecompileResult> pixel = std::make_shared<ShaderRecompiler::RecompileResult>();
    std::shared_ptr<void> pipeline = std::make_shared<int>(1);
};

Graphics::State makeState() {
    Graphics::State state;
    state.colors.push_back({Base, {1920, 1080}, VK_FORMAT_R8G8B8A8_UNORM, 1920u * 1080u * 4u, 0});
    state.renderExtent = {1920, 1080};
    state.blends.emplace_back();
    state.blends.back().colorWriteMask = 0xfu;
    return state;
}

std::unique_ptr<Resolve::ResolvedDraw> makeDraw(const DrawParts& parts, std::uint64_t submission = 7, const std::shared_ptr<void>& pipeline = {}) {
    auto draw = std::make_unique<Resolve::ResolvedDraw>();
    draw->operation.queue = 1;
    draw->operation.submission = submission;
    draw->state = std::make_shared<Graphics::State>(makeState());
    for (const auto& result : {parts.vertex, parts.pixel}) {
        auto& stage = draw->stages.emplace_back();
        stage.program.stage = draw->stages.size() == 1u ? ShaderRecompiler::ShaderStage::Vertex : ShaderRecompiler::ShaderStage::Fragment;
        stage.program.result = result;
        stage.program.words.pushConstants.resize(16);
        stage.program.words.bindings.emplace_back(0u, std::vector<std::uint32_t>(4));
    }
    Bindings::Binding binding;
    binding.count = 1;
    binding.source = Bindings::Source::Words;
    draw->layout.bindings.push_back(binding);
    auto found = std::make_unique<RecordAhead::FoundPipeline>();
    found->device = 1;
    found->hash = 2;
    found->pipeline = pipeline != nullptr ? pipeline : parts.pipeline;
    draw->aheadPipeline.Publish(std::move(found));
    return draw;
}

Resolve::ResolvedDraw keyed(const Resolve::ResolvedDraw& draw) {
    Resolve::ResolvedDraw copy = draw;
    const auto& made = *draw.aheadPipeline.Get();
    auto found = std::make_unique<RecordAhead::FoundPipeline>();
    found->device = made.device;
    found->hash = made.hash;
    found->pipeline = made.pipeline;
    found->shape = DrawChain::ShapeOf(draw);
    copy.aheadPipeline.Publish(std::move(found));
    return copy;
}

void testSameShape() {
    const DrawParts parts;
    const auto opener = makeDraw(parts);
    const auto expect = [&](Miss miss, const char* what, const auto& change) {
        const auto next = makeDraw(parts);
        change(*next);
        Expect(DrawChain::SameShape(*opener, *next) == miss, what);
        const auto byKey = DrawChain::SameKeyedShape(keyed(*opener), keyed(*next));
        Expect((byKey == Miss::None) == (miss == Miss::None), what);
        Expect((miss != Miss::Targets && miss != Miss::State && miss != Miss::Submission) || byKey == miss, what);
    };
    expect(Miss::None, "an equal draw continues the chain", [](auto&) {});
    expect(Miss::None, "other constants and buffers continue the chain", [](auto& draw) {
        draw.stages[0].program.words.pushConstants[3] = std::byte{9};
        draw.stages[1].program.words.bindings[0].second[2] = 5u;
        draw.uses.push_back({});
        draw.decodeReads.emplace_back(Base, 64u);
    });
    expect(Miss::Submission, "another submission ends the chain", [](auto& draw) { draw.operation.submission = 8; });
    expect(Miss::Submission, "another queue ends the chain", [](auto& draw) { draw.operation.queue = 2; });
    expect(Miss::Stages, "a missing stage ends the chain", [](auto& draw) { draw.stages.pop_back(); });
    expect(Miss::Stages, "an incomplete draw ends the chain", [](auto& draw) { draw.complete = false; });
    expect(Miss::Program, "another program ends the chain", [](auto& draw) { draw.stages[1].program.result = std::make_shared<ShaderRecompiler::RecompileResult>(); });
    expect(Miss::Program, "another push offset ends the chain", [](auto& draw) { draw.stages[1].program.pushOffset = 32; });
    expect(Miss::Program, "another vertex input ends the chain", [](auto& draw) { draw.stages[0].program.vertexKey = 3; });
    expect(Miss::Program, "another known buffer count ends the chain", [](auto& draw) { draw.stages[0].knownBuffers.emplace_back(); });
    expect(Miss::Images, "another image slot ends the chain", [](auto& draw) { draw.stages[1].slots.push_back(4); });
    expect(Miss::Images, "another image request ends the chain", [](auto& draw) { draw.stages[1].deferredImages.emplace_back(); });
    expect(Miss::Images, "another image descriptor ends the chain", [&](auto& draw) {
        draw.stages[0].slots.push_back(1);
        draw.stages[1].deferredImages.emplace_back().request.words[0] = 7u;
    });
    expect(Miss::Layout, "another word size ends the chain", [](auto& draw) { draw.stages[1].program.words.bindings[0].second.resize(8); });
    expect(Miss::Layout, "another binding ends the chain", [](auto& draw) { draw.layout.bindings[0].binding = 3; });
    expect(Miss::Targets, "another target ends the chain", [](auto& draw) {
        auto state = makeState();
        state.colors[0].address += 0x10000u;
        draw.state = std::make_shared<Graphics::State>(state);
    });
    expect(Miss::State, "another blend state ends the chain", [](auto& draw) {
        auto state = makeState();
        state.blends[0].blendEnable = VK_TRUE;
        draw.state = std::make_shared<Graphics::State>(state);
    });
    expect(Miss::State, "another depth write ends the chain", [](auto& draw) {
        auto state = makeState();
        state.depthWrite = !state.depthWrite;
        draw.state = std::make_shared<Graphics::State>(state);
    });
    const auto otherPipeline = makeDraw(parts, 7, std::make_shared<int>(2));
    Expect(DrawChain::SameShape(*opener, *otherPipeline) == Miss::Pipeline, "another pipeline ends the chain");
    const Resolve::ResolvedDraw copied = *makeDraw(parts);
    Expect(DrawChain::SameShape(*opener, copied) == Miss::Pipeline, "a draw whose pipeline is not found yet ends the chain");
    Expect(DrawChain::SameKeyedShape(keyed(*opener), copied) == Miss::Pipeline, "a draw without a key ends the chain");
    Expect(DrawChain::SameKeyedShape(keyed(*opener), keyed(*otherPipeline)) == Miss::Pipeline, "another pipeline ends the chain with equal keys");
}

Served servedAt(std::uint64_t address, std::uint64_t handle = 5) {
    return {address + 0x100000000ull, handle, address - Base};
}

void testRangeLevels() {
    CheckedRanges ranges;
    Expect(!ranges.Holds(Base, 16, Level::Ordered), "nothing is checked at first");
    ranges.Add(Base + 100, 16, Level::Ordered);
    Expect(ranges.Holds(Base, Page, Level::Ordered) && !ranges.Holds(Base, 16, Level::Current), "a lower level does not serve a higher one");
    ranges.Add(Base, 16, Level::Current);
    Expect(ranges.Holds(Base, 16, Level::Current) && ranges.Holds(Base, 16, Level::Ordered), "a higher level serves a lower one");
    ranges.Add(Base, Page, Level::Served, servedAt(Base));
    ranges.Add(Base, 16, Level::Ordered);
    Served at;
    Expect(ranges.Find(Base + 40, 8, at) && at == servedAt(Base + 40), "a lower check keeps the page's place");
    Expect(!ranges.Holds(Base + Page - 4, 8, Level::Ordered), "a range past the checked page is not checked");
    ranges.Clear();
    Expect(!ranges.Holds(Base, 16, Level::Ordered) && !ranges.Find(Base, 16, at), "clearing drops every page");
}

void testServedPlaces() {
    CheckedRanges ranges;
    Served at;
    ranges.Add(Base, Page, Level::Served, servedAt(Base));
    ranges.Add(Base + Page, Page, Level::Served, servedAt(Base + Page));
    Expect(ranges.Find(Base + Page - 8, 16, at) && at == servedAt(Base + Page - 8), "pages of one buffer serve a range across them");
    ranges.Add(Base + 2 * Page, Page, Level::Served, servedAt(Base + 2 * Page, 6));
    Expect(!ranges.Find(Base + 2 * Page - 8, 16, at), "pages of two buffers do not");
    Expect(ranges.Holds(Base + 2 * Page - 8, 16, Level::Served), "they still count as checked");
    const auto large = Base + 0x1000000;
    ranges.Add(large + 64, 64 * Page, Level::Served, servedAt(large + 64));
    Expect(ranges.Find(large + 9 * Page + 12, 20 * Page, at) && at == servedAt(large + 9 * Page + 12), "a large range serves its parts");
    ranges.Add(large + 65 * Page, 64 * Page, Level::Served, servedAt(large + 65 * Page));
    Expect(ranges.Find(large + 60 * Page, 20 * Page, at) && at == servedAt(large + 60 * Page), "touching large ranges of one buffer merge");
    ranges.Add(large + 129 * Page, 64 * Page, Level::Served, servedAt(large + 129 * Page, 6));
    Expect(!ranges.Find(large + 120 * Page, 20 * Page, at), "touching large ranges of two buffers do not");
    ranges.Add(large - 64 * Page, 64 * Page, Level::Served, servedAt(large - 64 * Page));
    Expect(ranges.Find(large - 32 * Page, 64 * Page, at) && at == servedAt(large - 32 * Page), "a large range merges towards the front");
}

void testSeenPlaces() {
    CheckedRanges ranges;
    Expect(!ranges.Seen(Base, 248), "nothing is seen at first");
    ranges.Add(Base + 100, 16, Level::Ordered);
    Expect(ranges.Seen(Base + Page - 8, 8) && !ranges.Seen(Base + Page, 248), "a checked page is seen whole, the next one is not");
    ranges.See(Base + 9 * Page, 16);
    Expect(ranges.Seen(Base + 9 * Page + 64, 248) && !ranges.Holds(Base + 9 * Page, 16, Level::Ordered), "a page that was only looked at is seen, not checked");
    const auto many = 3u * CheckedRanges::Slots;
    for (std::uint64_t page = 0; page < many; ++page) ranges.Add(Base + (100 + page) * Page, 8, Level::Ordered);
    const auto large = Base + 0x100000000ull;
    const auto spans = 2u * CheckedRanges::LargeSpans;
    for (std::uint64_t span = 0; span < spans; ++span) ranges.Add(large + span * 0x1000000, 300 * Page, Level::Ordered);
    bool all = true;
    for (std::uint64_t page = 0; page < many; ++page) all = all && ranges.Seen(Base + (100 + page) * Page + 64, 8);
    for (std::uint64_t span = 0; span < spans; ++span) all = all && ranges.Seen(large + span * 0x1000000 + 299 * Page, 8);
    Expect(all, "a range stays seen after others took its place");
    ranges.Remove(Base + 100, 16);
    Expect(ranges.Seen(Base, 8), "a removed range was still read");
    ranges.Clear();
    Expect(!ranges.Seen(Base, 64 * Page) && !ranges.Seen(large, 300 * Page), "clearing forgets what was seen");
    for (std::uint64_t span = 0; span <= CheckedRanges::WideSpans; ++span) ranges.See(large + span * 0x1000000, 300 * Page);
    Expect(ranges.Seen(Base, 8), "with too many wide ranges everything counts as seen");
}

void testUnchecked() {
    CheckedRanges ranges;
    const auto large = Base + 0x2000000;
    ranges.Add(large, 64 * Page, Level::Current);
    using Range = std::pair<std::uint64_t, std::uint64_t>;
    Expect(ranges.Unchecked(large + 10, 20, Level::Current) == Range(large + Page, 0) || ranges.Unchecked(large + 10, 20, Level::Current).second == 0u, "a checked range has nothing left");
    Expect(ranges.Unchecked(large, 80 * Page, Level::Ordered) == Range(large + 64 * Page, 16 * Page), "the checked front is cut off");
    Expect(ranges.Unchecked(large - 16 * Page, 40 * Page, Level::Current) == Range(large - 16 * Page, 16 * Page), "the checked end is cut off");
    Expect(ranges.Unchecked(large, 80 * Page, Level::Served) == Range(large, 80 * Page), "a lower level cuts nothing off");
    Expect(ranges.Unchecked(large - 16 * Page + 5, 96 * Page, Level::Current) == Range(large - 16 * Page, 97 * Page), "a hole in the middle stays in the range");
}

void testRangesAgainstPages() {
    std::mt19937 random(20261226);
    const auto pick = [&](std::uint32_t bound) { return static_cast<std::uint64_t>(random() % bound); };
    for (int round = 0; round < 200; ++round) {
        CheckedRanges ranges;
        std::set<std::uint64_t> checked;
        for (int step = 0; step < 200; ++step) {
            const auto address = Base + pick(400 * 4096);
            const auto bytes = 1 + (pick(3) == 0 ? pick(60 * 4096) : pick(3 * 4096));
            const auto first = address & ~(Page - 1);
            const auto last = (address + bytes + Page - 1) & ~(Page - 1);
            bool all = true;
            for (auto page = first; page < last; page += Page) all = all && checked.contains(page);
            Served at;
            const bool held = ranges.Find(address, bytes, at);
            if (held && (!all || at != servedAt(address))) {
                Expect(false, "a found range was checked and has its own place");
                return;
            }
            if (ranges.Holds(address, bytes, Level::Current) && !all) {
                Expect(false, "a held range was checked");
                return;
            }
            const auto [from, size] = ranges.Unchecked(address, bytes, Level::Served);
            for (auto page = first; page < last; page += Page) {
                if ((page < from || page >= from + size) && !checked.contains(page)) {
                    Expect(false, "every page left out of the unchecked part was checked");
                    return;
                }
            }
            if (held || size == 0u) continue;
            ranges.Add(from, size, Level::Served, servedAt(from));
            for (auto page = from; page < from + size; page += Page) checked.insert(page);
        }
    }
}

void testRemovedRanges() {
    CheckedRanges ranges;
    ranges.Add(Base, 3u * Page, Level::Ordered);
    ranges.Add(Base + 64u * Page, 16u * Page, Level::Ordered);
    ranges.Add(Base + 128u * Page, 16u * Page, Level::Ordered);
    ranges.Remove(Base + Page + 8u, 4u);
    Expect(ranges.Holds(Base, 16u, Level::Ordered) && !ranges.Holds(Base + Page, 16u, Level::Ordered) && ranges.Holds(Base + 2u * Page, 16u, Level::Ordered), "only the written page is checked again");
    ranges.Remove(Base + 70u * Page, 4u);
    Expect(!ranges.Holds(Base + 66u * Page, 16u, Level::Ordered) && ranges.Holds(Base + 130u * Page, 16u, Level::Ordered), "a large span goes as a whole, the next one stays");
    ranges.Remove(Base, static_cast<std::uint64_t>(CheckedRanges::Slots) * Page);
    Expect(!ranges.Holds(Base, 16u, Level::Ordered) && !ranges.Holds(Base + 130u * Page, 16u, Level::Ordered), "a write as wide as the memo drops everything");
}

void testHazardsHoldWrites() {
    Graphics::PassHazards hazards;
    const std::vector<std::pair<std::uint64_t, std::uint64_t>> range{{Base, Base + 16}};
    Expect(!hazards.HoldsWrites(), "an empty pass holds no writes");
    hazards.Add({range, {}, {}, {}});
    Expect(!hazards.HoldsWrites(), "reads are no writes");
    hazards.Add({{}, range, {}, {}});
    Expect(hazards.HoldsWrites(), "a guest write is held");
    hazards.Clear();
    Graphics::PassAccess unknown;
    unknown.anyWrites = true;
    hazards.Add(unknown);
    Expect(hazards.HoldsWrites(), "an unknown write is held");
}

void testSamePass() {
    const auto check = [](Miss expected, const char* what, const auto& change) {
        auto open = makeState();
        auto next = makeState();
        change(open, next);
        Expect(DrawChain::SamePass(open, next) == expected, what);
        open.passShape.number = DrawChain::PassShapeOf(open);
        next.passShape.number = DrawChain::PassShapeOf(next);
        const bool sameTargets = expected == Miss::None || open.depthWrite != next.depthWrite;
        Expect(open.passShape.number != 0u && (open.passShape.number == next.passShape.number) == sameTargets && DrawChain::SamePass(open, next) == expected, what);
        auto moved = open;
        const bool forgets = moved.passShape.number == 0u;
        moved = open;
        Expect(forgets && moved.passShape.number == 0u, "a copy of a state has no number of its own yet");
    };
    check(Miss::None, "a draw with the pass state of an open setup joins its pass", [](auto&, auto&) {});
    check(Miss::None, "another blend joins the pass", [](auto&, auto& next) {
        if (!next.blends.empty()) next.blends.front().blendEnable = next.blends.front().blendEnable == VK_FALSE ? VK_TRUE : VK_FALSE;
    });
    check(Miss::Targets, "another extent does not join", [](auto&, auto& next) { next.renderExtent.width += 1u; });
    check(Miss::Targets, "another number of blends does not join", [](auto&, auto& next) { next.blends.emplace_back(); });
    check(Miss::State, "another sample count does not join", [](auto&, auto& next) { next.samples = static_cast<decltype(next.samples)>(next.samples + 1); });
    check(Miss::State, "another rasterizer discard does not join", [](auto&, auto& next) { next.rasterizerDiscard = !next.rasterizerDiscard; });
    check(Miss::None, "a draw that only tests depth joins a pass that writes it", [](auto& open, auto& next) {
        open.depth.emplace();
        next.depth.emplace();
        open.depthWrite = true;
        next.depthWrite = false;
    });
    check(Miss::State, "a draw that writes depth does not join a pass that only tests it", [](auto& open, auto& next) {
        open.depth.emplace();
        next.depth.emplace();
        open.depthWrite = false;
        next.depthWrite = true;
    });
}

void testStagesOfTheShortPath() {
    const auto takes = [](const auto& change) {
        Graphics::State state;
        change(state);
        return DrawChain::PlainStages(state);
    };
    Expect(takes([](auto&) {}), "a draw with a vertex and a pixel stage takes the short path");
    Expect(takes([](auto& state) { state.stages.tessellation.emplace(); }), "a tessellated draw takes it");
    Expect(takes([](auto& state) { state.stages.mesh.emplace(); }), "a mesh draw takes it");
    Expect(!takes([](auto& state) {
        state.stages.mesh.emplace();
        state.stages.tessellationGeometry.emplace();
    }), "a mesh draw after a tessellation does not");
    Expect(!takes([](auto& state) {
        state.stages.tessellation.emplace();
        state.stages.tessellationGeometry.emplace();
    }), "a tessellated draw with a geometry stage does not");
    Expect(!takes([](auto& state) { state.tessellationCapture = std::make_shared<Graphics::TessellationCapture>(); }), "a draw whose tessellation is captured does not");
}

void testMeshDrawsOfTheShortPath() {
    Graphics::State state;
    Pm4::DrawParameters parameters{};
    Expect(DrawChain::MeshFits(state, parameters), "a draw without a mesh shader is not asked about it");
    auto& mesh = state.stages.mesh.emplace();
    mesh.inputPrimitive = 4u;
    parameters.indexed = true;
    parameters.indexCount = 3u;
    parameters.instanceCount = 1u;
    state.primitiveRestart = true;
    Expect(DrawChain::MeshInputSize(mesh) == 3u && DrawChain::MeshInputStep(mesh) == 3u && DrawChain::MeshFits(state, parameters) && !DrawChain::MeshRestarts(state, parameters), "a triangle list fits and needs no table of its restarts");
    parameters.indexCount = 2u;
    Expect(!DrawChain::MeshFits(state, parameters), "a draw without a whole primitive does not");
    parameters.indexCount = 4u;
    parameters.instanceCount = 0u;
    Expect(!DrawChain::MeshFits(state, parameters), "nor one without an instance");
    parameters.instanceCount = 2u;
    mesh.inputPrimitive = 6u;
    Expect(DrawChain::MeshInputStep(mesh) == 1u && DrawChain::MeshFits(state, parameters) && DrawChain::MeshRestarts(state, parameters), "a strip that restarts fits and needs its table");
    parameters.indexed = false;
    Expect(DrawChain::MeshFits(state, parameters) && !DrawChain::MeshRestarts(state, parameters), "a strip without indices needs none");
    parameters.indirect.emplace();
    Expect(!DrawChain::MeshFits(state, parameters), "indirect mesh arguments are resolved on the normal path");
}

void testCopiedRanges() {
    DrawChain::CopiedRanges copied;
    copied.Add(Base + 64u, 256u, 0x1000u);
    Expect(copied.Find(Base + 64u, 256u) == 0x1000u, "a copy is found again");
    Expect(copied.Find(Base + 64u, 128u) == 0u && copied.Find(Base + 128u, 256u) == 0u, "another range is not that copy");
    copied.AddPlain(Base, 2u * Page);
    Expect(copied.Plain(Base + Page - 16u, 32u) && copied.Plain(Base, 2u * Page), "checked pages stay checked");
    Expect(!copied.Plain(Base + 2u * Page - 16u, 32u) && !copied.Plain(Base, 0u), "a page beside them is not checked");
    copied.Clear();
    Expect(copied.Find(Base + 64u, 256u) == 0u && !copied.Plain(Base, 16u), "a new scope knows neither");
}

void testPageIndex() {
    DrawChain::PageIndex index;
    Expect(index.Find(Base) == DrawChain::PageIndex::None, "an empty index knows no page");
    index.Add(Base, 3u);
    index.Add(Base + Page, 4u);
    Expect(index.Find(Base) == 3u && index.Find(Base + Page) == 4u, "pages are found with their range");
    Expect(index.Find(Base + 2u * Page) == DrawChain::PageIndex::None, "a page beside them is not");
    index.Clear();
    Expect(index.Find(Base) == DrawChain::PageIndex::None, "a new draw starts empty");
}

void testSortedReads() {
    std::mt19937 random(7u);
    bool same = true;
    for (int round = 0; round < 4000; ++round) {
        const std::size_t kept = random() % 40u;
        const std::size_t added = random() % 24u;
        std::vector<std::pair<std::uint64_t, std::uint64_t>> reads;
        for (std::size_t index = 0; index < kept; ++index) reads.emplace_back(Base + (random() % 64u) * Page, 1u + random() % 3u);
        if (round % 3 != 0) std::sort(reads.begin(), reads.end());
        for (std::size_t index = 0; index < added; ++index) reads.emplace_back(Base + (random() % 64u) * Page, 1u + random() % 3u);
        auto expected = reads;
        std::sort(expected.begin(), expected.end());
        expected.erase(std::unique(expected.begin(), expected.end()), expected.end());
        DrawChain::SortReads(reads, round % 5 == 0 ? kept + 8u : kept);
        same = same && reads == expected;
    }
    Expect(same, "reads added to a sorted list come out as a full sort leaves them");
}

void testReadPages() {
    std::mt19937 random(11u);
    bool covers = true;
    bool within = true;
    bool small = true;
    bool once = true;
    for (int round = 0; round < 2000; ++round) {
        Resolve::ResolvedDraw draw;
        std::set<std::uint64_t> decoded;
        std::set<std::uint64_t> other;
        const auto add = [](std::set<std::uint64_t>& pages, std::uint64_t address, std::uint64_t bytes) {
            for (auto page = address & ~(Page - 1u); page < address + bytes; page += Page) pages.insert(page);
        };
        const auto place = [&] { return Base + (random() % 200u) * Page / 2u + random() % 64u; };
        for (std::size_t index = random() % 30u; index != 0u; --index) {
            const auto address = place();
            const std::uint64_t bytes = 1u + random() % (index % 7u == 0u ? 40u * Page : 200u);
            draw.decodeReads.emplace_back(address, bytes);
            draw.uses.push_back({address, bytes, false});
            add(decoded, address, bytes);
        }
        for (std::size_t index = random() % 10u; index != 0u; --index) {
            const auto address = place();
            const std::uint64_t bytes = 1u + random() % (3u * Page);
            draw.uses.push_back({address, bytes, false});
            add(other, address, bytes);
        }
        const bool writes = round % 4 == 0;
        if (writes) draw.uses.push_back({Base + 900u * Page, 16u, true});
        draw.targetBegin = draw.uses.size();
        draw.uses.push_back({Base + 1000u * Page, Page, true});
        draw.targetEnd = draw.imageBegin = draw.uses.size();
        draw.uses.push_back({Base + 1100u * Page, Page, false});
        DrawChain::CollectReadPages(draw);
        const auto& read = draw.readPages;
        std::set<std::uint64_t> heldDecode;
        std::set<std::uint64_t> held;
        const auto collect = [&](const auto& pieces, std::set<std::uint64_t>& pages) {
            for (const auto& [first, bytes] : pieces) {
                small = small && first % Page == 0u && bytes % Page == 0u && bytes != 0u && (bytes <= CheckedRanges::SmallPages * Page || bytes > 4u * CheckedRanges::SmallPages * Page);
                const auto before = pages.size();
                add(pages, first, bytes);
                once = once && pages.size() == before + bytes / Page;
            }
        };
        collect(read.decode, heldDecode);
        collect(read.others, held);
        covers = covers && read.prepared && read.writes == writes && heldDecode == decoded && std::ranges::none_of(held, [&](std::uint64_t page) { return decoded.contains(page); });
        held.insert(heldDecode.begin(), heldDecode.end());
        auto all = other;
        all.insert(decoded.begin(), decoded.end());
        within = within && held == all;
    }
    Expect(covers, "the pages of a draw's decode reads are listed exactly, and a written buffer is told apart");
    Expect(within, "every page a draw reads is in one of its lists, and no other page is");
    Expect(small && once, "the lists hold whole pages once, in pieces a page lookup can answer");
}

void testPointersIntoSleepingMemory() {
    constexpr std::uint64_t Asleep = Base;
    constexpr std::uint64_t Awake = Base + HalfRegionBytes;
    PageTable pages;
    std::vector<ProtectionChange> changes;
    const PageTable::WriteCheck changed = [](std::uint64_t, bool) { return true; };
    pages.SetSleeping(true, {.restlessFrames = 512, .wokenFrames = 64, .worthwhilePages = 0, .afterWrites = 3});
    static_cast<void>(pages.Register(Asleep, 2u * PageBytes));
    static_cast<void>(pages.Register(Awake, PageBytes));
    static_cast<void>(pages.ConsumeDirty(changes, changed));
    const auto frames = [&](std::initializer_list<std::uint64_t> addresses) {
        for (std::uint32_t frame = 0; frame < PageTable::UnreadFrames * 3u; ++frame) {
            pages.AdvanceFrame();
            for (const auto address : addresses) {
                changes.clear();
                if (pages.StateOf(address) == PageState::CpuClean) static_cast<void>(pages.HandleWrite(address, changes));
            }
            changes.clear();
            static_cast<void>(pages.ConsumeDirty(changes, changed));
        }
    };
    const auto first = pages.SleepChanges();
    frames({Asleep});
    const auto second = pages.SleepChanges();
    Expect(pages.SleepingIn(Asleep, PageBytes) && second != first, "a page that falls asleep is counted");
    frames({Asleep, Asleep + PageBytes});
    Expect(pages.SleepingIn(Asleep + PageBytes, PageBytes) && pages.SleepChanges() != second, "a second page of the same 2 MiB is counted as well");
    const auto settled = pages.SleepChanges();
    pages.AdvanceFrame();
    Expect(pages.SleepChanges() == settled, "nothing is counted while nothing falls asleep");
    GpuWritten written;
    Sleepers::PointerSearch search;
    Sleepers::Reads left;
    const auto none = [&](const Resolve::ResolvedDraw& draw) { return Sleepers::PointsToNone(pages, written, draw, search, left); };
    const auto drawWith = [](std::uint64_t pointer) {
        Resolve::ResolvedDraw draw;
        draw.stages.resize(1u);
        const auto capture = std::make_shared<ShaderRecompiler::ResourceCapture>();
        capture->snapshot.userData = {7u, static_cast<std::uint32_t>(pointer), static_cast<std::uint32_t>(pointer >> 32u), 9u};
        draw.stages.front().program.capture = capture;
        return draw;
    };
    Expect(none(drawWith(Awake + 0x1234u)), "a pointer to memory that is awake finds nothing");
    Expect(!none(drawWith(Asleep + 0x81234u)), "a pointer beside sleeping memory is found");
    auto described = drawWith(Asleep + 0x81230u);
    described.stages.front().knownBuffers.resize(1u);
    described.stages.front().knownBuffers.front().address = Asleep + 0x81230u;
    described.stages.front().knownBuffers.front().bytes = 64u;
    Expect(none(described), "the start of a buffer with a known size does not count as a pointer");
    std::vector<std::uint32_t> memory(700u, 3u);
    const auto store = [&](std::size_t word, std::uint64_t pointer) {
        memory[word] = static_cast<std::uint32_t>(pointer);
        memory[word + 1u] = static_cast<std::uint32_t>(pointer >> 32u);
    };
    auto reads = drawWith(Awake);
    reads.decodeReads.emplace_back(reinterpret_cast<std::uint64_t>(memory.data()), memory.size() * sizeof(memory.front()));
    bool everyPlace = none(reads);
    for (std::size_t word = 0; word + 1u < memory.size(); ++word) {
        store(word, Asleep + 0x4000u);
        everyPlace = everyPlace && !none(reads);
        memory[word] = memory[word + 1u] = 3u;
    }
    Expect(everyPlace, "a pointer in memory the operation reads is found at every place");
    Expect(left.empty(), "nothing is left to the recorder while the card has no results");
    written.Note(reads.decodeReads.front().first, 16u, 1u);
    Expect(none(reads) && left == Sleepers::Reads{reads.decodeReads.front()}, "memory the card still has results for is left to the recorder");
    auto many = reads;
    many.decodeReads.resize(Resolve::AwakeAnswer::MostLeft + 1u, many.decodeReads.front());
    Expect(!none(many), "many such reads leave the whole operation to the recorder");
    written.Discard(reads.decodeReads.front().first, 16u);
    reads.decodeReads.front().second = Sleepers::MostScannedBytes + 1u;
    Expect(!none(reads), "more memory than the search looks at is left to the recorder");
    const Sleepers::Reads handed{{Asleep, 16u}, {Awake, 32u}};
    reads.awake.Keep(settled, handed);
    const auto copy = reads;
    Expect(reads.awake.HoldsAt(settled) && std::ranges::equal(reads.awake.Left(), handed) && !copy.awake.HoldsAt(settled), "a copy of a record starts without the builder's answer");
    reads.Renew({}, 1u);
    Expect(!reads.awake.HoldsAt(settled) && reads.sleepersAsked == nullptr, "a record that is filled again starts without the builder's answer");
}

void testUpcomingDrawsAreNamed() {
    Loop::RecordQueue queue;
    constexpr std::uint64_t Count = 40;
    constexpr std::uint64_t PackDraws = 7;
    std::vector<const Resolve::ResolvedDraw*> pushed;
    std::vector<std::shared_ptr<DrawPacks::Pack>> packs;
    for (std::uint64_t index = 0; index < Count; ++index) {
        Loop::Item item;
        if (index % PackDraws == 0u) packs.push_back(std::make_shared<DrawPacks::Pack>());
        packs.back()->draws[index % PackDraws].readsEnd = 20u;
        packs.back()->ready.store(static_cast<std::uint32_t>(index % PackDraws) + 1u, std::memory_order_release);
        item.pack = packs.back();
        item.packDraw = static_cast<std::uint32_t>(index % PackDraws);
        item.operation.kind = OpKind::Draw;
        item.operation.sequence = index;
        if (index % 3u != 0u) {
            Resolve::ResolvedDraw draw;
            draw.stages.resize(2);
            draw.stages[1].knownBuffers.resize(static_cast<std::size_t>(index));
            draw.stages[1].slots.resize(static_cast<std::size_t>(index) * 40u);
            Touches::Collect(draw);
            item.resolved = std::make_shared<const Resolve::ResolvedDraw>(std::move(draw));
        }
        pushed.push_back(item.resolved.get());
        queue.Push(std::move(item));
    }
    bool named = true;
    bool listed = true;
    for (std::uint64_t index = 0; index < Count; ++index) {
        Touches::Upcoming upcoming;
        const auto item = queue.TryPop(&upcoming);
        const auto at = [&](std::uint64_t ahead) { return index + ahead < Count ? pushed[index + ahead] : nullptr; };
        named = named && item.has_value() && item->operation.sequence == index && item->resolved.get() == pushed[index] && upcoming.draw == at(4u) && upcoming.listed == at(2u) && (upcoming.item != nullptr) == (index + 6u < Count);
        const auto beginning = [&](std::uint64_t ahead) { return index + ahead < Count && (index + ahead) % PackDraws == 0u ? packs[static_cast<std::size_t>((index + ahead) / PackDraws)].get() : nullptr; };
        named = named && upcoming.pack == beginning(5u) && upcoming.asked == beginning(3u);
        Touches::Prefetch(upcoming);
        if (!named || item->resolved == nullptr) continue;
        const auto lines = item->resolved->touches.Lines();
        const auto first = reinterpret_cast<std::uintptr_t>(item->resolved->stages.data()) & ~(Touches::List::Line - 1u);
        listed = listed && !lines.empty() && lines.size() <= Touches::List::Limit && lines.front() == first && item->resolved.use_count() == 1;
    }
    Expect(named, "a pop names the operations that follow and leaves their order alone");
    Expect(listed, "a draw's list survives the move into its shared place");
}

void testTouchedLines() {
    Touches::List list;
    list.Add(0u, 64u, 256u);
    list.Add(0x1000u, 0u, 256u);
    Expect(list.Lines().empty(), "nothing is listed for an empty range");
    list.Add(0x1030u, 0x20u, 256u);
    list.Add(0x1050u, 8u, 256u);
    Expect(list.Lines().size() == 2u && list.Lines()[0] == 0x1000u && list.Lines()[1] == 0x1040u, "a range names each line once");
    list.Add(0x2000u, 0x10000u, 256u);
    Expect(list.Lines().size() == 6u, "a long range names its first lines");
    for (std::uint64_t index = 0; index < 200u; ++index) list.Add(0x100000u + index * 128u, 1u, 256u);
    Expect(list.Lines().size() == Touches::List::Limit, "a list is bounded");
}

void testModeAndLine() {
    using DrawChain::Mode;
    Expect(DrawChain::ModeOf(nullptr) == Mode::On && DrawChain::ModeOf("") == Mode::On && DrawChain::ModeOf("1") == Mode::On, "the chain is on by default");
    Expect(DrawChain::ModeOf("0") == Mode::Off && DrawChain::ModeOf("compare") == Mode::Compare, "the switch turns it off or compares");
    Expect(DrawChain::ModeOf("compare:64") == Mode::Compare && DrawChain::CompareEveryOf("compare:64") == 64u && DrawChain::CompareEveryOf("compare") == 1u && DrawChain::CompareEveryOf(nullptr) == 1u, "compare takes every nth draw when asked");
    Expect(DrawChain::HeldOf(nullptr) == 256u && DrawChain::HeldOf("") == 256u && DrawChain::HeldOf("1") == 1u, "two hundred fifty-six chains are kept unless the switch says one");
    Expect(DrawChain::HeldOf("0") == 1u && DrawChain::HeldOf("900") == DrawChain::MaxHeld, "the number of kept chains stays in range");
    for (std::size_t index = 1; index < static_cast<std::size_t>(Miss::Count); ++index) Expect(DrawChain::MissName(static_cast<Miss>(index)) != "?", "every miss has a name");
    for (std::size_t index = 1; index < static_cast<std::size_t>(DrawChain::Refusal::Count); ++index) Expect(DrawChain::RefusalName(static_cast<DrawChain::Refusal>(index)) != "?", "every refusal has a name");
    DrawChain::Counts before;
    before.chained = 10;
    auto now = before;
    now.chained = 14;
    now.nanoseconds = 8000;
    now.misses[static_cast<std::size_t>(Miss::Ghosts)] = 3;
    const auto line = DrawChain::Line(now, before);
    Expect(line.starts_with("[recode-draw-chain] 4 draws on a chain (2.00 us each)"), "the line counts since the last one");
    Expect(line.find("write-back pending 3") != std::string::npos && line.find("compared") == std::string::npos, "the line lists misses and leaves out an unused comparison");
}

}

void testOnlyHarmlessRefusalsLeaveTheSetups() {
    using DrawChain::Refusal;
    for (std::size_t index = 0; index < static_cast<std::size_t>(Refusal::Count); ++index) {
        const auto refusal = static_cast<Refusal>(index);
        const bool leaves = refusal == Refusal::Shape || refusal == Refusal::Pipeline || refusal == Refusal::GpuImages;
        Expect(DrawChain::LeavesSetups(refusal) == leaves, "a draw that wrote, noted memory or began a pass of its own closes the setups of the pass");
    }
}

int main() {
    testOnlyHarmlessRefusalsLeaveTheSetups();
    testSameShape();
    testStagesOfTheShortPath();
    testMeshDrawsOfTheShortPath();
    testRangeLevels();
    testServedPlaces();
    testSeenPlaces();
    testUnchecked();
    testRangesAgainstPages();
    testHazardsHoldWrites();
    testRemovedRanges();
    testSamePass();
    testCopiedRanges();
    testPageIndex();
    testSortedReads();
    testReadPages();
    testPointersIntoSleepingMemory();
    testUpcomingDrawsAreNamed();
    testTouchedLines();
    testModeAndLine();
    if (failures != 0) {
        std::fprintf(stderr, "%d failure(s)\n", failures);
        return 1;
    }
    std::printf("unified draw chain tests passed\n");
    return 0;
}
