#include "SpirvBackend/SpirvScalarLoads.hpp"
#include "SpirvBackend/SpirvBda.hpp"
#include "SpirvBackend/SpirvEmitterInstructions.hpp"
#include <algorithm>
#include <array>
#include <cstdlib>

namespace ShaderRecompiler::ScalarLoads {
namespace {

constexpr std::uint32_t MostDwords = 4;

struct Span {
    std::uint32_t device;
    std::uint32_t size;
};

std::uint32_t addressOf(SpirvEmitterState& state, std::uint32_t device, std::uint32_t byte) {
    const auto u64 = TypeScalarU64(state);
    const auto sum = Binary(state, spv::OpIAdd, u64, device, Unary(state, spv::OpUConvert, u64, byte));
    return Binary(state, spv::OpBitwiseAnd, u64, sum, BdaConstant(state, ~std::uint64_t{3u}));
}

std::uint32_t loadAt(SpirvEmitterState& state, std::uint32_t address, std::uint32_t count) {
    const auto type = count == 1u ? TypeU32(state) : TypeU32Vector(state, count);
    const auto pointer = state.module.AllocateId();
    state.module.AddFunction(spv::OpConvertUToPtr, TypePointer(state, spv::StorageClassPhysicalStorageBuffer, type), pointer, address);
    const auto loaded = state.module.AllocateId();
    state.module.AddFunction(spv::OpLoad, type, loaded, pointer, spv::MemoryAccessAlignedMask, 4u);
    return loaded;
}

std::uint32_t compose(SpirvEmitterState& state, const std::array<std::uint32_t, MostDwords>& values) {
    const auto result = state.module.AllocateId();
    state.module.AddFunction(spv::OpCompositeConstruct, TypeU32Vector(state, MostDwords), result, values[0], values[1], values[2], values[3]);
    return result;
}

std::uint32_t emitDwordByDword(SpirvEmitterState& state, std::uint32_t byte, const Span& span) {
    const auto u32 = TypeU32(state);
    const auto boolean = TypeBool(state);
    const auto end = EmitAndConstant(state, span.size, ~3u);
    std::array<std::uint32_t, MostDwords> values{};
    for (std::uint32_t dword = 0; dword < MostDwords; ++dword) {
        const auto at = EmitAddU32(state, byte, ConstantU32(state, dword * 4u));
        const auto inside = Binary(state, spv::OpLogicalAnd, boolean, Binary(state, spv::OpUGreaterThanEqual, boolean, at, byte), Binary(state, spv::OpULessThan, boolean, at, end));
        values[dword] = EmitValueOrZeroIfCondition(state, inside, [&] {
            const auto loaded = loadAt(state, addressOf(state, span.device, at), 1u);
            state.stableLoads.push_back(loaded);
            return loaded;
        });
    }
    return compose(state, values);
}

std::uint32_t partialFunction(SpirvEmitterState& state) {
    if (state.scalarPartialLoadFunction != 0u) return state.scalarPartialLoadFunction;
    const auto u32 = TypeU32(state);
    const auto u64 = TypeScalarU64(state);
    const auto result = TypeU32Vector(state, MostDwords);
    const auto id = state.module.AllocateId();
    const auto functionType = state.module.Type(spv::OpTypeFunction, result, u32, u64, u32);
    struct Restore {
        SpirvEmitterState& state;
        std::uint32_t label;
        ~Restore() {
            state.module.EndHelperFunction();
            state.currentLabel = label;
        }
    };
    state.module.BeginHelperFunction();
    const Restore restore{state, state.currentLabel};
    state.module.AddName(id, "load_scalar_partial");
    state.module.AddFunction(spv::OpFunction, result, id, spv::FunctionControlDontInlineMask, functionType);
    const auto byte = state.module.AllocateId();
    state.module.AddFunction(spv::OpFunctionParameter, u32, byte);
    Span span{state.module.AllocateId(), state.module.AllocateId()};
    state.module.AddFunction(spv::OpFunctionParameter, u64, span.device);
    state.module.AddFunction(spv::OpFunctionParameter, u32, span.size);
    EmitLabel(state, state.module.AllocateId());
    state.module.AddFunction(spv::OpReturnValue, emitDwordByDword(state, byte, span));
    state.module.AddFunction(spv::OpFunctionEnd);
    state.scalarPartialLoadFunction = id;
    state.stableLoads.push_back(id);
    return id;
}

}

bool Short(const SpirvEmitterState& state, const IrValue& instruction, const MemoryInfo& memory) {
    return state.vectorLoads && state.program.Metadata().directResources && memory.kind == ResourceKind::ScalarBuffer && memory.gpuDescriptor && StraightKnownBdaRead(state, instruction, memory, 32u);
}

std::uint32_t EmitLoads(SpirvValueEmitContext& context, const IrValue& instruction, std::uint32_t count) {
    auto& state = context.state;
    const auto& memory = context.Memory(instruction);
    const auto anchor = KnownBdaAnchor(state, memory);
    if (!anchor) context.Fail(instruction, "a short scalar load needs a known buffer");
    const auto u32 = TypeU32(state);
    const auto boolean = TypeBool(state);
    const auto type = count == 1u ? u32 : TypeU32Vector(state, count);
    const auto argument = EmitAndConstant(state, context.Arg(instruction, 1u), ~3u);
    const auto immediate = memory.offset & ~3u;
    const auto byte = immediate == 0u ? argument : EmitAddU32(state, argument, ConstantU32(state, immediate));
    auto size = Unary(state, spv::OpUConvert, u32, anchor->size);
    if (immediate != 0u) size = Select(state, u32, Binary(state, spv::OpUGreaterThanEqual, boolean, byte, argument), size, ConstantU32(state, 0u));
    const auto bytes = ConstantU32(state, count * 4u);
    const auto whole = Binary(state, spv::OpLogicalAnd, boolean, Binary(state, spv::OpUGreaterThanEqual, boolean, size, bytes), Binary(state, spv::OpULessThanEqual, boolean, byte, Binary(state, spv::OpISub, u32, size, bytes)));
    if (count == 1u) {
        return EmitValueOrZeroIfCondition(state, whole, [&] {
            const auto loaded = loadAt(state, addressOf(state, anchor->device, byte), 1u);
            state.stableLoads.push_back(loaded);
            return loaded;
        });
    }
    const auto vector = TypeU32Vector(state, MostDwords);
    const auto zero = ConstantU32(state, 0u);
    const auto zeros = state.module.Constant(spv::OpConstantComposite, vector, zero, zero, zero, zero);
    return EmitValueIfElse(state, whole, vector, [&] {
        const auto loaded = loadAt(state, addressOf(state, anchor->device, byte), count);
        state.stableLoads.push_back(loaded);
        if (count == MostDwords) return loaded;
        std::array<std::uint32_t, MostDwords> values{};
        values.fill(zero);
        for (std::uint32_t dword = 0; dword < count; ++dword) {
            const auto value = state.module.AllocateId();
            state.module.AddFunction(spv::OpCompositeExtract, u32, value, loaded, dword);
            values[dword] = value;
        }
        return compose(state, values);
    }, [&] {
        const auto partial = Binary(state, spv::OpULessThan, boolean, byte, EmitAndConstant(state, size, ~3u));
        const auto function = partialFunction(state);
        return EmitValueIfElse(state, partial, vector, [&] {
            const auto result = state.module.AllocateId();
            state.module.AddFunction(spv::OpFunctionCall, vector, result, function, byte, anchor->device, size);
            return result;
        }, [&] { return zeros; });
    });
}

}
