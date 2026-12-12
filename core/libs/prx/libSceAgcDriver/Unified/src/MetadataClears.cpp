#include "prx/libSceAgcDriver/Unified/include/MetadataClears.hpp"
#include "prx/libSceAgcDriver/Execution/include/GuestMemory.hpp"
#include "prx/libSceAgcDriver/Graphics/include/DccMetadata.hpp"
#include "prx/libSceAgcDriver/Graphics/include/Recorder.hpp"
#include "prx/libSceAgcDriver/Graphics/include/Resources.hpp"
#include "prx/libSceAgcDriver/Graphics/include/TextureDetiler.hpp"
#include "prx/libSceAgcDriver/Graphics/include/TextureFormat.hpp"
#include "prx/libSceAgcDriver/Unified/include/RouteMemory.hpp"
#include "prx/libSceAgcDriver/Unified/include/VulkanImages.hpp"
#include "prx/libSceAgcDriver/Unified/shaders/DccClear_spv.h"
#include "prx/libSceAgcDriver/Unified/shaders/DccClearVolume_spv.h"
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <string_view>
#include <utility>

namespace AgcDriver::Unified::Images {

namespace {

constexpr std::uint32_t GroupSize = 64;
constexpr std::uint32_t MaxGroups = 65535;
constexpr std::uint32_t SetsPerPool = 64;
constexpr std::uint32_t ResultSlots = 512;

struct Push {
    std::uint32_t base = 0;
    std::uint32_t count = 0;
    std::uint32_t width = 0;
    std::uint32_t height = 0;
    std::uint32_t mode = 0;
    std::uint32_t slices = 1;
    std::uint32_t overExpanded = 0;
    std::uint32_t reserved = 0;
    std::uint32_t patterns[5][4]{};
};

bool keepsEarlyWrites() {
    static const bool on = [] {
        const char* value = std::getenv("APS5_RECODE_METADATA_EARLY_WRITES");
        return value == nullptr || std::strcmp(value, "0") != 0;
    }();
    return on;
}

constexpr std::size_t EarlyWrites = 256;

bool sliceClears() {
    static const bool on = std::getenv("APS5_RECODE_NO_SLICE_CLEARS") == nullptr;
    return on;
}

}

struct MetadataClears::PoolCache {
    VkDevice device = VK_NULL_HANDLE;
    PFN_vkDestroyDescriptorPool destroyPool = nullptr;
    PFN_vkResetDescriptorPool resetPool = nullptr;
    std::mutex mutex;
    std::vector<VkDescriptorPool> freePools;
    bool alive = true;

    ~PoolCache() {
        for (const auto handle : freePools) {
            if (handle != VK_NULL_HANDLE) destroyPool(device, handle, nullptr);
        }
    }

    void Close() {
        std::vector<VkDescriptorPool> leftover;
        {
            std::lock_guard lock(mutex);
            alive = false;
            leftover = std::move(freePools);
        }
        for (const auto handle : leftover) {
            if (handle != VK_NULL_HANDLE) destroyPool(device, handle, nullptr);
        }
    }

    VkDescriptorPool Take() {
        std::lock_guard lock(mutex);
        if (freePools.empty()) return VK_NULL_HANDLE;
        const auto handle = freePools.back();
        freePools.pop_back();
        return handle;
    }

    void Recycle(VkDescriptorPool handle) {
        if (handle == VK_NULL_HANDLE) return;
        {
            std::lock_guard lock(mutex);
            if (alive && freePools.size() < 16u) {
                if (resetPool(device, handle, 0u) == VK_SUCCESS) {
                    freePools.push_back(handle);
                    return;
                }
            }
        }
        destroyPool(device, handle, nullptr);
    }

    struct Holder {
        std::shared_ptr<PoolCache> cache;
        VkDescriptorPool pool = VK_NULL_HANDLE;

        ~Holder() {
            if (cache != nullptr) cache->Recycle(pool);
        }
    };
};

namespace {

VkPipelineStageFlags shaderConsumers(const Graphics::Context& context) {
    VkPipelineStageFlags stages = VK_PIPELINE_STAGE_VERTEX_SHADER_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT;
    if (context.tessellationShader) stages |= VK_PIPELINE_STAGE_TESSELLATION_CONTROL_SHADER_BIT | VK_PIPELINE_STAGE_TESSELLATION_EVALUATION_SHADER_BIT;
    return stages;
}

void groups(std::uint64_t invocations, std::uint32_t& x, std::uint32_t& y) {
    const auto total = std::max<std::uint64_t>((invocations + GroupSize - 1u) / GroupSize, 1u);
    x = static_cast<std::uint32_t>(std::min<std::uint64_t>(total, MaxGroups));
    y = static_cast<std::uint32_t>((total + x - 1u) / x);
}

std::string notResident(const char* what, std::uint64_t address, std::uint64_t bytes) {
    std::uint64_t committed = 0;
    for (const auto& [begin, end] : GuestMemory::CommittedRanges(address, static_cast<std::size_t>(bytes))) committed += end - begin;
    char text[160];
    std::snprintf(text, sizeof(text), "%s memory not resident (0x%llx+0x%llx, 0x%llx bytes committed)", what, static_cast<unsigned long long>(address), static_cast<unsigned long long>(bytes), static_cast<unsigned long long>(committed));
    return text;
}

bool pack(std::span<const std::byte> bytes, std::uint32_t (&pattern)[4]) {
    if (bytes.size() > 16u) return false;
    std::memset(pattern, 0, sizeof(pattern));
    std::memcpy(pattern, bytes.data(), bytes.size());
    return true;
}

}

bool MetadataClearsOn() {
    static const bool on = [] {
        const char* value = std::getenv("APS5_RECODE_METADATA_CLEARS");
        return value == nullptr || std::string_view(value) != "0";
    }();
    return on;
}

MetadataClears::MetadataClears(const Graphics::Context& context) : context(context), detiler(std::make_unique<Graphics::TextureDetiler>(context)) {
    poolCache = std::make_shared<PoolCache>();
    poolCache->device = context.device;
    poolCache->destroyPool = context.Function<PFN_vkDestroyDescriptorPool>("vkDestroyDescriptorPool");
    poolCache->resetPool = context.Function<PFN_vkResetDescriptorPool>("vkResetDescriptorPool");
}

MetadataClears::~MetadataClears() {
    if (poolCache != nullptr) poolCache->Close();
    resultRing.reset();
    if (pipeline != VK_NULL_HANDLE) context.Function<PFN_vkDestroyPipeline>("vkDestroyPipeline")(context.device, pipeline, nullptr);
    if (volumePipeline != VK_NULL_HANDLE) context.Function<PFN_vkDestroyPipeline>("vkDestroyPipeline")(context.device, volumePipeline, nullptr);
    if (pipelineLayout != VK_NULL_HANDLE) context.Function<PFN_vkDestroyPipelineLayout>("vkDestroyPipelineLayout")(context.device, pipelineLayout, nullptr);
    if (setLayout != VK_NULL_HANDLE) context.Function<PFN_vkDestroyDescriptorSetLayout>("vkDestroyDescriptorSetLayout")(context.device, setLayout, nullptr);
}

namespace {

bool dropsStaleTargets() {
    static const bool on = std::getenv("APS5_RECODE_METADATA_KEEP_STALE_TARGETS") == nullptr;
    return on;
}

}

void MetadataClears::Forget(std::uint64_t target) {
    if (!dropsStaleTargets()) return;
    std::lock_guard lock(mutex);
    forgetLocked(target);
}

void MetadataClears::forgetLocked(std::uint64_t address) {
    const auto found = targets.find(address);
    if (found == targets.end()) return;
    auto& target = found->second;
    if (target.dcc != 0u) {
        spans.erase({target.dcc, address * 2u});
        flatSpansDirty = true;
    }
    if (target.cmask != 0u) {
        spans.erase({target.cmask, address * 2u + 1u});
        flatSpansDirty = true;
    }
    setPending(address, target, false, false);
    flatSpansDirty = true;
    targets.erase(found);
    rebuildSpanFilterLocked();
}

bool MetadataClears::detachOthersLocked(std::uint64_t owner, std::uint64_t begin, std::uint64_t bytes) {
    if (begin == 0u || bytes == 0u) return false;
    std::vector<std::pair<std::uint64_t, std::uint64_t>> stale;
    const auto from = begin > longestSpan ? begin - longestSpan : 0u;
    for (auto span = spans.lower_bound({from, 0u}); span != spans.end() && span->first.first < begin + bytes; ++span) {
        if (span->second > begin && span->first.second / 2u != owner) stale.push_back(span->first);
    }
    for (const auto& key : stale) {
        spans.erase(key);
        flatSpansDirty = true;
        const auto found = targets.find(key.second / 2u);
        if (found == targets.end()) continue;
        auto& other = found->second;
        if ((key.second & 1u) != 0u) {
            other.cmask = 0u;
            other.cmaskBytes = 0u;
            setPending(found->first, other, other.dccPending, false);
        } else {
            other.dcc = 0u;
            other.dccKeys = 0u;
            setPending(found->first, other, false, other.cmaskPending);
        }
        if (other.dcc == 0u && other.cmask == 0u) targets.erase(found);
    }
    return !stale.empty();
}

void MetadataClears::NoteTarget(const Graphics::ColorTarget& color) {
    if (color.dccAddress == 0u && (color.cmaskAddress == 0u || !color.cmaskFastClear)) {
        Forget(color.address);
        return;
    }
    const auto dccKeys = color.dccAddress != 0u ? Graphics::DccKeyBytes(color.bytes) : 0u;
    const auto cmask = color.cmaskFastClear ? color.cmaskAddress : 0u;
    const auto cmaskBytes = color.cmaskFastClear ? color.cmaskBytes : 0u;
    std::lock_guard lock(mutex);
    const auto consumeEarly = [&](Target& target) {
        if (!keepsEarlyWrites() || earlyWrites.empty()) {
            target.checkedEarlySerial = earlyWriteSerial;
            return;
        }
        const auto covered = [&](std::uint64_t begin, std::uint64_t bytes) {
            return begin != 0u && bytes != 0u && std::ranges::any_of(earlyWrites, [&](const auto& write) { return write.first < begin + bytes && begin < write.second; });
        };
        if (!target.dccPending && covered(target.dcc, target.dccKeys)) {
            setPending(color.address, target, true, target.cmaskPending);
            counts.pendingDcc++;
            counts.earlyWrites++;
        }
        if (!target.cmaskPending && covered(target.cmask, target.cmaskBytes)) {
            setPending(color.address, target, target.dccPending, true);
            counts.pendingCmask++;
            counts.earlyWrites++;
        }
        std::erase_if(earlyWrites, [&](const auto& write) {
            return (target.dcc != 0u && write.first < target.dcc + target.dccKeys && target.dcc < write.second) || (target.cmask != 0u && write.first < target.cmask + target.cmaskBytes && target.cmask < write.second);
        });
        earlyNext = std::min(earlyNext, earlyWrites.size());
        target.checkedEarlySerial = earlyWriteSerial;
    };
    if (const auto existing = targets.find(color.address); existing != targets.end()) {
        auto& current = existing->second;
        if (current.bytes == color.bytes && current.dcc == color.dccAddress && current.dccKeys == dccKeys && current.cmask == cmask && current.cmaskBytes == cmaskBytes) {
            current.format = color.format;
            current.elementBytes = color.elementBytes;
            current.alphaOnMsb = color.dccAlphaOnMsb;
            current.clearWords = color.clearWords;
            current.checkedEarlySerial = earlyWriteSerial;
            return;
        }
    }
    bool erasedSpan = false;
    if (dropsStaleTargets()) {
        if (detachOthersLocked(color.address, color.dccAddress, dccKeys)) erasedSpan = true;
        if (color.cmaskFastClear && detachOthersLocked(color.address, color.cmaskAddress, cmaskBytes)) erasedSpan = true;
    }
    auto& target = targets[color.address];
    if (target.dcc != 0u) {
        if (spans.erase({target.dcc, color.address * 2u}) != 0u) erasedSpan = true;
        flatSpansDirty = true;
    }
    if (target.cmask != 0u) {
        if (spans.erase({target.cmask, color.address * 2u + 1u}) != 0u) erasedSpan = true;
        flatSpansDirty = true;
    }
    if (target.bytes != color.bytes || target.dcc != color.dccAddress) setPending(color.address, target, false, target.cmaskPending);
    if (target.bytes != color.bytes || target.cmask != cmask) setPending(color.address, target, target.dccPending, false);
    target.bytes = color.bytes;
    target.dcc = color.dccAddress;
    target.dccKeys = dccKeys;
    target.cmask = cmask;
    target.cmaskBytes = cmaskBytes;
    target.format = color.format;
    target.elementBytes = color.elementBytes;
    target.alphaOnMsb = color.dccAlphaOnMsb;
    target.clearWords = color.clearWords;
    consumeEarly(target);
    if (target.dcc != 0u) {
        spans[{target.dcc, color.address * 2u}] = target.dcc + target.dccKeys;
        longestSpan = std::max(longestSpan, target.dccKeys);
        flatSpansDirty = true;
    }
    if (target.cmask != 0u) {
        spans[{target.cmask, color.address * 2u + 1u}] = target.cmask + target.cmaskBytes;
        longestSpan = std::max(longestSpan, target.cmaskBytes);
        flatSpansDirty = true;
    }
    if (erasedSpan) {
        rebuildSpanFilterLocked();
    } else {
        if (target.dcc != 0u && target.dccKeys != 0u) addSpanToFilterLocked(target.dcc, target.dcc + target.dccKeys);
        if (target.cmask != 0u && target.cmaskBytes != 0u) addSpanToFilterLocked(target.cmask, target.cmask + target.cmaskBytes);
    }
}

void MetadataClears::addSpanToFilterLocked(std::uint64_t begin, std::uint64_t end) {
    if (end <= begin) return;
    const auto firstPage = begin >> 16u;
    const auto lastPage = (end - 1u) >> 16u;
    if (lastPage - firstPage >= 256u) {
        for (auto& word : spanBloom) word.store(~std::uint64_t{0}, std::memory_order_release);
    } else {
        for (auto p = firstPage; p <= lastPage; ++p) {
            const auto bit = spanBloomBit(p);
            auto& word = spanBloom[bit >> 6u];
            word.store(word.load(std::memory_order_relaxed) | (std::uint64_t{1} << (bit & 63u)), std::memory_order_release);
        }
    }
    const auto curLo = spanMin.load(std::memory_order_relaxed);
    if (begin < curLo) spanMin.store(begin, std::memory_order_release);
    const auto curHi = spanMax.load(std::memory_order_relaxed);
    if (end > curHi) spanMax.store(end, std::memory_order_release);
}

void MetadataClears::rebuildSpanFilterLocked() {
    std::uint64_t lo = ~std::uint64_t{0};
    std::uint64_t hi = 0u;
    std::array<std::uint64_t, 4> bloom{};
    for (const auto& [key, spanEnd] : spans) {
        lo = std::min(lo, key.first);
        hi = std::max(hi, spanEnd);
        const auto firstPage = key.first >> 16u;
        const auto lastPage = (spanEnd - 1u) >> 16u;
        if (lastPage - firstPage >= 256u) {
            bloom.fill(~std::uint64_t{0});
        } else {
            for (auto p = firstPage; p <= lastPage; ++p) {
                const auto bit = spanBloomBit(p);
                bloom[bit >> 6u] |= std::uint64_t{1} << (bit & 63u);
            }
        }
    }
    for (std::size_t word = 0; word < bloom.size(); ++word) spanBloom[word].store(bloom[word], std::memory_order_release);
    spanMin.store(lo, std::memory_order_release);
    spanMax.store(hi, std::memory_order_release);
}

bool MetadataClears::mayOverlapSpans(std::uint64_t address, std::uint64_t size) const noexcept {
    const auto hi = spanMax.load(std::memory_order_acquire);
    if (hi == 0u || address >= hi) return false;
    const auto end = address <= std::numeric_limits<std::uint64_t>::max() - size ? address + size : std::numeric_limits<std::uint64_t>::max();
    const auto lo = spanMin.load(std::memory_order_acquire);
    if (end <= lo) return false;
    const auto firstPage = address >> 16u;
    const auto lastPage = (end - 1u) >> 16u;
    if (lastPage - firstPage >= 64u) return true;
    for (auto p = firstPage; p <= lastPage; ++p) {
        const auto bit = spanBloomBit(p);
        if ((spanBloom[bit >> 6u].load(std::memory_order_acquire) & (std::uint64_t{1} << (bit & 63u))) != 0u) return true;
    }
    return false;
}

void MetadataClears::NoteWrite(std::uint64_t address, std::uint64_t size) {
    if (size == 0u) return;
    const bool plausibleEarly = keepsEarlyWrites() && (address & 255u) == 0u && size >= 256u && size <= (8ull << 20u);
    if (!plausibleEarly && !mayOverlapSpans(address, size)) return;
    std::lock_guard lock(mutex);
    noteWriteLocked(address, size);
}

void MetadataClears::NoteWrites(std::span<const std::pair<std::uint64_t, std::uint64_t>> ranges) {
    if (ranges.empty()) return;
    const bool trackEarly = keepsEarlyWrites();
    bool anyWork = false;
    for (const auto& [address, size] : ranges) {
        if (size == 0u) continue;
        if (mayOverlapSpans(address, size) || (trackEarly && (address & 255u) == 0u && size >= 256u && size <= (8ull << 20u))) {
            anyWork = true;
            break;
        }
    }
    if (!anyWork) return;
    std::lock_guard lock(mutex);
    for (const auto& [address, size] : ranges) {
        if (size != 0u) noteWriteLocked(address, size);
    }
}

void MetadataClears::noteWriteLocked(std::uint64_t address, std::uint64_t size) {
    static const bool scans = std::getenv("APS5_RECODE_METADATA_WRITE_SCAN") != nullptr;
    if (!scans) {
        if (flatSpansDirty) {
            flatSpans.clear();
            flatSpans.reserve(spans.size());
            std::uint64_t maxEnd = 0u;
            for (const auto& [key, spanEnd] : spans) {
                const auto found = targets.find(key.second / 2u);
                if (found == targets.end()) continue;
                maxEnd = std::max(maxEnd, spanEnd);
                flatSpans.push_back({key.first, spanEnd, maxEnd, found->first, &found->second, (key.second & 1u) != 0u});
            }
            flatSpansDirty = false;
        }
        bool matched = false;
        const auto end = address <= std::numeric_limits<std::uint64_t>::max() - size ? address + size : std::numeric_limits<std::uint64_t>::max();
        if (!flatSpans.empty() && end > flatSpans.front().begin && address < flatSpans.back().prefixMaxEnd) {
            auto it = flatSpans.size() <= 32u
                ? flatSpans.begin()
                : std::upper_bound(flatSpans.begin(), flatSpans.end(), address, [](std::uint64_t value, const FlatSpan& span) { return value < span.prefixMaxEnd; });
            for (; it != flatSpans.end() && it->begin < end; ++it) {
                if (it->end <= address) continue;
                matched = true;
                auto& target = *it->target;
                if (it->isCmask) {
                    if (!target.cmaskPending) {
                        counts.pendingCmask++;
                        setPending(it->targetAddress, target, target.dccPending, true);
                    }
                } else {
                    if (!target.dccPending) {
                        counts.pendingDcc++;
                        setPending(it->targetAddress, target, true, target.cmaskPending);
                    }
                }
            }
        }
        if (!matched && keepsEarlyWrites() && (address & 255u) == 0u && size >= 256u && size <= (8ull << 20u)) {
            if (earlyWrites.size() < EarlyWrites) earlyWrites.emplace_back(address, address + size);
            else {
                earlyWrites[earlyNext % EarlyWrites] = {address, address + size};
                earlyNext = (earlyNext + 1u) % EarlyWrites;
            }
            ++earlyWriteSerial;
        }
        return;
    }
    for (auto& [at, target] : targets) {
        if (target.dcc != 0u && address < target.dcc + target.dccKeys && target.dcc < address + size) {
            if (!target.dccPending) counts.pendingDcc++;
            setPending(at, target, true, target.cmaskPending);
        }
        if (target.cmask != 0u && address < target.cmask + target.cmaskBytes && target.cmask < address + size) {
            if (!target.cmaskPending) counts.pendingCmask++;
            setPending(at, target, target.dccPending, true);
        }
    }
}

void MetadataClears::setPending(std::uint64_t address, Target& target, bool dcc, bool cmask) {
    const bool before = target.dccPending || target.cmaskPending;
    target.dccPending = dcc;
    target.cmaskPending = cmask;
    const bool after = dcc || cmask;
    if (!before && after) {
        pendingTargets.push_back(address);
        const auto bit = pendingBit(address);
        pendingMask[bit >> 6u].fetch_or(std::uint64_t{1} << (bit & 63u), std::memory_order_release);
        pendingCount.fetch_add(1u, std::memory_order_release);
    } else if (before && !after) {
        std::erase(pendingTargets, address);
        std::array<std::uint64_t, 16> mask{};
        for (const auto addr : pendingTargets) {
            const auto bit = pendingBit(addr);
            mask[bit >> 6u] |= std::uint64_t{1} << (bit & 63u);
        }
        for (std::size_t word = 0; word < mask.size(); ++word) pendingMask[word].store(mask[word], std::memory_order_release);
        pendingCount.fetch_sub(1u, std::memory_order_release);
    }
}

bool MetadataClears::Pending(std::uint64_t target, std::uint64_t bytes) const {
    const auto bit = pendingBit(target);
    if ((pendingMask[bit >> 6u].load(std::memory_order_acquire) & (std::uint64_t{1} << (bit & 63u))) == 0u) return false;
    std::lock_guard lock(mutex);
    const auto found = targets.find(target);
    return found != targets.end() && found->second.bytes == bytes && (found->second.dccPending || found->second.cmaskPending);
}

bool MetadataClears::Apply(Graphics::Recorder& recorder, std::uint64_t address, VulkanSurface& surface, std::string& reason) {
    Target target;
    {
        std::lock_guard lock(mutex);
        const auto found = targets.find(address);
        if (found == targets.end() || (!found->second.dccPending && !found->second.cmaskPending)) return false;
        target = found->second;
        setPending(address, found->second, false, false);
    }
    const bool slices = surface.Volume() || std::max(surface.Geometry().imageLayers, 1u) != 1u;
    if (surface.Compressed() || (slices && (target.cmaskPending || !sliceClears()))) {
        reason = surface.Compressed() ? "record is compressed" : target.cmaskPending ? "CMASK clear of a layered or volume record" : "record is layered or a volume";
        std::lock_guard lock(mutex);
        counts.refused++;
        return false;
    }
    bool applied = false;
    try {
        if (target.cmaskPending) applied = applyCmask(recorder, target, surface, reason) || applied;
        if (target.dccPending) applied = applyDcc(recorder, target, surface, reason) || applied;
    } catch (const std::exception& error) {
        reason = std::string("metadata clear: ") + error.what();
        applied = false;
    }
    if (!reason.empty()) {
        std::lock_guard lock(mutex);
        counts.refused++;
    }
    return applied;
}

bool MetadataClears::applyCmask(Graphics::Recorder& recorder, const Target& target, VulkanSurface& surface, std::string& reason) {
    RouteMemory::OwnedSpan span;
    if (!RouteMemory::ServeOwned(context, target.cmask, target.cmaskBytes, &span) || span.handle == 0u || target.cmask < span.origin) {
        reason = notResident("CMASK", target.cmask, target.cmaskBytes);
        return false;
    }
    const auto serial = recorder.OpenBatchSerial();
    if (serial != batch) {
        detiler->BeginBatch();
        batch = serial;
    }
    const auto commands = recorder.Commands();
    surface.EnsureGeneral(commands);
    const auto& resource = surface.Resource();
    const auto elementBytes = Graphics::BytesPerElement(resource.format);
    detiler->DispatchCmaskClear(commands, reinterpret_cast<VkBuffer>(static_cast<std::uintptr_t>(span.handle)), target.cmask - span.origin, target.cmaskBytes, surface.StorageView(0u, 0u, elementBytes), resource.width, resource.height, elementBytes, target.clearWords, true);
    expand(recorder, reinterpret_cast<VkBuffer>(static_cast<std::uintptr_t>(span.handle)), target.cmask, target.cmask - span.origin, target.cmaskBytes);
    std::lock_guard lock(mutex);
    counts.cmaskApplied++;
    return true;
}

void MetadataClears::expand(Graphics::Recorder& recorder, VkBuffer buffer, std::uint64_t address, std::uint64_t offset, std::uint64_t bytes) {
    static const bool on = [] {
        const char* value = std::getenv("APS5_RECODE_METADATA_EXPAND");
        return value == nullptr || std::string_view(value) != "0";
    }();
    const auto whole = bytes & ~std::uint64_t{3u};
    if (!on || whole == 0u || (offset & 3u) != 0u) return;
    const auto commands = recorder.Commands();
    Graphics::RecordMemoryBarrier(context, commands, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_TRANSFER_WRITE_BIT);
    context.Resolved(&Graphics::DeviceFunctions::cmdFillBuffer, "vkCmdFillBuffer")(commands, buffer, offset, whole, 0xffffffffu);
    Graphics::RecordMemoryBarrier(context, commands, VK_PIPELINE_STAGE_TRANSFER_BIT, shaderConsumers(context), VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT);
    std::lock_guard lock(mutex);
    expanded.emplace_back(address, whole);
    counts.expanded++;
}

std::vector<std::pair<std::uint64_t, std::uint64_t>> MetadataClears::TakeExpanded() {
    std::lock_guard lock(mutex);
    return std::exchange(expanded, {});
}

void MetadataClears::createPipeline() {
    std::array<VkDescriptorSetLayoutBinding, 3> bindings{};
    for (std::uint32_t index = 0; index < bindings.size(); ++index) {
        bindings[index].binding = index;
        bindings[index].descriptorType = index == 2 ? VK_DESCRIPTOR_TYPE_STORAGE_IMAGE : VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
        bindings[index].descriptorCount = 1;
        bindings[index].stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
    }
    VkDescriptorSetLayoutCreateInfo layoutInfo{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
    layoutInfo.bindingCount = static_cast<std::uint32_t>(bindings.size());
    layoutInfo.pBindings = bindings.data();
    Graphics::Check(context.Function<PFN_vkCreateDescriptorSetLayout>("vkCreateDescriptorSetLayout")(context.device, &layoutInfo, nullptr, &setLayout), "vkCreateDescriptorSetLayout recode DCC clear");
    const VkPushConstantRange pushRange{VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(Push)};
    VkPipelineLayoutCreateInfo pipelineLayoutInfo{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
    pipelineLayoutInfo.setLayoutCount = 1;
    pipelineLayoutInfo.pSetLayouts = &setLayout;
    pipelineLayoutInfo.pushConstantRangeCount = 1;
    pipelineLayoutInfo.pPushConstantRanges = &pushRange;
    Graphics::Check(context.Function<PFN_vkCreatePipelineLayout>("vkCreatePipelineLayout")(context.device, &pipelineLayoutInfo, nullptr, &pipelineLayout), "vkCreatePipelineLayout recode DCC clear");
    const auto build = [&](const std::uint32_t* words, std::size_t bytes, VkPipeline& made) {
        const auto module = Graphics::CreateShaderModule(context, words, bytes, "vkCreateShaderModule recode DCC clear");
        VkComputePipelineCreateInfo pipelineInfo{VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
        pipelineInfo.stage = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO};
        pipelineInfo.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
        pipelineInfo.stage.module = module;
        pipelineInfo.stage.pName = "main";
        pipelineInfo.layout = pipelineLayout;
        VkResult created;
        {
            auto pipelineCacheLock = context.LockPipelineCacheForUse();
            created = context.Function<PFN_vkCreateComputePipelines>("vkCreateComputePipelines")(context.device, context.pipelineCache, 1, &pipelineInfo, nullptr, &made);
        }
        context.Function<PFN_vkDestroyShaderModule>("vkDestroyShaderModule")(context.device, module, nullptr);
        Graphics::Check(created, "vkCreateComputePipelines recode DCC clear");
    };
    build(DCC_CLEAR_SPV, sizeof(DCC_CLEAR_SPV), pipeline);
    build(DCC_CLEAR_VOLUME_SPV, sizeof(DCC_CLEAR_VOLUME_SPV), volumePipeline);
}

bool MetadataClears::applyDcc(Graphics::Recorder& recorder, const Target& target, VulkanSurface& surface, std::string& reason) {
    const auto& resource = surface.Resource();
    const auto elementBytes = Graphics::BytesPerElement(resource.format);
    if (elementBytes == 0u || elementBytes > 16u || target.dccKeys == 0u) {
        reason = "DCC clear of this element size";
        return false;
    }
    Push push;
    const Graphics::DccKeys codes[4] = {Graphics::DccKeys::Clear0000, Graphics::DccKeys::Clear0001, Graphics::DccKeys::Clear1110, Graphics::DccKeys::Clear1111};
    std::array<std::byte, 16> texel{};
    for (std::size_t slot = 0; slot < 4u; ++slot) {
        if (!Graphics::FillDccClear(target.format, codes[slot], target.alphaOnMsb, std::span(texel.data(), elementBytes)) || !pack(std::span(texel.data(), elementBytes), push.patterns[slot])) {
            reason = "DCC clear of this format";
            return false;
        }
    }
    std::memcpy(texel.data(), target.clearWords.data(), std::min<std::size_t>(sizeof(target.clearWords), elementBytes));
    static_cast<void>(pack(std::span(texel.data(), std::min<std::size_t>(elementBytes, sizeof(target.clearWords))), push.patterns[4]));
    RouteMemory::OwnedSpan span;
    if (!RouteMemory::ServeOwned(context, target.dcc, target.dccKeys, &span) || span.handle == 0u || target.dcc < span.origin) {
        reason = notResident("DCC", target.dcc, target.dccKeys);
        return false;
    }
    if (pipeline == VK_NULL_HANDLE) createPipeline();
    const auto commands = recorder.Commands();
    surface.EnsureGeneral(commands);
    const auto serial = recorder.OpenBatchSerial();
    if (pool == VK_NULL_HANDLE || poolBatch != serial) {
        auto holder = std::make_shared<PoolCache::Holder>();
        holder->cache = poolCache;
        holder->pool = poolCache->Take();
        if (holder->pool == VK_NULL_HANDLE) {
            const std::array<VkDescriptorPoolSize, 2> sizes{{{VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, SetsPerPool * 2u}, {VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, SetsPerPool}}};
            VkDescriptorPoolCreateInfo poolInfo{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
            poolInfo.maxSets = SetsPerPool;
            poolInfo.poolSizeCount = static_cast<std::uint32_t>(sizes.size());
            poolInfo.pPoolSizes = sizes.data();
            Graphics::Check(context.Function<PFN_vkCreateDescriptorPool>("vkCreateDescriptorPool")(context.device, &poolInfo, nullptr, &holder->pool), "vkCreateDescriptorPool recode DCC clear");
        }
        pool = holder->pool;
        poolBatch = serial;
        recorder.Keep(std::static_pointer_cast<void>(holder));
    }
    VkDescriptorSetAllocateInfo allocate{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
    allocate.descriptorPool = pool;
    allocate.descriptorSetCount = 1;
    allocate.pSetLayouts = &setLayout;
    VkDescriptorSet set = VK_NULL_HANDLE;
    if (context.Function<PFN_vkAllocateDescriptorSets>("vkAllocateDescriptorSets")(context.device, &allocate, &set) != VK_SUCCESS) {
        pool = VK_NULL_HANDLE;
        reason = "DCC clear descriptor pool full";
        return false;
    }
    constexpr VkDeviceSize ResultBytes = (4u + 8u + 256u + 2u) * 4u;
    const auto alignment = std::max<VkDeviceSize>(context.limits.minStorageBufferOffsetAlignment, 4);
    if (resultRing == nullptr) {
        resultStride = (ResultBytes + alignment - 1u) & ~(alignment - 1u);
        resultRing = std::make_shared<Graphics::Buffer>(context, resultStride * ResultSlots, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT);
    }
    const auto resultOffset = static_cast<VkDeviceSize>(nextResultSlot % ResultSlots) * resultStride;
    nextResultSlot++;
    const auto buffer = reinterpret_cast<VkBuffer>(static_cast<std::uintptr_t>(span.handle));
    const auto offset = target.dcc - span.origin;
    const auto descriptorOffset = offset - offset % alignment;
    const auto base = offset - descriptorOffset;
    const VkDescriptorBufferInfo keyInfo{buffer, descriptorOffset, (base + target.dccKeys + 3u) & ~std::uint64_t{3u}};
    const VkDescriptorBufferInfo resultInfo{resultRing->Handle(), resultOffset, ResultBytes};
    const VkDescriptorImageInfo imageInfo{VK_NULL_HANDLE, surface.SlicesStorageView(0u, elementBytes), VK_IMAGE_LAYOUT_GENERAL};
    std::array<VkWriteDescriptorSet, 3> writes{};
    for (std::uint32_t index = 0; index < writes.size(); ++index) {
        writes[index].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
        writes[index].dstSet = set;
        writes[index].dstBinding = index;
        writes[index].descriptorCount = 1;
        writes[index].descriptorType = index == 2 ? VK_DESCRIPTOR_TYPE_STORAGE_IMAGE : VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
    }
    writes[0].pBufferInfo = &keyInfo;
    writes[1].pBufferInfo = &resultInfo;
    writes[2].pImageInfo = &imageInfo;
    context.Resolved(&Graphics::DeviceFunctions::updateDescriptorSets, "vkUpdateDescriptorSets")(context.device, static_cast<std::uint32_t>(writes.size()), writes.data(), 0, nullptr);
    static const bool overExpanded = std::getenv("APS5_RECODE_DCC_CLEAR_OVER_EXPANDED") != nullptr;
    const bool diag = Images::WatchesRecords();
    const VkDeviceSize clearBytes = (diag || overExpanded) ? ResultBytes : 16u;
    context.Resolved(&Graphics::DeviceFunctions::cmdFillBuffer, "vkCmdFillBuffer")(commands, resultRing->Handle(), resultOffset, clearBytes, 0u);
    Graphics::RecordMemoryBarrier(context, commands, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT | VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT);
    context.BindComputePipeline(commands, surface.Volume() ? volumePipeline : pipeline);
    context.Resolved(&Graphics::DeviceFunctions::cmdBindDescriptorSets, "vkCmdBindDescriptorSets")(commands, VK_PIPELINE_BIND_POINT_COMPUTE, pipelineLayout, 0, 1, &set, 0, nullptr);
    push.base = static_cast<std::uint32_t>(base);
    push.count = static_cast<std::uint32_t>(target.dccKeys);
    push.width = resource.width;
    push.height = resource.height;
    push.slices = surface.Slices(0u);
    std::uint32_t x = 0;
    std::uint32_t y = 0;
    push.mode = 0u;
    push.overExpanded = overExpanded ? 1u : 0u;
    push.reserved = diag ? 1u : 0u;
    context.Resolved(&Graphics::DeviceFunctions::cmdPushConstants, "vkCmdPushConstants")(commands, pipelineLayout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(push), &push);
    groups((target.dccKeys + 3u) / 4u, x, y);
    context.Resolved(&Graphics::DeviceFunctions::cmdDispatch, "vkCmdDispatch")(commands, x, y, 1);
    Graphics::RecordMemoryBarrier(context, commands, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT);
    push.mode = 1u;
    context.Resolved(&Graphics::DeviceFunctions::cmdPushConstants, "vkCmdPushConstants")(commands, pipelineLayout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(push), &push);
    context.Resolved(&Graphics::DeviceFunctions::cmdDispatch, "vkCmdDispatch")(commands, (resource.width + 63u) / 64u, std::max(resource.height, 1u), std::max(push.slices, 1u));
    Graphics::RecordMemoryBarrier(context, commands, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, shaderConsumers(context), VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT);
    expand(recorder, buffer, target.dcc, offset, target.dccKeys);
    recorder.Keep(std::static_pointer_cast<void>(resultRing));
    recorder.OnComplete([result = resultRing, resultOffset, diag, mixed = mixedKeys, dcc = target.dcc, keys = target.dccKeys, width = resource.width, height = resource.height, format = target.format, elementBytes, volume = surface.Volume()] {
        std::uint32_t mixedFlag = 0u;
        std::memcpy(&mixedFlag, result->Bytes().data() + resultOffset, sizeof(mixedFlag));
        if (mixedFlag == 0u) return;
        mixed->fetch_add(1, std::memory_order_relaxed);
        static std::atomic<std::uint32_t> lines{0};
        if (!diag || volume || lines.fetch_add(1, std::memory_order_relaxed) >= 2000u) return;
        std::array<std::uint32_t, 4u + 8u + 256u> state{};
        std::memcpy(state.data(), result->Bytes().data() + resultOffset, sizeof(state));
        std::string phases;
        for (std::size_t phase = 0; phase < 8u; ++phase) phases += " " + std::to_string(state[4u + phase]);
        std::string codes;
        for (std::size_t code = 0; code < 256u; ++code) {
            if (state[12u + code] == 0u) continue;
            char text[32];
            std::snprintf(text, sizeof(text), " %02zx:%u", code, state[12u + code]);
            codes += text;
        }
        std::fprintf(stderr, "[recode-metadata] mixed DCC keys at 0x%llx: %llu keys for %ux%u format %d (%u bytes per element), %u differ from the first, first at %llu, last at %u; differing by index mod 8:%s; codes:%s\n", static_cast<unsigned long long>(dcc), static_cast<unsigned long long>(keys), width, height, static_cast<int>(format), elementBytes, state[3], static_cast<unsigned long long>(keys - state[1]), state[2], phases.c_str(), codes.c_str());
    });
    std::lock_guard lock(mutex);
    counts.dccApplied++;
    return true;
}

MetadataCounts MetadataClears::TakeCounts() {
    std::lock_guard lock(mutex);
    auto taken = counts;
    taken.dccMixed = mixedKeys->exchange(0, std::memory_order_relaxed);
    counts = {};
    return taken;
}

}
