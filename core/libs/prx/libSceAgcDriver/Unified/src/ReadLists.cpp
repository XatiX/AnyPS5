#include "prx/libSceAgcDriver/Unified/include/ReadLists.hpp"
#include "prx/libSceAgcDriver/Unified/include/TableUpdates.hpp"
#include "prx/libSceAgcDriver/Unified/include/Events.hpp"
#include "prx/libSceAgcDriver/Unified/include/MemoryCore.hpp"
#include "prx/libSceAgcDriver/Unified/include/StageCosts.hpp"
#include "prx/libSceAgcDriver/Execution/include/GuestMemory.hpp"
#include "Optimization/ResourceMaterializer.hpp"
#include "Optimization/SrtWalker.hpp"
#include "Optimization/SrtWalker/SrtTape.hpp"
#include "RdnaDecoder/RdnaInstructionDecoder.hpp"
#include <algorithm>
#include <atomic>
#include <bit>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <mutex>
#include <string_view>
#include <type_traits>
#include <utility>

namespace AgcDriver::Unified::ReadLists {

namespace {

constexpr std::uint64_t AddressMask = 0x0000ffffffffffffull;
constexpr std::uint32_t LoKeyMask = 3u;
constexpr std::uint32_t HiKeyMask = 0xffff0000u;
constexpr std::uint32_t MaxDepth = 1024;

bool isLeaf(NodeOp op) {
    return op == NodeOp::UserData || op == NodeOp::Read || op == NodeOp::ReadConstBuffer;
}

bool isRead(NodeOp op) {
    return op == NodeOp::Read || op == NodeOp::ReadConstBuffer;
}

struct LeafUse {
    bool used = false;
    bool key = false;
    bool image = false;
    bool address = false;
    std::uint32_t mask = 0;
};

bool guardsDecide(const ReadGraph& graph) {
    if (!graph.allBranches) return true;
    std::vector<std::uint8_t> reopened(graph.gates, 0u);
    for (const auto& block : graph.blocks) {
        for (const auto gate : block.gates) {
            if (gate >= graph.flatGates) return true;
            if (gate < reopened.size()) reopened[gate] = 1u;
        }
    }
    bool required = false;
    for (std::size_t source = 0; source < graph.requiredBlocks.size(); ++source) {
        if (graph.requiredBlocks[source].empty()) continue;
        required = true;
        if (source >= reopened.size() || reopened[source] == 0u) return true;
    }
    if (!required) return false;
    for (std::size_t image = 0; image < graph.imageSources.size(); ++image) {
        const auto source = graph.imageSources[image];
        if (source >= graph.requiredBlocks.size() || graph.requiredBlocks[source].empty()) continue;
        const auto gate = graph.imageGates + image;
        if (gate >= reopened.size() || reopened[gate] == 0u) return true;
    }
    return false;
}

class Classifier {
public:
    explicit Classifier(const ReadGraph& graph) : graph(graph), genericSeen(graph.nodes.size(), 0u), readSeen(graph.nodes.size(), 0u), leafOfNode(graph.nodes.size(), NoLeaf), uses(graph.userWords) {}

    bool Run() {
        if (graph.userWords > MaxUserWords) return refuse("user data past 64 words");
        for (std::uint32_t position = 0; position < graph.outputs.size(); ++position) {
            const auto& output = graph.outputs[position];
            if (output.node >= graph.nodes.size()) return refuse("output outside the graph");
            if (output.role == Role::Guard) continue;
            const auto& node = graph.nodes[output.node];
            if (!isLeaf(node.op)) {
                generic(output.node, 0);
                continue;
            }
            const auto leaf = leafFor(output.node, 0);
            if (leaf == NoLeaf) return false;
            outputUse(leaf, output, position);
        }
        if (!guardsDecide(graph)) return refusal == nullptr;
        guardWalk = true;
        for (const auto& output : graph.outputs) {
            if (output.role == Role::Guard) generic(output.node, 0);
        }
        guardWalk = false;
        return refusal == nullptr;
    }

    const char* refusal = nullptr;
    const ReadGraph& graph;
    std::vector<std::uint8_t> genericSeen;
    std::vector<std::uint8_t> readSeen;
    std::vector<std::uint16_t> leafOfNode;
    std::vector<LeafUse> uses;
    std::vector<ShapeRead> reads;
    std::vector<Patch> patches;

private:
    bool guardWalk = false;

    bool refuse(const char* why) {
        if (refusal == nullptr) refusal = why;
        return false;
    }

    std::uint16_t userLeaf(std::uint64_t word) {
        if (word >= graph.userWords) {
            refuse("user word past the stage's count");
            return NoLeaf;
        }
        uses[static_cast<std::size_t>(word)].used = true;
        return static_cast<std::uint16_t>(word);
    }

    std::uint16_t leafFor(std::uint32_t index, std::uint32_t depth) {
        const auto& node = graph.nodes[index];
        if (node.op == NodeOp::UserData) return userLeaf(node.immediate);
        read(index, depth);
        return leafOfNode[index];
    }

    void addressUse(std::uint16_t leaf, std::uint32_t mask) {
        if (leaf == NoLeaf) return;
        auto& use = uses[leaf];
        use.used = true;
        use.address = true;
        use.mask |= mask;
    }

    void outputUse(std::uint16_t leaf, const GraphOutput& output, std::uint32_t position) {
        auto& use = uses[leaf];
        use.used = true;
        switch (output.role) {
            case Role::Buffer:
            case Role::KnownBuffer:
            case Role::KnownPointer:
                if (output.dword == 0u) addressUse(leaf, LoKeyMask);
                else if (output.dword == 1u) addressUse(leaf, HiKeyMask);
                else use.key = true;
                break;
            case Role::Image:
                if (output.dword == 0u) {
                    use.image = true;
                } else if (output.dword == 1u) {
                    use.image = true;
                    use.mask |= 0xffffff00u;
                } else {
                    use.key = true;
                }
                break;
            case Role::Sampler:
            case Role::Guard:
            case Role::TableSource: use.key = true; break;
            case Role::Flat: break;
        }
        if (output.role != Role::Sampler && output.role != Role::Guard && output.role != Role::TableSource && (output.role != Role::Image || output.dword <= 1u)) patches.push_back({output.role, output.index, output.dword, leaf, position});
    }

    void generic(std::uint32_t index, std::uint32_t depth) {
        if (refusal != nullptr) return;
        if (index >= graph.nodes.size()) {
            refuse("argument outside the graph");
            return;
        }
        if (depth > MaxDepth) {
            refuse("graph too deep");
            return;
        }
        if (genericSeen[index] != 0u) return;
        genericSeen[index] = 1u;
        const auto& node = graph.nodes[index];
        switch (node.op) {
            case NodeOp::Fail:
                if (!guardWalk) refuse("a failing tape node");
                return;
            case NodeOp::Const: return;
            case NodeOp::UserData: {
                const auto leaf = userLeaf(node.immediate);
                if (leaf != NoLeaf) uses[leaf].key = true;
                return;
            }
            case NodeOp::Read:
            case NodeOp::ReadConstBuffer: {
                read(index, depth + 1u);
                if (leafOfNode[index] != NoLeaf) {
                    uses[leafOfNode[index]].used = true;
                    uses[leafOfNode[index]].key = true;
                }
                return;
            }
            default:
                for (std::uint8_t argument = 0; argument < node.argumentCount && argument < node.arguments.size(); ++argument) generic(node.arguments[argument], depth + 1u);
                return;
        }
    }

    void addressArgument(std::uint32_t index, bool high, ShapeRead& shape, std::uint32_t depth) {
        if (index >= graph.nodes.size()) {
            refuse("argument outside the graph");
            return;
        }
        (high ? shape.hiNode : shape.loNode) = index;
        const auto& node = graph.nodes[index];
        auto source = index;
        std::uint32_t mask = ~std::uint32_t{0};
        if (node.op == NodeOp::And32 && node.argumentCount >= 2u && node.arguments[0] < graph.nodes.size() && node.arguments[1] < graph.nodes.size()) {
            const auto& left = graph.nodes[node.arguments[0]];
            const auto& right = graph.nodes[node.arguments[1]];
            if (right.op == NodeOp::Const && isLeaf(left.op)) {
                source = node.arguments[0];
                mask = static_cast<std::uint32_t>(right.immediate);
            } else if (left.op == NodeOp::Const && isLeaf(right.op)) {
                source = node.arguments[1];
                mask = static_cast<std::uint32_t>(left.immediate);
            }
        }
        if (!isLeaf(graph.nodes[source].op)) {
            generic(index, depth + 1u);
            return;
        }
        const auto leaf = leafFor(source, depth + 1u);
        if (leaf == NoLeaf) {
            refuse("unresolved address source");
            return;
        }
        addressUse(leaf, high ? HiKeyMask : LoKeyMask);
        (high ? shape.hi : shape.lo) = leaf;
        (high ? shape.hiMask : shape.loMask) = mask;
    }

    void read(std::uint32_t index, std::uint32_t depth) {
        if (refusal != nullptr || readSeen[index] != 0u) return;
        if (depth > MaxDepth) {
            refuse("graph too deep");
            return;
        }
        readSeen[index] = 1u;
        const auto& node = graph.nodes[index];
        const bool buffer = node.op == NodeOp::ReadConstBuffer;
        if (node.argumentCount < (buffer ? 5u : 3u)) {
            refuse("a read without its arguments");
            return;
        }
        ShapeRead shape;
        shape.node = index;
        shape.buffer = buffer;
        if (node.baseWord >= 0) {
            const auto leaf = userLeaf(static_cast<std::uint64_t>(node.baseWord));
            if (leaf == NoLeaf) return;
            addressUse(leaf, LoKeyMask);
            shape.lo = leaf;
            shape.loAdds = true;
            shape.loAdd = node.baseOffset;
            shape.loMask = node.baseMask;
        } else {
            addressArgument(node.arguments[0], false, shape, depth);
        }
        addressArgument(node.arguments[1], true, shape, depth);
        generic(node.arguments[2], depth + 1u);
        if (buffer) {
            generic(node.arguments[3], depth + 1u);
            generic(node.arguments[4], depth + 1u);
        }
        if (refusal != nullptr) return;
        if (reads.size() >= MaxReads) {
            refuse("more than 512 reads");
            return;
        }
        leafOfNode[index] = static_cast<std::uint16_t>(graph.userWords + reads.size());
        uses.emplace_back();
        reads.push_back(shape);
    }
};

std::uint64_t mixHash(std::uint64_t hash, std::uint64_t value) {
    hash ^= value;
    hash *= 0x100000001b3ull;
    return hash;
}

std::uint64_t computeSignature(const Shape& shape, const std::vector<std::uint32_t>& learned, bool includeImageAddresses, std::uint64_t tableHash = 0u) {
    std::uint64_t signature = mixHash(0xcbf29ce484222325ull, reinterpret_cast<std::uintptr_t>(&shape));
    for (std::size_t leaf = 0; leaf < learned.size(); ++leaf) {
        const auto kind = shape.kinds[leaf];
        if (kind == LeafKind::Pass) continue;
        const auto mask = shape.keyMasks[leaf];
        signature = mixHash(signature, (static_cast<std::uint64_t>(leaf) << 40u) | (static_cast<std::uint64_t>(kind) << 33u) | ((learned[leaf] & ~mask) == 0u ? (std::uint64_t{1} << 32u) : 0u) | (learned[leaf] & mask));
        if (includeImageAddresses && kind == LeafKind::Image) signature = mixHash(signature, learned[leaf]);
    }
    if (tableHash != 0u) signature = mixHash(signature, tableHash);
    return signature;
}

bool tableReadListsEnabled() {
    static const bool on = [] {
        if (std::getenv("APS5_RECODE_NO_TABLE_READ_LISTS") != nullptr) return false;
        const char* value = std::getenv("APS5_RECODE_TABLE_READ_LISTS");
        return value != nullptr && *value != '\0' && std::strcmp(value, "0") != 0;
    }();
    return on;
}

void coalesceRanges(std::vector<std::pair<std::uint64_t, std::uint64_t>>& ranges) {
    if (ranges.empty()) return;
    std::ranges::sort(ranges);
    std::size_t out = 0;
    for (const auto& [begin, bytes] : ranges) {
        if (bytes == 0u) continue;
        if (out != 0u && begin <= ranges[out - 1u].first + ranges[out - 1u].second) {
            const auto end = std::max(ranges[out - 1u].first + ranges[out - 1u].second, begin + bytes);
            ranges[out - 1u].second = end - ranges[out - 1u].first;
        } else {
            ranges[out++] = {begin, bytes};
        }
    }
    ranges.resize(out);
}

float float32(std::uint64_t bits) {
    return std::bit_cast<float>(static_cast<std::uint32_t>(bits));
}

std::uint64_t float32Bits(float value) {
    return std::bit_cast<std::uint32_t>(value);
}

class Evaluator {
public:
    using ReadHook = bool (*)(void* context, std::uint32_t node, std::uint64_t& value);

    Evaluator(const ReadGraph& graph, std::span<const std::uint32_t> userData, ReadHook hook = nullptr, void* context = nullptr) : graph(graph), userData(userData), hook(hook), context(context), values(graph.nodes.size(), 0u), states(graph.nodes.size(), 0u) {}

    void Set(std::uint32_t index, std::uint64_t value) {
        values[index] = value;
        states[index] = 1u;
    }

    bool Value(std::uint32_t index, std::uint64_t& result, std::uint32_t depth = 0) {
        if (index >= graph.nodes.size() || depth > MaxDepth) return false;
        if (states[index] == 1u) {
            result = values[index];
            return true;
        }
        if (states[index] == 2u) return false;
        std::uint64_t value = 0;
        if (!compute(index, graph.nodes[index], value, depth)) {
            states[index] = 2u;
            return false;
        }
        Set(index, value);
        result = value;
        return true;
    }

private:
    bool compute(std::uint32_t at, const GraphNode& node, std::uint64_t& result, std::uint32_t depth) {
        switch (node.op) {
            case NodeOp::Const: result = node.immediate; return true;
            case NodeOp::UserData:
                if (node.immediate >= userData.size()) return false;
                result = userData[static_cast<std::size_t>(node.immediate)];
                return true;
            case NodeOp::Read:
            case NodeOp::ReadConstBuffer: return hook != nullptr && hook(context, at, result);
            case NodeOp::Fail:
            case NodeOp::Opaque: return false;
            case NodeOp::LogicalAnd:
            case NodeOp::LogicalOr: {
                if (node.argumentCount < 2u) return false;
                const bool decisive = node.op == NodeOp::LogicalOr;
                std::uint64_t first = 0;
                std::uint64_t second = 0;
                const bool firstEvaluated = Value(node.arguments[0], first, depth + 1u);
                if (firstEvaluated && (first != 0u) == decisive) {
                    result = decisive ? 1u : 0u;
                    return true;
                }
                const bool secondEvaluated = Value(node.arguments[1], second, depth + 1u);
                if (secondEvaluated && (second != 0u) == decisive) {
                    result = decisive ? 1u : 0u;
                    return true;
                }
                if (!firstEvaluated || !secondEvaluated) return false;
                result = decisive ? 0u : 1u;
                return true;
            }
            case NodeOp::ULess32:
            case NodeOp::UGreater32: {
                if (node.argumentCount < 2u) return false;
                const bool greater = node.op == NodeOp::UGreater32;
                std::uint64_t first = 0;
                std::uint64_t second = 0;
                const bool firstEvaluated = Value(node.arguments[0], first, depth + 1u);
                if (firstEvaluated && static_cast<std::uint32_t>(first) == (greater ? 0u : 0xffffffffu)) {
                    result = 0u;
                    return true;
                }
                const bool secondEvaluated = Value(node.arguments[1], second, depth + 1u);
                if (secondEvaluated && static_cast<std::uint32_t>(second) == (greater ? 0xffffffffu : 0u)) {
                    result = 0u;
                    return true;
                }
                if (!firstEvaluated || !secondEvaluated) return false;
                const auto lhs = static_cast<std::uint32_t>(greater ? second : first);
                const auto rhs = static_cast<std::uint32_t>(greater ? first : second);
                result = lhs < rhs ? 1u : 0u;
                return true;
            }
            default: break;
        }
        std::array<std::uint64_t, 5> operand{};
        for (std::uint8_t index = 0; index < node.argumentCount && index < operand.size(); ++index) {
            if (!Value(node.arguments[index], operand[index], depth + 1u)) return false;
        }
        const auto a = operand[0];
        const auto b = operand[1];
        const auto c = operand[2];
        const auto d = operand[3];
        switch (node.op) {
            case NodeOp::ConvertF32U32: result = float32Bits(static_cast<float>(static_cast<std::uint32_t>(a))); return true;
            case NodeOp::ConvertU32F32: {
                const auto value = float32(a);
                if (!std::isfinite(value) || value < 0.0f || static_cast<double>(value) > 4294967295.0) return false;
                result = static_cast<std::uint32_t>(value);
                return true;
            }
            case NodeOp::FMul32: result = float32Bits(float32(a) * float32(b)); return true;
            case NodeOp::FTrunc32: result = float32Bits(std::trunc(float32(a))); return true;
            case NodeOp::FIsNan32: result = std::isnan(float32(a)) ? 1u : 0u; return true;
            case NodeOp::FOrdLessEqual32: result = float32(a) <= float32(b) ? 1u : 0u; return true;
            case NodeOp::FOrdGreaterEqual32: result = float32(a) >= float32(b) ? 1u : 0u; return true;
            case NodeOp::FUnordLessEqual32: result = !(float32(a) > float32(b)) ? 1u : 0u; return true;
            case NodeOp::FUnordGreaterEqual32: result = !(float32(a) < float32(b)) ? 1u : 0u; return true;
            case NodeOp::SMin32: result = static_cast<std::uint32_t>(std::min(std::bit_cast<std::int32_t>(static_cast<std::uint32_t>(a)), std::bit_cast<std::int32_t>(static_cast<std::uint32_t>(b)))); return true;
            case NodeOp::UMin32: result = std::min(static_cast<std::uint32_t>(a), static_cast<std::uint32_t>(b)); return true;
            case NodeOp::Sar32: result = static_cast<std::uint32_t>(std::bit_cast<std::int32_t>(static_cast<std::uint32_t>(a)) >> (b & 31u)); return true;
            case NodeOp::Sar64: result = static_cast<std::uint64_t>(std::bit_cast<std::int64_t>(a) >> (b & 63u)); return true;
            case NodeOp::SExtract: {
                const auto offset = static_cast<std::uint32_t>(b);
                const auto width = static_cast<std::uint32_t>(c);
                if (offset > 32u || width > 32u - offset) return false;
                if (width == 0u) {
                    result = 0;
                    return true;
                }
                const auto mask = width == 32u ? 0xffffffffu : (std::uint32_t{1} << width) - 1u;
                auto bits = (static_cast<std::uint32_t>(a) >> offset) & mask;
                if (width < 32u && (bits & (std::uint32_t{1} << (width - 1u))) != 0u) bits |= ~mask;
                result = bits;
                return true;
            }
            case NodeOp::Insert: {
                const auto offset = static_cast<std::uint32_t>(c);
                const auto width = static_cast<std::uint32_t>(d);
                if (offset > 32u || width > 32u - offset) return false;
                if (width == 0u) {
                    result = static_cast<std::uint32_t>(a);
                    return true;
                }
                const auto mask = width == 32u ? 0xffffffffu : ((std::uint32_t{1} << width) - 1u) << offset;
                result = (static_cast<std::uint32_t>(a) & ~mask) | ((static_cast<std::uint32_t>(b) << offset) & mask);
                return true;
            }
            case NodeOp::IEqual32: result = static_cast<std::uint32_t>(a) == static_cast<std::uint32_t>(b) ? 1u : 0u; return true;
            case NodeOp::INotEqual32: result = static_cast<std::uint32_t>(a) != static_cast<std::uint32_t>(b) ? 1u : 0u; return true;
            case NodeOp::SLess32: result = std::bit_cast<std::int32_t>(static_cast<std::uint32_t>(a)) < std::bit_cast<std::int32_t>(static_cast<std::uint32_t>(b)) ? 1u : 0u; return true;
            case NodeOp::LogicalXor: result = (a != 0u) != (b != 0u) ? 1u : 0u; return true;
            case NodeOp::LogicalNot: result = a == 0u ? 1u : 0u; return true;
            default: break;
        }
        switch (node.op) {
            case NodeOp::And32: result = static_cast<std::uint32_t>(a & b); return true;
            case NodeOp::And64: result = a & b; return true;
            case NodeOp::Or32: result = static_cast<std::uint32_t>(a | b); return true;
            case NodeOp::Xor32: result = static_cast<std::uint32_t>(a ^ b); return true;
            case NodeOp::Not32: result = ~static_cast<std::uint32_t>(a); return true;
            case NodeOp::IAdd32: result = static_cast<std::uint32_t>(a + b); return true;
            case NodeOp::IAdd64: result = a + b; return true;
            case NodeOp::ISub32: result = static_cast<std::uint32_t>(a - b); return true;
            case NodeOp::ISub64: result = a - b; return true;
            case NodeOp::IMul32: result = static_cast<std::uint32_t>(a * b); return true;
            case NodeOp::IMul64: result = a * b; return true;
            case NodeOp::Shl32: result = static_cast<std::uint32_t>(a) << (b & 31u); return true;
            case NodeOp::Shl64: result = a << (b & 63u); return true;
            case NodeOp::Shr32: result = static_cast<std::uint32_t>(a) >> (b & 31u); return true;
            case NodeOp::Shr64: result = a >> (b & 63u); return true;
            case NodeOp::ExtractHalf: result = static_cast<std::uint32_t>(a >> (node.component * 32u)); return true;
            case NodeOp::AddCarry: {
                const auto sum = static_cast<std::uint64_t>(static_cast<std::uint32_t>(a)) + static_cast<std::uint32_t>(b);
                result = node.component == 0u ? static_cast<std::uint32_t>(sum) : static_cast<std::uint32_t>(sum >> 32u);
                return true;
            }
            case NodeOp::ConstructU64: result = static_cast<std::uint32_t>(a) | (static_cast<std::uint64_t>(static_cast<std::uint32_t>(b)) << 32u); return true;
            case NodeOp::UExtract: {
                const auto offset = static_cast<std::uint32_t>(b);
                const auto width = static_cast<std::uint32_t>(c);
                if (offset > 32u || width > 32u - offset) return false;
                const auto mask = width == 32u ? 0xffffffffu : width == 0u ? 0u : (std::uint32_t{1} << width) - 1u;
                result = width == 0u ? 0u : (static_cast<std::uint32_t>(a) >> offset) & mask;
                return true;
            }
            case NodeOp::Select: result = a != 0u ? b : c; return true;
            default: return false;
        }
    }

    const ReadGraph& graph;
    std::span<const std::uint32_t> userData;
    ReadHook hook = nullptr;
    void* context = nullptr;
    std::vector<std::uint64_t> values;
    std::vector<std::uint8_t> states;
};

bool learnedWord(std::span<const ShaderRecompiler::MemoryRegion> memory, std::uint64_t address, std::uint32_t& value) {
    for (const auto& region : memory) {
        if (address < region.guestAddress || address - region.guestAddress > region.bytes.size() || region.bytes.size() - (address - region.guestAddress) < sizeof(std::uint32_t)) continue;
        std::memcpy(&value, region.bytes.data() + (address - region.guestAddress), sizeof(value));
        return true;
    }
    return false;
}

bool signedAddress(std::uint64_t base, std::int64_t offset, std::uint64_t& result) {
    if (base > AddressMask) return false;
    if (offset < 0) {
        const auto magnitude = std::uint64_t{0} - static_cast<std::uint64_t>(offset);
        if (magnitude > base) return false;
        result = base - magnitude;
        return true;
    }
    const auto magnitude = static_cast<std::uint64_t>(offset);
    if (magnitude > AddressMask - base) return false;
    result = base + magnitude;
    return true;
}

template <typename Snapshot>
auto* outputValue(Snapshot& snapshot, const Patch& patch) {
    auto* values = patch.role == Role::Buffer ? &snapshot.buffers : (patch.role == Role::KnownBuffer || patch.role == Role::KnownPointer) ? &snapshot.knownBuffers : patch.role == Role::Image ? &snapshot.images : nullptr;
    using Value = std::remove_reference_t<decltype((*values)[0])>;
    if (values == nullptr || patch.index >= values->size() || patch.dword >= (*values)[patch.index].dwords.size()) return static_cast<Value*>(nullptr);
    return &(*values)[patch.index];
}

bool outputMatches(const ShaderRecompiler::ResourceSnapshot& snapshot, const Patch& patch, std::uint32_t value) {
    if (patch.role == Role::Flat) return patch.index < snapshot.flattenedSrt.size() && snapshot.flattenedSrt[patch.index] == value;
    const auto* descriptor = outputValue(snapshot, patch);
    return descriptor != nullptr && patch.dword < descriptor->dwordCount && descriptor->dwords[patch.dword] == value;
}

NodeOp opOf(ShaderRecompiler::Detail::SrtTape::Op op) {
    using Op = ShaderRecompiler::Detail::SrtTape::Op;
    switch (op) {
        case Op::Fail: return NodeOp::Fail;
        case Op::Const: return NodeOp::Const;
        case Op::UserData: return NodeOp::UserData;
        case Op::Read: return NodeOp::Read;
        case Op::ReadConstBuffer: return NodeOp::ReadConstBuffer;
        case Op::BitwiseAnd32: return NodeOp::And32;
        case Op::BitwiseAnd64: return NodeOp::And64;
        case Op::BitwiseOr32: return NodeOp::Or32;
        case Op::BitwiseXor32: return NodeOp::Xor32;
        case Op::BitwiseNot32: return NodeOp::Not32;
        case Op::IAdd32: return NodeOp::IAdd32;
        case Op::IAdd64: return NodeOp::IAdd64;
        case Op::ISub32: return NodeOp::ISub32;
        case Op::ISub64: return NodeOp::ISub64;
        case Op::IMul32: return NodeOp::IMul32;
        case Op::IMul64: return NodeOp::IMul64;
        case Op::ShiftLeftLogical32: return NodeOp::Shl32;
        case Op::ShiftLeftLogical64: return NodeOp::Shl64;
        case Op::ShiftRightLogical32: return NodeOp::Shr32;
        case Op::ShiftRightLogical64: return NodeOp::Shr64;
        case Op::ExtractHalf: return NodeOp::ExtractHalf;
        case Op::AddCarry: return NodeOp::AddCarry;
        case Op::ConstructU64: return NodeOp::ConstructU64;
        case Op::BitFieldUExtract: return NodeOp::UExtract;
        case Op::Select: return NodeOp::Select;
        case Op::ConvertF32U32: return NodeOp::ConvertF32U32;
        case Op::ConvertU32F32: return NodeOp::ConvertU32F32;
        case Op::FPMul32: return NodeOp::FMul32;
        case Op::FPTrunc32: return NodeOp::FTrunc32;
        case Op::FPIsNan32: return NodeOp::FIsNan32;
        case Op::FPOrdLessThanEqual32: return NodeOp::FOrdLessEqual32;
        case Op::FPOrdGreaterThanEqual32: return NodeOp::FOrdGreaterEqual32;
        case Op::FPUnordLessThanEqual32: return NodeOp::FUnordLessEqual32;
        case Op::FPUnordGreaterThanEqual32: return NodeOp::FUnordGreaterEqual32;
        case Op::SMin32: return NodeOp::SMin32;
        case Op::UMin32: return NodeOp::UMin32;
        case Op::ShiftRightArithmetic32: return NodeOp::Sar32;
        case Op::ShiftRightArithmetic64: return NodeOp::Sar64;
        case Op::BitFieldSExtract: return NodeOp::SExtract;
        case Op::BitFieldInsert: return NodeOp::Insert;
        case Op::IEqual32: return NodeOp::IEqual32;
        case Op::INotEqual32: return NodeOp::INotEqual32;
        case Op::SLessThan32: return NodeOp::SLess32;
        case Op::ULessThan32: return NodeOp::ULess32;
        case Op::UGreaterThan32: return NodeOp::UGreater32;
        case Op::LogicalAnd: return NodeOp::LogicalAnd;
        case Op::LogicalOr: return NodeOp::LogicalOr;
        case Op::LogicalXor: return NodeOp::LogicalXor;
        case Op::LogicalNot: return NodeOp::LogicalNot;
        default: return NodeOp::Opaque;
    }
}

struct Census {
    std::array<std::atomic<std::uint64_t>, static_cast<std::size_t>(Count::Total)> counts{};
    std::atomic<std::uint64_t> runNanoseconds{0};
    std::mutex mutex;
    std::map<std::string, std::uint64_t, std::less<>> ineligible;
    std::map<std::string, std::uint64_t, std::less<>> refused;
    std::array<std::uint64_t, static_cast<std::size_t>(Count::Total)> reported{};
    std::uint64_t reportedNanoseconds = 0;
    std::uint64_t reportedFrame = 0;
};

Census& census() {
    static auto* held = new Census();
    return *held;
}

void noteReason(std::map<std::string, std::uint64_t, std::less<>>& reasons, const char* reason) {
    const std::string_view text = reason != nullptr ? reason : "unknown";
    auto& held = census();
    std::lock_guard lock(held.mutex);
    if (const auto found = reasons.find(text); found != reasons.end()) {
        ++found->second;
        return;
    }
    if (reasons.size() < 64u) reasons.emplace(std::string(text), 1u);
}

std::string topReasons(std::map<std::string, std::uint64_t, std::less<>>& reasons) {
    std::vector<std::pair<std::uint64_t, std::string>> sorted;
    for (const auto& [reason, count] : reasons) sorted.emplace_back(count, reason);
    reasons.clear();
    std::sort(sorted.begin(), sorted.end(), [](const auto& left, const auto& right) { return left.first > right.first; });
    std::string text;
    for (std::size_t index = 0; index < sorted.size() && index < 5u; ++index) {
        text += index == 0u ? " " : ", ";
        text += sorted[index].second + " " + std::to_string(sorted[index].first);
    }
    return text.empty() ? " none" : text;
}

struct Entry {
    StageKey key;
    std::shared_ptr<const ReadList> list;
    std::uint64_t used = 0;
};

struct Table {
    static constexpr std::size_t Sets = 4096;
    static constexpr std::size_t Stripes = 64;
    std::array<std::mutex, Stripes> stripes;
    std::array<std::vector<Entry>, Sets> sets{};
    std::atomic<std::uint64_t> clock{0};
};

Table& table() {
    static auto* held = new Table();
    return *held;
}

ReadStatus readGuestWord(void* context, std::uint64_t address, std::uint64_t learnedAddress, std::uint32_t& value) {
    auto& cache = *static_cast<GuestPageCache*>(context);
    if (TableUpdates::Read(address, sizeof(value), std::as_writable_bytes(std::span(&value, 1))) == TableUpdates::Cover::All) return ReadStatus::Ok;
    auto& core = MemoryCore::Get();
    const auto page = address & ~(PageBytes - 1u);
    if (page != cache.page) {
        const auto state = core.Pages().StateOf(address);
        if (state == PageState::GpuOwned) {
            if (core.TryReadUnwrittenOwned(address, &value, sizeof(value))) return ReadStatus::Ok;
            return ReadStatus::GpuOwned;
        }
        if (state == PageState::Reserved) return ReadStatus::Unreadable;
        if (state == PageState::Untracked && page != (learnedAddress & ~(PageBytes - 1u)) && !GuestMemory::Accessible(reinterpret_cast<const void*>(page), PageBytes)) return ReadStatus::Unreadable;
        cache.page = page;
    }
    if (auto& written = core.Written(); !written.Empty() && written.Any(address, sizeof(value))) return ReadStatus::GpuOwned;
    GuestMemory::CopyGuestBytes(&value, reinterpret_cast<const void*>(address), sizeof(value));
    return ReadStatus::Ok;
}

bool guardedReadLists() {
    static const bool enabled = [] {
        const char* value = std::getenv("APS5_RECODE_GUARDED_READ_LISTS");
        return value == nullptr || std::strcmp(value, "0") != 0;
    }();
    return enabled;
}

bool outputZero(const ShaderRecompiler::ResourceSnapshot& snapshot, const GraphOutput& output) {
    const auto zero = [&](const std::vector<ShaderRecompiler::DescriptorValue>& values) { return output.index < values.size() && output.dword < values[output.index].dwords.size() && values[output.index].dwords[output.dword] == 0u; };
    switch (output.role) {
        case Role::Buffer: return zero(snapshot.buffers);
        case Role::KnownBuffer:
        case Role::KnownPointer: return zero(snapshot.knownBuffers);
        case Role::Image: return zero(snapshot.images);
        case Role::Sampler: return zero(snapshot.samplers);
        case Role::Flat: return output.index < snapshot.flattenedSrt.size() && snapshot.flattenedSrt[output.index] == 0u;
        case Role::Guard:
        case Role::TableSource: return true;
    }
    return true;
}

enum class Learned : std::uint8_t { Unknown, Busy, Done, Null, Failed };

class Learner {
public:
    Learner(const Shape& shape, std::span<const std::uint32_t> userData, std::span<const ShaderRecompiler::MemoryRegion> memory, ReadList& list)
        : evaluator(shape.graph, userData, &Learner::hook, this), states(shape.reads.size(), Learned::Unknown), reasons(shape.reads.size(), nullptr), entries(shape.reads.size()), shape(shape), graph(shape.graph), memory(memory), list(list) {}

    Learned Learn(std::size_t index) {
        if (states[index] == Learned::Busy) {
            reasons[index] = "a read that depends on itself";
            return Learned::Failed;
        }
        if (states[index] != Learned::Unknown) return states[index];
        states[index] = Learned::Busy;
        const char* reason = nullptr;
        const auto state = learn(index, reason);
        states[index] = state;
        reasons[index] = reason;
        return state;
    }

    Evaluator evaluator;
    std::vector<Learned> states;
    std::vector<const char*> reasons;
    std::vector<ListRead> entries;
    std::uint32_t nullRoots = 0;

private:
    static bool hook(void* context, std::uint32_t node, std::uint64_t& value) {
        auto& self = *static_cast<Learner*>(context);
        if (node >= self.shape.leafOfNode.size()) return false;
        const auto leaf = self.shape.leafOfNode[node];
        if (leaf == NoLeaf || leaf < self.graph.userWords) return false;
        return self.leafValue(leaf, node, value);
    }

    bool leafValue(std::uint16_t leaf, std::uint32_t node, std::uint64_t& value) {
        if (leaf == NoLeaf) return evaluator.Value(node, value);
        if (leaf >= graph.userWords) {
            const auto state = Learn(leaf - graph.userWords);
            if (state != Learned::Done && state != Learned::Null) return false;
        }
        value = list.learned[leaf];
        return true;
    }

    Learned learn(std::size_t index, const char*& reason) {
        const auto& read = shape.reads[index];
        const auto& node = graph.nodes[read.node];
        auto& entry = entries[index];
        entry.lo = read.lo;
        entry.hi = read.hi;
        entry.loAdds = read.loAdds;
        entry.loAdd = read.loAdd;
        entry.loMask = read.loMask;
        entry.hiMask = read.hiMask;
        std::uint64_t lo = 0;
        std::uint64_t hi = 0;
        if (!leafValue(read.lo, read.loNode, lo) || !leafValue(read.hi, read.hiNode, hi)) {
            reason = "an address part the list cannot evaluate";
            return Learned::Failed;
        }
        if (read.lo == NoLeaf) entry.loConst = lo;
        if (read.hi == NoLeaf) entry.hiConst = hi;
        if (read.loAdds) {
            const auto sum = static_cast<std::uint64_t>(static_cast<std::uint32_t>(lo)) + read.loAdd;
            if (sum > 0xffffffffull) {
                reason = "a based read past 4 GiB";
                return Learned::Failed;
            }
            lo = sum;
        }
        lo = static_cast<std::uint32_t>(lo) & read.loMask;
        if (read.hi != NoLeaf) hi &= read.hiMask;
        const auto base = ((hi << 32u) | static_cast<std::uint32_t>(lo)) & AddressMask;
        std::uint64_t offsetValue = 0;
        if (!evaluator.Value(node.arguments[2], offsetValue)) {
            reason = "a read offset the list cannot evaluate";
            return Learned::Failed;
        }
        std::uint64_t address = 0;
        std::uint32_t value = 0;
        bool performs = true;
        if (read.buffer) {
            std::uint64_t records = 0;
            if (!evaluator.Value(node.arguments[3], records)) {
                reason = "a buffer size the list cannot evaluate";
                return Learned::Failed;
            }
            const auto byteOffset = node.immediate + static_cast<std::uint32_t>(offsetValue);
            const auto aligned = byteOffset & ~std::uint64_t{3};
            const auto stride = (static_cast<std::uint32_t>(hi) >> 16u) & 0x3fffu;
            const auto size = stride == 0u ? static_cast<std::uint64_t>(static_cast<std::uint32_t>(records)) : static_cast<std::uint64_t>(stride) * static_cast<std::uint32_t>(records);
            entry.offset = static_cast<std::int64_t>(byteOffset);
            if (aligned > size || size - aligned < sizeof(std::uint32_t)) {
                entry.mode = ReadMode::BufferOutside;
                performs = false;
            } else {
                entry.mode = ReadMode::BufferWord;
                address = ((base & ~std::uint64_t{3}) + byteOffset) & ~std::uint64_t{3};
            }
        } else {
            entry.mode = ReadMode::Word;
            const auto immediate = static_cast<std::int64_t>(node.immediate);
            entry.offset = (immediate & ~std::int64_t{3}) + static_cast<std::int64_t>(static_cast<std::uint32_t>(offsetValue) & ~3u);
            if (!signedAddress(base & ~std::uint64_t{3}, entry.offset, address)) {
                reason = "a read address out of range";
                return Learned::Failed;
            }
        }
        entry.learnedAddress = address;
        if (performs) {
            if (base == 0u) {
                reason = "a read from a null root";
                if (node.loaded) return Learned::Failed;
                ++nullRoots;
                list.learned[graph.userWords + index] = 0u;
                return Learned::Null;
            }
            if (!learnedWord(memory, address, value)) {
                reason = "a read the capture did not make";
                return Learned::Failed;
            }
        }
        list.learned[graph.userWords + index] = value;
        return Learned::Done;
    }

    const Shape& shape;
    const ReadGraph& graph;
    std::span<const ShaderRecompiler::MemoryRegion> memory;
    ReadList& list;
};

const char* walkBlocks(const ReadGraph& graph, Learner& learner, std::vector<std::uint8_t>& active, std::vector<std::uint8_t>& visited) {
    if (graph.flatGates > active.size() || graph.imageGates > graph.flatGates || graph.imageGates + graph.imageSources.size() > graph.flatGates || graph.requiredBlocks.size() > graph.imageGates) return "control flow out of step";
    for (const auto& block : graph.blocks) {
        for (const auto gate : block.gates) {
            if (gate >= active.size()) return "control flow out of step";
            active[gate] = 0u;
        }
    }
    std::vector<std::uint32_t> pending{0u};
    while (!pending.empty()) {
        const auto index = pending.back();
        pending.pop_back();
        if (index >= visited.size()) return "a successor outside the blocks";
        if (visited[index] != 0u) continue;
        visited[index] = 1u;
        const auto& block = graph.blocks[index];
        for (const auto gate : block.gates) active[gate] = 1u;
        std::uint64_t condition = 0;
        const auto nullRootsBefore = learner.nullRoots;
        bool clean = block.condition != NoNode && learner.evaluator.Value(block.condition, condition);
        if (learner.nullRoots != nullRootsBefore) clean = false;
        if (clean) {
            if (block.successors.size() < 2u) return "a guard without two successors";
            pending.push_back(block.successors[static_cast<std::uint32_t>(condition) != 0u ? 0u : 1u]);
        } else {
            pending.insert(pending.end(), block.successors.begin(), block.successors.end());
        }
    }
    bool guarded = false;
    for (std::size_t source = 0; source < graph.requiredBlocks.size(); ++source) {
        const auto& blocks = graph.requiredBlocks[source];
        if (blocks.empty()) continue;
        guarded = true;
        for (const auto block : blocks) {
            if (block >= visited.size()) return "a source guard outside the blocks";
            if (visited[block] == 0u) active[source] = 0u;
        }
    }
    if (guarded) {
        for (std::size_t image = 0; image < graph.imageSources.size(); ++image) {
            const auto source = graph.imageSources[image];
            if (source >= graph.imageGates) return "an image source outside the sources";
            if (source < graph.requiredBlocks.size() && !graph.requiredBlocks[source].empty() && active[source] == 0u) active[graph.imageGates + image] = 0u;
        }
    }
    if (graph.allBranches) {
        for (const auto& block : graph.blocks) {
            for (const auto gate : block.gates) {
                if (gate < graph.flatGates) active[gate] = 1u;
            }
        }
    }
    return nullptr;
}

}

Mode CurrentMode() {
    static const Mode mode = [] {
        const char* value = std::getenv("APS5_RECODE_READ_LISTS");
        const char* replay = std::getenv("APS5_RECODE_REPLAY");
        const char* recordReplay = std::getenv("APS5_RECODE_RECORD_REPLAY");
        const bool replays = (replay != nullptr && *replay != '\0' && std::strcmp(replay, "0") != 0) || recordReplay == nullptr || *recordReplay == '\0' || std::strcmp(recordReplay, "0") != 0;
        if (value == nullptr || *value == '\0' || std::strcmp(value, "0") == 0) return replays ? Mode::On : Mode::Off;
        if (std::strcmp(value, "verify") == 0) return Mode::Verify;
        return Mode::On;
    }();
    return mode;
}

namespace {

std::atomic<bool> allBranches{false};

}

void SetAllBranches(bool enabled) {
    allBranches.store(enabled, std::memory_order_relaxed);
}

bool AllBranches() {
    static const bool forced = std::getenv("APS5_RECODE_SRT_ALL_BRANCHES") != nullptr;
    return forced || allBranches.load(std::memory_order_relaxed);
}

std::shared_ptr<const Shape> Classify(ReadGraph graph, const char*& refusal) {
    refusal = nullptr;
    auto shape = std::make_shared<Shape>();
    shape->graph = std::move(graph);
    Classifier classifier(shape->graph);
    if (!classifier.Run()) {
        refusal = classifier.refusal != nullptr ? classifier.refusal : "unclassified";
        return nullptr;
    }
    shape->reads = std::move(classifier.reads);
    shape->leafOfNode = std::move(classifier.leafOfNode);
    shape->patches = std::move(classifier.patches);
    const auto leaves = classifier.uses.size();
    shape->kinds.assign(leaves, LeafKind::Pass);
    shape->keyMasks.assign(leaves, 0u);
    for (std::size_t leaf = 0; leaf < leaves; ++leaf) {
        const auto& use = classifier.uses[leaf];
        if (!use.used) continue;
        if (use.key) {
            shape->kinds[leaf] = LeafKind::Key;
            shape->keyMasks[leaf] = ~std::uint32_t{0};
        } else if (use.image) {
            shape->kinds[leaf] = LeafKind::Image;
            shape->keyMasks[leaf] = use.mask;
        } else if (use.address) {
            shape->kinds[leaf] = LeafKind::Address;
            shape->keyMasks[leaf] = use.mask;
        }
        if (leaf < shape->graph.userWords && shape->kinds[leaf] != LeafKind::Pass) shape->userChecks.push_back(static_cast<std::uint16_t>(leaf));
    }
    const auto& nodes = shape->graph.nodes;
    std::vector<std::uint32_t> pending;
    for (const auto& output : shape->graph.outputs) {
        if (output.role == Role::Guard && guardsDecide(shape->graph)) pending.push_back(output.node);
    }
    if (!pending.empty()) {
        shape->guardLeaves.assign(leaves, 0u);
        std::vector<std::uint8_t> seen(nodes.size(), 0u);
        while (!pending.empty()) {
            const auto index = pending.back();
            pending.pop_back();
            if (index >= nodes.size() || seen[index] != 0u) continue;
            seen[index] = 1u;
            const auto& node = nodes[index];
            if (node.op == NodeOp::UserData) {
                if (node.immediate < shape->graph.userWords) shape->guardLeaves[static_cast<std::size_t>(node.immediate)] = 1u;
                continue;
            }
            if (isRead(node.op) && shape->leafOfNode[index] != NoLeaf) shape->guardLeaves[shape->leafOfNode[index]] = 1u;
            for (std::uint8_t argument = 0; argument < node.argumentCount && argument < node.arguments.size(); ++argument) pending.push_back(node.arguments[argument]);
        }
    }
    return shape;
}

std::shared_ptr<ReadList> Compile(const std::shared_ptr<const Shape>& shape, std::span<const std::uint32_t> userData, std::span<const ShaderRecompiler::MemoryRegion> memory, const ShaderRecompiler::ResourceSnapshot* snapshot, const char*& refusal, std::uint64_t capturedSerial) {
    refusal = nullptr;
    if (shape == nullptr) {
        refusal = "no shape";
        return nullptr;
    }
    const auto& graph = shape->graph;
    if (userData.size() < graph.userWords) {
        refusal = "user data shorter than the stage's count";
        return nullptr;
    }
    auto list = std::make_shared<ReadList>();
    list->shape = shape;
    list->userWords = graph.userWords;
    list->learned.assign(graph.userWords + shape->reads.size(), 0u);
    std::copy_n(userData.begin(), graph.userWords, list->learned.begin());
    list->reads.reserve(shape->reads.size());
    Learner learner(*shape, userData, memory, *list);
    const bool guarded = !graph.blocks.empty();
    std::vector<std::uint8_t> active(graph.gates, 1u);
    std::vector<std::uint8_t> visited(graph.blocks.size(), 0u);
    if (guarded) {
        if (const auto* why = walkBlocks(graph, learner, active, visited); why != nullptr) {
            refusal = why;
            return nullptr;
        }
    }
    const auto open = [&](std::uint32_t gate) { return gate >= active.size() || active[gate] != 0u; };
    const auto outputActive = [&](const GraphOutput& output) { return output.role != Role::Guard && open(output.gate) && open(output.alsoGate); };
    std::vector<std::uint8_t> needed(shape->reads.size(), guarded ? 0u : 1u);
    if (guarded) {
        std::vector<std::uint8_t> seen(graph.nodes.size(), 0u);
        std::vector<std::uint32_t> pending;
        for (const auto& output : graph.outputs) {
            if (outputActive(output)) pending.push_back(output.node);
        }
        while (!pending.empty()) {
            const auto index = pending.back();
            pending.pop_back();
            if (index >= graph.nodes.size() || seen[index] != 0u) continue;
            seen[index] = 1u;
            const auto& node = graph.nodes[index];
            if (isRead(node.op) && shape->leafOfNode[index] != NoLeaf && shape->leafOfNode[index] >= graph.userWords) needed[shape->leafOfNode[index] - graph.userWords] = 1u;
            for (std::uint8_t argument = 0; argument < node.argumentCount && argument < node.arguments.size(); ++argument) pending.push_back(node.arguments[argument]);
        }
    }
    for (std::size_t index = 0; index < shape->reads.size(); ++index) {
        if (needed[index] != 0u) {
            if (learner.Learn(index) != Learned::Done) {
                refusal = learner.reasons[index] != nullptr ? learner.reasons[index] : "a read the list cannot learn";
                return nullptr;
            }
            list->reads.push_back(learner.entries[index]);
        } else if (learner.states[index] == Learned::Done) {
            list->reads.push_back(learner.entries[index]);
        } else {
            ListRead skipped;
            skipped.mode = ReadMode::Skipped;
            list->learned[graph.userWords + index] = 0u;
            list->reads.push_back(skipped);
        }
    }
    list->patches.reserve(shape->patches.size());
    for (const auto& patch : shape->patches) {
        if (patch.output < graph.outputs.size() && outputActive(graph.outputs[patch.output])) list->patches.push_back(patch);
    }
    if (snapshot != nullptr) {
        if (snapshot->userData.size() < graph.userWords) {
            refusal = "captured user data shorter than the stage's count";
            return nullptr;
        }
        for (std::uint32_t word = 0; word < graph.userWords; ++word) {
            if (snapshot->userData[word] != userData[word]) {
                refusal = "captured user data differs";
                return nullptr;
            }
        }
        for (const auto& patch : list->patches) {
            if (!outputMatches(*snapshot, patch, list->learned[patch.leaf])) {
                refusal = "an output the list does not reproduce";
                return nullptr;
            }
        }
        for (const auto& output : graph.outputs) {
            if (guarded && output.role != Role::Guard && output.role != Role::TableSource && !outputActive(output) && !outputZero(*snapshot, output)) {
                refusal = "a guarded output the capture evaluated";
                return nullptr;
            }
        }
        if (!snapshot->tables.tables.empty()) {
            auto tv = std::make_shared<TableValidation>();
            tv->shaderBase = snapshot->tables.shader;
            tv->validSerial.store(capturedSerial != 0u ? capturedSerial : Events::Shared().Serial(), std::memory_order_release);
            std::vector<std::pair<std::uint64_t, std::uint64_t>> ranges(snapshot->tables.ranges.begin(), snapshot->tables.ranges.end());
            std::uint64_t tableHash = 0xcbf29ce484222325ull;
            for (const auto& col : snapshot->tables.tables) {
                tableHash = mixHash(tableHash, col.base);
                tableHash = mixHash(tableHash, col.size);
                tableHash = mixHash(tableHash, (static_cast<std::uint64_t>(col.records) << 32u) | col.keys);
                tableHash = mixHash(tableHash, col.codes.Hash());
                tableHash = mixHash(tableHash, col.words.Hash());
                const auto colRanges = col.readRanges.Span();
                ranges.insert(ranges.end(), colRanges.begin(), colRanges.end());
                for (const auto& rv : col.resourceViews) {
                    if (!rv.identities.empty()) list->registeredImages = true;
                }
            }
            if (!graph.tableEvalSources.empty()) {
                if (shape->plan == nullptr) {
                    refusal = "table sources without a plan";
                    return nullptr;
                }
                struct CompileReadContext {
                    std::span<const ShaderRecompiler::MemoryRegion> memory;
                    std::vector<std::pair<std::uint64_t, std::uint64_t>>* ranges = nullptr;
                    bool failed = false;
                } readCtx{memory, &ranges, false};
                const auto readFn = [](void* raw, std::uint64_t address, std::uint32_t* outWord) -> bool {
                    auto& ctx = *static_cast<CompileReadContext*>(raw);
                    if (!learnedWord(ctx.memory, address, *outWord)) {
                        ctx.failed = true;
                        return false;
                    }
                    ctx.ranges->emplace_back(address, sizeof(std::uint32_t));
                    return true;
                };
                ShaderRecompiler::SrtRuntime runtime;
                runtime.userData = userData;
                runtime.shaderBase = tv->shaderBase;
                runtime.readMemory = readFn;
                runtime.readSpecializationMemory = readFn;
                runtime.userContext = &readCtx;
                tv->learnedSources.reserve(graph.tableEvalSources.size());
                for (const auto src : graph.tableEvalSources) {
                    ShaderRecompiler::DescriptorValue val;
                    try {
                        ShaderRecompiler::SrtWalker{}.EvaluateDescriptorSource(*shape->plan, src, runtime, val);
                    } catch (const std::exception&) {
                        refusal = "table source evaluation failed";
                        return nullptr;
                    }
                    if (readCtx.failed) {
                        refusal = "table source read missed capture";
                        return nullptr;
                    }
                    LearnedTableSource learnedSrc{src, val.dwordCount, val.dwords};
                    tableHash = mixHash(tableHash, (static_cast<std::uint64_t>(src) << 32u) | val.dwordCount);
                    for (std::uint32_t d = 0; d < val.dwordCount && d < 8u; ++d) tableHash = mixHash(tableHash, val.dwords[d]);
                    tv->learnedSources.push_back(learnedSrc);
                }
            }
            coalesceRanges(ranges);
            auto& core = MemoryCore::Get();
            const auto& written = core.Written();
            const auto& pages = core.Pages();
            const bool anyWritten = !written.Empty();
            for (const auto& [addr, bytes] : ranges) {
                if (bytes == 0u) continue;
                if (anyWritten && written.Any(addr, bytes)) {
                    refusal = "table memory has pending GPU writes";
                    return nullptr;
                }
                if (!pages.QuietIn(addr, bytes)) {
                    refusal = "table memory is not quiet";
                    return nullptr;
                }
            }
            std::uint64_t uHash = 0xcbf29ce484222325ull;
            uHash = mixHash(uHash, userData.size());
            for (const auto w : userData) uHash = mixHash(uHash, w);
            tv->userDataHash = uHash;
            tv->ranges = std::move(ranges);
            tv->tableHash = tableHash;
            list->tableValidation = std::move(tv);
        }
    }
    const auto tableHash = list->tableValidation != nullptr ? list->tableValidation->tableHash : 0u;
    list->signature = computeSignature(*shape, list->learned, true, tableHash);
    list->shapeSignature = computeSignature(*shape, list->learned, false, tableHash);
    return list;
}

Outcome Run(const ReadList& list, std::span<const std::uint32_t> userData, const Reader& reader, RunState& state, bool allowImageMove) {
    const auto& shape = *list.shape;
    const auto users = list.userWords;
    if (userData.size() < users) return Outcome::ShortUserData;
    auto& values = state.values;
    const auto* learned = list.learned.data();
    const auto* kinds = shape.kinds.data();
    const auto* masks = shape.keyMasks.data();
    bool changed = false;
    state.extraReads.clear();
    state.guardChanged = false;
    state.imageMoved = false;
    const auto miss = [&](std::uint16_t leaf, Outcome outcome) {
        if (outcome == Outcome::KeyChanged && leaf < shape.guardLeaves.size()) state.guardChanged = shape.guardLeaves[leaf] != 0u;
        return outcome;
    };
    for (std::uint32_t word = 0; word < users; ++word) {
        values[word] = userData[word];
        changed = changed || userData[word] != learned[word];
    }
    const auto check = [&](std::uint16_t leaf, std::uint32_t value) {
        const auto before = learned[leaf];
        if (value == before) return Outcome::Hit;
        const auto kind = kinds[leaf];
        if (kind == LeafKind::Pass) return Outcome::Hit;
        const auto mask = masks[leaf];
        if (((value ^ before) & mask) != 0u) return Outcome::KeyChanged;
        if (kind == LeafKind::Image) {
            if (!allowImageMove || list.registeredImages) return Outcome::ImageMoved;
            state.imageMoved = true;
            return Outcome::Hit;
        }
        if (((value & ~mask) == 0u) != ((before & ~mask) == 0u)) return Outcome::KeyChanged;
        return Outcome::Hit;
    };
    for (const auto leaf : shape.userChecks) {
        if (const auto outcome = check(leaf, values[leaf]); outcome != Outcome::Hit) return miss(leaf, outcome);
    }
    const auto count = list.reads.size();
    const auto* reads = list.reads.data();
    for (std::size_t index = 0; index < count; ++index) {
        const auto& read = reads[index];
        std::uint64_t lo = read.lo != NoLeaf ? values[read.lo] : read.loConst;
        if (read.loAdds) {
            lo = static_cast<std::uint64_t>(static_cast<std::uint32_t>(lo)) + read.loAdd;
            if (lo > 0xffffffffull) return Outcome::Unsafe;
        }
        lo = static_cast<std::uint32_t>(lo) & read.loMask;
        const std::uint64_t hi = read.hi != NoLeaf ? (values[read.hi] & read.hiMask) : read.hiConst;
        const auto base = ((hi << 32u) | lo) & AddressMask;
        std::uint64_t address = 0;
        std::uint32_t value = 0;
        if (read.mode < ReadMode::BufferOutside) {
            if (read.mode == ReadMode::BufferWord) {
                address = ((base & ~std::uint64_t{3}) + static_cast<std::uint64_t>(read.offset)) & ~std::uint64_t{3};
            } else if (!signedAddress(base & ~std::uint64_t{3}, read.offset, address)) {
                return Outcome::Unsafe;
            }
            if (base == 0u) return Outcome::Unsafe;
            switch (reader.read(reader.context, address, read.learnedAddress, value)) {
                case ReadStatus::Ok: break;
                case ReadStatus::GpuOwned: return Outcome::GpuOwned;
                case ReadStatus::Unreadable: return Outcome::Unreadable;
            }
        }
        state.addresses[index] = address;
        const auto leaf = static_cast<std::uint16_t>(users + index);
        values[leaf] = value;
        if (value != learned[leaf]) {
            changed = true;
            if (const auto outcome = check(leaf, value); outcome != Outcome::Hit) return miss(leaf, outcome);
        }
    }
    if (list.tableValidation != nullptr) {
        const auto& tv = *list.tableValidation;
        auto& core = MemoryCore::Get();
        const auto& written = core.Written();
        const auto& pages = core.Pages();
        const auto& events = Events::Shared();
        const auto nowSerial = events.Serial();
        const auto prevSerial = tv.validSerial.load(std::memory_order_acquire);
        const bool anyWritten = !written.Empty();
        for (const auto& [addr, bytes] : tv.ranges) {
            if (bytes == 0u) continue;
            if (TableUpdates::Tracks(addr, bytes)) return Outcome::GpuOwned;
            if (anyWritten && written.Any(addr, bytes)) return Outcome::GpuOwned;
            if (nowSerial != prevSerial && events.ChangedSince(addr, bytes, prevSerial)) return Outcome::KeyChanged;
            if (!pages.QuietIn(addr, bytes)) return Outcome::KeyChanged;
        }
        if (!tv.learnedSources.empty()) {
            std::uint64_t uHash = 0xcbf29ce484222325ull;
            uHash = mixHash(uHash, userData.size());
            for (const auto w : userData) uHash = mixHash(uHash, w);
            if (uHash != tv.userDataHash) {
                if (shape.plan == nullptr) return Outcome::Unsafe;
                struct RunReadContext {
                    const Reader* reader = nullptr;
                    std::vector<std::pair<std::uint64_t, std::uint64_t>>* extraReads = nullptr;
                    ReadStatus status = ReadStatus::Ok;
                } readCtx{&reader, &state.extraReads, ReadStatus::Ok};
                const auto readFn = [](void* raw, std::uint64_t address, std::uint32_t* outWord) -> bool {
                    auto& ctx = *static_cast<RunReadContext*>(raw);
                    const auto st = ctx.reader->read(ctx.reader->context, address, 0u, *outWord);
                    if (st != ReadStatus::Ok) {
                        ctx.status = st;
                        return false;
                    }
                    ctx.extraReads->emplace_back(address, sizeof(std::uint32_t));
                    return true;
                };
                ShaderRecompiler::SrtRuntime runtime;
                runtime.userData = userData;
                runtime.shaderBase = tv.shaderBase;
                runtime.readMemory = readFn;
                runtime.readSpecializationMemory = readFn;
                runtime.userContext = &readCtx;
                for (const auto& learnedSrc : tv.learnedSources) {
                    ShaderRecompiler::DescriptorValue val;
                    try {
                        ShaderRecompiler::SrtWalker{}.EvaluateDescriptorSource(*shape.plan, learnedSrc.source, runtime, val);
                    } catch (const std::exception&) {
                        if (readCtx.status == ReadStatus::GpuOwned) return Outcome::GpuOwned;
                        return Outcome::Unreadable;
                    }
                    if (readCtx.status == ReadStatus::GpuOwned) return Outcome::GpuOwned;
                    if (readCtx.status != ReadStatus::Ok) return Outcome::Unreadable;
                    if (val.dwordCount != learnedSrc.dwordCount) return Outcome::KeyChanged;
                    for (std::uint32_t d = 0; d < learnedSrc.dwordCount && d < 8u; ++d) {
                        if (val.dwords[d] != learnedSrc.dwords[d]) return Outcome::KeyChanged;
                    }
                }
            }
        }
        if (nowSerial != prevSerial) tv.validSerial.store(nowSerial, std::memory_order_release);
    }
    state.changed = changed;
    return Outcome::Hit;
}

std::shared_ptr<ReadList> CloneWithState(const ReadList& list, const RunState& state, std::shared_ptr<const ShaderRecompiler::ResourceCapture> capture, const ShaderRecompiler::TemplateWords& words) {
    auto copy = std::make_shared<ReadList>(list);
    std::copy_n(state.values.begin(), copy->learned.size(), copy->learned.begin());
    for (std::size_t index = 0; index < copy->reads.size(); ++index) {
        if (copy->reads[index].mode < ReadMode::BufferOutside) copy->reads[index].learnedAddress = state.addresses[index];
    }
    copy->capture = std::move(capture);
    copy->words = words;
    if (copy->shape != nullptr) {
        const auto tableHash = copy->tableValidation != nullptr ? copy->tableValidation->tableHash : 0u;
        copy->signature = computeSignature(*copy->shape, copy->learned, true, tableHash);
        copy->shapeSignature = computeSignature(*copy->shape, copy->learned, false, tableHash);
    }
    return copy;
}

void Apply(const ReadList& list, const RunState& state, ShaderRecompiler::ResourceSnapshot& snapshot) {
    const auto users = std::min<std::size_t>(list.userWords, snapshot.userData.size());
    std::copy_n(state.values.begin(), users, snapshot.userData.begin());
    for (const auto& patch : list.patches) {
        const auto value = state.values[patch.leaf];
        if (patch.role == Role::Flat) {
            if (patch.index < snapshot.flattenedSrt.size()) snapshot.flattenedSrt[patch.index] = value;
            continue;
        }
        if (auto* descriptor = outputValue(snapshot, patch); descriptor != nullptr) descriptor->dwords[patch.dword] = value;
    }
}

void AppendReads(const ReadList& list, const RunState& state, std::vector<std::pair<std::uint64_t, std::uint64_t>>& reads) {
    const auto appendSpan = [&](std::uint64_t address, std::uint64_t bytes) {
        if (bytes == 0u) return;
        if (!reads.empty() && reads.back().first + reads.back().second == address) {
            reads.back().second += bytes;
            return;
        }
        if (!reads.empty() && address >= reads.back().first && address + bytes <= reads.back().first + reads.back().second) return;
        reads.emplace_back(address, bytes);
    };
    for (std::size_t index = 0; index < list.reads.size(); ++index) {
        if (list.reads[index].mode >= ReadMode::BufferOutside) continue;
        appendSpan(state.addresses[index], sizeof(std::uint32_t));
    }
    for (const auto& [address, bytes] : state.extraReads) appendSpan(address, bytes);
    if (list.tableValidation != nullptr) {
        for (const auto& [address, bytes] : list.tableValidation->ranges) appendSpan(address, bytes);
    }
}

ReadGraph GraphFromPlan(const ShaderRecompiler::IrResourcePlan& plan, std::uint32_t userWords, const char*& refusal, bool gpuTables) {
    refusal = nullptr;
    ReadGraph graph;
    graph.userWords = userWords;
    if (ShaderRecompiler::GcnGuestShaders()) {
        refusal = "GCN guest shaders";
        return graph;
    }
    if (!plan.srtPlanComplete) {
        refusal = "incomplete SRT plan";
        return graph;
    }
    if (!plan.controlFlow.empty() && !guardedReadLists()) {
        refusal = "control flow";
        return graph;
    }
    if (plan.uniformFill.fill.kind != ShaderRecompiler::UniformFillKind::None) {
        refusal = "uniform fill";
        return graph;
    }
    const auto& info = plan.info;
    const bool tables = std::ranges::any_of(info.images, [](const auto& image) { return image.table != ShaderRecompiler::NoTable; }) || std::ranges::any_of(info.samplers, [](const auto& sampler) { return sampler.table != ShaderRecompiler::NoTable; });
    std::vector<std::uint32_t> tableSources;
    if (tables && (!gpuTables || !ShaderRecompiler::ResourceMaterializer::BindlessServesTables(info, plan.stage))) {
        if (!tableReadListsEnabled()) {
            refusal = "image or sampler tables";
            return graph;
        }
        const auto addTableSource = [&](std::uint32_t src) -> bool {
            if (src >= plan.descriptorSources.size() || plan.descriptorSources[src].tableColumn.has_value()) return false;
            tableSources.push_back(src);
            return true;
        };
        const auto checkColumn = [&](std::uint32_t sourceIndex) -> bool {
            if (sourceIndex >= plan.descriptorSources.size() || !plan.descriptorSources[sourceIndex].tableColumn.has_value()) return false;
            const auto& col = *plan.descriptorSources[sourceIndex].tableColumn;
            if (col.pointerKeyed) return false;
            if (!addTableSource(col.heapSource)) return false;
            if (col.selected && !addTableSource(col.selection)) return false;
            for (const auto& domain : col.keyDomains) {
                if (!addTableSource(domain.source)) return false;
            }
            return true;
        };
        for (const auto& image : info.images) {
            if (image.table != ShaderRecompiler::NoTable && !checkColumn(image.source)) {
                refusal = "image or sampler tables";
                return graph;
            }
        }
        for (const auto& sampler : info.samplers) {
            if (sampler.table != ShaderRecompiler::NoTable && !checkColumn(sampler.source)) {
                refusal = "image or sampler tables";
                return graph;
            }
        }
        std::ranges::sort(tableSources);
        tableSources.erase(std::unique(tableSources.begin(), tableSources.end()), tableSources.end());
    }
    const auto* tape = ShaderRecompiler::Detail::SrtTape::For(plan);
    if (tape == nullptr) {
        refusal = "no SRT tape";
        return graph;
    }
    using Tape = ShaderRecompiler::Detail::SrtTape;
    const auto& nodes = tape->NodeList();
    graph.nodes.resize(nodes.size());
    for (std::size_t index = 0; index < nodes.size(); ++index) {
        const auto& from = nodes[index];
        auto& to = graph.nodes[index];
        to.op = opOf(from.op);
        to.loaded = from.loaded;
        to.component = from.component;
        to.argumentCount = from.argumentCount;
        to.baseWord = from.baseWord;
        to.baseOffset = from.baseOffset;
        to.baseMask = from.baseMask;
        to.arguments = from.arguments;
        to.immediate = from.immediate;
    }
    std::vector<std::uint32_t> directImages;
    std::vector<std::uint32_t> directSamplers;
    for (std::uint32_t image = 0; image < info.images.size(); ++image) {
        if (info.images[image].table == ShaderRecompiler::NoTable) directImages.push_back(image);
    }
    for (std::uint32_t sampler = 0; sampler < info.samplers.size(); ++sampler) {
        if (info.samplers[sampler].table == ShaderRecompiler::NoTable) directSamplers.push_back(sampler);
    }
    const auto buffers = info.buffers.size();
    const auto images = directImages.size();
    const auto samplers = directSamplers.size();
    const auto knownFirst = buffers + images + samplers;
    if (plan.materializationSources.size() != knownFirst + info.knownBuffers.size()) {
        refusal = "materialization sources out of step";
        graph.nodes.clear();
        return graph;
    }
    const auto& sourceDwords = tape->SourceDwords();
    const bool guarded = !plan.controlFlow.empty();
    const auto sourceGates = static_cast<std::uint32_t>(plan.descriptorSources.size());
    const auto flatGates = sourceGates + static_cast<std::uint32_t>(info.images.size());
    for (std::size_t position = 0; position < plan.materializationSources.size(); ++position) {
        const auto sourceIndex = plan.materializationSources[position];
        if (sourceIndex >= plan.descriptorSources.size() || sourceIndex >= sourceDwords.size()) {
            refusal = "descriptor source outside the plan";
            graph.nodes.clear();
            return graph;
        }
        const auto& source = plan.descriptorSources[sourceIndex];
        GraphOutput output;
        if (position < buffers) {
            output.role = Role::Buffer;
            output.index = static_cast<std::uint32_t>(position);
        } else if (position < buffers + images) {
            output.role = Role::Image;
            output.index = directImages[position - buffers];
        } else if (position < knownFirst) {
            output.role = Role::Sampler;
            output.index = directSamplers[position - buffers - images];
        } else {
            output.index = static_cast<std::uint32_t>(position - knownFirst);
            output.role = info.knownBuffers[output.index].Pointer() ? Role::KnownPointer : Role::KnownBuffer;
        }
        if (guarded) {
            output.gate = sourceIndex;
            if (output.role == Role::Image) output.alsoGate = sourceGates + output.index;
            if (output.role == Role::KnownBuffer || output.role == Role::KnownPointer) output.alsoGate = info.knownBuffers[output.index].source;
        }
        for (std::uint32_t dword = 0; dword < source.dwordCount && dword < 8u; ++dword) {
            const auto node = sourceDwords[sourceIndex][dword];
            if (node == Tape::NoNode || node >= nodes.size()) {
                refusal = "a descriptor word without a tape node";
                graph.nodes.clear();
                return graph;
            }
            output.dword = dword;
            output.node = node;
            graph.outputs.push_back(output);
        }
    }
    for (const auto tableSrc : tableSources) {
        const auto& source = plan.descriptorSources[tableSrc];
        bool inTape = tableSrc < sourceDwords.size() && source.dwordCount > 0u && source.dwordCount <= 8u;
        for (std::uint32_t dword = 0; inTape && dword < source.dwordCount; ++dword) {
            const auto node = sourceDwords[tableSrc][dword];
            if (node == Tape::NoNode || node >= nodes.size()) inTape = false;
        }
        if (inTape) {
            for (std::uint32_t dword = 0; dword < source.dwordCount; ++dword) {
                graph.outputs.push_back({Role::TableSource, tableSrc, dword, sourceDwords[tableSrc][dword], guarded ? tableSrc : NoGate, NoGate});
            }
        } else {
            graph.tableEvalSources.push_back(tableSrc);
        }
    }
    const auto& flatRoots = tape->FlatRoots();
    if (flatRoots.size() != plan.srtReads.size()) {
        refusal = "flat slots out of step";
        graph.nodes.clear();
        return graph;
    }
    for (std::size_t slot = 0; slot < plan.srtReads.size(); ++slot) {
        if (flatRoots[slot] == Tape::NoNode || flatRoots[slot] >= nodes.size()) {
            refusal = "a flat slot without a tape node";
            graph.nodes.clear();
            return graph;
        }
        const auto flatOffset = plan.srtReads[slot].flatOffset;
        if (guarded && flatOffset >= plan.srtReads.size()) {
            refusal = "a flat slot outside the guarded slots";
            graph.nodes.clear();
            return graph;
        }
        graph.outputs.push_back({Role::Flat, flatOffset, 0u, flatRoots[slot], guarded ? flatGates + flatOffset : NoGate, NoGate});
    }
    if (guarded) {
        const auto& conditions = tape->ConditionRoots();
        if (conditions.size() != plan.controlFlow.size()) {
            refusal = "conditions out of step";
            graph.nodes.clear();
            return graph;
        }
        graph.allBranches = AllBranches();
        graph.imageGates = sourceGates;
        graph.flatGates = flatGates;
        graph.gates = flatGates + static_cast<std::uint32_t>(plan.srtReads.size());
        graph.blocks.resize(plan.controlFlow.size());
        for (std::size_t index = 0; index < plan.controlFlow.size(); ++index) {
            const auto& from = plan.controlFlow[index];
            auto& to = graph.blocks[index];
            const auto condition = conditions[index];
            if (condition != Tape::NoNode && condition >= nodes.size()) {
                refusal = "a condition outside the tape";
                graph.nodes.clear();
                return graph;
            }
            to.condition = condition != Tape::NoNode ? condition : NoNode;
            to.successors = from.successors;
            bool inside = true;
            for (const auto source : from.sources) {
                inside = inside && source < flatGates;
                to.gates.push_back(source);
            }
            for (const auto image : from.images) {
                inside = inside && image < info.images.size();
                to.gates.push_back(sourceGates + image);
            }
            for (const auto slot : from.flatSlots) {
                inside = inside && slot < plan.srtReads.size();
                to.gates.push_back(flatGates + slot);
            }
            if (!inside) {
                refusal = "control flow out of step";
                graph.nodes.clear();
                return graph;
            }
            if (to.condition != NoNode) graph.outputs.push_back({Role::Guard, static_cast<std::uint32_t>(index), 0u, to.condition, NoGate, NoGate});
        }
        graph.requiredBlocks.resize(plan.descriptorSources.size());
        for (std::size_t source = 0; source < plan.descriptorSources.size(); ++source) graph.requiredBlocks[source] = plan.descriptorSources[source].requiredBlocks;
        graph.imageSources.reserve(info.images.size());
        for (const auto& image : info.images) graph.imageSources.push_back(image.source);
    }
    return graph;
}

std::shared_ptr<const Shape> ShapeFor(const std::shared_ptr<const ShaderRecompiler::IrResourcePlan>& plan, std::uint32_t userWords, const char*& refusal, bool gpuTables) {
    refusal = nullptr;
    if (plan == nullptr) {
        refusal = "no resource plan";
        return nullptr;
    }
    struct Slot {
        std::shared_ptr<const ShaderRecompiler::IrResourcePlan> plan;
        std::uint32_t userWords = 0;
        bool gpuTables = false;
        bool allBranches = false;
        std::shared_ptr<const Shape> shape;
        const char* refusal = nullptr;
    };
    constexpr std::size_t Slots = 256;
    struct ShapeSlotsCache {
        std::vector<Slot> slots{Slots};
    };
    static FastTls<ShapeSlotsCache> slotsTls;
    auto& slots = slotsTls.Get().slots;
    const auto key = reinterpret_cast<std::uintptr_t>(plan.get());
    const bool allBranches = AllBranches();
    auto& slot = slots[((key >> 4u) ^ (key >> 13u) ^ userWords ^ (gpuTables ? 1u : 0u)) % Slots];
    if (slot.plan == plan && slot.userWords == userWords && slot.gpuTables == gpuTables && slot.allBranches == allBranches) {
        refusal = slot.refusal;
        return slot.shape;
    }
    auto graph = GraphFromPlan(*plan, userWords, refusal, gpuTables);
    std::shared_ptr<const Shape> shape;
    if (refusal == nullptr) {
        auto built = std::const_pointer_cast<Shape>(Classify(std::move(graph), refusal));
        if (built != nullptr && !built->graph.tableEvalSources.empty()) built->plan = plan;
        shape = std::move(built);
    }
    slot = {plan, userWords, gpuTables, allBranches, shape, refusal};
    return shape;
}

const char* Ineligible(const ShaderRecompiler::ResourceSnapshot& snapshot) {
    if (!snapshot.srtPoison.empty()) return "poisoned SRT reads";
    if (snapshot.nullRootReads != 0u) return "null SRT roots";
    if (!snapshot.tables.nested.empty()) return "nested image tables";
    if (!snapshot.tables.tables.empty() || !snapshot.tables.ranges.empty()) {
        if (!tableReadListsEnabled() || snapshot.tables.tables.empty()) return "image tables";
        for (const auto& col : snapshot.tables.tables) {
            if (col.nested || col.fault != 0u || col.pointerKeyed) return "image tables";
        }
    }
    if (snapshot.uniformFill.kind != ShaderRecompiler::UniformFillKind::None) return "uniform fill";
    if (snapshot.userData.size() > MaxUserWords) return "user data past 64 words";
    return nullptr;
}

Reader GuestReader(void* pageCache) {
    return {&readGuestWord, pageCache};
}

std::uint64_t StageKey::Hash() const {
    std::uint64_t hash = 0xcbf29ce484222325ull;
    for (const auto word : words) hash = mixHash(hash, word);
    return hash ^ (hash >> 29u);
}

Found Lookup(const StageKey& key) {
    Found found;
    std::array<std::pair<std::uint64_t, std::shared_ptr<const ReadList>>, Ways> matched;
    auto& held = table();
    const auto hash = key.Hash();
    const auto set = static_cast<std::size_t>(hash % Table::Sets);
    std::lock_guard lock(held.stripes[set % Table::Stripes]);
    for (auto& entry : held.sets[set]) {
        if (entry.list == nullptr || !(entry.key == key)) continue;
        if (found.count < Ways) matched[found.count++] = {entry.list->used.Load(), entry.list};
    }
    if (found.count > 1u) {
        std::sort(matched.begin(), matched.begin() + static_cast<std::ptrdiff_t>(found.count), [](const auto& left, const auto& right) {
            return left.first > right.first;
        });
    }
    for (std::size_t index = 0; index < found.count; ++index) found.lists[index] = std::move(matched[index].second);
    return found;
}

void Touch(const ReadList& list) {
    list.used.Store(table().clock.fetch_add(1, std::memory_order_relaxed) + 1u);
}

void Store(const StageKey& key, std::shared_ptr<const ReadList> list) {
    if (list == nullptr) return;
    auto& held = table();
    const auto hash = key.Hash();
    const auto set = static_cast<std::size_t>(hash % Table::Sets);
    std::lock_guard lock(held.stripes[set % Table::Stripes]);
    auto& ways = held.sets[set];
    Entry* target = nullptr;
    if (list->shape == nullptr) {
        for (auto& entry : ways) {
            if (entry.list != nullptr && entry.key == key && entry.list->shape != nullptr) return;
            if (entry.list != nullptr && entry.key == key && entry.list->shape == nullptr) {
                target = &entry;
                break;
            }
            if (entry.list == nullptr && target == nullptr) target = &entry;
        }
        if (target == nullptr && ways.size() < Ways) {
            ways.emplace_back();
            target = &ways.back();
        }
        if (target == nullptr) return;
    } else {
        for (auto& entry : ways) {
            if (entry.list != nullptr && entry.key == key && (entry.list->shape == nullptr || entry.list->signature == list->signature)) {
                target = &entry;
                break;
            }
        }
    }
    if (target == nullptr) {
        for (auto& entry : ways) {
            if (entry.list == nullptr) {
                target = &entry;
                break;
            }
        }
    }
    if (target == nullptr && ways.size() < Ways) {
        ways.emplace_back();
        target = &ways.back();
    }
    if (target == nullptr) {
        target = &ways[0];
        auto oldest = target->list != nullptr ? target->list->used.Load() : target->used;
        for (auto& entry : ways) {
            const auto entryUsed = entry.list != nullptr ? entry.list->used.Load() : entry.used;
            if (entryUsed < oldest) {
                target = &entry;
                oldest = entryUsed;
            }
        }
    }
    const auto stamp = held.clock.fetch_add(1, std::memory_order_relaxed) + 1u;
    list->used.Store(stamp);
    target->key = key;
    target->list = std::move(list);
    target->used = stamp;
}

void Note(Count count, std::uint64_t amount) {
    census().counts[static_cast<std::size_t>(count)].fetch_add(amount, std::memory_order_relaxed);
}

void NoteIneligible(const char* reason) {
    noteReason(census().ineligible, reason);
}

void NoteCompileRefused(const char* reason) {
    Note(Count::CompileRefused);
    noteReason(census().refused, reason);
}

void NoteRun(std::uint64_t nanoseconds) {
    census().runNanoseconds.fetch_add(nanoseconds, std::memory_order_relaxed);
    StageCosts::Note(StageCosts::Stage::ReadList, nanoseconds, 1u);
}

Count CountOf(Outcome outcome) {
    switch (outcome) {
        case Outcome::Hit: return Count::Hits;
        case Outcome::KeyChanged: return Count::KeyChanged;
        case Outcome::ImageMoved: return Count::ImageMoved;
        case Outcome::GpuOwned: return Count::GpuOwned;
        case Outcome::Unreadable:
        case Outcome::Unsafe:
        case Outcome::ShortUserData: return Count::Unreadable;
        default: return Count::NoList;
    }
}

std::string CensusLine(std::uint64_t frame) {
    if (CurrentMode() == Mode::Off) return {};
    auto& held = census();
    std::array<std::uint64_t, static_cast<std::size_t>(Count::Total)> spent{};
    std::uint64_t nanoseconds = 0;
    std::string ineligible;
    std::string refused;
    std::uint64_t frames = 0;
    std::uint64_t mismatchesTotal = 0;
    std::uint64_t comparedTotal = 0;
    {
        std::lock_guard lock(held.mutex);
        for (std::size_t index = 0; index < spent.size(); ++index) {
            const auto now = held.counts[index].load(std::memory_order_relaxed);
            spent[index] = now - held.reported[index];
            held.reported[index] = now;
        }
        mismatchesTotal = held.reported[static_cast<std::size_t>(Count::VerifyMismatches)];
        comparedTotal = held.reported[static_cast<std::size_t>(Count::VerifyCompared)];
        const auto runNanoseconds = held.runNanoseconds.load(std::memory_order_relaxed);
        nanoseconds = runNanoseconds - held.reportedNanoseconds;
        held.reportedNanoseconds = runNanoseconds;
        frames = frame > held.reportedFrame ? frame - held.reportedFrame : 0u;
        held.reportedFrame = frame;
        ineligible = topReasons(held.ineligible);
        refused = topReasons(held.refused);
    }
    if (spent[static_cast<std::size_t>(Count::Stages)] == 0u && spent[static_cast<std::size_t>(Count::Compiles)] == 0u) return {};
    const double per = frames == 0u ? 1.0 : static_cast<double>(frames);
    const auto at = [&](Count count) { return static_cast<double>(spent[static_cast<std::size_t>(count)]) / per; };
    const auto stages = spent[static_cast<std::size_t>(Count::Stages)];
    char text[1280];
    std::snprintf(text, sizeof(text), "[recode-read-lists] %s, a frame over %llu frames: stages %.0f, hits %.0f (new addresses %.0f); misses: no list %.0f, key word changed %.0f (guard changed %.0f), image address moved %.0f, GPU-owned read %.0f, unreadable %.0f, allocations moved %.0f, ineligible %.0f; compiles %.0f (guarded %.0f), refused %.0f; list %.2f us a stage, %.2f ms a frame; verify compared %llu, mismatches %llu (since start); ineligible:%s; refused:%s\n",
                  CurrentMode() == Mode::Verify ? "verify" : "on", static_cast<unsigned long long>(frames), at(Count::Stages), at(Count::Hits), at(Count::PatchedHits), at(Count::NoList), at(Count::KeyChanged), at(Count::GuardChanged), at(Count::ImageMoved), at(Count::GpuOwned), at(Count::Unreadable), at(Count::Allocations), at(Count::Ineligible), at(Count::Compiles), at(Count::Guarded), at(Count::CompileRefused),
                  stages == 0u ? 0.0 : static_cast<double>(nanoseconds) / static_cast<double>(stages) / 1000.0, static_cast<double>(nanoseconds) / per / 1.0e6, static_cast<unsigned long long>(comparedTotal), static_cast<unsigned long long>(mismatchesTotal), ineligible.c_str(), refused.c_str());
    return text;
}

}
