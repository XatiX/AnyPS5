#include "prx/libSceAgcDriver/Execution/include/Driver.hpp"
#include "prx/libSceAgcDriver/Execution/include/Driver/Driver.hpp"
#include "prx/libSceAgcDriver/Graphics/include/Context.hpp"
#include "prx/libSceAgcDriver/Unified/include/RecordLoop.hpp"
#include "prx/libSceAgcDriver/Unified/include/Resolve.hpp"
#include "prx/libSceAgcDriver/Execution/include/GuestMemory.hpp"
#include "prx/libSceAgcDriver/Graphics/include/Draw.hpp"
#include "prx/libSceAgcDriver/Graphics/include/TextureTiling.hpp"
#include "prx/libSceAgcDriver/Unified/include/DrawRecorder.hpp"
#include "prx/libSceAgcDriver/Unified/include/Images.hpp"
#include "prx/libc/include/GuestAllocations.hpp"
#include "VulkanTestDevice.hpp"
#include <algorithm>
#include <array>
#include <cstdint>
#include <cstdio>
#include <iostream>
#include <span>
#include <string>
#include <vector>

namespace {

using AgcDriver::Graphics::Require;
using Block = std::array<std::uint64_t, 512>;
struct alignas(16384) Guest {
    Block texels;
    Block increments;
    Block old;
    Block current;
    Block raw;
};
Guest guest{};

alignas(256) constexpr std::array<std::uint32_t, 64> Add{
    0x8f118910, 0x34060083, 0x4a060611, 0xe0341000, 0x80000a03, 0xbf8c3f70, 0x7e100280,
    0x7e120280, 0xf0442308, 0x00020a08, 0xbf8c3f70, 0xe0741000, 0x80010a03, 0xbf810000,
};
alignas(256) constexpr std::array<std::uint32_t, 64> Read{
    0x7e100280, 0x7e120280, 0x7e140280, 0x7e160280, 0xf0442308, 0x00020a08, 0xbf8c3f70, 0x7e060280, 0xe0741000, 0x80010a03, 0xbf810000,
};
alignas(256) constexpr std::array<std::uint32_t, 64> Copy{
    0x34060083, 0xe0341000, 0x80000a03, 0xbf8c3f70, 0xe0741000, 0x80010a03, 0xbf810000,
};

std::uint64_t Address(const void* data) {
    return reinterpret_cast<std::uintptr_t>(data);
}

void Append(std::vector<std::uint32_t>& words, const std::uint32_t* code, std::uint32_t threads, Block& input, Block& output, const std::array<std::uint32_t, 8>& image) {
    const auto address = Address(code);
    words.insert(words.end(), {
        0xc0037600u, 0x207, threads, 1u, 1u,
        0xc0027600u, 0x20c, static_cast<std::uint32_t>(address >> 8u), static_cast<std::uint32_t>(address >> 40u),
        0xc0017600u, 0x213, (16u << 1u) | (1u << 7u),
        0xc0107600u, 0x240,
    });
    for (auto* data : {&input, &output}) {
        const auto base = Address(data->data());
        words.insert(words.end(), {static_cast<std::uint32_t>(base), static_cast<std::uint32_t>(base >> 32u), sizeof(Block), 0x31016facu});
    }
    words.insert(words.end(), image.begin(), image.end());
    words.insert(words.end(), {0xc0031500u, 1u, 1u, 1u, 0x41u});
}

Block Result(const Block& output) {
    Block values{};
    AgcDriver::GuestMemory::Read(Address(output.data()), std::as_writable_bytes(std::span(values)));
    return values;
}

void Check() {
    constexpr std::uint64_t start = 0x01020304fffffffeull;
    constexpr std::uint64_t neighbor = 0x7195bb3a43e70055ull;
    constexpr std::uint64_t poison = 0xdeadbeefdeadbeefull;
    constexpr std::uint32_t lanes = 64;
    guest.texels.fill(neighbor);
    guest.texels[0] = start;
    guest.increments.fill(1u);
    guest.old.fill(poison);
    guest.current.fill(poison);
    guest.raw.fill(poison);
    GuestAllocations::Mutation().Add(&guest, sizeof(guest), true, true, true);
    const auto base = Address(guest.texels.data());
    const std::array<std::uint32_t, 8> image{static_cast<std::uint32_t>(base >> 8u),
        static_cast<std::uint32_t>((base >> 40u) & 0xffu) | (62u << 20u) | (3u << 30u),
        1u | (7u << 14u), 0xfacu | (9u << 28u)};
    const auto resource = AgcDriver::Graphics::DecodeTextureResource(image);
    const auto geometry = AgcDriver::Graphics::DescribeSurface(resource);
    Require(AgcDriver::Graphics::SurfaceGuestBytes(resource) <= sizeof(Block), "image exceeds its backing");
    const auto pitch = geometry.mips.at(0).pitchBytes / sizeof(std::uint64_t);
    Require(pitch >= 8u && 7u * pitch + 8u <= guest.raw.size(), "invalid linear row pitch");
    std::vector<std::uint32_t> words;
    Append(words, Add.data(), lanes, guest.increments, guest.old, image);
    Append(words, Read.data(), 1u, guest.increments, guest.current, image);
    Append(words, Copy.data(), 512u, guest.texels, guest.raw, image);
    Packet packet{words.data(), static_cast<std::uint32_t>(words.size()), 0, {}};
    auto& driver = AgcDriver::DriverDetail::Driver::Get();
    const auto before = driver.SerialProgress();
    const auto startCounts = AgcDriver::Unified::Loop::Counts();
    AgcDriver::Submit(&packet, 0);
    AgcDriverWaitIdle_nid_postfix();
    const auto [accepted, completed] = driver.SerialProgress();
    const auto after = AgcDriver::Unified::Loop::Counts();
    const auto recorded = after.dispatches - startCounts.dispatches;
    const auto refused = after.refused - startCounts.refused;
    std::fprintf(stderr, "Atomic64 submission %llu completed %llu, Unified dispatches %llu/3, loop refusals %llu\n",
        static_cast<unsigned long long>(accepted), static_cast<unsigned long long>(completed),
        static_cast<unsigned long long>(recorded), static_cast<unsigned long long>(refused));
    Require(accepted == before.first + 1u && completed == accepted, "atomic submission did not complete");
    Require(recorded == 3u && refused == 0u, "a dispatch was refused or ran outside Unified");
    const auto device = AgcDriver::Unified::Resolve::AttachedDevice();
    Require(device != nullptr, "no attached device for the recorded dispatches");
    const auto& context = device->graphicsContextRef();
    const bool native = TargetHasCapability(device->ComputeTarget(64), spv::CapabilityInt64ImageEXT);
    Require(native == context.imageInt64Atomics && (native || context.atomicLockTable != 0u), "inconsistent atomic image mode");
    std::fprintf(stderr, "Atomic64 attached device mode %s\n", native ? "native" : "locked");
    auto old = Result(guest.old);
    std::sort(old.begin(), old.begin() + lanes);
    for (std::uint32_t i = 0; i < lanes; ++i) Require(old[i] == start + i, "incorrect prior atomic value at sorted index " + std::to_string(i) + ": " + std::to_string(old[i]));
    Require(Result(guest.current)[0] == start + lanes, "image read after carry lost the final value");
    const auto raw = Result(guest.raw);
    for (std::uint32_t y = 0; y < 8u; ++y) {
        for (std::uint32_t x = 0; x < 8u; ++x) Require(raw[y * pitch + x] == (x == 0u && y == 0u ? start + lanes : neighbor), "wrong overlapping buffer read at " + std::to_string(x) + "," + std::to_string(y));
    }
}

}

int main() {
    try {
        Require(AgcDriver::Unified::Record::RecordsKernels(0) && AgcDriver::Unified::Images::OwnersEnabled() && AgcDriver::Unified::Images::OwnsClass("storage"), "Unified storage recording required");
        Check();
        AgcDriverShutdown_nid_postfix();
        std::puts("Unified Atomic64 prior values, carry, image and buffer reads passed");
        return 0;
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
