#include "prx/libSceAgcDriver/Unified/include/StructKey.hpp"
#include "prx/libSceAgcDriver/Execution/include/QueueState.hpp"
#include "prx/libSceAgcDriver/Execution/include/Driver/Draw/DrawRegisterKey.hpp"
#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <utility>

namespace AgcDriver::Unified {

namespace {

constexpr std::uint64_t RunSeed = 0x72756e5f6b657931ull;
constexpr std::size_t FrameLimit = std::size_t{1} << 17u;

std::uint64_t mix(std::uint64_t hash, std::uint64_t value) {
    hash ^= value + 0x9e3779b97f4a7c15ull + (hash << 6u) + (hash >> 2u);
    return hash * 0xbf58476d1ce4e5b9ull;
}

std::uint64_t contribution(std::uint32_t offset, std::uint32_t value) {
    auto hash = ((static_cast<std::uint64_t>(offset) << 32u) | value) + 0x9e3779b97f4a7c15ull;
    hash = (hash ^ (hash >> 30u)) * 0xbf58476d1ce4e5b9ull;
    hash = (hash ^ (hash >> 27u)) * 0x94d049bb133111ebull;
    return hash ^ (hash >> 31u);
}

constexpr std::size_t TargetAddressCount = 74;

constexpr std::array<std::uint32_t, TargetAddressCount> targetAddresses = [] {
    std::array<std::uint32_t, TargetAddressCount> list{};
    std::size_t at = 0;
    for (const auto offset : {0x005u, 0x012u, 0x013u, 0x014u, 0x015u, 0x01au, 0x01bu, 0x01cu, 0x01du, 0x01eu}) list[at++] = offset;
    for (std::uint32_t slot = 0; slot < 8u; ++slot) {
        for (const auto word : {0x318u, 0x31fu, 0x321u, 0x325u}) list[at++] = word + slot * 0xfu;
    }
    for (const auto base : {0x390u, 0x398u, 0x3a0u, 0x3a8u}) {
        for (std::uint32_t slot = 0; slot < 8u; ++slot) list[at++] = base + slot;
    }
    return list;
}();

constexpr std::array<std::pair<std::uint32_t, std::uint32_t>, 37> targetPairs = [] {
    std::array<std::pair<std::uint32_t, std::uint32_t>, 37> list{};
    std::size_t at = 0;
    for (const auto pair : {std::pair{0x005u, 0x01eu}, std::pair{0x012u, 0x01au}, std::pair{0x013u, 0x01bu}, std::pair{0x014u, 0x01cu}, std::pair{0x015u, 0x01du}}) list[at++] = pair;
    for (std::uint32_t slot = 0; slot < 8u; ++slot) {
        list[at++] = {0x318u + slot * 0xfu, 0x390u + slot};
        list[at++] = {0x31fu + slot * 0xfu, 0x398u + slot};
        list[at++] = {0x321u + slot * 0xfu, 0x3a0u + slot};
        list[at++] = {0x325u + slot * 0xfu, 0x3a8u + slot};
    }
    return list;
}();

constexpr std::array<std::uint32_t, 12> drawPrograms{0x008u, 0x009u, 0x048u, 0x049u, 0x088u, 0x089u, 0x0c8u, 0x0c9u, 0x108u, 0x109u, 0x148u, 0x149u};
constexpr std::array<std::uint32_t, 10> computeRegisters{0x204u, 0x205u, 0x206u, 0x207u, 0x208u, 0x209u, 0x212u, 0x213u, 0x215u, 0x228u};

std::uint32_t drawDataWords(std::uint32_t opcode) {
    switch (opcode) {
        case 0x27: return 0x1eu;
        case 0x2d: return 0x02u;
        case 0x35: return 0x0eu;
        case 0x24: case 0x25: return 0x02u;
        case 0x2c: case 0x38: return 0x02u | 0x20u | 0x40u | 0x80u;
        default: return 0u;
    }
}

std::uint32_t dispatchDataWords(std::uint32_t opcode, std::size_t words) {
    if (opcode == 0x15) return 0x0eu;
    return words == 4u ? 0x06u : 0x02u;
}

std::uint64_t present(const Registers& registers, std::uint32_t offset) {
    return registers.contains(offset) ? (std::uint64_t{1} << 32u) | registers.at(offset) : 0u;
}

std::uint64_t wideAt(const Registers& registers, std::uint32_t low, std::uint32_t high) {
    return mix(present(registers, low), present(registers, high));
}

struct Census {
    std::mutex mutex;
    ReplayTally total;
};

Census& census() {
    static auto& shared = *new Census();
    return shared;
}

std::atomic<std::uint64_t>& flips() {
    static std::atomic<std::uint64_t> shared{0};
    return shared;
}

}

void ReplayTally::Add(const ReplayTally& other) {
    frames += other.frames;
    for (std::size_t index = 0; index < OpClasses; ++index) {
        operations[index] += other.operations[index];
        seen[index] += other.seen[index];
    }
    distinctKeys += other.distinctKeys;
    runs += other.runs;
    workRuns += other.workRuns;
    runsAtOrdinal += other.runsAtOrdinal;
    runsAnywhere += other.runsAnywhere;
    workInRunsAtOrdinal += other.workInRunsAtOrdinal;
    workInRunsAnywhere += other.workInRunsAnywhere;
    for (std::size_t index = 0; index < MissBuckets; ++index) missedParts[index] += other.missedParts[index];
}

ReplayShares Summarize(const ReplayTally& tally) {
    ReplayShares shares;
    shares.frames = static_cast<double>(tally.frames);
    const auto each = [&](std::uint64_t value) { return tally.frames == 0u ? 0.0 : static_cast<double>(value) / static_cast<double>(tally.frames); };
    const auto share = [](std::uint64_t part, std::uint64_t whole) { return whole == 0u ? 0.0 : 100.0 * static_cast<double>(part) / static_cast<double>(whole); };
    std::uint64_t operations = 0;
    std::uint64_t seen = 0;
    for (std::size_t index = 0; index < OpClasses; ++index) {
        operations += tally.operations[index];
        seen += tally.seen[index];
        shares.operationsPerFrame[index] = each(tally.operations[index]);
        shares.keysSeenByClass[index] = share(tally.seen[index], tally.operations[index]);
        shares.missesPerFrame[index] = each(tally.operations[index] - std::min(tally.seen[index], tally.operations[index]));
    }
    const auto work = tally.operations[static_cast<std::size_t>(OpClass::Draw)] + tally.operations[static_cast<std::size_t>(OpClass::Dispatch)];
    shares.runsPerFrame = each(tally.runs);
    shares.workRunsPerFrame = each(tally.workRuns);
    shares.distinctKeysPerFrame = each(tally.distinctKeys);
    shares.keysSeen = share(seen, operations);
    shares.runsAtOrdinal = share(tally.runsAtOrdinal, tally.runs);
    shares.runsAnywhere = share(tally.runsAnywhere, tally.runs);
    shares.workInRunsAtOrdinal = share(tally.workInRunsAtOrdinal, work);
    shares.workInRunsAnywhere = share(tally.workInRunsAnywhere, work);
    for (std::size_t index = 0; index < MissBuckets; ++index) shares.missedPartsPerFrame[index] = each(tally.missedParts[index]);
    return shares;
}

namespace StructKey {

bool Enabled() {
    static const bool on = [] {
        const auto set = [](const char* value) { return value != nullptr && *value != '\0' && std::strcmp(value, "0") != 0; };
        const char* recordReplay = std::getenv("APS5_RECODE_RECORD_REPLAY");
        const bool rrOn = recordReplay == nullptr || *recordReplay == '\0' || std::strcmp(recordReplay, "0") != 0;
        return rrOn || set(std::getenv("APS5_RECODE_STRUCT_KEY")) || set(std::getenv("APS5_RECODE_REPLAY"));
    }();
    return on;
}

std::span<const std::uint32_t> TargetAddressRegisters() {
    return targetAddresses;
}

void Publish(const ReplayTally& frame) {
    auto& held = census();
    std::lock_guard lock(held.mutex);
    held.total.Add(frame);
}

ReplayTally TakeCensus() {
    auto& held = census();
    std::lock_guard lock(held.mutex);
    return std::exchange(held.total, ReplayTally{});
}

std::string FormatCensus(const ReplayTally& tally) {
    const auto shares = Summarize(tally);
    const auto& ops = shares.operationsPerFrame;
    const auto& seen = shares.keysSeenByClass;
    const auto& misses = shares.missesPerFrame;
    const auto& parts = shares.missedPartsPerFrame;
    char text[1024];
    std::snprintf(text, sizeof(text),
        "[recode-replay] %llu frames; per frame: operations %.1f (draws %.1f, dispatches %.1f, other %.1f), runs %.1f (%.1f with draws or dispatches), distinct keys %.1f; keys seen in the frame before %.1f %% (draws %.1f %%, dispatches %.1f %%, other %.1f %%); runs equal to the run at the same ordinal of the frame before %.1f %%, to any run of it %.1f %%; draws and dispatches in such runs %.1f %% and %.1f %%; misses a frame: draws %.1f, dispatches %.1f, other %.1f; first differing part: packet %.1f, program %.1f, shader %.1f, context %.1f, user config %.1f, layout %.1f, scalars %.1f, no counterpart %.1f\n",
        static_cast<unsigned long long>(tally.frames), ops[0] + ops[1] + ops[2], ops[0], ops[1], ops[2], shares.runsPerFrame, shares.workRunsPerFrame, shares.distinctKeysPerFrame, shares.keysSeen, seen[0], seen[1], seen[2], shares.runsAtOrdinal, shares.runsAnywhere, shares.workInRunsAtOrdinal, shares.workInRunsAnywhere, misses[0], misses[1], misses[2],
        parts[0], parts[1], parts[2], parts[3], parts[4], parts[5], parts[6], parts[7]);
    return text;
}

std::string CensusLine() {
    if (!Enabled()) return {};
    ReplayTally tally;
    {
        auto& held = census();
        std::lock_guard lock(held.mutex);
        if (held.total.frames == 0u) return {};
        tally = std::exchange(held.total, ReplayTally{});
    }
    return FormatCensus(tally);
}

}

bool StructKeys::KeySet::Insert(std::uint64_t key) {
    if (key == 0u) key = 1u;
    if ((count + 1u) * 2u > slots.size()) grow();
    const auto mask = slots.size() - 1u;
    for (auto index = static_cast<std::size_t>(key ^ (key >> 29u)) & mask;; index = (index + 1u) & mask) {
        if (slots[index] == key) return false;
        if (slots[index] != 0u) continue;
        slots[index] = key;
        ++count;
        return true;
    }
}

bool StructKeys::KeySet::Contains(std::uint64_t key) const {
    if (key == 0u) key = 1u;
    const auto mask = slots.size() - 1u;
    for (auto index = static_cast<std::size_t>(key ^ (key >> 29u)) & mask;; index = (index + 1u) & mask) {
        if (slots[index] == key) return true;
        if (slots[index] == 0u) return false;
    }
}

void StructKeys::KeySet::Clear() {
    if (count == 0u) return;
    std::fill(slots.begin(), slots.end(), 0u);
    count = 0;
}

void StructKeys::KeySet::grow() {
    auto old = std::move(slots);
    slots.assign(old.size() * 2u, 0u);
    count = 0;
    for (const auto key : old) {
        if (key != 0u) Insert(key);
    }
}

StructKeys::StructKeys() : runHash(RunSeed), flipsSeen(flips().load(std::memory_order_relaxed)) {
    currentOps.reserve(4096);
    previousOps.reserve(4096);
    context.words.reserve(TargetAddressCount);
    drawShader.words.reserve(128);
    dispatchShader.words.reserve(16);
}

void StructKeys::begin() {
    const auto offset = static_cast<std::size_t>(written & (PatchCapacity - 1u));
    if (offset + PatchLimit > PatchCapacity) written += PatchCapacity - offset;
    patchFirst = written;
    parts = {};
}

void StructKeys::push(PatchSource source, std::uint32_t index, std::uint32_t value) {
    if (written - patchFirst >= PatchLimit) return;
    ring[static_cast<std::size_t>(written & (PatchCapacity - 1u))] = {PatchFrom(source, index), value};
    ++written;
}

void StructKeys::pushWide(PatchSource source, std::uint32_t lowIndex, std::uint64_t value) {
    push(source, lowIndex, static_cast<std::uint32_t>(value));
    push(source, lowIndex + 1u, static_cast<std::uint32_t>(value >> 32u));
}

void StructKeys::append(const BankPart& bank) {
    for (const auto& word : bank.words) {
        if (written - patchFirst >= PatchLimit) return;
        ring[static_cast<std::size_t>(written & (PatchCapacity - 1u))] = word;
        ++written;
    }
}

std::uint64_t StructKeys::packetPart(const Operation& operation, std::span<const std::uint32_t> packet, std::uint32_t dataWords) {
    auto part = mix(mix(0x7061636b6574ull, static_cast<std::uint64_t>(operation.kind)), operation.predicated ? 1u : 0u);
    if (packet.empty()) return part;
    part = mix(part, packet[0]);
    for (std::size_t index = 1; index < packet.size(); ++index) {
        if (index < 32u && ((dataWords >> index) & 1u) != 0u) push(PatchSource::Packet, static_cast<std::uint32_t>(index), packet[index]);
        else part = mix(part, (static_cast<std::uint64_t>(index) << 32u) | packet[index]);
    }
    return part;
}

void StructKeys::contextPart(std::uint64_t id, const QueueState& queue) {
    if (id != 0u && context.id == id) return;
    context.id = id;
    context.words.clear();
    const auto& registers = queue.context;
    auto part = DriverDetail::DrawKeyFingerprints(queue).context;
    std::uint64_t layout = 0x636f6e74657874ull;
    for (const auto offset : targetAddresses) {
        if (!registers.contains(offset)) continue;
        const auto value = registers.at(offset);
        part ^= contribution(offset, value);
        layout = mix(layout, offset);
        context.words.push_back({PatchFrom(PatchSource::Context, offset), value});
    }
    std::uint64_t nonZero = 0;
    const auto raw = [&](std::uint32_t offset) {
        const auto it = registers.find(offset);
        return it != registers.end() ? it->second : 0u;
    };
    for (std::size_t index = 0; index < targetPairs.size(); ++index) {
        const auto [low, high] = targetPairs[index];
        if (raw(low) != 0u || raw(high) != 0u) nonZero |= std::uint64_t{1} << index;
    }
    const bool depthInPlace = wideAt(registers, 0x012u, 0x01au) == wideAt(registers, 0x014u, 0x01cu);
    const bool stencilInPlace = wideAt(registers, 0x013u, 0x01bu) == wideAt(registers, 0x015u, 0x01du);
    context.part = part;
    context.layout = mix(mix(layout, nonZero), (depthInPlace ? 1u : 0u) | (stencilInPlace ? 2u : 0u));
}

void StructKeys::drawShaderPart(std::uint64_t id, const QueueState& queue) {
    if (id != 0u && drawShader.id == id) return;
    drawShader.id = id;
    drawShader.words.clear();
    const auto& registers = queue.shader;
    drawShader.part = DriverDetail::DrawKeyFingerprints(queue).shader;
    std::uint64_t program = 0x70726f6772616dull;
    for (const auto offset : drawPrograms) program = mix(program, present(registers, offset));
    drawShader.program = program;
    std::uint64_t layout = 0x75736572ull;
    const auto words = [&](std::uint32_t base, std::uint32_t count) {
        for (auto it = registers.lower_bound(base); it != registers.end() && (*it).first < base + count; ++it) {
            const auto [offset, value] = *it;
            layout = mix(layout, offset);
            drawShader.words.push_back({PatchFrom(PatchSource::Shader, offset), value});
        }
    };
    for (const auto base : {0x00cu, 0x04cu, 0x08cu, 0x10cu}) {
        const auto limit = base == 0x04cu ? 16u : 32u;
        const auto resources = present(registers, base - 1u);
        const auto value = static_cast<std::uint32_t>(resources);
        const auto count = resources == 0u ? 0u : ((value >> 1u) & 0x1fu) | (((value >> 27u) & 1u) << 5u);
        words(base, std::min(count, limit));
    }
    words(0x082u, 2u);
    words(0x102u, 2u);
    drawShader.layout = layout;
}

void StructKeys::dispatchShaderPart(std::uint64_t id, const QueueState& queue) {
    if (id != 0u && dispatchShader.id == id) return;
    dispatchShader.id = id;
    dispatchShader.words.clear();
    const auto& registers = queue.shader;
    std::uint64_t part = 0x636f6d70757465ull;
    for (const auto offset : computeRegisters) part = mix(part, present(registers, offset));
    dispatchShader.part = part;
    dispatchShader.program = mix(mix(0x70726f6772616dull, present(registers, 0x20cu)), present(registers, 0x20du));
    std::uint64_t layout = 0x75736572ull;
    const auto rsrc2 = present(registers, 0x213u);
    const auto count = std::min<std::uint32_t>((static_cast<std::uint32_t>(rsrc2) >> 1u) & 0x1fu, 16u);
    for (auto it = registers.lower_bound(0x240u); it != registers.end() && (*it).first < 0x240u + count; ++it) {
        const auto [offset, value] = *it;
        layout = mix(layout, offset);
        dispatchShader.words.push_back({PatchFrom(PatchSource::Shader, offset), value});
    }
    dispatchShader.layout = layout;
}

void StructKeys::userConfigPart(std::uint64_t id, const QueueState& queue) {
    if (id != 0u && userConfig.id == id) return;
    userConfig.id = id;
    userConfig.words.clear();
    userConfig.part = DriverDetail::DrawKeyFingerprints(queue).userConfig;
    const bool offset = queue.userConfig.contains(0x24au);
    userConfig.layout = mix(0x636f6e666967ull, offset ? 1u : 0u);
    if (offset) userConfig.words.push_back({PatchFrom(PatchSource::UserConfig, 0x24au), queue.userConfig.at(0x24au)});
}

void StructKeys::Draw(Operation& operation, std::span<const std::uint32_t> packet, const QueueState& queue) {
    begin();
    const auto opcode = packet.empty() ? 0u : (packet[0] >> 8u) & 0xffu;
    parts[static_cast<std::size_t>(KeyPart::Packet)] = packetPart(operation, packet, drawDataWords(opcode));
    pushWide(PatchSource::Scalar, static_cast<std::uint32_t>(PatchScalar::IndexBaseLow), queue.indexBase);
    pushWide(PatchSource::Scalar, static_cast<std::uint32_t>(PatchScalar::DrawIndirectBaseLow), queue.drawIndirectBase);
    if (queue.indexBufferSize) push(PatchSource::Scalar, static_cast<std::uint32_t>(PatchScalar::IndexBufferSize), *queue.indexBufferSize);
    push(PatchSource::Scalar, static_cast<std::uint32_t>(PatchScalar::InstanceCount), queue.instanceCount);
    auto scalars = mix(mix(0x7363616c617273ull, queue.indexType), queue.indexBufferSize.has_value() ? 1u : 0u);
    if (queue.splitRenderExtent) scalars = mix(scalars, (static_cast<std::uint64_t>((*queue.splitRenderExtent)[0]) << 32u) | (*queue.splitRenderExtent)[1]);
    parts[static_cast<std::size_t>(KeyPart::Scalars)] = scalars;
    contextPart(operation.snapshots.context, queue);
    drawShaderPart(operation.snapshots.shader, queue);
    userConfigPart(operation.snapshots.userConfig, queue);
    append(context);
    append(drawShader);
    append(userConfig);
    parts[static_cast<std::size_t>(KeyPart::Program)] = drawShader.program;
    parts[static_cast<std::size_t>(KeyPart::Shader)] = drawShader.part;
    parts[static_cast<std::size_t>(KeyPart::Context)] = context.part;
    parts[static_cast<std::size_t>(KeyPart::UserConfig)] = userConfig.part;
    parts[static_cast<std::size_t>(KeyPart::Layout)] = mix(mix(drawShader.layout, context.layout), userConfig.layout);
    finish(operation, OpClass::Draw);
}

void StructKeys::Dispatch(Operation& operation, std::span<const std::uint32_t> packet, const QueueState& queue) {
    begin();
    const auto opcode = packet.empty() ? 0u : (packet[0] >> 8u) & 0xffu;
    parts[static_cast<std::size_t>(KeyPart::Packet)] = packetPart(operation, packet, dispatchDataWords(opcode, packet.size()));
    if (opcode == 0x16u && packet.size() == 3u) pushWide(PatchSource::Scalar, static_cast<std::uint32_t>(PatchScalar::DispatchIndirectBaseLow), queue.dispatchIndirectBase);
    dispatchShaderPart(operation.snapshots.shader, queue);
    append(dispatchShader);
    parts[static_cast<std::size_t>(KeyPart::Program)] = dispatchShader.program;
    parts[static_cast<std::size_t>(KeyPart::Shader)] = dispatchShader.part;
    parts[static_cast<std::size_t>(KeyPart::Layout)] = dispatchShader.layout;
    finish(operation, OpClass::Dispatch);
}

void StructKeys::Other(Operation& operation) {
    begin();
    auto part = mix(mix(0x6f74686572ull, static_cast<std::uint64_t>(operation.kind)), operation.opcode);
    part = mix(mix(part, operation.size), operation.mask);
    part = mix(mix(part, operation.function), operation.predicated ? 1u : 0u);
    parts[static_cast<std::size_t>(KeyPart::Packet)] = part;
    if (operation.kind != OpKind::SubmissionEnd && operation.kind != OpKind::Marker) {
        pushWide(PatchSource::Field, static_cast<std::uint32_t>(PatchField::AddressLow), operation.address);
        pushWide(PatchSource::Field, static_cast<std::uint32_t>(PatchField::ValueLow), operation.value);
    }
    finish(operation, OpClass::Other);
}

std::size_t StructKeys::missedPart(const OpParts& now, std::uint32_t position) const {
    if (runOrdinal >= previousRunStarts.size()) return KeyParts;
    const auto at = previousRunStarts[runOrdinal] + position;
    const auto end = runOrdinal + 1u < previousRunStarts.size() ? previousRunStarts[runOrdinal + 1u] : previousOps.size();
    if (at >= end) return KeyParts;
    const auto& before = previousOps[at];
    if (before.kind != now.kind) return static_cast<std::size_t>(KeyPart::Packet);
    for (std::size_t index = 0; index < KeyParts; ++index) {
        if (before.parts[index] != now.parts[index]) return index;
    }
    return KeyParts;
}

void StructKeys::finish(Operation& operation, OpClass kind) {
    auto key = mix(0x6b6579ull, static_cast<std::uint64_t>(kind));
    for (const auto part : parts) key = mix(key, part);
    if (key == 0u) key = 1u;
    auto& facts = operation.structure;
    facts.key = key;
    facts.run = runSerial;
    facts.ordinal = runOrdinal;
    facts.position = runPosition++;
    facts.patchFirst = patchFirst;
    facts.patchCount = static_cast<std::uint32_t>(written - patchFirst);
    facts.closesRun = CutsRun(operation.kind);
    runHash = mix(runHash, key);
    if (kind != OpClass::Other) ++runWork;
    const auto index = static_cast<std::size_t>(kind);
    ++tally.operations[index];
    if (currentKeys.Insert(key)) ++tally.distinctKeys;
    const OpParts now{parts, kind};
    if (havePrevious) {
        if (previousKeys.Contains(key)) ++tally.seen[index];
        else ++tally.missedParts[missedPart(now, facts.position)];
    }
    currentOps.push_back(now);
    if (!facts.closesRun) return;
    closeRun();
    if (operation.kind == OpKind::Flip) endFrame(true);
    else if (flips().load(std::memory_order_relaxed) != flipsSeen || currentOps.size() >= FrameLimit) endFrame(false);
}

void StructKeys::closeRun() {
    const auto key = runHash == 0u ? 1u : runHash;
    ++tally.runs;
    if (runWork != 0u) ++tally.workRuns;
    if (havePrevious) {
        if (runOrdinal < previousRuns.size() && previousRuns[runOrdinal] == key) {
            ++tally.runsAtOrdinal;
            tally.workInRunsAtOrdinal += runWork;
        }
        if (previousRunSet.Contains(key)) {
            ++tally.runsAnywhere;
            tally.workInRunsAnywhere += runWork;
        }
    }
    currentRuns.push_back(key);
    currentRunStarts.push_back(runStart);
    currentRunSet.Insert(key);
    lastRunKey = key;
    ++runSerial;
    ++runOrdinal;
    runPosition = 0;
    runHash = RunSeed;
    runWork = 0;
    runStart = currentOps.size();
}

void StructKeys::endFrame(bool flipped) {
    flipsSeen = flipped ? flips().fetch_add(1, std::memory_order_relaxed) + 1u : flips().load(std::memory_order_relaxed);
    if (havePrevious) {
        tally.frames = flipped ? 1u : 0u;
        StructKey::Publish(tally);
    }
    tally = {};
    std::swap(previousKeys, currentKeys);
    currentKeys.Clear();
    std::swap(previousRunSet, currentRunSet);
    currentRunSet.Clear();
    std::swap(previousRuns, currentRuns);
    currentRuns.clear();
    std::swap(previousRunStarts, currentRunStarts);
    currentRunStarts.clear();
    std::swap(previousOps, currentOps);
    currentOps.clear();
    havePrevious = true;
    runOrdinal = 0;
    runStart = 0;
    ++framesEnded;
}

std::span<const PatchWord> StructKeys::Patch(const Operation& operation) const {
    const auto& facts = operation.structure;
    if (!facts.Present() || facts.patchCount == 0u) return {};
    if (facts.patchFirst + facts.patchCount > written || written - facts.patchFirst > PatchCapacity) return {};
    return {ring.data() + static_cast<std::size_t>(facts.patchFirst & (PatchCapacity - 1u)), facts.patchCount};
}

std::uint64_t StructKeys::PreviousRun(std::uint32_t ordinal) const {
    return ordinal < previousRuns.size() ? previousRuns[ordinal] : 0u;
}

}
