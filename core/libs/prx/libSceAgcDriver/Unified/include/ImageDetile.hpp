#ifndef CORE_LIBS_PRX_LIBSCEAGCDRIVER_UNIFIED_INCLUDE_IMAGEDETILE_HPP
#define CORE_LIBS_PRX_LIBSCEAGCDRIVER_UNIFIED_INCLUDE_IMAGEDETILE_HPP

#include "prx/libSceAgcDriver/Graphics/include/Context.hpp"
#include "prx/libSceAgcDriver/Graphics/include/TextureTiling.hpp"
#include "prx/libSceAgcDriver/Unified/include/Images.hpp"
#include "prx/libSceAgcDriver/Unified/include/WriteBackParts.hpp"
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <utility>
#include <vector>

namespace AgcDriver::Graphics {
class DeviceBuffer;
class Recorder;
class TextureDetiler;
}

namespace AgcDriver::Unified::Images {

class VulkanSurface;
class DepthRecord;

inline constexpr std::uint64_t DetileTimingKey = 0x7ec0de01;

struct DetileCounts {
    std::uint64_t surfaces = 0;
    std::uint64_t dispatches = 0;
    std::uint64_t bytes = 0;
    std::uint64_t refused = 0;
    std::uint64_t writeBacks = 0;
    std::uint64_t writeBackBytes = 0;
    std::uint64_t writeBackDispatches = 0;
    std::uint64_t writeBacksInPlace = 0;
    std::uint64_t writeBacksStaged = 0;
    std::uint64_t depthWriteBacks = 0;
    std::uint64_t depthSeeds = 0;
    std::uint64_t recordCalls = 0;
    std::uint64_t serveNs = 0;
    std::uint64_t uploadNs = 0;
    std::uint64_t directNs = 0;
    std::uint64_t throughBufNs = 0;
    std::uint64_t scratchHits = 0;
    std::uint64_t scratchMisses = 0;
};

inline constexpr std::uint64_t DetileScratchLimit = std::uint64_t{64} << 20u;

class ScratchReuse {
public:
    explicit ScratchReuse(std::uint64_t limit) : limit(limit) {}
    [[nodiscard]] bool Full(std::uint64_t bytes) const;
    [[nodiscard]] std::optional<std::size_t> Take(std::uint64_t bytes);
    void Add(std::uint64_t bytes);
    void Release();
    void Clear();

private:
    struct Slot {
        std::uint64_t bytes = 0;
        bool busy = false;
    };

    std::uint64_t limit = 0;
    std::uint64_t busyBytes = 0;
    std::vector<Slot> slots;
};

class SurfaceDetiler {
public:
    explicit SurfaceDetiler(const Graphics::Context& context);
    ~SurfaceDetiler();
    SurfaceDetiler(const SurfaceDetiler&) = delete;
    SurfaceDetiler& operator=(const SurfaceDetiler&) = delete;

    using Refused = std::function<void(const std::string&)>;

    class WriteBackScope {
    public:
        WriteBackScope(SurfaceDetiler* owner, Graphics::Recorder* recorder) noexcept : owner(owner), recorder(recorder) {
            if (owner != nullptr && recorder != nullptr) owner->BeginWriteBackBatch(*recorder);
        }
        ~WriteBackScope() {
            if (owner != nullptr && recorder != nullptr) owner->EndWriteBackBatch(*recorder);
        }
        WriteBackScope(const WriteBackScope&) = delete;
        WriteBackScope& operator=(const WriteBackScope&) = delete;

    private:
        SurfaceDetiler* owner = nullptr;
        Graphics::Recorder* recorder = nullptr;
    };

    void BeginWriteBackBatch(Graphics::Recorder& recorder) noexcept;
    void FlushWriteBackBatch(Graphics::Recorder& recorder);
    void EndWriteBackBatch(Graphics::Recorder& recorder);
    void Record(Graphics::Recorder& recorder, SurfaceTable& table, std::span<const std::shared_ptr<Surface>> surfaces, const Refused& refused);
    bool WriteBack(Graphics::Recorder& recorder, const std::shared_ptr<Surface>& surface, std::string& reason);
    bool WriteBackRanges(Graphics::Recorder& recorder, const std::shared_ptr<Surface>& surface, std::span<const std::pair<std::uint64_t, std::uint64_t>> liveRanges, std::string& reason);
    bool WriteBackDepth(Graphics::Recorder& recorder, const std::shared_ptr<DepthRecord>& record, std::vector<std::pair<std::uint64_t, std::uint64_t>>& written, std::string& reason, VkImageAspectFlags aspectMask = VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT);
    bool SeedDepth(Graphics::Recorder& recorder, const std::shared_ptr<DepthRecord>& record, std::string& reason, VkImageAspectFlags aspectMask = VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT);
    [[nodiscard]] DetileCounts TakeCounts();

private:
    struct DepthPlane {
        std::uint64_t address = 0;
        std::uint32_t format = 0;
        std::uint32_t elementBytes = 0;
        VkImageAspectFlagBits aspect = VK_IMAGE_ASPECT_DEPTH_BIT;
        Graphics::SurfaceGeometry geometry;
        VkBuffer buffer = VK_NULL_HANDLE;
        std::uint64_t base = 0;
        std::uint64_t staged = 0;
    };

    bool depthPlanes(const DepthRecord& record, VkImageAspectFlags aspectMask, std::vector<DepthPlane>& planes, std::uint64_t& stagingBytes, std::string& reason);
    VkCommandBuffer depthCommands(Graphics::Recorder& recorder, std::span<const DepthPlane> planes);
    bool recordThroughBuffer(Graphics::Recorder& recorder, VkCommandBuffer commands, VulkanSurface& surface, VkBuffer source, std::uint64_t base, std::uint32_t layers, std::string& reason);
    void writeBackThroughBuffer(Graphics::Recorder& recorder, VkCommandBuffer commands, VulkanSurface& surface, VkBuffer destination, std::uint64_t base, std::uint32_t layers);
    bool writeBackInPlace(Graphics::Recorder& recorder, const std::shared_ptr<Surface>& surface, VulkanSurface& vulkan, VkBuffer buffer, std::uint64_t base, std::span<const std::pair<std::uint64_t, std::uint64_t>> spans, const std::vector<WriteBackPart>* parts, std::string& reason);
    bool batchOverlaps(std::uint64_t begin, std::uint64_t end) const noexcept;
    void noteBatchRange(std::uint64_t begin, std::uint64_t end);
    void emitWriteBackSync(VkCommandBuffer commands, VkPipelineStageFlags2 srcStage, VkPipelineStageFlags2 dstStage, VkAccessFlags2 srcAccess, VkAccessFlags2 dstAccess, const VkImageMemoryBarrier2* imgBarrier = nullptr) const;
    std::shared_ptr<Graphics::DeviceBuffer> acquireScratch(std::size_t bytes);
    std::shared_ptr<Graphics::DeviceBuffer> acquireBatchScratch(std::size_t bytes);

    const Graphics::Context context;
    std::unique_ptr<Graphics::TextureDetiler> detiler;
    std::uint64_t batch = 0;
    std::uint32_t wbBatchDepth = 0;
    Graphics::Recorder* wbBatchRecorder = nullptr;
    std::uint64_t wbBatchSerial = 0;
    std::uint32_t wbBatchTiming = 0xffffffffu;
    bool wbBatchPreEmitted = false;
    bool wbBatchHasWrite = false;
    std::vector<std::pair<std::uint64_t, std::uint64_t>> wbBatchRanges;
    DetileCounts counts;
    struct Scratch {
        std::shared_ptr<Graphics::DeviceBuffer> buffer;
        std::uint64_t used = 0;
    };
    std::vector<Scratch> scratchPool;
    ScratchReuse batchScratch{DetileScratchLimit};
    std::vector<std::shared_ptr<Graphics::DeviceBuffer>> batchScratchBuffers;
    std::uint64_t scratchClock = 0;
    std::uint64_t scratchSweep = 0;
};

}

#endif
