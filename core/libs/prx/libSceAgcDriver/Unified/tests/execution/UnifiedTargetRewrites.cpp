#include "UnifiedCellDraws.hpp"

#if defined(ANYPS5_UNIFIED)

#include "prx/libSceAgcDriver/Unified/include/MemoryCore.hpp"
#include "prx/libSceAgcDriver/Unified/include/RouteMemory.hpp"

namespace {

using namespace UnifiedCells;

constexpr std::uint32_t Side = 256;
constexpr std::uint32_t Block = 0x10000;
constexpr std::uint32_t Blocks = Side * Side * 4u / Block;
constexpr std::uint32_t CellSide = Side / Columns;
constexpr std::size_t TargetStride = Blocks * Block;
constexpr std::uint32_t AddsToTarget = 0x40000101u;
constexpr std::uint32_t FloatTarget = 0x710u;
constexpr std::uint32_t Rounds = 8;
constexpr std::array<std::uint32_t, Blocks> DrawnCells{0u, 4u * Columns, 8u * Columns, 12u * Columns};

enum Target : std::uint32_t { SameBytes, OtherBytes, OneBlock, Untaken, InTurn, Beside, Targets };

constexpr std::size_t ConstantsOffset = Targets * TargetStride;

void AppendTarget(std::vector<std::uint32_t>& commands, const GuestBlock& block, std::uint32_t target) {
    AppendState(commands, block.Address(target * TargetStride));
    const auto extent = (Side << 16u) | Side;
    for (const auto offset : {0xdu, 0x82u, 0x91u, 0x95u}) Append(commands, 0x69, {offset, extent});
    for (const auto offset : {0x10fu, 0x110u, 0x111u, 0x112u}) Append(commands, 0x69, {offset, bitsOf(Side / 2.0f)});
    Append(commands, 0x69, {0x3b0, ((Side - 1u) << 14u) | (Side - 1u)});
    Append(commands, 0x69, {0x007, ((Side - 1u) << 16u) | (Side - 1u)});
    Append(commands, 0x69, {0x31c, FloatTarget});
    Append(commands, 0x69, {0x1e0, AddsToTarget});
    for (const auto cell : DrawnCells) AppendQuad(commands, cell, false, 0u, 0.0f, block.Address(ConstantsOffset));
}

void Draw(const GuestBlock& block, std::initializer_list<std::uint32_t> targets) {
    std::vector<std::uint32_t> commands;
    for (const auto target : targets) AppendTarget(commands, block, target);
    static_cast<void>(SubmitDraws(commands, static_cast<std::uint32_t>(targets.size() * DrawnCells.size())));
    AgcDriver::Unified::RouteMemory::AdvanceFrame();
}

void Store(const GuestBlock& block, std::uint32_t target, float value, std::uint32_t first = 0u, std::uint32_t count = Blocks) {
    const std::vector<float> values(count * Block / sizeof(float), value);
    std::memcpy(block.Data(target * TargetStride + first * Block), values.data(), count * Block);
}

bool Check(const GuestBlock& block, std::uint32_t target, const std::array<float, Blocks>& drawn, const std::array<float, Blocks>& left, const char* what) {
    std::vector<float> held(Side * Side);
    AgcDriver::GuestMemory::Read(block.Address(target * TargetStride), std::as_writable_bytes(std::span(held)), 4);
    std::size_t wrong = 0;
    std::string first;
    for (std::uint32_t row = 0; row < Side; ++row) {
        for (std::uint32_t column = 0; column < Side; ++column) {
            const auto part = row * Side * 4u / Block;
            const auto cell = row / CellSide * Columns + column / CellSide;
            const auto expected = cell == DrawnCells[part] ? drawn[part] : left[part];
            const auto value = held[row * Side + column];
            if (value == expected) continue;
            if (wrong++ == 0u) first = ", first (" + std::to_string(column) + ", " + std::to_string(row) + ") holds " + std::to_string(value) + ", not " + std::to_string(expected);
        }
    }
    std::printf("%s: %zu of %u pixels wrong%s\n", what, wrong, Side * Side, first.c_str());
    std::fflush(stdout);
    return wrong == 0u;
}

}

int main() {
    try {
        RegisterPrograms();
        static const GuestBlock block(ConstantsOffset + Block);
        const std::array<float, 4> color{1.0f, 0.0f, 0.0f, 0.0f};
        std::memcpy(block.Data(ConstantsOffset), color.data(), sizeof(color));
        for (std::uint32_t round = 0; round < Rounds; ++round) {
            Store(block, SameBytes, 0.0f);
            Draw(block, {SameBytes});
        }
        for (std::uint32_t round = 0; round < Rounds; ++round) {
            Store(block, OtherBytes, static_cast<float>(round));
            Draw(block, {OtherBytes});
        }
        Store(block, OneBlock, 2.0f);
        for (std::uint32_t round = 0; round < Rounds; ++round) {
            Store(block, OneBlock, 16.0f, 1u, 1u);
            Draw(block, {OneBlock});
        }
        Store(block, Untaken, 3.0f);
        for (std::uint32_t round = 0; round < Rounds; ++round) Draw(block, {Untaken});
        for (std::uint32_t round = 0; round < Rounds; ++round) {
            Store(block, InTurn, 5.0f);
            Draw(block, {InTurn, Beside, InTurn});
        }
        const auto device = AgcDriver::Unified::Resolve::AttachedDevice();
        Require(device != nullptr, "no attached Unified device");
        WriteBackTargets(*device);
        constexpr auto Drawn = static_cast<float>(Rounds);
        bool good = Check(block, SameBytes, {1.0f, 1.0f, 1.0f, 1.0f}, {}, "the CPU stores the same bytes before each draw");
        good = Check(block, OtherBytes, {Drawn, Drawn, Drawn, Drawn}, {Drawn - 1.0f, Drawn - 1.0f, Drawn - 1.0f, Drawn - 1.0f}, "the CPU stores other bytes before each draw") && good;
        good = Check(block, OneBlock, {2.0f + Drawn, 17.0f, 2.0f + Drawn, 2.0f + Drawn}, {2.0f, 16.0f, 2.0f, 2.0f}, "the CPU stores one block before each draw") && good;
        good = Check(block, Untaken, {3.0f + Drawn, 3.0f + Drawn, 3.0f + Drawn, 3.0f + Drawn}, {3.0f, 3.0f, 3.0f, 3.0f}, "the CPU stores once before all draws") && good;
        good = Check(block, InTurn, {7.0f, 7.0f, 7.0f, 7.0f}, {5.0f, 5.0f, 5.0f, 5.0f}, "two passes of a frame after the CPU stores") && good;
        good = Check(block, Beside, {Drawn, Drawn, Drawn, Drawn}, {}, "a target between them that the CPU leaves alone") && good;
        AgcDriverShutdown_nid_postfix();
        Require(good, "draws did not start from what the CPU stored");
        std::puts("unified target rewrite tests passed");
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
