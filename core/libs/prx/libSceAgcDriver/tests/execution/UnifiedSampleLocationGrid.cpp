#include "prx/libSceAgcDriver/Execution/include/Driver.hpp"
#include "prx/libSceAgcDriver/Execution/include/Driver/Driver.hpp"
#include "prx/libSceAgcDriver/Execution/include/GuestMemory.hpp"
#include "prx/libSceAgcDriver/Execution/include/VulkanDevice.hpp"
#include "prx/libSceAgcDriver/Submit/include/Dcb.hpp"
#include "prx/libSceAgcDriver/Unified/include/DrawRecorder.hpp"
#include "prx/libSceAgcDriver/Unified/include/RecordLoop.hpp"
#include "prx/libSceAgcDriver/Unified/include/Resolve.hpp"
#include "prx/libc/include/GuestAllocations.hpp"
#include "prx/libc/include/GuestArena.hpp"
#include "prx/libSceAgcDriver/Execution/include/QueueState.hpp"
#include "prx/libSceAgcDriver/Graphics/include/State.hpp"
#include "../ViewedGuestBlock.hpp"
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
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <initializer_list>
#include <iostream>
#include <mutex>
#include <span>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#if defined(ANYPS5_UNIFIED)

namespace {

using AgcDriver::Graphics::Require;
namespace Loop = AgcDriver::Unified::Loop;

constexpr std::uint32_t Width = 64;
constexpr std::uint32_t Height = 4;
constexpr float DrawnDepth = 0.25f;
constexpr float Untouched = -1.0f;
constexpr std::uint32_t FourSamples = 0x0020c002;
constexpr std::uint32_t DepthAlwaysWrite = 0x76;
constexpr std::uint32_t DepthFormat = 0x80000183;
constexpr std::size_t ColorStride = 0x1000;
constexpr std::size_t DepthOffset = 0x10000;

alignas(256) constexpr std::array<std::uint32_t, 16> VertexCode{
    0x7e000d05u, 0x080200f4u, 0x10020300u, 0x100202f4u, 0x060202f3u, 0x060400f3u, 0x10040500u, 0x060404f3u,
    0x7e060280u, 0x7e0802f2u, 0xf80008cfu, 0x04030201u, 0xbf810000u, 0xbf810000u, 0xbf810000u, 0xbf810000u,
};
alignas(256) constexpr std::array<std::uint32_t, 4> WhitePixelCode{0x7e0e02f2u, 0xf800180fu, 0x07070707u, 0xbf810000u};

class GuestBlock {
public:
    explicit GuestBlock(std::size_t bytes) : size(bytes) {
#if defined(_WIN32) || defined(__APPLE__)
        block = static_cast<std::uint8_t*>(GuestArena::GuestArenaAllocate_nid_postfix(size, size));
#ifdef _WIN32
        if (block != nullptr) GuestArena::GuestArenaCommit_nid_postfix(block, size, PAGE_READWRITE, size);
#else
        constexpr std::uint32_t ReadWriteProtection = 0x04;
        if (block != nullptr) GuestArena::GuestArenaCommit_nid_postfix(block, size, ReadWriteProtection, size);
#endif
#else
        block = ViewedGuestBlock::Allocate(size);
#endif
        Require(block != nullptr, "unified sample location grid: cannot allocate a guest block within the mirror window");
        std::memset(block, 0, size);
        GuestAllocations::Mutation().Add(block, size, true, true, true);
    }

    ~GuestBlock() {
        GuestAllocations::Mutation().Remove(block);
#if defined(_WIN32) || defined(__APPLE__)
        GuestArena::GuestArenaReset_nid_postfix(block, size);
        GuestArena::GuestArenaRelease_nid_postfix(block, size);
#endif
    }

    GuestBlock(const GuestBlock&) = delete;
    GuestBlock& operator=(const GuestBlock&) = delete;

    volatile std::uint32_t* Word(std::size_t offset) const { return reinterpret_cast<volatile std::uint32_t*>(block + offset); }
    std::uint8_t* Data() const { return block; }
    std::uint64_t Address() const { return static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(block)); }
    std::size_t Bytes() const { return size; }

private:
    std::uint8_t* block = nullptr;
    std::size_t size;
};

struct Header {
    Shader shader{};
    ShaderUserData userData{};
    std::array<ShaderRegister, 4> registers{};
};

alignas(8) Header VertexHeader{};
alignas(8) Header WhiteHeader{};

void Registered(Header& header, const std::uint32_t* code, std::size_t bytes, std::uint8_t type) {
    header.shader.file_header = 0x34333231u;
    header.shader.version = 0x18u;
    header.shader.header_size = sizeof(Header);
    header.shader.shader_size = static_cast<std::uint32_t>(bytes);
    header.shader.code = code;
    header.shader.type = type;
    header.shader.user_data = &header.userData;
    if (type == 1) {
        const auto address = reinterpret_cast<std::uintptr_t>(code);
        header.registers = {{{0x008, static_cast<std::uint32_t>(address >> 8u)}, {0x009, static_cast<std::uint32_t>(address >> 40u)}, {0x00b, 0}, {0x00a, 0}}};
        header.shader.sh_registers = header.registers.data();
        header.shader.num_sh_registers = header.registers.size();
    }
    AgcDriverRegisterShader_nid_postfix(&header.shader);
}

void Append(std::vector<std::uint32_t>& commands, std::uint32_t opcode, std::initializer_list<std::uint32_t> payload) {
    commands.push_back(0xc0000000u | (static_cast<std::uint32_t>(payload.size() - 1) << 16u) | (opcode << 8u));
    commands.insert(commands.end(), payload);
}

void AppendDraw(std::vector<std::uint32_t>& commands, std::uint64_t color, std::uint64_t depth, const std::array<std::uint32_t, 4>& locations) {
    const auto vertex = reinterpret_cast<std::uintptr_t>(VertexCode.data());
    const auto pixel = reinterpret_cast<std::uintptr_t>(WhitePixelCode.data());
    const std::vector<std::pair<std::uint32_t, std::uint32_t>> context{
        {0x2d5, 0x2000},
        {0x1b3, 2}, {0x1b4, 2}, {0x1b6, 0}, {0x207, 0}, {0x200, DepthAlwaysWrite}, {0x203, 0},
        {0x2dc, 0xaa00}, {0x2f8, FourSamples}, {0x293, 0},
        {0x80, 0}, {0x8d, 0}, {0x83, 0xffff}, {0x8c, 0xa},
        {0x2f9, 0x2d}, {0x313, 0x6000}, {0x30e, 0xffffffff}, {0x30f, 0xffffffff},
        {0x206, 0x43f}, {0x204, 0x80000}, {0x205, 0x240},
        {0x8e, 1}, {0x8f, 0xf}, {0x202, 0xcc0010},
        {0x1c4, 0}, {0x1c5, 1}, {0x1c3, 4}, {0x31c, 0x8710},
        {0x31b, 0}, {0x31d, 0}, {0x3b0, ((Width - 1u) << 14u) | (Height - 1u)},
        {0x3b8, 0x9000000}, {0x1e0, 0},
        {0xc, 0}, {0xd, (Height << 16u) | Width},
        {0x81, 0x80000000}, {0x82, (Height << 16u) | Width},
        {0x90, 0x80000000}, {0x91, (Height << 16u) | Width},
        {0x94, 0x80000000}, {0x95, (Height << 16u) | Width},
        {0x10f, std::bit_cast<std::uint32_t>(Width / 2.0f)}, {0x110, std::bit_cast<std::uint32_t>(Width / 2.0f)},
        {0x111, std::bit_cast<std::uint32_t>(-(Height / 2.0f))}, {0x112, std::bit_cast<std::uint32_t>(Height / 2.0f)},
        {0x113, std::bit_cast<std::uint32_t>(1.0f)}, {0x114, std::bit_cast<std::uint32_t>(DrawnDepth)},
        {0xb4, 0}, {0xb5, std::bit_cast<std::uint32_t>(1.0f)},
        {0x2fe, locations[0]}, {0x302, locations[1]}, {0x306, locations[2]}, {0x30a, locations[3]},
        {0x318, static_cast<std::uint32_t>(color >> 8u)}, {0x390, static_cast<std::uint32_t>(color >> 40u)}, {0x292, 3},
        {0x000, 0}, {0x002, 0}, {0x007, ((Height - 1u) << 16u) | (Width - 1u)},
        {0x008, 0}, {0x009, std::bit_cast<std::uint32_t>(1.0f)}, {0x00a, 0}, {0x00b, 0},
        {0x010, DepthFormat}, {0x011, 0},
        {0x012, static_cast<std::uint32_t>(depth >> 8u)}, {0x014, static_cast<std::uint32_t>(depth >> 8u)},
        {0x01a, static_cast<std::uint32_t>(depth >> 40u)}, {0x01c, static_cast<std::uint32_t>(depth >> 40u)},
    };
    const std::vector<std::pair<std::uint32_t, std::uint32_t>> shader{
        {0xc8, static_cast<std::uint32_t>(vertex >> 8u)}, {0xc9, static_cast<std::uint32_t>(vertex >> 40u)}, {0x8b, 1u << 1u}, {0x8c, 0},
        {0x008, static_cast<std::uint32_t>(pixel >> 8u)}, {0x009, static_cast<std::uint32_t>(pixel >> 40u)}, {0x00a, 0}, {0x00b, 0},
    };
    AgcDriver::QueueState queue;
    queue.userConfig[0x242] = 4;
    for (const auto& [offset, value] : context) queue.context[offset] = value;
    for (const auto& [offset, value] : shader) queue.shader[offset] = value;
    const auto state = AgcDriver::Graphics::DecodeState(queue);
    Require(state.leadingSamples && state.samples == 1u && state.customSampleLocations, "expected sample zero of a four-sample guest draw");
    Require(state.sampleLocationGrid == std::ranges::any_of(locations, [&](auto word) { return (word & 255u) != (locations[0] & 255u); }), "unexpected effective sample grid");
    for (std::size_t pixelIndex = 0; pixelIndex < locations.size(); ++pixelIndex) {
        Require(state.sampleLocations[pixelIndex * 8u] == (locations[pixelIndex] & 255u), "sample zero changed during decode");
    }
    Append(commands, 0x79, {0x242, 4});
    for (const auto& [offset, value] : context) Append(commands, 0x69, {offset, value});
    for (const auto& [offset, value] : shader) Append(commands, 0x76, {offset, value});
    Append(commands, 0x2d, {3, 2});
}

constexpr std::uint32_t Word(int x, int y) {
    return 0x33dd1100u | (static_cast<std::uint32_t>(y & 0xf) << 4u) | static_cast<std::uint32_t>(x & 0xf);
}

struct Case {
    const char* name;
    std::array<std::array<int, 2>, 4> sampleZero;
};

constexpr std::array<Case, 2> Cases{{
    {"one location in every pixel", {{{-5, -7}, {-5, -7}, {-5, -7}, {-5, -7}}}},
    {"a location per pixel of the quad", {{{-5, -7}, {3, 6}, {6, 2}, {-2, -3}}}},
}};

bool Covered(std::uint32_t column, std::uint32_t row, const std::array<int, 2>& location) {
    const auto x = 32 * static_cast<int>(column) + 16 + 2 * location[0];
    const auto y = 32 * static_cast<int>(row) + 16 + 2 * location[1];
    return x > 0 && y < 32 * static_cast<int>(Height) && x < 16 * y;
}

std::string Submit(const GuestBlock& block, std::size_t index) {
    const auto& test = Cases[index];
    const std::string name(test.name);
    const auto color = block.Address() + index * ColorStride;
    std::array<std::uint32_t, 4> locations{};
    for (std::size_t pixel = 0; pixel < locations.size(); ++pixel) locations[pixel] = Word(test.sampleZero[pixel][0], test.sampleZero[pixel][1]);
    std::vector<std::uint32_t> commands;
    AppendDraw(commands, color, block.Address() + DepthOffset, locations);
    auto& driver = AgcDriver::DriverDetail::Driver::Get();
    const auto serial = driver.SerialProgress().first;
    const auto before = Loop::Counts();
    const Packet packet{commands.data(), static_cast<std::uint32_t>(commands.size()), 0, {}};
    Require(sceAgcDriverSubmitDcb(&packet) == 0, name + ": the submission failed");
    AgcDriverWaitIdle_nid_postfix();
    const auto [accepted, completed] = driver.SerialProgress();
    Require(Loop::WaitCaughtUp(std::chrono::seconds(20)), name + ": recorder did not catch up");
    const auto counts = Loop::Counts();
    const auto draws = counts.draws - before.draws;
    const auto refused = counts.refused - before.refused;
    std::fprintf(stderr, "%s: accepted %llu completed %llu Unified draws %llu refusals %llu\n", test.name,
        static_cast<unsigned long long>(accepted), static_cast<unsigned long long>(completed),
        static_cast<unsigned long long>(draws), static_cast<unsigned long long>(refused));
    Require(accepted == serial + 1u && completed == accepted, name + ": submission did not complete");
    if (draws == 1u && refused == 0u) return {};
    return name + ": recorded " + std::to_string(draws) + " of 1 draws, refused " + std::to_string(refused);
}

void WriteBackTargets(AgcDriver::VulkanDevice& device) {
    {
        std::lock_guard gpu(AgcDriver::GuestMemory::GpuMutex());
        device.SubmitRecorded(true);
    }
    AgcDriverWaitIdle_nid_postfix();
    device.WaitIdle();
    {
        std::lock_guard record(Loop::RecordMutex());
        const auto& context = device.graphicsContextRef();
        Require(context.recorder != nullptr, "unified sample location grid: the device has no recorder");
        AgcDriver::Unified::Record::DeviceReplaced(context, *context.recorder);
    }
    device.WaitIdle();
}

void Check(const GuestBlock& block, std::size_t index) {
    const auto& test = Cases[index];
    const std::string name(test.name);
    const auto color = block.Address() + index * ColorStride;
    std::array<float, Width * Height> drawn{};
    AgcDriver::GuestMemory::Read(color, std::as_writable_bytes(std::span(drawn)), 4);
    std::size_t wrong = 0;
    std::size_t byPixel = 0;
    std::string first;
    for (std::uint32_t row = 0; row < Height; ++row) {
        for (std::uint32_t column = 0; column < Width; ++column) {
            const bool covered = Covered(column, row, test.sampleZero[(row & 1u) * 2u + (column & 1u)]);
            byPixel += covered != Covered(column, row, test.sampleZero[0]);
            const auto value = drawn[row * Width + column];
            if (value == (covered ? 1.0f : Untouched)) continue;
            if (wrong++ == 0u) first = "(" + std::to_string(column) + ", " + std::to_string(row) + ") holds " + std::to_string(value) + (covered ? ", its sample is covered" : ", its sample is not covered");
        }
    }
    Require(byPixel == (index == 0u ? 0u : 26u), name + ": the locations do not change the covered pixels");
    Require(wrong == 0u, name + ": " + std::to_string(wrong) + " wrong pixels, first " + first);
    std::printf("%s: passed, %zu pixels differ from pixel (0,0)'s location\n", test.name, byPixel);
    std::fflush(stdout);
}

}

int main() {
    try {
        Registered(VertexHeader, VertexCode.data(), sizeof(VertexCode), 2);
        Registered(WhiteHeader, WhitePixelCode.data(), sizeof(WhitePixelCode), 1);
        static const GuestBlock block(0x20000);
        for (std::size_t word = 0; word < Cases.size() * ColorStride / sizeof(float); ++word) std::memcpy(block.Data() + word * sizeof(float), &Untouched, sizeof(float));
        std::array<std::string, Cases.size()> refusals;
        refusals[0] = Submit(block, 0);
        const auto device = AgcDriver::Unified::Resolve::AttachedDevice();
        Require(device != nullptr, "no attached Unified device");
        const auto& context = device->graphicsContextRef();
        const auto effectiveGrid = context.sampleLocationGridSizes[0];
        const auto fourGrid = context.sampleLocationGridSizes[2];
        std::fprintf(stderr, "guest 4x, effective 1x grid %ux%u, device 4x grid %ux%u, location mask %x, grid mask %x\n",
                     effectiveGrid.width, effectiveGrid.height, fourGrid.width, fourGrid.height,
                     context.sampleLocationSampleCounts, context.sampleLocationGridSampleCounts);
        if ((context.sampleLocationSampleCounts & context.sampleLocationGridSampleCounts & VK_SAMPLE_COUNT_1_BIT) == 0) {
            std::puts("skipped, native 2x2 grid for the effective one-sample draw unavailable");
            AgcDriverShutdown_nid_postfix();
            return VulkanTestSkipped;
        }
        Require(refusals[0].empty(), refusals[0]);
        refusals[1] = Submit(block, 1);
        Require(device == AgcDriver::Unified::Resolve::AttachedDevice(), "the recorder device changed");
        WriteBackTargets(*device);
        for (std::size_t index = 0; index < Cases.size(); ++index) {
            Require(refusals[index].empty(), refusals[index]);
            Check(block, index);
        }
        AgcDriverShutdown_nid_postfix();
        std::puts("unified sample location grid test passed");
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
