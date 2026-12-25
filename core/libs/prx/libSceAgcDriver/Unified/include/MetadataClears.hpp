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
};

enum class MetadataAccess : std::uint8_t { Target, Compressed, Raw };

[[nodiscard]] constexpr MetadataAccess MetadataAccessOf(std::span<const std::uint32_t, 8> descriptor) noexcept {
    return ((descriptor[6] >> 21u) & 1u) != 0u ? MetadataAccess::Compressed : MetadataAccess::Raw;
}

[[nodiscard]] constexpr bool ClearIsStale(bool rawWritten, MetadataAccess access) noexcept {
    return rawWritten && access == MetadataAccess::Raw;
}

class MetadataClears {
public:
    explicit MetadataClears(const Graphics::Context& context);
    ~MetadataClears();
    MetadataClears(const MetadataClears&) = delete;
    MetadataClears& operator=(const MetadataClears&) = delete;

    void NoteTarget(const Graphics::ColorTarget& color);
    void Forget(std::uint64_t target);
    void NoteWrite(std::uint64_t address, std::uint64_t size);
    void NoteWrites(std::span<const std::pair<std::uint64_t, std::uint64_t>> ranges);
    [[nodiscard]] bool AnyPending() const noexcept { return pendingCount.load(std::memory_order_acquire) != 0u; }
    [[nodiscard]] std::uint64_t PendingGeneration() const noexcept { return pendingGeneration.load(std::memory_order_acquire); }
    [[nodiscard]] bool Pending(std::uint64_t target, std::uint64_t bytes) const;
    [[nodiscard]] bool CanApplyOptimal(std::uint64_t target, const VulkanSurface& surface) const;
    bool Apply(Graphics::Recorder& recorder, std::uint64_t target, VulkanSurface& surface, std::string& reason);
    [[nodiscard]] MetadataCounts TakeCounts();
    [[nodiscard]] std::vector<std::pair<std::uint64_t, std::uint64_t>> TakeExpanded();

private:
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
        std::uint64_t checkedEarlySerial = 0;
        std::vector<std::pair<std::uint64_t, std::uint64_t>> pendingWrites;
    };

    static constexpr std::size_t SpanBloomWords = 256u;
    static constexpr std::size_t PendingBits = 16384u;
    static std::uint32_t pendingBit(std::uint64_t address, std::uint64_t bytes) { return static_cast<std::uint32_t>((((address >> 8u) + bytes * 0xbf58476d1ce4e5b9ull) * 0x9e3779b97f4a7c15ull) >> 50u); }
    static std::uint32_t spanBloomBit1(std::uint64_t page64k) { return static_cast<std::uint32_t>((page64k * 0x9e3779b97f4a7c15ull) >> 50u); }
    static std::uint32_t spanBloomBit2(std::uint64_t page64k) { return static_cast<std::uint32_t>((page64k * 0xbf58476d1ce4e5b9ull) >> 50u); }
    static std::uint32_t regionBloomBit1(std::uint64_t region2m) { return static_cast<std::uint32_t>((region2m * 0x9e3779b97f4a7c15ull) >> 50u); }
    static std::uint32_t regionBloomBit2(std::uint64_t region2m) { return static_cast<std::uint32_t>((region2m * 0xbf58476d1ce4e5b9ull) >> 50u); }
    void publishLastEarlyLocked(std::uint64_t begin, std::uint64_t end) noexcept;
    [[nodiscard]] bool matchesLastEarlyFast(std::uint64_t begin, std::uint64_t end) const noexcept;
    [[nodiscard]] bool mayOverlapSpans(std::uint64_t address, std::uint64_t size) const noexcept;
    void rebuildSpanFilterLocked();
    void noteSpanErasedLocked();
    void addSpanToFilterLocked(std::uint64_t begin, std::uint64_t end);
    void setPending(std::uint64_t address, Target& target, bool dcc, bool cmask);
    void forgetLocked(std::uint64_t address);
    bool detachOthersLocked(std::uint64_t owner, std::uint64_t begin, std::uint64_t bytes);
    void addEarlyLocked(std::uint64_t begin, std::uint64_t end);
    void carryPendingLocked(const Target& target);
    static void addPendingWrite(Target& target, std::uint64_t begin, std::uint64_t end);
    void noteWriteLocked(std::uint64_t address, std::uint64_t size);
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
    struct SpanEntry {
        std::uint64_t end = 0;
        Target* target = nullptr;
    };
    std::map<std::uint64_t, Target> targets;
    std::map<std::pair<std::uint64_t, std::uint64_t>, SpanEntry> spans;
    struct FlatSpan {
        std::uint64_t begin = 0;
        std::uint64_t end = 0;
        std::uint64_t prefixMaxEnd = 0;
        std::uint64_t targetAddress = 0;
        Target* target = nullptr;
        bool isCmask = false;
    };
    std::vector<FlatSpan> flatSpans;
    bool flatSpansDirty = false;
    std::uint64_t longestSpan = 0;
    std::vector<std::pair<std::uint64_t, std::uint64_t>> earlyWrites;
    std::size_t earlyNext = 0;
    std::uint64_t earlyWriteSerial = 0;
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
    VkPipelineLayout dccOptClearLayout = VK_NULL_HANDLE;
    VkPipelineLayout cmaskOptClearLayout = VK_NULL_HANDLE;
    VkPipeline dccScanPipeline = VK_NULL_HANDLE;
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
    std::atomic<std::uint64_t> lastEarlySeq{0};
    std::atomic<std::uint64_t> lastEarlyBegin{0};
    std::atomic<std::uint64_t> lastEarlyEnd{0};
};

[[nodiscard]] bool MetadataClearsOn();
[[nodiscard]] bool OptimalMetadataClearsOn();

}

#endif
