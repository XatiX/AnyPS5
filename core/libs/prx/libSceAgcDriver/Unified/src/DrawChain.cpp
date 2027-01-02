#include "prx/libSceAgcDriver/Unified/include/DrawChain.hpp"
#include "prx/libSceAgcDriver/Unified/include/FastLock.hpp"
#include "prx/libSceAgcDriver/Graphics/include/State.hpp"
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <mutex>
#include <unordered_map>
#include <vector>

namespace AgcDriver::Unified::DrawChain {

namespace {

bool sameBindings(const Bindings::Layout& left, const Bindings::Layout& right) {
    if (left.split != right.split || left.bindings.size() != right.bindings.size()) return false;
    for (std::size_t index = 0; index < left.bindings.size(); ++index) {
        const auto& a = left.bindings[index];
        const auto& b = right.bindings[index];
        if (a.set != b.set || a.binding != b.binding || a.count != b.count || a.stages != b.stages || a.stage != b.stage || a.index != b.index || a.source != b.source) return false;
    }
    return true;
}

bool sameImages(const std::vector<Heap::DeferredImage>& left, const std::vector<Heap::DeferredImage>& right) {
    if (left.size() != right.size()) return false;
    for (std::size_t index = 0; index < left.size(); ++index) {
        const auto& a = left[index];
        const auto& b = right[index];
        if (a.index != b.index || a.request.kind != b.request.kind || a.request.flags != b.request.flags || a.request.resource != b.request.resource || a.request.words != b.request.words) return false;
    }
    return true;
}

bool sameWordShape(const ShaderRecompiler::TemplateWords& left, const ShaderRecompiler::TemplateWords& right) {
    if (left.pushConstants.size() != right.pushConstants.size() || left.bindings.size() != right.bindings.size()) return false;
    for (std::size_t index = 0; index < left.bindings.size(); ++index) {
        if (left.bindings[index].first != right.bindings[index].first || left.bindings[index].second.size() != right.bindings[index].second.size()) return false;
    }
    return true;
}

bool sameFace(const VkStencilOpState& left, const VkStencilOpState& right) {
    return left.failOp == right.failOp && left.passOp == right.passOp && left.depthFailOp == right.depthFailOp && left.compareOp == right.compareOp && left.writeMask == right.writeMask;
}

bool sameBlend(const VkPipelineColorBlendAttachmentState& left, const VkPipelineColorBlendAttachmentState& right) {
    return left.blendEnable == right.blendEnable && left.srcColorBlendFactor == right.srcColorBlendFactor && left.dstColorBlendFactor == right.dstColorBlendFactor && left.colorBlendOp == right.colorBlendOp && left.srcAlphaBlendFactor == right.srcAlphaBlendFactor && left.dstAlphaBlendFactor == right.dstAlphaBlendFactor && left.alphaBlendOp == right.alphaBlendOp && left.colorWriteMask == right.colorWriteMask;
}

bool sameTargets(const Graphics::State& left, const Graphics::State& right) {
    return left.colors.size() == right.colors.size() && left.depth.has_value() == right.depth.has_value() && (!left.depth.has_value() || *left.depth == *right.depth) && std::equal(left.colors.begin(), left.colors.end(), right.colors.begin());
}

bool sameNumber(const Graphics::State& left, const Graphics::State& right) {
    return left.passShape.number != 0u && left.passShape.number == right.passShape.number;
}

bool sameExtent(const Graphics::State& left, const Graphics::State& right) {
    return left.renderExtent.width == right.renderExtent.width && left.renderExtent.height == right.renderExtent.height && left.renderLayers == right.renderLayers;
}

bool sameSamples(const Graphics::State& left, const Graphics::State& right) {
    return left.samples == right.samples && left.mergedCoverage == right.mergedCoverage && left.truncatedCoverage == right.truncatedCoverage &&
        left.customSampleLocations == right.customSampleLocations && left.sampleLocationGrid == right.sampleLocationGrid && left.sampleLocations == right.sampleLocations &&
        left.provokingVertexMode == right.provokingVertexMode && left.rasterizerDiscard == right.rasterizerDiscard;
}

bool samePassState(const Graphics::State& left, const Graphics::State& right) {
    return left.renderExtent.width == right.renderExtent.width && left.renderExtent.height == right.renderExtent.height && left.renderLayers == right.renderLayers &&
        left.depthWrite == right.depthWrite && left.stencilTest == right.stencilTest && sameFace(left.stencilFront, right.stencilFront) && sameFace(left.stencilBack, right.stencilBack) &&
        left.samples == right.samples && left.mergedCoverage == right.mergedCoverage && left.truncatedCoverage == right.truncatedCoverage &&
        left.customSampleLocations == right.customSampleLocations && left.sampleLocationGrid == right.sampleLocationGrid && left.sampleLocations == right.sampleLocations &&
        left.provokingVertexMode == right.provokingVertexMode && left.rasterizerDiscard == right.rasterizerDiscard && left.primitiveRestart == right.primitiveRestart &&
        std::equal(left.blends.begin(), left.blends.end(), right.blends.begin(), right.blends.end(), sameBlend);
}

bool writesDepth(const Graphics::State& state) {
    const auto keeps = [](const VkStencilOpState& face) {
        return face.writeMask == 0u || (face.failOp == VK_STENCIL_OP_KEEP && face.passOp == VK_STENCIL_OP_KEEP && face.depthFailOp == VK_STENCIL_OP_KEEP);
    };
    return state.depth.has_value() && (state.depthWrite || (state.stencilTest && (!keeps(state.stencilFront) || !keeps(state.stencilBack))));
}

Miss samePipeline(const RecordAhead::PipelineSlot& left, const RecordAhead::PipelineSlot& right) {
    const auto* a = left.Get();
    const auto* b = right.Get();
    if (a == nullptr || b == nullptr) return Miss::Pipeline;
    if (a->device != b->device || a->heap != b->heap || a->hash != b->hash || a->mainLayout != b->mainLayout || a->fragmentLayout != b->fragmentLayout) return Miss::Pipeline;
    return a->pipeline.owner_before(b->pipeline) || b->pipeline.owner_before(a->pipeline) ? Miss::Pipeline : Miss::None;
}

Miss sameState(const Resolve::ResolvedDraw& opener, const Resolve::ResolvedDraw& next) {
    if (opener.state == next.state) return PlainStages(*next.state) ? Miss::None : Miss::State;
    if (!PlainStages(*next.state) || !PlainStages(*opener.state)) return Miss::State;
    if (!sameNumber(*opener.state, *next.state) && !sameTargets(*opener.state, *next.state)) return Miss::Targets;
    return samePassState(*opener.state, *next.state) ? Miss::None : Miss::State;
}

class ShapeHash {
public:
    void Add(std::uint64_t value) {
        value *= 0x9e3779b97f4a7c15ull;
        value ^= value >> 32u;
        state = (state ^ value) * 0xd6e8feb86659fd93ull;
        state ^= state >> 29u;
    }
    void Add(const void* pointer) { Add(static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(pointer))); }
    [[nodiscard]] std::uint64_t Value() const { return state != 0u ? state : 1u; }

private:
    std::uint64_t state = 0x2545f4914f6cdd1dull;
};

}

Mode ModeOf(const char* value) {
    if (value == nullptr || *value == '\0') return Mode::On;
    if (std::strcmp(value, "0") == 0) return Mode::Off;
    return std::strncmp(value, "compare", 7) == 0 ? Mode::Compare : Mode::On;
}

std::uint32_t CompareEveryOf(const char* value) {
    if (value == nullptr || std::strncmp(value, "compare:", 8) != 0) return 1u;
    return std::max<std::uint32_t>(static_cast<std::uint32_t>(std::strtoul(value + 8, nullptr, 10)), 1u);
}

std::uint32_t CompareEvery() {
    static const std::uint32_t every = CompareEveryOf(std::getenv("APS5_RECODE_DRAW_CHAIN"));
    return every;
}

std::size_t HeldOf(const char* value) {
    constexpr std::size_t Usual = 256;
    if (value == nullptr || *value == '\0') return Usual;
    return std::clamp<std::size_t>(std::strtoul(value, nullptr, 10), 1u, MaxHeld);
}

std::size_t Held() {
    static const std::size_t held = HeldOf(std::getenv("APS5_RECODE_DRAW_CHAIN_HELD"));
    return held;
}

Mode Chosen() {
    static const Mode mode = ModeOf(std::getenv("APS5_RECODE_DRAW_CHAIN"));
    return mode;
}

std::string_view MissName(Miss miss) {
    switch (miss) {
        case Miss::None: return "none";
        case Miss::NotOpen: return "not open";
        case Miss::Broken: return "other work between";
        case Miss::Submission: return "submission";
        case Miss::Stages: return "stages";
        case Miss::Program: return "program";
        case Miss::Tables: return "image table";
        case Miss::Images: return "images";
        case Miss::Layout: return "layout";
        case Miss::Pipeline: return "pipeline";
        case Miss::Targets: return "targets";
        case Miss::State: return "pass state";
        case Miss::Pass: return "pass ended";
        case Miss::Surfaces: return "surface records";
        case Miss::Depths: return "depth records";
        case Miss::Clears: return "metadata clears";
        case Miss::Residency: return "residency";
        case Miss::Queued: return "queued table work";
        case Miss::Work: return "surface work";
        case Miss::Input: return "vertex input";
        case Miss::Index: return "index input";
        case Miss::Indirect: return "indirect";
        case Miss::Known: return "known buffer";
        case Miss::KnownCopy: return "known buffer copy";
        case Miss::Written: return "write";
        case Miss::Unmapped: return "unmapped memory";
        case Miss::SmallInput: return "changed small input";
        case Miss::LiveInput: return "changed input with GPU writes";
        case Miss::Uploads: return "upload pending";
        case Miss::Stores: return "store pending";
        case Miss::Ghosts: return "write-back pending";
        case Miss::Feedback: return "reads a pass target";
        case Miss::Records: return "read under a record";
        case Miss::RingFull: return "ring full";
        case Miss::ImageNotReady: return "image not ready";
        case Miss::Set: return "descriptor set";
        case Miss::UnnamedReads: return "work before unnamed reads";
        case Miss::Failed: return "failed";
        case Miss::Count: break;
    }
    return "?";
}

std::string_view RefusalName(Refusal refusal) {
    switch (refusal) {
        case Refusal::None: return "none";
        case Refusal::Pass: return "pass";
        case Refusal::Shape: return "shape";
        case Refusal::Incomplete: return "incomplete";
        case Refusal::Bindings: return "bindings";
        case Refusal::Noted: return "memory noted";
        case Refusal::Writes: return "writes";
        case Refusal::Unattributed: return "unattributed reads";
        case Refusal::UnnamedStores: return "unattributed stores";
        case Refusal::GpuImages: return "GPU images";
        case Refusal::Forced: return "own pass";
        case Refusal::Feedback: return "feedback";
        case Refusal::Pipeline: return "pipeline";
        case Refusal::Memos: return "target memo";
        case Refusal::Diagnostics: return "diagnostics";
        case Refusal::Count: break;
    }
    return "?";
}

bool LeavesSetups(Refusal refusal) {
    return refusal == Refusal::Shape || refusal == Refusal::Pipeline || refusal == Refusal::GpuImages;
}

Miss SameShape(const Resolve::ResolvedDraw& opener, const Resolve::ResolvedDraw& next) {
    if (opener.operation.queue != next.operation.queue || opener.operation.submission != next.operation.submission) return Miss::Submission;
    if (!next.complete || next.state == nullptr || opener.state == nullptr || next.stages.empty() || next.stages.size() != opener.stages.size()) return Miss::Stages;
    for (std::size_t index = 0; index < next.stages.size(); ++index) {
        const auto& was = opener.stages[index];
        const auto& now = next.stages[index];
        if (was.program.stage != now.program.stage || was.program.result != now.program.result || was.program.variant != now.program.variant || was.program.pushOffset != now.program.pushOffset) return Miss::Program;
        if (was.program.vertexKey != now.program.vertexKey || was.program.vertexAttributes.size() != now.program.vertexAttributes.size() || was.knownBuffers.size() != now.knownBuffers.size()) return Miss::Program;
        if (was.tableMap != now.tableMap) return Miss::Tables;
        if (was.slots != now.slots || !sameImages(was.deferredImages, now.deferredImages)) return Miss::Images;
        if (!sameWordShape(was.program.words, now.program.words)) return Miss::Layout;
    }
    if (!sameBindings(opener.layout, next.layout)) return Miss::Layout;
    if (const auto miss = samePipeline(opener.aheadPipeline, next.aheadPipeline); miss != Miss::None) return miss;
    return sameState(opener, next);
}

std::uint64_t ComputeShapeOf(const Resolve::ResolvedDraw& dispatch) {
    if (dispatch.stages.empty()) return 0u;
    const auto& stage = dispatch.stages.front();
    if (stage.program.result == nullptr || stage.program.variant == nullptr) return 0u;
    ShapeHash hash;
    hash.Add(stage.program.result.get());
    hash.Add(stage.program.variant.get());
    hash.Add(stage.slots.size());
    hash.Add(dispatch.layout.keys[0].size());
    for (const auto part : dispatch.layout.keys[0]) hash.Add(static_cast<std::uint64_t>(part));
    return hash.Value();
}

std::uint64_t ShapeOf(const Resolve::ResolvedDraw& draw) {
    if (!draw.complete || draw.state == nullptr || draw.stages.empty()) return 0u;
    ShapeHash hash;
    hash.Add(draw.stages.size());
    for (const auto& stage : draw.stages) {
        const auto& program = stage.program;
        hash.Add(static_cast<std::uint64_t>(program.stage));
        hash.Add(program.result.get());
        hash.Add(program.variant.get());
        hash.Add(program.pushOffset);
        hash.Add(program.vertexKey);
        hash.Add(program.vertexAttributes.size());
        hash.Add(stage.knownBuffers.size());
        hash.Add(stage.tableMap.get());
        hash.Add(stage.slots.size());
        for (const auto slot : stage.slots) hash.Add(slot);
        hash.Add(stage.deferredImages.size());
        for (const auto& image : stage.deferredImages) {
            hash.Add(image.index);
            hash.Add(static_cast<std::uint64_t>(image.request.kind));
            hash.Add(static_cast<std::uint64_t>(image.request.flags));
            hash.Add(static_cast<std::uint64_t>(image.request.resource));
            for (const auto word : image.request.words) hash.Add(static_cast<std::uint64_t>(word));
        }
        hash.Add(program.words.pushConstants.size());
        hash.Add(program.words.bindings.size());
        for (const auto& [binding, words] : program.words.bindings) {
            hash.Add(binding);
            hash.Add(words.size());
        }
    }
    hash.Add(draw.layout.split ? 1u : 0u);
    hash.Add(draw.layout.bindings.size());
    for (const auto& binding : draw.layout.bindings) {
        hash.Add(static_cast<std::uint64_t>(binding.set));
        hash.Add(static_cast<std::uint64_t>(binding.binding));
        hash.Add(static_cast<std::uint64_t>(binding.count));
        hash.Add(static_cast<std::uint64_t>(binding.stages));
        hash.Add(static_cast<std::uint64_t>(binding.stage));
        hash.Add(static_cast<std::uint64_t>(binding.index));
        hash.Add(static_cast<std::uint64_t>(binding.source));
    }
    return hash.Value();
}

Miss SamePass(const Graphics::State& open, const Graphics::State& next) {
    if (!sameNumber(open, next)) {
        if (!PlainStages(open) || !PlainStages(next)) return Miss::State;
        if (!sameTargets(open, next) || open.blends.size() != next.blends.size() || !sameExtent(open, next)) return Miss::Targets;
        if (!sameSamples(open, next)) return Miss::State;
    }
    return writesDepth(open) || !writesDepth(next) ? Miss::None : Miss::State;
}

std::uint64_t PassShapeOf(const Graphics::State& state) {
    if (!PlainStages(state)) return 0u;
    constexpr std::size_t MostShapes = 1024;
    struct Shapes {
        SrwMutex mutex;
        std::unordered_map<std::uint64_t, std::vector<std::unique_ptr<const Graphics::State>>> held;
        std::size_t count = 0;
        std::uint64_t last = 0;
    };
    static auto& shapes = *new Shapes();
    ShapeHash hash;
    for (const auto& color : state.colors) hash.Add(color.address);
    hash.Add(state.depth.has_value() ? state.depth->address : 0u);
    hash.Add((static_cast<std::uint64_t>(state.renderExtent.width) << 32u) | state.renderExtent.height);
    std::lock_guard lock(shapes.mutex);
    if (shapes.count >= MostShapes) {
        shapes.held.clear();
        shapes.count = 0;
    }
    auto& alike = shapes.held[hash.Value()];
    for (const auto& held : alike) {
        if (sameTargets(*held, state) && held->blends.size() == state.blends.size() && sameExtent(*held, state) && sameSamples(*held, state)) return held->passShape.number;
    }
    auto kept = std::make_unique<Graphics::State>(state);
    kept->passShape.number = ++shapes.last;
    alike.push_back(std::move(kept));
    ++shapes.count;
    return shapes.last;
}

Mode ShortDispatches() {
    static const auto mode = Chosen() == Mode::Off ? Mode::Off : ModeOf(std::getenv("APS5_RECODE_SHORT_DISPATCH"));
    return mode;
}

std::uint32_t CompareDispatchEvery() {
    static const std::uint32_t every = CompareEveryOf(std::getenv("APS5_RECODE_SHORT_DISPATCH"));
    return every;
}

bool ShortStores() {
    static const bool stores = ShortDispatches() != Mode::Off;
    return stores;
}

bool ShortStarts() {
    static const bool starts = ShortDispatches() != Mode::Off;
    return starts;
}

bool PlainStages(const Graphics::State& state) {
    const auto& stages = state.stages;
    return !stages.tessellationGeometry.has_value() && state.tessellationCapture == nullptr;
}

std::uint32_t MeshInputSize(const ShaderRecompiler::MeshConfiguration& mesh) {
    return mesh.inputPrimitive == 1u ? 1u : mesh.inputPrimitive == 2u ? 2u : 3u;
}

std::uint32_t MeshInputStep(const ShaderRecompiler::MeshConfiguration& mesh) {
    return mesh.inputPrimitive == 5u || mesh.inputPrimitive == 6u ? 1u : MeshInputSize(mesh);
}

bool MeshRestarts(const Graphics::State& state, const Pm4::DrawParameters& parameters) {
    const auto& mesh = state.stages.mesh;
    return mesh.has_value() && parameters.indexed && state.primitiveRestart && (mesh->inputPrimitive == 5u || mesh->inputPrimitive == 6u);
}

bool MeshFits(const Graphics::State& state, const Pm4::DrawParameters& parameters) {
    const auto& mesh = state.stages.mesh;
    if (!mesh.has_value()) return true;
    return !parameters.indirect.has_value() && parameters.instanceCount != 0u && parameters.indexCount >= MeshInputSize(*mesh);
}

namespace {

using PageRuns = std::vector<std::pair<std::uint64_t, std::uint64_t>>;

void addPages(PageRuns& runs, std::uint64_t address, std::uint64_t bytes) {
    constexpr auto Page = CheckedRanges::Page;
    constexpr std::size_t Looked = 16;
    const auto first = address & ~(Page - 1u);
    const auto last = (address + bytes + Page - 1u) & ~(Page - 1u);
    const auto end = runs.size() - std::min(runs.size(), Looked);
    for (auto at = runs.size(); at != end; --at) {
        auto& held = runs[at - 1u];
        if (first > held.second || last < held.first) continue;
        held = {std::min(held.first, first), std::max(held.second, last)};
        return;
    }
    runs.emplace_back(first, last);
}

void joinPages(PageRuns& runs) {
    std::sort(runs.begin(), runs.end());
    std::size_t kept = 0;
    for (const auto& run : runs) {
        if (kept != 0u && run.first <= runs[kept - 1u].second) runs[kept - 1u].second = std::max(runs[kept - 1u].second, run.second);
        else runs[kept++] = run;
    }
    runs.resize(kept);
}

void splitPages(const PageRuns& runs, PageRuns& pieces) {
    constexpr auto Piece = CheckedRanges::SmallPages * CheckedRanges::Page;
    constexpr auto Largest = 4u * Piece;
    pieces.clear();
    pieces.reserve(runs.size() + 4u);
    for (const auto& [first, last] : runs) {
        if (last - first > Largest) {
            pieces.emplace_back(first, last - first);
            continue;
        }
        for (auto at = first; at < last;) {
            const auto end = std::min((at & ~(Piece - 1u)) + Piece, last);
            pieces.emplace_back(at, end - at);
            at = end;
        }
    }
}

}

void CollectReadPages(Resolve::ResolvedDraw& draw) {
    static FastTls<std::array<PageRuns, 3>> scratch;
    auto& [decode, others, rest] = scratch.Get();
    decode.clear();
    others.clear();
    auto& pages = draw.readPages;
    pages.writes = false;
    for (const auto& [address, bytes] : draw.decodeReads) {
        if (address != 0u && bytes != 0u) addPages(decode, address, bytes);
    }
    for (std::size_t index = 0; index < draw.imageBegin && index < draw.uses.size(); ++index) {
        const auto& use = draw.uses[index];
        if (use.size == 0u || (index >= draw.targetBegin && index < draw.targetEnd)) continue;
        if (use.write) pages.writes = true;
        else addPages(others, use.address, use.size);
    }
    joinPages(decode);
    joinPages(others);
    rest.clear();
    auto held = decode.begin();
    for (auto [first, last] : others) {
        while (held != decode.end() && held->second <= first) ++held;
        for (auto at = held; at != decode.end() && at->first < last; ++at) {
            if (first < at->first) rest.emplace_back(first, at->first);
            first = std::min(at->second, last);
        }
        if (first < last) rest.emplace_back(first, last);
    }
    splitPages(decode, pages.decode);
    splitPages(rest, pages.others);
    pages.prepared = true;
}

bool CopiedRanges::Plain(std::uint64_t address, std::uint64_t bytes) const {
    if (bytes == 0u) return false;
    for (auto page = address & ~(Page - 1u); page < address + bytes; page += Page) {
        const auto& held = pages[slotOf(page)];
        if (held.stamp != stamp || held.page != page) return false;
    }
    return true;
}

void CopiedRanges::AddPlain(std::uint64_t address, std::uint64_t bytes) {
    for (auto page = address & ~(Page - 1u); page < address + bytes; page += Page) pages[slotOf(page)] = {page, stamp};
}

Miss SameKeyedShape(const Resolve::ResolvedDraw& opener, const Resolve::ResolvedDraw& next) {
    if (opener.operation.queue != next.operation.queue || opener.operation.submission != next.operation.submission) return Miss::Submission;
    const auto* was = opener.aheadPipeline.Get();
    const auto* now = next.aheadPipeline.Get();
    if (was == nullptr || now == nullptr || was->shape == 0u) return Miss::Pipeline;
    if (was->shape != now->shape) return Miss::Program;
    if (const auto miss = samePipeline(opener.aheadPipeline, next.aheadPipeline); miss != Miss::None) return miss;
    return sameState(opener, next);
}

bool DiffersInData(const Resolve::ResolvedDraw& last, const Resolve::ResolvedDraw& next) {
    if (last.state != next.state || last.stages.size() != next.stages.size() || SameKeyedShape(last, next) != Miss::None) return false;
    for (std::size_t index = 0; index < next.stages.size(); ++index) {
        if (last.stages[index].owners != next.stages[index].owners) return false;
    }
    return true;
}

bool NamesBuffers(const Resolve::ResolvedDraw& draw) {
    return std::ranges::all_of(draw.stages, [](const auto& stage) {
        const auto count = stage.program.variant != nullptr ? stage.program.variant->info.bindings.knownBufferCount : 0u;
        return stage.knownBuffers.size() == count && std::ranges::all_of(stage.knownBuffers, [](const auto& known) { return known.empty || (known.address != 0u && known.bytes != 0u); });
    });
}

void SortReads(std::vector<std::pair<std::uint64_t, std::uint64_t>>& reads, std::size_t sorted) {
    constexpr std::size_t InsertLimit = 16;
    if (reads.size() < 2u) return;
    const auto begin = reads.begin();
    sorted = std::max<std::size_t>(std::min(sorted, reads.size()), 1u);
    if (reads.size() - sorted > InsertLimit || !std::is_sorted(begin, begin + static_cast<std::ptrdiff_t>(sorted))) {
        std::sort(begin, reads.end());
    } else {
        for (auto at = begin + static_cast<std::ptrdiff_t>(sorted); at != reads.end(); ++at) {
            const auto read = *at;
            const auto place = std::upper_bound(begin, at, read);
            std::move_backward(place, at, at + 1);
            *place = read;
        }
    }
    reads.erase(std::unique(begin, reads.end()), reads.end());
}

void CheckedRanges::Clear() {
    ++stamp;
    largeCount = 0;
    largeNext = 0;
    if (seenPages) seen.fill(0u);
    seenPages = false;
    seenAll = false;
    if (!wide.empty()) wideMarks.fill(0u);
    wideEverywhere = false;
    wide.clear();
}

bool CheckedRanges::wideMarked(std::uint64_t first, std::uint64_t last) const {
    if (wideEverywhere || (last - first) >> WideShift > WideParts) return true;
    for (auto part = first >> WideShift; part <= (last - 1u) >> WideShift; ++part) {
        const auto bit = wideBitOf(part);
        if ((wideMarks[bit / 64u] >> (bit % 64u) & 1u) != 0u) return true;
    }
    return false;
}

bool CheckedRanges::markWide(std::uint64_t first, std::uint64_t last) {
    if (wideEverywhere || (last - first) >> WideShift > WideParts) return std::exchange(wideEverywhere, true);
    bool marked = true;
    for (auto part = first >> WideShift; part <= (last - 1u) >> WideShift; ++part) {
        const auto bit = wideBitOf(part);
        const auto mask = std::uint64_t{1} << (bit % 64u);
        marked = marked && (wideMarks[bit / 64u] & mask) != 0u;
        wideMarks[bit / 64u] |= mask;
    }
    return marked;
}

void CheckedRanges::See(std::uint64_t address, std::uint64_t bytes) {
    if (bytes == 0u || seenAll) return;
    const auto first = address & ~(Page - 1u);
    const auto last = (address + bytes + Page - 1u) & ~(Page - 1u);
    if (last - first > SeenPages * Page) {
        if (markWide(first, last) && std::ranges::any_of(wide, [&](const auto& span) { return span.first <= first && last <= span.second; })) return;
        if (wide.size() < WideSpans) wide.emplace_back(first, last);
        else seenAll = true;
        return;
    }
    seenPages = true;
    for (auto page = first; page < last; page += Page) {
        const auto bit = seenBitOf(page);
        seen[bit / 64u] |= std::uint64_t{1} << (bit % 64u);
    }
}

bool CheckedRanges::Seen(std::uint64_t address, std::uint64_t bytes) const {
    if (bytes == 0u) return false;
    if (seenAll) return true;
    const auto first = address & ~(Page - 1u);
    const auto last = (address + bytes + Page - 1u) & ~(Page - 1u);
    if (wideMarked(first, last) && std::ranges::any_of(wide, [&](const auto& span) { return span.first < last && first < span.second; })) return true;
    if (!seenPages) return false;
    if (last - first > SeenPages * Page) return true;
    for (auto page = first; page < last; page += Page) {
        const auto bit = seenBitOf(page);
        if ((seen[bit / 64u] >> (bit % 64u) & 1u) != 0u) return true;
    }
    return false;
}

bool CheckedRanges::Holds(std::uint64_t address, std::uint64_t bytes, Level level) const {
    if (bytes == 0u) return true;
    const auto first = address & ~(Page - 1u);
    const auto last = (address + bytes + Page - 1u) & ~(Page - 1u);
    if (last - first <= SmallPages * Page) {
        bool all = true;
        for (auto page = first; page < last && all; page += Page) {
            const auto* slot = slotFor(page);
            all = slot != nullptr && slot->level >= level;
        }
        if (all) return true;
    }
    for (std::size_t index = 0; index < largeCount; ++index) {
        if (large[index].level >= level && large[index].first <= first && last <= large[index].last) return true;
    }
    return false;
}

bool CheckedRanges::Find(std::uint64_t address, std::uint64_t bytes, Served& out) const {
    if (bytes == 0u) return false;
    const auto first = address & ~(Page - 1u);
    const auto last = (address + bytes + Page - 1u) & ~(Page - 1u);
    if (last - first <= SmallPages * Page) {
        const auto* slot = slotFor(first);
        bool all = slot != nullptr && slot->level == Level::Served;
        for (auto page = first + Page; page < last && all; page += Page) {
            const auto* next = slotFor(page);
            const auto step = page - first;
            all = next != nullptr && next->level == Level::Served && next->at == Served{slot->at.device + step, slot->at.handle, slot->at.offset + step};
        }
        if (all) {
            out = {slot->at.device + (address - first), slot->at.handle, slot->at.offset + (address - first)};
            return true;
        }
    }
    for (std::size_t index = 0; index < largeCount; ++index) {
        const auto& span = large[index];
        if (span.level != Level::Served || first < span.first || last > span.last) continue;
        out = {span.at.device + (address - span.first), span.at.handle, span.at.offset + (address - span.first)};
        return true;
    }
    return false;
}

std::pair<std::uint64_t, std::uint64_t> CheckedRanges::Unchecked(std::uint64_t address, std::uint64_t bytes, Level level) const {
    auto first = address & ~(Page - 1u);
    auto last = (address + bytes + Page - 1u) & ~(Page - 1u);
    for (bool moved = true; moved && first < last;) {
        moved = false;
        for (std::size_t index = 0; index < largeCount && first < last; ++index) {
            const auto& span = large[index];
            if (span.level < level) continue;
            if (span.first <= first && first < span.last) {
                first = std::min(span.last, last);
                moved = true;
            } else if (span.first < last && last <= span.last) {
                last = std::max(span.first, first);
                moved = true;
            }
        }
    }
    return {first, last - first};
}

bool CheckedRanges::Remove(std::uint64_t address, std::uint64_t bytes) {
    if (bytes == 0u) return false;
    const auto first = address & ~(Page - 1u);
    const auto last = (address + bytes + Page - 1u) & ~(Page - 1u);
    if ((last - first) / Page >= Slots) {
        Clear();
        return true;
    }
    bool removed = false;
    for (auto page = first; page < last; page += Page) {
        auto& slot = pages[slotOf(page)];
        if (slot.stamp == stamp && slot.page == page) {
            slot.stamp = 0;
            removed = true;
        }
    }
    for (std::size_t index = 0; index < largeCount;) {
        if (first < large[index].last && large[index].first < last) {
            large[index] = large[--largeCount];
            removed = true;
        } else ++index;
    }
    if (removed) largeNext = 0;
    return removed;
}

void CheckedRanges::Add(std::uint64_t address, std::uint64_t bytes, Level level, const Served& at) {
    if (bytes == 0u) return;
    See(address, bytes);
    const auto first = address & ~(Page - 1u);
    const auto last = (address + bytes + Page - 1u) & ~(Page - 1u);
    const auto head = address - first;
    const bool served = level == Level::Served;
    const Served base = served ? Served{at.device - head, at.handle, at.offset - head} : Served{};
    if (last - first <= SmallPages * Page) {
        for (auto page = first; page < last; page += Page) {
            auto& slot = pages[slotOf(page)];
            if (!served && slot.stamp == stamp && slot.page == page && slot.level >= level) continue;
            slot = {page, stamp, served ? Served{base.device + (page - first), base.handle, base.offset + (page - first)} : Served{}, level};
        }
        return;
    }
    for (std::size_t index = 0; index < largeCount; ++index) {
        auto& span = large[index];
        if (span.level != level || first > span.last || last < span.first) continue;
        if (served && (span.at.handle != base.handle || span.at.device - span.first != base.device - first || span.at.offset - span.first != base.offset - first)) continue;
        const auto from = std::min(span.first, first);
        if (served) span.at = {base.device - (first - from), base.handle, base.offset - (first - from)};
        span.first = from;
        span.last = std::max(span.last, last);
        return;
    }
    auto& span = large[largeCount < LargeSpans ? largeCount++ : largeNext++ % LargeSpans];
    span = {first, last, base, level};
}

std::string MissCostLine(const MissCounts& counts, const MissCounts& countsBefore, const MissCounts& costs, const MissCounts& costsBefore) {
    std::string line;
    for (std::size_t index = 0; index < costs.size(); ++index) {
        const auto cost = costs[index] - costsBefore[index];
        if (cost < 1000000u) continue;
        char text[96];
        const auto name = index == 0u ? std::string_view("never tried") : MissName(static_cast<Miss>(index));
        std::snprintf(text, sizeof(text), "%s%.*s %llu at %.1f us", line.empty() ? "; the usual way after " : ", ", static_cast<int>(name.size()), name.data(), static_cast<unsigned long long>(counts[index] - countsBefore[index]),
            static_cast<double>(cost) / 1e3 / static_cast<double>(std::max<std::uint64_t>(counts[index] - countsBefore[index], 1u)));
        line += text;
    }
    return line;
}

std::string Line(const Counts& now, const Counts& before) {
    const auto of = [&](std::uint64_t Counts::*member) { return static_cast<unsigned long long>(now.*member - before.*member); };
    char text[1024];
    const auto chained = of(&Counts::chained);
    const auto missed = of(&Counts::missedNanoseconds);
    std::snprintf(text, sizeof(text), "[recode-draw-chain] %llu draws on a chain (%.2f us each), %llu of them in a block behind another, %llu chains opened, %llu by a draw on the short path (%llu with an image table, %llu inside a block, %llu from the pass alone), %llu draws with unnamed reads, %llu taken up again, kept over %llu draws on the normal path, checked memory dropped %llu times, kept over %llu stores, dropped for %llu, %llu draws checked %llu new ranges, %llu reads asked as %llu pages, %llu consumed, known buffers %llu in place %llu copied (%llu without a check) %llu copied before %llu written by the GPU; tries that failed took %.1f ms", chained, chained == 0u ? 0.0 : static_cast<double>(of(&Counts::nanoseconds)) / 1000.0 / static_cast<double>(chained), of(&Counts::followed), of(&Counts::opened), of(&Counts::direct), of(&Counts::directTables), of(&Counts::openedInRuns), of(&Counts::fromPass), of(&Counts::unnamed), of(&Counts::switched), of(&Counts::keptOver), of(&Counts::cleared), of(&Counts::storesPassed), of(&Counts::storesStopped), of(&Counts::checkedDraws), of(&Counts::checkedRanges), of(&Counts::readsNamed), of(&Counts::readsAsked), of(&Counts::consumed), of(&Counts::knownServed), of(&Counts::knownCopied), of(&Counts::knownPlain), of(&Counts::knownRepeated), of(&Counts::knownMapped), static_cast<double>(missed) / 1e6);
    std::string line = text;
    line += "; looked for sleeping memory before " + std::to_string(of(&Counts::lookedForSleepers)) + " operations, " + std::to_string(of(&Counts::knownAwake)) + " known from the builder";
    const auto list = [&](const char* title, const auto& counts, const auto& earlier, const auto& name) {
        bool any = false;
        for (std::size_t index = 1; index < counts.size(); ++index) {
            const auto count = counts[index] - earlier[index];
            if (count == 0u) continue;
            line += any ? ", " : title;
            line += name(index);
            line += ' ';
            line += std::to_string(count);
            any = true;
        }
    };
    list("; normal path because ", now.misses, before.misses, [](std::size_t index) { return MissName(static_cast<Miss>(index)); });
    list("; not opened because ", now.refusals, before.refusals, [](std::size_t index) { return RefusalName(static_cast<Refusal>(index)); });
    line += MissCostLine(now.misses, before.misses, now.missCosts, before.missCosts);
    if (now.compared != before.compared || now.differed != before.differed) {
        std::snprintf(text, sizeof(text), "; compared %llu, known buffers the normal path copied %llu, passes ended for memory written later %llu, for the depth layout %llu, equal sets under another handle %llu, differed %llu", of(&Counts::compared), of(&Counts::compareCopies), of(&Counts::compareLater), of(&Counts::compareGeneral), of(&Counts::compareSets), of(&Counts::differed));
        line += text;
    }
    return line;
}

}
