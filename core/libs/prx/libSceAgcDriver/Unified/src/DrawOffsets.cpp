#include "prx/libSceAgcDriver/Unified/include/Resolve.hpp"
#include "prx/libSceAgcDriver/Graphics/include/VertexInput.hpp"
#include <algorithm>
#include <limits>

namespace AgcDriver::Unified::Resolve {
namespace {

using Rule = Pm4::DrawParameters::IndirectDraw::Rule;

constexpr std::uint32_t NoLocation = 0x280u;

std::int32_t sgprOf(const DrawOffsets& offsets, std::uint32_t location) {
    if (location == NoLocation || location < offsets.userDataBase) return -1;
    const auto word = location - offsets.userDataBase + offsets.hiddenUserWords;
    return word < offsets.userWords ? static_cast<std::int32_t>(offsets.firstUserSgpr + word) : -1;
}

struct Dimension {
    Rule rule = Rule::Constant;
    std::uint32_t constant = 0;
    const char* refused = nullptr;
};

Dimension dimension(std::int32_t folded, std::int32_t written, bool shared, bool conflict, std::uint32_t offset, std::uint32_t word, bool perRecord, const DrawOffsets& offsets, std::uint64_t registerReads) {
    Dimension out;
    out.constant = offset + (folded >= 0 ? word : 0u);
    if (written < 0) {
        if (out.constant < offset) out.refused = "indirect draw: vertex offset overflow";
        return out;
    }
    if (conflict) {
        out.refused = "indirect draw: fetches disagree on the offset register";
    } else if (folded < 0) {
        const auto bit = static_cast<std::uint32_t>(written) - offsets.firstUserSgpr;
        if (bit >= 64u || (registerReads & (std::uint64_t{1} << bit)) != 0u) out.refused = "indirect draw: the shader reads a register each record writes";
    } else if (folded != written) {
        out.refused = "indirect draw: records write another register than the fetch adds";
    } else if (shared) {
        out.refused = "indirect draw: the shader also observes the offset or original index";
    } else if (!perRecord) {
        out.refused = "indirect mesh draw: offsets from each record";
    } else if (offset != 0u) {
        out.refused = "indirect draw: index offset with a base vertex from each record";
    } else {
        out.rule = Rule::InPlace;
    }
    return out;
}

struct Dimensions {
    Dimension vertex;
    Dimension instance;
};

Dimensions dimensionsOf(const ResolvedDraw& draw, const Pm4::DrawParameters& parameters) {
    const auto& result = *draw.stages.front().program.result;
    const auto& offsets = draw.offsets;
    const auto& args = *parameters.indirect;
    const bool perRecord = draw.state == nullptr || !draw.state->stages.mesh.has_value();
    return {
        dimension(result.vertexOffsetSgpr, sgprOf(offsets, args.baseVertexLocation), result.vertexOffsetShared, result.vertexOffsetConflict, parameters.indexed ? 0u : args.indxOffset, offsets.vertexWord, perRecord, offsets, result.userDataRegisterReads),
        dimension(result.instanceOffsetSgpr, sgprOf(offsets, args.startInstanceLocation), result.instanceOffsetShared, result.instanceOffsetConflict, 0u, offsets.instanceWord, perRecord, offsets, result.userDataRegisterReads),
    };
}

}

DrawOffsets OffsetsOf(const ShaderRecompiler::RecompileResult& result, std::span<const std::uint32_t> userData, std::uint32_t firstUserSgpr, std::uint32_t userDataBase, std::uint32_t hiddenUserWords) {
    const auto word = [&](std::int32_t sgpr) {
        if (sgpr < 0 || static_cast<std::uint32_t>(sgpr) < firstUserSgpr) return 0u;
        const auto index = static_cast<std::uint32_t>(sgpr) - firstUserSgpr;
        return index < userData.size() ? userData[index] : 0u;
    };
    return {firstUserSgpr, userDataBase, hiddenUserWords, static_cast<std::uint32_t>(userData.size()), word(result.vertexOffsetSgpr), word(result.instanceOffsetSgpr)};
}

const char* ApplyDrawOffsets(const ResolvedDraw& draw, Pm4::DrawParameters& parameters) {
    if (draw.stages.empty() || draw.stages.front().program.result == nullptr) return nullptr;
    const auto& result = *draw.stages.front().program.result;
    const auto& offsets = draw.offsets;
    const auto available = [&](std::int32_t sgpr) {
        return sgpr < 0 || (static_cast<std::uint32_t>(sgpr) >= offsets.firstUserSgpr &&
                            static_cast<std::uint32_t>(sgpr) - offsets.firstUserSgpr < offsets.userWords);
    };
    if (!available(result.vertexOffsetSgpr) || !available(result.instanceOffsetSgpr)) return "draw offset outside user data";
    if (!parameters.indirect) {
        if (result.vertexOffsetSgpr >= 0) {
            if (parameters.indexed) {
                const auto sum = static_cast<std::int64_t>(static_cast<std::int32_t>(parameters.firstVertex)) + static_cast<std::int32_t>(offsets.vertexWord);
                if (sum < std::numeric_limits<std::int32_t>::min() || sum > std::numeric_limits<std::int32_t>::max()) return "indexed vertex offset overflow";
            } else if (offsets.vertexWord > std::numeric_limits<std::uint32_t>::max() - parameters.firstVertex) {
                return "vertex offset overflow";
            }
            parameters.firstVertex += offsets.vertexWord;
        }
        if (result.instanceOffsetSgpr >= 0) parameters.firstInstance = offsets.instanceWord;
        return nullptr;
    }
    auto& args = *parameters.indirect;
    args.baseVertexSgpr = sgprOf(offsets, args.baseVertexLocation);
    args.startInstanceSgpr = sgprOf(offsets, args.startInstanceLocation);
    const auto [vertex, instance] = dimensionsOf(draw, parameters);
    args.vertexRule = vertex.rule;
    args.vertexConstant = vertex.constant;
    args.instanceRule = instance.rule;
    args.instanceConstant = instance.constant;
    if (vertex.refused != nullptr) return vertex.refused;
    if (instance.refused != nullptr) return instance.refused;
    if (std::ranges::any_of(draw.stages.front().program.vertexAttributes, Graphics::VertexFetchNeedsResolvedIndex)) return "indirect draw: a vertex fetch needs the resolved index";
    return nullptr;
}

bool NeedsIndirectFirstInstance(const Pm4::DrawParameters& parameters) {
    return parameters.indirect && (parameters.indirect->instanceRule == Rule::InPlace || parameters.indirect->instanceConstant != 0u);
}

}
