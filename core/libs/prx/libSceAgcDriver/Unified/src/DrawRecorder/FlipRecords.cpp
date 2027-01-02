#include "prx/libSceAgcDriver/Unified/src/DrawRecorder/Recorder.hpp"

namespace AgcDriver::Unified::Record {

namespace {

std::atomic<std::uint32_t> flipNotes{0};
std::atomic<std::uint32_t> flipMemoryNotes{0};

inline void DrawRecorder::PrepareDisplayRecord(const Context& context, std::shared_ptr<void>& owner, bool needsR32UintView, VkImage& imageOut, VkImageLayout& layoutOut) {
    std::lock_guard lock(mutex);
    auto record = std::static_pointer_cast<Images::Surface>(owner);
    if (record == nullptr) return;
    auto dev = record->LoadDevice();
    auto* vulkan = dynamic_cast<Images::VulkanSurface*>(dev.get());
    if (vulkan == nullptr) return;
    if (vulkan->PendingClear() && context.recorder != nullptr) vulkan->FlushPendingClear(context.recorder->Commands());
    if (vulkan->CurrentLayout() == VK_IMAGE_LAYOUT_UNDEFINED && context.recorder != nullptr) vulkan->EnsureLayout(context.recorder->Commands(), vulkan->DefaultLayout());
    if (vulkan->OptimalLayout() && vulkan->CurrentLayout() == VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL && context.recorder != nullptr) {
        vulkan->EnsureLayout(context.recorder->Commands(), VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
        std::erase_if(colorsInAttachmentLayout, [&](const std::shared_ptr<Images::Surface>& held) { return held.get() == record.get(); });
    }
    if (needsR32UintView && !vulkan->AllowsFormat(VK_FORMAT_R32_UINT)) {
        promoteSurfaceToStorage(context, record, 5u);
        dev = record->LoadDevice();
        vulkan = dynamic_cast<Images::VulkanSurface*>(dev.get());
        if (vulkan == nullptr) return;
    }
    imageOut = vulkan->Image();
    layoutOut = vulkan->CurrentLayout();
    owner = std::move(dev);
}

}

std::optional<DisplaySource> DisplayRecord(std::uint64_t address, std::uint64_t bytes) {
    auto* table = Resolve::Surfaces();
    if (table == nullptr || !RecordActive()) return std::nullopt;
    for (const auto& record : table->Overlapping(address, bytes)) {
        if (!record->gpuNewer || record->retired || record->key.address != address) continue;
        auto dev = record->LoadDevice();
        auto* vulkan = dynamic_cast<Images::VulkanSurface*>(dev.get());
        if (vulkan == nullptr || vulkan->Compressed() || vulkan->Geometry().mips.size() > 1u || vulkan->Geometry().imageLayers > 1u) continue;
        if (flipsPresentedFromRecords.fetch_add(1, std::memory_order_relaxed) < 6u && Downgrades::Active()) std::fprintf(stderr, "[recode-flip] presented from record 0x%llx+0x%llx %ux%u format %u at %.2f s\n", static_cast<unsigned long long>(record->key.address), static_cast<unsigned long long>(record->key.bytes), record->key.width, record->key.height, record->key.format, static_cast<double>(elapsed(processStart())) / 1e9);
        return DisplaySource{vulkan->Image(), vulkan->Format(), vulkan->Resource(), record};
    }
    return std::nullopt;
}

void PrepareDisplayRecord(const Graphics::Context& context, std::shared_ptr<void>& owner, bool needsR32UintView, VkImage& imageOut, VkImageLayout& layoutOut) {
    if (owner == nullptr) return;
    shared().PrepareDisplayRecord(context, owner, needsR32UintView, imageOut, layoutOut);
}

void NoteExistingPacket(std::span<const std::uint32_t> packet, std::uint32_t queue) {
    if (packet.empty()) return;
    const auto header = packet[0];
    const auto opcode = (header >> 8u) & 0xffu;
    if (!Downgrades::Active()) return;
    const auto key = (static_cast<std::uint64_t>(queue) << 32u) | (header & 0x0000ff00u);
    const char* served = nullptr;
    switch (opcode) {
        case 0x37: served = "WRITE_DATA"; break;
        case 0x3c: served = "WAIT_REG_MEM"; break;
        case 0x40: served = "COPY_DATA"; break;
        case 0x46: served = "EVENT_WRITE"; break;
        case 0x49: served = "RELEASE_MEM"; break;
        case 0x50: served = "DMA_DATA"; break;
        case 0x58: served = "ACQUIRE_MEM"; break;
        case 0x93: served = "WAIT_REG_MEM_64"; break;
        default: break;
    }
    if (served != nullptr) Downgrades::NoteHashed(0u, Downgrades::Kind::ExistingPacket, opcode | (queue << 8u), served);
    std::lock_guard lock(existingPacketMutex);
    existingPackets[key]++;
}

bool PresentsExistingResidents() {
    static const bool presents = !RecordActive();
    return presents;
}

void FlipSource(const Graphics::Context& context, std::uint64_t address, std::uint64_t bytes) {
    Downgrades::NoteFrame();
    auto* table = Resolve::Surfaces();
    if (table != nullptr && RecordActive()) {
        const auto overlapping = table->Overlapping(address, bytes);
        const bool newer = std::ranges::any_of(overlapping, [](const std::shared_ptr<Images::Surface>& record) { return record->gpuNewer; });
        auto& counter = overlapping.empty() ? flipsWithoutRecords : newer ? flipsFromNewRecords : flipsFromOldRecords;
        if (counter.fetch_add(1, std::memory_order_relaxed) == 0u && flipNotes.fetch_add(1, std::memory_order_relaxed) < 8u) {
            std::fprintf(stderr, "[recode-flip] first flip of 0x%llx+0x%llx %s", static_cast<unsigned long long>(address), static_cast<unsigned long long>(bytes), overlapping.empty() ? "with no record" : newer ? "from a GPU-written record" : "over a record that is not GPU-written");
            for (const auto& record : overlapping) std::fprintf(stderr, " [0x%llx+0x%llx %ux%u format %u]", static_cast<unsigned long long>(record->key.address), static_cast<unsigned long long>(record->key.bytes), record->key.width, record->key.height, record->key.format);
            std::fputc(10, stderr);
            if (newer) std::fprintf(stderr, "[recode-flip] SEVERE: this flip is not presented from its GPU-written record; the existing presenter shows guest memory\n");
        }
        if (overlapping.empty() && Downgrades::Active() && flipMemoryNotes.fetch_add(1, std::memory_order_relaxed) < 6u) {
            std::array<std::uint32_t, 4> head{};
            std::array<std::uint32_t, 4> middle{};
            const auto* base = reinterpret_cast<const std::byte*>(static_cast<std::uintptr_t>(address));
            const bool readable = GuestMemory::Accessible(base, sizeof(head), false) && GuestMemory::Accessible(base + bytes / 2u, sizeof(middle), false);
            if (readable) {
                std::memcpy(head.data(), base, sizeof(head));
                std::memcpy(middle.data(), base + bytes / 2u, sizeof(middle));
            }
            auto& pages = MemoryCore::Get().Pages();
            std::fprintf(stderr, "[recode-flip] flip without a record at %.1f s: memory %s head %08x %08x %08x %08x middle %08x %08x %08x %08x; GPU-written %d, GPU-owned pages %zu\n", static_cast<double>(elapsed(processStart())) / 1e9, readable ? "readable" : "unreadable", head[0], head[1], head[2], head[3], middle[0], middle[1], middle[2], middle[3], pages.GpuWrittenIn(address, bytes) ? 1 : 0, pages.GpuOwnedIn(address, bytes).size());
        }
    }
    static_cast<void>(context);
}

}
