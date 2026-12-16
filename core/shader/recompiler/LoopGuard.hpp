#ifndef CORE_SHADER_RECOMPILER_LOOPGUARD_HPP
#define CORE_SHADER_RECOMPILER_LOOPGUARD_HPP

#include <algorithm>
#include <cstdint>
#include <cstdlib>

namespace ShaderRecompiler {

[[nodiscard]] inline std::uint32_t LoopGuardLimit(bool splitCompute) {
    static const auto limit = [] {
        const char* guard = std::getenv("APS5_LOOP_GUARD");
        return guard != nullptr ? static_cast<std::uint32_t>(std::strtoul(guard, nullptr, 0)) : 0u;
    }();
    return splitCompute && limit == 0u ? 1u << 12u : limit;
}

[[nodiscard]] inline std::uint32_t ProgramLoopGuardLimit(bool splitCompute, const auto& blocks) {
    const auto limit = LoopGuardLimit(splitCompute);
    if (limit == 0u || !std::ranges::any_of(blocks, [](const auto& info) { return info.terminator.loopHeader; })) return 0u;
    return limit;
}

}

#endif
