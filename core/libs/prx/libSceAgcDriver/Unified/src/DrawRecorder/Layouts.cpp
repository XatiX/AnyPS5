#include "prx/libSceAgcDriver/Unified/src/DrawRecorder/Recorder.hpp"

namespace AgcDriver::Unified::Record {

namespace {

inline void DrawRecorder::subtractRange(std::vector<std::pair<std::uint64_t, std::uint64_t>>& live, std::uint64_t begin, std::uint64_t end) {
    std::vector<std::pair<std::uint64_t, std::uint64_t>> kept;
    kept.reserve(live.size() + 1u);
    for (const auto& [liveBegin, liveEnd] : live) {
        if (liveEnd <= begin || liveBegin >= end) {
            kept.emplace_back(liveBegin, liveEnd);
            continue;
        }
        if (liveBegin < begin) kept.emplace_back(liveBegin, begin);
        if (liveEnd > end) kept.emplace_back(end, liveEnd);
    }
    live = std::move(kept);
}

inline void DrawRecorder::noteDepthInAttachmentLayout(const std::shared_ptr<Images::DepthRecord>& record) {
    if (record == nullptr || record->OneLayout()) return;
    if (std::ranges::find(depthsInAttachmentLayout, record) == depthsInAttachmentLayout.end()) {
        depthsInAttachmentLayout.push_back(record);
    }
}

inline bool DrawRecorder::readsPassTargets(std::span<const std::pair<std::uint64_t, std::uint64_t>> reads, std::uint32_t step) const {
    if (!RecordPlans::PassFeedback(true, reads, passTargets)) return false;
    if (passDepth.record == nullptr || passDepth.written != step) return true;
    return std::ranges::any_of(passTargets, [&](const auto& target) {
        return !readsDepth(*passDepth.record, target) && std::ranges::any_of(reads, [&](const auto& read) { return read.first < target.second && target.first < read.second; });
    });
}

inline void DrawRecorder::transitionDepthsForSamplingCommands(VkCommandBuffer commands, Graphics::Recorder* recorder, const Images::DepthRecord* keepWritable) {
    if (depthsInAttachmentLayout.empty()) return;
    std::size_t kept = 0;
    for (std::size_t index = 0; index < depthsInAttachmentLayout.size(); ++index) {
        auto& record = depthsInAttachmentLayout[index];
        if (record == nullptr || record->Retired()) continue;
        if (record.get() == keepWritable) {
            if (kept != index) depthsInAttachmentLayout[kept] = std::move(record);
            ++kept;
            continue;
        }
        if (record->CurrentLayout() != VK_IMAGE_LAYOUT_UNDEFINED && record->CurrentLayout() != VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL) {
            record->EnsureLayout(commands, VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL);
            if (recorder != nullptr) recorder->Keep(record);
        }
    }
    depthsInAttachmentLayout.resize(kept);
}

inline void DrawRecorder::transitionDepthsForSampling(Graphics::Recorder& recorder, const Images::DepthRecord* keepWritable) {
    if (depthsInAttachmentLayout.empty()) return;
    VkCommandBuffer commands = VK_NULL_HANDLE;
    std::size_t kept = 0;
    for (std::size_t index = 0; index < depthsInAttachmentLayout.size(); ++index) {
        auto& record = depthsInAttachmentLayout[index];
        if (record == nullptr || record->Retired()) continue;
        if (record.get() == keepWritable) {
            if (kept != index) depthsInAttachmentLayout[kept] = std::move(record);
            ++kept;
            continue;
        }
        if (record->CurrentLayout() != VK_IMAGE_LAYOUT_UNDEFINED && record->CurrentLayout() != VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL) {
            if (commands == VK_NULL_HANDLE) commands = recorder.Commands();
            record->EnsureLayout(commands, VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL);
            recorder.Keep(record);
        }
    }
    depthsInAttachmentLayout.resize(kept);
}

inline void DrawRecorder::noteColorInAttachmentLayout(const std::shared_ptr<Images::Surface>& record) {
    if (record == nullptr) return;
    if (std::ranges::find(colorsInAttachmentLayout, record) == colorsInAttachmentLayout.end()) {
        colorsInAttachmentLayout.push_back(record);
    }
}

inline void DrawRecorder::transitionColorsForSamplingCommands(const Context& context, VkCommandBuffer commands, std::span<const std::shared_ptr<Images::Surface>> keepAttached) {
    if (colorsInAttachmentLayout.empty()) return;
    std::vector<VkImageMemoryBarrier2> barriers;
    barriers.reserve(colorsInAttachmentLayout.size());
    std::size_t kept = 0;
    for (std::size_t index = 0; index < colorsInAttachmentLayout.size(); ++index) {
        auto& record = colorsInAttachmentLayout[index];
        if (record == nullptr || record->retired || record->device == nullptr) continue;
        auto* vulkan = dynamic_cast<Images::VulkanSurface*>(record->device.get());
        if (vulkan == nullptr || !vulkan->OptimalLayout()) continue;
        bool isTarget = false;
        for (const auto& target : keepAttached) {
            if (target.get() == record.get()) {
                isTarget = true;
                break;
            }
        }
        if (isTarget) {
            if (kept != index) colorsInAttachmentLayout[kept] = std::move(record);
            ++kept;
            continue;
        }
        if (vulkan->PendingClear()) {
            vulkan->FlushPendingClear(commands);
            if (context.recorder != nullptr) context.recorder->Keep(record->device);
            if (vulkan->CurrentLayout() == VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL) continue;
        }
        const VkImageLayout from = vulkan->CurrentLayout();
        if (from == VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL) continue;
        if (from == VK_IMAGE_LAYOUT_UNDEFINED && !vulkan->Compressed()) {
            VkClearColorValue zero{};
            vulkan->SetPendingClear(zero);
            vulkan->FlushPendingClear(commands);
            if (context.recorder != nullptr) context.recorder->Keep(record->device);
            continue;
        }
        VkImageMemoryBarrier2 barrier{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2};
        if (from == VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL) {
            barrier.srcStageMask = VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT;
            barrier.srcAccessMask = VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT;
        } else if (from == VK_IMAGE_LAYOUT_UNDEFINED) {
            const bool reused = vulkan->TakeRecycled() || vulkan->Initialized();
            barrier.srcStageMask = reused ? VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT : VK_PIPELINE_STAGE_2_TOP_OF_PIPE_BIT;
            barrier.srcAccessMask = reused ? (VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT) : 0u;
        } else {
            barrier.srcStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
            barrier.srcAccessMask = VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT;
        }
        barrier.dstStageMask = VK_PIPELINE_STAGE_2_ALL_GRAPHICS_BIT | VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT;
        barrier.dstAccessMask = VK_ACCESS_2_SHADER_READ_BIT;
        barrier.oldLayout = from;
        barrier.newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        barrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        barrier.image = vulkan->Image();
        barrier.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0u, VK_REMAINING_MIP_LEVELS, 0u, VK_REMAINING_ARRAY_LAYERS};
        barriers.push_back(barrier);
        vulkan->SetLayout(VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
        if (from == VK_IMAGE_LAYOUT_UNDEFINED) vulkan->SetInitialized();
        if (context.recorder != nullptr) context.recorder->Keep(record->device);
    }
    colorsInAttachmentLayout.resize(kept);
    if (!barriers.empty()) Sync2::RecordImageBarriers(context, commands, barriers);
}

inline void DrawRecorder::transitionColorsForSampling(const Context& context, Graphics::Recorder& recorder) {
    if (colorsInAttachmentLayout.empty()) return;
    bool anyTransition = false;
    for (const auto& record : colorsInAttachmentLayout) {
        if (record == nullptr || record->retired || record->device == nullptr) continue;
        auto* vulkan = dynamic_cast<Images::VulkanSurface*>(record->device.get());
        if (vulkan != nullptr && vulkan->OptimalLayout() && vulkan->CurrentLayout() != VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL) {
            anyTransition = true;
            break;
        }
    }
    if (!anyTransition) {
        colorsInAttachmentLayout.clear();
        return;
    }
    transitionColorsForSamplingCommands(context, recorder.Commands());
}

inline void DrawRecorder::promoteSurfaceToStorage(const Context& context, const std::shared_ptr<Images::Surface>& record, std::uint32_t cause) {
    if (record == nullptr || record->device == nullptr) return;
    auto* oldVulkan = dynamic_cast<Images::VulkanSurface*>(record->device.get());
    if (oldVulkan == nullptr || oldVulkan->Samples() > 1u || (oldVulkan->SupportsStorage() && oldVulkan->AllowsAllFormats())) return;
    std::shared_ptr<Images::VulkanSurface> replacement;
    if (auto* table = Resolve::Surfaces(); table != nullptr) {
        table->NoteStorageShape(record->key);
        if (auto revived = table->TakeParked(record->key, oldVulkan->Resource(), true)) {
            if (auto vulkan = std::dynamic_pointer_cast<Images::VulkanSurface>(revived); vulkan != nullptr && vulkan->SupportsStorage() && vulkan->AllowsAllFormats()) {
                replacement = std::move(vulkan);
            }
        }
    }
    if (replacement == nullptr) {
        replacement = std::make_shared<Images::VulkanSurface>(oldVulkan->DeviceContext(), oldVulkan->Resource(), oldVulkan->Geometry(), oldVulkan->Format(), true);
    }
    auto oldSlotOwner = record->RotateSlotOwner();
    auto oldStorageSlotOwner = record->ReleaseStorageSlotOwner();
    if (context.recorder != nullptr) {
        const auto commands = context.recorder->Commands();
        if (oldVulkan->PendingClear()) oldVulkan->FlushPendingClear(commands);
        if (oldVulkan->Initialized() && oldVulkan->CurrentLayout() != VK_IMAGE_LAYOUT_UNDEFINED) {
            const auto levels = static_cast<std::uint32_t>(std::max<std::size_t>(oldVulkan->Geometry().mips.size(), 1u));
            const auto layers = oldVulkan->Volume() ? 1u : std::max(oldVulkan->Geometry().imageLayers, 1u);
            Images::CopySurfaceContent(context, commands, *oldVulkan, *replacement, levels, layers, 0u);
            if (oldVulkan->OptimalLayout()) oldVulkan->EnsureLayout(commands, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
            replacement->EnsureLayout(commands, VK_IMAGE_LAYOUT_GENERAL);
        } else {
            replacement->EnsureGeneral(commands);
        }
        context.recorder->Keep(record->device);
        context.recorder->Keep(replacement);
        if (oldSlotOwner != nullptr) context.recorder->Keep(std::move(oldSlotOwner));
        if (oldStorageSlotOwner != nullptr) context.recorder->Keep(std::move(oldStorageSlotOwner));
        context.recorder->KeepBytes(record->device.get(), static_cast<std::size_t>(record->key.bytes));
    }
    record->StoreDevice(std::move(replacement));
    Images::RaiseGeneration(*record);
    std::erase_if(colorsInAttachmentLayout, [&](const std::shared_ptr<Images::Surface>& held) { return held.get() == record.get(); });
    recordTargetMemo = {};
    crossPassTargets = {};
    const auto invalidateTablePos = [&](TableImages& held, std::size_t position) {
        if (position < held.records.size() && held.records[position].get() == record.get()) {
            held.records.Clear(position);
            if (position < held.rows.size()) held.SetSlot(position, 0u);
            held.tail.reset();
            if (position < held.owners.size()) held.owners.Clear(position);
            static_cast<void>(held.ownerRuns.Take(position));
            held.SetIndexed(position, nullptr);
            if (!held.retiredScanAll) held.retiredPositions.push_back(position);
            if (held.bound != nullptr) {
                retireMapId(held.bound->id);
                held.bound.reset();
            }
        }
    };
    if (const auto rt = recordTables.find(record.get()); rt != recordTables.end()) {
        std::vector<std::uint64_t> groups = rt->second;
        std::sort(groups.begin(), groups.end());
        groups.erase(std::unique(groups.begin(), groups.end()), groups.end());
        for (const auto group : groups) {
            if (const auto family = tableFamilies.find(group); family != tableFamilies.end()) {
                for (const auto& member : family->second.members) {
                    for (std::size_t pos = 0; pos < member.table->records.size(); ++pos) invalidateTablePos(*member.table, pos);
                }
            }
        }
        recordTables.erase(rt);
    }
    totals.surfacesPromoted++;
    if (cause < totals.surfacesPromotedBy.size()) totals.surfacesPromotedBy[cause]++;
}

}

}
