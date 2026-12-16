#include "prx/libSceAgcDriver/Execution/include/Driver.hpp"
#include "prx/libSceAgcDriver/Execution/include/Driver/Driver.hpp"
#include "prx/libSceAgcDriver/Execution/include/GuestMemory.hpp"
#include "prx/libSceAgc/Shader/include/ShaderConstants.hpp"
#include "prx/libSceAgcDriver/Submit/include/Dcb.hpp"
#include "prx/libc/include/GuestAllocations.hpp"
#include "prx/libc/include/GuestArena.hpp"
#include "prx/libc/include/GuestWriteWatch.hpp"
#include "../ViewedGuestBlock.hpp"
#include "prx/libSceAgcDriver/Unified/include/Resolve.hpp"
#include "prx/libSceAgcDriver/Unified/include/DrawRecorder.hpp"
#include "prx/libSceAgcDriver/Graphics/include/Resources.hpp"
#include "prx/libSceAgcDriver/Graphics/include/Recorder.hpp"
#include "VulkanTestDevice.hpp"
#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <sys/mman.h>
#endif
#include <algorithm>
#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <initializer_list>
#include <iostream>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
#include <vector>
#include "prx/libSceAgcDriver/Unified/include/RecordLoop.hpp"
#include "prx/libSceAgcDriver/Execution/include/VulkanDevice.hpp"
#include <chrono>
#include <mutex>
#include <cstdlib>
#include <span>

#if defined(ANYPS5_UNIFIED)

namespace {

using AgcDriver::Graphics::Require;
namespace Loop = AgcDriver::Unified::Loop;

constexpr std::size_t BlockBytes = 65536;
constexpr std::size_t FetchBufferTableOffset = 0x000;
constexpr std::size_t FetchAttribTableOffset = 0x100;
constexpr std::size_t VertexSlotsOffset = 0x400;
constexpr std::size_t InstanceSlotsOffset = 0x800;
constexpr std::size_t IndexOffset = 0x1000;
constexpr std::size_t RecordOffset = 0x2000;
constexpr std::size_t LabelOffset = 0x3000;
constexpr std::uint32_t SlotRecords = 64;
constexpr std::uint32_t Instances = 4;
constexpr std::uint32_t OutputSlots = SlotRecords * Instances;
constexpr std::uint32_t Unwritten = 0xdeadbeefu;
constexpr std::uint32_t UserDataBase = 0x8c;
constexpr std::uint32_t BaseVertexWord = 8;
constexpr std::uint32_t StartInstanceWord = 9;
constexpr std::uint32_t RenderTargetTileMode = 0x1b;

alignas(256) constexpr std::array<std::uint32_t, 30> FetchVertexCode{
    0x7e020280u, 0x7e040280u,
    0xd70f6a05u, 0x00020a10u,
    0xd70f6a08u, 0x00021011u,
    0xf4080506u, 0xfa000000u,
    0xf4080606u, 0xfa000010u,
    0x02060b08u,
    0xbf8cc07fu,
    0xe0002000u, 0x80050a03u,
    0xe0002000u, 0x80060b03u,
    0xbf8c3f70u,
    0x4a08170au, 0x34080884u,
    0x7e180301u, 0x7e1a0302u, 0x7e1c0305u, 0x7e1e0308u,
    0xe0781000u, 0x80020c04u,
    0x7e200280u, 0x7e2202f2u,
    0xf80008cfu, 0x11101010u,
    0xbf810000u,
};

alignas(256) constexpr std::array<std::uint32_t, 7> PixelCode{0x7e0002f2u, 0x7e0202f2u, 0x7e0402f2u, 0x7e0602f2u, 0xf800080fu, 0x03020100u, 0xbf810000u};

struct FetchHeader {
    Shader shader{};
    ShaderUserData userData{};
    std::array<std::uint16_t, ShaderRegs::AGC_DIRECT_RESOURCE_TYPE_COUNT> direct{};
    std::array<ShaderSemantic, 2> semantics{};
};

alignas(8) FetchHeader FetchVertexHeader{};

void RegisterFetchVertex() {
    auto& header = FetchVertexHeader;
    header.direct.fill(ShaderRegs::AGC_ILLEGAL_DIRECT_OFFSET);
    header.direct[static_cast<std::size_t>(ShaderRegs::AgcDirectResourceType::PtrVertexBufferTable)] = 4;
    header.direct[static_cast<std::size_t>(ShaderRegs::AgcDirectResourceType::PtrVertexAttribDescTable)] = 6;
    header.userData.direct_resource_offset = header.direct.data();
    header.userData.direct_resource_count = static_cast<std::uint16_t>(header.direct.size());
    header.semantics[0].semantic = 0;
    header.semantics[0].hardware_mapping = 10;
    header.semantics[0].size_in_elements = 1;
    header.semantics[1].semantic = 1;
    header.semantics[1].hardware_mapping = 11;
    header.semantics[1].size_in_elements = 1;
    header.shader.file_header = 0x34333231u;
    header.shader.version = 0x18u;
    header.shader.header_size = sizeof(FetchHeader);
    header.shader.shader_size = static_cast<std::uint32_t>(sizeof(FetchVertexCode));
    header.shader.code = FetchVertexCode.data();
    header.shader.type = 2;
    header.shader.user_data = &header.userData;
    header.shader.input_semantics = header.semantics.data();
    header.shader.num_input_semantics = static_cast<std::uint32_t>(header.semantics.size());
    AgcDriverRegisterShader_nid_postfix(&header.shader);
}

struct PixelHeader {
    Shader shader{};
    ShaderUserData userData{};
};

alignas(8) PixelHeader PixelShaderHeader{};

void RegisterPixel() {
    auto& header = PixelShaderHeader;
    header.shader.file_header = 0x34333231u;
    header.shader.version = 0x18u;
    header.shader.header_size = sizeof(PixelHeader);
    header.shader.shader_size = static_cast<std::uint32_t>(sizeof(PixelCode));
    header.shader.code = PixelCode.data();
    header.shader.type = 1;
    header.shader.user_data = &header.userData;
    AgcDriverRegisterShader_nid_postfix(&header.shader);
}

class GuestBlock {
public:
    GuestBlock() {
#ifdef _WIN32
        block = static_cast<std::uint8_t*>(GuestArena::GuestArenaAllocate_nid_postfix(BlockBytes, 65536));
        if (block != nullptr) GuestArena::GuestArenaCommit_nid_postfix(block, BlockBytes, PAGE_READWRITE, BlockBytes);
#elif defined(__linux__)
        block = ViewedGuestBlock::Allocate(BlockBytes);
#endif
        Require(block != nullptr, "draw offsets: cannot allocate a guest block");
        std::memset(block, 0, BlockBytes);
        GuestAllocations::Mutation().Add(block, BlockBytes, true, true, true);
    }

    GuestBlock(const GuestBlock&) = delete;
    GuestBlock& operator=(const GuestBlock&) = delete;

    std::uint64_t At(std::size_t offset) const { return static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(block + offset)); }
    std::uint8_t* Bytes(std::size_t offset) const { return block + offset; }

private:
    std::uint8_t* block = nullptr;
};

std::array<std::uint32_t, 4> SlotDescriptor(std::uint64_t address) {
    return {static_cast<std::uint32_t>(address), static_cast<std::uint32_t>((address >> 32u) & 0xffffu) | (4u << 16u), SlotRecords, 0x01014facu};
}

std::array<std::uint32_t, 4> OutputDescriptor(std::uint64_t address) {
    return {static_cast<std::uint32_t>(address), static_cast<std::uint32_t>((address >> 32u) & 0xffffu), OutputSlots * 16u, 0x31016facu};
}

void Append(std::vector<std::uint32_t>& commands, std::uint32_t opcode, std::initializer_list<std::uint32_t> payload) {
    commands.push_back(0xc0000000u | (static_cast<std::uint32_t>(payload.size() - 1) << 16u) | (opcode << 8u));
    commands.insert(commands.end(), payload);
}

struct Offsets {
    std::uint32_t vertex;
    std::uint32_t instance;
};

enum class Kind { Direct, Indirect, MultiIndirect, IndirectWithoutRegisters, IndirectCrossed };

struct Case {
    const char* name;
    Kind kind;
    std::vector<Offsets> draws;
    Offsets registers;
};

class Scene {
public:
    Scene() {
        for (std::uint32_t record = 0; record < SlotRecords; ++record) {
            const std::uint32_t instance = record * SlotRecords;
            std::memcpy(inputs.Bytes(VertexSlotsOffset + record * 4u), &record, 4);
            std::memcpy(inputs.Bytes(InstanceSlotsOffset + record * 4u), &instance, 4);
        }
        const std::array<std::uint32_t, 2> attributes{0u, 1u | (1u << 26u)};
        std::memcpy(inputs.Bytes(FetchAttribTableOffset), attributes.data(), sizeof(attributes));
        const auto vertex = SlotDescriptor(inputs.At(VertexSlotsOffset));
        const auto instance = SlotDescriptor(inputs.At(InstanceSlotsOffset));
        std::memcpy(inputs.Bytes(FetchBufferTableOffset), vertex.data(), sizeof(vertex));
        std::memcpy(inputs.Bytes(FetchBufferTableOffset + 16u), instance.data(), sizeof(instance));
        const std::array<std::uint32_t, 3> indices{0u, 1u, 2u};
        std::memcpy(inputs.Bytes(IndexOffset), indices.data(), sizeof(indices));
    }

    std::string Run(const Case& test) {
        const bool direct = test.kind == Kind::Direct;
        for (std::size_t record = 0; !direct && record < test.draws.size(); ++record) {
            const std::array<std::uint32_t, 5> words{3u, 1u, 0u, test.draws[record].vertex, test.draws[record].instance};
            std::memcpy(inputs.Bytes(RecordOffset + record * sizeof(words)), words.data(), sizeof(words));
        }
        const GuestBlock output;
        for (std::uint32_t word = 0; word < OutputSlots * 4u; ++word) std::memcpy(output.Bytes(word * 4u), &Unwritten, 4);

        std::vector<std::uint32_t> commands;
        state(commands, output);
        std::uint64_t issued = 0;
        if (direct) {
            for (const auto& draw : test.draws) {
                offsets(commands, draw);
                Append(commands, 0x2d, {3, 2});
                ++issued;
            }
        } else {
            offsets(commands, test.registers);
            const auto records = inputs.At(0);
            Append(commands, 0x11, {1u, static_cast<std::uint32_t>(records), static_cast<std::uint32_t>(records >> 32u)});
            const auto indices = inputs.At(IndexOffset);
            Append(commands, 0x26, {static_cast<std::uint32_t>(indices), static_cast<std::uint32_t>(indices >> 32u)});
            Append(commands, 0x13, {3u});
            Append(commands, 0x79, {0x243, 0x401u});
            const bool named = test.kind != Kind::IndirectWithoutRegisters;
            const bool crossed = test.kind == Kind::IndirectCrossed;
            const std::uint32_t baseVertex = named ? UserDataBase + (crossed ? StartInstanceWord : BaseVertexWord) : 0u;
            const std::uint32_t startInstance = named ? UserDataBase + (crossed ? BaseVertexWord : StartInstanceWord) : 0u;
            if (test.kind == Kind::MultiIndirect) {
                Append(commands, 0x38, {static_cast<std::uint32_t>(RecordOffset), baseVertex, startInstance, 0u, static_cast<std::uint32_t>(test.draws.size()), 0u, 0u, 20u, 0u});
                ++issued;
            } else {
                for (std::size_t record = 0; record < test.draws.size(); ++record) {
                    Append(commands, 0x25, {static_cast<std::uint32_t>(RecordOffset + record * 20u), baseVertex, startInstance, 0u});
                    ++issued;
                }
            }
        }
        ++released;
        const auto label = inputs.At(LabelOffset);
        Append(commands, 0x49, {0x06200504u, 0x20000000u, static_cast<std::uint32_t>(label), static_cast<std::uint32_t>(label >> 32u), released, 0u, 0u});
        auto& driver = AgcDriver::DriverDetail::Driver::Get();
        const auto serial = driver.SerialProgress().first;
        const auto before = Loop::Counts();
        const Packet packet{commands.data(), static_cast<std::uint32_t>(commands.size()), 0, {}};
        Require(sceAgcDriverSubmitDcb(&packet) == 0, std::string(test.name) + ": the submission failed");
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(20);
        auto counts = Loop::Counts();
        while (counts.draws - before.draws < issued && counts.refused == before.refused && std::chrono::steady_clock::now() < deadline) {
            Loop::WaitCaughtUp(std::chrono::milliseconds(10));
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
            counts = Loop::Counts();
        }
        if (test.kind != Kind::IndirectCrossed && (counts.draws - before.draws != issued || counts.refused != before.refused)) throw std::runtime_error(std::string(test.name) + "recorded " + std::to_string(counts.draws - before.draws) + " of " + std::to_string(issued) + " draws, refused " + std::to_string(counts.refused - before.refused) + "\n");
        const auto* landed = reinterpret_cast<const volatile std::uint32_t*>(inputs.Bytes(LabelOffset));
        while (*landed != released && std::chrono::steady_clock::now() < deadline) std::this_thread::sleep_for(std::chrono::milliseconds(1));
        if (*landed != released) throw std::runtime_error("the release label behind the draws did not land");
        std::vector<std::uint32_t> words(OutputSlots * 4u);
        const auto read = [&] {
            AgcDriver::GuestMemory::Read(output.At(0), std::as_writable_bytes(std::span(words)), 4);
            return compare(test, words);
        };
        const auto visible = test.kind == Kind::IndirectCrossed ? std::string{} : read();
        AgcDriverWaitIdle_nid_postfix();
        Require(Loop::WaitCaughtUp(std::chrono::seconds(20)), "recorder did not catch up");
        const auto [accepted, completed] = driver.SerialProgress();
        Require(accepted == serial + 1u && completed == accepted, "submission did not complete");
        counts = Loop::Counts();
        if (test.kind == Kind::IndirectCrossed) return counts.refused - before.refused == 1u && counts.draws == before.draws ? std::string() : "it was not refused\n";
        Require(counts.draws - before.draws == issued && counts.refused == before.refused, "unexpected draw count after idle");
        const auto idle = read();
        const auto device = AgcDriver::Unified::Resolve::AttachedDevice();
        Require(device != nullptr, "missing recording device");
        const auto& context = device->graphicsContextRef();
        Require(context.recorder != nullptr, "missing recorder");
        {
            std::lock_guard lock(Loop::RecordMutex());
            const auto bytes = words.size() * sizeof(words[0]);
            const auto landing = AgcDriver::Unified::Record::ReadMirrorAfterBatch(context, *context.recorder, output.At(0), bytes);
            Require(landing && landing->Size() >= bytes, "missing mirror output");
            context.recorder->Sync();
            landing->Invalidate();
            std::memcpy(words.data(), landing->Bytes().data(), bytes);
        }
        const auto mirror = compare(test, words);
        std::printf("packets=%llu guest-at-label=%s guest-at-idle=%s mirror-after-idle=%s\n",
                    static_cast<unsigned long long>(issued), visible.empty() ? "correct" : "wrong",
                    idle.empty() ? "correct" : "wrong", mirror.empty() ? "correct" : "wrong");
        return visible + (idle.empty() ? "" : "guest after idle: " + idle) + (mirror.empty() ? "" : "mirror: " + mirror);
    }

private:
    void state(std::vector<std::uint32_t>& commands, const GuestBlock& output) const {
        const auto color = target.At(0);
        const auto pixel = reinterpret_cast<std::uintptr_t>(PixelCode.data());
        const auto vertex = reinterpret_cast<std::uintptr_t>(FetchVertexCode.data());
        const float scale = 32.0f;
        const std::vector<std::pair<std::uint32_t, std::uint32_t>> context{
            {0x2d5, 0x2000},
            {0x1b6, 0}, {0x207, 0}, {0x200, 0}, {0x203, 0x800},
            {0x2dc, 0xaa00}, {0x2f8, 0}, {0x292, 2}, {0x293, 0},
            {0x80, 0}, {0x8d, 0}, {0x83, 0xffff}, {0x8c, 0xa},
            {0x2f9, 0x2d}, {0x313, 0x6000}, {0x30e, 0xffffffff}, {0x30f, 0xffffffff},
            {0x206, 0x43f}, {0x204, 0x80000}, {0x205, 0x240},
            {0x8e, 0xf}, {0x8f, 0xf}, {0x202, 0xcc0010},
            {0x1c4, 0}, {0x1c5, 9}, {0x1c3, 4}, {0x31c, 0x28028},
            {0x31b, 0}, {0x31d, 0}, {0x3b0, (63u << 14u) | 3u},
            {0x3b8, 0x9000000u | (RenderTargetTileMode << 14u)}, {0x1e0, 0},
            {0xc, 0}, {0xd, 0x40040},
            {0x81, 0x80000000}, {0x82, 0x40040},
            {0x90, 0x80000000}, {0x91, 0x40040},
            {0x94, 0x80000000}, {0x95, 0x40040},
            {0x318, static_cast<std::uint32_t>(color >> 8u)}, {0x390, static_cast<std::uint32_t>(color >> 40u)},
            {0x10f, std::bit_cast<std::uint32_t>(scale)}, {0x110, std::bit_cast<std::uint32_t>(scale)},
            {0x111, std::bit_cast<std::uint32_t>(-2.0f)}, {0x112, std::bit_cast<std::uint32_t>(2.0f)},
            {0x113, std::bit_cast<std::uint32_t>(1.0f)}, {0x114, 0},
            {0xb4, 0}, {0xb5, std::bit_cast<std::uint32_t>(1.0f)},
            {0x2fe, 0}, {0x302, 0}, {0x306, 0}, {0x30a, 0},
        };
        Append(commands, 0x79, {0x242, 4});
        Append(commands, 0x79, {0x24a, 0});
        for (const auto& [offset, value] : context) Append(commands, 0x69, {offset, value});
        Append(commands, 0x76, {0xc8, static_cast<std::uint32_t>(vertex >> 8u)});
        Append(commands, 0x76, {0xc9, static_cast<std::uint32_t>(static_cast<std::uint64_t>(vertex) >> 40u)});
        Append(commands, 0x76, {0x8b, 10u << 1u});
        const auto stored = OutputDescriptor(output.At(0));
        const auto buffers = inputs.At(FetchBufferTableOffset);
        const auto attributes = inputs.At(FetchAttribTableOffset);
        const std::array<std::uint32_t, 8> user{stored[0], stored[1], stored[2], stored[3], static_cast<std::uint32_t>(buffers), static_cast<std::uint32_t>(buffers >> 32u), static_cast<std::uint32_t>(attributes), static_cast<std::uint32_t>(attributes >> 32u)};
        for (std::uint32_t word = 0; word < user.size(); ++word) Append(commands, 0x76, {UserDataBase + word, user[word]});
        Append(commands, 0x76, {0x008, static_cast<std::uint32_t>(pixel >> 8u), static_cast<std::uint32_t>(static_cast<std::uint64_t>(pixel) >> 40u)});
        Append(commands, 0x76, {0x00b, 0u});
    }

    static void offsets(std::vector<std::uint32_t>& commands, Offsets values) {
        Append(commands, 0x76, {UserDataBase + BaseVertexWord, values.vertex});
        Append(commands, 0x76, {UserDataBase + StartInstanceWord, values.instance});
    }

    static std::string compare(const Case& test, const std::vector<std::uint32_t>& words) {
        std::vector<bool> expected(OutputSlots, false);
        for (const auto& draw : test.draws) {
            const auto& from = test.kind == Kind::IndirectWithoutRegisters ? test.registers : draw;
            for (std::uint32_t index = 0; index < 3u; ++index) expected.at(from.instance * SlotRecords + from.vertex + index) = true;
        }
        std::string failures;
        for (std::uint32_t slot = 0; slot < OutputSlots; ++slot) {
            const auto vertex = words[slot * 4u + 2u];
            const auto instance = words[slot * 4u + 3u];
            const bool written = vertex != Unwritten || instance != Unwritten;
            const auto where = "vertex " + std::to_string(slot % SlotRecords) + " instance " + std::to_string(slot / SlotRecords);
            if (written != expected[slot]) failures += where + (written ? " was fetched and should not be\n" : " was not fetched\n");
            else if (written && (vertex != slot % SlotRecords || instance != slot / SlotRecords)) failures += where + " was fetched with " + std::to_string(vertex) + " and " + std::to_string(instance) + "\n";
        }
        return failures;
    }

    GuestBlock inputs;
    GuestBlock target;
    std::uint32_t released = 0;
};

}

int main() {
    try {
        RegisterFetchVertex();
        RegisterPixel();
        Scene scene;
        std::array cases{
            Case{"one direct draw without offsets", Kind::Direct, {{0, 0}}, {}},
            Case{"two direct draws without offsets", Kind::Direct, {{0, 0}, {0, 0}}, {}},
            Case{"one direct draw with offsets", Kind::Direct, {{5, 1}}, {}},
            Case{"direct draws, offsets in user SGPRs", Kind::Direct, {{7, 2}, {19, 1}, {31, 0}}, {}},
            Case{"indexed indirect draws, one record each", Kind::Indirect, {{0, 0}, {4, 1}, {8, 2}, {12, 0}, {24, 3}}, {40, 1}},
            Case{"one indexed multi-draw", Kind::MultiIndirect, {{3, 1}, {16, 0}, {50, 2}}, {40, 1}},
            Case{"indexed indirect draw that names no registers", Kind::IndirectWithoutRegisters, {{45, 3}}, {9, 1}},
            Case{"indexed indirect draw whose record writes the registers crossed, refused", Kind::IndirectCrossed, {{5, 2}}, {}},
        };
        if (std::getenv("APS5_TEST_PAIR_FIRST")) std::swap(cases[0], cases[1]);
        std::size_t failed = 0;
        for (std::uint32_t round = 0; round < 4u; ++round) {
            for (const auto& test : cases) {
                const auto failure = scene.Run(test);
                std::printf("round %u, %s: %s\n%s", round, test.name, failure.empty() ? "passed" : "FAILED", failure.c_str());
                std::fflush(stdout);
                failed += failure.empty() ? 0u : 1u;
            }
        }
        AgcDriverShutdown_nid_postfix();
        if (failed != 0u) return 1;
        std::puts("unified draw offset tests passed");
        return 0;
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        AgcDriverShutdown_nid_postfix();
        return 1;
    }
}

#else
int main() {
    std::puts("skipped, the unified backend is not built");
    return VulkanTestSkipped;
}
#endif
