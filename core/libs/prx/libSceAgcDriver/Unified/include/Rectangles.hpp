#ifndef CORE_LIBS_PRX_LIBSCEAGCDRIVER_UNIFIED_INCLUDE_RECTANGLES_HPP
#define CORE_LIBS_PRX_LIBSCEAGCDRIVER_UNIFIED_INCLUDE_RECTANGLES_HPP

#include "prx/libSceAgcDriver/Unified/include/Resolve.hpp"
#include <algorithm>
#include <deque>
#include <stdexcept>

namespace AgcDriver::Unified::Resolve {

class Rectangles {
    using Result = std::shared_ptr<const ShaderRecompiler::RecompileResult>;

    struct Entry {
        Result vertex;
        Result fragment;
        bool last;
        bool cullNan;
        Result control;
        Result evaluation;
    };

    std::deque<Entry> entries;

    const Entry& get(const Result& vertex, const Result& fragment, bool last, bool cullNan, const ShaderRecompiler::SpirvTarget& target) {
        for (const auto& entry : entries) {
            if (entry.vertex == vertex && entry.fragment == fragment && entry.last == last && entry.cullNan == cullNan) return entry;
        }
        const ShaderRecompiler::RecompileResult emptyFragment{};
        auto pair = ShaderRecompiler::BuildRectListShaders(*vertex, fragment ? *fragment : emptyFragment, target);
        auto& control = last ? pair.lastVertexControl : pair.control;
        const auto mode = std::ranges::find(control.specialization, ShaderRecompiler::PipelineSpecialization::RectListCullNan, &ShaderRecompiler::PipelineSpecializationConstant::id);
        if (mode == control.specialization.end()) throw std::runtime_error("rect-list control shader is missing its NaN culling mode");
        mode->value = cullNan ? 1u : 0u;
        entries.push_front({vertex, fragment, last, cullNan, std::make_shared<const ShaderRecompiler::RecompileResult>(std::move(control)), std::make_shared<const ShaderRecompiler::RecompileResult>(std::move(pair.evaluation))});
        if (entries.size() > 64u) entries.pop_back();
        return entries.front();
    }

public:
    void Clear() { entries.clear(); }

    void Expand(ResolvedDraw& draw, const QueueState& queue, const ShaderRecompiler::SpirvTarget& target) {
        using Stage = ShaderRecompiler::ShaderStage;
        auto& stages = draw.stages;
        if (draw.state == nullptr || !draw.state->rectList) return;
        const bool hasFragment = stages.size() == 2u;
        if ((!hasFragment && stages.size() != 1u) || stages[0].program.stage != Stage::Vertex || !stages[0].program.result ||
            (hasFragment && (stages[1].program.stage != Stage::Fragment || !stages[1].program.result))) {
            throw std::runtime_error("rect-list requires vertex and optional fragment programs");
        }
        const bool last = draw.state->provokingVertexMode == VK_PROVOKING_VERTEX_MODE_LAST_VERTEX_EXT;
        const auto& entry = get(stages[0].program.result, hasFragment ? stages[1].program.result : nullptr, last, Graphics::CullRectListNan(queue), target);
        stages.resize(hasFragment ? 4u : 3u);
        if (hasFragment) stages[3] = std::move(stages[1]);
        stages[1] = ResolvedStage{};
        stages[1].program.stage = Stage::TessellationControl;
        stages[1].program.result = entry.control;
        stages[2].program.stage = Stage::TessellationEvaluation;
        stages[2].program.result = entry.evaluation;
    }
};

}

#endif
