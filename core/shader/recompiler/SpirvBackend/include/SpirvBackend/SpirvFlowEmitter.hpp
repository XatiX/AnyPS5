#ifndef CORE_SHADER_RECOMPILIER_SPIRVBACKEND_INCLUDE_SPIRVBACKEND_SPIRVFLOWEMITTER_HPP
#define CORE_SHADER_RECOMPILIER_SPIRVBACKEND_INCLUDE_SPIRVBACKEND_SPIRVFLOWEMITTER_HPP

#include "IntermediateRepresentation/IrProgram.hpp"
#include "SpirvBackend/SpirvModule.hpp"

#include "SpirvBackend/SpirvEmitterState.hpp"

namespace ShaderRecompiler {

[[nodiscard]] bool CanUseIndependentLane(SpirvEmitterState& state);
void PlanIndependentSelectionBranches(SpirvEmitterState& state);
void EmitControlFlow(SpirvValueEmitContext& context, StructuredFunctionState& functionState, const IrProgram& program);
bool EndedWavesMayStay(const IrProgram& program);

}

#endif