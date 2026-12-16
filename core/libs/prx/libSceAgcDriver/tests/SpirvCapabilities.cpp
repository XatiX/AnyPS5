#include "SpirvBackend/SpirvEmitter.hpp"
#include "SpirvBackend/SpirvEmitterHelpers.hpp"
#include "SpirvBackend/SpirvMemory/SpirvConstants.hpp"
#include "SpirvBackend/SpirvMemory/SpirvSubgroup.hpp"
#include "SpirvBackend/SpirvMemory/SpirvTypes.hpp"
#include "SpirvBackend/SpirvOptimizer.hpp"
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <stdexcept>
#include <string_view>

namespace {

using namespace ShaderRecompiler;

void Check(std::string_view mode) {
    const bool write = mode == "int64";
    const bool table = write || mode == "readonly";
    const bool elect = mode == "elect";
    const bool ballot = mode == "ballot";
    const bool single = mode == "single";
    if (!table && !elect && !ballot && !single) throw std::runtime_error("unknown capability test");

    IrProgram program;
    program.Resources().stage = IrShaderStage::Compute;
    program.SetWaveSize(32);
    if (table) {
        program.Info().usesFaultBuffer = true;
        auto& image = program.Info().images.emplace_back();
        image.table = 0u;
        image.written = write;
        image.read = !write;
        program.Metadata().bindings.descriptors.push_back({DescriptorBindingKind::FaultBuffer, {}});
    }
    SpirvEmitterState state(program, {});
    state.hostSubgroupSize = single ? 1u : 32u;
    auto& module = state.module;
    EmitBaseHeader(module, program);
    if (table) {
        DefineDescriptors(state);
        DefineGetBdaPointer(state);
        if (!state.bdaFaultFunction || (state.bdaNoteWriteFunction != 0u) != write) throw std::runtime_error("wrong table helpers");
    }
    const auto entry = module.AllocateId();
    module.AddFunction(spv::OpFunction, TypeVoid(state), entry, spv::FunctionControlMaskNone, TypeFunction(state));
    EmitLabel(state, module.AllocateId());
    if (elect || single) EmitSubgroupElect(state, module.AllocateId());
    if (ballot || single) {
        const auto predicate = ConstantBool(state, true);
        EmitHostSubgroupBallot(state, module.AllocateId(), predicate);
        if (ballot) {
            EmitHostSubgroupBallot(state, module.AllocateId(), predicate);
            EmitHostSubgroupBallot(state, module.AllocateId(), ConstantBool(state, false));
        }
    }
    module.AddFunction(spv::OpReturn);
    module.AddFunction(spv::OpFunctionEnd);
    module.AddExecutionMode(entry, spv::ExecutionModeLocalSize, 1u, 1u, 1u);
    module.EmitEntryPoint(spv::ExecutionModelGLCompute, entry, "main", {});
    const auto words = module.Finalize();
    const auto validated = ValidateAndOptimizeSpirv(words, 0x00402000u, 0x00010300u, false, false);
    if (validated.empty()) throw std::runtime_error("empty validation result");

    unsigned int64Types = 0, elections = 0, ballots = 0;
    unsigned int64Caps = 0, groupCaps = 0, ballotCaps = 0;
    for (std::size_t i = 5; i < words.size();) {
        const auto count = words[i] >> spv::WordCountShift;
        if (count == 0 || count > words.size() - i) throw std::runtime_error("malformed instruction");
        const auto op = words[i] & spv::OpCodeMask;
        if (op == spv::OpCapability && count == 2) {
            int64Caps += words[i + 1] == spv::CapabilityInt64;
            groupCaps += words[i + 1] == spv::CapabilityGroupNonUniform;
            ballotCaps += words[i + 1] == spv::CapabilityGroupNonUniformBallot;
        }
        int64Types += op == spv::OpTypeInt && count == 4 && words[i + 2] == 64;
        elections += op == spv::OpGroupNonUniformElect;
        ballots += op == spv::OpGroupNonUniformBallot;
        i += count;
    }
    if (int64Types != static_cast<unsigned>(write) || int64Caps != static_cast<unsigned>(write)) throw std::runtime_error("wrong Int64 type or declaration");
    if (elections != static_cast<unsigned>(elect) || groupCaps != static_cast<unsigned>(elect)) throw std::runtime_error("wrong election or GroupNonUniform declaration");
    if (ballots != (ballot ? 2u : 0u) || ballotCaps != static_cast<unsigned>(ballot)) throw std::runtime_error("wrong ballots or GroupNonUniformBallot declaration");
}

}

int main(int argc, char** argv) {
    if (argc != 2) return 2;
    try {
        Check(argv[1]);
        std::printf("SPIR-V capability check passed: %s\n", argv[1]);
        return 0;
    } catch (const std::exception& error) {
        std::fprintf(stderr, "%s: %s\n", argv[1], error.what());
        return 1;
    }
}
