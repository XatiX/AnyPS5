#include "SpirvBackend/SpirvImageEmitter.hpp"
#include "SpirvBackend/SpirvFlowEmitter.hpp"
#include "SpirvBackend/SpirvAnalysis.hpp"
#include "PipelineSpecialization.hpp"
#include "SpirvBackend/SpirvBda.hpp"
#include "SpirvBackend/SpirvEmitterInstructions.hpp"
#include "SpirvBackend/SpirvRuntimeBuffer.hpp"
#include "SpirvBackend/SpirvMemory/SpirvSubgroup.hpp"
#include <array>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <spirv/unified1/spirv.hpp>
#include <cstdint>
#include <stdexcept>
#include <type_traits>
#include <utility>
#include <algorithm>
#include <map>
#include <unordered_map>
#include <unordered_set>
#include <bit>
#include <functional>
#include <optional>
#include <span>

namespace ShaderRecompiler {
namespace {

void EmitKillIfBoolFalse(SpirvEmitterState& state, std::uint32_t active) {
    const auto killLabel = state.module.AllocateId();
    const auto mergeLabel = state.module.AllocateId();
    const auto inactive = state.module.AllocateId();
    state.module.AddFunction(spv::OpLogicalNot, TypeBool(state), inactive, active);
    state.module.AddFunction(spv::OpSelectionMerge, mergeLabel, spv::SelectionControlMaskNone);
    state.module.AddFunction(spv::OpBranchConditional, inactive, killLabel, mergeLabel);
    EmitLabel(state, killLabel);
    state.module.AddFunction(spv::OpKill);
    EmitLabel(state, mergeLabel);
}

void EmitKillIfPixelValidMaskInactive(SpirvEmitterState& state) {
    if (state.pixelValidMaskVariable == 0) {
        return;
    }
    const auto maskValue = state.module.AllocateId();
    const auto active = state.module.AllocateId();
    state.module.AddFunction(spv::OpLoad, TypeU32(state), maskValue, state.pixelValidMaskVariable);
    state.module.AddFunction(spv::OpINotEqual, TypeBool(state), active, maskValue, ConstantU32(state, 0u));
    auto keep = active;
    if (const auto helperVariable = InputVariableForKind(state, StageInputKind::HelperInvocation); helperVariable != 0u) {
        const auto helper = state.module.AllocateId();
        state.module.AddFunction(spv::OpLoad, TypeBool(state), helper, helperVariable);
        keep = Binary(state, spv::OpLogicalOr, TypeBool(state), active, helper);
    }
    EmitKillIfBoolFalse(state, keep);
}

// Block metadata is paired with BlockOrder by position (as IrProgram validation does); terminator
// targets name control-flow ids, which are not IR block ids.
const IrBlock* TargetBlock(const IrProgram& program, std::uint32_t id) {
    const auto& blocks = program.BlockOrder();
    const auto& blockInfo = program.Metadata().blockInfo;
    if (blocks.size() != blockInfo.size()) {
        throw std::runtime_error("SPIR-V control flow block metadata is inconsistent");
    }
    for (std::size_t index = 0; index < blockInfo.size(); index++) {
        if (blockInfo[index].id == id) {
            if (blocks[index] == nullptr) {
                throw std::runtime_error("SPIR-V control flow target block is null");
            }
            return blocks[index];
        }
    }
    throw std::runtime_error("SPIR-V control flow target block is missing");
}

const BlockInfo* BlockInfoFor(const IrProgram& program, const IrBlock* block) {
    const auto& blocks = program.BlockOrder();
    const auto& blockInfo = program.Metadata().blockInfo;
    if (blocks.size() != blockInfo.size()) {
        throw std::runtime_error("SPIR-V control flow block metadata is inconsistent");
    }
    if (block == nullptr) {
        throw std::runtime_error("SPIR-V control flow block is null");
    }
    for (std::size_t index = 0; index < blocks.size(); index++) {
        if (blocks[index] == block) {
            return &blockInfo[index];
        }
    }
    throw std::runtime_error("SPIR-V control flow block has no metadata");
}

void EmitReturnTerminator(SpirvValueEmitContext& ctx) {
    auto& state = ctx.state;
    if (state.loopGuardLimit != 0 && state.faultBufferVariable != 0) {
        const auto pc = state.module.AllocateId();
        state.module.AddFunction(spv::OpLoad, TypeU32(state), pc, state.loopGuardPc);
        EmitIfCondition(state, Binary(state, spv::OpINotEqual, TypeBool(state), pc, ConstantU32(state, 0u)), [&] {
            const auto hash = state.program.Resources().shaderHash;
            RecordBdaFaultWords(state, ConstantU32(state, static_cast<std::uint32_t>(hash)), ConstantU32(state, static_cast<std::uint32_t>(hash >> 32u)), ConstantU32(state, state.loopGuardLimit), EmitBinaryU32(state, spv::OpISub, pc, ConstantU32(state, 1u)), BdaAbi::FaultReason::LoopLimit);
        });
    }
    FlushColorTargetMerge(state);
    if (OrderedPixelShader(state)) {
        state.module.AddFunction(spv::OpEndInvocationInterlockEXT);
    }
    EmitKillIfPixelValidMaskInactive(state);
    if (state.quadPixelUncovered != 0u) EmitKillIfBoolFalse(state, Unary(state, spv::OpLogicalNot, TypeBool(state), state.quadPixelUncovered));
    if (state.stencilReplay) {
        const auto value = state.module.AllocateId();
        state.module.AddFunction(spv::OpLoad, TypeI32(state), value, state.stencilRefVariable);
        const auto reference = Unary(state, spv::OpBitcast, TypeU32(state), value);
        const auto offset = state.module.SpecializationConstant(TypeU32(state), PipelineSpecialization::StencilReferenceOffset, state.program.Metadata().bindings.stencilReferenceDword);
        const auto pointer = state.module.AllocateId();
        state.module.AddFunction(spv::OpAccessChain, TypePushConstantElementPointer(state), pointer, state.pushConstantVariable, ConstantU32(state, 0u), offset);
        const auto expected = state.module.AllocateId();
        state.module.AddFunction(spv::OpLoad, TypeU32(state), expected, pointer);
        if (state.stencilReplayLateStore) {
            EmitIfCondition(state, Binary(state, spv::OpUGreaterThan, TypeBool(state), expected, ConstantU32(state, 0xffffu)), [&] {
                const auto address = state.module.AllocateId();
                state.module.AddFunction(spv::OpConvertUToPtr, TypePhysicalU32Pointer(state), address, Unary(state, spv::OpUConvert, TypeScalarU64(state), ConstantU32(state, 0u)));
                state.module.AddFunction(spv::OpStore, address, ConstantU32(state, 0u), spv::MemoryAccessAlignedMask, 4u);
            });
        }
        const auto ignored = Binary(state, spv::OpShiftRightLogical, TypeU32(state), expected, ConstantU32(state, 8u));
        const auto checked = Binary(state, spv::OpBitwiseAnd, TypeU32(state), Unary(state, spv::OpNot, TypeU32(state), ignored), ConstantU32(state, 0xffu));
        const auto differs = Binary(state, spv::OpBitwiseAnd, TypeU32(state), Binary(state, spv::OpBitwiseXor, TypeU32(state), reference, expected), checked);
        EmitKillIfBoolFalse(state, Binary(state, spv::OpIEqual, TypeBool(state), differs, ConstantU32(state, 0u)));
    }
    EmitReturnReleasingScratch(state);
}

// The loop guard (see SpirvEmitterState::loopGuardLimit) at a branch that may leave a loop: counts the
// evaluation and, past the limit, takes the exit and remembers the block's PC (plus one, 0 = none).
std::uint32_t GuardLoopExit(SpirvEmitterState& state, const BlockInfo& info, std::uint32_t condition, bool exitWhenTrue) {
    const auto visits = state.module.AllocateId();
    state.module.AddFunction(spv::OpLoad, TypeU32(state), visits, state.loopGuardVisits);
    const auto next = EmitBinaryU32(state, spv::OpIAdd, visits, ConstantU32(state, 1u));
    state.module.AddFunction(spv::OpStore, state.loopGuardVisits, next);
    const auto tripped = Binary(state, spv::OpUGreaterThan, TypeBool(state), next, ConstantU32(state, state.loopGuardLimit));
    const auto previous = state.module.AllocateId();
    state.module.AddFunction(spv::OpLoad, TypeU32(state), previous, state.loopGuardPc);
    const auto first = Binary(state, spv::OpLogicalAnd, TypeBool(state), tripped, Binary(state, spv::OpIEqual, TypeBool(state), previous, ConstantU32(state, 0u)));
    const auto pc = state.module.AllocateId();
    state.module.AddFunction(spv::OpSelect, TypeU32(state), pc, first, ConstantU32(state, info.startPc + 1u), previous);
    state.module.AddFunction(spv::OpStore, state.loopGuardPc, pc);
    if (exitWhenTrue) return Binary(state, spv::OpLogicalOr, TypeBool(state), condition, tripped);
    const auto stay = state.module.AllocateId();
    state.module.AddFunction(spv::OpLogicalNot, TypeBool(state), stay, tripped);
    return Binary(state, spv::OpLogicalAnd, TypeBool(state), condition, stay);
}

bool IsLoopMerge(const IrProgram& program, std::uint32_t block) {
    for (const auto& info : program.Metadata().blockInfo) {
        if (info.terminator.loopHeader && info.terminator.mergeBlock == block) return true;
    }
    return false;
}

bool IsContinueTarget(const IrProgram& program, std::uint32_t block) {
    for (const auto& info : program.Metadata().blockInfo) {
        if (info.terminator.loopHeader && info.terminator.continueBlock == block) return true;
    }
    return false;
}

std::uint32_t EmitWaveAny(SpirvEmitterState& state, std::uint32_t predicate) {
    const auto ballot = state.module.AllocateId();
    EmitSubgroupBallot(state, ballot, predicate);
    const auto wave = EmitWaveBallot(state, ballot);
    const auto low = state.module.AllocateId();
    const auto high = state.module.AllocateId();
    const auto result = state.module.AllocateId();
    state.module.AddFunction(spv::OpCompositeExtract, TypeU32(state), low, wave, 0u);
    state.module.AddFunction(spv::OpCompositeExtract, TypeU32(state), high, wave, 1u);
    state.module.AddFunction(spv::OpINotEqual, TypeBool(state), result, EmitBinaryU32(state, spv::OpBitwiseOr, low, high), ConstantU32(state, 0u));
    return result;
}

std::uint32_t EmitWaveMaskBranchCondition(SpirvValueEmitContext& ctx, const BlockInfo& info) {
    auto& state = ctx.state;
    const auto kind = info.terminator.condition;
    if (kind == BranchCondition::ExecNonZero || kind == BranchCondition::VccNonZero) {
        return EmitWaveAny(state, ctx.Def(info.condition));
    }
    const auto clear = state.module.AllocateId();
    const auto result = state.module.AllocateId();
    state.module.AddFunction(spv::OpLogicalNot, TypeBool(state), clear, ctx.Def(info.condition));
    state.module.AddFunction(spv::OpLogicalNot, TypeBool(state), result, EmitWaveAny(state, clear));
    return result;
}

std::uint32_t EmitBranchCondition(SpirvValueEmitContext& ctx, const BlockInfo& info) {
    const auto condition = info.terminator.condition;
    if (!ctx.state.independentLane && ctx.otherHalf == nullptr && IsWaveMaskBranch(condition) && !ctx.state.independentSelectionBlocks.contains(info.id)) {
        return EmitWaveMaskBranchCondition(ctx, info);
    }
    if (ctx.otherHalf == nullptr || condition == BranchCondition::ScalarInstruction || condition == BranchCondition::GotoVariable || condition == BranchCondition::IndirectTarget) {
        return ctx.Def(info.condition);
    }
    auto& state = ctx.state;
    const auto own = ctx.Def(info.condition);
    const auto other = ctx.otherHalf->Def(info.condition);
    if (condition == BranchCondition::ExecZero || condition == BranchCondition::VccZero || condition == BranchCondition::SccZero) {
        const auto clear = Binary(state, spv::OpLogicalOr, TypeBool(state), Unary(state, spv::OpLogicalNot, TypeBool(state), own), Unary(state, spv::OpLogicalNot, TypeBool(state), other));
        return Unary(state, spv::OpLogicalNot, TypeBool(state), EmitWaveAny(state, clear));
    }
    return EmitWaveAny(state, Binary(state, spv::OpLogicalOr, TypeBool(state), own, other));
}

bool WritesGuestState(IrOpcode opcode);

bool EndsProgram(const IrProgram& program, std::uint32_t id) {
    const IrBlock* block = TargetBlock(program, id);
    if (BlockInfoFor(program, block)->terminator.kind != TerminatorKind::Return) return false;
    for (const IrValue* instruction : block->Instructions()) {
        if (instruction->Opcode() == IrOpcode::Barrier || WritesGuestState(instruction->Opcode())) return false;
    }
    return true;
}

bool LeavesAvoiding(const IrProgram& program, std::uint32_t start, std::uint32_t stop, std::uint32_t avoid) {
    std::vector<std::uint32_t> pending{start};
    std::unordered_set<std::uint32_t> visited;
    while (!pending.empty()) {
        const auto id = pending.back();
        pending.pop_back();
        if (id == avoid || !visited.insert(id).second) continue;
        if (id == stop || id == InvalidControlFlowId) return true;
        const Terminator& term = BlockInfoFor(program, TargetBlock(program, id))->terminator;
        if (term.kind != TerminatorKind::Branch && term.kind != TerminatorKind::ConditionalBranch && term.indirectTargets.empty()) return true;
        if (term.kind == TerminatorKind::Branch || term.kind == TerminatorKind::ConditionalBranch) pending.push_back(term.trueBlock);
        if (term.kind == TerminatorKind::ConditionalBranch) pending.push_back(term.falseBlock);
        pending.insert(pending.end(), term.indirectTargets.begin(), term.indirectTargets.end());
    }
    return false;
}

bool EveryPathMeetsBarriersBefore(const IrProgram& program, std::uint32_t start, std::uint32_t stop) {
    std::vector<std::uint32_t> pending{start};
    std::unordered_set<std::uint32_t> visited;
    std::vector<std::uint32_t> barriers;
    while (!pending.empty()) {
        const auto id = pending.back();
        pending.pop_back();
        if (id == stop || id == InvalidControlFlowId || !visited.insert(id).second) continue;
        const IrBlock* block = TargetBlock(program, id);
        const Terminator& term = BlockInfoFor(program, block)->terminator;
        if (term.loopHeader) return false;
        for (const IrValue* instruction : block->Instructions()) {
            if (instruction->Opcode() == IrOpcode::Barrier) {
                barriers.push_back(id);
                break;
            }
        }
        if (term.kind == TerminatorKind::Branch || term.kind == TerminatorKind::ConditionalBranch) pending.push_back(term.trueBlock);
        if (term.kind == TerminatorKind::ConditionalBranch) pending.push_back(term.falseBlock);
        pending.insert(pending.end(), term.indirectTargets.begin(), term.indirectTargets.end());
    }
    if (barriers.empty()) return false;
    return std::none_of(barriers.begin(), barriers.end(), [&](std::uint32_t barrier) { return LeavesAvoiding(program, start, stop, barrier); });
}

bool KeepsEndedWave(const IrProgram& program, const Terminator& term) {
    if (term.kind != TerminatorKind::ConditionalBranch || term.loopHeader || term.mergeBlock == InvalidControlFlowId || term.trueBlock == term.falseBlock) return false;
    const bool trueEnds = term.trueBlock == term.mergeBlock;
    if (trueEnds == (term.falseBlock == term.mergeBlock) || !EndsProgram(program, term.mergeBlock)) return false;
    return EveryPathMeetsBarriersBefore(program, trueEnds ? term.falseBlock : term.trueBlock, term.mergeBlock);
}

void EmitStructuredTerminator(SpirvValueEmitContext& ctx, const IrProgram& program, const BlockInfo& info) {
    auto& state = ctx.state;
    const Terminator& term = info.terminator;
    const auto emitMerge = [&]() {
        if (term.loopHeader) {
            const IrBlock* merge = TargetBlock(program, term.mergeBlock);
            const IrBlock* cont = TargetBlock(program, term.continueBlock);
            if (merge != nullptr && cont != nullptr) {
                state.module.AddFunction(spv::OpLoopMerge, ctx.Label(merge), ctx.Label(cont), spv::LoopControlMaskNone);
            }
        } else if (term.kind == TerminatorKind::ConditionalBranch && term.mergeBlock != InvalidControlFlowId) {
            if (const IrBlock* merge = TargetBlock(program, term.mergeBlock); merge != nullptr) {
                state.module.AddFunction(spv::OpSelectionMerge, ctx.Label(merge), spv::SelectionControlMaskNone);
            }
        }
    };
    switch (term.kind) {
        case TerminatorKind::Branch: {
            const IrBlock* target = TargetBlock(program, term.trueBlock);
            if (target == nullptr) {
                EmitReturnTerminator(ctx);
                return;
            }
            emitMerge();
            state.module.AddFunction(spv::OpBranch, ctx.Label(target));
            return;
        }
        case TerminatorKind::ConditionalBranch: {
            const IrBlock* trueBlock = TargetBlock(program, term.trueBlock);
            const IrBlock* falseBlock = TargetBlock(program, term.falseBlock);
            if (trueBlock == nullptr || falseBlock == nullptr || info.condition == nullptr) {
                EmitReturnTerminator(ctx);
                return;
            }
            if (const IrValue* resolved = info.condition->Resolve(); !resolved->HasImmediate() && !ctx.definitions.Contains(resolved)) {
                const std::string where = resolved->Parent() == nullptr ? std::string("no block") : "block " + std::to_string(resolved->Parent()->Id());
                const std::string message = "branch condition " + std::string(IrOpcodeName(resolved->Opcode())) + " of block " + std::to_string(info.id) + " (defined in " + where + ") was not emitted before the branch";
                ctx.Fail(message.c_str());
            }
            if (ctx.Label(trueBlock) == ctx.Label(falseBlock)) {
                if (term.loopHeader) emitMerge();
                state.module.AddFunction(spv::OpBranch, ctx.Label(trueBlock));
                return;
            }
            auto condition = EmitBranchCondition(ctx, info);
            if (state.loopGuardLimit != 0 && term.trueBlock != term.falseBlock) {
                if (IsLoopMerge(program, term.trueBlock)) condition = GuardLoopExit(state, info, condition, true);
                else if (IsLoopMerge(program, term.falseBlock)) condition = GuardLoopExit(state, info, condition, false);
            }
            static const bool debug = std::getenv("APS5_SRT_DEBUG") != nullptr;
            if (debug) std::fprintf(stderr, "[spirv] block %u branches on %%%u = %s (kind %d)\n", static_cast<unsigned>(info.id), condition, std::string(IrOpcodeName(info.condition->Resolve()->Opcode())).c_str(), static_cast<int>(info.terminator.condition));
            if (state.endedWavesStay && KeepsEndedWave(program, term)) {
                const bool trueEnds = term.trueBlock == term.mergeBlock;
                const auto leaves = trueEnds ? condition : Unary(state, spv::OpLogicalNot, TypeBool(state), condition);
                const auto ended = state.module.AllocateId();
                state.module.AddFunction(spv::OpLoad, TypeBool(state), ended, state.endedWaveVariable);
                state.module.AddFunction(spv::OpStore, state.endedWaveVariable, Binary(state, spv::OpLogicalOr, TypeBool(state), ended, leaves));
                emitMerge();
                state.module.AddFunction(spv::OpBranchConditional, ConstantBool(state, true), ctx.Label(trueEnds ? falseBlock : trueBlock), ctx.Label(trueEnds ? trueBlock : falseBlock));
                return;
            }
            emitMerge();
            state.module.AddFunction(spv::OpBranchConditional, condition, ctx.Label(trueBlock), ctx.Label(falseBlock));
            return;
        }
        default:
            EmitReturnTerminator(ctx);
            return;
    }
}

template<typename TArgument>
decltype(auto) DispatchArgument(SpirvValueEmitContext& ctx, const IrValue& inst, std::size_t index) {
    if constexpr (std::is_same_v<TArgument, const IrValue&>) {
        return inst;
    } else if constexpr (std::is_same_v<TArgument, const IrValue*>) {
        return static_cast<const IrValue*>(inst.Argument(index));
    } else if constexpr (std::is_same_v<TArgument, ScalarReg>) {
        return static_cast<ScalarReg>(inst.Argument(index)->Register().index);
    } else {
        static_assert(std::is_same_v<TArgument, std::uint32_t>);
        return ctx.Def(inst.Argument(index));
    }
}

template<typename TContext, typename TReturn, typename... TArguments>
void Invoke(TReturn (*emit)(TContext&, TArguments...), SpirvValueEmitContext& ctx, const IrValue& inst) {
    static_assert(std::is_same_v<TContext, SpirvValueEmitContext> || std::is_same_v<TContext, SpirvEmitterState>);
    auto& context = [&]() -> TContext& {
        if constexpr (std::is_same_v<TContext, SpirvEmitterState>) {
            return ctx.state;
        } else {
            return ctx;
        }
    }();
    constexpr bool hasInst = (std::is_same_v<TArguments, const IrValue&> || ...);
    [&]<std::size_t... TIndices>(std::index_sequence<TIndices...>) {
        static_assert(((!std::is_same_v<TArguments, const IrValue&> || TIndices == 0) && ...));
        const auto call = [&] {
            return emit(context, DispatchArgument<TArguments>(ctx, inst, TIndices - (hasInst && TIndices != 0 ? 1u : 0u))...);
        };
        if constexpr (std::is_void_v<TReturn>) {
            call();
        } else {
            static_assert(std::is_same_v<TReturn, std::uint32_t>);
            ctx.Define(inst, call());
        }
    }(std::index_sequence_for<TArguments...>{});
}

void EmitDirectInstruction(SpirvValueEmitContext& ctx, const IrValue& inst) {
    switch (inst.Opcode()) {
        case IrOpcode::Identity: return Invoke(EmitIdentity, ctx, inst);
        case IrOpcode::Phi: return Invoke(EmitPhi, ctx, inst);
        case IrOpcode::IAdd32: return Invoke(EmitIAdd32, ctx, inst);
        case IrOpcode::ISub32: return Invoke(EmitISub32, ctx, inst);
        case IrOpcode::IMul32: return Invoke(EmitIMul32, ctx, inst);
        case IrOpcode::Unreachable: return Invoke(EmitUnreachable, ctx, inst);
        case IrOpcode::Barrier: return Invoke(EmitBarrier, ctx, inst);
        case IrOpcode::ReadFirstLane: return Invoke(EmitReadFirstLane, ctx, inst);
        case IrOpcode::ReadLane: return Invoke(EmitReadLane, ctx, inst);
        case IrOpcode::Ballot: return Invoke(EmitBallot, ctx, inst);
        case IrOpcode::Void: return Invoke(EmitVoid, ctx, inst);
        case IrOpcode::Reference: return Invoke(EmitReference, ctx, inst);
        case IrOpcode::ReferenceU32: return Invoke(EmitReferenceU32, ctx, inst);
        case IrOpcode::UnlinkedCall: return Invoke(EmitUnlinkedCall, ctx, inst);
        case IrOpcode::WindowLaneGuard: return Invoke(EmitWindowLaneGuard, ctx, inst);
        case IrOpcode::DescriptorFault: return Invoke(EmitDescriptorFault, ctx, inst);
        case IrOpcode::SplitStateGuard: return Invoke(EmitSplitStateGuard, ctx, inst);
        case IrOpcode::GetUserData: return Invoke(EmitGetUserData, ctx, inst);
        case IrOpcode::GetShaderBase: return Invoke(EmitGetShaderBase, ctx, inst);
        case IrOpcode::ShaderClock: return Invoke(EmitShaderClock, ctx, inst);
        case IrOpcode::RealtimeClock: return Invoke(EmitRealtimeClock, ctx, inst);
        case IrOpcode::MeshDrawParameter: return Invoke(EmitMeshDrawParameter, ctx, inst);
        case IrOpcode::MeshArgument: return Invoke(EmitMeshArgument, ctx, inst);
        case IrOpcode::MeshRestartStart: return Invoke(EmitMeshRestartStart, ctx, inst);
        case IrOpcode::MeshCapturedWord: return Invoke(EmitMeshCapturedWord, ctx, inst);
        case IrOpcode::MeshAllocate: return Invoke(EmitMeshAllocate, ctx, inst);
        case IrOpcode::TessellationBase: return Invoke(EmitTessellationBase, ctx, inst);
        case IrOpcode::GetTessellationAttribute: return Invoke(EmitGetTessellationAttribute, ctx, inst);
        case IrOpcode::SetTessellationAttribute: return Invoke(EmitSetTessellationAttribute, ctx, inst);
        case IrOpcode::GetBuiltin: return Invoke(EmitGetBuiltin, ctx, inst);
        case IrOpcode::GetThreadBitScalarRegister: return Invoke(EmitGetThreadBitScalarRegister, ctx, inst);
        case IrOpcode::SetThreadBitScalarRegister: return Invoke(EmitSetThreadBitScalarRegister, ctx, inst);
        case IrOpcode::GetScalarMaskTag: return Invoke(EmitGetScalarMaskTag, ctx, inst);
        case IrOpcode::SetScalarMaskTag: return Invoke(EmitSetScalarMaskTag, ctx, inst);
        case IrOpcode::GetScalarRegister: return Invoke(EmitGetScalarRegister, ctx, inst);
        case IrOpcode::SetScalarRegister: return Invoke(EmitSetScalarRegister, ctx, inst);
        case IrOpcode::GetVectorRegister: return Invoke(EmitGetVectorRegister, ctx, inst);
        case IrOpcode::SetVectorRegister: return Invoke(EmitSetVectorRegister, ctx, inst);
        case IrOpcode::LoadVectorWindow: return Invoke(EmitLoadVectorWindow, ctx, inst);
        case IrOpcode::StoreVectorWindow: return Invoke(EmitStoreVectorWindow, ctx, inst);
        case IrOpcode::LoadSplitState: return Invoke(EmitLoadSplitState, ctx, inst);
        case IrOpcode::StoreSplitState: return Invoke(EmitStoreSplitState, ctx, inst);
        case IrOpcode::GetGotoVariable: return Invoke(EmitGetGotoVariable, ctx, inst);
        case IrOpcode::SetGotoVariable: return Invoke(EmitSetGotoVariable, ctx, inst);
        case IrOpcode::GetScc: return Invoke(EmitGetScc, ctx, inst);
        case IrOpcode::SetScc: return Invoke(EmitSetScc, ctx, inst);
        case IrOpcode::GetExec: return Invoke(EmitGetExec, ctx, inst);
        case IrOpcode::SetExec: return Invoke(EmitSetExec, ctx, inst);
        case IrOpcode::GetExecLo: return Invoke(EmitGetExecLo, ctx, inst);
        case IrOpcode::SetExecLo: return Invoke(EmitSetExecLo, ctx, inst);
        case IrOpcode::GetExecHi: return Invoke(EmitGetExecHi, ctx, inst);
        case IrOpcode::SetExecHi: return Invoke(EmitSetExecHi, ctx, inst);
        case IrOpcode::GetVcc: return Invoke(EmitGetVcc, ctx, inst);
        case IrOpcode::SetVcc: return Invoke(EmitSetVcc, ctx, inst);
        case IrOpcode::GetVccLo: return Invoke(EmitGetVccLo, ctx, inst);
        case IrOpcode::SetVccLo: return Invoke(EmitSetVccLo, ctx, inst);
        case IrOpcode::GetVccHi: return Invoke(EmitGetVccHi, ctx, inst);
        case IrOpcode::SetVccHi: return Invoke(EmitSetVccHi, ctx, inst);
        case IrOpcode::GetM0: return Invoke(EmitGetM0, ctx, inst);
        case IrOpcode::SetM0: return Invoke(EmitSetM0, ctx, inst);
        case IrOpcode::UndefU1: return Invoke(EmitUndefU1, ctx, inst);
        case IrOpcode::UndefU8: return Invoke(EmitUndefU8, ctx, inst);
        case IrOpcode::UndefU16: return Invoke(EmitUndefU16, ctx, inst);
        case IrOpcode::UndefU32: return Invoke(EmitUndefU32, ctx, inst);
        case IrOpcode::UndefU64: return Invoke(EmitUndefU64, ctx, inst);
        case IrOpcode::BitCastU16F16: return Invoke(EmitBitCastU16F16, ctx, inst);
        case IrOpcode::BitCastF16U16: return Invoke(EmitBitCastF16U16, ctx, inst);
        case IrOpcode::BitCastU32F32: return Invoke(EmitBitCastU32F32, ctx, inst);
        case IrOpcode::BitCastF32U32: return Invoke(EmitBitCastF32U32, ctx, inst);
        case IrOpcode::ConvertU16U32: return Invoke(EmitConvertU16U32, ctx, inst);
        case IrOpcode::ConvertU32U16: return Invoke(EmitConvertU32U16, ctx, inst);
        case IrOpcode::ConvertU8U32: return Invoke(EmitConvertU8U32, ctx, inst);
        case IrOpcode::ConvertU32U8: return Invoke(EmitConvertU32U8, ctx, inst);
        case IrOpcode::ConvertF32F16: return Invoke(EmitConvertF32F16, ctx, inst);
        case IrOpcode::ConvertF16F32: return Invoke(EmitConvertF16F32, ctx, inst);
        case IrOpcode::ConvertS32F32: return Invoke(EmitConvertS32F32, ctx, inst);
        case IrOpcode::ConvertU32F32: return Invoke(EmitConvertU32F32, ctx, inst);
        case IrOpcode::ConvertF32S32: return Invoke(EmitConvertF32S32, ctx, inst);
        case IrOpcode::ConvertF32U32: return Invoke(EmitConvertF32U32, ctx, inst);
        case IrOpcode::CompositeConstructU64: return Invoke(EmitCompositeConstructU64, ctx, inst);
        case IrOpcode::CompositeConstructU32x2: return Invoke(EmitCompositeConstructU32x2, ctx, inst);
        case IrOpcode::CompositeConstructU32x3: return Invoke(EmitCompositeConstructU32x3, ctx, inst);
        case IrOpcode::CompositeConstructF32x2: return Invoke(EmitCompositeConstructF32x2, ctx, inst);
        case IrOpcode::CompositeConstructU32x4: return Invoke(EmitCompositeConstructU32x4, ctx, inst);
        case IrOpcode::CompositeExtractU64: return Invoke(EmitCompositeExtractU64, ctx, inst);
        case IrOpcode::CompositeExtractU32x2: return Invoke(EmitCompositeExtractU32x2, ctx, inst);
        case IrOpcode::CompositeExtractU32x3: return Invoke(EmitCompositeExtractU32x3, ctx, inst);
        case IrOpcode::CompositeExtractU32x4: return Invoke(EmitCompositeExtractU32x4, ctx, inst);
        case IrOpcode::PackHalf2x16: return Invoke(EmitPackHalf2x16Value, ctx, inst);
        case IrOpcode::PackFloat2x16Rtz: return Invoke(EmitPackFloat2x16Rtz, ctx, inst);
        case IrOpcode::FPAdd16x2: return Invoke(EmitFPAdd16x2, ctx, inst);
        case IrOpcode::FPMul16x2: return Invoke(EmitFPMul16x2, ctx, inst);
        case IrOpcode::FPFma16x2: return Invoke(EmitFPFma16x2, ctx, inst);
        case IrOpcode::SplatLowU16x2: return Invoke(EmitSplatLowU16x2, ctx, inst);
        case IrOpcode::IAdd16x2: return Invoke(EmitIAdd16x2, ctx, inst);
        case IrOpcode::ISub16x2: return Invoke(EmitISub16x2, ctx, inst);
        case IrOpcode::IMul16x2: return Invoke(EmitIMul16x2, ctx, inst);
        case IrOpcode::ShiftLeftLogical16x2: return Invoke(EmitShiftLeftLogical16x2, ctx, inst);
        case IrOpcode::ShiftRightLogical16x2: return Invoke(EmitShiftRightLogical16x2, ctx, inst);
        case IrOpcode::ShiftRightArithmetic16x2: return Invoke(EmitShiftRightArithmetic16x2, ctx, inst);
        case IrOpcode::SMin16x2: return Invoke(EmitSMin16x2, ctx, inst);
        case IrOpcode::SMax16x2: return Invoke(EmitSMax16x2, ctx, inst);
        case IrOpcode::UMin16x2: return Invoke(EmitUMin16x2, ctx, inst);
        case IrOpcode::UMax16x2: return Invoke(EmitUMax16x2, ctx, inst);
        case IrOpcode::FPAbs32: return Invoke(EmitFPAbs32, ctx, inst);
        case IrOpcode::FPNeg32: return Invoke(EmitFPNeg32, ctx, inst);
        case IrOpcode::FPSaturate32: return Invoke(EmitFPSaturate32, ctx, inst);
        case IrOpcode::BitFieldInsert: return Invoke(EmitBitFieldInsert, ctx, inst);
        case IrOpcode::BitFieldUExtract: return Invoke(EmitBitFieldUExtract, ctx, inst);
        case IrOpcode::BitFieldSExtract: return Invoke(EmitBitFieldSExtract, ctx, inst);
        case IrOpcode::DppMoveU32: return Invoke(EmitDppMoveU32, ctx, inst);
        case IrOpcode::DppUpdateU32: return Invoke(EmitDppUpdateU32, ctx, inst);
        case IrOpcode::WqmU64: return Invoke(EmitWqmU64, ctx, inst);
        case IrOpcode::SelectU1: return Invoke(EmitSelectU1, ctx, inst);
        case IrOpcode::SelectF32: return Invoke(EmitSelectF32, ctx, inst);
        case IrOpcode::IAdd64: return Invoke(EmitIAdd64, ctx, inst);
        case IrOpcode::IAddCarry32: return Invoke(EmitIAddCarry32, ctx, inst);
        case IrOpcode::ISub64: return Invoke(EmitISub64, ctx, inst);
        case IrOpcode::IMul64: return Invoke(EmitIMul64, ctx, inst);
        case IrOpcode::UDiv32: return Invoke(EmitUDiv32, ctx, inst);
        case IrOpcode::SMulHi: return Invoke(EmitSMulHi, ctx, inst);
        case IrOpcode::UMulHi: return Invoke(EmitUMulHi, ctx, inst);
        case IrOpcode::IAbs32: return Invoke(EmitIAbs32, ctx, inst);
        case IrOpcode::ShiftLeftLogical32: return Invoke(EmitShiftLeftLogical32, ctx, inst);
        case IrOpcode::ShiftLeftLogical64: return Invoke(EmitShiftLeftLogical64, ctx, inst);
        case IrOpcode::ShiftRightLogical32: return Invoke(EmitShiftRightLogical32, ctx, inst);
        case IrOpcode::ShiftRightLogical64: return Invoke(EmitShiftRightLogical64, ctx, inst);
        case IrOpcode::ShiftRightArithmetic32: return Invoke(EmitShiftRightArithmetic32, ctx, inst);
        case IrOpcode::ShiftRightArithmetic64: return Invoke(EmitShiftRightArithmetic64, ctx, inst);
        case IrOpcode::BitwiseAnd32: return Invoke(EmitBitwiseAnd32, ctx, inst);
        case IrOpcode::BitwiseAnd64: return Invoke(EmitBitwiseAnd64, ctx, inst);
        case IrOpcode::BitwiseOr32: return Invoke(EmitBitwiseOr32, ctx, inst);
        case IrOpcode::BitwiseXor32: return Invoke(EmitBitwiseXor32, ctx, inst);
        case IrOpcode::BitwiseNot32: return Invoke(EmitBitwiseNot32, ctx, inst);
        case IrOpcode::BitReverse32: return Invoke(EmitBitReverse32, ctx, inst);
        case IrOpcode::BitCount32: return Invoke(EmitBitCount32, ctx, inst);
        case IrOpcode::BitCount64: return Invoke(EmitBitCount64, ctx, inst);
        case IrOpcode::FindUMsb32: return Invoke(EmitFindUMsb32, ctx, inst);
        case IrOpcode::FindUMsb64: return Invoke(EmitFindUMsb64, ctx, inst);
        case IrOpcode::FindILsb32: return Invoke(EmitFindILsb32, ctx, inst);
        case IrOpcode::SMin32: return Invoke(EmitSMin32, ctx, inst);
        case IrOpcode::UMin32: return Invoke(EmitUMin32, ctx, inst);
        case IrOpcode::SMax32: return Invoke(EmitSMax32, ctx, inst);
        case IrOpcode::UMax32: return Invoke(EmitUMax32, ctx, inst);
        case IrOpcode::SMinTri32: return Invoke(EmitSMinTri32, ctx, inst);
        case IrOpcode::UMinTri32: return Invoke(EmitUMinTri32, ctx, inst);
        case IrOpcode::SMaxTri32: return Invoke(EmitSMaxTri32, ctx, inst);
        case IrOpcode::UMaxTri32: return Invoke(EmitUMaxTri32, ctx, inst);
        case IrOpcode::SMedTri32: return Invoke(EmitSMedTri32, ctx, inst);
        case IrOpcode::UMedTri32: return Invoke(EmitUMedTri32, ctx, inst);
        case IrOpcode::SLessThan32: return Invoke(EmitSLessThan32, ctx, inst);
        case IrOpcode::SLessThan64: return Invoke(EmitSLessThan64, ctx, inst);
        case IrOpcode::ULessThan32: return Invoke(EmitULessThan32, ctx, inst);
        case IrOpcode::ULessThan64: return Invoke(EmitULessThan64, ctx, inst);
        case IrOpcode::IEqual32: return Invoke(EmitIEqual32, ctx, inst);
        case IrOpcode::IEqual64: return Invoke(EmitIEqual64, ctx, inst);
        case IrOpcode::SLessThanEqual32: return Invoke(EmitSLessThanEqual32, ctx, inst);
        case IrOpcode::ULessThanEqual32: return Invoke(EmitULessThanEqual32, ctx, inst);
        case IrOpcode::SGreaterThan32: return Invoke(EmitSGreaterThan32, ctx, inst);
        case IrOpcode::UGreaterThan32: return Invoke(EmitSampleNanQuery, ctx, inst);
        case IrOpcode::UGreaterThan64: return Invoke(EmitUGreaterThan64, ctx, inst);
        case IrOpcode::INotEqual32: return Invoke(EmitINotEqual32, ctx, inst);
        case IrOpcode::INotEqual64: return Invoke(EmitINotEqual64, ctx, inst);
        case IrOpcode::SGreaterThanEqual32: return Invoke(EmitSGreaterThanEqual32, ctx, inst);
        case IrOpcode::UGreaterThanEqual32: return Invoke(EmitUGreaterThanEqual32, ctx, inst);
        case IrOpcode::LogicalOr: return Invoke(EmitLogicalOr, ctx, inst);
        case IrOpcode::LogicalAnd: return Invoke(EmitLogicalAnd, ctx, inst);
        case IrOpcode::LogicalXor: return Invoke(EmitLogicalXor, ctx, inst);
        case IrOpcode::LogicalNot: return Invoke(EmitLogicalNot, ctx, inst);
        case IrOpcode::FPOrdEqual32: return Invoke(EmitFPOrdEqual32, ctx, inst);
        case IrOpcode::FPUnordEqual32: return Invoke(EmitFPUnordEqual32, ctx, inst);
        case IrOpcode::FPOrdNotEqual32: return Invoke(EmitFPOrdNotEqual32, ctx, inst);
        case IrOpcode::FPUnordNotEqual32: return Invoke(EmitFPUnordNotEqual32, ctx, inst);
        case IrOpcode::FPOrdLessThan32: return Invoke(EmitFPOrdLessThan32, ctx, inst);
        case IrOpcode::FPUnordLessThan32: return Invoke(EmitFPUnordLessThan32, ctx, inst);
        case IrOpcode::FPOrdGreaterThan32: return Invoke(EmitFPOrdGreaterThan32, ctx, inst);
        case IrOpcode::FPUnordGreaterThan32: return Invoke(EmitFPUnordGreaterThan32, ctx, inst);
        case IrOpcode::FPOrdLessThanEqual32: return Invoke(EmitFPOrdLessThanEqual32, ctx, inst);
        case IrOpcode::FPUnordLessThanEqual32: return Invoke(EmitFPUnordLessThanEqual32, ctx, inst);
        case IrOpcode::FPOrdGreaterThanEqual32: return Invoke(EmitFPOrdGreaterThanEqual32, ctx, inst);
        case IrOpcode::FPUnordGreaterThanEqual32: return Invoke(EmitFPUnordGreaterThanEqual32, ctx, inst);
        case IrOpcode::FPIsNan32: return Invoke(EmitSampleNanQuery, ctx, inst);
        case IrOpcode::FPCmpClass32: return Invoke(EmitFPCmpClass32, ctx, inst);
        case IrOpcode::FPAdd32: return Invoke(EmitFPAdd32, ctx, inst);
        case IrOpcode::FPSub32: return Invoke(EmitFPSub32, ctx, inst);
        case IrOpcode::FPFma32: return Invoke(EmitFPFma32, ctx, inst);
        case IrOpcode::FPMad32: return Invoke(EmitFPMad32, ctx, inst);
        case IrOpcode::FPMul32: return Invoke(EmitFPMul32, ctx, inst);
        case IrOpcode::FPMin32: return Invoke(EmitFPMin32, ctx, inst);
        case IrOpcode::FPMax32: return Invoke(EmitFPMax32, ctx, inst);
        case IrOpcode::FPMinTri32: return Invoke(EmitFPMinTri32, ctx, inst);
        case IrOpcode::FPMaxTri32: return Invoke(EmitFPMaxTri32, ctx, inst);
        case IrOpcode::FPMedTri32: return Invoke(EmitFPMedTri32, ctx, inst);
        case IrOpcode::FPRecip32: return Invoke(EmitFPRecip32, ctx, inst);
        case IrOpcode::FPRecipIFlag32: return Invoke(EmitFPRecipIFlag32, ctx, inst);
        case IrOpcode::FPRecipSqrt32: return Invoke(EmitFPRecipSqrt32, ctx, inst);
        case IrOpcode::FPSqrt: return Invoke(EmitFPSqrt, ctx, inst);
        case IrOpcode::FPSin: return Invoke(EmitFPSin, ctx, inst);
        case IrOpcode::FPCos: return Invoke(EmitFPCos, ctx, inst);
        case IrOpcode::FPExp2: return Invoke(EmitFPExp2, ctx, inst);
        case IrOpcode::FPLog2: return Invoke(EmitFPLog2, ctx, inst);
        case IrOpcode::FPRoundEven32: return Invoke(EmitFPRoundEven32, ctx, inst);
        case IrOpcode::FPFloor32: return Invoke(EmitFPFloor32, ctx, inst);
        case IrOpcode::FPCeil32: return Invoke(EmitFPCeil32, ctx, inst);
        case IrOpcode::FPTrunc32: return Invoke(EmitFPTrunc32, ctx, inst);
        case IrOpcode::FPFract32: return Invoke(EmitFPFract32, ctx, inst);
        case IrOpcode::FPAdd64: return Invoke(EmitFPAdd64, ctx, inst);
        case IrOpcode::FPMul64: return Invoke(EmitFPMul64, ctx, inst);
        case IrOpcode::FPAddRound64: return Invoke(EmitFPAddRound64, ctx, inst);
        case IrOpcode::FPMulRound64: return Invoke(EmitFPMulRound64, ctx, inst);
        case IrOpcode::FPFma64: return Invoke(EmitFPFma64, ctx, inst);
        case IrOpcode::FPFmaRound64: return Invoke(EmitFPFmaRound64, ctx, inst);
        case IrOpcode::FPFmaScaleRound64: return Invoke(EmitFPFmaScaleRound64, ctx, inst);
        case IrOpcode::FPFmaScale64: return Invoke(EmitFPFmaScale64, ctx, inst);
        case IrOpcode::FPFmaScale32: return Invoke(EmitFPFmaScale32, ctx, inst);
        case IrOpcode::FPMin64: return Invoke(EmitFPMin64, ctx, inst);
        case IrOpcode::FPMax64: return Invoke(EmitFPMax64, ctx, inst);
        case IrOpcode::FPSaturate64: return Invoke(EmitFPSaturate64, ctx, inst);
        case IrOpcode::FPLdexp64: return Invoke(EmitFPLdexp64, ctx, inst);
        case IrOpcode::FPRoundEven64: return Invoke(EmitFPRoundEven64, ctx, inst);
        case IrOpcode::FPFloor64: return Invoke(EmitFPFloor64, ctx, inst);
        case IrOpcode::FPCeil64: return Invoke(EmitFPCeil64, ctx, inst);
        case IrOpcode::FPTrunc64: return Invoke(EmitFPTrunc64, ctx, inst);
        case IrOpcode::FPFract64: return Invoke(EmitFPFract64, ctx, inst);
        case IrOpcode::FPFrexpMant64: return Invoke(EmitFPFrexpMant64, ctx, inst);
        case IrOpcode::FPFrexpExp64: return Invoke(EmitFPFrexpExp64, ctx, inst);
        case IrOpcode::FPRcp64: return Invoke(EmitFPRcp64, ctx, inst);
        case IrOpcode::FPRsq64: return Invoke(EmitFPRsq64, ctx, inst);
        case IrOpcode::FPSqrt64: return Invoke(EmitFPSqrt64, ctx, inst);
        case IrOpcode::FPTrigPreop64: return Invoke(EmitFPTrigPreop64, ctx, inst);
        case IrOpcode::FPDot2F32F16: return Invoke(EmitFPDot2F32F16, ctx, inst);
        case IrOpcode::FPInterpolateF32: return Invoke(EmitFPInterpolateF32, ctx, inst);
        case IrOpcode::FPInterpolateF16: return Invoke(EmitFPInterpolateF16, ctx, inst);
        case IrOpcode::ConvertF32F64: return Invoke(EmitConvertF32F64, ctx, inst);
        case IrOpcode::ConvertF64F32: return Invoke(EmitConvertF64F32, ctx, inst);
        case IrOpcode::ConvertF64S32: return Invoke(EmitConvertF64S32, ctx, inst);
        case IrOpcode::ConvertF64U32: return Invoke(EmitConvertF64U32, ctx, inst);
        case IrOpcode::ConvertS32F64: return Invoke(EmitConvertS32F64, ctx, inst);
        case IrOpcode::ConvertU32F64: return Invoke(EmitConvertU32F64, ctx, inst);
        case IrOpcode::LaneId: return Invoke(EmitLaneId, ctx, inst);
        case IrOpcode::WriteLane: return Invoke(EmitWriteLane, ctx, inst);
        case IrOpcode::Permlane16U32: return Invoke(EmitPermlane16U32, ctx, inst);
        case IrOpcode::BpermuteU32: return Invoke(EmitBpermuteU32, ctx, inst);
        case IrOpcode::PermuteU32: return Invoke(EmitPermuteU32, ctx, inst);
        case IrOpcode::HalfSwapU32: return Invoke(EmitHalfSwapU32, ctx, inst);
        case IrOpcode::GetSrtResource: return Invoke(EmitGetSrtResource, ctx, inst);
        case IrOpcode::GetBufferResource: return Invoke(EmitGetBufferResource, ctx, inst);
        case IrOpcode::GetAddressResource: return Invoke(EmitGetAddressResource, ctx, inst);
        case IrOpcode::GetScratchResource: return Invoke(EmitGetScratchResource, ctx, inst);
        case IrOpcode::GetImageResource: return Invoke(EmitGetImageResource, ctx, inst);
        case IrOpcode::GetSamplerResource: return Invoke(EmitGetSamplerResource, ctx, inst);
        case IrOpcode::MakeImageAddress: return Invoke(EmitMakeImageAddress, ctx, inst);
        case IrOpcode::ReadConst: return Invoke(EmitReadConst, ctx, inst);
        case IrOpcode::ReadConstBuffer: return Invoke(EmitReadConstBuffer, ctx, inst);
        case IrOpcode::LoadAddressU8: return Invoke(EmitLoadAddressU8, ctx, inst);
        case IrOpcode::LoadAddressU16: return Invoke(EmitLoadAddressU16, ctx, inst);
        case IrOpcode::LoadAddressU32: return Invoke(EmitLoadAddressU32, ctx, inst);
        case IrOpcode::LoadAddressU32x2: return Invoke(EmitLoadAddressU32x2, ctx, inst);
        case IrOpcode::LoadAddressU32x3: return Invoke(EmitLoadAddressU32x3, ctx, inst);
        case IrOpcode::LoadAddressU32x4: return Invoke(EmitLoadAddressU32x4, ctx, inst);
        case IrOpcode::StoreAddressU8: return Invoke(EmitStoreAddressU8, ctx, inst);
        case IrOpcode::StoreAddressU16: return Invoke(EmitStoreAddressU16, ctx, inst);
        case IrOpcode::StoreAddressU32: return Invoke(EmitStoreAddressU32, ctx, inst);
        case IrOpcode::StoreAddressU32x2: return Invoke(EmitStoreAddressU32x2, ctx, inst);
        case IrOpcode::StoreAddressU32x3: return Invoke(EmitStoreAddressU32x3, ctx, inst);
        case IrOpcode::StoreAddressU32x4: return Invoke(EmitStoreAddressU32x4, ctx, inst);
        case IrOpcode::AddressAtomicSwap32: return Invoke(EmitAddressAtomic, ctx, inst);
        case IrOpcode::AddressAtomicCmpSwap32: return Invoke(EmitAddressAtomic, ctx, inst);
        case IrOpcode::AddressAtomicIAdd32: return Invoke(EmitAddressAtomic, ctx, inst);
        case IrOpcode::AddressAtomicISub32: return Invoke(EmitAddressAtomic, ctx, inst);
        case IrOpcode::AddressAtomicSMin32: return Invoke(EmitAddressAtomic, ctx, inst);
        case IrOpcode::AddressAtomicUMin32: return Invoke(EmitAddressAtomic, ctx, inst);
        case IrOpcode::AddressAtomicSMax32: return Invoke(EmitAddressAtomic, ctx, inst);
        case IrOpcode::AddressAtomicUMax32: return Invoke(EmitAddressAtomic, ctx, inst);
        case IrOpcode::AddressAtomicAnd32: return Invoke(EmitAddressAtomic, ctx, inst);
        case IrOpcode::AddressAtomicOr32: return Invoke(EmitAddressAtomic, ctx, inst);
        case IrOpcode::AddressAtomicXor32: return Invoke(EmitAddressAtomic, ctx, inst);
        case IrOpcode::AddressAtomicInc32: return Invoke(EmitAddressAtomic, ctx, inst);
        case IrOpcode::AddressAtomicDec32: return Invoke(EmitAddressAtomic, ctx, inst);
        case IrOpcode::AddressAtomicUSubSat32: return Invoke(EmitAddressAtomic, ctx, inst);
        case IrOpcode::AddressAtomicSwap64: return Invoke(EmitAddressAtomic, ctx, inst);
        case IrOpcode::AddressAtomicCmpSwap64: return Invoke(EmitAddressAtomic, ctx, inst);
        case IrOpcode::AddressAtomicIAdd64: return Invoke(EmitAddressAtomic, ctx, inst);
        case IrOpcode::AddressAtomicISub64: return Invoke(EmitAddressAtomic, ctx, inst);
        case IrOpcode::AddressAtomicSMin64: return Invoke(EmitAddressAtomic, ctx, inst);
        case IrOpcode::AddressAtomicUMin64: return Invoke(EmitAddressAtomic, ctx, inst);
        case IrOpcode::AddressAtomicSMax64: return Invoke(EmitAddressAtomic, ctx, inst);
        case IrOpcode::AddressAtomicUMax64: return Invoke(EmitAddressAtomic, ctx, inst);
        case IrOpcode::AddressAtomicAnd64: return Invoke(EmitAddressAtomic, ctx, inst);
        case IrOpcode::AddressAtomicOr64: return Invoke(EmitAddressAtomic, ctx, inst);
        case IrOpcode::AddressAtomicXor64: return Invoke(EmitAddressAtomic, ctx, inst);
        case IrOpcode::AddressAtomicFCmpSwap32: return Invoke(EmitAddressAtomic, ctx, inst);
        case IrOpcode::AddressAtomicFMin32: return Invoke(EmitAddressAtomic, ctx, inst);
        case IrOpcode::AddressAtomicFMax32: return Invoke(EmitAddressAtomic, ctx, inst);
        case IrOpcode::AddressAtomicFCmpSwap64: return Invoke(EmitAddressAtomic, ctx, inst);
        case IrOpcode::AddressAtomicFMin64: return Invoke(EmitAddressAtomic, ctx, inst);
        case IrOpcode::AddressAtomicFMax64: return Invoke(EmitAddressAtomic, ctx, inst);
        case IrOpcode::AddressAtomicInc64: return Invoke(EmitAddressAtomic, ctx, inst);
        case IrOpcode::AddressAtomicDec64: return Invoke(EmitAddressAtomic, ctx, inst);
        case IrOpcode::LoadBufferU8: return Invoke(EmitLoadBufferU8, ctx, inst);
        case IrOpcode::LoadBufferU16: return Invoke(EmitLoadBufferU16, ctx, inst);
        case IrOpcode::LoadBufferU32: return Invoke(EmitLoadBufferU32, ctx, inst);
        case IrOpcode::LoadBufferU32x2: return Invoke(EmitLoadBufferU32x2, ctx, inst);
        case IrOpcode::LoadBufferU32x3: return Invoke(EmitLoadBufferU32x3, ctx, inst);
        case IrOpcode::LoadBufferU32x4: return Invoke(EmitLoadBufferU32x4, ctx, inst);
        case IrOpcode::StoreBufferU8: return Invoke(EmitStoreBufferU8, ctx, inst);
        case IrOpcode::StoreBufferU16: return Invoke(EmitStoreBufferU16, ctx, inst);
        case IrOpcode::StoreBufferU32: return Invoke(EmitStoreBufferU32, ctx, inst);
        case IrOpcode::StoreBufferU32x2: return Invoke(EmitStoreBufferU32x2, ctx, inst);
        case IrOpcode::StoreBufferU32x3: return Invoke(EmitStoreBufferU32x3, ctx, inst);
        case IrOpcode::StoreBufferU32x4: return Invoke(EmitStoreBufferU32x4, ctx, inst);
        case IrOpcode::BufferAtomicSwap32: return Invoke(EmitBufferAtomicSwap32, ctx, inst);
        case IrOpcode::BufferAtomicCmpSwap32: return Invoke(EmitBufferAtomicCmpSwap32, ctx, inst);
        case IrOpcode::BufferAtomicSwap64: return Invoke(EmitBufferAtomicSwap64, ctx, inst);
        case IrOpcode::BufferAtomicIAdd32: return Invoke(EmitBufferAtomicIAdd32, ctx, inst);
        case IrOpcode::BufferAtomicISub32: return Invoke(EmitBufferAtomicISub32, ctx, inst);
        case IrOpcode::BufferAtomicSMin32: return Invoke(EmitBufferAtomicSMin32, ctx, inst);
        case IrOpcode::BufferAtomicUMin32: return Invoke(EmitBufferAtomicUMin32, ctx, inst);
        case IrOpcode::BufferAtomicSMax32: return Invoke(EmitBufferAtomicSMax32, ctx, inst);
        case IrOpcode::BufferAtomicUMax32: return Invoke(EmitBufferAtomicUMax32, ctx, inst);
        case IrOpcode::BufferAtomicAnd32: return Invoke(EmitBufferAtomicAnd32, ctx, inst);
        case IrOpcode::BufferAtomicOr32: return Invoke(EmitBufferAtomicOr32, ctx, inst);
        case IrOpcode::BufferAtomicOr64: return Invoke(EmitBufferAtomicOr64, ctx, inst);
        case IrOpcode::BufferAtomicInc32: return Invoke(EmitBufferAtomicInc32, ctx, inst);
        case IrOpcode::BufferAtomicDec32: return Invoke(EmitBufferAtomicDec32, ctx, inst);
        case IrOpcode::BufferAtomicUSubSat32: return Invoke(EmitBufferAtomicUSubSat32, ctx, inst);
        case IrOpcode::BufferAtomicIAdd64: return Invoke(EmitBufferAtomicIAdd64, ctx, inst);
        case IrOpcode::BufferAtomicISub64: return Invoke(EmitBufferAtomicISub64, ctx, inst);
        case IrOpcode::BufferAtomicSMin64: return Invoke(EmitBufferAtomicSMin64, ctx, inst);
        case IrOpcode::BufferAtomicUMin64: return Invoke(EmitBufferAtomicUMin64, ctx, inst);
        case IrOpcode::BufferAtomicSMax64: return Invoke(EmitBufferAtomicSMax64, ctx, inst);
        case IrOpcode::BufferAtomicUMax64: return Invoke(EmitBufferAtomicUMax64, ctx, inst);
        case IrOpcode::BufferAtomicAnd64: return Invoke(EmitBufferAtomicAnd64, ctx, inst);
        case IrOpcode::BufferAtomicXor64: return Invoke(EmitBufferAtomicXor64, ctx, inst);
        case IrOpcode::BufferAtomicCmpSwap64: return Invoke(EmitBufferAtomicCmpSwap64, ctx, inst);
        case IrOpcode::BufferAtomicFCmpSwap32: return Invoke(EmitBufferAtomicFCmpSwap32, ctx, inst);
        case IrOpcode::BufferAtomicFCmpSwap64: return Invoke(EmitBufferAtomicFCmpSwap64, ctx, inst);
        case IrOpcode::BufferAtomicFMin64: return Invoke(EmitBufferAtomicFMin64, ctx, inst);
        case IrOpcode::BufferAtomicFMax64: return Invoke(EmitBufferAtomicFMax64, ctx, inst);
        case IrOpcode::BufferAtomicInc64: return Invoke(EmitBufferAtomicInc64, ctx, inst);
        case IrOpcode::BufferAtomicDec64: return Invoke(EmitBufferAtomicDec64, ctx, inst);
        case IrOpcode::BufferAtomicXor32: return Invoke(EmitBufferAtomicXor32, ctx, inst);
        case IrOpcode::BufferAtomicFMin32: return Invoke(EmitBufferAtomicFMin32, ctx, inst);
        case IrOpcode::BufferAtomicFMax32: return Invoke(EmitBufferAtomicFMax32, ctx, inst);
        case IrOpcode::LoadSharedU8: return Invoke(EmitLoadSharedU8, ctx, inst);
        case IrOpcode::LoadSharedU16: return Invoke(EmitLoadSharedU16, ctx, inst);
        case IrOpcode::LoadSharedU32: return Invoke(EmitLoadSharedU32, ctx, inst);
        case IrOpcode::LoadSharedU32x2: return Invoke(EmitLoadSharedU32x2, ctx, inst);
        case IrOpcode::LoadSharedU32x3: return Invoke(EmitLoadSharedU32x3, ctx, inst);
        case IrOpcode::LoadSharedU32x4: return Invoke(EmitLoadSharedU32x4, ctx, inst);
        case IrOpcode::WriteSharedU8: return Invoke(EmitWriteSharedU8, ctx, inst);
        case IrOpcode::WriteSharedU16: return Invoke(EmitWriteSharedU16, ctx, inst);
        case IrOpcode::WriteSharedU32: return Invoke(EmitWriteSharedU32, ctx, inst);
        case IrOpcode::WriteSharedU32x2: return Invoke(EmitWriteSharedU32x2, ctx, inst);
        case IrOpcode::WriteSharedU32x3: return Invoke(EmitWriteSharedU32x3, ctx, inst);
        case IrOpcode::WriteSharedU32x4: return Invoke(EmitWriteSharedU32x4, ctx, inst);
        case IrOpcode::SharedAtomicFMin32: return Invoke(EmitSharedAtomicFMin32, ctx, inst);
        case IrOpcode::SharedAtomicFMax32: return Invoke(EmitSharedAtomicFMax32, ctx, inst);
        case IrOpcode::SharedAtomicSwap32: return Invoke(EmitSharedAtomicSwap32, ctx, inst);
        case IrOpcode::SharedAtomicIAdd32: return Invoke(EmitSharedAtomicIAdd32, ctx, inst);
        case IrOpcode::SharedAtomicISub32: return Invoke(EmitSharedAtomicISub32, ctx, inst);
        case IrOpcode::SharedAtomicInc32: return Invoke(EmitSharedAtomicInc32, ctx, inst);
        case IrOpcode::SharedAtomicDec32: return Invoke(EmitSharedAtomicDec32, ctx, inst);
        case IrOpcode::SharedAtomicSMin32: return Invoke(EmitSharedAtomicSMin32, ctx, inst);
        case IrOpcode::SharedAtomicUMin32: return Invoke(EmitSharedAtomicUMin32, ctx, inst);
        case IrOpcode::SharedAtomicSMax32: return Invoke(EmitSharedAtomicSMax32, ctx, inst);
        case IrOpcode::SharedAtomicUMax32: return Invoke(EmitSharedAtomicUMax32, ctx, inst);
        case IrOpcode::SharedAtomicAnd32: return Invoke(EmitSharedAtomicAnd32, ctx, inst);
        case IrOpcode::SharedAtomicOr32: return Invoke(EmitSharedAtomicOr32, ctx, inst);
        case IrOpcode::SharedAtomicXor32: return Invoke(EmitSharedAtomicXor32, ctx, inst);
        case IrOpcode::SharedAtomicRsub32: return Invoke(EmitSharedAtomicRsub32, ctx, inst);
        case IrOpcode::SharedAtomicFAdd32: return Invoke(EmitSharedAtomicFAdd32, ctx, inst);
        case IrOpcode::SharedAtomicCmpst32: return Invoke(EmitSharedAtomicCmpst32, ctx, inst);
        case IrOpcode::SharedAtomicCmpstF32: return Invoke(EmitSharedAtomicCmpstF32, ctx, inst);
        case IrOpcode::SharedAtomicMskor32: return Invoke(EmitSharedAtomicMskor32, ctx, inst);
        case IrOpcode::SharedAtomicWrap32: return Invoke(EmitSharedAtomicWrap32, ctx, inst);
        case IrOpcode::SharedAtomicSwap64: return Invoke(EmitSharedAtomicSwap64, ctx, inst);
        case IrOpcode::SharedAtomicIAdd64: return Invoke(EmitSharedAtomicIAdd64, ctx, inst);
        case IrOpcode::SharedAtomicISub64: return Invoke(EmitSharedAtomicISub64, ctx, inst);
        case IrOpcode::SharedAtomicRsub64: return Invoke(EmitSharedAtomicRsub64, ctx, inst);
        case IrOpcode::SharedAtomicInc64: return Invoke(EmitSharedAtomicInc64, ctx, inst);
        case IrOpcode::SharedAtomicDec64: return Invoke(EmitSharedAtomicDec64, ctx, inst);
        case IrOpcode::SharedAtomicSMin64: return Invoke(EmitSharedAtomicSMin64, ctx, inst);
        case IrOpcode::SharedAtomicUMin64: return Invoke(EmitSharedAtomicUMin64, ctx, inst);
        case IrOpcode::SharedAtomicSMax64: return Invoke(EmitSharedAtomicSMax64, ctx, inst);
        case IrOpcode::SharedAtomicUMax64: return Invoke(EmitSharedAtomicUMax64, ctx, inst);
        case IrOpcode::SharedAtomicAnd64: return Invoke(EmitSharedAtomicAnd64, ctx, inst);
        case IrOpcode::SharedAtomicOr64: return Invoke(EmitSharedAtomicOr64, ctx, inst);
        case IrOpcode::SharedAtomicXor64: return Invoke(EmitSharedAtomicXor64, ctx, inst);
        case IrOpcode::SharedAtomicFMin64: return Invoke(EmitSharedAtomicFMin64, ctx, inst);
        case IrOpcode::SharedAtomicFMax64: return Invoke(EmitSharedAtomicFMax64, ctx, inst);
        case IrOpcode::SharedAtomicCmpst64: return Invoke(EmitSharedAtomicCmpst64, ctx, inst);
        case IrOpcode::SharedAtomicCmpstF64: return Invoke(EmitSharedAtomicCmpstF64, ctx, inst);
        case IrOpcode::SharedAtomicMskor64: return Invoke(EmitSharedAtomicMskor64, ctx, inst);
        case IrOpcode::DataAppend: return Invoke(EmitDataAppend, ctx, inst);
        case IrOpcode::DataConsume: return Invoke(EmitDataConsume, ctx, inst);
        case IrOpcode::DataOrderedCount: return Invoke(EmitDataOrderedCount, ctx, inst);
        case IrOpcode::DataOrderedSwap: return Invoke(EmitDataOrderedSwap, ctx, inst);
        case IrOpcode::SwizzleU32: return Invoke(EmitSwizzleU32, ctx, inst);
        case IrOpcode::ImageQueryDimensions: return Invoke(EmitImageQueryDimensions, ctx, inst);
        case IrOpcode::ImageQueryLod: return Invoke(EmitImageQueryLod, ctx, inst);
        case IrOpcode::ImageRead: return Invoke(EmitImageRead, ctx, inst);
        case IrOpcode::ImageBvhIntersectRay: return Invoke(EmitImageBvhIntersectRay, ctx, inst);
        case IrOpcode::NanPropagateF32: return Invoke(EmitNanPropagateF32, ctx, inst);
        case IrOpcode::ImageWrite: return Invoke(EmitImageWrite, ctx, inst);
        case IrOpcode::ImageSampleRaw: return Invoke(EmitImageSampleRaw, ctx, inst);
        case IrOpcode::ImageGatherRaw: return Invoke(EmitImageGatherRaw, ctx, inst);
        case IrOpcode::ImageAtomicSwap32: return Invoke(EmitImageAtomicSwap32, ctx, inst);
        case IrOpcode::ImageAtomicIAdd32: return Invoke(EmitImageAtomicIAdd32, ctx, inst);
        case IrOpcode::ImageAtomicUMin32: return Invoke(EmitImageAtomicUMin32, ctx, inst);
        case IrOpcode::ImageAtomicUMax32: return Invoke(EmitImageAtomicUMax32, ctx, inst);
        case IrOpcode::ImageAtomicAnd32: return Invoke(EmitImageAtomicAnd32, ctx, inst);
        case IrOpcode::ImageAtomicOr32: return Invoke(EmitImageAtomicOr32, ctx, inst);
        case IrOpcode::ImageAtomicXor32: return Invoke(EmitImageAtomicXor32, ctx, inst);
        case IrOpcode::ImageAtomicCmpSwap32: return Invoke(EmitImageAtomicCmpSwap32, ctx, inst);
        case IrOpcode::ImageAtomicISub32: return Invoke(EmitImageAtomicISub32, ctx, inst);
        case IrOpcode::ImageAtomicSMin32: return Invoke(EmitImageAtomicSMin32, ctx, inst);
        case IrOpcode::ImageAtomicSMax32: return Invoke(EmitImageAtomicSMax32, ctx, inst);
        case IrOpcode::ImageAtomicInc32: return Invoke(EmitImageAtomicInc32, ctx, inst);
        case IrOpcode::ImageAtomicDec32: return Invoke(EmitImageAtomicDec32, ctx, inst);
        case IrOpcode::ImageAtomicFCmpSwap32: return Invoke(EmitImageAtomicFCmpSwap32, ctx, inst);
        case IrOpcode::ImageAtomicFMin32: return Invoke(EmitImageAtomicFMin32, ctx, inst);
        case IrOpcode::ImageAtomicFMax32: return Invoke(EmitImageAtomicFMax32, ctx, inst);
        case IrOpcode::ImageAtomicSwap64: return Invoke(EmitImageAtomicSwap64, ctx, inst);
        case IrOpcode::ImageAtomicIAdd64: return Invoke(EmitImageAtomicIAdd64, ctx, inst);
        case IrOpcode::ImageAtomicISub64: return Invoke(EmitImageAtomicISub64, ctx, inst);
        case IrOpcode::ImageAtomicUMin64: return Invoke(EmitImageAtomicUMin64, ctx, inst);
        case IrOpcode::ImageAtomicUMax64: return Invoke(EmitImageAtomicUMax64, ctx, inst);
        case IrOpcode::ImageAtomicSMin64: return Invoke(EmitImageAtomicSMin64, ctx, inst);
        case IrOpcode::ImageAtomicSMax64: return Invoke(EmitImageAtomicSMax64, ctx, inst);
        case IrOpcode::ImageAtomicAnd64: return Invoke(EmitImageAtomicAnd64, ctx, inst);
        case IrOpcode::ImageAtomicOr64: return Invoke(EmitImageAtomicOr64, ctx, inst);
        case IrOpcode::ImageAtomicXor64: return Invoke(EmitImageAtomicXor64, ctx, inst);
        case IrOpcode::ImageAtomicInc64: return Invoke(EmitImageAtomicInc64, ctx, inst);
        case IrOpcode::ImageAtomicDec64: return Invoke(EmitImageAtomicDec64, ctx, inst);
        case IrOpcode::ImageAtomicCmpSwap64: return Invoke(EmitImageAtomicCmpSwap64, ctx, inst);
        case IrOpcode::GetAttribute: return Invoke(EmitGetAttribute, ctx, inst);
        case IrOpcode::GetInterpolationParameter: return Invoke(EmitGetInterpolationParameter, ctx, inst);
        case IrOpcode::GetInterpolationParameterF16: return Invoke(EmitGetInterpolationParameterF16, ctx, inst);
        case IrOpcode::SetAttribute: return Invoke(EmitSetAttribute, ctx, inst);
        case IrOpcode::ControlNop: return Invoke(EmitControlNop, ctx, inst);
        case IrOpcode::Waitcnt: return Invoke(EmitWaitcnt, ctx, inst);
        case IrOpcode::Sendmsg: return Invoke(EmitSendmsg, ctx, inst);
        case IrOpcode::TtraceData: return Invoke(EmitTtraceData, ctx, inst);
        case IrOpcode::InstPrefetch: return Invoke(EmitInstPrefetch, ctx, inst);
        case IrOpcode::SelectU32: return Invoke(EmitSelectU32, ctx, inst);
        default: ctx.Fail(inst, "has no direct SPIR-V emitter");
    }
}

void EmitStructuredInstruction(SpirvValueEmitContext& ctx, StructuredFunctionState& functionState, const IrValue& inst) {
    if (inst.Opcode() == IrOpcode::Phi) {
        const auto type = TypeId(ctx.state, inst.Type());
        if (type == 0 || inst.ArgumentCount() == 0) {
            ctx.Fail(inst, "has no native SPIR-V representation");
        }
        for (std::size_t index = 0; index < inst.ArgumentCount(); index++) {
            const IrBlock* predecessor = inst.PhiBlock(index);
            if (predecessor == nullptr || !ctx.state.labels.contains(predecessor)) {
                ctx.Fail(inst, "has a predecessor outside the structured function");
            }
        }
        functionState.deferredPhis.push_back({ctx.state.module.AddDeferredPhi(type, ctx.Result(inst), inst.ArgumentCount()), &inst, ctx.half});
        return;
    }
    EmitDirectInstruction(ctx, inst);
}

bool WritesGuestState(IrOpcode opcode) {
    if (opcode == IrOpcode::SetAttribute || opcode == IrOpcode::SetTessellationAttribute || opcode == IrOpcode::EmitVertex) return true;
    const auto shared = SharedAccessOf(opcode);
    const auto buffer = BufferAccessOf(opcode);
    const auto address = AddressOpcodeInfoOf(opcode).access;
    const auto image = ImageOpcodeInfoOf(opcode).access;
    return (shared != SharedAccess::None && shared != SharedAccess::Read) || buffer == BufferAccess::Write || buffer == BufferAccess::Atomic || address == AddressAccess::Write || address == AddressAccess::Atomic || image == ImageAccess::Write || image == ImageAccess::Atomic;
}

void EmitUnlessInvocationFaulted(SpirvValueEmitContext& ctx, StructuredFunctionState& functionState, const IrValue& inst) {
    auto& state = ctx.state;
    const bool returnsValue = inst.Type() != IrType::Void;
    const auto result = returnsValue ? ctx.Result(inst) : 0u;
    ctx.definitions.Erase(&inst);
    auto faulted = state.bdaFaultMasksWrites ? BdaInvocationFaulted(state) : 0u;
    if (state.endedWavesStay) {
        const auto ended = state.module.AllocateId();
        state.module.AddFunction(spv::OpLoad, TypeBool(state), ended, state.endedWaveVariable);
        faulted = faulted == 0u ? ended : Binary(state, spv::OpLogicalOr, TypeBool(state), faulted, ended);
    }
    const auto body = state.module.AllocateId();
    const auto skip = state.module.AllocateId();
    const auto merge = state.module.AllocateId();
    state.module.AddFunction(spv::OpSelectionMerge, merge, spv::SelectionControlMaskNone);
    state.module.AddFunction(spv::OpBranchConditional, faulted, skip, body);
    EmitLabel(state, body);
    EmitStructuredInstruction(ctx, functionState, inst);
    const auto value = returnsValue ? ctx.Def(&inst) : 0u;
    const auto exit = state.currentLabel;
    state.module.AddFunction(spv::OpBranch, merge);
    EmitLabel(state, skip);
    state.module.AddFunction(spv::OpBranch, merge);
    EmitLabel(state, merge);
    if (!returnsValue) return;
    ctx.definitions.Erase(&inst);
    const auto type = TypeId(state, inst.Type());
    state.module.AddFunction(spv::OpPhi, type, result, value, exit, state.module.Constant(spv::OpConstantNull, type), skip);
    ctx.definitions.Emplace(&inst, result);
}

const IrValue* RegionNanCondition(const IrValue* test) {
    std::vector<const IrValue*> pending{test};
    std::unordered_set<const IrValue*> visited;
    while (!pending.empty()) {
        test = pending.back()->Resolve();
        pending.pop_back();
        if (!visited.insert(test).second) continue;
        if (test->Flags<std::uint64_t>() != 0u) continue;
        if (test->Opcode() == IrOpcode::LogicalAnd) {
            for (std::size_t index = test->ArgumentCount(); index > 0u; --index) pending.push_back(test->Argument(index - 1u));
            continue;
        }
        if (test->Opcode() != IrOpcode::UGreaterThan32) continue;
        const auto* limit = test->Argument(1)->Resolve();
        if (!limit->HasImmediate() || limit->ImmediateU32() != 0x7f800000u) continue;
        const auto* magnitude = test->Argument(0)->Resolve();
        if (magnitude->Opcode() != IrOpcode::BitwiseAnd32 || magnitude->Flags<std::uint64_t>() != 0u) continue;
        for (std::size_t index = 0u; index < 2u; ++index) {
            const auto* mask = magnitude->Argument(index)->Resolve();
            if (mask->HasImmediate() && mask->ImmediateU32() == 0x7fffffffu) return magnitude->Argument(1u - index)->Resolve();
        }
    }
    return nullptr;
}

const IrValue* RegionNanSource(const IrValue* select) {
    if (select->Opcode() != IrOpcode::SelectU32 && select->Opcode() != IrOpcode::SelectF32) return nullptr;
    return select->Flags<std::uint64_t>() == 0u ? RegionNanCondition(select->Argument(0)) : nullptr;
}

bool RegionArithmetic(const IrValue* inst) {
    if (inst->Flags<std::uint64_t>() != 0u) return false;
    switch (inst->Opcode()) {
        case IrOpcode::BitCastU32F32:
        case IrOpcode::BitCastF32U32:
        case IrOpcode::BitwiseAnd32:
        case IrOpcode::BitwiseOr32:
        case IrOpcode::BitwiseXor32:
        case IrOpcode::IEqual32:
        case IrOpcode::INotEqual32:
        case IrOpcode::ULessThan32:
        case IrOpcode::UGreaterThan32:
        case IrOpcode::LogicalNot:
        case IrOpcode::LogicalAnd:
        case IrOpcode::LogicalOr:
        case IrOpcode::SelectU32:
        case IrOpcode::SelectF32:
        case IrOpcode::SelectU1:
        case IrOpcode::IAdd32:
        case IrOpcode::ISub32:
        case IrOpcode::FPMul32:
        case IrOpcode::FPAdd32:
        case IrOpcode::FPSub32:
        case IrOpcode::FPFma32:
        case IrOpcode::FPMad32:
        case IrOpcode::FPAbs32:
        case IrOpcode::FPNeg32:
        case IrOpcode::FPOrdLessThan32:
        case IrOpcode::FPOrdLessThanEqual32:
        case IrOpcode::FPOrdGreaterThan32:
        case IrOpcode::FPOrdGreaterThanEqual32:
        case IrOpcode::FPSin:
        case IrOpcode::FPCos:
        case IrOpcode::FPFract32:
        case IrOpcode::FPFloor32:
        case IrOpcode::FPRoundEven32:
        case IrOpcode::FPSaturate32:
            return true;
        default: return false;
    }
}

class RegionEntryBounds {
public:
    RegionEntryBounds(const std::unordered_set<const IrValue*>& members, int exponent) : members(members), inputExponent(exponent) {}

    std::optional<int> Bound(const IrValue* value) {
        value = value->Resolve();
        if (const auto found = known.find(value); found != known.end()) return found->second;
        known.emplace(value, std::nullopt);
        const auto result = Compute(value);
        known[value] = result;
        return result;
    }

    bool KnownFalse(const IrValue* value) {
        return False(value, [&](const IrValue* source) {
            const auto found = known.find(source->Resolve());
            return found != known.end() && found->second.has_value();
        });
    }

    std::vector<const IrValue*> inputs;

private:
    std::optional<int> Join(std::optional<int> first, std::optional<int> second, bool product, bool add) {
        if (!first || !second) return std::nullopt;
        const int exponent = (product ? *first + *second : std::max(*first, *second) + (add ? 1 : 0)) + (product || add ? 1 : 0);
        return exponent <= 126 ? std::optional(std::max(exponent, -149)) : std::nullopt;
    }

    template<typename TFinite>
    bool False(const IrValue* value, const TFinite& finite) {
        value = value->Resolve();
        if (value->Flags<std::uint64_t>() != 0u) return false;
        if (value->Opcode() == IrOpcode::LogicalAnd) return False(value->Argument(0), finite) || False(value->Argument(1), finite);
        if (value->Opcode() == IrOpcode::LogicalOr) return False(value->Argument(0), finite) && False(value->Argument(1), finite);
        if (const auto* source = RegionNanCondition(value)) return finite(source);
        if (value->Opcode() != IrOpcode::IEqual32) return false;
        for (unsigned index = 0u; index < 2u; ++index) {
            const auto* constant = value->Argument(index)->Resolve();
            const auto* magnitude = value->Argument(1u-index)->Resolve();
            if (!constant->HasImmediate() || constant->ImmediateU32() != 0x7f800000u || magnitude->Opcode() != IrOpcode::BitwiseAnd32 || magnitude->Flags<std::uint64_t>() != 0u) continue;
            for (unsigned part = 0u; part < 2u; ++part) {
                const auto* mask = magnitude->Argument(part)->Resolve();
                if (mask->HasImmediate() && mask->ImmediateU32() == 0x7fffffffu) return finite(magnitude->Argument(1u-part));
            }
        }
        return false;
    }

    std::optional<int> Compute(const IrValue* value) {
        if (value->HasImmediate()) {
            if (value->Type() != IrType::U32 && value->Type() != IrType::F32) return std::nullopt;
            const auto bits = value->ImmediateU32() & 0x7fffffffu;
            if (bits >= 0x7f800000u) return std::nullopt;
            const int exponent = bits == 0u ? -149 : bits < 0x00800000u ? static_cast<int>(std::bit_width(bits)) - 150 + (std::has_single_bit(bits) ? 0 : 1) : static_cast<int>(bits >> 23u) - 127 + ((bits & 0x007fffffu) != 0u ? 1 : 0);
            return exponent <= 126 ? std::optional(exponent) : std::nullopt;
        }
        if (value->Flags<std::uint64_t>() == 0u) {
            switch (value->Opcode()) {
                case IrOpcode::BitCastU32F32:
                case IrOpcode::BitCastF32U32: return Bound(value->Argument(0));
                case IrOpcode::FPSaturate32: return 0;
                case IrOpcode::BitwiseAnd32:
                case IrOpcode::BitwiseXor32:
                    for (unsigned part = 0u; part < 2u; ++part) {
                        const auto* mask = value->Argument(part)->Resolve();
                        if (!mask->HasImmediate()) continue;
                        if (value->Opcode() == IrOpcode::BitwiseAnd32 && mask->ImmediateU32() == 0x80000000u) return -149;
                        const auto accepted = value->Opcode() == IrOpcode::BitwiseAnd32 ? 0x7fffffffu : 0x80000000u;
                        if (mask->ImmediateU32() == accepted) return Bound(value->Argument(1u-part));
                    }
                    break;
                default: break;
            }
        }
        if (!members.contains(value)) {
            if (value->Type() != IrType::U32 && value->Type() != IrType::F32) return std::nullopt;
            if (uniqueInputs.insert(value).second) inputs.push_back(value);
            return inputExponent;
        }
        if (value->Flags<std::uint64_t>() != 0u) return std::nullopt;
        switch (value->Opcode()) {
            case IrOpcode::FPAbs32:
            case IrOpcode::FPNeg32: return Bound(value->Argument(0));
            case IrOpcode::FPMul32: return Join(Bound(value->Argument(0)), Bound(value->Argument(1)), true, false);
            case IrOpcode::FPAdd32:
            case IrOpcode::FPSub32: return Join(Bound(value->Argument(0)), Bound(value->Argument(1)), false, true);
            case IrOpcode::FPFma32:
            case IrOpcode::FPMad32: return Join(Join(Bound(value->Argument(0)), Bound(value->Argument(1)), true, false), Bound(value->Argument(2)), false, true);
            case IrOpcode::SelectU32:
            case IrOpcode::SelectF32:
                if (RegionNanSource(value) != nullptr || False(value->Argument(0), [&](const IrValue* source) { return Bound(source).has_value(); })) return Bound(value->Argument(2));
                return Join(Bound(value->Argument(1)), Bound(value->Argument(2)), false, false);
            case IrOpcode::FPSin:
            case IrOpcode::FPCos:
            case IrOpcode::FPFract32:
                return Bound(value->Argument(0)) ? std::optional(2) : std::nullopt;
            case IrOpcode::FPFloor32:
            case IrOpcode::FPRoundEven32: {
                const auto source = Bound(value->Argument(0));
                if (!source) return std::nullopt;
                const int exponent = std::max(*source, 0) + 1;
                return exponent <= 126 ? std::optional(exponent) : std::nullopt;
            }
            default: return std::nullopt;
        }
    }

    const std::unordered_set<const IrValue*>& members;
    int inputExponent;
    std::unordered_map<const IrValue*, std::optional<int>> known;
    std::unordered_set<const IrValue*> uniqueInputs;
};

bool EmitNanRegion(SpirvValueEmitContext& ctx, const std::vector<const IrValue*>& region) {
    std::unordered_set<const IrValue*> members(region.begin(), region.end());
    std::unordered_set<const IrValue*> uniqueSources;
    std::vector<const IrValue*> sources;
    std::unordered_set<const IrValue*> bypassed;
    for (const auto* value : region) {
        if (const auto* source = RegionNanSource(value)) {
            bypassed.insert(value);
            if (uniqueSources.insert(source).second) sources.push_back(source);
        }
    }
    if (bypassed.size() < 2u) return false;
    int low = -149, high = 126, accepted = -150;
    std::vector<const IrValue*> entryInputs;
    while (low <= high) {
        const int exponent = low + (high - low) / 2;
        RegionEntryBounds proof(members, exponent);
        bool valid = true;
        for (const auto* source : sources) if (!proof.Bound(source)) { valid = false; break; }
        if (valid) {
            accepted = exponent;
            entryInputs = std::move(proof.inputs);
            low = exponent + 1;
        } else high = exponent - 1;
    }
    const bool entryGuard = accepted >= -149 && entryInputs.size() < sources.size();
    if (entryGuard) {
        RegionEntryBounds certificate(members, accepted);
        for (const auto* source : sources) certificate.Bound(source);
        for (const auto* value : region) {
            if ((value->Opcode() == IrOpcode::SelectU32 || value->Opcode() == IrOpcode::SelectF32 || value->Opcode() == IrOpcode::SelectU1) && certificate.KnownFalse(value->Argument(0))) bypassed.insert(value);
        }
    }

    std::size_t first = 0u;
    while (!bypassed.contains(region[first])) {
        EmitDirectInstruction(ctx, *region[first]);
        members.erase(region[first++]);
    }
    const auto suffix = std::span(region).subspan(first);
    std::vector<const IrValue*> fastDefined;
    ctx.definitions.RecordAdded(&fastDefined);
    auto& state = ctx.state;
    const auto exceptional = state.module.AllocateId();
    const auto merge = state.module.AllocateId();
    auto magnitude = ConstantU32(state, 0u);
    const auto accumulate = [&](const IrValue* value) {
        const auto native = ctx.Def(value);
        const auto word = value->Type() == IrType::F32 ? Unary(state, spv::OpBitcast, TypeU32(state), native) : native;
        const auto bits = Binary(state, spv::OpBitwiseAnd, TypeU32(state), word, ConstantU32(state, 0x7fffffffu));
        magnitude = EmitMinMaxU32Value(state, magnitude, bits, true);
    };
    if (entryGuard) {
        for (const auto* input : entryInputs) accumulate(input);
        const std::uint32_t limit = accepted >= -126 ? static_cast<std::uint32_t>(accepted + 127) << 23u : 1u << static_cast<unsigned>(accepted + 149);
        const auto special = Binary(state, spv::OpUGreaterThan, TypeBool(state), magnitude, ConstantU32(state, limit));
        const auto fast = state.module.AllocateId();
        state.module.AddFunction(spv::OpSelectionMerge, merge, spv::SelectionControlDontFlattenMask);
        state.module.AddFunction(spv::OpBranchConditional, special, exceptional, fast);
        EmitLabel(state, fast);
    } else for (const auto* value : sources) if (!members.contains(value)) accumulate(value);
    for (const auto* value : suffix) {
        if (bypassed.contains(value)) ctx.Define(*value, ctx.Def(value->Argument(2)));
        else EmitDirectInstruction(ctx, *value);
        if (!entryGuard && uniqueSources.contains(value)) accumulate(value);
    }
    const auto fastLabel = state.currentLabel;
    if (entryGuard) state.module.AddFunction(spv::OpBranch, merge);
    else {
        const auto special = Binary(state, spv::OpUGreaterThan, TypeBool(state), magnitude, ConstantU32(state, 0x7f800000u));
        state.module.AddFunction(spv::OpSelectionMerge, merge, spv::SelectionControlDontFlattenMask);
        state.module.AddFunction(spv::OpBranchConditional, special, exceptional, merge);
    }
    EmitLabel(state, exceptional);
    ctx.definitions.RecordAdded(nullptr);
    std::vector<std::pair<const IrValue*, std::uint32_t>> fastIds;
    fastIds.reserve(fastDefined.size());
    for (const auto* value : fastDefined) {
        fastIds.emplace_back(value, *ctx.definitions.Find(value));
        ctx.definitions.Erase(value);
    }
    std::vector<const IrValue*> exactDefined;
    ctx.definitions.RecordAdded(&exactDefined);
    for (const auto* value : suffix) EmitDirectInstruction(ctx, *value);
    std::vector<std::uint32_t> exactIds;
    exactIds.reserve(suffix.size());
    for (const auto* output : suffix) exactIds.push_back(ctx.Def(output));
    ctx.definitions.RecordAdded(nullptr);
    for (const auto* value : exactDefined) ctx.definitions.Erase(value);
    for (const auto& [value, id] : fastIds) ctx.definitions.Emplace(value, id);
    const auto exactLabel = state.currentLabel;
    state.module.AddFunction(spv::OpBranch, merge);
    EmitLabel(state, merge);
    for (std::size_t index = 0; index < suffix.size(); ++index) {
        const auto* output = suffix[index];
        const auto result = state.module.AllocateId();
        state.module.AddFunction(spv::OpPhi, TypeId(state, output->Type()), result, ctx.Def(output), fastLabel, exactIds[index], exactLabel);
        ctx.definitions.Erase(output);
        ctx.definitions.Emplace(output, result);
    }
    return true;
}

bool SelectArmArithmetic(IrOpcode opcode) {
    switch (opcode) {
    case IrOpcode::BitCastF32U32: case IrOpcode::BitCastU32F32:
    case IrOpcode::BitwiseAnd32: case IrOpcode::BitwiseOr32: case IrOpcode::BitwiseXor32:
    case IrOpcode::IAdd32: case IrOpcode::ISub32: case IrOpcode::IMul32:
    case IrOpcode::IEqual32: case IrOpcode::INotEqual32:
    case IrOpcode::UGreaterThan32: case IrOpcode::ULessThan32:
    case IrOpcode::LogicalAnd: case IrOpcode::LogicalOr: case IrOpcode::LogicalNot:
    case IrOpcode::FPIsNan32: case IrOpcode::FPOrdLessThan32: case IrOpcode::FPUnordGreaterThanEqual32:
    case IrOpcode::SelectU32: case IrOpcode::SelectF32: case IrOpcode::NanPropagateF32:
    case IrOpcode::FPMul32: case IrOpcode::FPMad32: case IrOpcode::FPFma32:
    case IrOpcode::FPAdd32: case IrOpcode::FPSub32: case IrOpcode::FPMin32: case IrOpcode::FPMinTri32:
    case IrOpcode::FPFract32: case IrOpcode::FPFloor32: case IrOpcode::FPSaturate32:
    case IrOpcode::FPSin: case IrOpcode::FPCos: case IrOpcode::FPSqrt:
    case IrOpcode::CompositeExtractU32x4:
        return true;
    default: return false;
    }
}

bool SelectConditionOperation(IrOpcode opcode) {
    switch (opcode) {
    case IrOpcode::GetUserData: case IrOpcode::GetShaderBase: case IrOpcode::GetSrtResource:
    case IrOpcode::GetBufferResource: case IrOpcode::ReadConst: case IrOpcode::ReadConstBuffer:
    case IrOpcode::BitCastF32U32: case IrOpcode::BitCastU32F32:
    case IrOpcode::BitwiseAnd32: case IrOpcode::BitwiseOr32: case IrOpcode::BitwiseXor32:
    case IrOpcode::IEqual32: case IrOpcode::INotEqual32:
    case IrOpcode::UGreaterThan32: case IrOpcode::ULessThan32:
    case IrOpcode::LogicalAnd: case IrOpcode::LogicalOr: case IrOpcode::LogicalNot:
    case IrOpcode::FPIsNan32: case IrOpcode::FPOrdLessThan32: case IrOpcode::FPUnordGreaterThanEqual32:
        return true;
    default: return false;
    }
}

bool SelectEntryOperation(SpirvValueEmitContext& ctx, const IrValue& inst) {
    if (SelectArmArithmetic(inst.Opcode()) || SelectConditionOperation(inst.Opcode())) return true;
    switch (inst.Opcode()) {
    case IrOpcode::InstPrefetch: case IrOpcode::Waitcnt:
    case IrOpcode::GetInterpolationParameter:
    case IrOpcode::GetAttribute: case IrOpcode::GetBuiltin: case IrOpcode::GetAddressResource:
    case IrOpcode::GetImageResource: case IrOpcode::GetSamplerResource: case IrOpcode::MakeImageAddress:
    case IrOpcode::ImageSampleRaw:
        return true;
    case IrOpcode::LoadAddressU32:
        return ctx.Memory(inst).planningOnly;
    default: return false;
    }
}

struct UniformSelectRegion {
    const IrValue* condition = nullptr;
    std::size_t arm = 1u;
    std::vector<const IrValue*> outputs;
    std::vector<const IrValue*> body;
    std::unordered_set<const IrValue*> deferred;
};

UniformSelectRegion FindUniformSelectRegion(SpirvValueEmitContext& ctx, const IrBlock* block) {
    auto& state = ctx.state;
    UniformSelectRegion best;
    if (state.laneCount != 1u || !state.requirements.readOnlyStorage || state.requirements.coherentBuffers || state.faultBufferVariable != 0u) return best;
    const auto& info = state.program.Info();
    if (std::ranges::any_of(info.images, [](const ImageResource& image) { return image.table != NoTable; }) ||
        std::ranges::any_of(info.samplers, [](const SamplerResource& sampler) { return sampler.table != NoTable; })) return best;
    std::vector<const IrBlock*> prefix;
    for (auto* at = block;;) {
        prefix.push_back(at);
        if (at == state.program.BlockOrder().front()) {
            if (!at->Predecessors().empty()) return best;
            break;
        }
        if (at->Predecessors().size() != 1u || at->Predecessors().front()->Successors().size() != 1u || std::ranges::find(prefix, at->Predecessors().front()) != prefix.end()) return best;
        at = at->Predecessors().front();
    }
    std::ranges::reverse(prefix);
    std::unordered_set<const IrValue*> uniform;
    std::map<std::uint32_t, std::vector<const IrValue*>> groups;
    std::unordered_map<const IrValue*, std::size_t> positions;
    std::vector<const IrValue*> order;
    for (const auto* prior : prefix) {
        for (const auto* inst : prior->Instructions()) {
            if (!SelectEntryOperation(ctx, *inst)) {
                if (prior != block) return best;
                break;
            }
            if (inst->Opcode() == IrOpcode::GetUserData || (SelectConditionOperation(inst->Opcode()) && std::ranges::all_of(inst->Arguments(), [&](const IrValue* value) { value = value->Resolve(); return value->HasImmediate() || uniform.contains(value); }))) uniform.insert(inst);
            if (prior != block) continue;
            positions.emplace(inst, order.size());
            order.push_back(inst);
            if (inst->Opcode() == IrOpcode::SelectU32 && uniform.contains(inst->Argument(0)->Resolve())) groups[inst->Argument(0)->Resolve()->Id()].push_back(inst);
        }
    }
    for (const auto& [id, outputs] : groups) {
        const auto* condition = outputs.front()->Argument(0)->Resolve();
        const auto insertion = positions.at(outputs.front());
        for (const auto arm : {1u, 2u}) {
            std::unordered_set<const IrValue*> members;
            std::vector<const IrValue*> pending;
            for (const auto* output : outputs) pending.push_back(output->Argument(arm)->Resolve());
            while (!pending.empty()) {
                const auto* value = pending.back();
                pending.pop_back();
                if (value->HasImmediate() || !positions.contains(value) || members.contains(value)) continue;
                if (!SelectArmArithmetic(value->Opcode()) && value->Opcode() != IrOpcode::ImageSampleRaw && value->Opcode() != IrOpcode::MakeImageAddress) continue;
                members.insert(value);
                for (const auto* argument : value->Arguments()) pending.push_back(argument->Resolve());
            }
            for (const auto* output : outputs) members.erase(output);
            for (bool changed = true; changed;) {
                changed = false;
                for (auto it = members.begin(); it != members.end();) {
                    const auto* value = *it;
                    const bool escapes = std::ranges::any_of(value->Uses(), [&](const IrValue* user) {
                        if (members.contains(user)) return false;
                        return std::ranges::find(outputs, user) == outputs.end() || user->Argument(0)->Resolve() == value || user->Argument(3u - arm)->Resolve() == value;
                    }) || std::ranges::any_of(state.program.Metadata().blockInfo, [&](const BlockInfo& blockInfo) { return blockInfo.condition != nullptr && blockInfo.condition->Resolve() == value; });
                    if (escapes) { it = members.erase(it); changed = true; }
                    else ++it;
                }
            }
            if (members.size() <= best.body.size() || std::ranges::none_of(members, [](const IrValue* value) { return value->Opcode() == IrOpcode::ImageSampleRaw; })) continue;
            const auto available = [&](const IrValue* value) { value = value->Resolve(); return value->HasImmediate() || members.contains(value) || value->Parent() != block || (positions.contains(value) && positions.at(value) < insertion); };
            if (std::ranges::any_of(members, [&](const IrValue* value) { return !std::ranges::all_of(value->Arguments(), available); }) ||
                std::ranges::any_of(outputs, [&](const IrValue* value) { return !std::ranges::all_of(value->Arguments(), available); })) continue;
            best = {condition, arm, outputs, {}, std::move(members)};
            for (const auto* value : order) if (best.deferred.contains(value)) best.body.push_back(value);
        }
    }
    return best;
}

void EmitUniformSelectRegion(SpirvValueEmitContext& ctx, const UniformSelectRegion& region) {
    auto& state = ctx.state;
    const auto outside = state.currentLabel;
    const auto body = state.module.AllocateId();
    const auto merge = state.module.AllocateId();
    state.module.AddFunction(spv::OpSelectionMerge, merge, spv::SelectionControlDontFlattenMask);
    state.module.AddFunction(spv::OpBranchConditional, ctx.Def(region.condition), region.arm == 1u ? body : merge, region.arm == 1u ? merge : body);
    EmitLabel(state, body);
    for (const auto* value : region.body) EmitDirectInstruction(ctx, *value);
    const auto inside = state.currentLabel;
    state.module.AddFunction(spv::OpBranch, merge);
    EmitLabel(state, merge);
    for (const auto* output : region.outputs) {
        const auto result = state.module.AllocateId();
        state.module.AddFunction(spv::OpPhi, TypeU32(state), result, ctx.Def(output->Argument(region.arm)), inside, ctx.Def(output->Argument(3u - region.arm)), outside);
        ctx.Define(*output, result);
    }
}

bool laneFoldEnabled() {
    static const bool enabled = std::getenv("APS5_NO_SPANNED_LANE_FOLD") == nullptr;
    return enabled;
}

bool laneFoldPhiEnabled() {
    static const bool enabled = std::getenv("APS5_NO_SPANNED_LANE_PHI_FOLD") == nullptr;
    return enabled;
}

bool foldImmediate(const IrValue* value, std::uint32_t immediate) {
    return value->HasImmediate() && value->Type() == IrType::U32 && value->ImmediateU32() == immediate;
}

const IrValue* foldOther(const IrValue* value, std::uint32_t immediate) {
    if (value->ArgumentCount() != 2u) return nullptr;
    const IrValue* left = value->Argument(0)->Resolve();
    const IrValue* right = value->Argument(1)->Resolve();
    if (foldImmediate(right, immediate)) return left;
    if (foldImmediate(left, immediate)) return right;
    return nullptr;
}

bool foldLane(const IrValue* value) {
    return value->Resolve()->Opcode() == IrOpcode::LaneId;
}

struct LaneBitRoot {
    const IrValue* low = nullptr;
    const IrValue* high = nullptr;
    std::vector<const IrValue*> chain;
};

std::optional<LaneBitRoot> laneBitRoot(const IrValue* value) {
    if (value->Opcode() != IrOpcode::INotEqual32) return std::nullopt;
    const IrValue* bit = foldOther(value, 0u);
    if (bit == nullptr || bit->Opcode() != IrOpcode::BitwiseAnd32) return std::nullopt;
    const IrValue* shifted = foldOther(bit, 1u);
    if (shifted == nullptr || shifted->Opcode() != IrOpcode::ShiftRightLogical32) return std::nullopt;
    const IrValue* amount = shifted->Argument(1)->Resolve();
    if (amount->Opcode() != IrOpcode::BitwiseAnd32) return std::nullopt;
    const IrValue* lane = foldOther(amount, 31u);
    if (lane == nullptr || !foldLane(lane)) return std::nullopt;
    const IrValue* word = shifted->Argument(0)->Resolve();
    if (word->Opcode() != IrOpcode::SelectU32) return std::nullopt;
    const IrValue* half = word->Argument(0)->Resolve();
    if (half->Opcode() != IrOpcode::ULessThan32 || !foldLane(half->Argument(0)) || !foldImmediate(half->Argument(1)->Resolve(), 32u)) return std::nullopt;
    return LaneBitRoot{word->Argument(1)->Resolve(), word->Argument(2)->Resolve(), {bit, shifted, amount, lane->Resolve(), word, half}};
}

const IrValue* ballotOfWords(const IrValue* low, const IrValue* high) {
    if (low->Opcode() != IrOpcode::CompositeExtractU32x4 || high->Opcode() != IrOpcode::CompositeExtractU32x4) return nullptr;
    const IrValue* ballot = low->Argument(0)->Resolve();
    if (ballot != high->Argument(0)->Resolve() || ballot->Opcode() != IrOpcode::Ballot) return nullptr;
    if (!foldImmediate(low->Argument(1)->Resolve(), 0u) || !foldImmediate(high->Argument(1)->Resolve(), 1u)) return nullptr;
    return ballot;
}

struct LaneFoldLocation {
    const IrBlock* block = nullptr;
    std::size_t index = 0;
};

using LaneFoldLocations = std::unordered_map<const IrValue*, LaneFoldLocation>;

struct LaneFoldPairHash {
    std::size_t operator()(const std::pair<const IrValue*, const IrValue*>& pair) const noexcept {
        const auto a = reinterpret_cast<std::uintptr_t>(pair.first);
        const auto b = reinterpret_cast<std::uintptr_t>(pair.second);
        return std::hash<std::uintptr_t>{}(a) ^ (std::hash<std::uintptr_t>{}(b) * 0x9e3779b97f4a7c15ull);
    }
};

using LaneFoldVisited = std::unordered_set<std::pair<const IrValue*, const IrValue*>, LaneFoldPairHash>;

bool laneWords(const IrValue* low, const IrValue* high, std::vector<const IrValue*>& chain, LaneFoldVisited& visited, std::vector<std::pair<const IrValue*, const IrValue*>>& phiPairs, std::vector<std::pair<const IrValue*, std::pair<const IrValue*, const IrValue*>>>& nodePairs, const LaneFoldLocations& locations, std::uint32_t depth = 0u) {
    if (depth > 24u) return false;
    if (low->HasImmediate() && high->HasImmediate()) {
        const bool zero = foldImmediate(low, 0u) && foldImmediate(high, 0u);
        const bool ones = foldImmediate(low, 0xffffffffu) && foldImmediate(high, 0xffffffffu);
        return zero || ones;
    }
    if (const auto* ballot = ballotOfWords(low, high)) {
        chain.insert(chain.end(), {low, high, ballot});
        return true;
    }
    if (low->Opcode() != high->Opcode()) return false;
    switch (low->Opcode()) {
        case IrOpcode::BitwiseNot32:
            chain.insert(chain.end(), {low, high});
            return laneWords(low->Argument(0)->Resolve(), high->Argument(0)->Resolve(), chain, visited, phiPairs, nodePairs, locations, depth + 1u);
        case IrOpcode::BitwiseAnd32:
        case IrOpcode::BitwiseOr32:
        case IrOpcode::BitwiseXor32:
            chain.insert(chain.end(), {low, high});
            return laneWords(low->Argument(0)->Resolve(), high->Argument(0)->Resolve(), chain, visited, phiPairs, nodePairs, locations, depth + 1u) && laneWords(low->Argument(1)->Resolve(), high->Argument(1)->Resolve(), chain, visited, phiPairs, nodePairs, locations, depth + 1u);
        case IrOpcode::SelectU32:
            if (low->ArgumentCount() != 3u || high->ArgumentCount() != 3u || low->Argument(0)->Resolve() != high->Argument(0)->Resolve()) return false;
            chain.insert(chain.end(), {low, high});
            return laneWords(low->Argument(1)->Resolve(), high->Argument(1)->Resolve(), chain, visited, phiPairs, nodePairs, locations, depth + 1u) && laneWords(low->Argument(2)->Resolve(), high->Argument(2)->Resolve(), chain, visited, phiPairs, nodePairs, locations, depth + 1u);
        case IrOpcode::Phi: {
            if (!laneFoldPhiEnabled() || low->ArgumentCount() == 0u || low->ArgumentCount() != high->ArgumentCount()) return false;
            const auto locLow = locations.find(low);
            const auto locHigh = locations.find(high);
            if (locLow == locations.end() || locHigh == locations.end() || locLow->second.block != locHigh->second.block) return false;
            for (std::size_t i = 0; i < low->ArgumentCount(); ++i) {
                if (low->PhiBlock(i) == nullptr || low->PhiBlock(i) != high->PhiBlock(i)) return false;
            }
            if (!visited.emplace(low, high).second) return true;
            phiPairs.emplace_back(low, high);
            chain.insert(chain.end(), {low, high});
            for (std::size_t i = 0; i < low->ArgumentCount(); ++i) {
                const IrValue* inLo = low->Argument(i)->Resolve();
                const IrValue* inHi = high->Argument(i)->Resolve();
                if (!laneWords(inLo, inHi, chain, visited, phiPairs, nodePairs, locations, depth + 1u)) return false;
                if (!inLo->HasImmediate() && ballotOfWords(inLo, inHi) == nullptr && inLo->Opcode() != IrOpcode::Phi) {
                    const auto inLocLo = locations.find(inLo);
                    const auto inLocHi = locations.find(inHi);
                    if (inLocLo == locations.end() || inLocHi == locations.end() || inLocLo->second.block != inLocHi->second.block) return false;
                    const IrValue* trigger = inLocLo->second.index >= inLocHi->second.index ? inLo : inHi;
                    nodePairs.emplace_back(trigger, std::pair{inLo, inHi});
                }
            }
            return true;
        }
        default: return false;
    }
}

std::uint32_t emitLaneWords(SpirvValueEmitContext& ctx, const IrValue* low, const IrValue* high, std::uint32_t depth = 0u) {
    auto& state = ctx.state;
    if (const auto found = state.laneFoldBoolIds.find(low); found != state.laneFoldBoolIds.end()) return found->second;
    if (depth > 32u || low->Opcode() == IrOpcode::Phi) ctx.Fail(*low, "lane-folded expression reached an unemitted Phi or exceeded depth");
    const auto boolean = TypeBool(state);
    if (low->HasImmediate()) return ConstantBool(state, foldImmediate(low, 0xffffffffu));
    if (const auto* ballot = ballotOfWords(low, high)) return ctx.Def(ballot->Argument(0)->Resolve());
    if (low->Opcode() == IrOpcode::SelectU32) {
        const auto cond = ctx.Def(low->Argument(0)->Resolve());
        const auto t = emitLaneWords(ctx, low->Argument(1)->Resolve(), high->Argument(1)->Resolve(), depth + 1u);
        const auto f = emitLaneWords(ctx, low->Argument(2)->Resolve(), high->Argument(2)->Resolve(), depth + 1u);
        const auto result = state.module.AllocateId();
        state.module.AddFunction(spv::OpSelect, boolean, result, cond, t, f);
        return result;
    }
    const auto left = emitLaneWords(ctx, low->Argument(0)->Resolve(), high->Argument(0)->Resolve(), depth + 1u);
    if (low->Opcode() == IrOpcode::BitwiseNot32) return Unary(state, spv::OpLogicalNot, boolean, left);
    const auto right = emitLaneWords(ctx, low->Argument(1)->Resolve(), high->Argument(1)->Resolve(), depth + 1u);
    const auto op = low->Opcode() == IrOpcode::BitwiseAnd32 ? spv::OpLogicalAnd : low->Opcode() == IrOpcode::BitwiseOr32 ? spv::OpLogicalOr : spv::OpLogicalNotEqual;
    return Binary(state, op, boolean, left, right);
}

void prepareLaneFold(SpirvEmitterState& state) {
    if (state.laneFoldReady) return;
    state.laneFoldReady = true;
    state.laneFoldPhiPair.clear();
    state.laneFoldNodes.clear();
    state.laneFoldBoolIds.clear();
    if ((!state.spannedWave && !state.independentLane) || state.laneCount != 1u || state.program.WaveSize() != 64u || !laneFoldEnabled()) return;
    LaneFoldLocations locations;
    for (const IrBlock* block : state.program.BlockOrder()) {
        if (block == nullptr) continue;
        std::size_t index = 0;
        for (const IrValue* inst : block->Instructions()) {
            locations.emplace(inst, LaneFoldLocation{block, index++});
        }
    }
    struct PendingLaneRoot {
        const IrValue* inst = nullptr;
        std::vector<const IrValue*> phis;
        std::vector<std::pair<const IrValue*, const IrValue*>> phiPairs;
        std::vector<std::pair<const IrValue*, std::pair<const IrValue*, const IrValue*>>> nodes;
    };
    std::unordered_set<const IrValue*> candidates;
    std::vector<PendingLaneRoot> pendingRoots;
    for (const IrBlock* block : state.program.BlockOrder()) {
        if (block == nullptr) continue;
        for (const IrValue* inst : block->Instructions()) {
            auto root = laneBitRoot(inst);
            if (!root) continue;
            std::vector<const IrValue*> words;
            LaneFoldVisited visited;
            std::vector<std::pair<const IrValue*, const IrValue*>> rootPhis;
            std::vector<std::pair<const IrValue*, std::pair<const IrValue*, const IrValue*>>> rootNodes;
            if (!laneWords(root->low, root->high, words, visited, rootPhis, rootNodes, locations)) continue;
            state.laneFoldRoots.emplace(inst, std::pair{root->low, root->high});
            for (const auto* value : root->chain) candidates.insert(value);
            for (const auto* value : words) candidates.insert(value);
            PendingLaneRoot pending;
            pending.inst = inst;
            pending.phiPairs = std::move(rootPhis);
            pending.nodes = std::move(rootNodes);
            pending.phis.reserve(pending.phiPairs.size() * 2u);
            for (const auto& [lowPhi, highPhi] : pending.phiPairs) {
                pending.phis.push_back(lowPhi);
                pending.phis.push_back(highPhi);
            }
            pendingRoots.push_back(std::move(pending));
        }
    }
    const bool allowPhi = laneFoldPhiEnabled();
    std::erase_if(candidates, [allowPhi](const IrValue* value) { return value->HasImmediate() || (!allowPhi && value->Opcode() == IrOpcode::Phi); });
    for (bool changed = true; changed;) {
        changed = false;
        for (auto it = candidates.begin(); it != candidates.end();) {
            const bool kept = std::ranges::all_of((*it)->Uses(), [&](const IrValue* user) { return candidates.contains(user) || state.laneFoldRoots.contains(user); });
            if (kept) {
                ++it;
                continue;
            }
            it = candidates.erase(it);
            changed = true;
        }
        for (auto it = pendingRoots.begin(); it != pendingRoots.end();) {
            const bool phisKept = std::ranges::all_of(it->phis, [&](const IrValue* phi) { return candidates.contains(phi); });
            const bool nodesKept = std::ranges::all_of(it->nodes, [&](const auto& entry) { return candidates.contains(entry.second.first) && candidates.contains(entry.second.second); });
            if (phisKept && nodesKept) {
                ++it;
                continue;
            }
            state.laneFoldRoots.erase(it->inst);
            it = pendingRoots.erase(it);
            changed = true;
        }
    }
    for (const auto& pending : pendingRoots) {
        for (const auto& [lowPhi, highPhi] : pending.phiPairs) {
            state.laneFoldPhiPair.emplace(lowPhi, highPhi);
        }
        for (const auto& [trigger, pair] : pending.nodes) {
            auto& list = state.laneFoldNodes[trigger];
            if (std::ranges::none_of(list, [&](const auto& existing) { return existing.first == pair.first; })) {
                list.push_back(pair);
            }
        }
    }
    state.laneFoldSkip = std::move(candidates);
}

struct NestedRegion {
    explicit NestedRegion(SpirvEmitterState& state) : state(state) { ++state.nestedRegionDepth; }
    ~NestedRegion() { --state.nestedRegionDepth; }
    NestedRegion(const NestedRegion&) = delete;
    NestedRegion& operator=(const NestedRegion&) = delete;
    SpirvEmitterState& state;
};

void EmitStructuredBlock(SpirvValueEmitContext& ctx, StructuredFunctionState& functionState, const IrBlock* block) {
    auto& state = ctx.state;
    prepareLaneFold(state);
    state.currentBlock = block;
    EmitLabel(state, ctx.Label(block));
    auto selected = FindUniformSelectRegion(ctx, block);
    const auto folds = [&](const IrValue* value) { return state.laneFoldSkip.contains(value) || state.laneFoldRoots.contains(value) || state.laneFoldPhiPair.contains(value) || state.laneFoldNodes.contains(value); };
    if (std::ranges::any_of(selected.outputs, folds) || std::ranges::any_of(selected.body, folds) || std::ranges::any_of(selected.deferred, folds)) selected = UniformSelectRegion{};
    std::unordered_map<const IrValue*, std::vector<const IrValue*>> regions;
    std::unordered_set<const IrValue*> grouped;
    const auto* info = BlockInfoFor(state.program, block);
    if (state.laneCount == 1u && !state.continueTarget && info != nullptr && !info->terminator.loopHeader) {
        std::vector<const IrValue*> region;
        const auto finish = [&] {
            if (region.size() > 1u) {
                std::size_t queries = 0u;
                for (const auto* value : region) queries += RegionNanSource(value) != nullptr;
                if (queries > 1u) {
                    regions.emplace(region.front(), region);
                    grouped.insert(region.begin(), region.end());
                }
            }
            region.clear();
        };
        for (const auto* value : block->Instructions()) {
            if (selected.deferred.contains(value) || std::ranges::find(selected.outputs, value) != selected.outputs.end()) finish();
            else if (RegionArithmetic(value) && !state.laneFoldSkip.contains(value) && !state.laneFoldRoots.contains(value)) region.push_back(value);
            else finish();
        }
        finish();
    }
    bool emittedNonPhi = false;
    // Wave LDS ordering (see WaveLdsScope): a barrier separates an LDS write from the next LDS access
    // and a read from the next write. The block may be entered right after a write.
    bool ldsWritten = true;
    bool ldsRead = false;
    for (const IrValue* inst : block->Instructions()) {
        if (selected.deferred.contains(inst)) continue;
        if (inst->Opcode() == IrOpcode::Phi) {
            if (const auto phiIt = state.laneFoldPhiPair.find(inst); phiIt != state.laneFoldPhiPair.end() && state.laneFoldSkip.contains(inst)) {
                const auto id = state.module.AllocateId();
                const auto phiSlot = state.module.AddDeferredPhi(TypeBool(state), id, inst->ArgumentCount());
                functionState.deferredLanePhis.push_back({phiSlot, inst, phiIt->second});
                state.laneFoldBoolIds.emplace(inst, id);
            }
        } else if (const auto nodeIt = state.laneFoldNodes.find(inst); nodeIt != state.laneFoldNodes.end()) {
            for (const auto& [inLo, inHi] : nodeIt->second) {
                if (!state.laneFoldBoolIds.contains(inLo)) {
                    const auto id = emitLaneWords(ctx, inLo, inHi);
                    state.laneFoldBoolIds.emplace(inLo, id);
                }
            }
            emittedNonPhi = true;
        }
        if (state.laneFoldSkip.contains(inst)) continue;
        if (const auto folded = state.laneFoldRoots.find(inst); folded != state.laneFoldRoots.end()) {
            ctx.Define(*inst, emitLaneWords(ctx, folded->second.first, folded->second.second));
            emittedNonPhi = true;
            continue;
        }
        if (!selected.outputs.empty() && inst == selected.outputs.front()) {
            const NestedRegion nested(state);
            EmitUniformSelectRegion(ctx, selected);
        }
        if (std::ranges::find(selected.outputs, inst) != selected.outputs.end()) continue;
        if (const auto found = regions.find(inst); found != regions.end()) {
            bool emitted = false;
            {
                const NestedRegion nested(state);
                emitted = EmitNanRegion(ctx, found->second);
            }
            if (!emitted) for (const auto* value : found->second) EmitDirectInstruction(ctx, *value);
        }
        if (grouped.contains(inst)) { emittedNonPhi = true; continue; }
        if (inst->Opcode() == IrOpcode::Phi) {
            if (emittedNonPhi) {
                ctx.Fail(*inst, "appears after a non-Phi instruction");
            }
        } else {
            emittedNonPhi = true;
        }
        if (state.waveLdsScope != 0) {
            auto access = SharedAccessOf(inst->Opcode());
            if (access == SharedAccess::None) {
                const auto address = AddressOpcodeInfoOf(inst->Opcode()).access;
                const auto index = inst->Flags<MemoryFlags>().index;
                const auto& memory = state.program.Resources().memoryInfo;
                if (address != AddressAccess::None && index < memory.size() && RoutesApertures(state, memory[index])) access = address == AddressAccess::Read ? SharedAccess::Read : address == AddressAccess::Write ? SharedAccess::Write : SharedAccess::Atomic;
            }
            if (inst->Opcode() == IrOpcode::Barrier) {
                ldsWritten = false;
                ldsRead = false;
            } else if (access != SharedAccess::None) {
                const bool writes = access != SharedAccess::Read;
                if (ldsWritten || (writes && ldsRead)) {
                    const auto semantics = ConstantU32(state, spv::MemorySemanticsAcquireReleaseMask | LdsMemorySemantics(state));
                    if (state.waveLdsMemoryBarriers && state.waveLdsScope == spv::ScopeSubgroup) state.module.AddFunction(spv::OpMemoryBarrier, ConstantU32(state, spv::ScopeSubgroup), semantics);
                    else state.module.AddFunction(spv::OpControlBarrier, ConstantU32(state, state.waveLdsScope), ConstantU32(state, spv::ScopeWorkgroup), semantics);
                    ldsWritten = false;
                    ldsRead = false;
                }
                ldsWritten |= writes;
                ldsRead |= access != SharedAccess::Write;
            }
        }
        const bool shared = state.laneCount == 2u && inst->Type() != IrType::Void && !IrOpcodeHasSideEffects(inst->Opcode()) && state.sharedLaneValues.contains(inst);
        for (std::uint32_t half = 0; half < state.laneCount; half++) {
            if (half != 0 && ctx.otherHalf == nullptr) {
                ctx.Fail(*inst, "requires a second lane context");
            }
            if (half != 0 && shared) {
                if (const auto* found = ctx.definitions.Find(inst)) {
                    ctx.otherHalf->Define(*inst, *found);
                    continue;
                }
            }
            SpirvValueEmitContext& lane = half == 0 ? ctx : *ctx.otherHalf;
            state.laneHalf = half;
            state.laneValueShared = shared;
            if (half == 0 || (inst->Opcode() != IrOpcode::Barrier && inst->Opcode() != IrOpcode::MeshAllocate)) {
                if ((state.bdaFaultMasksWrites || state.endedWavesStay) && WritesGuestState(inst->Opcode())) EmitUnlessInvocationFaulted(lane, functionState, *inst);
                else EmitStructuredInstruction(lane, functionState, *inst);
            }
        }
        state.laneHalf = 0;
        state.laneValueShared = false;
        if (WritesGuestState(inst->Opcode()) || inst->Opcode() == IrOpcode::Barrier) state.bindlessBlockProbes.clear();
    }
    EmitBindlessEntryProbes(ctx);
}

void PatchStructuredPhis(SpirvValueEmitContext& ctx, StructuredFunctionState& functionState) {
    for (const SpirvDeferredPhiPatch& deferred : functionState.deferredPhis) {
        SpirvValueEmitContext& lane = deferred.half == 0 ? ctx : *ctx.otherHalf;
        for (std::size_t index = 0; index < deferred.instruction->ArgumentCount(); index++) {
            const IrBlock* predecessor = deferred.instruction->PhiBlock(index);
            const auto found = functionState.blockExitLabels.find(predecessor);
            if (found == functionState.blockExitLabels.end()) {
                ctx.Fail(*deferred.instruction, "has a predecessor that was not emitted");
            }
            ctx.state.module.PatchDeferredPhi(deferred.phi, index, lane.Def(deferred.instruction->Argument(index)), found->second);
        }
    }
    for (const SpirvDeferredLanePhiPatch& deferred : functionState.deferredLanePhis) {
        for (std::size_t index = 0; index < deferred.low->ArgumentCount(); ++index) {
            const IrBlock* predecessor = deferred.low->PhiBlock(index);
            const auto found = functionState.blockExitLabels.find(predecessor);
            if (found == functionState.blockExitLabels.end()) {
                ctx.Fail(*deferred.low, "has a predecessor that was not emitted");
            }
            const IrValue* inLo = deferred.low->Argument(index)->Resolve();
            const IrValue* inHi = deferred.high->Argument(index)->Resolve();
            std::uint32_t boolId = 0;
            if (inLo->HasImmediate()) boolId = ConstantBool(ctx.state, foldImmediate(inLo, 0xffffffffu));
            else if (const auto* ballot = ballotOfWords(inLo, inHi)) boolId = ctx.Def(ballot->Argument(0)->Resolve());
            else {
                const auto foldedIt = ctx.state.laneFoldBoolIds.find(inLo);
                if (foldedIt == ctx.state.laneFoldBoolIds.end()) ctx.Fail(*deferred.low, "missing lane-folded Phi incoming");
                boolId = foldedIt->second;
            }
            ctx.state.module.PatchDeferredPhi(deferred.phi, index, boolId, found->second);
        }
    }
}

bool CommunicatesThroughMemory(IrOpcode opcode) {
    const auto buffer = BufferAccessOf(opcode);
    const auto address = AddressOpcodeInfoOf(opcode).access;
    const auto image = ImageOpcodeInfoOf(opcode).access;
    return SharedAccessOf(opcode) != SharedAccess::None || buffer == BufferAccess::Write || buffer == BufferAccess::Atomic || address == AddressAccess::Write || address == AddressAccess::Atomic || image == ImageAccess::Write || image == ImageAccess::Atomic;
}

bool AccessesMemory(IrOpcode opcode) {
    return opcode == IrOpcode::ReadConst || opcode == IrOpcode::ReadConstBuffer || SharedAccessOf(opcode) != SharedAccess::None || BufferAccessOf(opcode) != BufferAccess::None || AddressOpcodeInfoOf(opcode).access != AddressAccess::None || ImageOpcodeInfoOf(opcode).access != ImageAccess::None;
}

bool PrecedesEveryMemoryAccess(const IrProgram& program, const IrValue& barrier) {
    const auto& blocks = program.BlockOrder();
    const IrBlock* block = blocks.empty() ? nullptr : blocks.front();
    for (std::size_t steps = 0; block != nullptr && steps < blocks.size(); ++steps) {
        for (const auto* instruction : block->Instructions()) {
            if (instruction == &barrier) return true;
            if (AccessesMemory(instruction->Opcode())) return false;
        }
        if (block->Successors().size() != 1u) return false;
        block = block->Successors().front();
        if (block->Predecessors().size() != 1u) return false;
    }
    return false;
}

}

bool isSelectOpcode(IrOpcode op) {
    return op == IrOpcode::Select || op == IrOpcode::SelectU1 || op == IrOpcode::SelectF32 || op == IrOpcode::SelectU32;
}

bool isCrossLaneOrBarrierOpcode(const SpirvEmitterState& state, const IrValue* inst, bool allowUniformReadFirstLane, const std::unordered_set<const IrValue*>* uniformValues) {
    switch (inst->Opcode()) {
        case IrOpcode::ReadFirstLane: {
            if (!allowUniformReadFirstLane || uniformValues == nullptr) return true;
            const IrValue* src = inst->ArgumentCount() > 0u ? inst->Argument(0)->Resolve() : nullptr;
            return src == nullptr || (!src->HasImmediate() && !uniformValues->contains(src));
        }
        case IrOpcode::Barrier:
        case IrOpcode::ReadLane:
        case IrOpcode::WriteLane:
        case IrOpcode::DppMoveU32:
        case IrOpcode::DppUpdateU32:
        case IrOpcode::Permlane16U32:
        case IrOpcode::BpermuteU32:
        case IrOpcode::PermuteU32:
        case IrOpcode::SwizzleU32:
        case IrOpcode::HalfSwapU32:
        case IrOpcode::WqmU64:
        case IrOpcode::WindowLaneGuard:
        case IrOpcode::GetExec:
        case IrOpcode::SetExec:
        case IrOpcode::GetExecLo:
        case IrOpcode::SetExecLo:
        case IrOpcode::GetExecHi:
        case IrOpcode::SetExecHi:
        case IrOpcode::UnlinkedCall:
            return true;
        case IrOpcode::Ballot:
        case IrOpcode::LaneId:
            return !state.laneFoldSkip.contains(inst);
        default:
            return false;
    }
}

struct WaveMaskAnalyzer {
    struct BoolExpr {
        const IrValue* lo = nullptr;
        const IrValue* hi = nullptr;
        bool valid() const noexcept { return lo != nullptr; }
        bool operator==(const BoolExpr& o) const noexcept { return lo == o.lo && hi == o.hi; }
    };
    struct BoolExprHash {
        std::size_t operator()(const BoolExpr& e) const noexcept {
            return std::hash<std::uintptr_t>{}(reinterpret_cast<std::uintptr_t>(e.lo)) ^
                   (std::hash<std::uintptr_t>{}(reinterpret_cast<std::uintptr_t>(e.hi)) * 0x9e3779b97f4a7c15ull);
        }
    };
    using BoolSet = std::unordered_set<BoolExpr, BoolExprHash>;
    enum class BoolKind { Other, Not, And, Or, Select, Phi };
    struct BoolDecomp {
        BoolKind kind = BoolKind::Other;
        BoolExpr a{};
        BoolExpr b{};
        BoolExpr cond{};
    };
    struct SelectionCandidate {
        const IrBlock* block = nullptr;
        const BlockInfo* info = nullptr;
        const IrBlock* merge = nullptr;
        std::unordered_set<const IrBlock*> inside;
        BoolExpr enterMask{};
    };

    SpirvEmitterState& state;
    bool hasLdsWrite = false;
    std::unordered_map<const IrBlock*, const BlockInfo*> blockInfoMap;
    BoolExpr assumedFrom{};
    BoolExpr assumedTo{};

    WaveMaskAnalyzer(SpirvEmitterState& s, bool ldsWrite) : state(s), hasLdsWrite(ldsWrite) {
        const auto& blocks = state.program.BlockOrder();
        const auto& blockInfo = state.program.Metadata().blockInfo;
        blockInfoMap.reserve(blocks.size());
        for (std::size_t i = 0; i < blocks.size() && i < blockInfo.size(); ++i) {
            if (blocks[i] != nullptr) blockInfoMap.emplace(blocks[i], &blockInfo[i]);
        }
    }

    static std::unordered_set<const IrBlock*> collectRegion(std::span<const IrBlock* const> starts, const IrBlock* stopBlock) {
        std::unordered_set<const IrBlock*> inside;
        std::vector<const IrBlock*> stack;
        for (const IrBlock* start : starts) {
            if (start != nullptr && start != stopBlock && inside.insert(start).second) stack.push_back(start);
        }
        while (!stack.empty()) {
            const IrBlock* current = stack.back();
            stack.pop_back();
            for (const IrBlock* succ : current->Successors()) {
                if (succ != nullptr && succ != stopBlock && inside.insert(succ).second) stack.push_back(succ);
            }
        }
        return inside;
    }

    bool isSafeLiveOut(const IrValue* inst, const std::unordered_set<const IrBlock*>& inside) const {
        if (state.laneFoldSkip.contains(inst) || state.laneFoldRoots.contains(inst) || isSelectOpcode(inst->Opcode())) return true;
        if (inst->Opcode() != IrOpcode::Phi) return false;
        for (std::size_t a = 0; a < inst->ArgumentCount(); ++a) {
            const IrValue* arg = inst->Argument(a)->Resolve();
            if (arg->HasImmediate()) continue;
            if (inside.contains(arg->Parent()) && !isSelectOpcode(arg->Opcode())) return false;
        }
        return true;
    }

    BoolExpr normalizeBool(BoolExpr e) const {
        for (std::uint32_t step = 0; step < 16u && e.lo != nullptr; ++step) {
            e.lo = e.lo->Resolve();
            if (e.hi != nullptr) {
                e.hi = e.hi->Resolve();
                if (const auto* ballot = ballotOfWords(e.lo, e.hi)) {
                    e = {ballot->Argument(0)->Resolve(), nullptr};
                    continue;
                }
                break;
            }
            if (const auto found = state.laneFoldRoots.find(e.lo); found != state.laneFoldRoots.end()) {
                e = {found->second.first->Resolve(), found->second.second->Resolve()};
                continue;
            }
            if (e.lo->Opcode() == IrOpcode::LogicalNot && e.lo->ArgumentCount() == 1u) {
                const IrValue* inner = e.lo->Argument(0)->Resolve();
                if (inner->Opcode() == IrOpcode::LogicalNot && inner->ArgumentCount() == 1u) {
                    e = {inner->Argument(0)->Resolve(), nullptr};
                    continue;
                }
            }
            break;
        }
        return e;
    }

    BoolDecomp decomposeBool(BoolExpr e) const {
        e = normalizeBool(e);
        if (!e.valid() || e.lo->HasImmediate()) return {};
        if (e.hi == nullptr) {
            switch (e.lo->Opcode()) {
                case IrOpcode::LogicalNot:
                    if (e.lo->ArgumentCount() == 1u) return {BoolKind::Not, normalizeBool({e.lo->Argument(0), nullptr}), {}, {}};
                    return {};
                case IrOpcode::LogicalAnd:
                    if (e.lo->ArgumentCount() == 2u) return {BoolKind::And, normalizeBool({e.lo->Argument(0), nullptr}), normalizeBool({e.lo->Argument(1), nullptr}), {}};
                    return {};
                case IrOpcode::LogicalOr:
                    if (e.lo->ArgumentCount() == 2u) return {BoolKind::Or, normalizeBool({e.lo->Argument(0), nullptr}), normalizeBool({e.lo->Argument(1), nullptr}), {}};
                    return {};
                case IrOpcode::SelectU1:
                    if (e.lo->ArgumentCount() == 3u) return {BoolKind::Select, normalizeBool({e.lo->Argument(1), nullptr}), normalizeBool({e.lo->Argument(2), nullptr}), normalizeBool({e.lo->Argument(0), nullptr})};
                    return {};
                case IrOpcode::Phi:
                    return {BoolKind::Phi, {}, {}, {}};
                default:
                    return {};
            }
        }
        if (e.hi->HasImmediate() || e.lo->Opcode() != e.hi->Opcode() || e.lo->ArgumentCount() != e.hi->ArgumentCount()) return {};
        switch (e.lo->Opcode()) {
            case IrOpcode::BitwiseNot32:
                if (e.lo->ArgumentCount() == 1u) return {BoolKind::Not, normalizeBool({e.lo->Argument(0), e.hi->Argument(0)}), {}, {}};
                return {};
            case IrOpcode::BitwiseAnd32:
                if (e.lo->ArgumentCount() == 2u) return {BoolKind::And, normalizeBool({e.lo->Argument(0), e.hi->Argument(0)}), normalizeBool({e.lo->Argument(1), e.hi->Argument(1)}), {}};
                return {};
            case IrOpcode::BitwiseOr32:
                if (e.lo->ArgumentCount() == 2u) return {BoolKind::Or, normalizeBool({e.lo->Argument(0), e.hi->Argument(0)}), normalizeBool({e.lo->Argument(1), e.hi->Argument(1)}), {}};
                return {};
            case IrOpcode::SelectU32:
                if (e.lo->ArgumentCount() == 3u && e.lo->Argument(0)->Resolve() == e.hi->Argument(0)->Resolve()) {
                    return {BoolKind::Select, normalizeBool({e.lo->Argument(1), e.hi->Argument(1)}), normalizeBool({e.lo->Argument(2), e.hi->Argument(2)}), normalizeBool({e.lo->Argument(0), nullptr})};
                }
                return {};
            case IrOpcode::Phi:
                if (e.lo->Parent() != e.hi->Parent() || e.lo->ArgumentCount() == 0u) return {};
                for (std::size_t idx = 0; idx < e.lo->ArgumentCount(); ++idx) {
                    if (e.lo->PhiBlock(idx) != e.hi->PhiBlock(idx)) return {};
                }
                return {BoolKind::Phi, {}, {}, {}};
            default:
                return {};
        }
    }

    std::optional<bool> boolConstDepth(BoolExpr e, std::uint32_t depth) const {
        e = normalizeBool(e);
        if (!e.valid() || depth > 12u) return std::nullopt;
        if (e.hi == nullptr) {
            if (e.lo->HasImmediate() && e.lo->Type() == IrType::Bool) return e.lo->ImmediateBool();
        } else if (e.lo->HasImmediate() && e.hi->HasImmediate()) {
            if (foldImmediate(e.lo, 0u) && foldImmediate(e.hi, 0u)) return false;
            if (foldImmediate(e.lo, 0xffffffffu) && foldImmediate(e.hi, 0xffffffffu)) return true;
        }
        const auto d = decomposeBool(e);
        if (d.kind == BoolKind::Not) {
            if (const auto ca = boolConstDepth(d.a, depth + 1u)) return !*ca;
            return std::nullopt;
        }
        if (d.kind == BoolKind::And) {
            const auto ca = boolConstDepth(d.a, depth + 1u);
            if (ca && !*ca) return false;
            const auto cb = boolConstDepth(d.b, depth + 1u);
            if (cb && !*cb) return false;
            if (ca && cb) return *ca && *cb;
            return std::nullopt;
        }
        if (d.kind == BoolKind::Or) {
            const auto ca = boolConstDepth(d.a, depth + 1u);
            if (ca && *ca) return true;
            const auto cb = boolConstDepth(d.b, depth + 1u);
            if (cb && *cb) return true;
            if (ca && cb) return *ca || *cb;
            return std::nullopt;
        }
        if (d.kind == BoolKind::Select) {
            if (const auto cc = boolConstDepth(d.cond, depth + 1u)) return boolConstDepth(*cc ? d.a : d.b, depth + 1u);
            const auto ca = boolConstDepth(d.a, depth + 1u);
            const auto cb = boolConstDepth(d.b, depth + 1u);
            if (ca && cb && *ca == *cb) return *ca;
            return std::nullopt;
        }
        return std::nullopt;
    }

    std::optional<bool> boolConst(BoolExpr e) const { return boolConstDepth(e, 0u); }

    BoolExpr boolPhiArg(BoolExpr phi, std::size_t idx) const {
        return phi.hi == nullptr ? normalizeBool({phi.lo->Argument(idx), nullptr}) : normalizeBool({phi.lo->Argument(idx), phi.hi->Argument(idx)});
    }

    bool sameBoolDepth(BoolExpr a, BoolExpr b, std::uint32_t depth) const {
        a = normalizeBool(a);
        b = normalizeBool(b);
        if (!a.valid() || !b.valid()) return false;
        if (a == b) return true;
        if (const auto ca = boolConst(a), cb = boolConst(b); ca && cb) return *ca == *cb;
        if (depth > 6u) return false;
        const auto da = decomposeBool(a);
        const auto db = decomposeBool(b);
        if (da.kind == BoolKind::Other || da.kind != db.kind) return false;
        switch (da.kind) {
            case BoolKind::Not: return sameBoolDepth(da.a, db.a, depth + 1u);
            case BoolKind::And:
            case BoolKind::Or:
                return (sameBoolDepth(da.a, db.a, depth + 1u) && sameBoolDepth(da.b, db.b, depth + 1u)) ||
                       (sameBoolDepth(da.a, db.b, depth + 1u) && sameBoolDepth(da.b, db.a, depth + 1u));
            case BoolKind::Select:
                return sameBoolDepth(da.cond, db.cond, depth + 1u) && sameBoolDepth(da.a, db.a, depth + 1u) && sameBoolDepth(da.b, db.b, depth + 1u);
            case BoolKind::Phi:
                if (a.lo->Parent() != b.lo->Parent() || a.lo->ArgumentCount() != b.lo->ArgumentCount() || a.lo->ArgumentCount() == 0u) return false;
                for (std::size_t idx = 0; idx < a.lo->ArgumentCount(); ++idx) {
                    if (a.lo->PhiBlock(idx) != b.lo->PhiBlock(idx)) return false;
                    if (boolPhiArg(a, idx) != boolPhiArg(b, idx)) return false;
                }
                return true;
            default:
                return false;
        }
    }

    bool sameValueDepth(const IrValue* a, const IrValue* b, std::uint32_t depth) const {
        if (a == b) return true;
        if (a == nullptr || b == nullptr || a->Type() != b->Type() || depth > 6u) return false;
        a = a->Resolve();
        b = b->Resolve();
        if (a == b) return true;
        if (a->Type() == IrType::Bool) return sameBoolDepth({a, nullptr}, {b, nullptr}, depth);
        if (a->HasImmediate() && b->HasImmediate()) {
            switch (a->Type()) {
                case IrType::U8: return a->ImmediateU8() == b->ImmediateU8();
                case IrType::U16: return a->ImmediateU16() == b->ImmediateU16();
                case IrType::U32: return a->ImmediateU32() == b->ImmediateU32();
                case IrType::U64: return a->ImmediateU64() == b->ImmediateU64();
                case IrType::F16: return a->ImmediateF16Bits() == b->ImmediateF16Bits();
                case IrType::F32: return std::bit_cast<std::uint32_t>(a->ImmediateF32()) == std::bit_cast<std::uint32_t>(b->ImmediateF32());
                default: return false;
            }
        }
        if (a->HasImmediate() || b->HasImmediate() || a->Opcode() != b->Opcode() || a->ArgumentCount() != b->ArgumentCount()) return false;
        if (a->Opcode() == IrOpcode::Phi) {
            if (a->Parent() != b->Parent() || a->ArgumentCount() == 0u) return false;
            for (std::size_t idx = 0; idx < a->ArgumentCount(); ++idx) {
                if (a->PhiBlock(idx) != b->PhiBlock(idx) || a->Argument(idx)->Resolve() != b->Argument(idx)->Resolve()) return false;
            }
            return true;
        }
        if (isSelectOpcode(a->Opcode())) {
            for (std::size_t idx = 0; idx < a->ArgumentCount(); ++idx) {
                if (!sameValueDepth(a->Argument(idx), b->Argument(idx), depth + 1u)) return false;
            }
            return true;
        }
        return false;
    }

    bool sameBool(BoolExpr a, BoolExpr b) const { return sameBoolDepth(a, b, 0u); }
    bool sameValue(const IrValue* a, const IrValue* b) const { return sameValueDepth(a, b, 0u); }

    BoolExpr enterMaskForBranch(const BlockInfo& info, const IrBlock* skipTarget) const {
        if (!IsWaveMaskBranch(info.terminator.condition) || info.condition == nullptr) return {};
        const IrBlock* trueTarget = TargetBlock(state.program, info.terminator.trueBlock);
        const IrBlock* falseTarget = TargetBlock(state.program, info.terminator.falseBlock);
        const BoolExpr cond = normalizeBool({info.condition, nullptr});
        if (falseTarget == skipTarget && trueTarget != skipTarget) return cond;
        if (trueTarget == skipTarget && falseTarget != skipTarget) {
            const auto dc = decomposeBool(cond);
            if (dc.kind == BoolKind::Not) return dc.a;
            return {};
        }
        return {};
    }

    bool impliesBool(BoolExpr pred, BoolExpr mask, BoolSet& seen, std::uint32_t depth, bool useAssumed = true) const {
        pred = normalizeBool(pred);
        mask = normalizeBool(mask);
        if (!pred.valid() || !mask.valid() || depth > 20u) return false;
        if (sameBool(pred, mask)) return true;
        if (useAssumed && assumedFrom.valid() && assumedTo.valid() && sameBool(mask, assumedTo)) {
            if (sameBool(pred, assumedFrom)) return true;
            BoolSet sF = seen;
            if (impliesBool(pred, assumedFrom, sF, depth + 1u, false)) return true;
        }
        if (const auto cp = boolConst(pred)) return !*cp;
        const auto dp = decomposeBool(pred);
        if (dp.kind == BoolKind::Not) {
            const auto di = decomposeBool(dp.a);
            if (di.kind == BoolKind::Not && impliesBool(di.a, mask, seen, depth + 1u, useAssumed)) return true;
        } else if (dp.kind == BoolKind::And) {
            if (impliesBool(dp.a, mask, seen, depth + 1u, useAssumed) || impliesBool(dp.b, mask, seen, depth + 1u, useAssumed)) return true;
        } else if (dp.kind == BoolKind::Select) {
            if (const auto cf = boolConst(dp.b); cf && !*cf && impliesBool(dp.cond, mask, seen, depth + 1u, useAssumed)) return true;
            if (impliesBool(dp.a, mask, seen, depth + 1u, useAssumed) && impliesBool(dp.b, mask, seen, depth + 1u, useAssumed)) return true;
        } else if (dp.kind == BoolKind::Phi) {
            if (!seen.insert(pred).second) return true;
            bool allImply = true;
            for (std::size_t a = 0; a < pred.lo->ArgumentCount(); ++a) {
                if (!impliesBool(boolPhiArg(pred, a), mask, seen, depth + 1u, useAssumed)) {
                    allImply = false;
                    break;
                }
            }
            if (allImply) return true;
        }
        const auto dm = decomposeBool(mask);
        if (dm.kind == BoolKind::And) {
            BoolSet sA = seen;
            BoolSet sB = seen;
            if (impliesBool(pred, dm.a, sA, depth + 1u, useAssumed) && impliesBool(pred, dm.b, sB, depth + 1u, useAssumed)) return true;
        }
        return false;
    }

    bool isTrueWhenInactiveBool(BoolExpr val, BoolExpr mask, BoolSet& seen, std::uint32_t depth) const {
        val = normalizeBool(val);
        mask = normalizeBool(mask);
        if (!val.valid() || !mask.valid() || depth > 20u) return false;
        if (const auto cv = boolConst(val)) return *cv;
        const auto dv = decomposeBool(val);
        if (dv.kind == BoolKind::Not) {
            BoolSet mSeen;
            return impliesBool(dv.a, mask, mSeen, 0u);
        }
        if (dv.kind == BoolKind::Or) {
            return isTrueWhenInactiveBool(dv.a, mask, seen, depth + 1u) || isTrueWhenInactiveBool(dv.b, mask, seen, depth + 1u);
        }
        if (dv.kind == BoolKind::And) {
            return isTrueWhenInactiveBool(dv.a, mask, seen, depth + 1u) && isTrueWhenInactiveBool(dv.b, mask, seen, depth + 1u);
        }
        if (dv.kind == BoolKind::Select) {
            return isTrueWhenInactiveBool(dv.a, mask, seen, depth + 1u) && isTrueWhenInactiveBool(dv.b, mask, seen, depth + 1u);
        }
        if (dv.kind == BoolKind::Phi) {
            if (!seen.insert(val).second) return true;
            for (std::size_t a = 0; a < val.lo->ArgumentCount(); ++a) {
                if (!isTrueWhenInactiveBool(boolPhiArg(val, a), mask, seen, depth + 1u)) return false;
            }
            return true;
        }
        return false;
    }

    bool isSameHeaderBackSelectBool(const BoolDecomp& ds, const std::unordered_set<const IrBlock*>& inside) const {
        if (ds.kind != BoolKind::Select) return false;
        const auto dc = decomposeBool(ds.cond);
        const auto dt = decomposeBool(ds.a);
        const auto df = decomposeBool(ds.b);
        if (dc.kind != BoolKind::Phi || dt.kind != BoolKind::Phi || df.kind != BoolKind::Phi) return false;
        const IrBlock* hdr = ds.cond.lo->Parent();
        if (hdr == nullptr || ds.a.lo->Parent() != hdr || ds.b.lo->Parent() != hdr || !inside.contains(hdr)) return false;
        const std::size_t cnt = ds.cond.lo->ArgumentCount();
        if (cnt == 0u || ds.a.lo->ArgumentCount() != cnt || ds.b.lo->ArgumentCount() != cnt) return false;
        bool hasIn = false;
        bool hasOut = false;
        for (std::size_t a = 0; a < cnt; ++a) {
            const IrBlock* pred = ds.cond.lo->PhiBlock(a);
            if (ds.a.lo->PhiBlock(a) != pred || ds.b.lo->PhiBlock(a) != pred) return false;
            const auto cc = boolConst(boolPhiArg(ds.cond, a));
            if (!cc) return false;
            if (inside.contains(pred)) {
                if (!*cc || !sameBool(boolPhiArg(ds.a, a), boolPhiArg(ds.b, a))) return false;
                hasIn = true;
            } else {
                if (*cc) return false;
                hasOut = true;
            }
        }
        return hasIn && hasOut;
    }

    bool reducesBoolToWhenInactive(BoolExpr value, BoolExpr fallback, BoolExpr mask, const std::unordered_set<const IrBlock*>& inside, BoolSet& seen, std::uint32_t depth) const {
        value = normalizeBool(value);
        fallback = normalizeBool(fallback);
        mask = normalizeBool(mask);
        if (!value.valid() || !fallback.valid() || !mask.valid() || depth > 24u) return false;
        if (sameBool(value, fallback)) return true;
        {
            BoolSet sVal;
            BoolSet sFb;
            if (impliesBool(value, mask, sVal, 0u) && impliesBool(fallback, mask, sFb, 0u)) return true;
        }
        const auto dv = decomposeBool(value);
        if (dv.kind == BoolKind::And) {
            BoolSet tSeen0;
            if (isTrueWhenInactiveBool(dv.b, mask, tSeen0, 0u) && reducesBoolToWhenInactive(dv.a, fallback, mask, inside, seen, depth + 1u)) return true;
            BoolSet tSeen1;
            if (isTrueWhenInactiveBool(dv.a, mask, tSeen1, 0u) && reducesBoolToWhenInactive(dv.b, fallback, mask, inside, seen, depth + 1u)) return true;
        }
        if (dv.kind == BoolKind::Select) {
            if (isSameHeaderBackSelectBool(dv, inside)) {
                return reducesBoolToWhenInactive(dv.b, fallback, mask, inside, seen, depth + 1u);
            }
            BoolSet mSeen;
            if (impliesBool(dv.cond, mask, mSeen, 0u)) {
                return reducesBoolToWhenInactive(dv.b, fallback, mask, inside, seen, depth + 1u);
            }
            return reducesBoolToWhenInactive(dv.a, fallback, mask, inside, seen, depth + 1u) &&
                   reducesBoolToWhenInactive(dv.b, fallback, mask, inside, seen, depth + 1u);
        }
        if (dv.kind == BoolKind::Phi && inside.contains(value.lo->Parent())) {
            if (!seen.insert(value).second) return true;
            for (std::size_t a = 0; a < value.lo->ArgumentCount(); ++a) {
                if (!reducesBoolToWhenInactive(boolPhiArg(value, a), fallback, mask, inside, seen, depth + 1u)) return false;
            }
            return true;
        }
        return false;
    }

    bool reducesToWhenInactive(const IrValue* value, const IrValue* fallback, BoolExpr mask, const std::unordered_set<const IrBlock*>& inside, std::unordered_set<const IrValue*>& seen, std::uint32_t depth) const {
        if (value == nullptr || fallback == nullptr || !mask.valid() || depth > 24u) return false;
        value = value->Resolve();
        fallback = fallback->Resolve();
        if (sameValue(value, fallback)) return true;
        if (value->Type() == IrType::Bool && fallback->Type() == IrType::Bool) {
            BoolSet bSeen;
            if (reducesBoolToWhenInactive({value, nullptr}, {fallback, nullptr}, mask, inside, bSeen, 0u)) return true;
        }
        if (isSelectOpcode(value->Opcode()) && value->ArgumentCount() == 3u) {
            BoolSet maskSeen;
            if (impliesBool({value->Argument(0), nullptr}, mask, maskSeen, 0u)) {
                return reducesToWhenInactive(value->Argument(2), fallback, mask, inside, seen, depth + 1u);
            }
            return reducesToWhenInactive(value->Argument(1), fallback, mask, inside, seen, depth + 1u) &&
                   reducesToWhenInactive(value->Argument(2), fallback, mask, inside, seen, depth + 1u);
        }
        if (value->Opcode() == IrOpcode::Phi && inside.contains(value->Parent())) {
            if (!seen.insert(value).second) return true;
            for (std::size_t a = 0; a < value->ArgumentCount(); ++a) {
                if (!reducesToWhenInactive(value->Argument(a), fallback, mask, inside, seen, depth + 1u)) return false;
            }
            return true;
        }
        return false;
    }

    bool checkSelectionRegion(const std::unordered_set<const IrBlock*>& inside, const IrBlock* merge, BoolExpr enterMask) const {
        for (const IrBlock* b : inside) {
            for (const IrValue* inst : b->Instructions()) {
                if (inst->Opcode() == IrOpcode::Barrier || (hasLdsWrite && SharedAccessOf(inst->Opcode()) != SharedAccess::None)) return false;
                for (const IrValue* user : inst->Uses()) {
                    if (inside.contains(user->Parent())) continue;
                    if (user->Parent() == merge && user->Opcode() == IrOpcode::Phi && enterMask.valid()) continue;
                    if (!isSafeLiveOut(inst, inside)) return false;
                }
            }
        }
        for (const IrValue* inst : merge->Instructions()) {
            if (inst->Opcode() != IrOpcode::Phi) break;
            if (state.laneFoldSkip.contains(inst) || state.laneFoldRoots.contains(inst)) continue;
            const IrValue* first = nullptr;
            bool allSame = true;
            bool allSelect = true;
            for (std::size_t a = 0; a < inst->ArgumentCount(); ++a) {
                const IrValue* arg = inst->Argument(a)->Resolve();
                if (first == nullptr) first = arg;
                else if (!sameValue(arg, first)) allSame = false;
                if (arg->HasImmediate() || !isSelectOpcode(arg->Opcode())) allSelect = false;
            }
            if (allSame || allSelect) continue;
            if (!enterMask.valid()) return false;
            const IrValue* skipVal = nullptr;
            bool hasSkip = false;
            bool sameSkip = true;
            for (std::size_t a = 0; a < inst->ArgumentCount(); ++a) {
                if (inside.contains(inst->PhiBlock(a))) continue;
                const IrValue* arg = inst->Argument(a)->Resolve();
                if (!hasSkip) {
                    skipVal = arg;
                    hasSkip = true;
                } else if (!sameValue(arg, skipVal)) {
                    sameSkip = false;
                }
            }
            if (!hasSkip || !sameSkip) return false;
            for (std::size_t a = 0; a < inst->ArgumentCount(); ++a) {
                if (!inside.contains(inst->PhiBlock(a))) continue;
                std::unordered_set<const IrValue*> seen;
                if (!reducesToWhenInactive(inst->Argument(a), skipVal, enterMask, inside, seen, 0u)) return false;
            }
        }
        return true;
    }

    bool checkLoopRegion(const IrBlock* header, const std::unordered_set<const IrBlock*>& inside, const IrBlock* merge, const IrBlock* cont, std::unordered_set<const IrBlock*>& validatedBreaks) {
        std::vector<std::pair<const IrBlock*, BoolExpr>> waveExits;
        for (const IrBlock* b : inside) {
            const auto found = blockInfoMap.find(b);
            if (found == blockInfoMap.end()) continue;
            const BlockInfo& bInfo = *found->second;
            if (!IsWaveMaskBranch(bInfo.terminator.condition)) continue;
            const IrBlock* tTarget = TargetBlock(state.program, bInfo.terminator.trueBlock);
            const IrBlock* fTarget = TargetBlock(state.program, bInfo.terminator.falseBlock);
            if (tTarget == merge || fTarget == merge) {
                const BoolExpr stay = enterMaskForBranch(bInfo, merge);
                if (!stay.valid()) return false;
                waveExits.emplace_back(b, stay);
            } else if (cont != nullptr && (tTarget == cont || fTarget == cont) && bInfo.terminator.mergeBlock == InvalidControlFlowId) {
                return false;
            }
        }
        if (waveExits.empty()) return true;
        for (const IrBlock* b : inside) {
            for (const IrValue* inst : b->Instructions()) {
                if (inst->Opcode() == IrOpcode::Barrier || (hasLdsWrite && SharedAccessOf(inst->Opcode()) != SharedAccess::None)) return false;
            }
        }
        const IrBlock* bodyEntry = (header->Successors().size() == 1u && inside.contains(header->Successors().front())) ? header->Successors().front() : nullptr;
        const auto singleHeaderBack = [&](const IrValue* hPhi) -> const IrValue* {
            const IrValue* back = nullptr;
            for (std::size_t a = 0; a < hPhi->ArgumentCount(); ++a) {
                if (!inside.contains(hPhi->PhiBlock(a))) continue;
                const IrValue* arg = hPhi->Argument(a)->Resolve();
                if (back == nullptr) back = arg;
                else if (back != arg) return nullptr;
            }
            return back;
        };
        const auto singleHeaderBackBool = [&](BoolExpr hPhi) -> BoolExpr {
            const IrValue* loBack = singleHeaderBack(hPhi.lo);
            if (loBack == nullptr) return {};
            if (hPhi.hi == nullptr) return normalizeBool({loBack, nullptr});
            const IrValue* hiBack = singleHeaderBack(hPhi.hi);
            if (hiBack == nullptr) return {};
            return normalizeBool({loBack, hiBack});
        };
        const auto allOutsideTrueBool = [&](BoolExpr hPhi) -> bool {
            bool any = false;
            for (std::size_t a = 0; a < hPhi.lo->ArgumentCount(); ++a) {
                if (inside.contains(hPhi.lo->PhiBlock(a))) continue;
                const auto cc = boolConst(boolPhiArg(hPhi, a));
                if (!cc || !*cc) return false;
                any = true;
            }
            return any;
        };
        std::function<bool(BoolExpr, BoolExpr, BoolExpr, std::uint32_t)> impliesAssuming;
        impliesAssuming = [&](BoolExpr pred, BoolExpr target, BoolExpr assumed, std::uint32_t depth) -> bool {
            pred = normalizeBool(pred);
            target = normalizeBool(target);
            if (!pred.valid() || !target.valid() || depth > 12u) return false;
            if (assumed.valid() && sameBool(target, assumed)) return true;
            BoolSet s;
            if (impliesBool(pred, target, s, 0u)) return true;
            const auto dt = decomposeBool(target);
            if (dt.kind == BoolKind::And) {
                return impliesAssuming(pred, dt.a, assumed, depth + 1u) && impliesAssuming(pred, dt.b, assumed, depth + 1u);
            }
            return false;
        };
        std::vector<BoolExpr> headerBoolPhis;
        for (const IrValue* inst : header->Instructions()) {
            if (inst->Opcode() != IrOpcode::Phi) break;
            if (inst->Type() == IrType::Bool) headerBoolPhis.push_back({inst, nullptr});
            else if (const auto pairIt = state.laneFoldPhiPair.find(inst); pairIt != state.laneFoldPhiPair.end()) headerBoolPhis.push_back({inst, pairIt->second});
        }
        const auto preservesWhenInactive = [&](BoolExpr loopPhi, BoolExpr backVal) -> bool {
            std::function<bool(const IrValue*, std::uint32_t)> checkScalar;
            checkScalar = [&](const IrValue* v, std::uint32_t depth) -> bool {
                if (v == nullptr || depth > 8u) return false;
                v = v->Resolve();
                if (v->HasImmediate() || !inside.contains(v->Parent())) return true;
                for (const IrValue* hPhi : header->Instructions()) {
                    if (hPhi->Opcode() != IrOpcode::Phi) break;
                    const IrValue* hBack = singleHeaderBack(hPhi);
                    if (hBack == nullptr) continue;
                    std::unordered_set<const IrValue*> s1;
                    std::unordered_set<const IrValue*> s2;
                    if (reducesToWhenInactive(v, hPhi, loopPhi, inside, s1, 0u) && reducesToWhenInactive(hBack, v, backVal, inside, s2, 0u)) {
                        return true;
                    }
                }
                if (IrOpcodeHasSideEffects(v->Opcode()) || v->Opcode() == IrOpcode::Phi || v->ArgumentCount() == 0u) return false;
                for (std::size_t a = 0; a < v->ArgumentCount(); ++a) {
                    if (!checkScalar(v->Argument(a), depth + 1u)) return false;
                }
                return true;
            };
            std::function<bool(BoolExpr, std::uint32_t)> checkBool;
            checkBool = [&](BoolExpr v, std::uint32_t depth) -> bool {
                v = normalizeBool(v);
                if (!v.valid() || depth > 8u) return false;
                if (boolConst(v) || (!inside.contains(v.lo->Parent()) && (v.hi == nullptr || !inside.contains(v.hi->Parent())))) return true;
                for (const BoolExpr& hPhi : headerBoolPhis) {
                    const BoolExpr hBack = singleHeaderBackBool(hPhi);
                    if (!hBack.valid()) continue;
                    BoolSet s1;
                    BoolSet s2;
                    if (reducesBoolToWhenInactive(v, hPhi, loopPhi, inside, s1, 0u) && reducesBoolToWhenInactive(hBack, v, backVal, inside, s2, 0u)) {
                        return true;
                    }
                }
                const auto dv = decomposeBool(v);
                if (dv.kind == BoolKind::Not) return checkBool(dv.a, depth + 1u);
                if (dv.kind == BoolKind::And || dv.kind == BoolKind::Or) return checkBool(dv.a, depth + 1u) && checkBool(dv.b, depth + 1u);
                if (dv.kind == BoolKind::Select) return checkBool(dv.cond, depth + 1u) && checkBool(dv.a, depth + 1u) && checkBool(dv.b, depth + 1u);
                if (v.hi == nullptr) return checkScalar(v.lo, depth + 1u);
                return false;
            };
            return checkBool(backVal, 0u);
        };
        BoolExpr loopMask{};
        BoolExpr provenLoopBack{};
        for (const BoolExpr& cand : headerBoolPhis) {
            const BoolExpr back = singleHeaderBackBool(cand);
            if (!back.valid()) continue;
            bool headerExitsOnLoopMask = false;
            for (const auto& [exitBlock, stay] : waveExits) {
                if ((exitBlock == header || exitBlock == bodyEntry) && sameBool(stay, cand)) {
                    headerExitsOnLoopMask = true;
                    break;
                }
            }
            BoolSet monoSeen;
            bool monotonic = impliesBool(back, cand, monoSeen, 0u);
            bool preserved = false;
            if (!monotonic && headerExitsOnLoopMask && allOutsideTrueBool(cand)) {
                preserved = preservesWhenInactive(cand, back);
                monotonic = preserved;
            }
            if (!monotonic) continue;
            bool coversAll = true;
            for (const auto& [exitBlock, stay] : waveExits) {
                BoolSet s2;
                if (!impliesAssuming(back, stay, headerExitsOnLoopMask ? cand : BoolExpr{}, 0u) || (!headerExitsOnLoopMask && !impliesBool(stay, cand, s2, 0u))) {
                    coversAll = false;
                    break;
                }
            }
            if (coversAll) {
                loopMask = cand;
                if (preserved) provenLoopBack = back;
                break;
            }
        }
        if (!loopMask.valid()) return false;
        struct AssumedScope {
            WaveMaskAnalyzer& owner;
            BoolExpr prevFrom;
            BoolExpr prevTo;
            AssumedScope(WaveMaskAnalyzer& o, BoolExpr from, BoolExpr to) : owner(o), prevFrom(o.assumedFrom), prevTo(o.assumedTo) {
                owner.assumedFrom = from;
                owner.assumedTo = to;
            }
            ~AssumedScope() {
                owner.assumedFrom = prevFrom;
                owner.assumedTo = prevTo;
            }
        } assumedScope(*this, provenLoopBack, provenLoopBack.valid() ? loopMask : BoolExpr{});
        const auto isInvariantHeaderPhi = [&](const IrValue* hPhi, const IrValue*& outBack) -> bool {
            if (hPhi == nullptr || hPhi->Opcode() != IrOpcode::Phi || hPhi->Parent() != header || !loopMask.valid()) return false;
            const IrValue* back = singleHeaderBack(hPhi);
            if (back == nullptr) return false;
            std::unordered_set<const IrValue*> seen;
            if (!reducesToWhenInactive(back, hPhi, loopMask, inside, seen, 0u)) return false;
            outBack = back;
            return true;
        };
        std::unordered_map<const IrBlock*, BoolExpr> exitStayMap;
        for (const auto& [exitBlock, stay] : waveExits) exitStayMap.emplace(exitBlock, stay);
        for (const IrBlock* b : inside) {
            for (const IrValue* inst : b->Instructions()) {
                for (const IrValue* user : inst->Uses()) {
                    if (inside.contains(user->Parent())) continue;
                    if (user->Parent() == merge && user->Opcode() == IrOpcode::Phi && loopMask.valid()) continue;
                    if (isSafeLiveOut(inst, inside)) continue;
                    const IrValue* hBack = nullptr;
                    if (!isInvariantHeaderPhi(inst, hBack)) return false;
                    for (const auto& [exitBlock, stay] : waveExits) {
                        std::unordered_set<const IrValue*> seen;
                        if (!reducesToWhenInactive(hBack, inst, stay, inside, seen, 0u)) return false;
                    }
                }
            }
        }
        for (const IrValue* inst : merge->Instructions()) {
            if (inst->Opcode() != IrOpcode::Phi) break;
            if (state.laneFoldSkip.contains(inst) || state.laneFoldRoots.contains(inst)) continue;
            const IrValue* first = nullptr;
            bool allSame = true;
            bool allSelect = true;
            for (std::size_t a = 0; a < inst->ArgumentCount(); ++a) {
                const IrValue* arg = inst->Argument(a)->Resolve();
                if (first == nullptr) first = arg;
                else if (!sameValue(arg, first)) allSame = false;
                if (arg->HasImmediate() || !isSelectOpcode(arg->Opcode())) allSelect = false;
            }
            if (allSame || allSelect) continue;
            if (!loopMask.valid()) return false;
            bool matched = false;
            for (const IrValue* hPhi : header->Instructions()) {
                if (hPhi->Opcode() != IrOpcode::Phi) break;
                const IrValue* hBack = nullptr;
                if (!isInvariantHeaderPhi(hPhi, hBack)) continue;
                bool edgesOk = true;
                for (std::size_t a = 0; a < inst->ArgumentCount(); ++a) {
                    const IrBlock* pred = inst->PhiBlock(a);
                    const IrValue* arg = inst->Argument(a)->Resolve();
                    if (!inside.contains(pred)) {
                        edgesOk = false;
                        break;
                    }
                    std::unordered_set<const IrValue*> sLoop;
                    if (!reducesToWhenInactive(arg, hPhi, loopMask, inside, sLoop, 0u)) {
                        edgesOk = false;
                        break;
                    }
                    if (const auto foundStay = exitStayMap.find(pred); foundStay != exitStayMap.end()) {
                        std::unordered_set<const IrValue*> sExit;
                        if (!reducesToWhenInactive(hBack, arg, foundStay->second, inside, sExit, 0u)) {
                            edgesOk = false;
                            break;
                        }
                    }
                }
                if (edgesOk) {
                    matched = true;
                    break;
                }
            }
            if (!matched) return false;
        }
        for (const auto& [exitBlock, stay] : waveExits) {
            const auto found = blockInfoMap.find(exitBlock);
            if (found != blockInfoMap.end() && found->second->terminator.mergeBlock == InvalidControlFlowId) {
                validatedBreaks.insert(exitBlock);
            }
        }
        return true;
    }
};

bool CanUseIndependentLane(SpirvEmitterState& state) {
    static const bool enabled = std::getenv("APS5_RECODE_NO_INDEPENDENT_LANE") == nullptr;
    if (!enabled) return false;
    if (state.program.Resources().stage != IrShaderStage::Compute || state.program.WaveSize() != 64u || state.hostSubgroupSize != 32u) return false;
    if (state.requirements.computeDerivatives || state.program.Metadata().splitState ||
        state.requirements.ldsLock || state.requirements.ldsBufferInt64Atomics ||
        state.requirements.bufferAtomicLocks || state.requirements.imageAtomicLocks) {
        return false;
    }
    const auto* workgroup = state.inputInfo.compute;
    const std::uint32_t threads = workgroup != nullptr ? std::max(workgroup->threadsNum[0], 1u) * std::max(workgroup->threadsNum[1], 1u) * std::max(workgroup->threadsNum[2], 1u) : 0u;
    const auto uniformValues = WaveUniformValues(state.program);
    bool hasLdsWrite = false;
    state.independentLane = true;
    state.laneFoldReady = false;
    prepareLaneFold(state);
    bool ok = true;
    for (const IrBlock* block : state.program.BlockOrder()) {
        if (block == nullptr) continue;
        for (const IrValue* inst : block->Instructions()) {
            const auto sharedAccess = SharedAccessOf(inst->Opcode());
            if (sharedAccess != SharedAccess::None && sharedAccess != SharedAccess::Read) {
                hasLdsWrite = true;
                if (threads == 0u || threads > state.program.WaveSize()) {
                    ok = false;
                    break;
                }
            }
            if (inst->Opcode() != IrOpcode::Barrier && isCrossLaneOrBarrierOpcode(state, inst, true, &uniformValues)) {
                ok = false;
                break;
            }
        }
        if (!ok) break;
    }
    if (ok) {
        const auto& blocks = state.program.BlockOrder();
        const auto& blockInfo = state.program.Metadata().blockInfo;
        if (blocks.size() != blockInfo.size()) {
            ok = false;
        } else {
            WaveMaskAnalyzer analyzer(state, hasLdsWrite);
            std::unordered_set<const IrBlock*> validatedBreaks;
            for (std::size_t i = 0; i < blocks.size() && ok; ++i) {
                if (blocks[i] == nullptr) continue;
                const auto& info = blockInfo[i];
                if (!info.terminator.loopHeader) continue;
                if (info.terminator.mergeBlock == InvalidControlFlowId) {
                    ok = false;
                    break;
                }
                const IrBlock* merge = TargetBlock(state.program, info.terminator.mergeBlock);
                const IrBlock* cont = info.terminator.continueBlock != InvalidControlFlowId ? TargetBlock(state.program, info.terminator.continueBlock) : nullptr;
                const std::array<const IrBlock*, 1> starts{blocks[i]};
                const auto inside = WaveMaskAnalyzer::collectRegion(starts, merge);
                bool hasWaveMaskBranch = false;
                for (const IrBlock* b : inside) {
                    const auto found = analyzer.blockInfoMap.find(b);
                    if (found != analyzer.blockInfoMap.end() && IsWaveMaskBranch(found->second->terminator.condition)) {
                        hasWaveMaskBranch = true;
                        break;
                    }
                }
                if (hasWaveMaskBranch && !analyzer.checkLoopRegion(blocks[i], inside, merge, cont, validatedBreaks)) ok = false;
            }
            std::vector<WaveMaskAnalyzer::SelectionCandidate> selections;
            for (std::size_t i = 0; i < blocks.size() && ok; ++i) {
                if (blocks[i] == nullptr) continue;
                const auto& info = blockInfo[i];
                if (info.terminator.loopHeader || !IsWaveMaskBranch(info.terminator.condition)) continue;
                if (validatedBreaks.contains(blocks[i])) continue;
                if (info.terminator.mergeBlock == InvalidControlFlowId) {
                    ok = false;
                    break;
                }
                const IrBlock* merge = TargetBlock(state.program, info.terminator.mergeBlock);
                const auto& succs = blocks[i]->Successors();
                std::vector<const IrBlock*> starts(succs.begin(), succs.end());
                auto inside = WaveMaskAnalyzer::collectRegion(starts, merge);
                const auto enterMask = analyzer.enterMaskForBranch(info, merge);
                selections.push_back({blocks[i], &info, merge, std::move(inside), enterMask});
            }
            std::ranges::stable_sort(selections, [](const auto& a, const auto& b) { return a.inside.size() > b.inside.size(); });
            std::vector<std::pair<const std::unordered_set<const IrBlock*>*, WaveMaskAnalyzer::BoolExpr>> validatedEnclosing;
            for (const auto& sel : selections) {
                if (!ok) break;
                bool impliedByEnclosing = false;
                if (sel.enterMask.valid()) {
                    for (const auto& [outerInside, outerMask] : validatedEnclosing) {
                        if (!outerMask.valid() || !outerInside->contains(sel.block)) continue;
                        WaveMaskAnalyzer::BoolSet seen;
                        if (analyzer.impliesBool(outerMask, sel.enterMask, seen, 0u)) {
                            impliedByEnclosing = true;
                            break;
                        }
                    }
                }
                if (impliedByEnclosing) {
                    for (const IrBlock* b : sel.inside) {
                        for (const IrValue* inst : b->Instructions()) {
                            if (inst->Opcode() == IrOpcode::Barrier || (hasLdsWrite && SharedAccessOf(inst->Opcode()) != SharedAccess::None)) {
                                ok = false;
                                break;
                            }
                        }
                        if (!ok) break;
                    }
                } else if (!analyzer.checkSelectionRegion(sel.inside, sel.merge, sel.enterMask)) {
                    ok = false;
                }
                if (ok) validatedEnclosing.emplace_back(&sel.inside, sel.enterMask);
            }
        }
    }
    if (!ok) {
        state.independentLane = false;
        state.laneFoldReady = false;
        state.laneFoldRoots.clear();
        state.laneFoldSkip.clear();
        state.laneFoldPhiPair.clear();
        state.laneFoldNodes.clear();
        state.laneFoldBoolIds.clear();
        return false;
    }
    return true;
}

void PlanIndependentSelectionBranches(SpirvEmitterState& state) {
    state.independentSelectionBlocks.clear();
    static const bool enabled = std::getenv("APS5_RECODE_NO_INDEPENDENT_LANE") == nullptr;
    if (!enabled || !state.spannedWave || state.independentLane || state.laneCount != 1u || state.program.WaveSize() != 64u) return;
    if (state.requirements.computeDerivatives || state.program.Metadata().splitState ||
        state.requirements.ldsLock || state.requirements.ldsBufferInt64Atomics ||
        state.requirements.bufferAtomicLocks || state.requirements.imageAtomicLocks) {
        return;
    }
    const auto& blocks = state.program.BlockOrder();
    const auto& blockInfo = state.program.Metadata().blockInfo;
    if (blocks.size() != blockInfo.size()) return;
    prepareLaneFold(state);
    WaveMaskAnalyzer analyzer(state, true);
    std::vector<WaveMaskAnalyzer::SelectionCandidate> selections;
    for (std::size_t i = 0; i < blocks.size(); ++i) {
        if (blocks[i] == nullptr) continue;
        const auto& info = blockInfo[i];
        if (info.terminator.kind != TerminatorKind::ConditionalBranch || info.terminator.loopHeader || !IsWaveMaskBranch(info.terminator.condition)) continue;
        if (info.terminator.mergeBlock == InvalidControlFlowId || info.terminator.trueBlock == info.terminator.falseBlock) continue;
        const IrBlock* merge = TargetBlock(state.program, info.terminator.mergeBlock);
        const auto& succs = blocks[i]->Successors();
        std::vector<const IrBlock*> starts(succs.begin(), succs.end());
        auto inside = WaveMaskAnalyzer::collectRegion(starts, merge);
        if (inside.empty()) continue;
        const auto enterMask = analyzer.enterMaskForBranch(info, merge);
        selections.push_back({blocks[i], &info, merge, std::move(inside), enterMask});
    }
    if (selections.empty()) return;
    std::ranges::stable_sort(selections, [](const auto& a, const auto& b) { return a.inside.size() < b.inside.size(); });
    const auto isPureSelectionBody = [&](const WaveMaskAnalyzer::SelectionCandidate& sel) {
        for (const IrBlock* b : sel.inside) {
            const auto found = analyzer.blockInfoMap.find(b);
            if (found == analyzer.blockInfoMap.end()) return false;
            const auto& term = found->second->terminator;
            if ((term.kind != TerminatorKind::Branch && term.kind != TerminatorKind::ConditionalBranch) || !term.indirectTargets.empty()) return false;
            for (const IrBlock* succ : b->Successors()) {
                if (succ == nullptr || (succ != sel.merge && !sel.inside.contains(succ))) return false;
            }
            for (const IrValue* inst : b->Instructions()) {
                if (SharedAccessOf(inst->Opcode()) != SharedAccess::None) return false;
                if (isCrossLaneOrBarrierOpcode(state, inst, false, nullptr)) return false;
            }
        }
        return true;
    };
    for (const auto& sel : selections) {
        if (!isPureSelectionBody(sel)) continue;
        bool nestedOk = true;
        for (const IrBlock* b : sel.inside) {
            const auto found = analyzer.blockInfoMap.find(b);
            if (found == analyzer.blockInfoMap.end()) {
                nestedOk = false;
                break;
            }
            const auto& bInfo = *found->second;
            if (IsWaveMaskBranch(bInfo.terminator.condition) && !state.independentSelectionBlocks.contains(bInfo.id)) {
                nestedOk = false;
                break;
            }
        }
        if (!nestedOk) continue;
        if (!analyzer.checkSelectionRegion(sel.inside, sel.merge, sel.enterMask)) continue;
        state.independentSelectionBlocks.insert(sel.info->id);
    }
    for (auto it = selections.rbegin(); it != selections.rend(); ++it) {
        const auto& sel = *it;
        if (state.independentSelectionBlocks.contains(sel.info->id) || !sel.enterMask.valid()) continue;
        if (!isPureSelectionBody(sel)) continue;
        std::vector<std::uint32_t> impliedInner;
        bool nestedOk = true;
        for (const IrBlock* b : sel.inside) {
            const auto found = analyzer.blockInfoMap.find(b);
            if (found == analyzer.blockInfoMap.end()) {
                nestedOk = false;
                break;
            }
            const auto& bInfo = *found->second;
            if (!IsWaveMaskBranch(bInfo.terminator.condition) || state.independentSelectionBlocks.contains(bInfo.id)) continue;
            if (bInfo.terminator.loopHeader || bInfo.terminator.mergeBlock == InvalidControlFlowId) {
                nestedOk = false;
                break;
            }
            const IrBlock* innerMerge = TargetBlock(state.program, bInfo.terminator.mergeBlock);
            const auto innerMask = analyzer.enterMaskForBranch(bInfo, innerMerge);
            WaveMaskAnalyzer::BoolSet seen;
            if (!innerMask.valid() || !analyzer.impliesBool(sel.enterMask, innerMask, seen, 0u)) {
                nestedOk = false;
                break;
            }
            impliedInner.push_back(bInfo.id);
        }
        if (!nestedOk) continue;
        if (!analyzer.checkSelectionRegion(sel.inside, sel.merge, sel.enterMask)) continue;
        state.independentSelectionBlocks.insert(sel.info->id);
        for (const auto id : impliedInner) state.independentSelectionBlocks.insert(id);
    }
}

bool EndedWavesMayStay(const IrProgram& program) {
    for (const BlockInfo& info : program.Metadata().blockInfo) {
        if (KeepsEndedWave(program, info.terminator)) return true;
    }
    return false;
}

void EmitControlFlow(SpirvValueEmitContext& context, StructuredFunctionState& functionState, const IrProgram& program) {
    auto& state = context.state;
    const std::vector<IrBlock*>& blocks = program.BlockOrder();
    if (blocks.empty() || blocks.front() == nullptr) {
        context.Fail("structured control flow requires at least one block");
    }
    if (state.loopGuardLimit != 0) {
        const auto pointer = TypePointer(state, spv::StorageClassPrivate, TypeU32(state));
        if (state.loopGuardVisits == 0) state.loopGuardVisits = state.module.DefineGlobalVariable(pointer, spv::StorageClassPrivate);
        if (state.loopGuardPc == 0) state.loopGuardPc = state.module.DefineGlobalVariable(pointer, spv::StorageClassPrivate);
        state.module.AddFunction(spv::OpStore, state.loopGuardVisits, ConstantU32(state, 0u));
        state.module.AddFunction(spv::OpStore, state.loopGuardPc, ConstantU32(state, 0u));
    }
    PlanFaultCheckDominators(state, program);
    state.module.AddFunction(spv::OpBranch, context.Label(blocks.front()));
    static const bool debug = std::getenv("APS5_SRT_DEBUG") != nullptr;
    if (debug) {
        const auto& infos = program.Metadata().blockInfo;
        for (std::size_t index = 0; index < blocks.size(); ++index) {
            const auto* byId = BlockInfoFor(program, blocks[index]);
            std::fprintf(stderr, "[spirv] order %zu: IR block %u, positional info id %u, id-matched info %s (kind %d true %u false %u)\n", index, blocks[index]->Id(),
                         index < infos.size() ? infos[index].id : 0xffffffffu, byId ? std::to_string(byId->id).c_str() : "none",
                         byId ? static_cast<int>(byId->terminator.kind) : -1, byId ? byId->terminator.trueBlock : 0u, byId ? byId->terminator.falseBlock : 0u);
        }
    }
    for (const IrBlock* block : blocks) {
        if (block == nullptr) {
            context.Fail("structured control flow contains a null block");
        }
        state.bufferLengths.clear();
        const BlockInfo* info = BlockInfoFor(program, block);
        if (info == nullptr) {
            context.Fail("structured control flow block has no terminator metadata");
        }
        const bool stops = state.bdaStopsInvocations;
        state.continueTarget = IsContinueTarget(program, info->id);
        state.bdaStopsInvocations = stops && !state.continueTarget;
        EmitStructuredBlock(context, functionState, block);
        functionState.blockExitLabels.emplace(block, state.currentLabel);
        EmitStructuredTerminator(context, program, *info);
        state.bdaStopsInvocations = stops;
        state.continueTarget = false;
    }
    PatchStructuredPhis(context, functionState);
}

void EmitVoid(SpirvValueEmitContext&) {
}

void EmitBarrier(SpirvValueEmitContext& ctx, const IrValue& inst) {
    auto& state = ctx.state;
    if (state.program.Resources().stage == IrShaderStage::Vertex) {
        if (PrecedesEveryMemoryAccess(state.program, inst)) return;
        for (const auto* block : state.program.BlockOrder()) {
            for (const auto* instruction : block->Instructions()) {
                if (CommunicatesThroughMemory(instruction->Opcode())) ctx.Fail(inst, "s_barrier in a vertex program that accesses LDS or GDS or writes memory is not implemented");
            }
        }
        return;
    }
    const bool tessellation = state.program.Resources().stage == IrShaderStage::TessellationControl;
    const auto memoryScope = tessellation ? spv::ScopeInvocation : spv::ScopeWorkgroup;
    const std::uint32_t semantics = tessellation ? static_cast<std::uint32_t>(spv::MemorySemanticsMaskNone) : spv::MemorySemanticsAcquireReleaseMask | LdsMemorySemantics(state);
    state.module.AddFunction(spv::OpControlBarrier, ConstantU32(state, spv::ScopeWorkgroup), ConstantU32(state, memoryScope), ConstantU32(state, semantics));
}

void EmitUnreachable(SpirvValueEmitContext& ctx, const IrValue& inst) {
    ctx.Fail(inst, "must be lowered before SPIR-V emission");
}

void EmitReference(SpirvValueEmitContext& context) {
    EmitVoid(context);
}

void EmitReferenceU32(SpirvValueEmitContext& context) {
    EmitVoid(context);
}

void EmitUnlinkedCall(SpirvValueEmitContext& ctx, const IrValue& inst, std::uint32_t low, std::uint32_t high, std::uint32_t programCounter) {
    auto& state = ctx.state;
    if (state.faultBufferVariable == 0) ctx.Fail(inst, "calls an unlinked target without a fault buffer");
    RecordBdaFaultWords(state, low, high, ConstantU32(state, 0u), programCounter, BdaAbi::FaultReason::UnlinkedCall);
    StopBdaInvocationIf(state, ConstantBool(state, true));
}

void EmitWindowLaneGuard(SpirvValueEmitContext& ctx, const IrValue& inst, std::uint32_t index, std::uint32_t value, std::uint32_t current, std::uint32_t slot, std::uint32_t lane) {
    auto& state = ctx.state;
    if (state.faultBufferVariable == 0) ctx.Fail(inst, "checks a spilled lane without a fault buffer");
    const auto boolean = TypeBool(state);
    const auto ownLane = Binary(state, spv::OpIEqual, boolean, EmitSubgroupLocalInvocationId(state), Binary(state, spv::OpBitwiseAnd, TypeU32(state), lane, ConstantU32(state, state.program.WaveSize() - 1u)));
    const auto overwritten = Binary(state, spv::OpLogicalAnd, boolean, Binary(state, spv::OpIEqual, boolean, index, slot), Binary(state, spv::OpINotEqual, boolean, value, current));
    EmitIfCondition(state, Binary(state, spv::OpLogicalAnd, boolean, ownLane, overwritten), [&] { RecordBdaFaultWords(state, slot, lane, value, ConstantU32(state, 0u), BdaAbi::FaultReason::WindowLaneSpill); });
}

std::uint32_t EmitNanPropagateF32(SpirvValueEmitContext& ctx, const IrValue& inst, std::uint32_t result, std::uint32_t, std::uint32_t invalid, std::uint32_t source0, std::uint32_t source1, std::uint32_t source2) {
    auto& state = ctx.state;
    const auto flags = inst.Argument(1)->Resolve()->ImmediateU32();
    const bool quiet = (flags & 1u) != 0u;
    const auto count = flags >> 1u;
    const auto u32 = TypeU32(state);
    const auto boolean = TypeBool(state);
    const auto isNan = [&](std::uint32_t bits) { return Binary(state, spv::OpUGreaterThan, boolean, Binary(state, spv::OpBitwiseAnd, u32, bits, ConstantU32(state, 0x7fffffffu)), ConstantU32(state, 0x7f800000u)); };
    const std::array<std::uint32_t, 3> sources{source0, source1, source2};
    const auto mayBeNan = [&](std::uint32_t index) {
        const IrValue* source = inst.Argument(3u + index)->Resolve();
        return !source->HasImmediate() || (source->ImmediateU32() & 0x7fffffffu) > 0x7f800000u;
    };
    bool anySource = false;
    for (std::uint32_t index = 0; index < count; ++index) anySource = anySource || mayBeNan(index);
    const auto bits = Unary(state, spv::OpBitcast, u32, result);
    const auto resultNan = isNan(bits);
    if (!anySource) return Unary(state, spv::OpBitcast, TypeF32(state), Select(state, u32, resultNan, ConstantU32(state, 0xffc00000u), bits));
    auto propagated = ConstantU32(state, 0xffc00000u);
    const bool guardedAddend = count == 3u && !(inst.Argument(2)->Resolve()->HasImmediate() && !inst.Argument(2)->Resolve()->ImmediateBool());
    const auto repeatsEarlier = [&](std::uint32_t index) {
        for (std::uint32_t earlier = 0; earlier < index; ++earlier) {
            if (sources[earlier] == sources[index]) return true;
        }
        return false;
    };
    for (auto index = count; index-- > 0u;) {
        if (!mayBeNan(index) || repeatsEarlier(index)) continue;
        const IrValue* source = inst.Argument(3u + index)->Resolve();
        const auto sourceBits = source->HasImmediate() ? ConstantU32(state, source->ImmediateU32()) : Unary(state, spv::OpBitcast, u32, sources[index]);
        auto selected = isNan(sourceBits);
        if (guardedAddend && index == 2u) selected = Binary(state, spv::OpLogicalAnd, boolean, selected, Unary(state, spv::OpLogicalNot, boolean, invalid));
        propagated = Select(state, u32, selected, sourceBits, propagated);
    }
    if (quiet) propagated = Binary(state, spv::OpBitwiseOr, u32, propagated, ConstantU32(state, 0x00400000u));
    return Unary(state, spv::OpBitcast, TypeF32(state), Select(state, u32, resultNan, propagated, bits));
}

void EmitDescriptorFault(SpirvValueEmitContext& ctx, const IrValue& inst, std::uint32_t condition, std::uint32_t low, std::uint32_t high, std::uint32_t programCounter) {
    auto& state = ctx.state;
    if (state.faultBufferVariable == 0) ctx.Fail(inst, "reports an invalid descriptor without a fault buffer");
    EmitIfCondition(state, condition, [&] { RecordBdaFaultWords(state, low, high, ConstantU32(state, 0u), programCounter, BdaAbi::FaultReason::InvalidDescriptor); });
}

void EmitSplitStateGuard(SpirvValueEmitContext& ctx, const IrValue& inst, std::uint32_t condition, std::uint32_t saved, std::uint32_t current, std::uint32_t reg) {
    auto& state = ctx.state;
    if (state.faultBufferVariable == 0) ctx.Fail(inst, "checks an assumed split state register without a fault buffer");
    EmitIfCondition(state, condition, [&] { RecordBdaFaultWords(state, saved, current, reg, ConstantU32(state, 0u), BdaAbi::FaultReason::SplitState); });
}

void EmitControlNop(SpirvValueEmitContext& context) {
    EmitVoid(context);
}

void EmitWaitcnt(SpirvValueEmitContext& context) {
    EmitVoid(context);
}

void EmitSendmsg(SpirvValueEmitContext& context) {
    EmitVoid(context);
}

void EmitTtraceData(SpirvValueEmitContext& context) {
    EmitVoid(context);
}

void EmitInstPrefetch(SpirvValueEmitContext& context) {
    EmitVoid(context);
}

void EmitPhi(SpirvValueEmitContext& ctx, const IrValue& inst) {
    EmitUnreachable(ctx, inst);
}

}