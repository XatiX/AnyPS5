#include "SpirvBackend/SpirvKnownFormat.hpp"
#include "RdnaDecoder/RdnaInstructionDecoder.hpp"
#include "SpirvBackend/SpirvBda.hpp"
#include "SpirvBackend/SpirvBufferFormat.hpp"
#include "SpirvBackend/SpirvEmitterInstructions.hpp"
#include <algorithm>
#include <bit>
#include <cstdlib>
#include <optional>
#include <span>
#include <string>
#include <vector>

namespace ShaderRecompiler::KnownFormat {
namespace {

struct BitRange {
    std::uint32_t at;
    std::uint32_t bits;

    [[nodiscard]] constexpr std::uint32_t Mask() const { return (1u << bits) - 1u; }
    [[nodiscard]] constexpr std::uint32_t Get(std::uint32_t word) const { return (word >> at) & Mask(); }
    [[nodiscard]] constexpr std::uint32_t Put(std::uint32_t value) const { return (value & Mask()) << at; }
};

constexpr BitRange StrideBits{0u, 14u};
constexpr BitRange BoundsBits{14u, 2u};
constexpr BitRange MisalignmentBits{16u, 2u};
constexpr BitRange PlacedBit{18u, 1u};
constexpr BitRange DescribedBit{19u, 1u};
constexpr BitRange NarrowBit{20u, 1u};
constexpr BitRange EmptyBit{21u, 1u};
constexpr BitRange ElementBytesBits{22u, 5u};
constexpr BitRange ElementAlignMaskBits{27u, 2u};
constexpr BitRange CodeBits{0u, 4u};
constexpr BitRange ShiftBits{4u, 7u};
constexpr BitRange WidthBits{11u, 6u};
constexpr BitRange BeginBits{17u, 4u};
constexpr BitRange EndBits{21u, 5u};

Code codeOf(SpirvFormatComponentType type, std::uint32_t width) {
    switch (type) {
        case SpirvFormatComponentType::Uint: return width == 32u ? Code::Word : Code::Uint;
        case SpirvFormatComponentType::Sint: return width == 32u ? Code::Word : Code::Sint;
        case SpirvFormatComponentType::Unorm: return Code::Unorm;
        case SpirvFormatComponentType::Snorm: return Code::Snorm;
        case SpirvFormatComponentType::Uscaled: return Code::Uscaled;
        case SpirvFormatComponentType::Sscaled: return Code::Sscaled;
        case SpirvFormatComponentType::Float: return width == 32u ? Code::Word : width == 16u ? Code::Half : width == 11u ? Code::Float11 : width == 10u ? Code::Float10 : Code::Count;
        default: return Code::Count;
    }
}

bool describable(const SpirvBufferFormatInfo& info) {
    if (info.componentCount == 0u || info.byteSize == 0u || (info.packedBitfield && info.byteSize != 4u)) return false;
    for (std::uint32_t component = 0; component < info.componentCount; ++component) {
        if (codeOf(info.type, info.componentBits[component]) == Code::Count) return false;
    }
    return true;
}

Output componentOf(const SpirvBufferFormatInfo& info, std::uint32_t component) {
    Output output;
    output.width = info.componentBits[component];
    output.shift = info.componentBitOffset[component];
    output.begin = GetFormatComponentByteOffset(info, component);
    output.end = info.packedBitfield ? 4u : output.begin + output.width / 8u;
    output.code = codeOf(info.type, output.width);
    return output;
}

bool takesDescriptorFormat(const MemoryInfo& memory) {
    return memory.formatted && !memory.typed;
}

IrBufferFormat instructionFormat(const MemoryInfo& memory, std::uint32_t components) {
    if (memory.typed) return DecodeTBufferFormat(memory.dataFormat, memory.numberFormat);
    constexpr std::array<IrBufferFormat, 4> words{IrBufferFormat::Format32UInt, IrBufferFormat::Format32_32UInt, IrBufferFormat::Format32_32_32UInt, IrBufferFormat::Format32_32_32_32UInt};
    return words.at(components - 1u);
}

std::uint32_t bits(SpirvEmitterState& state, std::uint32_t word, const BitRange& range) {
    return EmitBitFieldUExtract(state, word, ConstantU32(state, range.at), ConstantU32(state, range.bits));
}

std::uint32_t flag(SpirvEmitterState& state, std::uint32_t word, const BitRange& range) {
    return Binary(state, spv::OpINotEqual, TypeBool(state), bits(state, word, range), ConstantU32(state, 0u));
}

std::uint32_t both(SpirvEmitterState& state, std::uint32_t left, std::uint32_t right) {
    return Binary(state, spv::OpLogicalAnd, TypeBool(state), left, right);
}

std::uint32_t either(SpirvEmitterState& state, std::uint32_t left, std::uint32_t right) {
    return Binary(state, spv::OpLogicalOr, TypeBool(state), left, right);
}

std::uint32_t negated(SpirvEmitterState& state, std::uint32_t condition) {
    return Unary(state, spv::OpLogicalNot, TypeBool(state), condition);
}

template<typename TCase>
std::uint32_t emitSwitch(SpirvEmitterState& state, std::uint32_t selector, std::uint32_t type, std::uint32_t otherwise, std::uint32_t first, std::uint32_t count, TCase&& emitCase) {
    const auto merge = state.module.AllocateId();
    const auto fallback = state.module.AllocateId();
    std::vector<std::uint32_t> labels(count);
    std::vector<std::uint32_t> branch{spv::OpSwitch, selector, fallback};
    for (std::uint32_t index = 0; index < count; ++index) {
        labels[index] = state.module.AllocateId();
        branch.insert(branch.end(), {first + index, labels[index]});
    }
    const auto result = state.module.AllocateId();
    std::vector<std::uint32_t> phi{spv::OpPhi, type, result};
    state.module.AddFunction(spv::OpSelectionMerge, merge, spv::SelectionControlMaskNone);
    state.module.AddFunction(branch);
    for (std::uint32_t index = 0; index < count; ++index) {
        EmitLabel(state, labels[index]);
        const auto value = emitCase(first + index);
        const auto leaving = state.currentLabel;
        state.module.AddFunction(spv::OpBranch, merge);
        phi.insert(phi.end(), {value, leaving});
    }
    EmitLabel(state, fallback);
    state.module.AddFunction(spv::OpBranch, merge);
    phi.insert(phi.end(), {otherwise, fallback});
    EmitLabel(state, merge);
    state.module.AddFunction(phi);
    return result;
}

std::uint32_t signedField(SpirvEmitterState& state, std::uint32_t dword, std::uint32_t at, std::uint32_t width) {
    const auto type = TypeI32(state);
    const auto field = state.module.AllocateId();
    state.module.AddFunction(spv::OpBitFieldSExtract, type, field, Unary(state, spv::OpBitcast, type, dword), at, width);
    return Unary(state, spv::OpBitcast, TypeU32(state), field);
}

std::uint32_t converted(SpirvEmitterState& state, Code code, std::uint32_t dword, std::uint32_t at, std::uint32_t width) {
    const auto u32 = TypeU32(state);
    const auto unsignedField = [&] { return EmitBitFieldUExtract(state, dword, at, width); };
    const auto widthFree = [&](SpirvFormatComponentType type, std::uint32_t raw) { return NormalizeFormatComponentWidth(state, type, width, raw); };
    switch (code) {
        case Code::Zero: return ConstantU32(state, 0u);
        case Code::IntegerOne: return ConstantU32(state, 1u);
        case Code::FloatOne: return ConstantU32(state, 0x3f800000u);
        case Code::Word: return dword;
        case Code::Uint: return unsignedField();
        case Code::Sint: return signedField(state, dword, at, width);
        case Code::Unorm: return widthFree(SpirvFormatComponentType::Unorm, unsignedField());
        case Code::Snorm: return widthFree(SpirvFormatComponentType::Snorm, signedField(state, dword, at, width));
        case Code::Uscaled: return widthFree(SpirvFormatComponentType::Uscaled, unsignedField());
        case Code::Sscaled: return widthFree(SpirvFormatComponentType::Sscaled, signedField(state, dword, at, width));
        case Code::Half: return Unary(state, spv::OpBitcast, u32, EmitF16BitsToF32(state, unsignedField()));
        case Code::Float11: return EmitUFloatToF32Bits(state, unsignedField(), 11u);
        case Code::Float10: return EmitUFloatToF32Bits(state, unsignedField(), 10u);
        case Code::Count: break;
    }
    FailEmit("known buffer format has no conversion");
}

std::uint32_t compose(SpirvEmitterState& state, std::uint32_t type, std::span<const std::uint32_t> values) {
    const auto result = state.module.AllocateId();
    std::vector<std::uint32_t> words{spv::OpCompositeConstruct, type, result};
    words.insert(words.end(), values.begin(), values.end());
    state.module.AddFunction(words);
    return result;
}

std::uint32_t extract(SpirvEmitterState& state, std::uint32_t type, std::uint32_t composite, std::uint32_t member) {
    const auto result = state.module.AllocateId();
    state.module.AddFunction(spv::OpCompositeExtract, type, result, composite, member);
    return result;
}

std::uint32_t loadDwords(SpirvEmitterState& state, std::uint32_t address, std::uint32_t narrow, std::uint32_t count) {
    const auto u32 = TypeU32(state);
    const auto type = count == 1u ? u32 : TypeU32Vector(state, count);
    const auto pointer = state.module.AllocateId();
    state.module.AddFunction(spv::OpConvertUToPtr, TypePointer(state, spv::StorageClassPhysicalStorageBuffer, type), pointer, Binary(state, spv::OpBitwiseAnd, TypeScalarU64(state), address, BdaConstant(state, ~std::uint64_t{3u})));
    const auto loaded = state.module.AllocateId();
    state.module.AddFunction(spv::OpLoad, type, loaded, pointer, spv::MemoryAccessAlignedMask, 4u);
    if (count == 4u) return loaded;
    std::array<std::uint32_t, 4> values{};
    values.fill(ConstantU32(state, 0u));
    if (count == 1u) {
        const auto within = Binary(state, spv::OpShiftLeftLogical, u32, EmitAndConstant(state, Unary(state, spv::OpUConvert, u32, address), 3u), ConstantU32(state, 3u));
        values[0] = Select(state, u32, narrow, Binary(state, spv::OpShiftRightLogical, u32, loaded, within), loaded);
    } else {
        for (std::uint32_t component = 0; component < count; ++component) values[component] = extract(state, u32, loaded, component);
    }
    return compose(state, TypeU32Vector(state, 4u), values);
}

class Shape {
public:
    Shape(SpirvEmitterState& state, const MemoryInfo& memory, std::uint32_t components) : state(state), components(components), first(PipelineSpecialization::KnownFormatBase + memory.knownBuffer * Words), formatted(memory.formatted) {
        if (takesDescriptorFormat(memory)) return;
        format = instructionFormat(memory, components);
        const auto info = GetFormatInfo(format);
        alignment = std::min(info.byteSize, 4u);
        elementBytes = info.byteSize;
        for (std::uint32_t output = 0; output < components && output < info.componentCount; ++output) fixed[output] = componentOf(info, output);
    }

    [[nodiscard]] std::uint32_t Placement() { return state.module.SpecializationConstant(TypeU32(state), first, 0u); }
    [[nodiscard]] std::uint32_t Format() const { return static_cast<std::uint32_t>(format); }
    [[nodiscard]] bool Described() const { return format == IrBufferFormat::Invalid; }
    [[nodiscard]] bool Formatted() const { return formatted; }

    [[nodiscard]] std::uint32_t Usable() {
        const auto placed = flag(state, Placement(), PlacedBit);
        if (Described()) return both(state, placed, flag(state, Placement(), DescribedBit));
        return both(state, placed, Binary(state, spv::OpIEqual, TypeBool(state), EmitAndConstant(state, bits(state, Placement(), MisalignmentBits), alignment - 1u), ConstantU32(state, 0u)));
    }

    [[nodiscard]] std::uint32_t Alignment() const { return alignment; }
    [[nodiscard]] std::uint32_t ElementBytes() { return Described() ? bits(state, Placement(), ElementBytesBits) : ConstantU32(state, elementBytes); }
    [[nodiscard]] std::uint32_t ElementAlignMask() { return Described() ? bits(state, Placement(), ElementAlignMaskBits) : ConstantU32(state, alignment - 1u); }
    [[nodiscard]] std::uint32_t Even() {
        if (Described() || alignment == 1u) return ConstantBool(state, true);
        return Binary(state, spv::OpIEqual, TypeBool(state), EmitAndConstant(state, bits(state, Placement(), StrideBits), alignment - 1u), ConstantU32(state, 0u));
    }

    [[nodiscard]] std::uint32_t Narrow() { return Described() ? flag(state, Placement(), NarrowBit) : ConstantBool(state, alignment < 4u); }
    [[nodiscard]] std::uint32_t Begin() { return largest(BeginBits, &Output::begin); }
    [[nodiscard]] std::uint32_t End() { return largest(EndBits, &Output::end); }

    [[nodiscard]] std::uint32_t Load(std::uint32_t address) {
        const auto narrow = Narrow();
        if (!Described()) {
            std::uint32_t end = 0;
            for (std::uint32_t output = 0; output < components; ++output) end = std::max(end, fixed[output].end);
            return loadDwords(state, address, narrow, std::max((end + 3u) / 4u, 1u));
        }
        const auto dwords = Binary(state, spv::OpShiftRightLogical, TypeU32(state), EmitAddU32(state, End(), ConstantU32(state, 3u)), ConstantU32(state, 2u));
        return emitSwitch(state, dwords, TypeU32Vector(state, 4u), ConstantU32CompositeZero(state, 4u), 1u, 4u, [&](std::uint32_t count) { return loadDwords(state, address, narrow, count); });
    }

    [[nodiscard]] std::uint32_t Value(std::uint32_t output, std::uint32_t loaded, std::uint32_t inside) {
        const auto u32 = TypeU32(state);
        const auto shift = member(output, ShiftBits, &Output::shift);
        const auto place = state.module.AllocateId();
        state.module.AddFunction(spv::OpVectorExtractDynamic, u32, place, loaded, Binary(state, spv::OpShiftRightLogical, u32, shift, ConstantU32(state, 5u)));
        return Converted(output, Select(state, u32, inside, place, ConstantU32(state, 0u)), EmitAndConstant(state, shift, 31u));
    }

    [[nodiscard]] std::uint32_t Converted(std::uint32_t output, std::uint32_t dword, std::uint32_t at) {
        const auto width = member(output, WidthBits, &Output::width);
        if (!Described()) return converted(state, fixed[output].code, dword, at, width);
        return emitSwitch(state, bits(state, word(output), CodeBits), TypeU32(state), ConstantU32(state, 0u), 0u, static_cast<std::uint32_t>(Code::Count), [&](std::uint32_t code) { return converted(state, static_cast<Code>(code), dword, at, width); });
    }

    [[nodiscard]] std::uint32_t BeginOf(std::uint32_t output) { return member(output, BeginBits, &Output::begin); }
    [[nodiscard]] std::uint32_t EndOf(std::uint32_t output) { return member(output, EndBits, &Output::end); }
    [[nodiscard]] std::uint32_t ShiftWithin(std::uint32_t output) { return Binary(state, spv::OpISub, TypeU32(state), member(output, ShiftBits, &Output::shift), Binary(state, spv::OpShiftLeftLogical, TypeU32(state), BeginOf(output), ConstantU32(state, 3u))); }

private:
    [[nodiscard]] std::uint32_t word(std::uint32_t output) { return state.module.SpecializationConstant(TypeU32(state), first + 1u + output, 0u); }
    [[nodiscard]] std::uint32_t member(std::uint32_t output, const BitRange& range, std::uint32_t Output::* value) { return Described() ? bits(state, word(output), range) : ConstantU32(state, fixed[output].*value); }
    [[nodiscard]] std::uint32_t largest(const BitRange& range, std::uint32_t Output::* value) {
        if (!Described()) {
            std::uint32_t most = 0;
            for (std::uint32_t output = 0; output < components; ++output) most = std::max(most, fixed[output].*value);
            return ConstantU32(state, most);
        }
        auto most = ConstantU32(state, 0u);
        for (std::uint32_t output = 0; output < components; ++output) {
            const auto next = bits(state, word(output), range);
            most = Select(state, TypeU32(state), Binary(state, spv::OpUGreaterThan, TypeBool(state), next, most), next, most);
        }
        return most;
    }

    SpirvEmitterState& state;
    std::uint32_t components;
    std::uint32_t first;
    bool formatted = false;
    IrBufferFormat format = IrBufferFormat::Invalid;
    std::uint32_t alignment = 4;
    std::uint32_t elementBytes = 0;
    std::array<Output, 4> fixed{};
};

struct Parameters {
    std::uint32_t index;
    std::uint32_t offset;
    std::uint32_t scalar;
    std::uint32_t records;
    std::uint32_t enable;
    std::uint32_t device;
    std::uint32_t size;
};

struct Reach {
    std::uint32_t whole;
    std::uint32_t some;
};

class Bounds {
public:
    Bounds(SpirvEmitterState& state, const Parameters& parameters, std::uint32_t placement) : state(state), parameters(parameters), stride(bits(state, placement, StrideBits)), mode(bits(state, placement, BoundsBits)) {}

    [[nodiscard]] std::uint32_t Holds(std::uint32_t offset, std::uint32_t bytes) {
        const auto listed = less(parameters.index, parameters.records);
        const auto fits = [&](std::uint32_t space) { return both(state, atMost(bytes, space), atMost(offset, Binary(state, spv::OpISub, TypeU32(state), space, bytes))); };
        const auto raw = both(state, atMost(parameters.scalar, parameters.records), fits(Binary(state, spv::OpISub, TypeU32(state), parameters.records, parameters.scalar)));
        const auto present = Binary(state, spv::OpINotEqual, TypeBool(state), parameters.records, ConstantU32(state, 0u));
        return Select(state, TypeBool(state), is(0u), both(state, listed, fits(stride)), Select(state, TypeBool(state), is(1u), listed, Select(state, TypeBool(state), is(2u), present, raw)));
    }

    [[nodiscard]] std::uint32_t Byte(std::uint32_t offset) {
        return EmitAddU32(state, EmitAddU32(state, Binary(state, spv::OpIMul, TypeU32(state), parameters.index, stride), offset), parameters.scalar);
    }

    [[nodiscard]] std::uint32_t Mapped(std::uint32_t byte, std::uint32_t bytes) {
        const auto size = Unary(state, spv::OpUConvert, TypeU32(state), parameters.size);
        return both(state, atMost(bytes, size), atMost(byte, Binary(state, spv::OpISub, TypeU32(state), size, bytes)));
    }

private:
    [[nodiscard]] std::uint32_t less(std::uint32_t left, std::uint32_t right) { return Binary(state, spv::OpULessThan, TypeBool(state), left, right); }
    [[nodiscard]] std::uint32_t atMost(std::uint32_t left, std::uint32_t right) { return Binary(state, spv::OpULessThanEqual, TypeBool(state), left, right); }
    [[nodiscard]] std::uint32_t is(std::uint32_t value) { return Binary(state, spv::OpIEqual, TypeBool(state), mode, ConstantU32(state, value)); }

    SpirvEmitterState& state;
    const Parameters& parameters;
    std::uint32_t stride;
    std::uint32_t mode;
};

std::uint32_t looseDword(SpirvEmitterState& state, const Parameters& parameters, std::uint32_t byte, std::uint32_t bytes, std::uint32_t readable) {
    const auto u32 = TypeU32(state);
    const auto u64 = TypeScalarU64(state);
    return EmitValueIfElse(state, readable, u32, [&] {
        const auto address = Binary(state, spv::OpIAdd, u64, parameters.device, Unary(state, spv::OpUConvert, u64, byte));
        const auto low = Binary(state, spv::OpBitwiseAnd, u64, address, BdaConstant(state, ~std::uint64_t{3u}));
        const auto within = EmitAndConstant(state, Unary(state, spv::OpUConvert, u32, address), 3u);
        const auto crosses = Binary(state, spv::OpUGreaterThan, TypeBool(state), EmitAddU32(state, within, bytes), ConstantU32(state, 4u));
        const auto high = Binary(state, spv::OpIAdd, u64, low, Unary(state, spv::OpUConvert, u64, Select(state, u32, crosses, ConstantU32(state, 4u), ConstantU32(state, 0u))));
        const auto load = [&](std::uint32_t from) {
            const auto pointer = state.module.AllocateId();
            state.module.AddFunction(spv::OpConvertUToPtr, TypePhysicalU32Pointer(state), pointer, from);
            const auto loaded = state.module.AllocateId();
            state.module.AddFunction(spv::OpLoad, u32, loaded, pointer, spv::MemoryAccessAlignedMask, 4u);
            return loaded;
        };
        const auto shift = Binary(state, spv::OpShiftLeftLogical, u32, within, ConstantU32(state, 3u));
        const auto lower = Binary(state, spv::OpShiftRightLogical, u32, load(low), shift);
        const auto upper = Binary(state, spv::OpShiftLeftLogical, u32, Binary(state, spv::OpShiftLeftLogical, u32, load(high), ConstantU32(state, 1u)), Binary(state, spv::OpISub, u32, ConstantU32(state, 31u), shift));
        return EmitOrU32(state, lower, upper);
    }, [&] { return ConstantU32(state, 0u); });
}

std::uint32_t emitRest(SpirvEmitterState& state, const Parameters& parameters, Shape& shape, bool plain, std::uint32_t components, std::uint32_t used, std::uint32_t valueType) {
    const auto constant = [&](std::uint32_t value) { return ConstantU32(state, value); };
    Bounds bounds(state, parameters, shape.Placement());
    std::array<std::uint32_t, 4> values{};
    values.fill(constant(0u));
    if (plain) {
        const auto offsetOf = [&](std::uint32_t component) { return EmitAddU32(state, parameters.offset, constant(component * 4u)); };
        const auto lastOffset = offsetOf(components - 1u);
        const auto together = both(state, both(state, bounds.Holds(parameters.offset, constant(4u)), bounds.Holds(lastOffset, constant(4u))), Binary(state, spv::OpUGreaterThanEqual, TypeBool(state), lastOffset, parameters.offset));
        const auto first = static_cast<std::uint32_t>(std::countr_zero(used));
        const auto last = 31u - static_cast<std::uint32_t>(std::countl_zero(used));
        const auto whole = bounds.Mapped(bounds.Byte(offsetOf(first)), constant((last - first + 1u) * 4u));
        for (std::uint32_t component = first; component <= last; ++component) {
            if ((used & (1u << component)) == 0u) continue;
            auto byte = bounds.Byte(offsetOf(component));
            if (components == 1u) byte = EmitAndConstant(state, byte, ~3u);
            const auto apart = both(state, bounds.Holds(offsetOf(component), constant(4u)), bounds.Mapped(byte, constant(4u)));
            const auto readable = components == 1u ? apart : Select(state, TypeBool(state), together, whole, apart);
            values[component] = looseDword(state, parameters, byte, constant(4u), readable);
        }
    } else {
        const auto bytesOf = [&](std::uint32_t output) { return Binary(state, spv::OpISub, TypeU32(state), shape.EndOf(output), shape.BeginOf(output)); };
        const auto offsetOf = [&](std::uint32_t output) { return EmitAddU32(state, parameters.offset, shape.BeginOf(output)); };
        const auto baseByte = bounds.Byte(parameters.offset);
        const auto baseMisalign = bits(state, shape.Placement(), MisalignmentBits);
        const auto elemAligned = Binary(state, spv::OpIEqual, TypeBool(state), Binary(state, spv::OpBitwiseAnd, TypeU32(state), EmitAddU32(state, baseByte, baseMisalign), shape.ElementAlignMask()), constant(0u));
        const auto held = both(state, bounds.Holds(parameters.offset, shape.ElementBytes()), elemAligned);
        for (std::uint32_t output = 0; output < components; ++output) {
            const auto byte = bounds.Byte(offsetOf(output));
            const auto readsMemory = Binary(state, spv::OpINotEqual, TypeBool(state), shape.EndOf(output), constant(0u));
            const auto dword = looseDword(state, parameters, byte, bytesOf(output), both(state, both(state, held, readsMemory), bounds.Mapped(byte, bytesOf(output))));
            values[output] = shape.Converted(output, dword, shape.ShiftWithin(output));
        }
    }
    return components == 1u ? values[0] : compose(state, valueType, std::span<const std::uint32_t>(values).first(components));
}

Reach reachOf(SpirvEmitterState& state, const Parameters& parameters, std::uint32_t placement, std::uint32_t begin, std::uint32_t end) {
    const auto u32 = TypeU32(state);
    const auto boolean = TypeBool(state);
    const auto less = [&](std::uint32_t left, std::uint32_t right) { return Binary(state, spv::OpULessThan, boolean, left, right); };
    const auto atMost = [&](std::uint32_t left, std::uint32_t right) { return Binary(state, spv::OpULessThanEqual, boolean, left, right); };
    const auto stride = bits(state, placement, StrideBits);
    const auto bounds = bits(state, placement, BoundsBits);
    const auto last = EmitAddU32(state, parameters.offset, begin);
    const auto listed = less(parameters.index, parameters.records);
    const auto present = Binary(state, spv::OpINotEqual, boolean, parameters.records, ConstantU32(state, 0u));
    const auto based = atMost(parameters.scalar, parameters.records);
    const auto room = Binary(state, spv::OpISub, u32, parameters.records, parameters.scalar);
    const auto fits = [&](std::uint32_t space) { return both(state, atMost(end, space), atMost(parameters.offset, Binary(state, spv::OpISub, u32, space, end))); };
    const auto structured = both(state, listed, fits(stride));
    const auto raw = both(state, based, fits(room));
    const auto wraps = Binary(state, spv::OpUGreaterThan, boolean, parameters.offset, ConstantU32(state, 0xffffffefu));
    const auto structuredPart = both(state, listed, either(state, wraps, either(state, less(parameters.offset, stride), less(last, stride))));
    const auto rawPart = both(state, based, either(state, wraps, either(state, less(parameters.offset, room), less(last, room))));
    const auto choose = [&](std::uint32_t first, std::uint32_t other) {
        const auto is = [&](std::uint32_t mode) { return Binary(state, spv::OpIEqual, boolean, bounds, ConstantU32(state, mode)); };
        return Select(state, boolean, is(0u), first, Select(state, boolean, is(1u), listed, Select(state, boolean, is(2u), present, other)));
    };
    return {choose(structured, raw), choose(structuredPart, rawPart)};
}

template<typename TBody>
std::uint32_t defineFunction(SpirvEmitterState& state, const std::array<std::uint32_t, 4>& key, const std::string& name, std::uint32_t resultType, std::uint32_t control, TBody&& body) {
    if (const auto found = state.knownFormatFunctions.find(key); found != state.knownFormatFunctions.end()) return found->second;
    const auto u32 = TypeU32(state);
    const auto u64 = TypeScalarU64(state);
    const auto boolean = TypeBool(state);
    const auto id = state.module.AllocateId();
    const auto functionType = state.module.Type(spv::OpTypeFunction, resultType, u32, u32, u32, u32, boolean, u64, u64);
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
    state.module.AddName(id, name);
    state.module.AddFunction(spv::OpFunction, resultType, id, control, functionType);
    Parameters parameters{};
    for (const auto& [type, member] : {std::pair{u32, &Parameters::index}, std::pair{u32, &Parameters::offset}, std::pair{u32, &Parameters::scalar}, std::pair{u32, &Parameters::records}, std::pair{boolean, &Parameters::enable}, std::pair{u64, &Parameters::device}, std::pair{u64, &Parameters::size}}) {
        parameters.*member = state.module.AllocateId();
        state.module.AddFunction(spv::OpFunctionParameter, type, parameters.*member);
    }
    EmitLabel(state, state.module.AllocateId());
    state.module.AddFunction(spv::OpReturnValue, body(parameters));
    state.module.AddFunction(spv::OpFunctionEnd);
    state.knownFormatFunctions.emplace(key, id);
    state.stableLoads.push_back(id);
    return id;
}

std::string nameOf(const MemoryInfo& memory, const Shape& shape, std::uint32_t components) {
    return "_b" + std::to_string(memory.knownBuffer) + "_f" + std::to_string(shape.Format()) + "_x" + std::to_string(components);
}

std::uint32_t emitWhole(SpirvEmitterState& state, const Parameters& parameters, Shape& shape, std::uint32_t components, std::uint32_t valueType, std::uint32_t resultType) {
    const auto u32 = TypeU32(state);
    const auto u64 = TypeScalarU64(state);
    const auto boolean = TypeBool(state);
    const auto placement = shape.Placement();
    const auto end = shape.End();
    const auto boundsEnd = shape.Formatted() ? shape.ElementBytes() : end;
    const auto reach = reachOf(state, parameters, placement, shape.Begin(), boundsEnd);
    const auto stride = bits(state, placement, StrideBits);
    const auto element = Binary(state, spv::OpIMul, u32, parameters.index, stride);
    const auto uneven = Select(state, u32, shape.Even(), ConstantU32(state, 0u), EmitAndConstant(state, element, shape.Alignment() - 1u));
    const auto aligned = Binary(state, spv::OpIEqual, boolean, EmitAndConstant(state, EmitOrU32(state, uneven, EmitOrU32(state, parameters.offset, parameters.scalar)), 3u), ConstantU32(state, 0u));
    const auto byte = EmitAddU32(state, EmitAddU32(state, element, parameters.offset), parameters.scalar);
    const auto size = Unary(state, spv::OpUConvert, u32, parameters.size);
    const auto mapped = both(state, Binary(state, spv::OpUGreaterThanEqual, boolean, size, end), Binary(state, spv::OpULessThanEqual, boolean, byte, Binary(state, spv::OpISub, u32, size, end)));
    const auto inside = both(state, parameters.enable, both(state, aligned, both(state, reach.whole, mapped)));
    const auto rest = both(state, both(state, parameters.enable, negated(state, inside)), either(state, reach.some, negated(state, aligned)));
    const auto zero = ConstantU32(state, 0u);
    const auto zeroVec = state.module.Constant(spv::OpConstantComposite, TypeU32Vector(state, 4u), zero, zero, zero, zero);
    const auto loaded = EmitValueIfElse(state, inside, TypeU32Vector(state, 4u), [&] {
        return shape.Load(Binary(state, spv::OpIAdd, u64, parameters.device, Unary(state, spv::OpUConvert, u64, byte)));
    }, [&] { return zeroVec; });
    std::array<std::uint32_t, 4> values{};
    for (std::uint32_t output = 0; output < components; ++output) values[output] = shape.Value(output, loaded, inside);
    const auto value = components == 1u ? values[0] : compose(state, valueType, std::span<const std::uint32_t>(values).first(components));
    return compose(state, resultType, std::array{value, rest});
}

std::uint32_t loadFunction(SpirvEmitterState& state, const MemoryInfo& memory, Shape& shape, std::uint32_t components, std::uint32_t valueType, std::uint32_t resultType) {
    return defineFunction(state, {memory.knownBuffer, shape.Format(), components, 0u}, "load_known_format" + nameOf(memory, shape, components), resultType, spv::FunctionControlInlineMask, [&](const Parameters& parameters) { return emitWhole(state, parameters, shape, components, valueType, resultType); });
}

std::uint32_t restFunction(SpirvEmitterState& state, const MemoryInfo& memory, Shape& shape, std::uint32_t components, std::uint32_t used, std::uint32_t valueType) {
    return defineFunction(state, {memory.knownBuffer, shape.Format(), components, used}, "load_known_rest" + nameOf(memory, shape, components) + "_u" + std::to_string(used), valueType, spv::FunctionControlDontInlineMask, [&](const Parameters& parameters) { return emitRest(state, parameters, shape, !memory.formatted, components, used, valueType); });
}

bool empty(const DescriptorValue& descriptor) {
    const auto& dwords = descriptor.dwords;
    return dwords[0] == 0u && (dwords[1] & 0xffffu) == 0u && (dwords[3] >> 30u) == 0u && ((dwords[3] >> 23u) & 1u) == 0u;
}

Constants emptyConstants() {
    return {EmptyBit.Put(1u)};
}

std::optional<std::uint32_t> immediate(const IrValue& instruction, std::uint32_t argument) {
    const IrValue* value = instruction.Argument(argument)->Resolve();
    if (!value->HasImmediate() || value->Type() != IrType::U32) return std::nullopt;
    return value->ImmediateU32();
}

std::uint32_t neverPartial(SpirvEmitterState& state, const IrValue& instruction, const MemoryInfo& memory, Shape& shape) {
    const auto offset = immediate(instruction, 2u);
    const auto scalar = immediate(instruction, 3u);
    if (!offset || !scalar || *scalar != 0u) return ConstantBool(state, false);
    const auto total = static_cast<std::uint64_t>(*offset) + memory.offset;
    if (total >= StrideBits.Mask() || (total & 3u) != 0u) return ConstantBool(state, false);
    const auto boundsEnd = shape.Formatted() ? shape.ElementBytes() : shape.End();
    return both(state, shape.Even(), Binary(state, spv::OpULessThanEqual, TypeBool(state), EmitAddU32(state, ConstantU32(state, static_cast<std::uint32_t>(total)), boundsEnd), bits(state, shape.Placement(), StrideBits)));
}

}

std::uint32_t Output::Pack() const {
    return CodeBits.Put(static_cast<std::uint32_t>(code)) | ShiftBits.Put(shift) | WidthBits.Put(width) | BeginBits.Put(begin) | EndBits.Put(end);
}

Output OutputOf(std::uint32_t word) {
    return {static_cast<Code>(CodeBits.Get(word)), ShiftBits.Get(word), WidthBits.Get(word), BeginBits.Get(word), EndBits.Get(word)};
}

void Note(const MemoryInfo& memory, KnownBuffer& known) {
    if (memory.kind != ResourceKind::Buffer || memory.d16) return;
    if (takesDescriptorFormat(memory)) known.formatted = true;
    else if (memory.typed || memory.dataBits == 32u) known.placed = true;
}

bool Used(const KnownBuffer& known) {
    return known.formatted || known.placed;
}

Constants WordsOf(const KnownBuffer& known, const DescriptorValue& descriptor) {
    if (GcnGuestShaders() || !Used(known) || descriptor.dwordCount != 4u) return {};
    if (empty(descriptor)) return emptyConstants();
    const auto& dwords = descriptor.dwords;
    Constants words{};
    const auto stride = (dwords[1] >> 16u) & 0x3fffu;
    const auto number = (dwords[3] >> 12u) & 0x7fu;
    const bool based = dwords[0] != 0u || (dwords[1] & 0xffffu) != 0u;
    const bool swizzled = stride != 0u && (dwords[1] >> 31u) != 0u;
    const bool laneIndexed = ((dwords[3] >> 23u) & 1u) != 0u;
    if (!based || swizzled || laneIndexed || (dwords[3] >> 30u) != 0u || number == 0u) return {};
    const auto misalignment = (dwords[0] | stride) & 3u;
    words[0] = StrideBits.Put(stride) | BoundsBits.Put(dwords[3] >> 28u) | MisalignmentBits.Put(dwords[0]) | PlacedBit.Put(1u);
    const auto undescribed = known.placed ? words : Constants{};
    if (!known.formatted) return words;
    if (number > static_cast<std::uint32_t>(IrBufferFormat::Format32_32_32_32Float)) return undescribed;
    const auto info = GetFormatInfo(static_cast<IrBufferFormat>(number));
    const auto alignment = std::min(info.byteSize, 4u);
    if (!describable(info) || (misalignment & (alignment - 1u)) != 0u) return undescribed;
    const bool integer = info.type == SpirvFormatComponentType::Uint || info.type == SpirvFormatComponentType::Sint;
    for (std::uint32_t index = 0; index < 4u; ++index) {
        const auto selector = (dwords[3] >> (index * 3u)) & 7u;
        if (selector == 2u || selector == 3u) return undescribed;
        Output output;
        if (selector == 1u) output.code = integer ? Code::IntegerOne : Code::FloatOne;
        else if (selector >= 4u) output = componentOf(info, (selector - 4u) % info.componentCount);
        words[1u + index] = output.Pack();
    }
    words[0] |= DescribedBit.Put(1u) | NarrowBit.Put(alignment < 4u ? 1u : 0u) | ElementBytesBits.Put(info.byteSize) | ElementAlignMaskBits.Put(alignment - 1u);
    return words;
}

void Seen::Settle(const std::vector<KnownBuffer>& known, ResourceSnapshot& snapshot) {
    snapshot.knownFormats.clear();
    if (GcnGuestShaders() || std::ranges::none_of(known, Used)) return;
    snapshot.knownFormats.resize(known.size());
    std::lock_guard lock(mutex);
    held.resize(known.size());
    for (std::size_t index = 0; index < known.size(); ++index) {
        if (!Used(known[index])) continue;
        const auto* descriptor = index < snapshot.knownBuffers.size() ? &snapshot.knownBuffers[index] : nullptr;
        const bool unread = descriptor == nullptr || descriptor->dwordCount != 4u || (!known[index].formatted && empty(*descriptor));
        const bool remembered = PlacedBit.Get(held[index][0]) != 0u;
        auto& words = snapshot.knownFormats[index];
        words = !unread ? WordsOf(known[index], *descriptor) : remembered ? held[index] : emptyConstants();
        if (!unread && !remembered && PlacedBit.Get(words[0]) != 0u) held[index] = words;
    }
}

bool Loads(const SpirvEmitterState& state, const IrValue& instruction, const MemoryInfo& memory, std::uint32_t components) {
    const auto& known = state.program.Info().knownBuffers;
    if (GcnGuestShaders() || state.registrationModules || !state.vectorLoads || memory.kind != ResourceKind::Buffer || memory.d16 || !memory.gpuDescriptor || memory.knownBuffer >= known.size()) return false;
    if (!StraightKnownBdaRead(state, instruction, memory, 32u) || instruction.ArgumentCount() < 4u || components == 0u || components > 4u) return false;
    const IrValue* handle = instruction.Argument(0)->Resolve();
    if (handle->Opcode() != IrOpcode::GetBufferResource || handle->ArgumentCount() != 4u) return false;
    if (takesDescriptorFormat(memory)) return known[memory.knownBuffer].formatted;
    if (!known[memory.knownBuffer].placed || (!memory.typed && memory.dataBits != 32u)) return false;
    return !memory.typed || describable(GetFormatInfo(instructionFormat(memory, components)));
}

std::uint32_t EmitLoad(SpirvValueEmitContext& context, const IrValue& instruction, std::uint32_t components, std::uint32_t enable, const std::function<std::uint32_t()>& general) {
    auto& state = context.state;
    const auto& memory = context.Memory(instruction);
    const auto anchor = KnownBdaAnchor(state, memory);
    if (!anchor) return general();
    const auto index = context.Arg(instruction, 1u);
    const auto offset = EmitAddU32(state, context.Arg(instruction, 2u), ConstantU32(state, memory.offset));
    const auto scalar = context.Arg(instruction, 3u);
    const auto records = context.Arg(*instruction.Argument(0)->Resolve(), 2u);
    const auto boolean = TypeBool(state);
    const auto type = components == 1u ? TypeU32(state) : TypeU32Composite(state, components);
    const auto zero = components == 1u ? ConstantU32(state, 0u) : ConstantU32CompositeZero(state, components);
    const auto resultType = state.module.Type(spv::OpTypeStruct, type, boolean);
    Shape shape(state, memory, components);
    const auto used = memory.formatted ? (1u << components) - 1u : UsedBdaDwords(instruction, components);
    if (used == 0u) return zero;
    const auto function = loadFunction(state, memory, shape, components, type, resultType);
    const auto restOf = restFunction(state, memory, shape, components, used, type);
    const auto usable = shape.Usable();
    const auto unusedRest = both(state, enable, negated(state, flag(state, shape.Placement(), EmptyBit)));
    const auto taken = state.module.AllocateId();
    const auto merge = state.module.AllocateId();
    const auto before = state.currentLabel;
    state.module.AddFunction(spv::OpSelectionMerge, merge, spv::SelectionControlMaskNone);
    state.module.AddFunction(spv::OpBranchConditional, usable, taken, merge);
    EmitLabel(state, taken);
    const auto call = [&](std::uint32_t called, std::uint32_t returned) {
        const auto result = state.module.AllocateId();
        state.module.AddFunction(spv::OpFunctionCall, returned, result, called, index, offset, scalar, records, enable, anchor->device, anchor->size);
        return result;
    };
    const auto result = call(function, resultType);
    const auto loaded = extract(state, type, result, 0u);
    const auto partial = both(state, extract(state, boolean, result, 1u), negated(state, neverPartial(state, instruction, memory, shape)));
    const auto settled = EmitValueIfElse(state, partial, type, [&] { return call(restOf, type); }, [&] { return loaded; });
    const auto leaving = state.currentLabel;
    state.module.AddFunction(spv::OpBranch, merge);
    EmitLabel(state, merge);
    const auto value = state.module.AllocateId();
    const auto unserved = state.module.AllocateId();
    state.module.AddFunction(spv::OpPhi, type, value, settled, leaving, zero, before);
    state.module.AddFunction(spv::OpPhi, boolean, unserved, ConstantBool(state, false), leaving, unusedRest, before);
    return EmitValueIfElse(state, unserved, type, general, [&] { return value; });
}

}
