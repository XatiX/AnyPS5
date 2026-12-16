#include "prx/libSceAgcDriver/Execution/include/Driver.hpp"
#include "prx/libSceAgcDriver/Execution/include/Driver/Driver.hpp"
#include "prx/libSceAgcDriver/Execution/include/GuestMemory.hpp"
#include "prx/libSceAgcDriver/Submit/include/Dcb.hpp"
#include "VulkanTestDevice.hpp"
#include <algorithm>
#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <exception>
#include <initializer_list>
#include <iostream>
#include <span>
#include <string>
#include <utility>
#include <vector>

#if defined(ANYPS5_UNIFIED)
#include "prx/libSceAgcDriver/Execution/include/Driver/Shaders/ShaderRegistry.hpp"
#include "prx/libSceAgcDriver/Graphics/include/State.hpp"
#include "prx/libSceAgcDriver/Unified/include/Decoder.hpp"
#include "prx/libSceAgcDriver/Unified/include/RecordQueue.hpp"
#include <string_view>
#endif

#if defined(__linux__) && defined(ANYPS5_UNIFIED)
#include "prx/libSceAgcDriver/Execution/include/PerformanceOverlay.hpp"
#include "prx/libSceAgcDriver/Graphics/include/DepthSurface.hpp"
#include "prx/libSceAgcDriver/Graphics/include/Recorder.hpp"
#include "prx/libSceAgcDriver/Graphics/include/Resources.hpp"
#include "prx/libSceAgcDriver/Unified/include/DepthRecords.hpp"
#include "prx/libSceAgcDriver/Unified/include/DrawRecorder.hpp"
#include "prx/libSceAgcDriver/Unified/include/Intake.hpp"
#include "prx/libSceAgcDriver/Unified/include/RecordLoop.hpp"
#include "prx/libSceAgcDriver/Unified/include/Residency.hpp"
#include "prx/libSceAgcDriver/Unified/include/Resolve.hpp"
#include "prx/libSceAgcDriver/Unified/include/VulkanImages.hpp"
#include "prx/libc/include/GuestAllocations.hpp"
#include "prx/libc/include/GuestArena.hpp"
#include <cstring>
#include <memory>
#include <mutex>

namespace AgcDriver::DriverDetail {

struct DriverTestAccess {
    static std::shared_ptr<VulkanDevice> Device() { return Driver::Get().device.Load(); }
};

}
#endif

namespace {

using AgcDriver::Graphics::Require;

constexpr std::uint32_t Width = 64;
constexpr std::uint32_t Height = 4;
constexpr float DrawnDepth = 0.25f;
constexpr float MemoryDepth = 0.75f;
constexpr float Untouched = -1.0f;

alignas(256) constexpr std::array<std::uint32_t, 16> VertexCode{
    0x7e000d05u, 0x080200f4u, 0x10020300u, 0x100202f4u, 0x060202f3u, 0x060400f3u, 0x10040500u, 0x060404f3u,
    0x7e060280u, 0x7e0802f2u, 0xf80008cfu, 0x04030201u, 0xbf810000u, 0xbf810000u, 0xbf810000u, 0xbf810000u,
};
alignas(256) constexpr std::array<std::uint32_t, 4> WhitePixelCode{0x7e0e02f2u, 0xf800180fu, 0x07070707u, 0xbf810000u};
alignas(256) std::array<float, Width * Height> CopyTarget{};
alignas(256) std::array<float, Width * Height> ReferenceTarget{};
constexpr std::size_t DepthFloats = 16384;
constexpr std::size_t DepthAlignment = 65536;
std::array<float, DepthFloats + DepthAlignment / sizeof(float)> DepthStorage{};
const std::span<float, DepthFloats> DepthMemory{reinterpret_cast<float*>((reinterpret_cast<std::uintptr_t>(DepthStorage.data()) + DepthAlignment - 1) & ~(DepthAlignment - 1)), DepthFloats};

struct Header {
    Shader shader{};
    ShaderUserData userData{};
    std::array<ShaderRegister, 4> registers{};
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

struct DrawOptions {
    float* color = nullptr;
    std::uint32_t targetMask = 1;
    std::uint32_t renderControl = 0;
    std::uint32_t depthControl = 0;
    std::uint32_t depthSwizzle = 0;
    const std::uint32_t* seedPixel = nullptr;
    float depthScale = 1.0f;
};

void AppendDraw(std::vector<std::uint32_t>& commands, const DrawOptions& options, const float* plane = DepthMemory.data()) {
    const auto vertex = reinterpret_cast<std::uintptr_t>(VertexCode.data());
    const auto pixel = reinterpret_cast<std::uintptr_t>(options.seedPixel ? options.seedPixel : WhitePixelCode.data());
    const float xScale = options.seedPixel ? Width : Width / 2.0f;
    const float yScale = options.seedPixel ? -static_cast<float>(Height) : -(Height / 2.0f);
    const float yOffset = options.seedPixel ? 0.0f : Height / 2.0f;
    const auto color = reinterpret_cast<std::uintptr_t>(options.color);
    const auto depth = reinterpret_cast<std::uintptr_t>(plane);
    Require(depth % DepthAlignment == 0, "the test depth plane is not 64 KiB aligned");
    const std::vector<std::pair<std::uint32_t, std::uint32_t>> context{
        {0x2d5, 0x2000},
        {0x1b3, 0x2}, {0x1b4, 0x2}, {0x1b6, 0}, {0x207, 0}, {0x200, options.depthControl}, {0x203, 0},
        {0x2dc, 0xaa00}, {0x2f8, 0}, {0x293, 0},
        {0x80, 0}, {0x8d, 0}, {0x83, 0xffff}, {0x8c, 0xa},
        {0x2f9, 0x2d}, {0x313, 0x6000}, {0x30e, 0xffffffff}, {0x30f, 0xffffffff},
        {0x206, 0x43f}, {0x204, 0x80000}, {0x205, 0x240},
        {0x8e, options.targetMask}, {0x8f, 0xf}, {0x202, 0xcc0010},
        {0x1c4, 0}, {0x1c5, 1}, {0x1c3, 4}, {0x31c, 0x8710},
        {0x31b, 0}, {0x31d, 0}, {0x3b0, ((Width - 1u) << 14u) | (Height - 1u)},
        {0x3b8, 0x9000000}, {0x1e0, 0},
        {0xc, 0}, {0xd, (Height << 16u) | Width},
        {0x81, 0x80000000}, {0x82, (Height << 16u) | Width},
        {0x90, 0x80000000}, {0x91, (Height << 16u) | Width},
        {0x94, 0x80000000}, {0x95, (Height << 16u) | Width},
        {0x10f, std::bit_cast<std::uint32_t>(xScale)}, {0x110, std::bit_cast<std::uint32_t>(xScale)},
        {0x111, std::bit_cast<std::uint32_t>(yScale)}, {0x112, std::bit_cast<std::uint32_t>(yOffset)},
        {0x113, std::bit_cast<std::uint32_t>(options.depthScale)}, {0x114, std::bit_cast<std::uint32_t>(DrawnDepth)},
        {0xb4, 0}, {0xb5, std::bit_cast<std::uint32_t>(1.0f)},
        {0x2fe, 0}, {0x302, 0}, {0x306, 0}, {0x30a, 0},
        {0x318, static_cast<std::uint32_t>(color >> 8u)}, {0x390, static_cast<std::uint32_t>(color >> 40u)}, {0x292, 2},
        {0x000, options.renderControl}, {0x002, 0}, {0x007, ((Height - 1u) << 16u) | (Width - 1u)},
        {0x008, 0}, {0x009, std::bit_cast<std::uint32_t>(1.0f)}, {0x00a, 0}, {0x00b, 0},
        {0x010, 3u | (options.depthSwizzle << 4u)}, {0x011, 0},
        {0x012, static_cast<std::uint32_t>(depth >> 8u)}, {0x014, static_cast<std::uint32_t>(depth >> 8u)},
        {0x01a, static_cast<std::uint32_t>(depth >> 40u)}, {0x01c, static_cast<std::uint32_t>(depth >> 40u)},
    };
    const std::vector<std::pair<std::uint32_t, std::uint32_t>> shader{
        {0xc8, static_cast<std::uint32_t>(vertex >> 8u)}, {0xc9, static_cast<std::uint32_t>(vertex >> 40u)}, {0x8b, 1u << 1u}, {0x8c, 0},
        {0x008, static_cast<std::uint32_t>(pixel >> 8u)}, {0x009, static_cast<std::uint32_t>(pixel >> 40u)}, {0x00a, 0}, {0x00b, 0},
    };
    Append(commands, 0x79, {0x242, 4});
    for (const auto& [offset, value] : context) Append(commands, 0x69, {offset, value});
    for (const auto& [offset, value] : shader) Append(commands, 0x76, {offset, value});
    Append(commands, 0x2d, {3, 2});
}

#if defined(ANYPS5_UNIFIED)
namespace Unified = AgcDriver::Unified;

struct CopySink final : Unified::Sink {
    Unified::DecodeState state{0};
    std::vector<Unified::Operation> draws;
    bool targetReported = false;

    void MakeRoom() override { Require(false, "unexpected snapshot pressure"); }

    void Emit(const Unified::Operation& op) override {
        Require(op.resolved && Unified::IsDraw(op.kind), "unexpected operation in copy stream");
        const auto& queue = state.Live();
        const auto index = draws.size();
        const bool copy = index == 1 || index == 3;
        const auto pixel = copy ? AgcDriver::DriverDetail::DepthCopyPixelProgramAddress(false) : reinterpret_cast<std::uintptr_t>(WhitePixelCode.data());
        const auto program = (std::uint64_t{queue.shader.at(8)} << 8u) | (std::uint64_t{queue.shader.at(9)} << 40u);
        Require(program == pixel, "wrong pixel shader at draw " + std::to_string(index));
        if (copy) {
            Require(targetReported, "missing copy destination write");
            const auto source = (std::uint64_t{queue.shader.at(0xc)} << 8u) | (std::uint64_t{queue.shader.at(0xd) & 255u} << 40u);
            Require(source == reinterpret_cast<std::uintptr_t>(DepthMemory.data()), "wrong depth source");
            Require(queue.context.at(0) == 0 && queue.context.at(0x8f) == 1, "copy kept guest control or mask");
        } else {
            Require(queue.context.at(0x8f) == 0xf && !queue.shader.contains(0xc), "copy leaked into the next draw");
            if (index >= 4) {
                const auto pass = AgcDriver::Graphics::DecodeDepthCopyPass(queue);
                Require(pass && pass->source.samples == (index == 5 ? 2u : 1u) && pass->color.coverageSamples == 1u, "invalid negative control");
                Require((queue.context.at(0x2f8) & 7u) == (index == 6 ? 2u : 0u), "wrong raster sample count");
                Require(!AgcDriver::Graphics::DepthMaintenanceRejection(queue).empty(), "unsupported copy escaped refusal");
            }
        }
        if (op.snapshots.context != 0) {
            const auto* context = state.Context(op.snapshots.context);
            const auto* shader = state.Shader(op.snapshots.shader);
            Require(context && shader && *context == queue.context && *shader == queue.shader, "snapshot differs from live draw");
        }
        targetReported = false;
        draws.push_back(op);
    }
};

void CheckDecode() {
    Require(Unified::Loop::OwnsLoop(), "expected the unified loop");
    AgcDriver::DriverDetail::Submission submission{};
    auto& commands = submission.commands;
    AppendDraw(commands, {.color = CopyTarget.data(), .renderControl = 0x80});
    for (const auto control : {0x84u, 0x80u, 0x04u}) {
        Append(commands, 0x69, {0, control});
        Append(commands, 0x2d, {3, 2});
    }
    Append(commands, 0x69, {0, 0x84});
    const auto args = reinterpret_cast<std::uintptr_t>(ReferenceTarget.data());
    Append(commands, 0x11, {1, static_cast<std::uint32_t>(args), static_cast<std::uint32_t>(args >> 32u)});
    Append(commands, 0x24, {0, 0x8c, 0, 2});
    Append(commands, 0x69, {0x10, 0x187});
    Append(commands, 0x2d, {3, 2});
    Append(commands, 0x69, {0x10, 3});
    Append(commands, 0x69, {0x2f8, 0x0020c002});
    Append(commands, 0x69, {0x292, 3});
    Append(commands, 0x69, {0x201, 0x02130000});
    Append(commands, 0x2d, {3, 2});
    for (bool snapshots : {false, true}) {
        CopySink sink;
        sink.state.SetResolve(true);
        sink.state.SetSnapshots(snapshots);
        sink.state.EnableStructure();
        sink.state.SetUses([&](std::span<const Unified::GuestUse> uses) {
            for (const auto& use : uses) {
                if (use.write && use.address == reinterpret_cast<std::uintptr_t>(CopyTarget.data())) sink.targetReported = true;
            }
        });
        Unified::DecodeSubmission(submission, sink.state, sink);
        const auto& draws = sink.draws;
        Require(draws.size() == 7 && draws[4].draw.indirect, "lost direct or indirect draw");
        Require((draws[1].snapshots.context != 0) == snapshots, "unexpected snapshot mode");
        Require(draws[0].structure.key == draws[2].structure.key && draws[0].structure.key != draws[1].structure.key &&
                draws[1].structure.key == draws[3].structure.key, "copy replay keys do not follow the effective shader");
    }
}
#endif

void CheckCoverage(std::span<const float> copy, std::span<const float> reference, float inside) {
    std::size_t covered = 0;
    for (std::size_t index = 0; index < copy.size(); ++index) {
        const bool drawn = reference[index] == 1.0f;
        Require(drawn || reference[index] == Untouched, "the reference draw wrote " + std::to_string(reference[index]) + " at texel " + std::to_string(index));
        covered += drawn;
        const auto expected = drawn ? inside : Untouched;
        Require(copy[index] == expected, "the DB depth copy holds " + std::to_string(copy[index]) + " at texel " + std::to_string(index) + ", expected " + std::to_string(expected) + (drawn ? " (the triangle covers it)" : " (outside the triangle)"));
    }
    Require(covered != 0 && covered != copy.size(), "the triangle covered " + std::to_string(covered) + " of " + std::to_string(copy.size()) + " texels, expected an edge through the target");
}

void CopyCoversTheDraw() {
    CopyTarget.fill(Untouched);
    ReferenceTarget.fill(Untouched);
    std::ranges::fill(DepthMemory, MemoryDepth);
    Registered(VertexHeader, VertexCode.data(), sizeof(VertexCode), 2);
    Registered(PixelHeader, WhitePixelCode.data(), sizeof(WhitePixelCode), 1);
    std::vector<std::uint32_t> commands;
    AppendDraw(commands, {.color = CopyTarget.data(), .targetMask = 0, .depthControl = 0x76});
    AppendDraw(commands, {.color = CopyTarget.data(), .renderControl = 0x84});
    AppendDraw(commands, {.color = ReferenceTarget.data()});
    Packet packet{commands.data(), static_cast<std::uint32_t>(commands.size()), 0, {}};
    Require(sceAgcDriverSubmitDcb(&packet) == 0, "the depth write, DB depth copy and reference draws were not submitted");
    AgcDriverWaitIdle_nid_postfix();
    AgcDriver::GuestMemory::FlushGpuWrites(reinterpret_cast<std::uintptr_t>(CopyTarget.data()), sizeof(CopyTarget));
    AgcDriver::GuestMemory::FlushGpuWrites(reinterpret_cast<std::uintptr_t>(ReferenceTarget.data()), sizeof(ReferenceTarget));
    CheckCoverage(CopyTarget, ReferenceTarget, DrawnDepth);
}

#if defined(__linux__) && defined(ANYPS5_UNIFIED)
namespace Graphics = AgcDriver::Graphics;
using AgcDriver::DriverDetail::DriverTestAccess;
using Pixels = std::array<float, Width * Height>;

float* GuestPlane(float seed) {
    auto* plane = static_cast<float*>(GuestArena::GuestArenaAllocate_nid_postfix(DepthAlignment, DepthAlignment));
    Require(plane && GuestArena::GuestArenaContains_nid_postfix(plane, DepthAlignment), "missing guest plane");
    Require(reinterpret_cast<std::uintptr_t>(plane) % DepthAlignment == 0, "misaligned guest plane");
    GuestArena::GuestArenaCommit_nid_postfix(plane, DepthAlignment, 0x04, DepthAlignment);
    std::fill_n(plane, DepthFloats, seed);
    GuestAllocations::Mutation().Add(plane, DepthAlignment, true, true, true);
    return plane;
}

template <typename Image>
void ReadImage(const Graphics::Context& context, Image& image, VkImageAspectFlags aspect, Pixels& pixels) {
    const auto layout = image.CurrentLayout();
    Require(image.Initialized() && !image.PendingClear() && layout != VK_IMAGE_LAYOUT_UNDEFINED, "image not materialized");
    Graphics::Buffer buffer(context, sizeof(pixels), VK_BUFFER_USAGE_TRANSFER_DST_BIT);
    Graphics::CommandBatch batch(context);
    image.EnsureLayout(batch.Handle(), VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
    const VkBufferImageCopy region{0, 0, 0, {aspect, 0, 0, 1}, {0, 0, 0}, {Width, Height, 1}};
    context.Function<PFN_vkCmdCopyImageToBuffer>("vkCmdCopyImageToBuffer")(batch.Handle(), image.Image(), VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, buffer.Handle(), 1, &region);
    image.EnsureLayout(batch.Handle(), layout);
    const VkMemoryBarrier barrier{VK_STRUCTURE_TYPE_MEMORY_BARRIER, nullptr, VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_HOST_READ_BIT};
    context.Function<PFN_vkCmdPipelineBarrier>("vkCmdPipelineBarrier")(batch.Handle(), VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT, 0, 1, &barrier, 0, nullptr, 0, nullptr);
    batch.SubmitAndWait();
    buffer.Invalidate();
    std::memcpy(pixels.data(), buffer.Bytes().data(), sizeof(pixels));
}

void ReadTarget(const Graphics::Context& context, const float* plane, Pixels& pixels) {
    auto* table = Unified::Resolve::Surfaces();
    Require(table != nullptr, "missing owned surface table");
    const auto address = reinterpret_cast<std::uintptr_t>(plane);
    const auto records = table->Overlapping(address, sizeof(pixels));
    Require(records.size() == 1, "expected one live colour record per plane");
    const auto& record = *records.front();
    Require(record.key.address == address && record.key.bytes >= sizeof(pixels) && record.key.bytes <= DepthAlignment &&
            record.key.width == Width && record.key.height == Height && record.key.mips == 1, "unexpected colour record geometry");
    Require(record.gpuNewer && !record.retired && record.state == Unified::Images::State::Ready && !table->ChangedSinceWrite(record), "no current GPU-written colour record");
    auto* image = dynamic_cast<Unified::Images::VulkanSurface*>(record.device.get());
    Require(image && image->DeviceContext().device == context.device && image->Format() == VK_FORMAT_R32_SFLOAT &&
            image->Resource().samples == 1 && image->Geometry().imageLayers == 1, "unexpected colour image or device");
    ReadImage(context, *image, VK_IMAGE_ASPECT_COLOR_BIT, pixels);
}

void ReadDepth(const Graphics::Context& context, const float* plane, Pixels& pixels) {
    const auto address = reinterpret_cast<std::uintptr_t>(plane);
    bool stencil = false;
    const auto record = Unified::Images::Depths().At(address, stencil);
    Require(record && !stencil && !record->Retired() && record->Drawn(), "missing live depth producer");
    const auto& key = record->Key();
    Require(key.address == address && key.format == VK_FORMAT_D32_SFLOAT && key.slice == 0 &&
            key.width == Width && key.height == Height, "unexpected depth record");
    ReadImage(context, *record, VK_IMAGE_ASPECT_DEPTH_BIT, pixels);
}

void Submit(std::string_view mode, std::vector<std::uint32_t>& commands) {
    Packet packet{commands.data(), static_cast<std::uint32_t>(commands.size()), 0, {}};
    auto& driver = AgcDriver::DriverDetail::Driver::Get();
    const auto [accepted, completed] = driver.SerialProgress();
    Require(accepted == completed, "prior work outstanding");
    const auto before = Unified::Loop::Counts();
    const bool stampsBefore = Graphics::Recorder::BatchStampsEnabled();
    Require(!stampsBefore, "batch timestamps enabled before depth submission");
    const auto attempts = AgcDriver::PacketCounters::Sum().draws;
    Require(sceAgcDriverSubmitDcb(&packet) == 0, "depth copy submission failed");
    AgcDriverWaitIdle_nid_postfix();
    const auto [submitted, finished] = driver.SerialProgress();
    const auto after = Unified::Loop::Counts();
    const auto worker = AgcDriver::PacketCounters::Sum().draws - attempts;
    const auto draws = after.draws - before.draws;
    const auto refused = after.refused - before.refused;
    const bool stampsAfter = Graphics::Recorder::BatchStampsEnabled();
    const auto line = Unified::Record::RecordLine();
    std::cerr << line.substr(0, line.find("; ring ")) << '\n';
    const auto details = line.find("draws with a recode depth record ");
    if (details != std::string::npos) std::cerr << line.substr(details, line.find(", HTILE writes re-cleared ", details) - details) << '\n';
    std::cerr << mode << " stamps=" << stampsBefore << "/" << stampsAfter << " accepted=" << submitted - accepted << " completed=" << finished - completed
              << " worker=" << worker << " recorded=" << draws << " refused=" << refused << '\n';
    Require(submitted == accepted + 1 && finished == submitted, "depth copy submission did not finish");
    Require(!stampsAfter, "batch timestamps enabled during depth submission");
    const bool seed = mode == "seed";
    const auto expected = seed ? 4u : 2u;
    Require(worker == 0 && draws == expected && refused == 0, "wrong unified draw or refusal count");
    Require(line.starts_with("[recode-record] " + std::to_string(expected) + " recorded, 0 dropped, 0 to the existing path,") &&
            line.find("; 0 indirect (") != std::string::npos, "unexpected or reset draw counters");
    Require(line.find(seed ? "; 1 started from memory (0 refused)" : "; 0 started from memory (0 refused)") != std::string::npos,
            "unexpected depth seed or refusal");
    const auto depth = Unified::Images::Depths().Counts();
    Require(depth.created == 1 && depth.cleared == 0 && depth.refused == 0 && depth.retired == 0 && depth.superseded == 0,
            "depth record was missing, cleared, refused or replaced");
    Require(seed || line.find(", records started cleared over them 0;") != std::string::npos, "measurement cleared a verified attachment");
}

void ReadPlanes(const float* copy, const float* reference, Pixels& actual, Pixels& triangle, const float* plane, Pixels* depth) {
    Unified::Record::DrainHostCopies();
    {
        std::lock_guard gpu(AgcDriver::GuestMemory::GpuMutex());
        std::lock_guard lock(Unified::Loop::RecordMutex());
        const auto device = Unified::Resolve::AttachedDevice();
        Require(device && device == DriverTestAccess::Device(), "wrong attached device");
        const auto& context = device->graphicsContextRef();
        Require(context.recorder && context.recorder == Graphics::Recorder::Active() && context.recorder->Idle(), "expected the idle driver recorder");
        if (depth) ReadDepth(context, plane, *depth);
        ReadTarget(context, copy, actual);
        ReadTarget(context, reference, triangle);
    }
}

constexpr std::uint32_t Stripe = 16;
constexpr float StripeDepth = 0.5f;

bool Covered(std::uint32_t x, std::uint32_t y) {
    return (2u * x + 1u) * Height < (2u * y + 1u) * Width;
}

void CheckPixel(float value, float expected, std::size_t index, std::string_view what) {
    Require(value == expected, std::string(what) + " at texel " + std::to_string(index) + " got " + std::to_string(value) + ", expected " + std::to_string(expected));
}

void Contrast(std::string_view mode) {
    const auto control = mode == "control" ? 0x80u : 0x84u;
    Require(Unified::Intake::Takes() && Unified::Record::RecordActive() && Unified::Loop::OwnsLoop(), "expected unified intake, recording and loop");
    constexpr auto swizzle = Graphics::XorSwizzleMode(Graphics::TextureTileMode::kZ64KBX);
    static_assert(DepthFloats * sizeof(float) == DepthAlignment);
    Require(Graphics::DepthSliceBytes({Width, Height}, sizeof(float)) == DepthAlignment, "depth plane must fit one Z tile");
    auto* plane = GuestPlane(MemoryDepth);
    auto* copy = GuestPlane(-2.0f);
    auto* reference = GuestPlane(-2.0f);
    Require(plane != copy && plane != reference && copy != reference, "overlapping depth test allocations");
    Registered(VertexHeader, VertexCode.data(), sizeof(VertexCode), 2);
    Registered(PixelHeader, WhitePixelCode.data(), sizeof(WhitePixelCode), 1);
    alignas(256) static constexpr std::array<std::uint32_t, 4> seedPixel{0x7e0e02f3u, 0xf800180fu, 0x07070707u, 0xbf810000u};
    alignas(8) static Header seedHeader{};
    Registered(seedHeader, seedPixel.data(), sizeof(seedPixel), 1);
    std::vector<std::uint32_t> commands;
    for (auto* color : {copy, reference}) {
        AppendDraw(commands, {.color = color, .depthSwizzle = swizzle, .seedPixel = seedPixel.data(), .depthScale = 0.5f}, plane);
    }
    AppendDraw(commands, {.color = copy, .targetMask = 0, .depthControl = 0x76, .depthSwizzle = swizzle, .depthScale = 0.5f}, plane);
    Append(commands, 0x69, {0xd, (Height << 16u) | Stripe});
    Append(commands, 0x69, {0x114, std::bit_cast<std::uint32_t>(StripeDepth)});
    Append(commands, 0x2d, {3, 2});
    Submit("seed", commands);
    for (const auto* target : {plane, copy, reference}) {
        const auto base = reinterpret_cast<std::uintptr_t>(target);
        Require(base >= Unified::MirrorGuestBase() && base + DepthAlignment <= Unified::MirrorWindowEnd(), "guest plane outside the device mirror window");
    }
    Pixels actual{}, triangle{}, depth{};
    ReadPlanes(copy, reference, actual, triangle, plane, &depth);
    for (std::uint32_t i = 0; i < depth.size(); ++i) {
        CheckPixel(actual[i], Untouched, i, "copy seed");
        CheckPixel(triangle[i], Untouched, i, "reference seed");
        const auto x = i % Width;
        const float expected = Covered(x, i / Width) ? (x < Stripe ? StripeDepth : DrawnDepth) : MemoryDepth;
        CheckPixel(depth[i], expected, i, "depth seed");
    }
    std::cerr << "verified both R32 seeds and D32 values 0.25, 0.5, 0.75 on all " << depth.size() << " texels before measurement\n";
    commands.clear();
    AppendDraw(commands, {.color = copy, .renderControl = control, .depthSwizzle = swizzle, .depthScale = 0.5f}, plane);
    const auto address = reinterpret_cast<std::uintptr_t>(reference);
    Append(commands, 0x69, {0, 0});
    Append(commands, 0x69, {0x318, static_cast<std::uint32_t>(address >> 8u)});
    Append(commands, 0x69, {0x390, static_cast<std::uint32_t>(address >> 40u)});
    Append(commands, 0x2d, {3, 2});
    Submit(mode, commands);
    ReadPlanes(copy, reference, actual, triangle, nullptr, nullptr);
    for (std::uint32_t i = 0; i < actual.size(); ++i) {
        const bool inside = Covered(i % Width, i / Width);
        CheckPixel(triangle[i], inside ? 1.0f : Untouched, i, "reference");
        const auto value = control == 0x84 ? depth[i] : 1.0f;
        CheckPixel(actual[i], inside ? value : Untouched, i, mode);
    }
    std::cerr << mode << " matched all " << actual.size() << " texels\n";
}

int RunContrast(std::string_view mode) {
    int status = 0;
    try {
        Contrast(mode);
    } catch (const std::exception& error) {
        std::cerr << mode << " contrast failed: " << error.what() << '\n';
        status = 1;
    }
    try {
        AgcDriverShutdown_nid_postfix();
    } catch (const std::exception& error) {
        std::cerr << mode << " shutdown failed: " << error.what() << '\n';
        return 2;
    }
    return status;
}
#endif

}

int main(int argc, char** argv) {
#if defined(ANYPS5_UNIFIED)
    if (argc == 2 && std::string_view(argv[1]) == "decode") {
        try {
            CheckDecode();
            return 0;
        } catch (const std::exception& error) {
            std::cerr << error.what() << '\n';
            return 1;
        }
    }
#else
    static_cast<void>(argv);
#endif
#if defined(__linux__) && defined(ANYPS5_UNIFIED)
    if (argc == 2 && (std::string_view(argv[1]) == "control" || std::string_view(argv[1]) == "copy")) return RunContrast(argv[1]);
#endif
    if (argc != 1) return 1;
    try {
        {
            const auto device = OpenVulkanTestDevice();
            if (!device) return VulkanTestSkipped;
        }
        CopyCoversTheDraw();
        AgcDriverShutdown_nid_postfix();
        std::puts("the DB depth copy wrote the drawn depth exactly where its draw rasterized");
        return 0;
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        AgcDriverShutdown_nid_postfix();
        return 1;
    }
}
