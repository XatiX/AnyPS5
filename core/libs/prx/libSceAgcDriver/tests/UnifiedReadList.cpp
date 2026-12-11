#include "prx/libSceAgcDriver/Unified/include/ReadLists.hpp"
#include "prx/libSceAgcDriver/Unified/include/MemoryCore.hpp"
#include "Optimization/ResourceProgram.hpp"
#include "BdaAbi.hpp"
#include "Recompiler.hpp"
#include <spirv/unified1/spirv.hpp>
#include <algorithm>
#include <array>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <exception>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <vector>

using namespace AgcDriver::Unified;
using namespace AgcDriver::Unified::ReadLists;

namespace {

int failures = 0;

void Expect(bool condition, const std::string& what) {
    if (condition) return;
    std::fprintf(stderr, "FAIL: %s\n", what.c_str());
    ++failures;
}

const char* OutcomeName(Outcome outcome) {
    switch (outcome) {
        case Outcome::Hit: return "hit";
        case Outcome::KeyChanged: return "key changed";
        case Outcome::ImageMoved: return "image moved";
        case Outcome::GpuOwned: return "GPU-owned";
        case Outcome::Unreadable: return "unreadable";
        case Outcome::Unsafe: return "unsafe";
        case Outcome::ShortUserData: return "short user data";
        default: return "?";
    }
}

void ExpectOutcome(Outcome got, Outcome wanted, const std::string& what) {
    Expect(got == wanted, what + ": got " + OutcomeName(got) + ", wanted " + OutcomeName(wanted));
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

    std::uint32_t Add(GraphNode node) {
        graph.nodes.push_back(node);
        return static_cast<std::uint32_t>(graph.nodes.size() - 1u);
    }
    std::uint32_t Const(std::uint64_t value) {
        GraphNode node;
        node.op = NodeOp::Const;
        node.immediate = value;
        return Add(node);
    }
    std::uint32_t User(std::uint32_t word) {
        GraphNode node;
        node.op = NodeOp::UserData;
        node.immediate = word;
        return Add(node);
    }
    std::uint32_t Read(std::uint32_t lo, std::uint32_t hi, std::int64_t immediate) {
        GraphNode node;
        node.op = NodeOp::Read;
        node.argumentCount = 3;
        node.arguments = {lo, hi, Const(0), 0u, 0u};
        node.immediate = static_cast<std::uint64_t>(immediate);
        return Add(node);
    }
    std::uint32_t Based(std::int32_t word, std::uint32_t hi, std::int64_t immediate) {
        GraphNode node;
        node.op = NodeOp::Read;
        node.argumentCount = 3;
        node.baseWord = word;
        node.arguments = {User(static_cast<std::uint32_t>(word)), hi, Const(0), 0u, 0u};
        node.immediate = static_cast<std::uint64_t>(immediate);
        return Add(node);
    }
    std::uint32_t BufferRead(std::uint32_t lo, std::uint32_t hi, std::uint32_t records, std::uint32_t word3, std::uint64_t immediate) {
        GraphNode node;
        node.op = NodeOp::ReadConstBuffer;
        node.argumentCount = 5;
        node.arguments = {lo, hi, Const(0), records, word3};
        node.immediate = immediate;
        return Add(node);
    }
    std::uint32_t Opaque(std::initializer_list<std::uint32_t> arguments) {
        GraphNode node;
        node.op = NodeOp::Opaque;
        for (const auto argument : arguments) node.arguments[node.argumentCount++] = argument;
        return Add(node);
    }
    std::uint32_t Binary(NodeOp op, std::uint32_t left, std::uint32_t right) {
        GraphNode node;
        node.op = op;
        node.argumentCount = 2;
        node.arguments = {left, right, 0u, 0u, 0u};
        return Add(node);
    }
    void Output(Role role, std::uint32_t index, std::uint32_t dword, std::uint32_t node) { graph.outputs.push_back({role, index, dword, node}); }
    void Gated(Role role, std::uint32_t index, std::uint32_t dword, std::uint32_t node, std::uint32_t gate) { graph.outputs.push_back({role, index, dword, node, gate, NoGate}); }

    ReadGraph graph;
};

std::shared_ptr<ReadList> Learn(ReadGraph graph, std::span<const std::uint32_t> userData, std::span<const ShaderRecompiler::MemoryRegion> memory, const char* what) {
    const char* refusal = nullptr;
    const auto shape = Classify(std::move(graph), refusal);
    Expect(shape != nullptr, std::string(what) + ": classify refused: " + (refusal != nullptr ? refusal : "?"));
    if (shape == nullptr) return nullptr;
    auto list = Compile(shape, userData, memory, nullptr, refusal);
    Expect(list != nullptr, std::string(what) + ": compile refused: " + (refusal != nullptr ? refusal : "?"));
    return list;
}

Outcome RunGuest(const ReadList& list, std::span<const std::uint32_t> userData, RunState& state) {
    GuestPageCache cache;
    return Run(list, userData, GuestReader(&cache), state);
}

struct ChaseLayout {
    Page first;
    Page second;
    Page third;
    Page moved;
    std::array<std::uint32_t, 8> userData{};
    std::uint32_t bufferBase = 0;

    void Point(Page& table, std::uint32_t index, const Page& to) {
        table.words[index] = Low(&to);
        table.words[index + 1u] = High(&to);
    }
    void Descriptor(Page& table, std::uint32_t at, std::uint32_t base, std::uint32_t high, std::uint32_t size, std::uint32_t format) {
        table.words[at] = base;
        table.words[at + 1u] = high;
        table.words[at + 2u] = size;
        table.words[at + 3u] = format;
    }
};

ReadGraph ChaseGraph() {
    Graph graph(8);
    const auto pointerLow = graph.Based(0, graph.User(1), 0);
    const auto pointerHigh = graph.Based(0, graph.User(1), 4);
    const auto nextLow = graph.Read(pointerLow, pointerHigh, 8);
    const auto nextHigh = graph.Read(pointerLow, pointerHigh, 12);
    for (std::uint32_t dword = 0; dword < 4u; ++dword) graph.Output(Role::Buffer, 0, dword, graph.Read(nextLow, nextHigh, 0x10 + dword * 4));
    for (std::uint32_t dword = 0; dword < 8u; ++dword) graph.Output(Role::Image, 0, dword, graph.Read(nextLow, nextHigh, 0x40 + dword * 4));
    graph.Output(Role::Sampler, 0, 0, graph.User(2));
    graph.Output(Role::Flat, 0, 0, graph.User(4));
    graph.Output(Role::Flat, 1, 0, graph.Read(nextLow, nextHigh, 0x80));
    return graph.graph;
}

void FillChase(ChaseLayout& layout) {
    layout.userData = {Low(&layout.first), High(&layout.first), 0x1234u, 0x5555u, 0xabcdu, 0, 0, 0};
    layout.Point(layout.first, 0, layout.second);
    layout.Point(layout.second, 2, layout.third);
    layout.Descriptor(layout.third, 4, 0x10000000u, 0x00200012u, 0x100u, 0x31016facu);
    for (std::uint32_t word = 0; word < 8u; ++word) layout.third.words[16u + word] = 0x1000u * (word + 1u);
    layout.third.words[32] = 0x7777u;
}

ShaderRecompiler::ResourceSnapshot SnapshotOf(const ChaseLayout& layout) {
    ShaderRecompiler::ResourceSnapshot snapshot;
    snapshot.userData.assign(layout.userData.begin(), layout.userData.end());
    snapshot.buffers.resize(1);
    snapshot.buffers[0].dwordCount = 4;
    for (std::uint32_t dword = 0; dword < 4u; ++dword) snapshot.buffers[0].dwords[dword] = layout.third.words[4u + dword];
    snapshot.images.resize(1);
    snapshot.images[0].dwordCount = 8;
    for (std::uint32_t dword = 0; dword < 8u; ++dword) snapshot.images[0].dwords[dword] = layout.third.words[16u + dword];
    snapshot.flattenedSrt = {layout.userData[4], layout.third.words[32]};
    return snapshot;
}

void testHitWithNewAddresses() {
    auto layout = std::make_unique<ChaseLayout>();
    FillChase(*layout);
    const std::array<ShaderRecompiler::MemoryRegion, 3> memory{Region(layout->first), Region(layout->second), Region(layout->third)};
    auto list = Learn(ChaseGraph(), layout->userData, memory, "chase");
    if (list == nullptr) return;
    Expect(list->reads.size() == 17u, "chase: 17 reads, got " + std::to_string(list->reads.size()));
    RunState state;
    ExpectOutcome(RunGuest(*list, layout->userData, state), Outcome::Hit, "chase: same memory");
    Expect(!state.changed, "chase: same memory changes nothing");
    layout->moved = layout->third;
    layout->moved.words[4] = 0x20000000u;
    layout->moved.words[5] = 0x00200034u;
    layout->moved.words[32] = 0x8888u;
    layout->Point(layout->second, 2, layout->moved);
    layout->userData[4] = 0xbeefu;
    ExpectOutcome(RunGuest(*list, layout->userData, state), Outcome::Hit, "chase: moved table and new base");
    Expect(state.changed, "chase: moved table is a change");
    auto snapshot = SnapshotOf(*layout);
    snapshot.buffers[0].dwords = {};
    snapshot.flattenedSrt = {0u, 0u};
    Apply(*list, state, snapshot);
    Expect(snapshot.buffers[0].dwords[0] == 0x20000000u && snapshot.buffers[0].dwords[1] == 0x00200034u, "chase: new base patched into the buffer");
    Expect(snapshot.buffers[0].dwords[2] == 0x100u && snapshot.buffers[0].dwords[3] == 0x31016facu, "chase: key fields patched as learned");
    Expect(snapshot.flattenedSrt[0] == 0xbeefu && snapshot.flattenedSrt[1] == 0x8888u, "chase: flat words passed through");
    Expect(snapshot.userData[4] == 0xbeefu, "chase: user data copied");
    std::vector<std::pair<std::uint64_t, std::uint64_t>> reads;
    AppendReads(*list, state, reads);
    const auto covers = [&](const Page& page) { return std::ranges::any_of(reads, [&](const auto& read) { return read.first >= Address(&page) && read.first < Address(&page) + sizeof(Page); }); };
    Expect(covers(layout->moved) && !covers(layout->third), "chase: decode reads follow the moved table");
}

void testKeyWords() {
    auto layout = std::make_unique<ChaseLayout>();
    FillChase(*layout);
    const std::array<ShaderRecompiler::MemoryRegion, 3> memory{Region(layout->first), Region(layout->second), Region(layout->third)};
    const auto list = Learn(ChaseGraph(), layout->userData, memory, "keys");
    if (list == nullptr) return;
    RunState state;
    struct Change {
        const char* what;
        std::uint32_t* word;
        std::uint32_t value;
        Outcome outcome;
    };
    auto& third = layout->third.words;
    const std::array<Change, 13> changes{{
        {"V# base low aligned", &third[4], 0x10000100u, Outcome::Hit},
        {"V# base high bits", &third[5], 0x00200099u, Outcome::Hit},
        {"V# base misalignment", &third[4], 0x10000001u, Outcome::KeyChanged},
        {"V# base to zero", &third[4], 0u, Outcome::KeyChanged},
        {"V# stride", &third[5], 0x00300012u, Outcome::KeyChanged},
        {"V# size", &third[6], 0x200u, Outcome::KeyChanged},
        {"V# format", &third[7], 0x31016fadu, Outcome::KeyChanged},
        {"T# base", &third[16], 0x9000u, Outcome::ImageMoved},
        {"T# base high byte", &third[17], 0x2001u, Outcome::ImageMoved},
        {"T# format", &third[17], 0x3000u, Outcome::KeyChanged},
        {"T# size", &third[18], 0x1u, Outcome::KeyChanged},
        {"key user word", &layout->userData[2], 0x1235u, Outcome::KeyChanged},
        {"unused user word", &layout->userData[3], 0x6666u, Outcome::Hit},
    }};
    for (const auto& change : changes) {
        const auto before = *change.word;
        *change.word = change.value;
        ExpectOutcome(RunGuest(*list, layout->userData, state), change.outcome, std::string("keys: ") + change.what);
        *change.word = before;
    }
    ExpectOutcome(RunGuest(*list, layout->userData, state), Outcome::Hit, "keys: restored");
}

void testPointerChase() {
    auto layout = std::make_unique<ChaseLayout>();
    FillChase(*layout);
    const std::array<ShaderRecompiler::MemoryRegion, 3> memory{Region(layout->first), Region(layout->second), Region(layout->third)};
    const auto list = Learn(ChaseGraph(), layout->userData, memory, "levels");
    if (list == nullptr) return;
    auto second = std::make_unique<Page>(layout->second);
    auto third = std::make_unique<Page>(layout->third);
    auto first = std::make_unique<Page>(layout->first);
    third->words[4] = 0x30000000u;
    second->words[2] = Low(third.get());
    second->words[3] = High(third.get());
    first->words[0] = Low(second.get());
    first->words[1] = High(second.get());
    auto userData = layout->userData;
    userData[0] = Low(first.get());
    userData[1] = High(first.get());
    RunState state;
    ExpectOutcome(RunGuest(*list, userData, state), Outcome::Hit, "levels: all three tables moved");
    ShaderRecompiler::ResourceSnapshot snapshot = SnapshotOf(*layout);
    Apply(*list, state, snapshot);
    Expect(snapshot.buffers[0].dwords[0] == 0x30000000u, "levels: base read through two moved pointers");
    Expect(state.addresses[0] == Address(first.get()) && state.addresses[2] == Address(second.get()) + 8u, "levels: reads follow each moved pointer");
}

void testGpuOwnedRead() {
    auto layout = std::make_unique<ChaseLayout>();
    FillChase(*layout);
    const std::array<ShaderRecompiler::MemoryRegion, 3> memory{Region(layout->first), Region(layout->second), Region(layout->third)};
    const auto list = Learn(ChaseGraph(), layout->userData, memory, "owned");
    if (list == nullptr) return;
    auto& written = AgcDriver::Unified::MemoryCore::Get().Written();
    const auto address = Address(&layout->third.words[4]);
    static_cast<void>(written.Note(address, 16u, 1u));
    RunState state;
    ExpectOutcome(RunGuest(*list, layout->userData, state), Outcome::GpuOwned, "owned: a GPU-written V#");
    static_cast<void>(written.Discard(address, 16u));
    ExpectOutcome(RunGuest(*list, layout->userData, state), Outcome::Hit, "owned: landed again");
}

void testRefusals() {
    auto layout = std::make_unique<ChaseLayout>();
    FillChase(*layout);
    const std::array<ShaderRecompiler::MemoryRegion, 2> partial{Region(layout->first), Region(layout->second)};
    const char* refusal = nullptr;
    const auto shape = Classify(ChaseGraph(), refusal);
    Expect(shape != nullptr && Compile(shape, layout->userData, partial, nullptr, refusal) == nullptr && refusal != nullptr && std::string_view(refusal) == "a read the capture did not make", "refusal: a read outside the captured memory");
    Graph failing(4);
    GraphNode fail;
    failing.Output(Role::Flat, 0, 0, failing.Opaque({failing.Add(fail)}));
    Expect(Classify(failing.graph, refusal) == nullptr && refusal != nullptr, "refusal: a failing node");
    Graph wide(4);
    wide.Output(Role::Flat, 0, 0, wide.User(9));
    Expect(Classify(wide.graph, refusal) == nullptr, "refusal: a user word past the count");
    auto snapshotted = SnapshotOf(*layout);
    snapshotted.buffers[0].dwords[2] = 0x999u;
    const std::array<ShaderRecompiler::MemoryRegion, 3> memory{Region(layout->first), Region(layout->second), Region(layout->third)};
    Expect(Compile(shape, layout->userData, memory, &snapshotted, refusal) == nullptr, "refusal: an output the capture did not produce");
    const auto own = SnapshotOf(*layout);
    Expect(Compile(shape, layout->userData, memory, &own, refusal) != nullptr, "refusal: the capture's own outputs compile");
    ShaderRecompiler::ResourceSnapshot poisoned;
    poisoned.srtPoison.resize(1);
    Expect(Ineligible(poisoned) != nullptr, "refusal: poisoned reads are ineligible");
}

void testConstantBuffer() {
    auto page = std::make_unique<Page>();
    auto moved = std::make_unique<Page>();
    for (std::uint32_t word = 0; word < 64u; ++word) page->words[word] = 0x100u + word;
    *moved = *page;
    moved->words[2] = 0x4242u;
    std::array<std::uint32_t, 4> userData{Low(page.get()), High(page.get()) | (4u << 16u), 16u, 0x31016facu};
    Graph graph(4);
    const auto word = graph.BufferRead(graph.User(0), graph.User(1), graph.User(2), graph.User(3), 8u);
    graph.Output(Role::Flat, 0, 0, word);
    const auto outside = graph.BufferRead(graph.User(0), graph.User(1), graph.User(2), graph.User(3), 0x400u);
    graph.Output(Role::Flat, 1, 0, outside);
    const std::array<ShaderRecompiler::MemoryRegion, 1> memory{Region(*page)};
    const auto list = Learn(graph.graph, userData, memory, "constant buffer");
    if (list == nullptr) return;
    Expect(list->reads.size() == 2u && list->reads[1].mode == ReadMode::BufferOutside, "constant buffer: a read past the records is not made");
    RunState state;
    userData[0] = Low(moved.get());
    userData[1] = High(moved.get()) | (4u << 16u);
    ExpectOutcome(RunGuest(*list, userData, state), Outcome::Hit, "constant buffer: moved base");
    Expect(state.values[list->userWords] == 0x4242u, "constant buffer: word read at the new base");
    userData[2] = 1024u;
    ExpectOutcome(RunGuest(*list, userData, state), Outcome::KeyChanged, "constant buffer: records are a key");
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

struct Layout {
    const char* name;
    std::vector<std::uint32_t> code;
};

std::vector<Layout> Layouts() {
    const std::vector<std::uint32_t> tail{0x34020082u, 0xe0301000u, 0x80030201u, 0xbf8c3f70u, 0xe0701000u, 0x80010201u, 0xbf810000u};
    const auto with = [&](std::initializer_list<std::uint32_t> head) {
        std::vector<std::uint32_t> code(head);
        code.insert(code.end(), tail.begin(), tail.end());
        return code;
    };
    return {
        {"two-level pointer chase", with({0xf4040200u, 0xfa000000u, 0xbf8cc07fu, 0xf4040284u, 0xfa000008u, 0xbf8cc07fu, 0xf4080305u, 0xfa000010u, 0xbf8cc07fu})},
        {"one table in user data", with({0xf4080300u, 0xfa000020u, 0xbf8cc07fu})},
        {"buffer descriptor in user data", with({0xbe8c0408u, 0xbe8d0409u, 0xbe8e040au, 0xbe8f040bu})},
    };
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

std::string DifferenceOf(const ShaderRecompiler::ResourceSnapshot& left, const ShaderRecompiler::ResourceSnapshot& right) {
    if (left.buffers != right.buffers) return "buffers";
    if (left.knownBuffers != right.knownBuffers) return "known buffers";
    if (left.images != right.images) return "images";
    if (left.samplers != right.samplers) return "samplers";
    if (left.flattenedSrt != right.flattenedSrt) return "flattened table";
    if (left.userData != right.userData) return "user data";
    return {};
}

void testEquivalenceWithCapture() {
    auto memory = std::make_unique<CaptureMemory>();
    const auto descriptor = [](const Page& page, std::uint32_t bytes) { return std::array<std::uint32_t, 4>{Low(&page), High(&page), bytes, 0x31016facu}; };
    for (const auto& layout : Layouts()) {
        const std::string name = layout.name;
        std::array<std::uint32_t, 16> userData{};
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
        std::array<ShaderRecompiler::MemoryRegion, 1> code{{{Address(layout.code.data()), std::as_bytes(std::span(layout.code))}}};
        ShaderRecompiler::RecompileRequest request{};
        request.shader = {ShaderRecompiler::ShaderStage::Compute, Address(layout.code.data()), layout.code, 0, {}};
        request.context.waveSize = 64;
        request.context.userDataBaseRegister = 0;
        request.context.userData = userData;
        request.context.compute = ShaderRecompiler::ShaderComputeStageInfo{{64u, 1u, 1u}, 0u, {false, false, false}, false, 1u};
        request.context.memory = code;
        request.target = BufferTarget();
        request.layout.pushConstantSizeBytes = 128;
        request.useCache = false;
        std::shared_ptr<const ShaderRecompiler::ResourceCapture> learned;
        try {
            ShaderRecompiler::SrtRuntime runtime{};
            runtime.userData = userData;
            runtime.readMemory = &HostRead;
            learned = ShaderRecompiler::CaptureResources(request, runtime);
        } catch (const std::exception& error) {
            Expect(false, name + ": capture threw: " + error.what());
            continue;
        }
        const char* refusal = nullptr;
        const auto shape = ShapeFor(learned->plan, static_cast<std::uint32_t>(learned->snapshot.userData.size()), refusal);
        Expect(shape != nullptr, name + ": shape refused: " + (refusal != nullptr ? refusal : "?"));
        if (shape == nullptr) continue;
        const std::array<ShaderRecompiler::MemoryRegion, 3> regions{Region(memory->root), Region(memory->middle), Region(memory->leaf)};
        const auto list = Compile(shape, learned->snapshot.userData, regions, &learned->snapshot, refusal);
        Expect(list != nullptr, name + ": compile refused: " + (refusal != nullptr ? refusal : "?"));
        if (list == nullptr) continue;
        Expect(learned->snapshot.buffers.size() + learned->snapshot.knownBuffers.size() >= 2u, name + ": the capture produced both buffers");
        const auto fresh = [&] {
            ShaderRecompiler::SrtRuntime runtime{};
            runtime.userData = userData;
            runtime.readMemory = &HostRead;
            return ShaderRecompiler::CaptureResources(request, runtime);
        };
        const auto compare = [&](const char* step, Outcome wanted) {
            RunState state;
            const auto outcome = RunGuest(*list, userData, state);
            ExpectOutcome(outcome, wanted, name + ", " + step);
            const auto full = fresh();
            if (outcome != Outcome::Hit) {
                Expect(!DifferenceOf(learned->snapshot, full->snapshot).empty(), name + ", " + step + ": a miss where the full capture changed nothing");
                return;
            }
            const bool moves = !DifferenceOf(learned->snapshot, full->snapshot).empty();
            Expect(moves == state.changed, name + ", " + step + ": the list's change flag disagrees with the full capture");
            auto patched = learned->snapshot;
            Apply(*list, state, patched);
            const auto difference = DifferenceOf(patched, full->snapshot);
            Expect(difference.empty(), name + ", " + step + ": read-list result differs from the full capture in " + difference);
        };
        compare("same memory", Outcome::Hit);
        auto moved = std::make_unique<CaptureMemory>(*memory);
        place(*moved, memory->spare);
        compare("every table and the input moved", Outcome::Hit);
        moved->leaf.words[6] = 64u;
        moved->root.words[10] = 64u;
        userData[10] = 64u;
        compare("input size changed", Outcome::KeyChanged);
        place(*memory, memory->input);
    }
}

struct BranchLayout {
    Page table;
    Page taken;
    Page untaken;
    Page moved;
    std::array<std::uint32_t, 4> userData{};

    void Point(std::uint32_t index, const Page& to) {
        table.words[index] = Low(&to);
        table.words[index + 1u] = High(&to);
    }
};

void FillBranch(BranchLayout& layout, std::uint32_t mode) {
    layout.userData = {Low(&layout.table), High(&layout.table), 0u, 0u};
    layout.table.words[0] = mode;
    layout.Point(2, layout.taken);
    layout.Point(4, layout.untaken);
    layout.taken.words[0] = 0x10000000u;
    layout.taken.words[1] = 0x00200012u;
    layout.taken.words[2] = 0x100u;
    layout.taken.words[3] = 0x31016facu;
    layout.untaken.words[0] = 0x50000000u;
    layout.untaken.words[1] = 0x00200056u;
    layout.untaken.words[2] = 0x200u;
    layout.untaken.words[3] = 0x31016facu;
}

ReadGraph BranchGraph(bool evaluable, bool allBranches = false, bool gatedFlat = false) {
    Graph graph(4);
    const auto mode = graph.Based(0, graph.User(1), 0);
    const auto tested = evaluable ? mode : graph.Binary(NodeOp::IAdd32, graph.Add(GraphNode{}), mode);
    const auto condition = graph.Binary(NodeOp::IEqual32, tested, graph.Const(0));
    const auto firstLow = graph.Based(0, graph.User(1), 8);
    const auto firstHigh = graph.Based(0, graph.User(1), 12);
    const auto secondLow = graph.Based(0, graph.User(1), 16);
    const auto secondHigh = graph.Based(0, graph.User(1), 20);
    for (std::uint32_t dword = 0; dword < 4u; ++dword) graph.Gated(Role::Buffer, 0, dword, graph.Read(firstLow, firstHigh, dword * 4), 0u);
    for (std::uint32_t dword = 0; dword < 4u; ++dword) graph.Gated(Role::Buffer, 1, dword, graph.Read(secondLow, secondHigh, dword * 4), 1u);
    if (gatedFlat) graph.Gated(Role::Flat, 0, 0, graph.User(2), 2u);
    graph.Output(Role::Guard, 0, 0, condition);
    auto& read = graph.graph;
    read.blocks = {{condition, {1u, 2u}, {}}, {NoNode, {3u}, {1u}}, {NoNode, {3u}, {0u}}, {NoNode, {}, {}}};
    if (gatedFlat) read.blocks[2].gates.push_back(2u);
    read.gates = gatedFlat ? 3 : 2;
    read.imageGates = 2;
    read.flatGates = 2;
    read.requiredBlocks.resize(2);
    read.allBranches = allBranches;
    return read;
}

struct GuardReader {
    std::uint64_t forbiddenLow = 0;
    std::uint64_t forbiddenHigh = 0;
    std::uint32_t reads = 0;
    std::uint32_t forbidden = 0;
};

ReadStatus GuardRead(void* context, std::uint64_t address, std::uint64_t, std::uint32_t& value) {
    auto& reader = *static_cast<GuardReader*>(context);
    ++reader.reads;
    if (address >= reader.forbiddenLow && address < reader.forbiddenHigh) {
        ++reader.forbidden;
        return ReadStatus::Unreadable;
    }
    std::memcpy(&value, reinterpret_cast<const void*>(static_cast<std::uintptr_t>(address)), sizeof(value));
    return ReadStatus::Ok;
}

std::size_t SkippedReads(const ReadList& list) {
    return static_cast<std::size_t>(std::ranges::count_if(list.reads, [](const ListRead& read) { return read.mode == ReadMode::Skipped; }));
}

ShaderRecompiler::ResourceSnapshot BranchSnapshot(const BranchLayout& layout) {
    ShaderRecompiler::ResourceSnapshot snapshot;
    snapshot.userData.assign(layout.userData.begin(), layout.userData.end());
    snapshot.buffers.resize(2);
    for (auto& buffer : snapshot.buffers) buffer.dwordCount = 4;
    for (std::uint32_t dword = 0; dword < 4u; ++dword) snapshot.buffers[0].dwords[dword] = layout.taken.words[dword];
    return snapshot;
}

void testGuardedBranch() {
    auto layout = std::make_unique<BranchLayout>();
    FillBranch(*layout, 5u);
    const std::array<ShaderRecompiler::MemoryRegion, 2> memory{Region(layout->table), Region(layout->taken)};
    const auto list = Learn(BranchGraph(true), layout->userData, memory, "guarded");
    if (list == nullptr) return;
    Expect(std::ranges::count(list->shape->guardLeaves, std::uint8_t{1}) == 3, "guarded: the condition word and its two pointer words feed a guard");
    Expect(SkippedReads(*list) == 6u, "guarded: the untaken branch's six reads are not made, got " + std::to_string(SkippedReads(*list)));
    Expect(list->patches.size() == 4u && std::ranges::all_of(list->patches, [](const Patch& patch) { return patch.index == 0u; }), "guarded: only the taken source is patched");
    GuardReader counted{Address(&layout->untaken), Address(&layout->untaken) + sizeof(Page)};
    const Reader reader{&GuardRead, &counted};
    RunState state;
    ExpectOutcome(Run(*list, layout->userData, reader, state), Outcome::Hit, "guarded: same memory");
    Expect(counted.forbidden == 0u, "guarded: a hit read the untaken branch's source");
    layout->moved = layout->taken;
    layout->moved.words[0] = 0x20000000u;
    layout->Point(2, layout->moved);
    layout->table.words[4] = Low(&layout->untaken) + 0x800u;
    ExpectOutcome(Run(*list, layout->userData, reader, state), Outcome::Hit, "guarded: moved source and a garbage untaken pointer");
    Expect(state.changed && counted.forbidden == 0u, "guarded: the moved source is a change and the untaken pointer was not followed");
    auto snapshot = BranchSnapshot(*layout);
    Apply(*list, state, snapshot);
    Expect(snapshot.buffers[0].dwords[0] == 0x20000000u && snapshot.buffers[1].dwords[0] == 0u, "guarded: the taken source patched and the untaken one left zero");
    layout->table.words[0] = 0u;
    ExpectOutcome(Run(*list, layout->userData, reader, state), Outcome::KeyChanged, "guarded: the condition word flipped");
    Expect(state.guardChanged, "guarded: the flip is counted as a guard change");
    layout->table.words[0] = 5u;
    layout->Point(2, layout->taken);
    layout->Point(4, layout->untaken);
    ExpectOutcome(Run(*list, layout->userData, reader, state), Outcome::Hit, "guarded: restored");
    Expect(!state.guardChanged, "guarded: a hit is not a guard change");
    layout->taken.words[2] = 0x300u;
    ExpectOutcome(Run(*list, layout->userData, reader, state), Outcome::KeyChanged, "guarded: a key word of the taken source");
    Expect(!state.guardChanged, "guarded: a source key word is not a guard change");
    layout->taken.words[2] = 0x100u;

    const char* refusal = nullptr;
    const auto shape = Classify(BranchGraph(true), refusal);
    auto own = BranchSnapshot(*layout);
    Expect(shape != nullptr && Compile(shape, layout->userData, memory, &own, refusal) != nullptr, std::string("guarded: the capture's own outputs compile: ") + (refusal != nullptr ? refusal : ""));
    own.buffers[1].dwords[0] = 1u;
    Expect(shape != nullptr && Compile(shape, layout->userData, memory, &own, refusal) == nullptr && refusal != nullptr && std::string_view(refusal) == "a guarded output the capture evaluated", "guarded: an untaken output the capture evaluated is refused");

    FillBranch(*layout, 0u);
    const std::array<ShaderRecompiler::MemoryRegion, 2> other{Region(layout->table), Region(layout->untaken)};
    const auto flipped = Learn(BranchGraph(true), layout->userData, other, "guarded, other branch");
    if (flipped != nullptr) {
        Expect(flipped->patches.size() == 4u && std::ranges::all_of(flipped->patches, [](const Patch& patch) { return patch.index == 1u; }), "guarded, other branch: only the second source is patched");
        Expect(flipped->signature != list->signature, "guarded, other branch: the two branches learn different signatures");
    }

    FillBranch(*layout, 5u);
    const auto every = Classify(BranchGraph(true, true), refusal);
    Expect(every != nullptr && Compile(every, layout->userData, memory, nullptr, refusal) == nullptr, "guarded: every branch evaluated needs the untaken source's reads");
}

void testAllBranchesGuards() {
    auto layout = std::make_unique<BranchLayout>();
    FillBranch(*layout, 5u);
    const std::array<ShaderRecompiler::MemoryRegion, 3> memory{Region(layout->table), Region(layout->taken), Region(layout->untaken)};
    const auto ungated = Learn(BranchGraph(true, true), layout->userData, memory, "every branch, no gated flat slot");
    if (ungated != nullptr) {
        Expect(ungated->shape->guardLeaves.empty(), "every branch, no gated flat slot: the guards decide nothing and key no word");
        Expect(ungated->patches.size() == 8u, "every branch, no gated flat slot: both sources are patched");
        RunState state;
        layout->table.words[0] = 0u;
        ExpectOutcome(RunGuest(*ungated, layout->userData, state), Outcome::Hit, "every branch, no gated flat slot: a flipped condition word");
        layout->table.words[0] = 5u;
    }
    const auto gated = Learn(BranchGraph(true, true, true), layout->userData, memory, "every branch, gated flat slot");
    if (gated != nullptr) {
        Expect(!gated->shape->guardLeaves.empty(), "every branch, gated flat slot: the guard keys its words");
        Expect(gated->patches.size() == 9u, "every branch, gated flat slot: both sources and the taken flat slot are patched");
        RunState state;
        ExpectOutcome(RunGuest(*gated, layout->userData, state), Outcome::Hit, "every branch, gated flat slot: same memory");
        layout->table.words[0] = 0u;
        ExpectOutcome(RunGuest(*gated, layout->userData, state), Outcome::KeyChanged, "every branch, gated flat slot: a flipped condition word");
        Expect(state.guardChanged, "every branch, gated flat slot: the flip is a guard change");
        layout->table.words[0] = 5u;
    }
    FillBranch(*layout, 0u);
    const auto untakenFlat = Learn(BranchGraph(true, true, true), layout->userData, memory, "every branch, gated flat slot not taken");
    if (untakenFlat != nullptr) Expect(untakenFlat->patches.size() == 8u, "every branch, gated flat slot not taken: the flat slot is not patched");
}

void testGuardNotEvaluable() {
    auto layout = std::make_unique<BranchLayout>();
    FillBranch(*layout, 5u);
    const char* refusal = nullptr;
    const auto shape = Classify(BranchGraph(false), refusal);
    Expect(shape != nullptr, std::string("not evaluable: a failing node under a guard is classified: ") + (refusal != nullptr ? refusal : ""));
    if (shape == nullptr) return;
    const std::array<ShaderRecompiler::MemoryRegion, 2> partial{Region(layout->table), Region(layout->taken)};
    Expect(Compile(shape, layout->userData, partial, nullptr, refusal) == nullptr && refusal != nullptr && std::string_view(refusal) == "a read the capture did not make", "not evaluable: both successors stay active and need the second source");
    const std::array<ShaderRecompiler::MemoryRegion, 3> memory{Region(layout->table), Region(layout->taken), Region(layout->untaken)};
    const auto list = Compile(shape, layout->userData, memory, nullptr, refusal);
    Expect(list != nullptr, std::string("not evaluable: compile refused: ") + (refusal != nullptr ? refusal : "?"));
    if (list == nullptr) return;
    Expect(list->patches.size() == 8u, "not evaluable: both sources are patched");
    GuardReader counted{Address(&layout->untaken), Address(&layout->untaken) + sizeof(Page)};
    RunState state;
    ExpectOutcome(Run(*list, layout->userData, Reader{&GuardRead, &counted}, state), Outcome::Unreadable, "not evaluable: the second source is read");
    ExpectOutcome(RunGuest(*list, layout->userData, state), Outcome::Hit, "not evaluable: same memory");
}

struct GuardedCapture {
    Page srt;
    Page spare;
    Page output;
};

void testGuardedEquivalenceWithCapture() {
    constexpr std::uint32_t Format8888UNorm = 56;
    constexpr std::uint32_t Type2D = 9;
    struct alignas(256) Texture {
        std::array<std::uint8_t, 256> bytes{};
    };
    static Texture texture;
    const auto base = Address(texture.bytes.data());
    const std::array<std::uint32_t, 8> valid{static_cast<std::uint32_t>(base >> 8u), static_cast<std::uint32_t>((base >> 40u) & 0xffu) | (Format8888UNorm << 20u) | (3u << 30u), 3u << 14u, 0xfacu | (Type2D << 28u), 0u, 0u, 0u, 0u};
    const std::vector<std::uint32_t> code{0xf4000400u, 0xfa000050u, 0xf4080500u, 0xfa000020u, 0xf4080600u, 0xfa000040u, 0xbf8cc07fu, 0xbf068010u, 0xbf850006u, 0xf40c0200u, 0xfa000000u, 0xbf8cc07fu, 0xf09c0f08u, 0x00a20000u, 0xbf8c3f70u, 0xe0700000u, 0x80060000u, 0xbf810000u};
    const std::array<std::uint32_t, 4> capabilities{29u, spv::CapabilityInt64, spv::CapabilityPhysicalStorageBufferAddresses, spv::CapabilityStorageBuffer8BitAccess};
    const std::array<std::string_view, 2> extensions{"SPV_KHR_physical_storage_buffer", "SPV_KHR_8bit_storage"};
    auto memory = std::make_unique<GuardedCapture>();
    for (const std::uint32_t mode : {1u, 0u}) {
        const std::string name = std::string("guarded capture, mode ") + std::to_string(mode);
        std::array<std::uint32_t, 16> userData{Low(&memory->srt), High(&memory->srt)};
        const auto place = [&](const Page& output, std::uint32_t at) {
            memory->srt.words.fill(0u);
            if (mode != 0u) std::copy(valid.begin(), valid.end(), memory->srt.words.begin());
            else memory->srt.words[0] = 0x12345678u;
            const std::array<std::uint32_t, 4> outputV{Low(&output) + at, High(&output) & 0xffffu, 128u, 0x31016facu};
            std::copy(outputV.begin(), outputV.end(), memory->srt.words.begin() + 16);
            memory->srt.words[20] = mode;
        };
        place(memory->output, 0u);
        std::array<ShaderRecompiler::MemoryRegion, 1> codeRegion{{{Address(code.data()), std::as_bytes(std::span(code))}}};
        ShaderRecompiler::RecompileRequest request{};
        request.shader = {ShaderRecompiler::ShaderStage::Compute, Address(code.data()), code, 0, {}};
        request.context.waveSize = 32;
        request.context.userDataBaseRegister = 0;
        request.context.userData = userData;
        request.context.compute = ShaderRecompiler::ShaderComputeStageInfo{{32u, 1u, 1u}, 0u, {false, false, false}, false, 1u};
        request.context.memory = codeRegion;
        request.target.vulkanVersion = 0x00401000u;
        request.target.spirvVersion = 0x00010300u;
        request.target.subgroupSize = 32;
        request.target.supportedCapabilities = capabilities;
        request.target.supportedExtensions = extensions;
        request.target.bdaAbiVersion = ShaderRecompiler::BdaAbi::Version;
        request.target.fragmentShaderBarycentricEnabled = false;
        request.layout.pushConstantSizeBytes = 128;
        request.useCache = false;
        const auto capture = [&] {
            ShaderRecompiler::SrtRuntime runtime{};
            runtime.userData = userData;
            runtime.readMemory = &HostRead;
            runtime.readSpecializationMemory = &HostRead;
            return ShaderRecompiler::CaptureResources(request, runtime);
        };
        std::shared_ptr<const ShaderRecompiler::ResourceCapture> learned;
        try {
            learned = capture();
        } catch (const std::exception& error) {
            Expect(false, name + ": capture threw: " + error.what());
            continue;
        }
        Expect(learned->plan != nullptr && !learned->plan->controlFlow.empty(), name + ": the fixture plans no control flow");
        Expect(Ineligible(learned->snapshot) == nullptr, name + ": the capture is ineligible");
        const char* refusal = nullptr;
        const auto shape = ShapeFor(learned->plan, static_cast<std::uint32_t>(learned->snapshot.userData.size()), refusal);
        Expect(shape != nullptr && !shape->graph.blocks.empty(), name + ": shape refused: " + (refusal != nullptr ? refusal : "no blocks"));
        if (shape == nullptr) continue;
        const std::array<ShaderRecompiler::MemoryRegion, 1> regions{Region(memory->srt)};
        const auto list = Compile(shape, learned->snapshot.userData, regions, &learned->snapshot, refusal);
        Expect(list != nullptr, name + ": compile refused: " + (refusal != nullptr ? refusal : "?"));
        if (list == nullptr) continue;
        Expect((SkippedReads(*list) != 0u) == (mode == 0u), name + ": the image's reads are skipped exactly when its branch is not taken");
        const auto compare = [&](const char* step, Outcome wanted) {
            RunState state;
            const auto outcome = RunGuest(*list, userData, state);
            ExpectOutcome(outcome, wanted, name + ", " + step);
            const auto full = capture();
            if (outcome != Outcome::Hit) {
                Expect(!DifferenceOf(learned->snapshot, full->snapshot).empty(), name + ", " + step + ": a miss where the full capture changed nothing");
                return;
            }
            auto patched = learned->snapshot;
            Apply(*list, state, patched);
            const auto difference = DifferenceOf(patched, full->snapshot);
            Expect(difference.empty(), name + ", " + step + ": read-list result differs from the full capture in " + difference);
        };
        compare("same memory", Outcome::Hit);
        place(memory->spare, 64u);
        compare("output moved", Outcome::Hit);
        if (mode == 0u) {
            memory->srt.words[0] = 0x9abcdef0u;
            memory->srt.words[1] = 0xffffffffu;
            compare("untaken image words changed", Outcome::Hit);
        }
        memory->srt.words[20] = mode == 0u ? 1u : 0u;
        if (mode == 0u) std::copy(valid.begin(), valid.end(), memory->srt.words.begin());
        compare("branch flipped", Outcome::KeyChanged);
    }
}

void benchmarkGuarded() {
    auto layout = std::make_unique<BranchLayout>();
    FillBranch(*layout, 5u);
    const std::array<ShaderRecompiler::MemoryRegion, 2> memory{Region(layout->table), Region(layout->taken)};
    const auto list = Learn(BranchGraph(true), layout->userData, memory, "guarded benchmark");
    if (list == nullptr) return;
    RunState state;
    constexpr int Rounds = 200000;
    const auto measure = [&] {
        const auto start = std::chrono::steady_clock::now();
        int hits = 0;
        for (int round = 0; round < Rounds; ++round) hits += RunGuest(*list, layout->userData, state) == Outcome::Hit ? 1 : 0;
        Expect(hits == Rounds, "guarded benchmark: every round hits");
        return std::chrono::duration<double, std::nano>(std::chrono::steady_clock::now() - start).count() / Rounds;
    };
    static_cast<void>(measure());
    const auto nanoseconds = measure();
    std::printf("[read-list-bench] guarded: %zu reads (%zu skipped), %zu user words checked: %.0f ns a stage\n", list->reads.size(), SkippedReads(*list), list->shape->userChecks.size(), nanoseconds);
    Expect(nanoseconds < 20000.0, "guarded benchmark: a stage's read list runs in under 20 us");
}

void benchmark() {
    std::vector<std::unique_ptr<Page>> pages;
    for (int index = 0; index < 4; ++index) pages.push_back(std::make_unique<Page>());
    std::array<std::uint32_t, 16> userData{Low(pages[0].get()), High(pages[0].get()), 1u, 2u, 3u, 4u, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0};
    pages[0]->words[0] = Low(pages[1].get());
    pages[0]->words[1] = High(pages[1].get());
    for (std::uint32_t word = 0; word < 64u; ++word) pages[1]->words[8u + word] = 0x00200000u + word;
    Graph graph(16);
    const auto low = graph.Based(0, graph.User(1), 0);
    const auto high = graph.Based(0, graph.User(1), 4);
    for (std::uint32_t dword = 0; dword < 4u; ++dword) graph.Output(Role::Buffer, 0, dword, graph.Read(low, high, 0x20 + dword * 4));
    for (std::uint32_t dword = 0; dword < 4u; ++dword) graph.Output(Role::Buffer, 1, dword, graph.Read(low, high, 0x30 + dword * 4));
    for (std::uint32_t dword = 0; dword < 8u; ++dword) graph.Output(Role::Image, 0, dword, graph.Read(low, high, 0x40 + dword * 4));
    for (std::uint32_t dword = 0; dword < 4u; ++dword) graph.Output(Role::Sampler, 0, dword, graph.Read(low, high, 0x60 + dword * 4));
    for (std::uint32_t word = 2; word < 6u; ++word) graph.Output(Role::Flat, word, 0, graph.User(word));
    const std::array<ShaderRecompiler::MemoryRegion, 2> memory{Region(*pages[0]), Region(*pages[1])};
    const auto list = Learn(graph.graph, userData, memory, "benchmark");
    if (list == nullptr) return;
    RunState state;
    constexpr int Rounds = 200000;
    const auto measure = [&] {
        const auto start = std::chrono::steady_clock::now();
        int hits = 0;
        for (int round = 0; round < Rounds; ++round) {
            userData[2] = 1u;
            hits += RunGuest(*list, userData, state) == Outcome::Hit ? 1 : 0;
        }
        Expect(hits == Rounds, "benchmark: every round hits");
        return std::chrono::duration<double, std::nano>(std::chrono::steady_clock::now() - start).count() / Rounds;
    };
    static_cast<void>(measure());
    const auto nanoseconds = measure();
    std::printf("[read-list-bench] %zu reads, %zu user words checked: %.0f ns a stage\n", list->reads.size(), list->shape->userChecks.size(), nanoseconds);
    Expect(nanoseconds < 20000.0, "benchmark: a stage's read list runs in under 20 us");
}

void testImageMoveCloning() {
    auto layout = std::make_unique<ChaseLayout>();
    FillChase(*layout);
    const std::array<ShaderRecompiler::MemoryRegion, 3> memory{Region(layout->first), Region(layout->second), Region(layout->third)};
    const auto list = Learn(ChaseGraph(), layout->userData, memory, "imageMove");
    if (list == nullptr) return;
    layout->third.words[16] = 0x9000u;
    layout->third.words[17] = 0x2001u;
    RunState state;
    GuestPageCache cache;
    ExpectOutcome(RunGuest(*list, layout->userData, state), Outcome::ImageMoved, "imageMove: disallowed by default");
    ExpectOutcome(Run(*list, layout->userData, GuestReader(&cache), state, true), Outcome::Hit, "imageMove: allowed with allowImageMove");
    Expect(state.imageMoved, "imageMove: sets imageMoved flag");
    ShaderRecompiler::ResourceSnapshot snapshot = SnapshotOf(*layout);
    Apply(*list, state, snapshot);
    Expect(snapshot.images[0].dwords[0] == 0x9000u && snapshot.images[0].dwords[1] == 0x2001u, "imageMove: Apply updates T# base address");
    const auto cloned = CloneWithState(*list, state, list->capture, list->words);
    Expect(cloned != nullptr && cloned->signature != list->signature, "imageMove: CloneWithState produces a new signature");
    ExpectOutcome(RunGuest(*cloned, layout->userData, state), Outcome::Hit, "imageMove: cloned list hits with allowImageMove=false");
    Expect(!state.changed && !state.imageMoved, "imageMove: cloned list hits with changed=false at moved address");
    cloned->registeredImages = true;
    layout->third.words[16] = 0xa000u;
    cache = {};
    ExpectOutcome(Run(*cloned, layout->userData, GuestReader(&cache), state, true), Outcome::ImageMoved, "imageMove: registeredImages still returns ImageMoved");
}

}

int main() {
    testHitWithNewAddresses();
    testKeyWords();
    testPointerChase();
    testGpuOwnedRead();
    testRefusals();
    testConstantBuffer();
    testEquivalenceWithCapture();
    testGuardedBranch();
    testGuardNotEvaluable();
    testAllBranchesGuards();
    testGuardedEquivalenceWithCapture();
    testImageMoveCloning();
    benchmark();
    benchmarkGuarded();
    if (failures != 0) {
        std::fprintf(stderr, "%d failures\n", failures);
        return 1;
    }
    std::printf("read lists: all passed\n");
    return 0;
}
