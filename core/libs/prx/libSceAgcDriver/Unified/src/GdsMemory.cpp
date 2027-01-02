#include "prx/libSceAgcDriver/Unified/include/GdsMemory.hpp"
#include "prx/libSceAgcDriver/Unified/include/MemoryCore.hpp"
#include "prx/libSceAgcDriver/Execution/include/Pm4.hpp"
#include "prx/libSceAgcDriver/Graphics/include/GuestBufferMemory.hpp"
#include "prx/libSceAgcDriver/Graphics/include/Recorder.hpp"
#include "prx/libSceAgcDriver/Graphics/include/Resources.hpp"
#include <atomic>
#include <cstdlib>
#include <memory>

namespace AgcDriver::Unified::Gds {

namespace {

struct Home {
    VkDevice deviceHandle = VK_NULL_HANDLE;
    std::shared_ptr<Graphics::Buffer> buffer;
    bool device = false;
};

Home& home() {
    static auto& value = *new Home();
    return value;
}

std::atomic<std::uint64_t> copiesIn{0};
std::atomic<std::uint64_t> copiesOut{0};

std::optional<Target> hostTarget(const Graphics::Context& context) {
    const auto gds = Pm4::GdsAddress();
    MemoryCore::Get().Protection().NeverArm(gds, Pm4::GdsBytes);
    static_cast<void>(MemoryCore::Get().OpenCleanForImport(gds, Pm4::GdsBytes));
    const auto* import = Graphics::HostImportFor(context, gds, Pm4::GdsBytes);
    if (import == nullptr) return std::nullopt;
    return Target{import->buffer, Graphics::HostImportOffset(*import, gds)};
}

void copyWhole(const Graphics::Context& context, Graphics::Recorder& recorder, const Target& from, const Target& to) {
    if (recorder.HasQueuedKeyStores()) recorder.FlushKeyStores();
    if (recorder.HasQueuedStores()) recorder.FlushStores();
    const auto commands = recorder.Commands();
    Graphics::RecordMemoryBarrier(context, commands, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT | VK_PIPELINE_STAGE_HOST_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_MEMORY_WRITE_BIT | VK_ACCESS_HOST_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT);
    const VkBufferCopy region{from.offset, to.offset, Pm4::GdsBytes};
    context.Function<PFN_vkCmdCopyBuffer>("vkCmdCopyBuffer")(commands, from.buffer, to.buffer, 1, &region);
    Graphics::RecordMemoryBarrier(context, commands, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT | VK_PIPELINE_STAGE_HOST_BIT, VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT | VK_ACCESS_HOST_READ_BIT);
}

}

bool Touches(std::span<const std::uint32_t> packet) {
    if (packet.empty()) return false;
    const auto opcode = (packet[0] >> 8u) & 0xffu;
    if (opcode == 0x50u && packet.size() == 7u) return Pm4::DmaSource(packet) == Pm4::DmaSelectGds || Pm4::DmaDestination(packet) == Pm4::DmaSelectGds;
    if (opcode == 0x40u && packet.size() >= 6u) return Pm4::CopyDataSource(packet) == Pm4::CopyDataSelectGds || Pm4::CopyDataDestination(packet) == Pm4::CopyDataSelectGds;
    return false;
}

std::optional<Target> ForGpu(const Graphics::Context& context, Graphics::Recorder* recorder) {
    auto& state = home();
    if (state.deviceHandle != context.device) {
        state.buffer.reset();
        state.device = false;
        state.deviceHandle = context.device;
    }
    if (!state.device) {
        const auto host = hostTarget(context);
        if (!host || recorder == nullptr) return std::nullopt;
        if (state.buffer == nullptr) state.buffer = std::make_shared<Graphics::Buffer>(context, Pm4::GdsBytes, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
        copyWhole(context, *recorder, *host, {state.buffer->Handle(), 0});
        state.device = true;
        copiesIn.fetch_add(1, std::memory_order_relaxed);
    }
    return Target{state.buffer->Handle(), 0};
}

void ForHost(const Graphics::Context& context, Graphics::Recorder& recorder) {
    auto& state = home();
    if (!state.device || state.deviceHandle != context.device) return;
    const auto host = hostTarget(context);
    if (!host) return;
    copyWhole(context, recorder, {state.buffer->Handle(), 0}, *host);
    recorder.NotePendingWrite(Pm4::GdsAddress(), Pm4::GdsBytes);
    state.device = false;
    copiesOut.fetch_add(1, std::memory_order_relaxed);
}

void Reset() {
    auto& state = home();
    state.buffer.reset();
    state.device = false;
    state.deviceHandle = VK_NULL_HANDLE;
}

std::string Line() {
    return "GDS in video memory, copied in " + std::to_string(copiesIn.load(std::memory_order_relaxed)) + " and back out " + std::to_string(copiesOut.load(std::memory_order_relaxed)) + " times";
}

}
