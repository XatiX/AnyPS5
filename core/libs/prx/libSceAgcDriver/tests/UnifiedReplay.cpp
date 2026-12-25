#include "prx/libSceAgcDriver/Unified/include/LanePlans.hpp"
#include "prx/libSceAgcDriver/Unified/include/Events.hpp"
#include "prx/libSceAgcDriver/Unified/include/MemoryCore.hpp"
#include "prx/libSceAgcDriver/Unified/include/ReadLists.hpp"
#include "prx/libSceAgcDriver/Unified/include/Ranges.hpp"
#include "prx/libSceAgcDriver/Unified/include/StructKey.hpp"
#include "prx/libSceAgcDriver/Execution/include/Driver/Shaders/ShaderRegistry.hpp"
#include "prx/libSceAgcDriver/Execution/include/Pm4.hpp"
#include "prx/libSceAgcDriver/Execution/include/QueueState.hpp"
#include "prx/libSceAgcDriver/Graphics/include/Context.hpp"
#include "prx/libSceAgcDriver/Graphics/include/State.hpp"
#include "prx/libSceAgcDriver/Unified/include/Programs.hpp"
#include "Optimization/ResourceProgram.hpp"
#include "BdaAbi.hpp"
#include "Recompiler.hpp"
#include <spirv/unified1/spirv.hpp>
#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <deque>
#include <exception>
#include <memory>
#include <mutex>
#include <new>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <tuple>
#include <vector>

using namespace AgcDriver::Unified;
using namespace AgcDriver::Unified::Resolve;

namespace {

int failures = 0;

void Expect(bool condition, const std::string& what) {
    if (condition) return;
    std::fprintf(stderr, "FAIL: %s\n", what.c_str());
    ++failures;
}

const char* MissName(Plans::Miss miss) {
    switch (miss) {
        case Plans::Miss::None: return "hit";
        case Plans::Miss::NoPlan: return "no plan";
        case Plans::Miss::KeyChanged: return "key changed";
        case Plans::Miss::ImageMoved: return "image moved";
        case Plans::Miss::GpuOwned: return "GPU-owned";
        case Plans::Miss::Unreadable: return "unreadable";
        case Plans::Miss::Unsafe: return "unsafe";
        case Plans::Miss::ShortUserData: return "short user data";
        case Plans::Miss::Allocations: return "allocations";
        case Plans::Miss::Check: return "failed check";
        case Plans::Miss::GpuWritten: return "GPU-written";
        case Plans::Miss::Poisoned: return "poisoned";
        case Plans::Miss::Sync: return "sync";
        case Plans::Miss::VerifyFrame: return "verify frame";
        case Plans::Miss::Unplanned: return "unplanned";
        case Plans::Miss::TargetOverlap: return "target overlap";
        default: return "?";
    }
}

void ExpectMiss(Plans::Miss got, Plans::Miss wanted, const std::string& what) {
    Expect(got == wanted, what + ": got " + MissName(got) + ", wanted " + MissName(wanted));
}

struct alignas(4096) Page {
    std::array<std::uint32_t, 1024> words{};
};

std::uint32_t Low(const void* pointer) {
    return static_cast<std::uint32_t>(reinterpret_cast<std::uintptr_t>(pointer));
}

std::uint32_t High(const void* pointer) {
    return static_cast<std::uint32_t>(reinterpret_cast<std::uintptr_t>(pointer) >> 32u);
}

std::uint64_t Address(const void* pointer) {
    return reinterpret_cast<std::uintptr_t>(pointer);
}

ShaderRecompiler::MemoryRegion Region(const Page& page) {
    return {Address(&page), std::as_bytes(std::span(page.words))};
}

class Graph {
public:
    explicit Graph(std::uint32_t userWords) { graph.userWords = userWords; }

    std::uint32_t Add(ReadLists::GraphNode node) {
        graph.nodes.push_back(node);
        return static_cast<std::uint32_t>(graph.nodes.size() - 1u);
    }
    std::uint32_t Const(std::uint64_t value) {
        ReadLists::GraphNode node;
        node.op = ReadLists::NodeOp::Const;
        node.immediate = value;
        return Add(node);
    }
    std::uint32_t User(std::uint32_t word) {
        ReadLists::GraphNode node;
        node.op = ReadLists::NodeOp::UserData;
        node.immediate = word;
        return Add(node);
    }
    std::uint32_t Read(std::uint32_t lo, std::uint32_t hi, std::int64_t immediate) {
        ReadLists::GraphNode node;
        node.op = ReadLists::NodeOp::Read;
        node.argumentCount = 3;
        node.arguments = {lo, hi, Const(0), 0u, 0u};
        node.immediate = static_cast<std::uint64_t>(immediate);
        return Add(node);
    }
    std::uint32_t Based(std::int32_t word, std::uint32_t hi, std::int64_t immediate) {
        ReadLists::GraphNode node;
        node.op = ReadLists::NodeOp::Read;
        node.argumentCount = 3;
        node.baseWord = word;
        node.arguments = {User(static_cast<std::uint32_t>(word)), hi, Const(0), 0u, 0u};
        node.immediate = static_cast<std::uint64_t>(immediate);
        return Add(node);
    }
    void Output(ReadLists::Role role, std::uint32_t index, std::uint32_t dword, std::uint32_t node) { graph.outputs.push_back({role, index, dword, node}); }

    ReadLists::ReadGraph graph;
};

constexpr std::uint64_t ProgramAddress = 0x7f00001000ull;
constexpr std::uint64_t Key = 0x51a7e5ull;

std::shared_ptr<const AgcDriver::DriverDetail::ShaderSnapshot>& registered() {
    static std::shared_ptr<const AgcDriver::DriverDetail::ShaderSnapshot> snapshot = [] {
        auto made = std::make_shared<AgcDriver::DriverDetail::ShaderSnapshot>();
        made->codeAddress = ProgramAddress;
        return std::shared_ptr<const AgcDriver::DriverDetail::ShaderSnapshot>(std::move(made));
    }();
    return snapshot;
}

std::shared_ptr<const AgcDriver::DriverDetail::ShaderSnapshot> LookupProgram(const void*, std::uint64_t address, std::uint8_t) {
    return address == ProgramAddress ? registered() : nullptr;
}

void BufferUses(const std::shared_ptr<const ShaderRecompiler::CompiledVariant>&, const std::shared_ptr<const ShaderRecompiler::IrResourcePlan>&, const ShaderRecompiler::ResourceSnapshot& snapshot, std::vector<GuestUse>& uses, std::vector<KnownBufferMemo>* knownMemo) {
    for (const auto& value : snapshot.buffers) {
        if (value.dwordCount < 4u) continue;
        const auto address = static_cast<std::uint64_t>(value.dwords[0]) | (static_cast<std::uint64_t>(value.dwords[1] & 0xffffu) << 32u);
        if (address == 0u || value.dwords[2] == 0u) continue;
        uses.push_back({address, value.dwords[2], false});
    }
    if (knownMemo != nullptr) knownMemo->clear();
}

ReadLists::ReadGraph ChaseGraph() {
    Graph graph(8);
    const auto pointerLow = graph.Based(0, graph.User(1), 0);
    const auto pointerHigh = graph.Based(0, graph.User(1), 4);
    const auto nextLow = graph.Read(pointerLow, pointerHigh, 8);
    const auto nextHigh = graph.Read(pointerLow, pointerHigh, 12);
    for (std::uint32_t dword = 0; dword < 4u; ++dword) graph.Output(ReadLists::Role::Buffer, 0, dword, graph.Read(nextLow, nextHigh, 0x10 + dword * 4));
    for (std::uint32_t dword = 0; dword < 8u; ++dword) graph.Output(ReadLists::Role::Image, 0, dword, graph.Read(nextLow, nextHigh, 0x40 + dword * 4));
    graph.Output(ReadLists::Role::Sampler, 0, 0, graph.User(2));
    graph.Output(ReadLists::Role::Flat, 0, 0, graph.User(4));
    graph.Output(ReadLists::Role::Flat, 1, 0, graph.Read(nextLow, nextHigh, 0x80));
    return graph.graph;
}

std::shared_ptr<const ShaderRecompiler::RecompileResult> BufferResult() {
    auto result = std::make_shared<ShaderRecompiler::RecompileResult>();
    ShaderRecompiler::DescriptorBinding binding{};
    binding.guestDescriptor.resize(4u);
    result->bindings.push_back(binding);
    return result;
}

std::shared_ptr<const ShaderRecompiler::ResultTemplate> BufferTemplate(const std::shared_ptr<const ShaderRecompiler::RecompileResult>& result) {
    auto shape = std::make_shared<ShaderRecompiler::ResultTemplate>();
    shape->result = result;
    shape->buffers.push_back({0u, {0u}});
    shape->refillable = true;
    return shape;
}

struct Scene {
    Page first;
    Page second;
    Page third;
    Page moved;
    std::array<std::uint32_t, 8> userData{};
    AgcDriver::Registers shader;
    Operation operation;
    std::vector<PatchWord> patch;
    ReadLists::GuestPageCache cache;
    std::shared_ptr<ReadLists::ReadList> list;
    std::shared_ptr<Plans::Plan> plan;

    void Point(Page& table, std::uint32_t index, const Page& to) {
        table.words[index] = Low(&to);
        table.words[index + 1u] = High(&to);
    }

    void Load() {
        shader.insert_or_assign(0x213u, static_cast<std::uint32_t>(userData.size()) << 1u);
        for (std::uint32_t word = 0; word < userData.size(); ++word) shader.insert_or_assign(0x240u + word, userData[word]);
    }

    Plans::Live Live() {
        Plans::Live live;
        live.operation = &operation;
        live.patch = patch;
        live.shader = &shader;
        live.lookup = &LookupProgram;
        live.bufferUses = &BufferUses;
        live.reader = ReadLists::GuestReader(&cache);
        live.cache = &cache;
        live.now = {Events::Shared().Serial(), Events::Images().Serial()};
        return live;
    }
};

std::unique_ptr<Scene> MakeScene() {
    auto scene = std::make_unique<Scene>();
    auto& s = *scene;
    s.userData = {Low(&s.first), High(&s.first), 0x1234u, 0x5555u, 0xabcdu, 0, 0, 0};
    s.Point(s.first, 0, s.second);
    s.Point(s.second, 2, s.third);
    s.third.words[4] = 0x10000000u;
    s.third.words[5] = 0x00200012u;
    s.third.words[6] = 0x100u;
    s.third.words[7] = 0x31016facu;
    for (std::uint32_t word = 0; word < 8u; ++word) s.third.words[16u + word] = 0x1000u * (word + 1u);
    s.third.words[32] = 0x7777u;
    s.Load();
    s.patch = {{PatchFrom(PatchSource::Context, 0x318u), 0x1000u}, {PatchFrom(PatchSource::Shader, 0x240u), s.userData[0]}, {PatchFrom(PatchSource::Shader, 0x241u), s.userData[1]}, {PatchFrom(PatchSource::UserConfig, 0x24au), 0x10u}, {PatchFrom(PatchSource::Context, 0x390u), 0x1u}};
    s.operation.kind = OpKind::Dispatch;
    s.operation.dispatch = {128u, 1u, 1u, 0x20u, false, 0u};
    s.operation.structure.key = Key;
    s.operation.structure.patchCount = static_cast<std::uint32_t>(s.patch.size());
    const std::array<ShaderRecompiler::MemoryRegion, 3> memory{Region(s.first), Region(s.second), Region(s.third)};
    const char* refusal = nullptr;
    const auto shape = ReadLists::Classify(ChaseGraph(), refusal);
    Expect(shape != nullptr, std::string("scene: classify refused: ") + (refusal != nullptr ? refusal : "?"));
    if (shape == nullptr) return nullptr;
    s.list = ReadLists::Compile(shape, s.userData, memory, nullptr, refusal);
    Expect(s.list != nullptr, std::string("scene: compile refused: ") + (refusal != nullptr ? refusal : "?"));
    if (s.list == nullptr) return nullptr;
    ReadLists::RunState state;
    ReadLists::GuestPageCache cache;
    Expect(ReadLists::Run(*s.list, s.userData, ReadLists::GuestReader(&cache), state) == ReadLists::Outcome::Hit, "scene: the list hits its own memory");
    auto capture = std::make_shared<ShaderRecompiler::ResourceCapture>();
    capture->snapshot.userData.assign(s.userData.begin(), s.userData.end());
    capture->snapshot.buffers.resize(1);
    capture->snapshot.buffers[0].dwordCount = 4;
    capture->snapshot.flattenedSrt = {0u, 0u};
    ReadLists::Apply(*s.list, state, capture->snapshot);
    const auto result = BufferResult();
    const auto shapeOfResult = BufferTemplate(result);
    s.list->capture = capture;
    s.list->result = result;
    s.list->templateShape = shapeOfResult;
    s.list->variant = std::make_shared<ShaderRecompiler::CompiledVariant>();
    ShaderRecompiler::RefillTemplate(*shapeOfResult, capture->snapshot, s.list->words);
    auto plan = std::make_shared<Plans::Plan>();
    plan->key = Key;
    plan->dispatch = true;
    plan->patchCount = static_cast<std::uint32_t>(s.patch.size());
    Plans::LearnPatch(*plan, s.patch);
    Expect(plan->compared.size() == 1u && plan->compared[0].first == 3u && plan->addresses.size() == 2u && plan->addresses[0].position == 0u && plan->addresses[0].keyMask == Plans::AddressKeyBits && plan->addresses[1].keyMask == ~Plans::AddressKeyBits, "scene:the user-config word is compared and the colour base is an address word");
    plan->compute = ShaderRecompiler::ShaderComputeStageInfo{{64u, 1u, 1u}, 0u, {false, false, false}, false, 1u};
    plan->compute->partialThreads = {};
    plan->partialThreads = {};
    Plans::PlanStage stage;
    stage.source.snapshot = registered();
    stage.source.address = ProgramAddress;
    stage.source.resourceRegister = 0x213u;
    stage.source.userDataBase = 0x240u;
    stage.source.compute = true;
    stage.program.stage = ShaderRecompiler::ShaderStage::Compute;
    stage.program.codeAddress = ProgramAddress;
    stage.program.readList = s.list;
    stage.program.capture = capture;
    stage.program.result = result;
    stage.program.variant = s.list->variant;
    stage.program.shape = shapeOfResult;
    stage.program.words = s.list->words;
    stage.learn.plannable = true;
    plan->stages.push_back(std::move(stage));
    plan->bytes = Plans::EstimateBytes(*plan);
    s.plan = std::move(plan);
    return scene;
}

void MoveTable(Scene& s) {
    s.moved = s.third;
    s.moved.words[4] = 0x20000000u;
    s.moved.words[5] = 0x00200034u;
    s.moved.words[32] = 0x8888u;
    s.Point(s.second, 2, s.moved);
    s.userData[4] = 0xbeefu;
    s.Load();
}

bool Uses(const ResolvedDraw& draw, std::uint64_t address, std::uint64_t bytes) {
    return std::ranges::any_of(draw.uses, [&](const GuestUse& use) { return use.address == address && use.size == bytes; });
}

void testLearnThenHit() {
    auto scene = MakeScene();
    if (scene == nullptr) return;
    auto& s = *scene;
    ResolvedDraw out;
    auto check = Plans::Check::Count;
    ExpectMiss(Plans::Replay(*s.plan, s.Live(), out, check), Plans::Miss::None, "learn: the learning memory replays");
    Expect(out.stages.size() == 1u && out.stages[0].program.capture == s.list->capture, "learn: an unchanged run keeps the learned capture");
    Expect(Uses(out, 0x1210000000ull, 0x100u), "learn: the buffer use is the learned buffer");
    MoveTable(s);
    out = {};
    ExpectMiss(Plans::Replay(*s.plan, s.Live(), out, check), Plans::Miss::None, "learn: a moved table and a new buffer base replay");
    Expect(out.stages.size() == 1u && out.stages[0].program.capture != s.list->capture, "learn: a moved table gets a new capture");
    if (out.stages.empty()) return;
    const auto& snapshot = out.stages[0].program.capture->snapshot;
    Expect(snapshot.buffers[0].dwords[0] == 0x20000000u && snapshot.buffers[0].dwords[1] == 0x00200034u, "learn: the new base is in the capture");
    Expect(snapshot.flattenedSrt.size() == 2u && snapshot.flattenedSrt[0] == 0xbeefu && snapshot.flattenedSrt[1] == 0x8888u, "learn: flat words follow the new memory");
    const auto& bindings = out.stages[0].program.words.bindings;
    Expect(bindings.size() == 1u && bindings[0].second.size() == 4u && bindings[0].second[0] == 0x20000000u, "learn: the template words carry the new base");
    Expect(Uses(out, 0x3420000000ull, 0x100u) && !Uses(out, 0x1210000000ull, 0x100u), "learn: the buffer use follows the new base");
    const auto covers = [&](const Page& page) { return std::ranges::any_of(out.decodeReads, [&](const auto& read) { return read.first >= Address(&page) && read.first < Address(&page) + sizeof(Page); }); };
    Expect(covers(s.moved) && !covers(s.third), "learn: decode reads follow the moved table");
    Expect(out.imageBegin == out.uses.size() && out.targetBegin == 0u && out.targetEnd == 0u && out.state == nullptr, "learn: a dispatch has no targets and no image uses");
    Plans::Clear();
    Plans::Store(s.plan, 10u);
    const auto found = Plans::Lookup(Key, 10u);
    Expect(found.count == 1u && found.plans[0] == s.plan && !found.poisoned, "learn: a stored plan is found by its key");
    Plans::Clear();
}

void testKeyChanges() {
    auto scene = MakeScene();
    if (scene == nullptr) return;
    auto& s = *scene;
    ResolvedDraw out;
    auto check = Plans::Check::Count;
    s.third.words[6] = 0x200u;
    ExpectMiss(Plans::Replay(*s.plan, s.Live(), out, check), Plans::Miss::KeyChanged, "keys: a buffer size the list keys on");
    s.third.words[6] = 0x100u;
    ExpectMiss(Plans::Replay(*s.plan, s.Live(), out, check), Plans::Miss::None, "keys: size restored");
    s.patch[0].value = 0x1001u;
    ExpectMiss(Plans::Replay(*s.plan, s.Live(), out, check), Plans::Miss::Check, "keys: the keyed low bits of a target base");
    Expect(check == Plans::Check::TargetBits, "keys: the low bits of a target base fail the target bits check");
    s.patch[0].value = 0x2000u;
    ExpectMiss(Plans::Replay(*s.plan, s.Live(), out, check), Plans::Miss::None, "keys: a target base moved by whole 64 KiB blocks");
    s.patch[0].value = 0x10u;
    s.patch[4].value = 0u;
    ExpectMiss(Plans::Replay(*s.plan, s.Live(), out, check), Plans::Miss::Check, "keys: a target base moved into the first 64 KiB");
    Expect(check == Plans::Check::TargetBits, "keys: a base in the first 64 KiB fails the target bits check");
    s.patch[0].value = 0x1000u;
    s.patch[4].value = 0x1u;
    s.patch[3].value = 0x11u;
    ExpectMiss(Plans::Replay(*s.plan, s.Live(), out, check), Plans::Miss::Check, "keys: a compared user-config word");
    Expect(check == Plans::Check::Patch, "keys: the user-config word fails the patch check");
    s.patch[3].value = 0x10u;
    s.patch[4].value = 0x101u;
    ExpectMiss(Plans::Replay(*s.plan, s.Live(), out, check), Plans::Miss::Check, "keys: unused high bits of a target base");
    Expect(check == Plans::Check::TargetBits, "keys: unused high bits fail the target bits check");
    s.patch[4].value = 0x2u;
    ExpectMiss(Plans::Replay(*s.plan, s.Live(), out, check), Plans::Miss::None, "keys: the address bits of a high base word move");
    s.patch[4].value = 0x1u;
    s.patch.push_back({PatchFrom(PatchSource::Shader, 0x242u), 0u});
    ExpectMiss(Plans::Replay(*s.plan, s.Live(), out, check), Plans::Miss::Check, "keys: a patch of another length");
    s.patch.pop_back();
    const auto kept = registered();
    registered() = std::make_shared<AgcDriver::DriverDetail::ShaderSnapshot>(*kept);
    ExpectMiss(Plans::Replay(*s.plan, s.Live(), out, check), Plans::Miss::Check, "keys: a re-registered program");
    Expect(check == Plans::Check::Program, "keys: a new snapshot fails the program check");
    registered() = kept;
    s.operation.dispatch.groupsX = 65u;
    ExpectMiss(Plans::Replay(*s.plan, s.Live(), out, check), Plans::Miss::Check, "keys: a partial thread group");
    Expect(check == Plans::Check::PartialThreads, "keys: partial groups fail their check");
    s.operation.dispatch.groupsX = 256u;
    ExpectMiss(Plans::Replay(*s.plan, s.Live(), out, check), Plans::Miss::None, "keys: whole groups of another count");
    s.userData[2] = 0x4321u;
    s.Load();
    ExpectMiss(Plans::Replay(*s.plan, s.Live(), out, check), Plans::Miss::KeyChanged, "keys: a sampler word the list keys on");
}

void testGpuWritten() {
    auto scene = MakeScene();
    if (scene == nullptr) return;
    auto& s = *scene;
    Operation draw;
    draw.kind = OpKind::Draw;
    draw.structure.key = Key;
    draw.structure.patchCount = 3u;
    ExpectMiss(Plans::Gate(draw, 3u), Plans::Miss::None, "gpu: a direct draw passes the gate");
    draw.draw.indirect = true;
    ExpectMiss(Plans::Gate(draw, 3u, false), Plans::Miss::GpuWritten, "gpu: with indirect plans off an indirect draw is refused");
    draw.draw.indirect = false;
    draw.kind = OpKind::DrawIndirect;
    ExpectMiss(Plans::Gate(draw, 3u, false), Plans::Miss::GpuWritten, "gpu: with indirect plans off an indirect draw kind is refused");
    auto& written = MemoryCore::Get().Written();
    const auto address = Address(&s.third.words[4]);
    static_cast<void>(written.Note(address, 16u, 1u));
    ResolvedDraw out;
    auto check = Plans::Check::Count;
    ExpectMiss(Plans::Replay(*s.plan, s.Live(), out, check), Plans::Miss::GpuOwned, "gpu: a GPU-written V# takes the full path");
    static_cast<void>(written.Discard(address, 16u));
    ExpectMiss(Plans::Replay(*s.plan, s.Live(), out, check), Plans::Miss::None, "gpu: landed again");
}

void testSync() {
    for (const auto kind : {OpKind::Flip, OpKind::Wait, OpKind::LabelStore, OpKind::Copy, OpKind::Fill, OpKind::SubmissionEnd, OpKind::RenderingWait, OpKind::Marker}) {
        Operation operation;
        operation.kind = kind;
        operation.structure.key = Key;
        operation.structure.patchCount = 2u;
        ExpectMiss(Plans::Gate(operation, 2u), Plans::Miss::Sync, "sync: kind " + std::to_string(static_cast<int>(kind)) + " has no plan");
    }
    Operation dispatch;
    dispatch.kind = OpKind::Dispatch;
    ExpectMiss(Plans::Gate(dispatch, 0u), Plans::Miss::Unplanned, "sync: a dispatch without a structural key");
    dispatch.structure.key = Key;
    dispatch.structure.patchCount = 4u;
    ExpectMiss(Plans::Gate(dispatch, 2u), Plans::Miss::Unplanned, "sync: a patch the ring overwrote");
    ExpectMiss(Plans::Gate(dispatch, 4u), Plans::Miss::None, "sync: a dispatch with its patch");
}

void testImagesAndOwners() {
    auto scene = MakeScene();
    if (scene == nullptr) return;
    auto& s = *scene;
    auto owner = std::make_shared<int>(7);
    auto& learn = s.plan->stages[0].learn;
    learn.owners = {owner};
    learn.imageSpans = {{Address(&s.moved), 256u}};
    learn.imageUses = {{{Address(&s.moved), 256u}, false}};
    learn.stamps = {Events::Shared().Serial(), Events::Images().Serial()};
    learn.storageWrittenVersion = 5u;
    auto live = s.Live();
    live.storageWrittenVersion = 5u;
    ResolvedDraw out;
    auto check = Plans::Check::Count;
    ExpectMiss(Plans::Replay(*s.plan, live, out, check), Plans::Miss::None, "images: an unchanged image replays");
    Expect(out.stages.size() == 1u && out.stages[0].owners.size() == 1u && out.stages[0].owners[0] == owner, "images: the owner is pinned");
    Expect(out.imageBegin + 1u == out.uses.size() && out.uses.back().address == Address(&s.moved), "images: the image use comes last");
    live.storageWrittenVersion = 6u;
    ExpectMiss(Plans::Replay(*s.plan, live, out, check), Plans::Miss::Check, "images: a storage write elsewhere");
    Expect(check == Plans::Check::Images, "images: storage writes fail the image check");
    live.storageWrittenVersion = 5u;
    static_cast<void>(Events::Images().Note(Address(&s.moved), 64u));
    live.now = {Events::Shared().Serial(), Events::Images().Serial()};
    ExpectMiss(Plans::Replay(*s.plan, live, out, check), Plans::Miss::Check, "images: a changed image span");
    Expect(check == Plans::Check::Images, "images: a changed span fails the image check");
    learn.imageSpans.clear();
    owner.reset();
    out = {};
    ExpectMiss(Plans::Replay(*s.plan, live, out, check), Plans::Miss::Check, "images: an expired owner");
    Expect(check == Plans::Check::Owners, "images: an expired owner fails the owner check");
}

void testOrder() {
    struct Job {
        int id = 0;
        std::atomic<bool> done{false};
    };
    struct Lane {
        std::mutex pendingMutex;
        std::deque<std::shared_ptr<Job>> pending;
    } lane;
    std::mutex commit;
    std::vector<int> output;
    const auto pending = [](void* raw) {
        auto& self = *static_cast<Lane*>(raw);
        std::lock_guard lock(self.pendingMutex);
        return !self.pending.empty();
    };
    {
        std::unique_lock held(commit);
        bool pushed = true;
        std::thread([&] { pushed = Plans::PushInOrder(commit, +pending, &lane, [&] { lane.pending.push_back(std::make_shared<Job>()); }, [&] {}); }).join();
        Expect(!pushed && lane.pending.size() == 1u, "order: a busy commit queues the replay behind it");
    }
    Expect(!Plans::PushInOrder(commit, +pending, &lane, [&] {}, [&] {}), "order: pending builds queue the replay");
    lane.pending.clear();
    Expect(Plans::PushInOrder(commit, +pending, &lane, [&] {}, [&] {}), "order: an idle queue pushes directly");
    const auto drain = [&] {
        std::lock_guard lock(commit);
        for (;;) {
            std::shared_ptr<Job> job;
            {
                std::lock_guard pendingLock(lane.pendingMutex);
                if (lane.pending.empty() || !lane.pending.front()->done.load(std::memory_order_acquire)) break;
                job = std::move(lane.pending.front());
                lane.pending.pop_front();
            }
            output.push_back(job->id);
        }
    };
    std::atomic<bool> stop{false};
    std::mutex buildMutex;
    std::deque<std::shared_ptr<Job>> builds;
    std::thread builder([&] {
        for (;;) {
            std::shared_ptr<Job> job;
            {
                std::lock_guard lock(buildMutex);
                if (!builds.empty()) {
                    job = std::move(builds.front());
                    builds.pop_front();
                }
            }
            if (job == nullptr) {
                if (stop.load(std::memory_order_acquire)) return;
                std::this_thread::yield();
                continue;
            }
            for (volatile int spin = 0; spin < (job->id % 7) * 200; ++spin) {
            }
            job->done.store(true, std::memory_order_release);
        }
    });
    std::thread committer([&] {
        while (!stop.load(std::memory_order_acquire)) {
            drain();
            std::this_thread::yield();
        }
    });
    constexpr int Operations = 20000;
    for (int id = 0; id < Operations; ++id) {
        if (id % 3 == 0 || id % 11 == 5) {
            auto job = std::make_shared<Job>();
            job->id = id;
            {
                std::lock_guard lock(lane.pendingMutex);
                lane.pending.push_back(job);
            }
            std::lock_guard lock(buildMutex);
            builds.push_back(std::move(job));
            continue;
        }
        static_cast<void>(Plans::PushInOrder(commit, +pending, &lane, [&] {
            auto job = std::make_shared<Job>();
            job->id = id;
            job->done.store(true, std::memory_order_release);
            std::lock_guard lock(lane.pendingMutex);
            lane.pending.push_back(std::move(job));
        }, [&] { output.push_back(id); }));
    }
    for (;;) {
        {
            std::lock_guard lock(buildMutex);
            if (builds.empty()) break;
        }
        std::this_thread::yield();
    }
    for (;;) {
        drain();
        std::lock_guard lock(lane.pendingMutex);
        if (lane.pending.empty()) break;
    }
    stop.store(true, std::memory_order_release);
    builder.join();
    committer.join();
    drain();
    bool ordered = output.size() == static_cast<std::size_t>(Operations);
    for (std::size_t index = 0; ordered && index < output.size(); ++index) ordered = output[index] == static_cast<int>(index);
    Expect(ordered, "order: replayed operations reach the record queue in submission order behind pending builds (" + std::to_string(output.size()) + " pushed)");
}

void testPoisonAndDifference() {
    auto scene = MakeScene();
    if (scene == nullptr) return;
    auto& s = *scene;
    ResolvedDraw replayed;
    auto check = Plans::Check::Count;
    ExpectMiss(Plans::Replay(*s.plan, s.Live(), replayed, check), Plans::Miss::None, "verify: the plan replays");
    ResolvedDraw full;
    ExpectMiss(Plans::Replay(*s.plan, s.Live(), full, check), Plans::Miss::None, "verify: the plan replays twice");
    Expect(Plans::Difference(replayed, full).empty(), "verify: equal results show no difference");
    auto slots = full;
    if (!slots.stages.empty()) slots.stages[0].slots.push_back(9u);
    Expect(Plans::Difference(replayed, slots) == "stage 0 slots", "verify: a slot difference is named, got '" + Plans::Difference(replayed, slots) + "'");
    auto words = full;
    if (!words.stages.empty() && !words.stages[0].program.words.bindings.empty()) words.stages[0].program.words.bindings[0].second[1] ^= 1u;
    Expect(Plans::Difference(replayed, words) == "stage 0 binding words", "verify: a word difference is named");
    auto uses = full;
    if (!uses.uses.empty()) uses.uses.back().size += 4u;
    Expect(Plans::Difference(replayed, uses).rfind("buffer use", 0) == 0u, "verify: a use difference is named");
    auto reads = full;
    reads.decodeReads.emplace_back(0x1000u, 4u);
    Expect(Plans::Difference(replayed, reads) == "decode reads", "verify: a decode read difference is named");
    using Reads = std::vector<std::pair<std::uint64_t, std::uint64_t>>;
    Expect(Plans::CoversReads(Reads{{0x2000u, 0x10u}, {0x1000u, 0x20u}, {0x1020u, 0x20u}}, Reads{{0x1000u, 0x40u}, {0x2000u, 0x10u}}), "verify: joined and reordered reads cover the same memory");
    Expect(Plans::CoversReads(Reads{{0x1000u, 0x40u}}, Reads{{0x1010u, 0x10u}, {0x3000u, 0u}}), "verify: a wider read covers a narrow one and an empty read needs nothing");
    Expect(!Plans::CoversReads(Reads{{0x1000u, 0x40u}, {0x1048u, 0x10u}}, Reads{{0x1030u, 0x20u}}), "verify: a read across a gap is not covered");
    Expect(!Plans::CoversReads(Reads{}, Reads{{0x1000u, 4u}}), "verify: no reads cover nothing");
    Plans::Clear();
    const auto poisonedBefore = Plans::Counted(Plans::Count::Poisoned);
    Plans::Store(s.plan, 100u);
    Plans::Poison(Key, 100u);
    Expect(Plans::Counted(Plans::Count::Poisoned) == poisonedBefore + 1u, "poison: counted");
    auto found = Plans::Lookup(Key, 100u + Plans::PoisonFrames - 1u);
    Expect(found.poisoned && found.count == 0u, "poison: the key takes the full path for 30 frames");
    Plans::Store(s.plan, 105u);
    found = Plans::Lookup(Key, 105u);
    Expect(found.poisoned && found.count == 0u, "poison: no plan is learned while poisoned");
    found = Plans::Lookup(Key, 100u + Plans::PoisonFrames);
    Expect(!found.poisoned && found.count == 0u, "poison: expires after 30 frames and the key learns again");
    Plans::Store(s.plan, 131u);
    found = Plans::Lookup(Key, 131u);
    Expect(found.count == 1u, "poison: a plan is learned after expiry");
    Plans::Clear();
}

std::shared_ptr<Plans::Plan> PlanWithList(std::uint64_t key) {
    auto plan = std::make_shared<Plans::Plan>();
    plan->key = key;
    Plans::PlanStage stage;
    stage.program.readList = std::make_shared<ReadLists::ReadList>();
    plan->stages.push_back(std::move(stage));
    plan->bytes = Plans::EstimateBytes(*plan);
    return plan;
}

void testEviction() {
    Plans::Clear();
    const auto evictedBefore = Plans::Counted(Plans::Count::Evicted);
    Plans::Store(PlanWithList(1u), 100u);
    Plans::Store(PlanWithList(2u), 100u);
    Expect(Plans::PlanCount() == 2u && Plans::PlanBytes() > 0u, "evict: two plans held");
    const auto kept = Plans::Lookup(2u, 104u);
    if (kept.count == 1u) kept.plans[0]->used.store(104u);
    Plans::EndFrame(100u + Plans::IdleFrames);
    Expect(Plans::PlanCount() == 2u, "evict: plans used in the last frames are kept");
    Plans::EndFrame(100u + Plans::IdleFrames + 1u);
    Expect(Plans::Lookup(1u, 109u).count == 0u && Plans::Lookup(2u, 109u).count == 1u, "evict: an idle plan is dropped, a used one kept");
    Expect(Plans::Counted(Plans::Count::Evicted) == evictedBefore + 1u, "evict: counted");
    Plans::Clear();
    Expect(Plans::PlanCount() == 0u && Plans::PlanBytes() == 0u, "evict: clear releases every plan and its bytes");
    std::vector<std::shared_ptr<Plans::Plan>> ways;
    for (std::uint64_t frame = 1; frame <= Plans::Ways + 1u; ++frame) {
        ways.push_back(PlanWithList(7u));
        Plans::Store(ways.back(), frame);
    }
    auto found = Plans::Lookup(7u, 10u);
    Expect(found.count == Plans::Ways, "evict: a key holds four ways");
    Expect(std::ranges::none_of(found.plans, [&](const auto& plan) { return plan == ways.front(); }), "evict: the least recently used way is replaced");
    auto same = PlanWithList(7u);
    same->stages[0].program.readList = ways.back()->stages[0].program.readList;
    Plans::Store(same, 11u);
    found = Plans::Lookup(7u, 11u);
    Expect(found.count == Plans::Ways && std::ranges::any_of(found.plans, [&](const auto& plan) { return plan == same; }) && std::ranges::none_of(found.plans, [&](const auto& plan) { return plan == ways.back(); }), "evict: a plan with the same read lists replaces its way");
    Plans::Clear();
    auto marker = std::make_shared<Plans::Plan>();
    marker->key = 8u;
    marker->refusal = "test refusal";
    marker->until = 20u + Plans::RefusalFrames;
    Plans::Store(marker, 20u);
    found = Plans::Lookup(8u, 21u);
    Expect(found.count == 1u && found.plans[0]->refusal != nullptr, "evict: a refused key is marked unplanned");
    found = Plans::Lookup(8u, 20u + Plans::RefusalFrames);
    Expect(found.count == 0u, "evict: the refusal expires and the key may learn again");
    Plans::Clear();
}

ShaderRecompiler::SpirvTarget BufferTarget() {
    static constexpr std::array<std::uint32_t, 6> capabilities{spv::CapabilityShader, spv::CapabilityImageGatherExtended, spv::CapabilityInt64, spv::CapabilityPhysicalStorageBufferAddresses, spv::CapabilityStorageBuffer8BitAccess, spv::CapabilityClipDistance};
    static constexpr std::array<std::string_view, 2> extensions{"SPV_KHR_physical_storage_buffer", "SPV_KHR_8bit_storage"};
    ShaderRecompiler::SpirvTarget target{};
    target.bdaAbiVersion = ShaderRecompiler::BdaAbi::Version;
    target.supportedCapabilities = capabilities;
    target.supportedExtensions = extensions;
    target.vulkanVersion = 0x00401000u;
    target.spirvVersion = 0x00010300u;
    target.subgroupSize = 32u;
    target.fragmentShaderBarycentricEnabled = false;
    return target;
}

void testComputeCalleeReplacement() {
    alignas(256) static constexpr std::array<std::uint32_t, 64> caller{
        0x7e020280u, 0xbe8e0300u, 0xbe8f0301u, 0xbe8e210eu, 0x34040082u, 0xe0701000u, 0x80010102u, 0xbf810000u};
    Page callee{};
    callee.words[0] = 0x4a020285u;
    callee.words[1] = 0xbe80200eu;
    Page output{};
    const auto address = Address(caller.data());
    AgcDriver::QueueState queue;
    queue.shader = {{0x207, 64u}, {0x208, 1u}, {0x209, 1u}, {0x20c, static_cast<std::uint32_t>(address >> 8u)},
                    {0x20d, static_cast<std::uint32_t>(address >> 40u)}, {0x213, 8u << 1u},
                    {0x240, Low(&callee)}, {0x241, High(&callee)}, {0x242, 0u}, {0x243, 0u},
                    {0x244, Low(&output)}, {0x245, High(&output)}, {0x246, 256u}, {0x247, 0x31016facu}};
    const AgcDriver::DriverDetail::ShaderRegistry registry;
    const AgcDriver::Graphics::Context context{};
    const auto target = BufferTarget();
    TemplateTable templates(1u << 20u);
    const ProgramInputs inputs{queue, registry, context, target, false, &templates, false, &target, &target};
    const auto build = [&](ProgramSet& programs) {
        std::string reason;
        if (!BuildComputeProgram(inputs, {1u, 1u, 1u, 0x8041u}, programs, reason)) {
            Expect(false, "compute call refused before dispatch: " + reason);
            return false;
        }
        if (programs.stages.size() != 1u || !programs.stages.front().result) {
            Expect(false, "compute call produced no program");
            return false;
        }
        Expect(std::ranges::any_of(programs.decodeReads, [&](const auto& read) {
            return read.first == Address(&callee) && read.second == 8u;
        }), "compute call omitted the callee from its decode reads");
        return true;
    };
    ProgramSet first, second;
    if (!build(first)) return;
    callee.words[0] = 0x4a020281u;
    if (!build(second)) return;
    Expect(!(first.stages.front().result->spirv.ContentHash() == second.stages.front().result->spirv.ContentHash()),
           "compute call reused the old module after the callee changed at the same address");
}

struct CaptureMemory {
    Page root;
    Page middle;
    Page leaf;
    Page input;
    Page output;
    Page spare;
};

bool HostRead(void*, std::uint64_t address, std::uint32_t* value) {
    std::memcpy(value, reinterpret_cast<const void*>(static_cast<std::uintptr_t>(address)), sizeof(*value));
    return true;
}

void testEquivalenceWithBuilders() {
    const std::vector<std::uint32_t> code{0xf4040200u, 0xfa000000u, 0xbf8cc07fu, 0xf4040284u, 0xfa000008u, 0xbf8cc07fu, 0xf4080305u, 0xfa000010u, 0xbf8cc07fu, 0x34020082u, 0xe0301000u, 0x80030201u, 0xbf8c3f70u, 0xe0701000u, 0x80010201u, 0xbf810000u};
    auto both = std::make_unique<std::array<CaptureMemory, 2>>();
    auto* memory = &(*both)[0];
    auto* moved = &(*both)[1];
    std::array<std::uint32_t, 16> userData{};
    const auto descriptor = [](const Page& page, std::uint32_t bytes) { return std::array<std::uint32_t, 4>{Low(&page), High(&page), bytes, 0x31016facu}; };
    const auto place = [&](CaptureMemory& at, const Page& inputPage) {
        userData[0] = Low(&at.root);
        userData[1] = High(&at.root);
        at.root.words[0] = Low(&at.middle);
        at.root.words[1] = High(&at.middle);
        at.middle.words[2] = Low(&at.leaf);
        at.middle.words[3] = High(&at.leaf);
        const auto input = descriptor(inputPage, 128u);
        std::copy(input.begin(), input.end(), at.leaf.words.begin() + 4);
        std::copy(input.begin(), input.end(), at.root.words.begin() + 8);
        std::copy(input.begin(), input.end(), userData.begin() + 8);
        const auto output = descriptor(at.output, 128u);
        std::copy(output.begin(), output.end(), userData.begin() + 4);
    };
    place(*memory, memory->input);
    std::array<ShaderRecompiler::MemoryRegion, 1> regions{{{Address(code.data()), std::as_bytes(std::span(code))}}};
    ShaderRecompiler::RecompileRequest request{};
    request.shader = {ShaderRecompiler::ShaderStage::Compute, Address(code.data()), code, 0, {}};
    request.context.waveSize = 64;
    request.context.userDataBaseRegister = 0;
    request.context.userData = userData;
    request.context.compute = ShaderRecompiler::ShaderComputeStageInfo{{64u, 1u, 1u}, 0u, {false, false, false}, false, 1u};
    request.context.memory = regions;
    request.target = BufferTarget();
    request.layout.pushConstantSizeBytes = 128;
    request.useCache = false;
    const auto capture = [&] {
        ShaderRecompiler::SrtRuntime runtime{};
        runtime.userData = userData;
        runtime.readMemory = &HostRead;
        return ShaderRecompiler::CaptureResources(request, runtime);
    };
    std::shared_ptr<const ShaderRecompiler::ResourceCapture> learned;
    try {
        learned = capture();
    } catch (const std::exception& error) {
        Expect(false, std::string("builders: capture threw: ") + error.what());
        return;
    }
    const char* refusal = nullptr;
    const auto shape = ReadLists::ShapeFor(learned->plan, static_cast<std::uint32_t>(learned->snapshot.userData.size()), refusal);
    Expect(shape != nullptr, std::string("builders: shape refused: ") + (refusal != nullptr ? refusal : "?"));
    if (shape == nullptr) return;
    const std::array<ShaderRecompiler::MemoryRegion, 3> pages{Region(memory->root), Region(memory->middle), Region(memory->leaf)};
    auto list = ReadLists::Compile(shape, learned->snapshot.userData, pages, &learned->snapshot, refusal);
    Expect(list != nullptr, std::string("builders: compile refused: ") + (refusal != nullptr ? refusal : "?"));
    if (list == nullptr) return;
    const auto result = std::make_shared<ShaderRecompiler::RecompileResult>();
    auto templateShape = std::make_shared<ShaderRecompiler::ResultTemplate>();
    templateShape->result = result;
    templateShape->refillable = true;
    list->capture = learned;
    list->result = result;
    list->templateShape = templateShape;
    list->variant = std::make_shared<ShaderRecompiler::CompiledVariant>();
    ShaderRecompiler::RefillTemplate(*templateShape, learned->snapshot, list->words);
    auto scene = std::make_unique<Scene>();
    auto& s = *scene;
    s.operation.kind = OpKind::Dispatch;
    s.operation.dispatch = {4u, 1u, 1u, 0u, false, 0u};
    s.operation.structure.key = Key;
    s.patch = {{PatchFrom(PatchSource::Shader, 0x240u), userData[0]}};
    s.operation.structure.patchCount = 1u;
    s.shader.insert_or_assign(0x213u, 16u << 1u);
    auto plan = std::make_shared<Plans::Plan>();
    plan->key = Key;
    plan->dispatch = true;
    plan->patchCount = 1u;
    plan->compute = request.context.compute;
    plan->compute->partialThreads = {};
    Plans::PlanStage stage;
    stage.source.snapshot = registered();
    stage.source.address = ProgramAddress;
    stage.source.resourceRegister = 0x213u;
    stage.source.userDataBase = 0x240u;
    stage.source.compute = true;
    stage.program.stage = ShaderRecompiler::ShaderStage::Compute;
    stage.program.codeAddress = ProgramAddress;
    stage.program.readList = list;
    stage.learn.plannable = true;
    plan->stages.push_back(std::move(stage));
    const auto compare = [&](const char* step) {
        for (std::uint32_t word = 0; word < userData.size(); ++word) s.shader.insert_or_assign(0x240u + word, userData[word]);
        s.patch[0].value = userData[0];
        ResolvedDraw replayed;
        auto check = Plans::Check::Count;
        const auto miss = Plans::Replay(*plan, s.Live(), replayed, check);
        ExpectMiss(miss, Plans::Miss::None, std::string("builders, ") + step);
        if (miss != Plans::Miss::None || replayed.stages.empty()) return;
        std::shared_ptr<const ShaderRecompiler::ResourceCapture> full;
        try {
            full = capture();
        } catch (const std::exception& error) {
            Expect(false, std::string("builders: the full capture threw: ") + error.what());
            return;
        }
        ResolvedDraw built{s.operation, {}, {}, true};
        StageProgram program;
        program.stage = ShaderRecompiler::ShaderStage::Compute;
        program.codeAddress = ProgramAddress;
        program.readList = list;
        program.capture = full;
        program.result = result;
        program.variant = list->variant;
        program.shape = templateShape;
        ShaderRecompiler::RefillTemplate(*templateShape, full->snapshot, program.words);
        ReadLists::RunState state;
        ReadLists::GuestPageCache cache;
        Expect(ReadLists::Run(*list, userData, ReadLists::GuestReader(&cache), state) == ReadLists::Outcome::Hit, std::string("builders, ") + step + ": the builders' read list hits");
        ReadLists::AppendReads(*list, state, built.decodeReads);
        for (const auto& [address, size] : built.decodeReads) {
            if (address != 0u && size != 0u) built.uses.push_back({address, size, false});
        }
        std::vector<KnownBufferMemo> known;
        BufferUses(program.variant, full->plan, full->snapshot, built.uses, &known);
        built.stages.push_back({std::move(program), {}, {}, {}, {}, std::move(known)});
        built.imageBegin = built.uses.size();
        const auto difference = Plans::Difference(replayed, built);
        Expect(difference.empty(), std::string("builders, ") + step + ": the replay differs from the full capture in " + difference);
    };
    compare("learning memory");
    *moved = *memory;
    place(*moved, memory->spare);
    compare("every table and the input moved");
}

class TargetBlocks {
public:
    static constexpr std::size_t Bytes = std::size_t{1} << 16u;
    static constexpr std::size_t Count = 8;

    TargetBlocks() : base(static_cast<std::byte*>(::operator new(Bytes * Count, std::align_val_t{Bytes}))) { std::memset(base, 0, Bytes * Count); }
    ~TargetBlocks() { ::operator delete(base, std::align_val_t{Bytes}); }
    TargetBlocks(const TargetBlocks&) = delete;
    TargetBlocks& operator=(const TargetBlocks&) = delete;

    std::uint64_t At(std::size_t block) const { return Address(base + block * Bytes); }

private:
    std::byte* base;
};

struct Targets {
    std::uint64_t colour = 0;
    std::uint64_t depth = 0;
    std::uint64_t stencil = 0;
    std::uint64_t htile = 0;
};

AgcDriver::QueueState TargetQueue(const Targets& at) {
    AgcDriver::QueueState queue;
    queue.userConfig[0x242] = 4;
    queue.userConfig[0x24a] = 0x20;
    queue.context = {
        {0x2d5, 0x2000}, {0x1b6, 0}, {0x1b8, 0}, {0x207, 0}, {0x203, 0x800}, {0x2dc, 0xaa00}, {0x2f8, 0}, {0x292, 2}, {0x293, 0},
        {0x80, 0}, {0x8d, 0}, {0x83, 0xffff}, {0x8c, 0xa}, {0x2f9, 0x2d}, {0x313, 0x6000}, {0x30e, 0xffffffff}, {0x30f, 0xffffffff},
        {0x206, 0x43f}, {0x204, 0x80000}, {0x205, 0x240}, {0x8e, 0xf}, {0x8f, 0xf}, {0x202, 0xcc0010}, {0x1c4, 0}, {0x1c5, 9}, {0x1c3, 4},
        {0x31c, 0x28028}, {0x31b, 0}, {0x31d, 0}, {0x3b0, (63u << 14u) | 3u}, {0x3b8, 0x9000000}, {0x1e0, 0}, {0xc, 0}, {0xd, 0x40040},
        {0x81, 0x80000000}, {0x82, 0x40040}, {0x90, 0x80000000}, {0x91, 0x40040}, {0x94, 0x80000000}, {0x95, 0x40040}, {0x3, 0}, {0xb4, 0},
        {0x000, 0}, {0x002, 0}, {0x007, (1u << 16u) | 3u}, {0x00a, 7}, {0x00b, 0}, {0x010, 0x22900983}, {0x011, 0x20000181},
        {0x200, 0x00700716}, {0x10b, 0x00050050}, {0x10c, 0x01ffff01}, {0x10d, 0x01ffff01},
    };
    queue.context[0xb5] = std::bit_cast<std::uint32_t>(1.0f);
    queue.context[0x10f] = std::bit_cast<std::uint32_t>(32.0f);
    queue.context[0x110] = std::bit_cast<std::uint32_t>(32.0f);
    queue.context[0x111] = std::bit_cast<std::uint32_t>(-2.0f);
    queue.context[0x112] = std::bit_cast<std::uint32_t>(2.0f);
    queue.context[0x113] = std::bit_cast<std::uint32_t>(1.0f);
    queue.context[0x114] = 0;
    const auto base = [&](std::uint32_t low, std::uint32_t high, std::uint64_t address) {
        queue.context[low] = static_cast<std::uint32_t>(address >> 8u);
        queue.context[high] = static_cast<std::uint32_t>(address >> 40u);
    };
    base(0x318, 0x390, at.colour);
    base(0x012, 0x01a, at.depth);
    base(0x014, 0x01c, at.depth);
    base(0x013, 0x01b, at.stencil);
    base(0x015, 0x01d, at.stencil);
    base(0x005, 0x01e, at.htile);
    queue.shader[0x008] = 0x100;
    queue.shader[0x009] = 0;
    return queue;
}

std::uint64_t StructuralKey(const AgcDriver::QueueState& queue, std::vector<PatchWord>& patch) {
    auto keys = std::make_unique<StructKeys>();
    Operation operation;
    operation.kind = OpKind::Draw;
    keys->Draw(operation, {}, queue);
    const auto words = keys->Patch(operation);
    patch.assign(words.begin(), words.end());
    return operation.structure.key;
}

std::optional<AgcDriver::Graphics::State> Decoded(const AgcDriver::QueueState& queue) {
    try {
        return AgcDriver::Graphics::DecodeState(queue);
    } catch (const std::exception&) {
        return std::nullopt;
    }
}

bool LearnTargets(Scene& s, const Targets& at) {
    const auto queue = TargetQueue(at);
    std::optional<AgcDriver::Graphics::State> state;
    try {
        state = AgcDriver::Graphics::DecodeState(queue);
    } catch (const std::exception& error) {
        Expect(false, std::string("targets: the learning registers do not decode: ") + error.what());
        return false;
    }
    s.operation.kind = OpKind::Draw;
    s.operation.structure.key = StructuralKey(queue, s.patch);
    s.operation.structure.patchCount = static_cast<std::uint32_t>(s.patch.size());
    auto& plan = *s.plan;
    plan.key = s.operation.structure.key;
    plan.dispatch = false;
    plan.compute.reset();
    plan.patchCount = static_cast<std::uint32_t>(s.patch.size());
    Plans::LearnPatch(plan, s.patch);
    plan.targetUses.clear();
    TargetUses(*state, plan.targetUses);
    plan.state = std::make_shared<const AgcDriver::Graphics::State>(std::move(*state));
    plan.overlaps.clear();
    ResolvedDraw out;
    auto check = Plans::Check::Count;
    const auto miss = Plans::Replay(plan, s.Live(), out, check);
    if (miss != Plans::Miss::None && miss != Plans::Miss::TargetOverlap) {
        Expect(false, std::string("targets: the learning draw does not replay: ") + MissName(miss));
        return false;
    }
    Plans::OverlapPattern(out, plan.overlaps);
    return true;
}

Plans::Miss ReplayAt(Scene& s, const Targets& at, ResolvedDraw& out, Plans::Check& check, bool* moved = nullptr) {
    const auto key = StructuralKey(TargetQueue(at), s.patch);
    Expect(key == s.plan->key, "targets: moved targets keep the structural key");
    out = {};
    return Plans::Replay(*s.plan, s.Live(), out, check, moved);
}

std::string StateDifference(const AgcDriver::Graphics::State& replayed, const AgcDriver::Graphics::State& built) {
    if (replayed.colors.size() != built.colors.size()) return "colour count";
    for (std::size_t index = 0; index < built.colors.size(); ++index) {
        if (!(replayed.colors[index] == built.colors[index])) return "colour " + std::to_string(index);
    }
    if (replayed.hasColorTarget != built.hasColorTarget || !(replayed.color == built.color)) return "first colour";
    if (replayed.depth.has_value() != built.depth.has_value() || (built.depth && !(*replayed.depth == *built.depth))) return "depth";
    if (replayed.renderExtent.width != built.renderExtent.width || replayed.renderExtent.height != built.renderExtent.height || replayed.samples != built.samples) return "render extent";
    return {};
}

void testMovedTargets() {
    auto scene = MakeScene();
    if (scene == nullptr) return;
    auto& s = *scene;
    TargetBlocks blocks;
    const Targets learned{blocks.At(0), blocks.At(1), blocks.At(2), blocks.At(3)};
    if (!LearnTargets(s, learned)) return;
    const auto& plan = *s.plan;
    Expect(plan.state->colors.size() == 1u && plan.state->depth.has_value() && plan.state->depth->stencilAddress != 0u && plan.state->depth->htileAddress != 0u, "targets: the learning registers decode a colour target and a depth target with stencil and HTILE");
    Expect(plan.overlaps.empty(), "targets: the learned targets overlap nothing");
    Expect(plan.compared.size() == 1u && s.patch[plan.compared[0].first].Source() == PatchSource::UserConfig && plan.addresses.size() >= 12u, "targets: user config 0x24a stays compared and every target base word is an address word");
    for (const auto& address : plan.addresses) Expect(Plans::IsTargetAddress(s.patch[address.position].Index()), "targets: only target base registers are address words");
    ResolvedDraw out;
    auto check = Plans::Check::Count;
    bool moved = true;
    ExpectMiss(ReplayAt(s, learned, out, check, &moved), Plans::Miss::None, "targets: the learning registers replay");
    Expect(!moved && out.state == plan.state && out.targetEnd - out.targetBegin == plan.targetUses.size(), "targets: unmoved targets share the learned state and uses");
    const auto compare = [&](const Targets& at, const std::string& step) {
        ResolvedDraw replayed;
        bool targetsMoved = false;
        const auto miss = ReplayAt(s, at, replayed, check, &targetsMoved);
        ExpectMiss(miss, Plans::Miss::None, "targets, " + step);
        if (miss != Plans::Miss::None) return;
        Expect(targetsMoved && replayed.state != plan.state, "targets, " + step + ": the hit reports moved targets and has its own state");
        const auto built = Decoded(TargetQueue(at));
        Expect(built.has_value(), "targets, " + step + ": the builders decode the moved registers");
        if (!built.has_value() || replayed.state == nullptr) return;
        const auto state = StateDifference(*replayed.state, *built);
        Expect(state.empty(), "targets, " + step + ": the rebuilt state differs from the builders' in " + state);
        std::vector<GuestUse> targets;
        TargetUses(*built, targets);
        const std::vector<GuestUse> rebuilt(replayed.uses.begin() + static_cast<std::ptrdiff_t>(replayed.targetBegin), replayed.uses.begin() + static_cast<std::ptrdiff_t>(replayed.targetEnd));
        Expect(rebuilt == targets, "targets, " + step + ": the rebuilt target uses equal the builders'");
        auto full = replayed;
        full.uses.erase(full.uses.begin() + static_cast<std::ptrdiff_t>(full.targetBegin), full.uses.begin() + static_cast<std::ptrdiff_t>(full.targetEnd));
        full.uses.insert(full.uses.begin() + static_cast<std::ptrdiff_t>(full.targetBegin), targets.begin(), targets.end());
        full.imageBegin = full.imageBegin - (replayed.targetEnd - replayed.targetBegin) + targets.size();
        full.targetEnd = full.targetBegin + targets.size();
        full.state = std::make_shared<const AgcDriver::Graphics::State>(*built);
        full.layout = plan.layout;
        const auto difference = Plans::Difference(replayed, full);
        Expect(difference.empty(), "targets, " + step + ": the replay differs from the builders in " + difference);
        Expect(replayed.layout.split == plan.layout.split && replayed.layout.keys == plan.layout.keys, "targets, " + step + ": the binding layout is the learned one");
    };
    compare({blocks.At(4), learned.depth, learned.stencil, learned.htile}, "colour moved");
    compare({learned.colour, blocks.At(5), blocks.At(6), learned.htile}, "depth and stencil moved");
    compare({blocks.At(7), blocks.At(4), blocks.At(5), blocks.At(6)}, "every target moved");
    compare({learned.colour, learned.depth, learned.stencil, blocks.At(7)}, "HTILE moved");
    auto keyed = learned;
    keyed.colour += 0x100u;
    ExpectMiss(ReplayAt(s, keyed, out, check), Plans::Miss::Check, "targets: a colour base off its 64 KiB block");
    Expect(check == Plans::Check::TargetBits, "targets: the colour base's low bits fail the target bits check");
    keyed = learned;
    keyed.depth += 0x1000u;
    ExpectMiss(ReplayAt(s, keyed, out, check), Plans::Miss::Check, "targets: a depth base off its 64 KiB block");
    Expect(check == Plans::Check::TargetBits, "targets: the depth base's low bits fail the target bits check");
    s.patch.clear();
    auto junk = TargetQueue(learned);
    junk.context[0x390] |= 0x100u;
    Expect(!Decoded(junk).has_value(), "targets: the builders refuse unused high bits of a colour base");
    if (StructuralKey(junk, s.patch) == plan.key) {
        out = {};
        ExpectMiss(Plans::Replay(plan, s.Live(), out, check), Plans::Miss::Check, "targets: unused high bits of a colour base");
        Expect(check == Plans::Check::TargetBits, "targets: unused high bits fail the target bits check");
    }
    auto userConfig = TargetQueue(learned);
    userConfig.userConfig[0x24a] = 0x21;
    static_cast<void>(StructuralKey(userConfig, s.patch));
    out = {};
    ExpectMiss(Plans::Replay(plan, s.Live(), out, check), Plans::Miss::Check, "targets: a changed user-config word");
    Expect(check == Plans::Check::Patch, "targets: user config 0x24a fails the patch check");
    std::vector<PatchWord> ignored;
    for (const auto& [offset, value, what] : {std::tuple{0x31cu, 0x28024u, "format"}, std::tuple{0x3b0u, (31u << 14u) | 3u, "pitch"}, std::tuple{0x31bu, 0u | (1u << 13u), "slice"}}) {
        auto changed = TargetQueue(learned);
        changed.context[offset] = value;
        Expect(StructuralKey(changed, ignored) != plan.key, std::string("targets: a changed ") + what + " changes the structural key, so the plan is not looked up");
    }
    const Targets unmapped{0xffffff0000ull, learned.depth, learned.stencil, learned.htile};
    ExpectMiss(ReplayAt(s, unmapped, out, check), Plans::Miss::Check, "targets: a colour target moved to unmapped memory");
    Expect(check == Plans::Check::TargetMemory && !Decoded(TargetQueue(unmapped)).has_value(), "targets: unmapped memory fails the target memory check, as the builders refuse it");
}

void testTargetOverlaps() {
    auto scene = MakeScene();
    if (scene == nullptr) return;
    auto& s = *scene;
    TargetBlocks blocks;
    auto& learn = s.plan->stages[0].learn;
    learn.imageUses = {{{blocks.At(5), 4096u}, false}};
    const Targets learned{blocks.At(0), blocks.At(1), blocks.At(2), blocks.At(3)};
    if (!LearnTargets(s, learned)) return;
    ResolvedDraw out;
    auto check = Plans::Check::Count;
    const auto overlapsBefore = Plans::Counted(Plans::Miss::TargetOverlap);
    ExpectMiss(ReplayAt(s, {blocks.At(5), learned.depth, learned.stencil, learned.htile}, out, check), Plans::Miss::TargetOverlap, "overlap: a colour target moved onto a sampled image");
    ExpectMiss(ReplayAt(s, {blocks.At(6), learned.depth, learned.stencil, learned.htile}, out, check), Plans::Miss::None, "overlap: a colour target moved next to the sampled image");
    ExpectMiss(ReplayAt(s, {learned.colour, blocks.At(5), learned.stencil, learned.htile}, out, check), Plans::Miss::TargetOverlap, "overlap: a depth target moved onto a sampled image");
    ExpectMiss(ReplayAt(s, {learned.colour, learned.depth, learned.stencil, learned.colour}, out, check), Plans::Miss::TargetOverlap, "overlap: HTILE moved onto the colour target");
    ExpectMiss(ReplayAt(s, {learned.colour, learned.depth, learned.depth, learned.htile}, out, check), Plans::Miss::TargetOverlap, "overlap: stencil moved onto the depth plane");
    Plans::Note(Plans::Miss::TargetOverlap);
    Expect(Plans::Counted(Plans::Miss::TargetOverlap) == overlapsBefore + 1u, "overlap: the miss cause is counted");
    const Targets sampled{blocks.At(5), learned.depth, learned.stencil, learned.htile};
    if (!LearnTargets(s, sampled)) return;
    Expect(!s.plan->overlaps.empty(), "overlap: a colour target on a sampled image learns its overlap");
    ExpectMiss(ReplayAt(s, sampled, out, check), Plans::Miss::None, "overlap: the learned overlap replays");
    ExpectMiss(ReplayAt(s, {blocks.At(6), learned.depth, learned.stencil, learned.htile}, out, check), Plans::Miss::TargetOverlap, "overlap: a target moved off the sampled image it overlapped");
    std::vector<std::uint32_t> pattern;
    Plans::OverlapPattern(out, pattern);
    Expect(pattern.empty(), "overlap: the moved draw has no overlap");
}

std::uint64_t IndirectKey(const AgcDriver::QueueState& queue, std::span<const std::uint32_t> packet, std::vector<PatchWord>& patch) {
    auto keys = std::make_unique<StructKeys>();
    Operation operation;
    operation.kind = OpKind::DrawIndirect;
    keys->Draw(operation, packet, queue);
    const auto words = keys->Patch(operation);
    patch.assign(words.begin(), words.end());
    return operation.structure.key;
}

std::optional<DrawFacts> IndirectFacts(const AgcDriver::QueueState& queue, std::span<const std::uint32_t> packet) {
    try {
        const auto draw = AgcDriver::Pm4::ResolveDraw(packet, queue);
        DrawFacts facts{draw.indexAddress, draw.indexCount, draw.indexSize, draw.instanceCount, draw.flags, draw.firstVertex, draw.firstInstance, draw.indexed, draw.indirect.has_value()};
        if (draw.indirect) {
            facts.indirectAddress = draw.indirect->arguments;
            facts.indirectBytes = draw.indirect->RangeBytes();
            if (draw.indirect->countIndirect) facts.countAddress = draw.indirect->countAddress;
        }
        return facts;
    } catch (const std::exception& error) {
        Expect(false, std::string("indirect: the draw packet does not resolve: ") + error.what());
        return std::nullopt;
    }
}

void testIndirectDraws() {
    Operation gated;
    gated.kind = OpKind::DrawIndirect;
    gated.draw.indirect = true;
    gated.structure.key = Key;
    gated.structure.patchCount = 3u;
    Expect(Plans::IsIndirectDraw(gated), "indirect: an indirect draw kind is an indirect draw");
    ExpectMiss(Plans::Gate(gated, 3u, false), Plans::Miss::GpuWritten, "indirect: with indirect plans off an indirect draw is refused as GPU-written");
    ExpectMiss(Plans::Gate(gated, 3u, true), Plans::Miss::None, "indirect: with indirect plans on an indirect draw passes the gate");
    ExpectMiss(Plans::Gate(gated, 3u), Plans::Miss::None, "indirect: indirect plans are on by default");
    auto scene = MakeScene();
    if (scene == nullptr) return;
    auto& s = *scene;
    TargetBlocks blocks;
    const Targets at{blocks.At(0), blocks.At(1), blocks.At(2), blocks.At(3)};
    auto arguments = std::make_unique<std::array<Page, 2>>();
    auto queue = TargetQueue(at);
    queue.drawIndirectBase = Address(&(*arguments)[0]);
    const std::array<std::uint32_t, 5> learnedPacket{0xc0032400u, 0x40u, 0u, 0u, 2u};
    const auto state = Decoded(queue);
    const auto facts = IndirectFacts(queue, learnedPacket);
    Expect(state.has_value(), "indirect: the learning registers decode");
    if (!state.has_value() || !facts.has_value()) return;
    Expect(facts->indirect && facts->indirectAddress == queue.drawIndirectBase + 0x40u && facts->indirectBytes == 16u && facts->countAddress == 0u, "indirect: the draw's argument range is its base plus the packet offset, one 16-byte record");
    s.operation.kind = OpKind::DrawIndirect;
    s.operation.draw = *facts;
    s.operation.structure.key = IndirectKey(queue, learnedPacket, s.patch);
    s.operation.structure.patchCount = static_cast<std::uint32_t>(s.patch.size());
    ExpectMiss(Plans::Gate(s.operation, s.patch.size()), Plans::Miss::None, "indirect: the decoded indirect draw passes the gate");
    auto& plan = *s.plan;
    plan.key = s.operation.structure.key;
    plan.dispatch = false;
    plan.compute.reset();
    plan.patchCount = static_cast<std::uint32_t>(s.patch.size());
    Plans::LearnPatch(plan, s.patch);
    plan.targetUses.clear();
    TargetUses(*state, plan.targetUses);
    plan.state = std::make_shared<const AgcDriver::Graphics::State>(*state);
    plan.overlaps.clear();
    ResolvedDraw learned;
    auto check = Plans::Check::Count;
    ExpectMiss(Plans::Replay(plan, s.Live(), learned, check), Plans::Miss::None, "indirect: the learning draw replays");
    Plans::OverlapPattern(learned, plan.overlaps);
    const auto learnedArguments = facts->indirectAddress;
    Expect(!learned.uses.empty() && learned.uses[0] == GuestUse{learnedArguments, 16u, false} && learned.complete, "indirect: the argument range is the draw's first use");
    for (const auto& [position, word] : plan.compared) Expect(word.Source() != PatchSource::Packet && word.Source() != PatchSource::Scalar, "indirect: no argument offset or base word is compared");
    const std::array<std::uint32_t, 5> movedPacket{0xc0032400u, 0x180u, 0u, 0u, 2u};
    queue.drawIndirectBase = Address(&(*arguments)[1]);
    const auto learnedPatch = s.patch;
    Expect(IndirectKey(queue, movedPacket, s.patch) == plan.key, "indirect: a moved argument base and offset keep the structural key");
    Expect(s.patch != learnedPatch, "indirect: the moved argument base and offset are patch words");
    const auto movedFacts = IndirectFacts(queue, movedPacket);
    if (!movedFacts.has_value()) return;
    s.operation.draw = *movedFacts;
    ResolvedDraw replayed;
    ExpectMiss(Plans::Replay(plan, s.Live(), replayed, check), Plans::Miss::None, "indirect: the plan replays with a moved argument address");
    const auto movedArguments = movedFacts->indirectAddress;
    Expect(Uses(replayed, movedArguments, 16u) && !Uses(replayed, learnedArguments, 16u), "indirect: the replay reads the moved argument range");
    ResolvedDraw full{s.operation, {}, {}, true};
    full.uses.push_back({movedFacts->indirectAddress, movedFacts->indirectBytes, false});
    full.uses.insert(full.uses.end(), learned.uses.begin() + 1, learned.uses.end());
    full.decodeReads = learned.decodeReads;
    full.targetBegin = learned.targetBegin;
    full.targetEnd = learned.targetEnd;
    full.imageBegin = learned.imageBegin;
    full.stages = learned.stages;
    full.state = learned.state;
    full.layout = learned.layout;
    const auto difference = Plans::Difference(replayed, full);
    Expect(difference.empty(), "indirect: the replay differs from the full resolve's argument range and learned remainder in " + difference);
    for (auto& page : *arguments) page.words.fill(0xdeadbeefu);
    ResolvedDraw rewritten;
    ExpectMiss(Plans::Replay(plan, s.Live(), rewritten, check), Plans::Miss::None, "indirect: new argument words replay");
    Expect(Plans::Difference(replayed, rewritten).empty(), "indirect: the resolve does not depend on the argument words");
    const auto rewrittenFacts = IndirectFacts(queue, movedPacket);
    Expect(rewrittenFacts.has_value() && rewrittenFacts->indirectAddress == movedFacts->indirectAddress && rewrittenFacts->indirectBytes == movedFacts->indirectBytes && rewrittenFacts->instanceCount == movedFacts->instanceCount && rewrittenFacts->indexCount == movedFacts->indexCount, "indirect: the decoded draw facts do not read the argument words");

    constexpr std::uint32_t VertexWord = 5u;
    constexpr std::uint32_t InstanceWord = 6u;
    constexpr std::uint32_t UserData = 0x240u;
    auto folded = std::make_shared<ShaderRecompiler::RecompileResult>(*plan.stages.front().program.result);
    folded->vertexOffsetSgpr = static_cast<std::int32_t>(8u + VertexWord);
    folded->instanceOffsetSgpr = static_cast<std::int32_t>(8u + InstanceWord);
    plan.stages.front().program.result = folded;
    s.list->result = folded;
    const auto replayWith = [&](std::uint32_t vertex, std::uint32_t instance) {
        s.userData[VertexWord] = vertex;
        s.userData[InstanceWord] = instance;
        s.Load();
        ResolvedDraw draw;
        ExpectMiss(Plans::Replay(plan, s.Live(), draw, check), Plans::Miss::None, "offsets: new offset words replay");
        return draw;
    };
    const auto indirectDraw = [](std::uint32_t vertexLocation, std::uint32_t instanceLocation) {
        AgcDriver::Pm4::DrawParameters draw{0, 3, 4, 0, 0, true};
        draw.indirect.emplace();
        draw.indirect->recordBytes = 20u;
        draw.indirect->count = 1u;
        draw.indirect->baseVertexLocation = vertexLocation;
        draw.indirect->startInstanceLocation = instanceLocation;
        draw.indirect->drawIndexLocation = 0x280u;
        return draw;
    };
    using Rule = AgcDriver::Pm4::DrawParameters::IndirectDraw::Rule;
    for (const auto& [vertex, instance] : {std::pair{4u, 1u}, std::pair{260u, 7u}}) {
        const auto draw = replayWith(vertex, instance);
        AgcDriver::Pm4::DrawParameters direct{0, 3, 4, 1, 0, true};
        direct.firstVertex = 10u;
        Expect(ApplyDrawOffsets(draw, direct) == nullptr, "offsets: valid draw accepted");
        Expect(direct.firstVertex == 10u + vertex && direct.firstInstance == instance, "offsets: a replayed direct draw takes its own user words, not the learning draw's");
        auto unnamed = indirectDraw(0x280u, 0x280u);
        Expect(ApplyDrawOffsets(draw, unnamed) == nullptr, "offsets: valid draw accepted");
        Expect(unnamed.indirect->vertexRule == Rule::Constant && unnamed.indirect->vertexConstant == vertex && unnamed.indirect->instanceRule == Rule::Constant && unnamed.indirect->instanceConstant == instance, "offsets: an indirect draw that names no registers draws with its user words");
        auto named = indirectDraw(UserData + VertexWord, UserData + InstanceWord);
        Expect(ApplyDrawOffsets(draw, named) == nullptr, "offsets: valid draw accepted");
        Expect(named.indirect->vertexRule == Rule::InPlace && named.indirect->instanceRule == Rule::InPlace, "offsets: an indirect draw that names the folded registers draws with each record's values");
        auto crossed = indirectDraw(UserData + InstanceWord, 0x280u);
        Expect(ApplyDrawOffsets(draw, crossed) != nullptr, "offsets: crossed register refused");
        Expect(crossed.indirect->vertexRule == Rule::Constant && crossed.indirect->vertexConstant == vertex, "offsets: a base vertex written to another register does not replace the folded one");
    }
    auto unfolded = std::make_shared<ShaderRecompiler::RecompileResult>(*folded);
    unfolded->vertexOffsetSgpr = -1;
    unfolded->instanceOffsetSgpr = -1;
    plan.stages.front().program.result = unfolded;
    s.list->result = unfolded;
    const auto plain = replayWith(33u, 2u);
    AgcDriver::Pm4::DrawParameters direct{0, 3, 4, 1, 0, true};
    direct.firstVertex = 10u;
    Expect(ApplyDrawOffsets(plain, direct) == nullptr, "offsets: valid draw accepted");
    Expect(direct.firstVertex == 10u && direct.firstInstance == 0u, "offsets: a program that adds its user words itself gets no second offset from the draw");
    auto named = indirectDraw(UserData + VertexWord, UserData + InstanceWord);
    Expect(ApplyDrawOffsets(plain, named) == nullptr, "offsets: valid draw accepted");
    Expect(named.indirect->vertexRule == Rule::Constant && named.indirect->vertexConstant == 0u && named.indirect->instanceRule == Rule::Constant && named.indirect->instanceConstant == 0u, "offsets: an indirect draw of such a program adds no offset either");

    const auto refused = [&](ShaderRecompiler::RecompileResult result, const AgcDriver::Pm4::DrawParameters& draw, bool firstInstance = true) {
        auto program = plain;
        program.stages.front().program.result = std::make_shared<ShaderRecompiler::RecompileResult>(std::move(result));
        auto parameters = draw;
        return ApplyDrawOffsets(program, parameters) != nullptr || (!firstInstance && NeedsIndirectFirstInstance(parameters));
    };
    const auto bothNamed = indirectDraw(UserData + VertexWord, UserData + InstanceWord);
    const auto noneNamed = indirectDraw(0x280u, 0x280u);
    Expect(!refused(*folded, bothNamed) && !refused(*folded, noneNamed), "offsets: records that write the folded registers, or none, are drawn");
    auto observed = *folded;
    observed.instanceOffsetShared = true;
    Expect(refused(observed, bothNamed), "offsets: do not expose stale registers to other shader instructions");
    auto missing = *folded;
    missing.vertexOffsetSgpr = 100;
    Expect(refused(missing, noneNamed), "offsets: a missing user word is refused");
    plan.stages.front().program.result = folded;
    s.list->result = folded;
    auto limit = replayWith(1u, 0u);
    direct.firstVertex = 0x7fffffffu;
    Expect(ApplyDrawOffsets(limit, direct) != nullptr, "offsets: signed indexed overflow refused");
    direct.firstVertex = 0xffffffffu;
    direct.indexed = false;
    Expect(ApplyDrawOffsets(limit, direct) != nullptr, "offsets: unsigned vertex overflow refused");
    direct.indexed = true;
    Expect(ApplyDrawOffsets(limit, direct) == nullptr && direct.firstVertex == 0u, "offsets: negative indexed base is signed");
    Expect(refused(*folded, indirectDraw(UserData + InstanceWord, UserData + VertexWord)), "offsets: records that write another register than the fetch adds are refused");
    auto conflict = *folded;
    conflict.vertexOffsetSgpr = -1;
    conflict.vertexOffsetConflict = true;
    Expect(refused(conflict, bothNamed) && !refused(conflict, noneNamed), "offsets: fetches that disagree on the offset register are refused only when records write one");
    auto reads = *unfolded;
    reads.userDataRegisterReads = std::uint64_t{1} << VertexWord;
    Expect(refused(reads, bothNamed) && !refused(reads, noneNamed), "offsets: a shader that reads a register the records write is refused");
    reads.userDataRegisterReads = 0u;
    Expect(!refused(reads, bothNamed), "offsets: registers nobody reads do not matter");
    Expect(!refused(reads, bothNamed, false), "offsets: a start instance nobody adds is overwritten with 0, which every device takes");
    auto shifted = bothNamed;
    shifted.indexed = false;
    shifted.indirect->indxOffset = 4u;
    Expect(refused(*folded, shifted), "offsets: an index offset beside a base vertex from each record is refused");
    shifted.indexed = true;
    Expect(!refused(*folded, shifted), "offsets: an indexed draw ignores the index offset");
    Expect(refused(*folded, bothNamed, false) && !refused(*unfolded, noneNamed, false), "offsets: a first instance is refused on a device without one in indirect draws");
}

void benchmarkTargets() {
    auto scene = MakeScene();
    if (scene == nullptr) return;
    auto& s = *scene;
    TargetBlocks blocks;
    const Targets learned{blocks.At(0), blocks.At(1), blocks.At(2), blocks.At(3)};
    if (!LearnTargets(s, learned)) return;
    std::vector<PatchWord> same;
    std::vector<PatchWord> moved;
    static_cast<void>(StructuralKey(TargetQueue(learned), same));
    static_cast<void>(StructuralKey(TargetQueue({blocks.At(4), blocks.At(5), blocks.At(6), blocks.At(7)}), moved));
    constexpr int Rounds = 100000;
    const auto measure = [&](const std::vector<PatchWord>& patch, const char* what) {
        s.patch = patch;
        const auto live = s.Live();
        int hits = 0;
        const auto start = std::chrono::steady_clock::now();
        for (int round = 0; round < Rounds; ++round) {
            ResolvedDraw out;
            auto check = Plans::Check::Count;
            if (Plans::Replay(*s.plan, live, out, check) == Plans::Miss::None) {
                auto resolved = std::make_shared<const ResolvedDraw>(std::move(out));
                hits += resolved->state != nullptr ? 1 : 0;
            }
        }
        Expect(hits == Rounds, std::string("benchmark: every draw round replays (") + what + ")");
        return std::chrono::duration<double, std::nano>(std::chrono::steady_clock::now() - start).count() / Rounds;
    };
    static_cast<void>(measure(same, "warm"));
    const auto unchanged = measure(same, "learned targets");
    const auto relocated = measure(moved, "moved targets");
    std::printf("[replay-bench] one-stage draw with a colour target and depth, stencil and HTILE: %.0f ns a replay with the learned targets, %.0f ns with every target moved\n", unchanged, relocated);
    Expect(unchanged < 50000.0 && relocated < 50000.0, "benchmark: a draw replay takes under 50 us");
}

void benchmark() {
    auto scene = MakeScene();
    if (scene == nullptr) return;
    auto& s = *scene;
    Plans::Clear();
    Plans::Store(s.plan, 1u);
    constexpr int Rounds = 100000;
    const auto measure = [&](const char* what) {
        const auto start = std::chrono::steady_clock::now();
        int hits = 0;
        const auto live = s.Live();
        for (int round = 0; round < Rounds; ++round) {
            const auto found = Plans::Lookup(Key, 1u);
            ResolvedDraw out;
            auto check = Plans::Check::Count;
            if (found.count != 0u && Plans::Replay(*found.plans[0], live, out, check) == Plans::Miss::None) {
                auto resolved = std::make_shared<const ResolvedDraw>(std::move(out));
                hits += resolved->stages.size() == 1u ? 1 : 0;
            }
        }
        Expect(hits == Rounds, std::string("benchmark: every round replays (") + what + ")");
        return std::chrono::duration<double, std::nano>(std::chrono::steady_clock::now() - start).count() / Rounds;
    };
    static_cast<void>(measure("warm"));
    const auto unchanged = measure("unchanged");
    MoveTable(s);
    const auto moved = measure("moved");
    std::printf("[replay-bench] one-stage dispatch, %zu reads: %.0f ns a replay with the learned memory, %.0f ns with a moved table\n", s.list->reads.size(), unchanged, moved);
    Expect(unchanged < 50000.0 && moved < 50000.0, "benchmark: a replay takes under 50 us");
    Plans::Clear();
}

}

int main() {
    testLearnThenHit();
    testKeyChanges();
    testGpuWritten();
    testSync();
    testImagesAndOwners();
    testOrder();
    testPoisonAndDifference();
    testEviction();
    testEquivalenceWithBuilders();
    testComputeCalleeReplacement();
    testMovedTargets();
    testTargetOverlaps();
    testIndirectDraws();
    benchmark();
    benchmarkTargets();
    if (failures != 0) {
        std::fprintf(stderr, "%d failures\n", failures);
        return 1;
    }
    std::printf("replay: all passed\n");
    return 0;
}
