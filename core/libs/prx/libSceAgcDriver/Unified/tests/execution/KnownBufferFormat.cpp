#include "prx/libSceAgcDriver/Graphics/include/Resources.hpp"
#include "prx/libSceAgcDriver/tests/execution/VulkanTestDevice.hpp"
#include <algorithm>
#include <array>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <iostream>
#include <random>
#include <set>
#include <span>
#include <string>
#include <vector>

#if defined(ANYPS5_UNIFIED)
#include "SpirvBackend/SpirvBufferFormat.hpp"
#include "SpirvBackend/SpirvKnownFormat.hpp"

namespace AgcDriver {

struct VulkanDeviceTestAccess {
    static Graphics::Context ContextOf(const VulkanDevice& device) { return device.graphicsContext(); }
};

}

namespace {

using AgcDriver::Graphics::Buffer;
using AgcDriver::Graphics::Require;
using ShaderRecompiler::RecompileResult;
using ShaderRecompiler::ShaderStage;
using ShaderRecompiler::SharedSpirv;
namespace KnownFormat = ShaderRecompiler::KnownFormat;

constexpr std::uint32_t Lanes = 32;
constexpr std::uint32_t Words = 16;
constexpr std::uint32_t MovingWords = 20;
constexpr std::uint32_t Records = 24;
constexpr std::size_t SourceBytes = 8192;
constexpr std::uint32_t SourceBase = 0x10000000u;
constexpr std::uint32_t OutputBase = 0x20000000u;
constexpr std::uint32_t LaneIndexBit = 1u << 23u;
constexpr std::uint32_t Untouched = 0xdeadbeefu;
constexpr std::uint32_t LastFormat = 77u;

alignas(256) constexpr std::array<std::uint32_t, 26> Code{
    0xe00c2000u, 0x80000400u, 0xe0082000u, 0x80000800u, 0xe0042000u, 0x80000b00u, 0xe0002000u, 0x80000d00u,
    0xe0002004u, 0x80000e00u, 0xe00c2008u, 0x80001000u, 0xbf8c3f70u, 0xe0782000u, 0x80010400u, 0xe07c2010u,
    0x80010800u, 0xe074201cu, 0x80010b00u, 0xe0702024u, 0x80010d00u, 0xe0702028u, 0x80010e00u, 0xe0782030u,
    0x80011000u, 0xbf810000u,
};

using Descriptor = std::array<std::uint32_t, 4>;

Descriptor sourceDescriptor(std::uint32_t format, std::uint32_t stride, std::uint32_t selectors, std::uint32_t bounds) {
    return {SourceBase, stride << 16u, bounds == 3u ? Records * std::max(stride, 1u) : Records, (bounds << 28u) | (1u << 24u) | (format << 12u) | selectors};
}

ShaderRecompiler::DescriptorValue valueOf(const Descriptor& descriptor) {
    ShaderRecompiler::DescriptorValue value;
    std::copy(descriptor.begin(), descriptor.end(), value.dwords.begin());
    value.dwordCount = 4u;
    value.availableDwordMask = 0xfu;
    return value;
}

ShaderRecompiler::KnownBuffer readAs(bool formatted, bool placed) {
    ShaderRecompiler::KnownBuffer known;
    known.formatted = formatted;
    known.placed = placed;
    return known;
}

KnownFormat::Constants wordsOf(const Descriptor& descriptor) {
    return KnownFormat::WordsOf(readAs(true, false), valueOf(descriptor));
}

struct Registers {
    std::uint32_t scalarOffset = 0;
    std::uint32_t offsetStep = 0;
};

RecompileResult compile(const AgcDriver::VulkanDevice& device, const Descriptor& source, std::span<const std::uint32_t> code = Code, std::uint32_t outputWords = Words) {
    const std::array<std::uint32_t, 10> userData{source[0], source[1], source[2], source[3], OutputBase, (outputWords * 4u) << 16u, Lanes, 0x11016facu, 0u, 0u};
    const std::array<ShaderRecompiler::MemoryRegion, 1> memory{{{reinterpret_cast<std::uintptr_t>(code.data()), std::as_bytes(code)}}};
    const ShaderRecompiler::ShaderComputeStageInfo compute{{Lanes, 1, 1}, 0u, {false, false, false}, false, 1};
    ShaderRecompiler::RecompileRequest request{
        {ShaderStage::Compute, reinterpret_cast<std::uintptr_t>(code.data()), code, 0, {}},
        {32, 0, std::span(userData).first(code.data() == Code.data() ? 8u : 10u), compute, std::nullopt, std::nullopt, memory},
        device.Target(),
        {0, 0, 0, 128}
    };
    request.target.directResources = true;
    return ShaderRecompiler::Recompile(request);
}

struct Load {
    std::uint32_t offset;
    std::uint32_t components;
};

constexpr std::array<Load, 6> Loads{{{0u, 4u}, {0u, 3u}, {0u, 2u}, {0u, 1u}, {4u, 1u}, {8u, 4u}}};

std::uint32_t loadsPastTheStride(const Descriptor& descriptor) {
    const auto stride = descriptor[1] >> 16u;
    const auto elementBytes = ShaderRecompiler::GetFormatInfo(static_cast<ShaderRecompiler::IrBufferFormat>((descriptor[3] >> 12u) & 0x7fu)).byteSize;
    return static_cast<std::uint32_t>(std::ranges::count_if(Loads, [&](const Load& load) {
        return load.offset + elementBytes > stride;
    }));
}

std::uint32_t callsOf(const SharedSpirv& module, const std::string& prefix) {
    const auto words = module.Words();
    std::set<std::uint32_t> named;
    std::uint32_t calls = 0;
    for (std::size_t cursor = 5; cursor < words.size();) {
        const auto count = words[cursor] >> 16u;
        Require(count != 0u && count <= words.size() - cursor, "known buffer format: malformed SPIR-V");
        const auto op = words[cursor] & 0xffffu;
        if (op == spv::OpName && count > 2u && std::string(reinterpret_cast<const char*>(&words[cursor + 2])).starts_with(prefix)) named.insert(words[cursor + 1]);
        if (op == spv::OpFunctionCall && count >= 4u && named.contains(words[cursor + 3])) ++calls;
        cursor += count;
    }
    return calls;
}

class Bench {
public:
    explicit Bench(AgcDriver::VulkanDevice& device) : device(device), context(AgcDriver::VulkanDeviceTestAccess::ContextOf(device)), source(context, SourceBytes, Usage), output(context, Lanes * MovingWords * sizeof(std::uint32_t), Usage) {
        std::mt19937 random(7);
        auto words = sourceWords();
        for (auto& word : words) word = static_cast<std::uint32_t>(random());
        constexpr std::array<std::uint32_t, 16> special{0u, 0x80000000u, 0x3f800000u, 0x7f800000u, 0xff800000u, 0x7fc00001u, 0x00000001u, 0xffffffffu, 0x807fff01u, 0x3c00bc00u, 0xfc007c00u, 0x7fff8000u, 0x80808080u, 0x7f7f7f7fu, 0xc0490fdbu, 0x00010001u};
        std::copy(special.begin(), special.end(), words.begin());
    }

    std::span<const std::uint32_t> Source() { return sourceWords(); }

    std::vector<std::uint32_t> Run(RecompileResult shader, const Descriptor& descriptor, std::uint32_t groups = 1u, std::span<const std::uint32_t> code = Code, std::uint32_t outputWords = Words, Registers registers = {}) {
        const auto stride = (descriptor[1] >> 16u) & 0x3fffu;
        const auto sourceSize = stride == 0u ? descriptor[2] : stride * descriptor[2];
        for (std::uint32_t word = 0; word < 4u; ++word) put(shader, word, descriptor[word]);
        if (code.data() != Code.data()) {
            put(shader, 8u, registers.scalarOffset);
            put(shader, 9u, registers.offsetStep);
        }
        const auto first = shader.shaderDataDwords - 2u * ShaderRecompiler::KnownBufferDwords;
        serve(shader, first, source.DeviceAddress(), sourceSize);
        serve(shader, first + ShaderRecompiler::KnownBufferDwords, output.DeviceAddress(), static_cast<std::uint32_t>(output.Bytes().size()));
        auto results = std::span<std::uint32_t>(reinterpret_cast<std::uint32_t*>(output.Bytes().data()), Lanes * outputWords);
        std::ranges::fill(results, Untouched);
        device.Dispatch(shader, groups, 1, 1, {}, reinterpret_cast<std::uintptr_t>(code.data()));
        device.WaitIdle();
        return {results.begin(), results.end()};
    }

private:
    static constexpr VkBufferUsageFlags Usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT;

    std::span<std::uint32_t> sourceWords() { return {reinterpret_cast<std::uint32_t*>(source.Bytes().data()), SourceBytes / sizeof(std::uint32_t)}; }

    static void put(RecompileResult& shader, std::uint32_t dword, std::uint32_t value) {
        if (!shader.pushConstants.empty()) {
            Require((dword + 1u) * sizeof(value) <= shader.pushConstants.size(), "known buffer format: a shader data word lies outside the push constants");
            std::memcpy(shader.pushConstants.data() + dword * sizeof(value), &value, sizeof(value));
            return;
        }
        const auto data = std::ranges::find_if(shader.bindings, [](const auto& binding) { return binding.role == ShaderRecompiler::DescriptorRole::ShaderData; });
        Require(data != shader.bindings.end(), "known buffer format: the shader has no shader data");
        data->guestDescriptor.at(dword) = value;
    }

    static void serve(RecompileResult& shader, std::uint32_t first, std::uint64_t address, std::uint32_t bytes) {
        put(shader, first, static_cast<std::uint32_t>(address));
        put(shader, first + 1u, static_cast<std::uint32_t>(address >> 32u));
        put(shader, first + 2u, bytes);
    }

    AgcDriver::VulkanDevice& device;
    const AgcDriver::Graphics::Context context;
    Buffer source;
    Buffer output;
};

std::string hex(std::uint32_t value) {
    char text[16];
    std::snprintf(text, sizeof(text), "0x%08x", value);
    return text;
}

std::string nameOf(const Descriptor& descriptor) {
    return "format " + std::to_string((descriptor[3] >> 12u) & 0x7fu) + " stride " + std::to_string(descriptor[1] >> 16u) + " bounds " + std::to_string((descriptor[3] >> 28u) & 3u) + " word3 " + hex(descriptor[3]);
}

void testUnknownDescriptorsKeepTheGeneralLoad() {
    const auto refused = [](const Descriptor& descriptor, const char* why) {
        const auto words = wordsOf(descriptor);
        Require(std::ranges::all_of(words, [](std::uint32_t word) { return word == 0u; }), std::string("known buffer format: ") + why);
    };
    const auto plain = sourceDescriptor(LastFormat, 16u, 0xfacu, 0u);
    Require(wordsOf(plain)[0] != 0u, "known buffer format: a plain 32_32_32_32_FLOAT V# is refused");
    Require(wordsOf({})[0] != 0u && wordsOf({})[1] == 0u, "known buffer format: an empty V# is not the constant zero");
    refused({plain[0] + 1u, plain[1], plain[2], plain[3]}, "a misaligned base is taken");
    refused(sourceDescriptor(LastFormat, 18u, 0xfacu, 0u), "a misaligned stride is taken");
    refused({plain[0], plain[1] | 0x80000000u, plain[2], plain[3]}, "a swizzled V# is taken");
    refused({plain[0], plain[1], plain[2], plain[3] | LaneIndexBit}, "a V# that adds the lane index is taken");
    refused({plain[0], plain[1], plain[2], plain[3] | 0x40000000u}, "a V# of another resource type is taken");
    refused(sourceDescriptor(LastFormat, 16u, 0xfaau, 0u), "a reserved selector is taken");
    refused(sourceDescriptor(0u, 16u, 0xfacu, 0u), "format 0 is taken");
    refused(sourceDescriptor(LastFormat + 1u, 16u, 0xfacu, 0u), "a format past the last one is taken");
    Require(wordsOf(sourceDescriptor(1u, 1u, 0xfacu, 0u))[0] != 0u, "known buffer format: a byte V# with stride 1 is refused");
    Require(wordsOf(plain) == wordsOf({plain[0] + 4096u, plain[1], plain[2] + 5u, plain[3]}), "known buffer format: another address or size changes the constants");
}

void testUnreadDescriptorsReuseTheLastConstants() {
    const std::vector<ShaderRecompiler::KnownBuffer> known{readAs(true, false), readAs(false, true), readAs(false, false)};
    KnownFormat::Seen seen;
    const auto settle = [&](const ShaderRecompiler::DescriptorValue& formatted, const ShaderRecompiler::DescriptorValue& placed) {
        ShaderRecompiler::ResourceSnapshot snapshot;
        snapshot.knownBuffers = {formatted, placed, valueOf({})};
        seen.Settle(known, snapshot);
        return snapshot.knownFormats;
    };
    const auto real = valueOf(sourceDescriptor(LastFormat, 16u, 0xfacu, 0u));
    const auto other = valueOf(sourceDescriptor(LastFormat, 32u, 0xfacu, 0u));
    const ShaderRecompiler::DescriptorValue unread;
    const auto before = settle(unread, unread);
    const auto first = settle(real, real);
    Require(before[0] == wordsOf({}) && before[1] == before[0] && first[0] != before[0] && first[1] != before[1], "known buffer format: a V# nobody read yet is not empty");
    Require(settle(unread, unread) == first, "known buffer format: a V# a draw does not read makes another variant");
    Require(settle(valueOf({}), valueOf({}))[0] == before[0] && settle(valueOf({}), valueOf({}))[1] == first[1], "known buffer format: an empty V# is told apart where no format needs it");
    Require(settle(other, other)[0] != first[0] && settle(unread, unread) == first, "known buffer format: another V# replaced the constants of the first");
    Require(first[2] == KnownFormat::Constants{}, "known buffer format: a buffer without such loads has constants");
}

void testEveryFormatMatches(const AgcDriver::VulkanDevice& device, Bench& bench) {
    constexpr std::array<std::uint32_t, 5> selectors{0xfacu, 0x977u, 0x204u, 0x829u, 0xb6du};
    const auto general = compile(device, {SourceBase, 16u << 16u, Records, 0x01016facu | LaneIndexBit});
    Require(callsOf(general.spirv, "load_known_formatted_gpu_buffer") == Loads.size() && callsOf(general.spirv, "load_known_format_b") == 0u, "known buffer format: a V# without constants does not take the general load");
    std::size_t compared = 0;
    std::size_t filled = 0;
    for (std::uint32_t format = 1; format <= LastFormat; ++format) {
        const auto info = ShaderRecompiler::GetFormatInfo(static_cast<ShaderRecompiler::IrBufferFormat>(format));
        const std::array<std::uint32_t, 4> strides{info.byteSize, info.byteSize * 2u, std::max(info.byteSize, 4u) + 8u, 4u};
        {
            const auto bounds = (format * 7u / 3u) % 4u;
            const auto descriptor = sourceDescriptor(format, strides[(format + bounds) % strides.size()], selectors[(format / 2u + bounds) % selectors.size()], bounds);
            Require(wordsOf(descriptor)[0] != 0u, "known buffer format: no constants for " + nameOf(descriptor));
            const auto known = compile(device, descriptor);
            const auto kept = loadsPastTheStride(descriptor);
            Require(callsOf(known.spirv, "load_known_formatted_gpu_buffer") == 0u && callsOf(known.spirv, "load_known_format_b") == Loads.size(), "known buffer format: a load stays general for " + nameOf(descriptor));
            Require(callsOf(known.spirv, "load_known_rest_b") == kept, "known buffer format: the wrong loads can reach past the stride for " + nameOf(descriptor));
            const auto expected = bench.Run(general, descriptor);
            const auto actual = bench.Run(known, descriptor);
            for (std::size_t word = 0; word < expected.size(); ++word) {
                Require(actual[word] == expected[word], "known buffer format: " + nameOf(descriptor) + " lane " + std::to_string(word / Words) + " word " + std::to_string(word % Words) + " is " + hex(actual[word]) + ", the general load gives " + hex(expected[word]));
                if (word % Words != 11u) filled += expected[word] != 0u && expected[word] != Untouched ? 1u : 0u;
            }
            ++compared;
        }
    }
    Require(filled > compared * 100u, "known buffer format: almost every loaded value is zero");
    const auto plain = sourceDescriptor(LastFormat, 16u, 0xfacu, 0u);
    const auto loaded = bench.Run(compile(device, plain), plain);
    for (std::uint32_t lane = 0; lane < Lanes; ++lane) {
        for (std::uint32_t word = 0; word < 4u; ++word) Require(loaded[lane * Words + word] == (lane < Records ? bench.Source()[lane * 4u + word] : 0u), "known buffer format: 32_32_32_32_FLOAT does not load the source words");
    }
    std::cout << "known buffer format: " << compared << " descriptors match the general load, " << filled << " values other than zero\n";
}

std::vector<std::uint32_t> movingCode(std::uint32_t typedFormat) {
    return {
        0x2c040083u, 0xd5690003u, 0x00001300u, 0xe0383000u, 0x08000402u, 0xe03c3000u, 0x08000802u, 0xe0343000u, 0x08000b02u, 0xe0303000u,
        0x08000d02u, 0xe8033000u | (typedFormat << 19u), 0x08000e02u, 0xe00c3000u, 0x08001202u, 0xbf8c3f70u, 0xe0782000u, 0x80010400u, 0xe0782010u, 0x80010800u,
        0xe0782020u, 0x80010c00u, 0xe0782030u, 0x80011000u, 0xe0742040u, 0x80011400u, 0xbf810000u,
    };
}

void testMovingLoadsMatch(const AgcDriver::VulkanDevice& device, Bench& bench) {
    constexpr std::array<std::uint32_t, 3> formats{LastFormat, 56u, 71u};
    constexpr std::array<std::uint32_t, 8> strides{16u, 12u, 0u, 20u, 64u, 1u, 2u, 6u};
    constexpr std::array<Registers, 8> moves{{{0u, 4u}, {0u, 16u}, {4u, 8u}, {64u, 4u}, {0u, 1u}, {2u, 4u}, {0u, 0xfffffffcu}, {3u, 5u}}};
    static std::array<std::vector<std::uint32_t>, 3> codes;
    std::array<RecompileResult, 3> generals;
    for (std::size_t index = 0; index < codes.size(); ++index) {
        codes[index] = movingCode(formats[index]);
        generals[index] = compile(device, {SourceBase, 16u << 16u, Records, 0x01016facu | LaneIndexBit}, codes[index], MovingWords);
        Require(callsOf(generals[index].spirv, "load_known_format_b") == 0u, "known buffer format: a V# without constants does not take the general loads");
    }
    std::size_t filled = 0;
    for (std::size_t test = 0; test < strides.size() * 4u; ++test) {
        const auto stride = strides[test % strides.size()];
        const auto bounds = static_cast<std::uint32_t>(test % 4u);
        const auto pick = test % formats.size();
        Descriptor descriptor{SourceBase, stride << 16u, bounds == 3u ? std::max(stride * 3u, 90u) : stride == 0u ? 90u : 3u, (bounds << 28u) | (1u << 24u) | (formats[(test / 3u) % formats.size()] << 12u) | 0xfacu};
        const auto known = compile(device, descriptor, codes[pick], MovingWords);
        Require(callsOf(known.spirv, "load_known_format_b") == (stride % 4u == 0u ? 6u : 5u), "known buffer format: a moving load has no short path for " + nameOf(descriptor));
        Require((callsOf(known.spirv, "load_known_formatted_gpu_buffer") == 0u) == (stride % 4u == 0u), "known buffer format: the wrong moving loads stay general for " + nameOf(descriptor));
        for (const auto& registers : moves) {
            const auto expected = bench.Run(generals[pick], descriptor, 1u, codes[pick], MovingWords, registers);
            const auto actual = bench.Run(known, descriptor, 1u, codes[pick], MovingWords, registers);
            for (std::size_t word = 0; word < expected.size(); ++word) {
                Require(actual[word] == expected[word], "known buffer format: moving, " + nameOf(descriptor) + " scalar offset " + std::to_string(registers.scalarOffset) + " step " + std::to_string(static_cast<std::int32_t>(registers.offsetStep)) + " lane " + std::to_string(word / MovingWords) + " word " + std::to_string(word % MovingWords) + " is " + hex(actual[word]) + ", the general load gives " + hex(expected[word]));
                filled += expected[word] != 0u && word % MovingWords < 18u ? 1u : 0u;
            }
        }
    }
    Require(filled > 8000u, "known buffer format: almost every moving load is zero");
    std::cout << "known buffer format: moving loads match, " << filled << " values other than zero\n";
}

constexpr std::uint32_t ScalarWords = 16;

struct ScalarLoad {
    std::uint32_t opcode;
    std::uint32_t offset;
    std::uint32_t dwords;
};

constexpr std::array<ScalarLoad, 4> ScalarLoads{{{11u, 0x10u, 8u}, {10u, 0u, 4u}, {9u, 4u, 2u}, {8u, 8u, 1u}}};

std::vector<std::uint32_t> scalarCode() {
    constexpr std::uint32_t FirstScalar = 16;
    constexpr std::uint32_t OffsetRegister = 8;
    std::vector<std::uint32_t> code;
    std::uint32_t loaded = 0;
    for (const auto& load : ScalarLoads) {
        code.push_back(0xf4000000u | (load.opcode << 18u) | ((FirstScalar + loaded) << 6u));
        code.push_back((OffsetRegister << 25u) | load.offset);
        loaded += load.dwords;
    }
    code.push_back(0xbf8c0000u);
    for (std::uint32_t word = 0; word < ScalarWords; ++word) code.push_back(0x7e000200u | ((4u + word) << 17u) | (word < loaded ? FirstScalar + word : 0x80u));
    for (std::uint32_t row = 0; row < ScalarWords / 4u; ++row) {
        code.push_back(0xe0782000u | (row * 16u));
        code.push_back(0x80010000u | ((4u + row * 4u) << 8u));
    }
    code.push_back(0xbf810000u);
    return code;
}

void testScalarLoadsAtMovingOffsets(const AgcDriver::VulkanDevice& device, Bench& bench) {
    static const auto code = scalarCode();
    const std::array<Descriptor, 6> descriptors{{
        {SourceBase, 16u << 16u, 3u, 0x01016facu},
        {SourceBase, 0u, 90u, 0x31016facu},
        {SourceBase, 0u, 3u, 0x31016facu},
        {SourceBase, 4u << 16u, 1u, 0x01016facu},
        {SourceBase, 256u << 16u, 16u, 0x01016facu},
        {SourceBase, 1u << 16u, 64u, 0x31016facu},
    }};
    const auto shader = compile(device, descriptors[0], code, ScalarWords);
    Require(callsOf(shader.spirv, "load_scalar_partial") == 4u, "known buffer format: the scalar loads do not take the short path");
    std::size_t filled = 0;
    std::size_t outside = 0;
    for (const auto& descriptor : descriptors) {
        const auto stride = descriptor[1] >> 16u;
        const auto size = (stride == 0u ? descriptor[2] : stride * descriptor[2]) & ~3u;
        for (const std::uint32_t offset : {0u, 1u, 3u, 4u, 8u, 12u, 20u, size - 40u, size - 24u, size - 20u, size - 16u, size - 12u, size - 8u, size - 4u, size, size + 4u, 0x7ffffff0u, 0x80000000u, 0xffffffe0u, 0xfffffff0u, 0xfffffffcu, 0xffffffffu}) {
            const auto actual = bench.Run(shader, descriptor, 1u, code, ScalarWords, {offset, 0u});
            std::uint32_t word = 0;
            for (const auto& load : ScalarLoads) {
                for (std::uint32_t dword = 0; dword < load.dwords; ++dword, ++word) {
                    const auto address = std::uint64_t{offset} + load.offset + dword * 4u;
                    const auto byte = static_cast<std::uint32_t>(address) & ~3u;
                    const bool inside = address <= 0xffffffffu && byte < size;
                    const auto expected = inside ? bench.Source()[byte / 4u] : 0u;
                    filled += inside ? 1u : 0u;
                    outside += inside ? 0u : 1u;
                    Require(actual[word] == expected, "known buffer format: scalar load " + nameOf(descriptor) + " offset " + hex(offset) + " word " + std::to_string(word) + " is " + hex(actual[word]) + ", the buffer holds " + hex(expected));
                }
            }
        }
    }
    Require(filled > 300u && outside > 300u, "known buffer format: the scalar loads miss one side of the buffer end");
    std::cout << "known buffer format: scalar loads match, " << filled << " words inside and " << outside << " outside the buffer\n";
}

void compareTimes(const AgcDriver::VulkanDevice& device, Bench& bench) {
    constexpr std::uint32_t Groups = 8192;
    const auto time = [&](const RecompileResult& shader, const Descriptor& descriptor) {
        bench.Run(shader, descriptor, 16u);
        double best = 1e9;
        for (int round = 0; round < 3; ++round) {
            const auto started = std::chrono::steady_clock::now();
            bench.Run(shader, descriptor, Groups);
            best = std::min(best, std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - started).count());
        }
        return best;
    };
    const auto general = compile(device, {SourceBase, 16u << 16u, Records, 0x01016facu | LaneIndexBit});
    for (const std::uint32_t format : {LastFormat, 56u, 71u}) {
        const auto info = ShaderRecompiler::GetFormatInfo(static_cast<ShaderRecompiler::IrBufferFormat>(format));
        const auto descriptor = sourceDescriptor(format, info.byteSize, 0xfacu, 0u);
        std::printf("known buffer format: %u groups of format %u: general %.2f ms, known %.2f ms\n", Groups, format, time(general, descriptor), time(compile(device, descriptor), descriptor));
    }
}

}

int main() {
    try {
        testUnknownDescriptorsKeepTheGeneralLoad();
        testUnreadDescriptorsReuseTheLastConstants();
        const auto device = OpenVulkanTestDevice();
        if (!device) return VulkanTestSkipped;
        {
            Bench bench(*device);
            testScalarLoadsAtMovingOffsets(*device, bench);
            testMovingLoadsMatch(*device, bench);
            testEveryFormatMatches(*device, bench);
            compareTimes(*device, bench);
            device->WaitIdle();
        }
        std::puts("known buffer format tests passed");
        return 0;
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}

#else
int main() {
    std::puts("skipped, the unified backend is not built");
    return VulkanTestSkipped;
}
#endif
