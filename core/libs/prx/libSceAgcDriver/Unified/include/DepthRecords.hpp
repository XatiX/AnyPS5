#pragma once

#include "prx/libSceAgcDriver/Graphics/include/Context.hpp"
#include "prx/libSceAgcDriver/Graphics/include/State.hpp"
#include "prx/libSceAgcDriver/Unified/include/ImagePool.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdint>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <span>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

namespace AgcDriver::Unified::Images {

struct DepthKey {
    std::uint64_t address = 0;
    std::uint64_t stencilAddress = 0;
    std::uint64_t htileAddress = 0;
    std::uint32_t width = 0;
    std::uint32_t height = 0;
    VkFormat format = VK_FORMAT_UNDEFINED;
    std::uint32_t slice = 0;
    std::uint32_t samples = 1;

    bool operator<(const DepthKey& other) const {
        return std::tie(address, stencilAddress, htileAddress, width, height, format, slice, samples) < std::tie(other.address, other.stencilAddress, other.htileAddress, other.width, other.height, other.format, other.slice, other.samples);
    }
};

[[nodiscard]] constexpr std::uint64_t HtileBlockBytes(std::uint32_t width, std::uint32_t height) {
    return static_cast<std::uint64_t>((width + 1023u) / 1024u) * ((height + 511u) / 512u) * 32768u;
}

[[nodiscard]] bool DepthOptimalLayoutEnabled();

void NoteReadyDepth(const DepthKey& key);

class DrawnPlanes {
public:
    void Mark(VkImageAspectFlags planes) { held.fetch_or(planes, std::memory_order_relaxed); }
    [[nodiscard]] VkImageAspectFlags Held(VkImageAspectFlags planes) const { return held.load(std::memory_order_relaxed) & planes; }
    [[nodiscard]] VkImageAspectFlags Take(VkImageAspectFlags planes) { return held.fetch_and(~planes, std::memory_order_relaxed) & planes; }

private:
    std::atomic<VkImageAspectFlags> held{0};
};

class DepthRecord {
public:
    DepthRecord(const Graphics::Context& context, const DepthKey& key);
    ~DepthRecord();
    DepthRecord(const DepthRecord&) = delete;
    DepthRecord& operator=(const DepthRecord&) = delete;

    [[nodiscard]] const DepthKey& Key() const { return key; }
    [[nodiscard]] VkImage Image() const { return image; }
    [[nodiscard]] VkImageView View() const { return view; }
    [[nodiscard]] bool Initialized() const { return initialized; }
    void Initialize(VkCommandBuffer commands, float clearDepth, std::uint8_t clearStencil);
    void SetPendingClear(float clearDepth, std::uint8_t clearStencil) {
        pendingPriorUse = pendingPriorUse || initialized || reusedImage;
        pendingClear = true;
        pendingClearDepth = clearDepth;
        pendingClearStencil = clearStencil;
        SetInitialized();
        writtenAspects.store(0u, std::memory_order_release);
        drawSerial.fetch_add(1u, std::memory_order_acq_rel);
    }
    [[nodiscard]] bool PendingClear() const { return pendingClear; }
    bool TakePendingClear(float& depthOut, std::uint8_t& stencilOut) {
        if (!pendingClear) return false;
        pendingClear = false;
        depthOut = pendingClearDepth;
        stencilOut = pendingClearStencil;
        return true;
    }
    void TransitionForAttachmentClear(VkCommandBuffer commands, VkImageLayout targetLayout = VK_IMAGE_LAYOUT_UNDEFINED);
    void FlushPendingClear(VkCommandBuffer commands);
    [[nodiscard]] VkImageLayout CurrentLayout() const { return currentLayout; }
    void SetLayout(VkImageLayout layout) { currentLayout = layout; }
    void EnsureLayout(VkCommandBuffer commands, VkImageLayout target);
    [[nodiscard]] VkImageView SampledView(bool stencil);
    [[nodiscard]] VkImageView SampledArrayView();
    [[nodiscard]] std::uint64_t DrawSerial() const { return drawSerial.load(std::memory_order_acquire); }
    [[nodiscard]] VkImageAspectFlags Aspects() const { return aspects; }
    void SetTiling(std::uint32_t swizzleMode, std::uint32_t xorBits) {
        swizzle = swizzleMode;
        pipeBankXor = xorBits;
    }
    [[nodiscard]] std::uint32_t Swizzle() const { return swizzle; }
    [[nodiscard]] std::uint32_t PipeBankXor() const { return pipeBankXor; }
    void MarkDrawn() { MarkDrawn(aspects); }
    void MarkDrawn(VkImageAspectFlags planes) {
        drawn.Mark(planes & aspects);
        drawSerial.fetch_add(1u, std::memory_order_acq_rel);
    }
    [[nodiscard]] bool Drawn() const { return drawn.Held(aspects) != 0u; }
    [[nodiscard]] VkImageAspectFlags DrawnIn(VkImageAspectFlags planes) const { return drawn.Held(planes & aspects); }
    [[nodiscard]] VkImageAspectFlags TakeDrawn() { return drawn.Take(aspects); }
    [[nodiscard]] VkImageAspectFlags TakeDrawnIn(VkImageAspectFlags planes) { return drawn.Take(planes & aspects); }
    [[nodiscard]] bool ReusedImage() const { return reusedImage; }
    [[nodiscard]] bool TakeReusedImage() { return std::exchange(reusedImage, false); }
    void SetInitialized() {
        if (!std::exchange(initialized, true)) NoteReadyDepth(key);
    }
    void NoteHtileWrite() { htileWritten.store(true, std::memory_order_release); }
    [[nodiscard]] bool TakeHtileWrite() { return htileWritten.exchange(false, std::memory_order_acq_rel); }
    void NoteGpuHtileWrite() { htileGpuWritten.store(true, std::memory_order_release); }
    [[nodiscard]] bool TakeGpuHtileWrite() { return htileGpuWritten.exchange(false, std::memory_order_acq_rel); }
    void NotePlaneWrites(VkImageAspectFlags mask) { writtenAspects.fetch_or(mask & aspects, std::memory_order_release); }
    void NotePlaneWrite() { NotePlaneWrites(aspects); }
    [[nodiscard]] VkImageAspectFlags TakePlaneWrites() { return writtenAspects.exchange(0u, std::memory_order_acq_rel); }
    [[nodiscard]] bool TakePlaneWrite() { return TakePlaneWrites() != 0u; }
    [[nodiscard]] bool HasPendingUpdates() const {
        return !initialized || htileWritten.load(std::memory_order_acquire) || htileGpuWritten.load(std::memory_order_acquire) || writtenAspects.load(std::memory_order_acquire) != 0u || htileSaysCleared;
    }
    void BlockExpand() { expandBlocked = true; }
    [[nodiscard]] bool CanExpand() const {
        return key.samples == 1u && !expandBlocked && !Retired() && predecessors.empty() && !htileSaysCleared &&
               !htileWritten.load(std::memory_order_acquire) && !htileGpuWritten.load(std::memory_order_acquire);
    }
    void SetHtileSaysCleared(bool cleared) { htileSaysCleared = cleared; }
    [[nodiscard]] bool HtileSaysCleared() const { return htileSaysCleared; }
    [[nodiscard]] std::uint64_t PlaneBytes() const;
    [[nodiscard]] std::uint64_t StencilBytes() const;
    [[nodiscard]] std::uint64_t HtileBytes() const { return HtileBlockBytes(key.width, key.height); }
    void SetPredecessors(std::vector<std::shared_ptr<DepthRecord>> records) { predecessors = std::move(records); }
    [[nodiscard]] std::vector<std::shared_ptr<DepthRecord>> TakePredecessors() { return std::exchange(predecessors, {}); }
    void MarkRetired() { retired.store(true, std::memory_order_release); }
    [[nodiscard]] bool Retired() const { return retired.load(std::memory_order_acquire); }
    [[nodiscard]] std::shared_ptr<void> HtileFramebuffer(VkRenderPass renderPass) const {
        return htileRenderPass == renderPass ? htileFramebuffer : nullptr;
    }
    void SetHtileFramebuffer(VkRenderPass renderPass, std::shared_ptr<void> framebuffer) {
        htileRenderPass = renderPass;
        htileFramebuffer = std::move(framebuffer);
    }

private:
    bool expandBlocked = false;
    std::vector<std::shared_ptr<DepthRecord>> predecessors;
    VkDevice device = VK_NULL_HANDLE;
    PFN_vkCreateImageView createView = nullptr;
    PFN_vkDestroyImageView destroyView = nullptr;
    PFN_vkDestroyImage destroyImage = nullptr;
    PFN_vkFreeMemory freeMemory = nullptr;
    PFN_vkCmdPipelineBarrier pipelineBarrier = nullptr;
    PFN_vkCmdClearDepthStencilImage clearImage = nullptr;
    DepthKey key;
    VkImage image = VK_NULL_HANDLE;
    VkDeviceMemory memory = VK_NULL_HANDLE;
    std::shared_ptr<ImagePool> pool;
    PooledMemory pooled;
    VkDeviceSize allocatedBytes = 0;
    VkImageView view = VK_NULL_HANDLE;
    VkImageView depthView = VK_NULL_HANDLE;
    VkImageView stencilView = VK_NULL_HANDLE;
    VkImageView arrayView = VK_NULL_HANDLE;
    VkImageAspectFlags aspects = 0;
    VkImageLayout currentLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    bool initialized = false;
    bool reusedImage = false;
    bool pendingClear = false;
    bool pendingPriorUse = false;
    float pendingClearDepth = 1.0f;
    std::uint8_t pendingClearStencil = 0;
    std::atomic<std::uint64_t> drawSerial{0};
    std::uint32_t swizzle = 0;
    std::uint32_t pipeBankXor = 0;
    DrawnPlanes drawn;
    std::atomic<bool> htileWritten{false};
    std::atomic<bool> htileGpuWritten{false};
    std::atomic<VkImageAspectFlags> writtenAspects{0};
    std::atomic<bool> retired{false};
    bool htileSaysCleared = false;
    VkRenderPass htileRenderPass = VK_NULL_HANDLE;
    std::shared_ptr<void> htileFramebuffer;
};

class DepthArray {
public:
    DepthArray(const Graphics::Context& context, VkFormat format, std::uint32_t width, std::uint32_t height, std::uint32_t layers);
    ~DepthArray();
    DepthArray(const DepthArray&) = delete;
    DepthArray& operator=(const DepthArray&) = delete;

    [[nodiscard]] VkImageView View() const { return view; }
    [[nodiscard]] VkImage Image() const { return image; }
    [[nodiscard]] VkFormat Format() const { return format; }
    [[nodiscard]] std::uint32_t Width() const { return width; }
    [[nodiscard]] std::uint32_t Height() const { return height; }
    [[nodiscard]] std::uint32_t Layers() const { return layers; }
    [[nodiscard]] bool NeedsGather(const std::vector<std::shared_ptr<DepthRecord>>& sources) const;
    bool Gather(VkCommandBuffer commands, const std::vector<std::shared_ptr<DepthRecord>>& sources);

private:
    VkDevice device = VK_NULL_HANDLE;
    PFN_vkDestroyImageView destroyView = nullptr;
    PFN_vkDestroyImage destroyImage = nullptr;
    PFN_vkFreeMemory freeMemory = nullptr;
    PFN_vkCmdPipelineBarrier pipelineBarrier = nullptr;
    PFN_vkCmdCopyImage copyImage = nullptr;
    PFN_vkCmdClearDepthStencilImage clearImage = nullptr;
    VkImage image = VK_NULL_HANDLE;
    VkDeviceMemory memory = VK_NULL_HANDLE;
    VkImageView view = VK_NULL_HANDLE;
    VkFormat format = VK_FORMAT_UNDEFINED;
    std::uint32_t width = 0;
    std::uint32_t height = 0;
    std::uint32_t layers = 0;
    bool initialized = false;
    std::vector<const DepthRecord*> gatheredFrom;
    std::vector<std::uint64_t> gatheredSerials;
};

struct PendingGather {
    std::shared_ptr<DepthArray> array;
    std::vector<std::shared_ptr<DepthRecord>> sources;
};

enum class HtileState {
    Cleared,
    Written,
    Unknown,
};

[[nodiscard]] HtileState ReadHtile(std::uint64_t address, std::uint64_t bytes, bool depthOnly, bool stencil, float clearDepth);

struct DepthCounts {
    std::uint64_t created = 0;
    std::uint64_t found = 0;
    std::uint64_t refused = 0;
    std::uint64_t cleared = 0;
    std::uint64_t htileWrites = 0;
    std::uint64_t gpuHtileWrites = 0;
    std::uint64_t cpuPlaneWrites = 0;
    std::uint64_t superseded = 0;
    std::uint64_t retired = 0;
};

class DepthRecords {
public:
    [[nodiscard]] std::shared_ptr<DepthRecord> Find(const Graphics::Context& context, const Graphics::DepthTarget& target, std::string& reason, bool exclusive = false);
    [[nodiscard]] std::shared_ptr<DepthRecord> At(std::uint64_t address, bool& stencil);
    struct PrimaryEntry {
        std::uint64_t address = 0;
        std::uint64_t stencilAddress = 0;
        const DepthRecord* record = nullptr;
    };
    void SnapshotPrimary(std::vector<PrimaryEntry>& out) const;
    [[nodiscard]] std::shared_ptr<DepthArray> ArrayAt(const Graphics::Context& context, std::uint64_t address, std::uint32_t layers, std::vector<std::shared_ptr<DepthRecord>>& sources);
    [[nodiscard]] std::shared_ptr<DepthArray> ArrayAt(const Graphics::Context& context, std::uint64_t address, std::uint32_t layers, std::uint32_t width, std::uint32_t height, std::uint64_t layerBytes, std::vector<std::shared_ptr<DepthRecord>>& sources);
    [[nodiscard]] std::shared_ptr<DepthRecord> LayerAt(std::uint64_t address, std::uint32_t layer);
    [[nodiscard]] std::vector<PendingGather> Gathers(std::uint64_t drawingDepth);
    [[nodiscard]] bool Overlaps(std::uint64_t address, std::uint64_t bytes, bool includeHtile = false) const;
    std::uint64_t ExtentSpans(std::vector<std::pair<std::uint64_t, std::uint64_t>>& out) const;
    [[nodiscard]] std::vector<std::shared_ptr<DepthRecord>> Overlapping(std::uint64_t address, std::uint64_t bytes) const;
    [[nodiscard]] std::vector<std::shared_ptr<DepthRecord>> OverlappingIn(std::span<const std::pair<std::uint64_t, std::uint64_t>> ranges) const;
    [[nodiscard]] std::vector<std::pair<std::shared_ptr<DepthRecord>, VkImageAspectFlags>> OverlappingAspectsIn(std::span<const std::pair<std::uint64_t, std::uint64_t>> ranges) const;
    std::size_t RetireOverlapping(std::uint64_t address, std::uint64_t bytes, const DepthRecord* keep = nullptr);
    std::size_t NoteHtileWrites(std::uint64_t address, std::uint64_t bytes);
    std::size_t NoteGpuHtileWrites(std::uint64_t address, std::uint64_t bytes);
    std::size_t NoteGpuHtileWritesIn(std::span<const std::pair<std::uint64_t, std::uint64_t>> ranges);
    std::size_t NoteCpuWrites(std::uint64_t address, std::uint64_t bytes);
    [[nodiscard]] bool HtileFilled(std::uint64_t htileAddress, std::uint64_t bytes) const;
    [[nodiscard]] bool ClearsToZero() const { return !clearsNonZero.load(std::memory_order_relaxed); }
    void NoteClearDepth(float depth) { if (depth != 0.0f) clearsNonZero.store(true, std::memory_order_relaxed); }
    void NoteCleared() {
        std::lock_guard lock(mutex);
        counts.cleared++;
    }
    [[nodiscard]] DepthCounts Counts() const {
        std::lock_guard lock(mutex);
        return counts;
    }
    void Clear() {
        std::lock_guard lock(mutex);
        for (const auto& [_, rec] : records) rec->MarkRetired();
        records.clear();
        byStencil.clear();
        arrays.clear();
        earlyGpuHtileWrites.clear();
        earlyGpuHtileNext = 0;
        ++earlyGpuHtileGen;
        extents.clear();
        ordered.clear();
        htileSpans.clear();
        minHtile = ~std::uint64_t{0};
        maxHtile = 0;
        invalidateExtentsLocked();
        generation.fetch_add(1, std::memory_order_release);
    }
    [[nodiscard]] std::uint64_t Generation() const { return generation.load(std::memory_order_acquire); }
    [[nodiscard]] std::size_t Size() const {
        std::lock_guard lock(mutex);
        return records.size();
    }

private:
    struct Extent {
        std::uint64_t begin = 0;
        std::uint64_t end = 0;
        std::uint64_t reach = 0;
        std::size_t order = 0;
        VkImageAspectFlags aspect = 0;
        std::shared_ptr<DepthRecord> record;
    };

    struct HtileSpan {
        std::uint64_t begin = 0;
        std::uint64_t end = 0;
        DepthRecord* record = nullptr;
    };

    struct EarlyHtileQuick {
        std::uint64_t gen = 0;
        std::uint64_t begin = 0;
        std::uint64_t end = 0;
    };

    static constexpr std::size_t EarlyGpuHtileWrites = 256;

    struct SpanBloomFilter {
        static constexpr std::size_t InlineCap = 64u;
        static constexpr std::uint32_t RegionShift = 21u;
        static constexpr std::size_t Buckets = 4096u;
        static constexpr std::size_t Words = Buckets / 64u;
        struct InlineSpan {
            std::atomic<std::uint64_t> begin{0};
            std::atomic<std::uint64_t> end{0};
            std::atomic<std::uint64_t> prefixMaxEnd{0};
        };
        std::atomic<std::uint64_t> seq{0};
        std::uint64_t version = 0;
        std::atomic<std::uint32_t> inlineCount{0};
        std::atomic<std::uint64_t> minAddr{~std::uint64_t{0}};
        std::atomic<std::uint64_t> maxEnd{0};
        std::atomic<bool> wide{false};
        std::array<InlineSpan, InlineCap> inlineSpans{};
        std::array<std::atomic<std::uint64_t>, Words> bits{};

        void InvalidateLocked() {
            version += 2u;
            seq.store(version - 1u, std::memory_order_release);
        }

        template<typename TSpan>
        void PublishLocked(std::span<const TSpan> spans) {
            version += 2u;
            seq.store(version - 1u, std::memory_order_release);
            std::atomic_thread_fence(std::memory_order_release);
            if (spans.size() <= InlineCap) {
                std::array<std::pair<std::uint64_t, std::uint64_t>, InlineCap> sorted{};
                std::uint32_t count = 0u;
                for (const auto& span : spans) {
                    if (span.begin >= span.end) continue;
                    sorted[count++] = {span.begin, span.end};
                }
                std::sort(sorted.begin(), sorted.begin() + count, [](const auto& a, const auto& b) { return a.first < b.first; });
                std::uint64_t lo = count != 0u ? sorted[0].first : ~std::uint64_t{0};
                std::uint64_t hi = 0u;
                for (std::uint32_t i = 0u; i < count; ++i) {
                    hi = std::max(hi, sorted[i].second);
                    inlineSpans[i].begin.store(sorted[i].first, std::memory_order_relaxed);
                    inlineSpans[i].end.store(sorted[i].second, std::memory_order_relaxed);
                    inlineSpans[i].prefixMaxEnd.store(hi, std::memory_order_relaxed);
                }
                minAddr.store(lo, std::memory_order_relaxed);
                maxEnd.store(hi, std::memory_order_relaxed);
                wide.store(false, std::memory_order_relaxed);
                inlineCount.store(count, std::memory_order_relaxed);
                seq.store(version, std::memory_order_release);
                return;
            }
            std::uint64_t lo = ~std::uint64_t{0};
            std::uint64_t hi = 0u;
            bool isWide = false;
            std::array<std::uint64_t, Words> localBits{};
            for (const auto& span : spans) {
                if (span.begin >= span.end) continue;
                lo = std::min(lo, span.begin);
                hi = std::max(hi, span.end);
                if (isWide) continue;
                const auto first = span.begin >> RegionShift;
                const auto last = (span.end - 1u) >> RegionShift;
                if (last - first >= Buckets) {
                    isWide = true;
                    continue;
                }
                auto b = first;
                while (b <= last) {
                    const auto bucket = static_cast<std::size_t>(b & (Buckets - 1u));
                    const auto bitInWord = bucket & 63u;
                    const auto count = std::min<std::uint64_t>(64u - bitInWord, last - b + 1u);
                    const auto mask = (count == 64u ? ~std::uint64_t{0} : ((std::uint64_t{1} << count) - 1u)) << bitInWord;
                    localBits[bucket >> 6u] |= mask;
                    b += count;
                }
            }
            minAddr.store(lo, std::memory_order_relaxed);
            maxEnd.store(hi, std::memory_order_relaxed);
            wide.store(isWide, std::memory_order_relaxed);
            for (std::size_t w = 0; w < Words; ++w) bits[w].store(localBits[w], std::memory_order_relaxed);
            inlineCount.store(static_cast<std::uint32_t>(InlineCap + 1u), std::memory_order_relaxed);
            seq.store(version, std::memory_order_release);
        }

        [[nodiscard]] bool DefinitivelyEmptyFor(std::span<const std::pair<std::uint64_t, std::uint64_t>> ranges) const {
            const auto seq1 = seq.load(std::memory_order_acquire);
            if (seq1 == 0u || (seq1 & 1u) != 0u) return false;
            const auto count = inlineCount.load(std::memory_order_relaxed);
            const auto lo = minAddr.load(std::memory_order_relaxed);
            const auto hi = maxEnd.load(std::memory_order_relaxed);
            bool mayHit = false;
            if (count <= InlineCap) {
                if (count != 0u && lo < hi) {
                    for (const auto& [address, bytes] : ranges) {
                        if (bytes == 0u) continue;
                        const auto end = address <= ~std::uint64_t{0} - bytes ? address + bytes : ~std::uint64_t{0};
                        if (end <= lo || address >= hi) continue;
                        std::uint32_t idx = 0u;
                        if (count > 16u) {
                            std::uint32_t left = 0u;
                            std::uint32_t right = count;
                            while (left < right) {
                                const auto mid = left + (right - left) / 2u;
                                if (inlineSpans[mid].prefixMaxEnd.load(std::memory_order_relaxed) <= address) left = mid + 1u;
                                else right = mid;
                            }
                            idx = left;
                        }
                        for (; idx < count; ++idx) {
                            const auto sBegin = inlineSpans[idx].begin.load(std::memory_order_relaxed);
                            if (sBegin >= end) break;
                            if (inlineSpans[idx].end.load(std::memory_order_relaxed) > address) {
                                mayHit = true;
                                break;
                            }
                        }
                        if (mayHit) break;
                    }
                }
                std::atomic_thread_fence(std::memory_order_acquire);
                return !mayHit && seq.load(std::memory_order_relaxed) == seq1;
            }
            const bool isWide = wide.load(std::memory_order_relaxed);
            if (lo < hi) {
                for (const auto& [address, bytes] : ranges) {
                    if (bytes == 0u) continue;
                    const auto end = address <= ~std::uint64_t{0} - bytes ? address + bytes : ~std::uint64_t{0};
                    if (end <= lo || address >= hi) continue;
                    if (isWide) {
                        mayHit = true;
                        break;
                    }
                    const auto first = address >> RegionShift;
                    const auto last = (end - 1u) >> RegionShift;
                    if (last - first >= Buckets) {
                        mayHit = true;
                        break;
                    }
                    auto b = first;
                    while (b <= last) {
                        const auto bucket = static_cast<std::size_t>(b & (Buckets - 1u));
                        const auto bitInWord = bucket & 63u;
                        const auto spanCount = std::min<std::uint64_t>(64u - bitInWord, last - b + 1u);
                        const auto mask = (spanCount == 64u ? ~std::uint64_t{0} : ((std::uint64_t{1} << spanCount) - 1u)) << bitInWord;
                        if ((bits[bucket >> 6u].load(std::memory_order_relaxed) & mask) != 0u) {
                            mayHit = true;
                            break;
                        }
                        b += spanCount;
                    }
                    if (mayHit) break;
                }
            }
            std::atomic_thread_fence(std::memory_order_acquire);
            return !mayHit && seq.load(std::memory_order_relaxed) == seq1;
        }
    };

    void invalidateExtentsLocked() const {
        extentsCurrent = false;
        extentBoundsValid.store(false, std::memory_order_release);
        extentFilter.InvalidateLocked();
    }

    void indexExtents() const;
    void overlapping(std::uint64_t address, std::uint64_t bytes, std::vector<std::size_t>& orders) const;
    void recordEarlyGpuHtileWrite(std::uint64_t address, std::uint64_t bytes);

    mutable std::mutex mutex;
    std::map<DepthKey, std::shared_ptr<DepthRecord>> records;
    std::map<std::uint64_t, std::set<DepthKey>> byStencil;
    std::map<std::tuple<std::uint64_t, std::uint32_t, VkFormat, std::uint32_t, std::uint32_t>, std::shared_ptr<DepthArray>> arrays;
    std::atomic<bool> hasArrays{false};
    mutable std::vector<Extent> extents;
    mutable std::vector<std::shared_ptr<DepthRecord>> ordered;
    mutable std::vector<HtileSpan> htileSpans;
    mutable std::uint64_t minHtile = ~std::uint64_t{0};
    mutable std::uint64_t maxHtile = 0;
    mutable bool extentsCurrent = false;
    mutable std::atomic<bool> extentBoundsValid{false};
    mutable std::atomic<std::uint64_t> extentMin{~std::uint64_t{0}};
    mutable std::atomic<std::uint64_t> extentMax{0};
    mutable SpanBloomFilter extentFilter;
    std::vector<std::pair<std::uint64_t, std::uint64_t>> earlyGpuHtileWrites;
    std::size_t earlyGpuHtileNext = 0;
    std::array<EarlyHtileQuick, 512> earlyGpuHtileQuick{};
    std::uint64_t earlyGpuHtileGen = 1;
    struct HtileFill {
        std::uint64_t begin = 0;
        std::uint64_t end = 0;
    };
    static constexpr std::size_t HtileFills = 1024u;
    static std::size_t htileFillSlot(std::uint64_t address) { return static_cast<std::size_t>(((address >> 12u) * 0x9e3779b97f4a7c15ull) >> 54u); }
    void forgetHtileFill(std::uint64_t address) {
        if (auto& fill = htileFills[htileFillSlot(address)]; fill.begin == address) fill = {};
    }
    std::array<HtileFill, HtileFills> htileFills{};
    std::atomic<bool> clearsNonZero{false};
    DepthCounts counts;
    std::atomic<std::uint64_t> generation{0};
};

DepthRecords& Depths();
[[nodiscard]] bool DepthRecordsOn();
[[nodiscard]] std::uint64_t ReusedDepthImages();
[[nodiscard]] std::uint64_t LiveDepthBytes();

}
