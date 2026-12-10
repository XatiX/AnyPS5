#include "prx/libSceAgcDriver/Unified/include/Decoder.hpp"
#include "prx/libSceAgcDriver/Unified/include/StructKey.hpp"
#include "prx/libSceAgcDriver/Execution/include/VideoOutput.hpp"
#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <initializer_list>
#include <optional>
#include <vector>

using namespace AgcDriver;
using namespace AgcDriver::Unified;

namespace {

int failures = 0;

void Expect(bool condition, const char* what) {
    if (condition) return;
    std::fprintf(stderr, "FAIL: %s\n", what);
    ++failures;
}

std::uint32_t type3(std::uint32_t opcode, std::size_t words, std::uint32_t flags = 0) {
    return (3u << 30u) | (static_cast<std::uint32_t>(words - 2) << 16u) | (opcode << 8u) | flags;
}

class Recorded : public Sink {
public:
    explicit Recorded(DecodeState& state) : state(state) {}
    void Emit(const Operation& operation) override {
        operations.push_back(operation);
        const auto patch = state.Patch(operation);
        patches.emplace_back(patch.begin(), patch.end());
        state.RetireBefore(operation.snapshots);
    }
    void MakeRoom() override {}

    DecodeState& state;
    std::vector<Operation> operations;
    std::vector<std::vector<PatchWord>> patches;
};

struct Stream {
    DriverDetail::Submission submission{};

    Stream() {
        submission.serial = 3;
        submission.queue = 0;
    }
    std::size_t Add(std::initializer_list<std::uint32_t> words) {
        const auto at = submission.commands.size();
        submission.commands.insert(submission.commands.end(), words);
        return at;
    }
    void SetContext(std::uint32_t offset, std::uint32_t value) { Add({type3(0x69, 3), offset, value}); }
    void SetShader(std::uint32_t offset, std::uint32_t value) { Add({type3(0x76, 3), offset, value}); }
    void SetUserConfig(std::uint32_t offset, std::uint32_t value) { Add({type3(0x79, 3), offset, value}); }
    void Instances(std::uint32_t count) { Add({type3(0x2f, 2), count}); }
    void Draw(std::uint32_t count) { Add({type3(0x2d, 3), count, 2}); }
    void DrawIndexed(std::uint64_t address, std::uint32_t count) { Add({type3(0x27, 6), 0x10000u, static_cast<std::uint32_t>(address), static_cast<std::uint32_t>(address >> 32u), count, 0}); }
    void Dispatch(std::uint32_t x, std::uint32_t y, std::uint32_t z) { Add({type3(0x15, 5), x, y, z, 1}); }
    void DispatchAt(std::uint64_t address) { Add({type3(0x16, 4), static_cast<std::uint32_t>(address), static_cast<std::uint32_t>(address >> 32u), 1}); }
    void Wait(std::uint32_t address, std::uint32_t reference) { Add({type3(0x3c, 7), 0x3, address, 0x2, reference, 0xffffffffu, 0x10}); }
    void Release(std::uint32_t address, std::uint32_t value) { Add({type3(0x49, 8), 0x0, 1u << 29u, address, 0x3, value, 0x0, 0x0}); }
    void WriteData(std::uint32_t address, std::uint32_t value) { Add({type3(0x37, 5), 5u << 8u, address, 0x4, value}); }
    void Fill(std::uint32_t address, std::uint32_t pattern) { Add({type3(0x50, 7), 2u << 29u, pattern, 0x0, address, 0x5, 64}); }
    void RenderingWait() { submission.renderingWaits[Add({type3(0x10, 3), 0, 0})] = nullptr; }
    void Flip(std::uint32_t handle) {
        const auto at = Add({FlipPacketHeader, 0, 0, 0, 0, 0});
        submission.flips[at] = nullptr;
        submission.flipHandles[at] = handle;
    }
};

struct Decoded {
    std::vector<Operation> operations;
    std::vector<std::vector<PatchWord>> patches;
};

Decoded decode(Stream& stream, DecodeState& state, bool end = false) {
    Recorded sink(state);
    DecodeSubmission(stream.submission, state, sink);
    if (end) {
        Operation last{};
        last.kind = OpKind::SubmissionEnd;
        last.submission = stream.submission.serial;
        state.Stamp(last);
        sink.Emit(last);
    }
    return {std::move(sink.operations), std::move(sink.patches)};
}

std::optional<std::uint32_t> patchValue(const std::vector<PatchWord>& patch, PatchSource source, std::uint32_t index) {
    const auto found = std::ranges::find(patch, PatchFrom(source, index), &PatchWord::source);
    if (found == patch.end()) return std::nullopt;
    return found->value;
}

struct DrawFrame {
    std::uint32_t program = 0x1000;
    std::uint32_t userCount = 4;
    std::uint32_t pointerLow = 0x4000;
    std::uint32_t pointerHigh = 0x42;
    std::uint32_t constant = 7;
    std::uint32_t targetMask = 0xf;
    std::uint32_t colorBase = 0x123400;
    std::uint32_t colorBaseHigh = 0x3a;
    std::uint32_t depthBase = 0x560000;
    std::uint32_t vertexOffset = 0;
    std::uint32_t instances = 1;
    std::uint64_t indexAddress = 0x3515600000ull;
    std::uint32_t indexCount = 300;
};

void addDraw(Stream& stream, const DrawFrame& frame) {
    stream.SetShader(0x008, frame.program);
    stream.SetShader(0x009, 0);
    stream.SetShader(0x00b, frame.userCount << 1u);
    stream.SetShader(0x00c, frame.pointerLow);
    stream.SetShader(0x00d, frame.pointerHigh);
    stream.SetShader(0x00e, frame.constant);
    stream.SetContext(0x8e, frame.targetMask);
    stream.SetContext(0x318, frame.colorBase);
    stream.SetContext(0x390, frame.colorBaseHigh);
    stream.SetContext(0x012, frame.depthBase);
    stream.SetContext(0x014, frame.depthBase);
    stream.SetUserConfig(0x24a, frame.vertexOffset);
    stream.Instances(frame.instances);
    stream.DrawIndexed(frame.indexAddress, frame.indexCount);
}

Operation onlyDraw(const DrawFrame& frame, std::vector<PatchWord>* patch = nullptr) {
    Stream stream;
    addDraw(stream, frame);
    DecodeState state(0);
    state.EnableStructure();
    const auto decoded = decode(stream, state);
    if (decoded.operations.size() != 1) return {};
    if (patch != nullptr) *patch = decoded.patches.front();
    return decoded.operations.front();
}

void testOffMeansNothing() {
    Stream stream;
    addDraw(stream, {});
    stream.Wait(0x1000, 1);
    DecodeState state(0);
    if (StructKey::Enabled()) return;
    const auto decoded = decode(stream, state, true);
    Expect(state.Structure() == nullptr, "without the switch the decoder keeps no structure");
    Expect(std::ranges::all_of(decoded.operations, [](const Operation& operation) { return !operation.structure.Present() && operation.structure.run == 0u; }), "without the switch operations carry no key or run");
    Expect(std::ranges::all_of(decoded.patches, [](const auto& patch) { return patch.empty(); }), "without the switch operations carry no patch");
}

void testDataWordsLeaveTheKey() {
    std::vector<PatchWord> firstPatch;
    std::vector<PatchWord> secondPatch;
    const DrawFrame first;
    DrawFrame second;
    second.pointerLow = 0x8000;
    second.pointerHigh = 0x43;
    second.constant = 9;
    second.colorBase = 0x777700;
    second.colorBaseHigh = 0x3b;
    second.depthBase = 0x990000;
    second.vertexOffset = 12;
    second.instances = 3;
    second.indexAddress = 0x3515700040ull;
    second.indexCount = 900;
    const auto a = onlyDraw(first, &firstPatch);
    const auto b = onlyDraw(second, &secondPatch);
    Expect(a.structure.Present() && b.structure.Present(), "draws carry a structural key");
    Expect(a.structure.key == b.structure.key, "a draw with other data words has the same key");
    Expect(firstPatch.size() == secondPatch.size(), "the same key gives the same patch layout");
    for (std::size_t index = 0; index < std::min(firstPatch.size(), secondPatch.size()); ++index) {
        Expect(firstPatch[index].source == secondPatch[index].source, "patch words come from the same places in the same order");
    }
    Expect(patchValue(secondPatch, PatchSource::Packet, 2) == 0x15700040u && patchValue(secondPatch, PatchSource::Packet, 3) == 0x35u, "the patch holds the new index address");
    Expect(patchValue(secondPatch, PatchSource::Packet, 4) == 900u && patchValue(firstPatch, PatchSource::Packet, 4) == 300u, "the patch holds the index count");
    Expect(patchValue(secondPatch, PatchSource::Packet, 5) == std::nullopt, "the draw initiator stays in the key");
    Expect(patchValue(secondPatch, PatchSource::Shader, 0x00c) == 0x8000u && patchValue(secondPatch, PatchSource::Shader, 0x00d) == 0x43u, "the patch holds the new user-data pointer");
    Expect(patchValue(secondPatch, PatchSource::Shader, 0x00e) == 9u, "user-data words of either role are in the patch");
    Expect(patchValue(secondPatch, PatchSource::Shader, 0x00f) == std::nullopt, "unset user-data words are not in the patch");
    Expect(patchValue(secondPatch, PatchSource::Context, 0x318) == 0x777700u && patchValue(secondPatch, PatchSource::Context, 0x390) == 0x3bu, "the patch holds the new colour target base");
    Expect(patchValue(secondPatch, PatchSource::Context, 0x012) == 0x990000u, "the patch holds the new depth base");
    Expect(patchValue(secondPatch, PatchSource::UserConfig, 0x24a) == 12u, "the patch holds the vertex offset");
    Expect(patchValue(secondPatch, PatchSource::Scalar, static_cast<std::uint32_t>(PatchScalar::InstanceCount)) == 3u, "the patch holds the instance count");
    Expect(patchValue(secondPatch, PatchSource::Context, 0x08e) == std::nullopt, "structural context registers are not in the patch");
}

void testStructureChangesTheKey() {
    const DrawFrame base;
    const auto key = onlyDraw(base).structure.key;
    DrawFrame changed = base;
    changed.targetMask = 0x3;
    Expect(onlyDraw(changed).structure.key != key, "a changed structural context register changes the key");
    changed = base;
    changed.program = 0x2000;
    Expect(onlyDraw(changed).structure.key != key, "a changed shader program changes the key");
    changed = base;
    changed.userCount = 3;
    Expect(onlyDraw(changed).structure.key != key, "a changed user-data count changes the key");
    changed = base;
    changed.colorBase = 0;
    changed.colorBaseHigh = 0;
    Expect(onlyDraw(changed).structure.key != key, "a target base that becomes null changes the key");
    Stream stream;
    addDraw(stream, base);
    stream.Draw(3);
    stream.SetContext(0x014, base.depthBase + 0x10000u);
    stream.Draw(3);
    DecodeState state(0);
    state.EnableStructure();
    const auto decoded = decode(stream, state);
    Expect(decoded.operations.size() == 3 && decoded.operations[1].structure.key != decoded.operations[2].structure.key, "depth read and write bases that part change the key");
    Expect(decoded.operations.size() == 3 && decoded.operations[0].structure.key != decoded.operations[1].structure.key, "a different draw packet changes the key");
}

void testTargetBasesStayOutOfTheKey() {
    const auto targets = StructKey::TargetAddressRegisters();
    Expect(targets.size() == 74u, "colour, CMASK, FMASK, DCC, depth, stencil and HTILE bases are listed");
    const auto keyWith = [&](std::uint32_t seed, std::vector<PatchWord>* patch) {
        Stream stream;
        for (const auto offset : targets) stream.SetContext(offset, seed + offset * 0x100u);
        addDraw(stream, {});
        DecodeState state(0);
        state.EnableStructure();
        const auto decoded = decode(stream, state);
        if (patch != nullptr && !decoded.patches.empty()) *patch = decoded.patches.front();
        return decoded.operations.empty() ? 0u : decoded.operations.front().structure.key;
    };
    std::vector<PatchWord> patch;
    const auto first = keyWith(0x10000000u, nullptr);
    const auto second = keyWith(0x20000000u, &patch);
    Expect(first != 0u && first == second, "every target base can move without changing the key");
    const auto targetWords = std::ranges::count_if(patch, [](const PatchWord& word) { return word.Source() == PatchSource::Context; });
    Expect(targetWords == 74, "every set target base is in the patch");
    Expect(patchValue(patch, PatchSource::Context, 0x3a8 + 7) == 0x20000000u + (0x3a8u + 7u) * 0x100u, "the patch holds the last DCC base extension");
}

void testDispatchKeysAndPatches() {
    const auto dispatchWith = [](std::uint32_t program, std::uint32_t threads, std::uint32_t pointer, std::uint32_t x, std::vector<PatchWord>* patch) {
        Stream stream;
        stream.SetShader(0x20c, program);
        stream.SetShader(0x207, threads);
        stream.SetShader(0x213, 2u << 1u);
        stream.SetShader(0x240, pointer);
        stream.SetShader(0x241, 0x11);
        stream.SetShader(0x242, 0x99);
        stream.Dispatch(x, 2, 1);
        DecodeState state(1);
        state.EnableStructure();
        const auto decoded = decode(stream, state);
        if (patch != nullptr && !decoded.patches.empty()) *patch = decoded.patches.front();
        return decoded.operations.empty() ? 0u : decoded.operations.front().structure.key;
    };
    std::vector<PatchWord> patch;
    const auto key = dispatchWith(0x5000, 64, 0x100, 4, nullptr);
    Expect(key != 0u && key == dispatchWith(0x5000, 64, 0x900, 32, &patch), "a dispatch with other group counts and user data has the same key");
    Expect(patchValue(patch, PatchSource::Packet, 1) == 32u && patchValue(patch, PatchSource::Packet, 2) == 2u && patchValue(patch, PatchSource::Packet, 3) == 1u, "the patch holds the group counts");
    Expect(patchValue(patch, PatchSource::Shader, 0x240) == 0x900u && patchValue(patch, PatchSource::Shader, 0x241) == 0x11u, "the patch holds the counted user data");
    Expect(patchValue(patch, PatchSource::Shader, 0x242) == std::nullopt, "user data past the count stays out of the patch");
    Expect(dispatchWith(0x6000, 64, 0x100, 4, nullptr) != key, "another compute program changes the key");
    Expect(dispatchWith(0x5000, 32, 0x100, 4, nullptr) != key, "another thread group size changes the key");
    Stream stream;
    stream.SetShader(0x20c, 0x5000);
    stream.DispatchAt(0x3f00001000ull);
    stream.DispatchAt(0x3f00002000ull);
    DecodeState state(1);
    state.EnableStructure();
    const auto decoded = decode(stream, state);
    Expect(decoded.operations.size() == 2 && decoded.operations[0].structure.key == decoded.operations[1].structure.key, "indirect dispatches with other argument addresses have the same key");
    Expect(decoded.patches.size() == 2 && patchValue(decoded.patches[1], PatchSource::Packet, 1) == 0x2000u && patchValue(decoded.patches[1], PatchSource::Packet, 2) == 0x3fu, "the patch holds the argument address");
}

void testRunsAreCutAtSyncPoints() {
    Stream stream;
    stream.Draw(3);
    stream.Wait(0x1000, 1);
    stream.Draw(3);
    stream.Release(0x2000, 5);
    stream.Fill(0x4000, 0xab);
    stream.Draw(3);
    stream.WriteData(0x3000, 6);
    stream.Draw(3);
    stream.RenderingWait();
    stream.Dispatch(1, 1, 1);
    stream.Flip(1);
    stream.Draw(3);
    DecodeState state(0);
    state.EnableStructure();
    const auto decoded = decode(stream, state, true);
    const std::vector<OpKind> kinds{OpKind::Draw, OpKind::Wait, OpKind::Draw, OpKind::LabelStore, OpKind::Fill, OpKind::Draw, OpKind::LabelStore, OpKind::Draw, OpKind::RenderingWait, OpKind::Dispatch, OpKind::Flip, OpKind::Draw, OpKind::SubmissionEnd};
    Expect(decoded.operations.size() == kinds.size(), "every packet gives its operation");
    if (decoded.operations.size() != kinds.size()) return;
    const std::vector<std::uint64_t> runs{1, 1, 2, 2, 3, 3, 3, 4, 4, 5, 5, 6, 6};
    const std::vector<std::uint32_t> ordinals{0, 0, 1, 1, 2, 2, 2, 3, 3, 4, 4, 0, 0};
    const std::vector<std::uint32_t> positions{0, 1, 0, 1, 0, 1, 2, 0, 1, 0, 1, 0, 1};
    const std::vector<bool> closes{false, true, false, true, false, false, true, false, true, false, true, false, true};
    for (std::size_t index = 0; index < kinds.size(); ++index) {
        const auto& operation = decoded.operations[index];
        Expect(operation.kind == kinds[index], "operations come in packet order");
        Expect(operation.structure.run == runs[index], "a wait, a label store, a rendering wait, a flip and the submission end each end a run; a fill does not");
        Expect(operation.structure.ordinal == ordinals[index], "run ordinals count from the frame start");
        Expect(operation.structure.position == positions[index], "positions count from the run start");
        Expect(operation.structure.closesRun == closes[index], "the sync operation closes its run");
    }
    Expect(state.Structure() != nullptr && state.Structure()->FramesEnded() == 1u, "the flip ends the frame");
    Expect(state.Structure() != nullptr && state.Structure()->PreviousRun(4) != 0u && state.Structure()->PreviousRun(5) == 0u, "the frame before keeps its five run keys");
}

void addFrame(Stream& stream, const DrawFrame& frame, std::uint32_t label, std::uint32_t handle) {
    addDraw(stream, frame);
    stream.Draw(3);
    stream.Release(0x2000, label);
    stream.Dispatch(4 + label, 1, 1);
    stream.Wait(0x2000, label);
    stream.Draw(6);
    stream.Flip(handle);
}

void testRunKeysAreStableAcrossFrames() {
    DecodeState state(0);
    state.EnableStructure();
    const auto* structure = state.Structure();
    std::vector<std::vector<std::uint64_t>> frames;
    for (std::uint32_t round = 0; round < 3; ++round) {
        Stream stream;
        DrawFrame frame;
        frame.pointerLow = 0x4000 + round * 0x100;
        frame.colorBase = 0x123400 + round * 0x10000;
        frame.indexCount = 300 + round;
        addFrame(stream, frame, round + 1, round);
        static_cast<void>(decode(stream, state));
        frames.push_back({structure->PreviousRun(0), structure->PreviousRun(1), structure->PreviousRun(2), structure->PreviousRun(3)});
    }
    Expect(frames[0][0] != 0u && frames[0][2] != 0u && frames[0][3] == 0u, "a frame of a label, a wait and a flip has three runs");
    Expect(frames[0] == frames[1] && frames[1] == frames[2], "run keys repeat across frames whose data words differ");
    Expect(frames[0][0] != frames[0][1], "different runs have different keys");
    Stream stream;
    DrawFrame changed;
    changed.program = 0x3000;
    addFrame(stream, changed, 4, 4);
    static_cast<void>(decode(stream, state));
    Expect(structure->PreviousRun(0) != frames[0][0] && structure->PreviousRun(2) != frames[0][2], "a changed program changes the keys of the runs whose draws use it");
    Expect(structure->PreviousRun(1) == frames[0][1], "a run of dispatches keeps its key when a draw program changes");
}

void testCensusArithmetic() {
    ReplayTally tally;
    tally.frames = 4;
    tally.operations = {400, 200, 100};
    tally.seen = {392, 190, 100};
    tally.distinctKeys = 300;
    tally.runs = 80;
    tally.workRuns = 60;
    tally.runsAtOrdinal = 72;
    tally.runsAnywhere = 76;
    tally.workInRunsAtOrdinal = 540;
    tally.workInRunsAnywhere = 570;
    tally.missedParts[static_cast<std::size_t>(KeyPart::Program)] = 8;
    tally.missedParts[KeyParts] = 10;
    const auto shares = Summarize(tally);
    const auto near = [](double a, double b) { return std::abs(a - b) < 1e-9; };
    Expect(near(shares.operationsPerFrame[0], 100.0) && near(shares.operationsPerFrame[1], 50.0) && near(shares.operationsPerFrame[2], 25.0), "operations a frame by kind");
    Expect(near(shares.keysSeen, 100.0 * 682.0 / 700.0) && near(shares.keysSeenByClass[0], 98.0) && near(shares.keysSeenByClass[1], 95.0), "key hit shares by kind");
    Expect(near(shares.runsPerFrame, 20.0) && near(shares.workRunsPerFrame, 15.0) && near(shares.distinctKeysPerFrame, 75.0), "runs and distinct keys a frame");
    Expect(near(shares.runsAtOrdinal, 90.0) && near(shares.runsAnywhere, 95.0), "run hit shares");
    Expect(near(shares.workInRunsAtOrdinal, 90.0) && near(shares.workInRunsAnywhere, 95.0), "draws and dispatches in repeated runs");
    Expect(near(shares.missesPerFrame[0], 2.0) && near(shares.missesPerFrame[1], 2.5) && near(shares.missesPerFrame[2], 0.0), "misses a frame by kind");
    Expect(near(shares.missedPartsPerFrame[static_cast<std::size_t>(KeyPart::Program)], 2.0) && near(shares.missedPartsPerFrame[KeyParts], 2.5), "misses by first differing part");
    ReplayTally doubled = tally;
    doubled.Add(tally);
    Expect(doubled.frames == 8u && doubled.operations[0] == 800u && doubled.missedParts[KeyParts] == 20u, "tallies add");
    const auto line = StructKey::FormatCensus(tally);
    Expect(line.rfind("[recode-replay] 4 frames; per frame: operations 175.0 (draws 100.0, dispatches 50.0, other 25.0), runs 20.0 (15.0 with draws or dispatches)", 0) == 0, "the census line starts with frames, operations and runs");
    Expect(line.find("same ordinal of the frame before 90.0 %, to any run of it 95.0 %") != std::string::npos, "the census line gives the run hit shares");
}

void testCensusCountsDecodedFrames() {
    static_cast<void>(StructKey::TakeCensus());
    DecodeState state(0);
    state.EnableStructure();
    const auto frameWith = [&](const DrawFrame& frame, std::uint32_t handle) {
        Stream stream;
        addDraw(stream, frame);
        stream.Flip(handle);
        static_cast<void>(decode(stream, state));
    };
    DrawFrame frame;
    frameWith(frame, 1);
    frame.pointerLow = 0x9000;
    frame.colorBase = 0x55500;
    frameWith(frame, 2);
    frame.program = 0x7000;
    frameWith(frame, 3);
    frame.targetMask = 0x1;
    frameWith(frame, 4);
    const auto tally = StructKey::TakeCensus();
    Expect(tally.frames == 3u, "frames after the first are published");
    Expect(tally.operations[0] == 3u && tally.operations[2] == 3u, "each frame has one draw and one flip");
    Expect(tally.seen[0] == 1u && tally.seen[2] == 3u, "only the draw with new data words repeats a key; flips with new handles always do");
    Expect(tally.runs == 3u && tally.workRuns == 3u && tally.runsAtOrdinal == 1u && tally.runsAnywhere == 1u, "one run a frame, repeated once");
    Expect(tally.workInRunsAtOrdinal == 1u && tally.workInRunsAnywhere == 1u, "one draw in a repeated run");
    Expect(tally.distinctKeys == 6u, "two distinct keys a frame");
    Expect(tally.missedParts[static_cast<std::size_t>(KeyPart::Program)] == 1u, "a changed program is named as the first differing part");
    Expect(tally.missedParts[static_cast<std::size_t>(KeyPart::Context)] == 1u, "a changed target mask is named as a context difference");
    Expect(std::ranges::count(tally.missedParts, 0u) == static_cast<long>(MissBuckets) - 2, "no other part is named");
}

void testPatchRingWraps() {
    Stream stream;
    for (std::uint32_t index = 0; index < 64; ++index) {
        stream.SetShader(0x00c, index);
        stream.SetShader(0x00b, 1u << 1u);
        stream.Draw(3);
    }
    DecodeState state(0);
    state.EnableStructure();
    Recorded sink(state);
    for (std::uint32_t round = 0; round < 400; ++round) DecodeSubmission(stream.submission, state, sink);
    const auto& last = sink.operations.back();
    const auto patch = state.Patch(last);
    Expect(!patch.empty() && patchValue({patch.begin(), patch.end()}, PatchSource::Shader, 0x00c) == 63u, "the newest patch is readable after the ring wrapped");
    Expect(state.Patch(sink.operations.front()).empty(), "a patch the ring overwrote is no longer served");
    Expect(std::ranges::all_of(sink.patches, [](const auto& words) { return !words.empty(); }), "every patch was readable when its operation was emitted");
}

void benchmarkDecode() {
    Stream stream;
    for (std::uint32_t index = 0; index < 2000; ++index) {
        if (index % 4u == 0u) stream.SetContext(0x8e, index);
        if (index % 4u == 1u) stream.SetContext(0x318, index << 8u);
        stream.SetShader(0x00b, 8u << 1u);
        stream.SetShader(0x00c, index);
        stream.SetShader(0x00d, 0x42);
        stream.SetShader(0x08c, index * 2u);
        stream.DrawIndexed(0x3515600000ull + index * 64u, 30u + index % 7u);
    }
    struct Counting : Sink {
        explicit Counting(DecodeState& state) : state(state) {}
        void Emit(const Operation& operation) override {
            state.RetireBefore(operation.snapshots);
            ++count;
        }
        void MakeRoom() override {}
        DecodeState& state;
        std::uint64_t count = 0;
    };
    const auto measure = [&](bool structure) {
        DecodeState state(0);
        if (structure) state.EnableStructure();
        Counting sink(state);
        DecodeSubmission(stream.submission, state, sink);
        const auto start = std::chrono::steady_clock::now();
        for (int round = 0; round < 20; ++round) DecodeSubmission(stream.submission, state, sink);
        const auto spent = std::chrono::duration<double, std::nano>(std::chrono::steady_clock::now() - start).count();
        return spent / static_cast<double>(sink.count - 2000u);
    };
    const auto off = measure(false);
    const auto on = measure(true);
    std::printf("[struct-key-bench] decode %.0f ns an operation without the key, %.0f ns with it (+%.0f ns)\n", off, on, on - off);
}

}

int main() {
    testOffMeansNothing();
    testDataWordsLeaveTheKey();
    testStructureChangesTheKey();
    testTargetBasesStayOutOfTheKey();
    testDispatchKeysAndPatches();
    testRunsAreCutAtSyncPoints();
    testRunKeysAreStableAcrossFrames();
    testCensusArithmetic();
    testCensusCountsDecodedFrames();
    testPatchRingWraps();
    benchmarkDecode();
    if (failures != 0) {
        std::fprintf(stderr, "%d failure(s)\n", failures);
        return 1;
    }
    std::printf("unified struct key tests passed\n");
    return 0;
}
