#ifndef CORE_LIBS_PRX_LIBSCEAGCDRIVER_UNIFIED_INCLUDE_BARYCENTRICSTAGES_HPP
#define CORE_LIBS_PRX_LIBSCEAGCDRIVER_UNIFIED_INCLUDE_BARYCENTRICSTAGES_HPP

#include "prx/libSceAgcDriver/Unified/include/Resolve.hpp"
#include <deque>
#include <optional>
#include <stdexcept>

namespace AgcDriver::Unified::Resolve {

class BarycentricStages {
    using Result = std::shared_ptr<const ShaderRecompiler::RecompileResult>;

    struct Entry {
        Result vertex;
        Result fragment;
        Result geometry;
    };

    static constexpr std::size_t MostEntries = 256;
    std::deque<Entry> entries;

    const Result& get(const Result& vertex, const Result& fragment, const ShaderRecompiler::SpirvTarget& target, const std::optional<ShaderRecompiler::GeometryStageLimits>& limits) {
        for (const auto& entry : entries) {
            if (entry.vertex == vertex && entry.fragment == fragment) return entry.geometry;
        }
        entries.push_front({vertex, fragment, std::make_shared<const ShaderRecompiler::RecompileResult>(ShaderRecompiler::BuildBarycentricGeometryShader(*vertex, *fragment, target, limits))});
        if (entries.size() > MostEntries) entries.pop_back();
        return entries.front().geometry;
    }

public:
    void Clear() { entries.clear(); }

    [[nodiscard]] static bool Needed(const ResolvedDraw& draw) {
        return draw.state != nullptr && !draw.state->rectList && !draw.state->stages.mesh && !draw.stages.empty() && draw.stages.back().program.result != nullptr && draw.stages.back().program.result->barycentricEmulation.active;
    }

    void Expand(ResolvedDraw& draw, const ShaderRecompiler::SpirvTarget& target, const std::optional<ShaderRecompiler::GeometryStageLimits>& limits, bool provokingVertexLast) {
        using Stage = ShaderRecompiler::ShaderStage;
        if (!Needed(draw)) return;
        auto& stages = draw.stages;
        if (draw.state->stages.path != Graphics::ShaderPath::Vertex || stages.size() != 2u || stages[0].program.stage != Stage::Vertex || !stages[0].program.result || stages[1].program.stage != Stage::Fragment) {
            throw std::runtime_error("emulated barycentrics need a vertex and a fragment program");
        }
        const auto topology = draw.state->topology;
        if (topology != VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST && topology != VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP && topology != VK_PRIMITIVE_TOPOLOGY_TRIANGLE_FAN) {
            throw std::runtime_error("emulated barycentrics require triangle primitives");
        }
        if (!provokingVertexLast && draw.state->provokingVertexMode == VK_PROVOKING_VERTEX_MODE_LAST_VERTEX_EXT) {
            throw std::runtime_error("emulated barycentrics with the last provoking vertex need provokingVertexLast");
        }
        auto geometry = get(stages[0].program.result, stages[1].program.result, target, limits);
        ResolvedStage generated{};
        generated.program.stage = Stage::Geometry;
        generated.program.result = std::move(geometry);
        stages.insert(stages.begin() + 1, std::move(generated));
    }
};

}

#endif
