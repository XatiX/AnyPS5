#ifndef CORE_LIBS_PRX_LIBSCEAGCDRIVER_UNIFIED_INCLUDE_METADATACLEARS_HPP
#define CORE_LIBS_PRX_LIBSCEAGCDRIVER_UNIFIED_INCLUDE_METADATACLEARS_HPP

#include "prx/libSceAgcDriver/Graphics/include/Context.hpp"
#include "prx/libSceAgcDriver/Graphics/include/State.hpp"
#include "prx/libSceAgcDriver/Unified/include/FastLock.hpp"
#include <array>
#include <atomic>
#include <cstdint>
#include <map>
#include <memory>
#include <mutex>
#include <span>
#include <string>
#include <utility>
#include <vector>

namespace AgcDriver::Graphics {
class Buffer;
class Recorder;
class TextureDetiler;
}

namespace AgcDriver::Unified::Images {

class VulkanSurface;

struct MetadataCounts {
    std::uint64_t pendingDcc = 0;
    std::uint64_t pendingCmask = 0;
    std::uint64_t dccApplied = 0;
    std::uint64_t cmaskApplied = 0;
    std::uint64_t dccOptimalApplied = 0;
    std::uint64_t cmaskOptimalApplied = 0;
    std::uint64_t dccMixed = 0;
    std::uint64_t expanded = 0;
    std::uint64_t refused = 0;
    std::uint64_t earlyWrites = 0;
    std::uint64_t movedPlaces = 0;
    std::uint64_t movedPlaceClears = 0;
    std::uint64_t foundPlaces = 0;
};

enum class MetadataAccess : std::uint8_t { Target, Compressed, Raw };

[[nodiscard]] constexpr MetadataAccess MetadataAccessOf(std::span<const std::uint32_t, 8> descriptor) noexcept {
    return ((descriptor[6] >> 21u) & 1u) != 0u ? MetadataAccess::Compressed : MetadataAccess::Raw;
}

[[nodiscard]] constexpr bool ClearIsStale(bool rawWritten, MetadataAccess access) noexcept {
    return rawWritten && access == MetadataAccess::Raw;
}

struct MetadataPlace {
    std::uint64_t surface = 0;
    std::uint64_t metadata = 0;
};

[[nodiscard]] constexpr MetadataPlace MetadataPlaceOf(std::span<const std::uint32_t, 8> descriptor) noexcept {
    const auto tile = (descriptor[3] >> 20u) & 0x1fu;
    if (MetadataAccessOf(descriptor) != MetadataAccess::Compressed || tile < 0x19u || tile > 0x1bu) return {};
    const auto surface = ((static_cast<std::uint64_t>(descriptor[1] & 0xffu) << 40u) | (static_cast<std::uint64_t>(descriptor[0]) << 8u)) & ~std::uint64_t{0xffff};
    const auto metadata = ((static_cast<std::uint64_t>(descriptor[7]) << 8u) | (descriptor[6] >> 24u)) << 8u;
    return {surface, metadata};
}

struct MetadataShape {
    VkFormat format = VK_FORMAT_UNDEFINED;
    std::uint32_t elementBytes = 0;
    bool alphaOnMsb = false;
};

class MetadataClears {
public:
    explicit MetadataClears(const Graphics::Context& context);
    ~MetadataClears();
    MetadataClears(const MetadataClears&) = delete;
    MetadataClears& operator=(const MetadataClears&) = delete;

    void NoteTarget(const Graphics::ColorTarget& color);
    [[nodiscard]] bool PlaceIsSettled(std::uint64_t target, std::uint64_t bytes, std::uint64_t metadata) const noexcept;
    bool NotePlace(std::uint64_t target, std::uint64_t bytes, std::uint64_t metadata, const MetadataShape& shape = {});
    void Forget(std::uint64_t target);
    [[nodiscard]] static std::uint64_t Clock() noexcept;
    [[nodiscard]] bool PrecedesContent(std::uint64_t target, std::uint64_t contentClock) const;
    void LeaveToOthers(std::uint64_t target);
    void NoteWrite(std::uint64_t address, std::uint64_t size);
    void NoteWrites(std::span<const std::pair<std::uint64_t, std::uint64_t>> ranges);
    [[nodiscard]] bool AnyPending() const noexcept { return pendingCount.load(std::memory_order_acquire) != 0u; }
    [[nodiscard]] std::uint64_t PendingGeneration() const noexcept { return pendingGeneration.load(std::memory_order_acquire); }
    [[nodiscard]] bool Pending(std::uint64_t target, std::uint64_t bytes) const;
    [[nodiscard]] bool CanApplyOptimal(std::uint64_t target, const VulkanSurface& surface) const;
    void ExpandSingleIfPending(Graphics::Recorder& recorder, std::uint64_t target, const VulkanSurface& surface);
    bool Apply(Graphics::Recorder& recorder, std::uint64_t target, VulkanSurface& surface, std::string& reason);
    [[nodiscard]] MetadataCounts TakeCounts();
    [[nodiscard]] std::vector<std::pair<std::uint64_t, std::uint64_t>> TakeExpanded();

private:
    struct MetadataWrite {
        std::uint64_t begin = 0;
        std::uint64_t end = 0;
        std::uint64_t clock = 0;
    };

    struct Target {
        std::uint64_t bytes = 0;
        std::uint64_t dcc = 0;
        std::uint64_t dccKeys = 0;
        std::uint64_t cmask = 0;
        std::uint64_t cmaskBytes = 0;
        VkFormat format = VK_FORMAT_UNDEFINED;
        std::uint32_t elementBytes = 0;
        bool alphaOnMsb = false;
        std::array<std::uint32_t, 2> clearWords{};
        bool dccPending = false;
        bool cmaskPending = false;
        std::vector<MetadataWrite> pendingWrites;
        std::uint64_t writtenAt = 0;
        std::uint64_t leftThrough = 0;
    };

    static constexpr std::size_t SpanBloomWords = 256u;
    static constexpr std::size_t PendingBits = 16384u;
    static constexpr std::size_t PlaceSlots = 4096u;
    static std::size_t placeSlot(std::uint64_t address) { return static_cast<std::size_t>(((address >> 16u) * 0x9e3779b97f4a7c15ull) >> 52u); }
    static std::uint64_t placeTag(std::uint64_t address, std::uint64_t bytes, std::uint64_t metadata) {
        auto tag = (address * 0x9e3779b97f4a7c15ull) ^ (metadata >> 8u);
        tag = (tag ^ (tag >> 32u)) * 0xbf58476d1ce4e5b9ull + bytes;
        return ((tag ^ (tag >> 29u)) * 0x94d049bb133111ebull) | 1u;
    }
    static std::uint64_t waitingTag(std::uint64_t tag, std::uint64_t serial) { return ((tag ^ (serial * 0x9e3779b97f4a7c15ull)) & ~std::uint64_t{1}) | 2u; }
    static std::uint32_t pendingBit(std::uint64_t address, std::uint64_t bytes) { return static_cast<std::uint32_t>((((address >> 8u) + bytes * 0xbf58476d1ce4e5b9ull) * 0x9e3779b97f4a7c15ull) >> 50u); }
    static std::uint32_t spanBloomBit1(std::uint64_t page64k) { return static_cast<std::uint32_t>((page64k * 0x9e3779b97f4a7c15ull) >> 50u); }
    static std::uint32_t spanBloomBit2(std::uint64_t page64k) { return static_cast<std::uint32_t>((page64k * 0xbf58476d1ce4e5b9ull) >> 50u); }
    static std::uint32_t regionBloomBit1(std::uint64_t region2m) { return static_cast<std::uint32_t>((region2m * 0x9e3779b97f4a7c15ull) >> 50u); }
    static std::uint32_t regionBloomBit2(std::uint64_t region2m) { return static_cast<std::uint32_t>((region2m * 0xbf58476d1ce4e5b9ull) >> 50u); }
    [[nodiscard]] bool mayOverlapSpans(std::uint64_t address, std::uint64_t size) const noexcept;
    void rebuildSpanFilterLocked();
    void noteSpanErasedLocked();
    bool eraseSpanLocked(std::uint64_t begin, std::uint64_t owner);
    void putSpanLocked(std::uint64_t begin, std::uint64_t bytes, std::uint64_t owner, Target& target);
    void refreshReachLocked(std::size_t changed);
    void addSpanToFilterLocked(std::uint64_t begin, std::uint64_t end);
    void setPending(std::uint64_t address, Target& target, bool dcc, bool cmask);
    void forgetLocked(std::uint64_t address);
    bool detachOthersLocked(std::uint64_t owner, std::uint64_t begin, std::uint64_t bytes);
    void addEarlyLocked(const MetadataWrite& write);
    void carryPendingLocked(const Target& target);
    bool consumeEarlyLocked(std::uint64_t address, Target& target);
    void publishSpansLocked(const Target& target, bool erasedSpan);
    void dropPlaceLocked(std::uint64_t address) noexcept { knownPlaces[placeSlot(address)].store(0u, std::memory_order_release); }
    static void addPendingWrite(Target& target, MetadataWrite write);
    void noteWriteLocked(std::uint64_t address, std::uint64_t size, std::uint64_t now);
    bool applyDcc(Graphics::Recorder& recorder, const Target& target, VulkanSurface& surface, std::string& reason);
    bool applyDccOptimal(Graphics::Recorder& recorder, const Target& target, VulkanSurface& surface, std::string& reason);
    bool applyCmask(Graphics::Recorder& recorder, const Target& target, VulkanSurface& surface, std::string& reason);
    bool applyCmaskOptimal(Graphics::Recorder& recorder, const Target& target, VulkanSurface& surface, std::string& reason);
    void createPipeline();
    void createOptimalShared();
    struct OptimalPass {
        VkRenderPass renderPass = VK_NULL_HANDLE;
        VkPipeline dcc = VK_NULL_HANDLE;
        VkPipeline cmask = VK_NULL_HANDLE;
    };
    OptimalPass& optimalPassFor(VkFormat attachFormat, std::uint32_t kindIndex, std::uint32_t samples);
    VkPipeline createOptimalGraphicsPipeline(VkRenderPass renderPass, VkPipelineLayout layout, VkShaderModule vert, VkShaderModule frag, std::uint32_t samples);
    VkDescriptorSet allocateOptimalSet(Graphics::Recorder& recorder, VkDescriptorSetLayout layout, std::string& reason);
    void expand(Graphics::Recorder& recorder, VkBuffer buffer, std::uint64_t address, std::uint64_t offset, std::uint64_t bytes);

    const Graphics::Context context;
    std::unique_ptr<Graphics::TextureDetiler> detiler;
    mutable SrwMutex mutex;
    std::map<std::uint64_t, Target> targets;
    struct Span {
        std::uint64_t begin = 0;
        std::uint64_t end = 0;
        std::uint64_t reach = 0;
        std::uint64_t owner = 0;
        Target* target = nullptr;
    };
    std::vector<Span> spans;
    [[nodiscard]] std::vector<Span>::iterator spanAtLocked(std::uint64_t begin, std::uint64_t owner);
    [[nodiscard]] std::span<Span> spansNearLocked(std::uint64_t begin, std::uint64_t end);
    static std::atomic<std::uint64_t> clock;
    std::vector<MetadataWrite> earlyWrites;
    std::size_t earlyNext = 0;
    std::atomic<std::uint64_t> earlyWriteSerial{0};
    std::uint64_t batch = 0;
    VkDescriptorSetLayout setLayout = VK_NULL_HANDLE;
    VkPipelineLayout pipelineLayout = VK_NULL_HANDLE;
    VkPipeline pipeline = VK_NULL_HANDLE;
    VkPipeline volumePipeline = VK_NULL_HANDLE;
    VkDescriptorPool pool = VK_NULL_HANDLE;
    std::uint64_t poolBatch = 0;
    struct PoolCache;
    std::shared_ptr<PoolCache> poolCache;
    VkDescriptorSetLayout dccOptSetLayout = VK_NULL_HANDLE;
    VkDescriptorSetLayout cmaskOptSetLayout = VK_NULL_HANDLE;
    VkPipelineLayout dccScanLayout = VK_NULL_HANDLE;
    VkPipelineLayout dccSingleLayout = VK_NULL_HANDLE;
    VkPipelineLayout dccOptClearLayout = VK_NULL_HANDLE;
    VkPipelineLayout cmaskOptClearLayout = VK_NULL_HANDLE;
    VkPipeline dccScanPipeline = VK_NULL_HANDLE;
    VkPipeline dccSinglePipeline = VK_NULL_HANDLE;
    VkShaderModule dccOptVert = VK_NULL_HANDLE;
    std::array<VkShaderModule, 3> dccOptFrags{};
    VkShaderModule cmaskOptVert = VK_NULL_HANDLE;
    std::array<VkShaderModule, 3> cmaskOptFrags{};
    std::map<std::pair<VkFormat, std::uint32_t>, OptimalPass> optimalPasses;
    VkDescriptorPool optPool = VK_NULL_HANDLE;
    std::uint64_t optPoolBatch = 0;
    std::shared_ptr<PoolCache> optPoolCache;
    std::shared_ptr<Graphics::Buffer> resultRing;
    std::uint64_t resultStride = 0;
    std::uint32_t nextResultSlot = 0;
    std::array<std::uint64_t, 512> resultSlotSerials{};
    MetadataCounts counts;
    std::vector<std::pair<std::uint64_t, std::uint64_t>> expanded;
    std::shared_ptr<std::atomic<std::uint64_t>> mixedKeys = std::make_shared<std::atomic<std::uint64_t>>(0);
    std::array<std::uint16_t, PendingBits> pendingHeld{};
    std::array<std::atomic<std::uint64_t>, PendingBits / 64u> pendingMask{};
    std::atomic<std::uint32_t> pendingCount{0};
    std::atomic<std::uint64_t> pendingGeneration{0};
    std::atomic<std::uint64_t> spanMin{~std::uint64_t{0}};
    std::atomic<std::uint64_t> spanMax{0};
    std::uint32_t spanFilterStaleCount = 0;
    std::array<std::atomic<std::uint64_t>, SpanBloomWords> spanBloom{};
    std::array<std::atomic<std::uint64_t>, SpanBloomWords> regionBloom{};
    std::array<std::atomic<std::uint64_t>, PlaceSlots> knownPlaces{};
};

}

#endif
