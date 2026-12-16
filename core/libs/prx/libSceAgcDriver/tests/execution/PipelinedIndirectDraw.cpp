#include "prx/libSceAgcDriver/Execution/include/Driver.hpp"
#include "prx/libSceAgcDriver/Execution/include/Driver/Driver.hpp"
#include "prx/libSceAgcDriver/Execution/include/Driver/Draw/DrawPipeline.hpp"
#include "prx/libSceAgcDriver/Execution/include/GuestMemory.hpp"
#include "prx/libSceAgcDriver/Submit/include/Dcb.hpp"
#include "VulkanTestDevice.hpp"
#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <exception>
#include <future>
#include <initializer_list>
#include <iostream>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#ifdef AGC_TRIANGLE_VISIBILITY
#include "prx/libSceAgcDriver/Execution/include/PerformanceOverlay.hpp"
#include "prx/libkernel/include/Api.hpp"
#include "prx/libSceAgcDriver/Unified/include/MemoryCore.hpp"
#include "prx/libSceAgcDriver/Unified/include/RecordQueue.hpp"
#include "prx/libSceAgcDriver/Graphics/include/Recorder.hpp"
#include "prx/libSceAgcDriver/Graphics/include/Resources.hpp"
#include "prx/libSceAgcDriver/Unified/include/DrawRecorder.hpp"
#include "prx/libSceAgcDriver/Unified/include/Intake.hpp"
#include "prx/libSceAgcDriver/Unified/include/RecordLoop.hpp"
#include "prx/libSceAgcDriver/Unified/include/Residency.hpp"
#include "prx/libSceAgcDriver/Unified/include/Resolve.hpp"
#include "prx/libSceAgcDriver/Unified/include/VulkanImages.hpp"
#include "prx/libc/include/GuestAllocations.hpp"
#include "prx/libc/include/GuestArena.hpp"
#include <cstring>
#include <string_view>
#endif

namespace {

using AgcDriver::Graphics::Require;
using AgcDriver::DriverDetail::DrawPipeline;

constexpr std::byte Kept{0x40};
constexpr std::uint32_t BaseVertexLocation = 0x8c;
constexpr std::uint32_t Clipped = 0x40000000u;

alignas(256) constexpr std::array<std::uint32_t, 20> VertexCode{
    0x7e000d05u, 0x080200f4u, 0x10020300u, 0x100202f4u, 0x060202f3u, 0x060400f3u, 0x10040500u, 0x060404f3u,
    0x7e060208u, 0x7e0802f2u, 0x7e0a02ffu, 0x44800000u, 0xf80000d1u, 0x00000005u, 0xf80008cfu, 0x04030201u, 0xbf810000u, 0xbf810000u, 0xbf810000u, 0xbf810000u,
};
alignas(256) constexpr std::array<std::uint32_t, 8> PixelCode{0x7e000200u, 0x7e020280u, 0xf800180fu, 0x00010100u, 0xbf810000u, 0xbf810000u, 0xbf810000u, 0xbf810000u};
alignas(256) std::array<std::byte, 1024> DirectMemory{};
alignas(256) std::array<std::byte, 1024> FirstMemory{};
alignas(256) std::array<std::byte, 1024> SecondMemory{};
alignas(256) std::array<std::byte, 1024> WrittenMemory{};
alignas(256) std::array<std::uint32_t, 4> Records{3, 1, 0, 0};
alignas(256) std::array<std::uint32_t, 4> LateRecords{0, 1, 0, 0};

struct Header {
    Shader shader{};
    ShaderUserData userData{};
};

alignas(8) Header VertexHeader{};
alignas(8) Header PixelHeader{};

void Registered(Header& header, const std::uint32_t* code, std::size_t bytes, std::uint8_t type) {
    header.shader.file_header = 0x34333231u;
    header.shader.version = 0x18u;
    header.shader.header_size = sizeof(Header);
    header.shader.shader_size = static_cast<std::uint32_t>(bytes);
    header.shader.code = code;
    header.shader.type = type;
    header.shader.user_data = &header.userData;
    AgcDriverRegisterShader_nid_postfix(&header.shader);
}

void Append(std::vector<std::uint32_t>& commands, std::uint32_t opcode, std::initializer_list<std::uint32_t> payload) {
    commands.push_back(0xc0000000u | (static_cast<std::uint32_t>(payload.size() - 1) << 16u) | (opcode << 8u));
    commands.insert(commands.end(), payload);
}

void AppendState(std::vector<std::uint32_t>& commands, const std::uint32_t* fragment = PixelCode.data()) {
    const auto vertex = reinterpret_cast<std::uintptr_t>(VertexCode.data());
    const auto pixel = reinterpret_cast<std::uintptr_t>(fragment);
    const std::vector<std::pair<std::uint32_t, std::uint32_t>> context{
        {0x2d5, 0x2000},
        {0x1b6, 0}, {0x207, 0x01200000}, {0x200, 0}, {0x203, 0x800},
        {0x2dc, 0xaa00}, {0x2f8, 0}, {0x292, 2}, {0x293, 0},
        {0x80, 0}, {0x8d, 0}, {0x83, 0xffff}, {0x8c, 0xa},
        {0x2f9, 0x2d}, {0x313, 0x6000}, {0x30e, 0xffffffff}, {0x30f, 0xffffffff},
        {0x206, 0x43f}, {0x204, 0x80000}, {0x205, 0x240},
        {0x8e, 0xf}, {0x8f, 0xf}, {0x202, 0xcc0010},
        {0x1c4, 0}, {0x1c5, 9}, {0x1c3, 4}, {0x31c, 0x28028},
        {0x31b, 0}, {0x31d, 0}, {0x3b0, (63u << 14u) | 3u},
        {0x3b8, 0x9000000}, {0x1e0, 0},
        {0xc, 0}, {0xd, 0x40040},
        {0x81, 0x80000000}, {0x82, 0x40040},
        {0x90, 0x80000000}, {0x91, 0x40040},
        {0x94, 0x80000000}, {0x95, 0x40040},
        {0x10f, std::bit_cast<std::uint32_t>(32.0f)}, {0x110, std::bit_cast<std::uint32_t>(32.0f)},
        {0x111, std::bit_cast<std::uint32_t>(-2.0f)}, {0x112, std::bit_cast<std::uint32_t>(2.0f)},
        {0x113, std::bit_cast<std::uint32_t>(1.0f)}, {0x114, 0},
        {0xb4, 0}, {0xb5, std::bit_cast<std::uint32_t>(1.0f)},
        {0x2fe, 0}, {0x302, 0}, {0x306, 0}, {0x30a, 0},
    };
    const std::vector<std::pair<std::uint32_t, std::uint32_t>> shader{
        {0xc8, static_cast<std::uint32_t>(vertex >> 8u)}, {0xc9, static_cast<std::uint32_t>(vertex >> 40u)}, {0x8b, 1u << 1u},
        {0x008, static_cast<std::uint32_t>(pixel >> 8u)}, {0x009, static_cast<std::uint32_t>(pixel >> 40u)}, {0x00b, 1u << 1u}, {0x00c, std::bit_cast<std::uint32_t>(1.0f)},
    };
    Append(commands, 0x79, {0x242, 4});
    Append(commands, 0x79, {0x24a, 0});
    for (const auto& [offset, value] : context) Append(commands, 0x69, {offset, value});
    for (const auto& [offset, value] : shader) Append(commands, 0x76, {offset, value});
}

void AppendTarget(std::vector<std::uint32_t>& commands, std::array<std::byte, 1024>& memory, std::uint32_t userWord) {
    const auto color = reinterpret_cast<std::uintptr_t>(memory.data());
    Append(commands, 0x69, {0x318, static_cast<std::uint32_t>(color >> 8u)});
    Append(commands, 0x69, {0x390, static_cast<std::uint32_t>(color >> 40u)});
    Append(commands, 0x76, {BaseVertexLocation, userWord});
}

void AppendRecords(std::vector<std::uint32_t>& commands, const void* records) {
    const auto address = reinterpret_cast<std::uintptr_t>(records);
    Append(commands, 0x11, {1, static_cast<std::uint32_t>(address), static_cast<std::uint32_t>(address >> 32u)});
}

void AppendIndirect(std::vector<std::uint32_t>& commands) {
    Append(commands, 0x24, {0, BaseVertexLocation, 0, 2});
}

void AppendLabel(std::vector<std::uint32_t>& commands, std::uint32_t* target, std::uint32_t value) {
    const auto address = reinterpret_cast<std::uintptr_t>(target);
    commands.insert(commands.end(), {0xc0064900u, 0x514u, (1u << 29u) | (2u << 24u), static_cast<std::uint32_t>(address), static_cast<std::uint32_t>(address >> 32u), value, 0, 0});
}

std::size_t Covered(const std::array<std::byte, 1024>& memory) {
    return static_cast<std::size_t>(std::count_if(memory.begin(), memory.end(), [](std::byte value) { return value != Kept; }));
}

void SameAsDirect(const std::array<std::byte, 1024>& memory, const std::string& what) {
    for (std::size_t index = 0; index < DirectMemory.size(); ++index) {
        Require(memory[index] == DirectMemory[index], what + ": byte " + std::to_string(index) + " is " + std::to_string(static_cast<unsigned>(memory[index])) + ", the direct draw wrote " + std::to_string(static_cast<unsigned>(DirectMemory[index])));
    }
}

void Flush(const std::array<std::byte, 1024>& memory) {
    AgcDriver::GuestMemory::FlushGpuWrites(reinterpret_cast<std::uintptr_t>(memory.data()), memory.size());
}

#ifdef AGC_TRIANGLE_VISIBILITY
namespace Unified = AgcDriver::Unified;
namespace Graphics = AgcDriver::Graphics;

constexpr std::size_t PlaneBytes = 65536;
constexpr std::uint32_t Width = 64;
constexpr std::uint32_t Height = 4;
constexpr std::uint32_t Seed = 0xff404040u;
constexpr std::uint32_t Red = 0x000000ffu;
using Pixels = std::array<std::uint32_t, Width * Height>;

constexpr std::uint32_t Sentinel = 0x13579bdfu;

std::uint32_t* Target(std::string_view mode) {
    alignas(PlaneBytes) static std::array<std::uint32_t, PlaneBytes / sizeof(std::uint32_t)> storage{};
    auto* plane = storage.data();
    if (mode == "--arena") {
        plane = static_cast<std::uint32_t*>(GuestArena::GuestArenaAllocate_nid_postfix(PlaneBytes, PlaneBytes));
        Require(plane != nullptr, "missing guest plane");
        GuestArena::GuestArenaCommit_nid_postfix(plane, PlaneBytes, 0x04, PlaneBytes);
    } else if (mode == "--direct") {
        std::int64_t physical = -1;
        Require(sceKernelAllocateDirectMemory(0, 0x7fffffffffll, PlaneBytes, PlaneBytes, 0, &physical) == 0, "direct allocation failed");
        void* mapping = nullptr;
        Require(sceKernelMapDirectMemory(&mapping, PlaneBytes, 0x33, 0, physical, PlaneBytes) == 0 && mapping != nullptr, "direct mapping failed");
        plane = static_cast<std::uint32_t*>(mapping);
    }
    const auto address = reinterpret_cast<std::uintptr_t>(plane);
    Require(address % PlaneBytes == 0, "misaligned target");
    std::fill_n(plane, storage.size(), Sentinel);
    if (mode == "--arena") GuestAllocations::Mutation().Add(plane, PlaneBytes, true, true, true);
    const auto range = GuestAllocations::GuestAllocationsLookup_nid_postfix(address, false);
    const bool arena = GuestArena::GuestArenaContains_nid_postfix(plane, PlaneBytes);
    const bool view = AgcDriver::GuestMemory::OwnStoreTarget(address, sizeof(Pixels)) != plane;
    std::cerr << "target " << mode << " arena=" << arena << " registered=" << bool(range) << " alias=" << view << '\n';
    Require(bool(range) == (mode != "--static"), "unexpected target registration");
    if (range) Require(range->address == address && range->bytes >= PlaneBytes && range->readable && range->writable, "incomplete target allocation");
    Require(mode != "--arena" || arena, "missing arena allocation");
    Require(view == (mode == "--direct"), "unexpected target alias");
    Require(std::all_of(plane, plane + storage.size(), [](auto value) { return value == Sentinel; }), "CPU target seed failed");
    return plane;
}

void ReadTarget(const Graphics::Context& context, const std::uint32_t* plane, Pixels& pixels) {
    const auto access = Unified::Resolve::TrySurfaces();
    auto* table = access.table;
    Require(table && access.device && access.device->graphicsContextRef().device == context.device, "missing matching owned surface table");
    const auto address = reinterpret_cast<std::uintptr_t>(plane);
    const auto records = table->Overlapping(address, sizeof(pixels));
    Require(records.size() == 1, "expected one live colour record per plane");
    const auto& record = *records.front();
    Require(record.key.address == address && record.key.bytes >= sizeof(pixels) && record.key.bytes <= PlaneBytes &&
            record.key.width == Width && record.key.height == Height && record.key.mips == 1, "unexpected colour record geometry");
    Require(record.gpuNewer && !record.retired && record.state == Unified::Images::State::Ready && !table->ChangedSinceWrite(record), "no current GPU-written colour record");
    std::cerr << "GPU surface bytes=" << record.key.bytes << " pitch=" << record.key.pitch << " tile=" << record.key.tileMode
              << " newer=" << record.gpuNewer << " staleMirror=" << record.mirrorStale << '\n';
    auto* image = dynamic_cast<Unified::Images::VulkanSurface*>(record.device.get());
    Require(image && image->DeviceContext().device == context.device && image->Format() == VK_FORMAT_R8G8B8A8_UNORM &&
            image->Resource().samples == 1 && image->Geometry().imageLayers == 1, "unexpected colour image or device");
    const auto layout = image->CurrentLayout();
    Require(image->Initialized() && !image->PendingClear() && layout != VK_IMAGE_LAYOUT_UNDEFINED, "colour image not materialized");
    Graphics::Buffer buffer(context, sizeof(pixels), VK_BUFFER_USAGE_TRANSFER_DST_BIT);
    Graphics::CommandBatch batch(context);
    image->EnsureLayout(batch.Handle(), VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
    const VkBufferImageCopy region{0, 0, 0, {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, {0, 0, 0}, {Width, Height, 1}};
    context.Function<PFN_vkCmdCopyImageToBuffer>("vkCmdCopyImageToBuffer")(batch.Handle(), image->Image(), VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, buffer.Handle(), 1, &region);
    image->EnsureLayout(batch.Handle(), layout);
    const VkMemoryBarrier barrier{VK_STRUCTURE_TYPE_MEMORY_BARRIER, nullptr, VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_HOST_READ_BIT};
    context.Function<PFN_vkCmdPipelineBarrier>("vkCmdPipelineBarrier")(batch.Handle(), VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT, 0, 1, &barrier, 0, nullptr, 0, nullptr);
    batch.SubmitAndWait();
    buffer.Invalidate();
    std::memcpy(pixels.data(), buffer.Bytes().data(), sizeof(pixels));
}

Pixels DrawTriangle(std::uint32_t* plane, const std::uint32_t* pixel, bool seed) {
    const auto address = reinterpret_cast<std::uintptr_t>(plane);
    std::vector<std::uint32_t> commands;
    AppendState(commands, pixel);
    Append(commands, 0x76, {0x8c, 0u});
    Append(commands, 0x69, {0x318, static_cast<std::uint32_t>(address >> 8u)});
    Append(commands, 0x69, {0x390, static_cast<std::uint32_t>(address >> 40u)});
    if (seed) {
        Append(commands, 0x69, {0x10f, std::bit_cast<std::uint32_t>(64.0f), std::bit_cast<std::uint32_t>(64.0f),
                                std::bit_cast<std::uint32_t>(-4.0f), 0u});
    }
    Append(commands, 0x2d, {3, 2});
    Packet packet{commands.data(), static_cast<std::uint32_t>(commands.size()), 0, {}};
    auto& driver = AgcDriver::DriverDetail::Driver::Get();
    const auto [accepted, completed] = driver.SerialProgress();
    Require(accepted == completed, "prior work outstanding");
    const auto before = Unified::Loop::Counts();
    const bool stampsBefore = Graphics::Recorder::BatchStampsEnabled();
    Require(!stampsBefore, "batch timestamps enabled before coverage submission");
    const auto attempts = AgcDriver::PacketCounters::Sum().draws;
    Require(sceAgcDriverSubmitDcb(&packet) == 0, "coverage submission failed");
    AgcDriverWaitIdle_nid_postfix();
    const auto [submitted, finished] = driver.SerialProgress();
    const auto after = Unified::Loop::Counts();
    const auto worker = AgcDriver::PacketCounters::Sum().draws - attempts;
    const auto draws = after.draws - before.draws;
    const auto refused = after.refused - before.refused;
    const bool stampsAfter = Graphics::Recorder::BatchStampsEnabled();
    const auto line = Unified::Record::RecordLine();
    std::cerr << line.substr(0, line.find("; ring ")) << '\n';
    const auto clears = line.find(", records started cleared over them ");
    if (clears != std::string::npos) std::cerr << line.substr(clears + 2, line.find(';', clears) - clears - 2) << '\n';
    std::cerr << (seed ? "seed" : "measure")
              << " stamps=" << stampsBefore << "/" << stampsAfter << " primitive=4 inputs=3 accepted=" << submitted - accepted << " finished=" << finished - completed
              << " worker=" << worker << " recorded=" << draws << " refused=" << refused << '\n';
    Require(!stampsAfter, "batch timestamps enabled during coverage submission");
    Require(submitted == accepted + 1 && finished == submitted, "coverage submission did not finish");
    Require(worker == 0 && draws == 1 && refused == 0, "expected one unified draw without refusals");
    Require(line.starts_with("[recode-record] 1 recorded, 0 dropped, 0 to the existing path,"), "unexpected or reset draw counters");
    Require(line.find("; 0 indirect (") != std::string::npos, "wrong indirect draw count");
    Require(seed || line.find(", records started cleared over them 0;") != std::string::npos, "measured draw cleared the verified attachment");
    std::cerr << "primaryWindow=" << (address >= Unified::MirrorGuestBase() && address + PlaneBytes <= Unified::MirrorWindowEnd()) << '\n';
    Pixels pixels{};
    Unified::Record::DrainHostCopies();
    {
        std::lock_guard gpu(AgcDriver::GuestMemory::GpuMutex());
        std::lock_guard lock(Unified::Loop::RecordMutex());
        const auto device = Unified::Resolve::AttachedDevice();
        Require(device != nullptr, "missing attached device");
        const auto& context = device->graphicsContextRef();
        Require(context.recorder && context.recorder == Graphics::Recorder::Active() && context.recorder->Idle(), "expected the idle driver recorder");
        ReadTarget(context, plane, pixels);
    }
    return pixels;
}

void CheckAttachmentExclusion() {
    auto access = Unified::Resolve::TrySurfaces();
    Require(access.table && access.device && access.hold.owns_lock(), "missing live surface attachment");
    auto* mutex = access.hold.mutex();
    auto attempt = std::async(std::launch::async, [mutex] {
        std::unique_lock replacement(*mutex, std::try_to_lock);
        return replacement.owns_lock();
    });
    Require(!attempt.get(), "attachment replacement entered while a reader held the table");
    access = {};
    {
        std::lock_guard replacement(*mutex);
        auto reader = std::async(std::launch::async, [] {
            const auto blocked = Unified::Resolve::TrySurfaces();
            return !blocked.table && !blocked.device && !blocked.hold.owns_lock();
        });
        Require(reader.get(), "a reader observed the attachment during replacement");
    }
    const auto after = Unified::Resolve::TrySurfaces();
    Require(after.table && after.device, "surface attachment remained unavailable after release");
}

void CheckTriangle(std::string_view mode) {
    Require(std::getenv("APS5_RECODE_NOTE_RECORD_RANGES") == nullptr && !Unified::Record::IdleStores(), "expected default image ownership");
    Require(Unified::Intake::Takes() && Unified::Record::RecordActive() && Unified::Loop::OwnsLoop(), "expected unified intake, recording and loop");
    alignas(256) static constexpr std::array<std::uint32_t, 8> greyPixel{
        0x7e0002ffu, 0x3e800000u, 0x7e0202f2u, 0xf800180fu, 0x01000000u, 0xbf810000u, 0xbf810000u, 0xbf810000u,
    };
    alignas(256) static constexpr std::array<std::uint32_t, 8> redPixel{
        0x7e000200u, 0x7e020280u, 0xf800180fu, 0x01010100u, 0xbf810000u, 0xbf810000u, 0xbf810000u, 0xbf810000u,
    };
    alignas(8) static Header greyHeader{};
    Registered(VertexHeader, VertexCode.data(), sizeof(VertexCode), 2);
    Registered(greyHeader, greyPixel.data(), sizeof(greyPixel), 1);
    Registered(PixelHeader, redPixel.data(), sizeof(redPixel), 1);
    auto* plane = Target(mode);
    const auto initial = DrawTriangle(plane, greyPixel.data(), true);
    Require(std::count(initial.begin(), initial.end(), Seed) == Width * Height, "GPU grey seed failed");
    std::cerr << "verified 256 grey seed texels on GPU\n";
    const auto pixels = DrawTriangle(plane, redPixel.data(), false);
    for (std::uint32_t y = 0; y < Height; ++y) {
        for (std::uint32_t x = 0; x < Width; ++x) {
            const bool inside = (2u * x + 1u) * Height < (2u * y + 1u) * Width;
            const auto i = y * Width + x;
            Require(pixels[i] == (inside ? Red : Seed), "GPU triangle mismatch at texel " + std::to_string(i) + " got " + std::to_string(pixels[i]));
        }
    }
    const auto address = reinterpret_cast<std::uintptr_t>(plane);
    const auto& written = Unified::MemoryCore::Get().Written();
    std::cerr << "GPU triangle matched 128 red and 128 grey, writtenBefore=" << written.Any(address, sizeof(pixels)) << '\n';
    AgcDriver::GuestMemory::FlushGpuWrites(address, sizeof(pixels));
    std::cerr << "flushed 1024 bytes, writtenAfter=" << written.Any(address, sizeof(pixels)) << '\n';
    Pixels guest{};
    std::memcpy(guest.data(), plane, sizeof(guest));
    const auto mismatch = std::mismatch(guest.begin(), guest.end(), pixels.begin());
    std::cerr << "guest red=" << std::count(guest.begin(), guest.end(), Red) << " grey=" << std::count(guest.begin(), guest.end(), Seed)
              << " sentinel=" << std::count(guest.begin(), guest.end(), Sentinel) << " firstMismatch=" << (mismatch.first - guest.begin()) << '\n';
    Require(guest == pixels, "guest target after idle and flush differs from verified GPU triangle");
    const auto next = DrawTriangle(plane, greyPixel.data(), true);
    Require(next == initial, "replacement draw did not restore the grey target");
    constexpr std::size_t offset = 3;
    constexpr std::size_t count = 311;
    AgcDriver::GuestMemory::FlushGpuWrites(address + offset, count);
    std::memcpy(reinterpret_cast<std::byte*>(guest.data()) + offset, reinterpret_cast<const std::byte*>(next.data()) + offset, count);
    Require(std::memcmp(plane, guest.data(), sizeof(guest)) == 0, "unaligned guest flush changed bytes outside its range or missed live bytes");
    plane[2] = Sentinel;
    AgcDriver::GuestMemory::FlushGpuWrites(address, sizeof(guest));
    guest = next;
    guest[2] = Sentinel;
    Require(std::memcmp(plane, guest.data(), sizeof(guest)) == 0, "overlapping flush replayed already published bytes or missed either side");
    CheckAttachmentExclusion();
    std::cerr << "partial and overlapping guest flushes matched with a later CPU word preserved\n";
}
#endif

struct Blocker {
    struct State {
        std::atomic<bool> release{false};
        std::atomic<bool> done{false};
    };
    std::shared_ptr<State> state = std::make_shared<State>();
    void Release() { state->release = true; }
    void Enqueue() {
        DrawPipeline::Queue0().Enqueue([state = state] {
            while (!state->release.load()) std::this_thread::sleep_for(std::chrono::milliseconds(1));
            { std::lock_guard gpuLock(AgcDriver::GuestMemory::GpuMutex()); }
            state->done = true;
        }, {});
    }
    void Join() const {
        const auto start = std::chrono::steady_clock::now();
        while (!state->done.load()) {
            Require(std::chrono::steady_clock::now() - start < std::chrono::seconds(20), "the blocker never ran");
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
    }
};

std::size_t SubmitBehind(Blocker& blocker, std::vector<std::uint32_t>& commands, std::size_t queuedBefore) {
    std::unique_lock gpuLock(AgcDriver::GuestMemory::GpuMutex());
    Packet packet{commands.data(), static_cast<std::uint32_t>(commands.size()), 0, {}};
    AgcDriver::Submit(&packet, 0);
    const auto start = std::chrono::steady_clock::now();
    while (DrawPipeline::Queue0().Outstanding() < queuedBefore && std::chrono::steady_clock::now() - start < std::chrono::seconds(10)) std::this_thread::sleep_for(std::chrono::milliseconds(1));
    const auto queued = DrawPipeline::Queue0().Outstanding();
    blocker.Enqueue();
    return queued;
}

void Finish() {
    auto idle = std::async(std::launch::async, [] { AgcDriverWaitIdle_nid_postfix(); });
    if (idle.wait_for(std::chrono::seconds(20)) != std::future_status::ready) {
        std::fputs("pipelined indirect draw: the queue worker and the draw pipeline deadlocked\n", stderr);
        std::fflush(stderr);
        std::_Exit(1);
    }
    idle.get();
}

void DrawDirectReference() {
    DirectMemory.fill(Kept);
    std::vector<std::uint32_t> commands;
    AppendState(commands);
    AppendTarget(commands, DirectMemory, 0);
    Append(commands, 0x2d, {3, 2});
    Packet packet{commands.data(), static_cast<std::uint32_t>(commands.size()), 0, {}};
    Require(sceAgcDriverSubmitDcb(&packet) == 0, "the direct draw submission failed");
    AgcDriverWaitIdle_nid_postfix();
    Flush(DirectMemory);
    const auto direct = Covered(DirectMemory);
    Require(direct != 0 && direct != DirectMemory.size(), "the direct draw covered " + std::to_string(direct) + " of " + std::to_string(DirectMemory.size()) + " bytes, expected an edge through the target");
}

void IndirectDrawsQueueBehindTheCommitter() {
    FirstMemory.fill(Kept);
    SecondMemory.fill(Kept);
    std::vector<std::uint32_t> commands;
    AppendState(commands);
    AppendRecords(commands, Records.data());
    AppendTarget(commands, FirstMemory, Clipped);
    AppendIndirect(commands);
    AppendTarget(commands, SecondMemory, Clipped);
    AppendIndirect(commands);
    Blocker blocker;
    const auto queued = SubmitBehind(blocker, commands, 3);
    if (queued < 3) {
        blocker.Release();
        Finish();
        Require(false, "the indirect draws drained the pipeline instead of queuing behind the committer (" + std::to_string(queued) + " items outstanding, expected two draws and the submission's completion)");
    }
    blocker.Release();
    Finish();
    blocker.Join();
    Flush(FirstMemory);
    Flush(SecondMemory);
    SameAsDirect(FirstMemory, "the first queued indirect draw");
    SameAsDirect(SecondMemory, "the second queued indirect draw");
}

void IndirectDrawWaitsForItsQueuedRecordWrite() {
    WrittenMemory.fill(Kept);
    LateRecords = {0, 1, 0, 0};
    std::vector<std::uint32_t> commands;
    AppendState(commands);
    AppendLabel(commands, &LateRecords[0], 3);
    AppendRecords(commands, LateRecords.data());
    AppendTarget(commands, WrittenMemory, Clipped);
    AppendIndirect(commands);
    Blocker blocker;
    const auto drainsBefore = DrawPipeline::DrainRequestsByOpcode(0x100);
    SubmitBehind(blocker, commands, 1);
    const auto start = std::chrono::steady_clock::now();
    while (DrawPipeline::DrainRequestsByOpcode(0x100) == drainsBefore && std::chrono::steady_clock::now() - start < std::chrono::seconds(10)) std::this_thread::sleep_for(std::chrono::milliseconds(1));
    blocker.Release();
    Finish();
    blocker.Join();
    Flush(WrittenMemory);
    Require(LateRecords[0] == 3, "the queued label did not store the record's vertex count");
    SameAsDirect(WrittenMemory, "the indirect draw whose record a queued label wrote");
}

}

int main(int argc, [[maybe_unused]] char** argv) {
#ifdef _WIN32
    _putenv_s("APS5_PIPELINED_DRAWS", "1");
#else
    setenv("APS5_PIPELINED_DRAWS", "1", 1);
#endif
    if (argc != 1) {
#ifdef AGC_TRIANGLE_VISIBILITY
        if (argc != 2) return 2;
        int status = 0;
        try {
            const std::string_view mode = argv[1];
            Require(mode == "--arena" || mode == "--static" || mode == "--direct", "unknown triangle target mode");
            CheckTriangle(mode);
        } catch (const std::exception& error) {
            std::cerr << error.what() << '\n';
            status = 1;
        }
        AgcDriverShutdown_nid_postfix();
        return status;
#else
        return 2;
#endif
    }
    try {
        {
            const auto device = OpenVulkanTestDevice();
            if (!device) return VulkanTestSkipped;
        }
        Registered(VertexHeader, VertexCode.data(), sizeof(VertexCode), 2);
        Registered(PixelHeader, PixelCode.data(), sizeof(PixelCode), 1);
        DrawDirectReference();
        IndirectDrawsQueueBehindTheCommitter();
        IndirectDrawWaitsForItsQueuedRecordWrite();
        AgcDriverShutdown_nid_postfix();
        std::puts("pipelined indirect draw tests passed");
        return 0;
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        AgcDriverShutdown_nid_postfix();
        return 1;
    }
}
