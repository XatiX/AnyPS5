#ifndef CORE_LIBS_PRX_LIBSCEAGCDRIVER_UNIFIED_INCLUDE_HTILECLEARS_HPP
#define CORE_LIBS_PRX_LIBSCEAGCDRIVER_UNIFIED_INCLUDE_HTILECLEARS_HPP

#include "prx/libSceAgcDriver/Graphics/include/Context.hpp"
#include <array>
#include <atomic>
#include <cstdint>
#include <map>
#include <memory>
#include <string>

namespace AgcDriver::Graphics {
class Buffer;
class Recorder;
}

namespace AgcDriver::Unified::Images {

class DepthRecord;

struct HtileClear {
    VkBuffer tiles = VK_NULL_HANDLE;
    std::uint64_t offset = 0;
    std::uint64_t bytes = 0;
    bool stencilInTiles = false;
    float clearDepth = 0.0f;
    std::uint8_t clearStencil = 0;
};

struct HtileOutcomes {
    std::uint64_t cleared = 0;
    std::uint64_t untouched = 0;
    std::uint64_t mixed = 0;
};

class HtileClears {
public:
    [[nodiscard]] HtileOutcomes TakeOutcomes();
    explicit HtileClears(const Graphics::Context& context);
    ~HtileClears();
    HtileClears(const HtileClears&) = delete;
    HtileClears& operator=(const HtileClears&) = delete;

    bool Apply(Graphics::Recorder& recorder, const std::shared_ptr<DepthRecord>& record, const HtileClear& clear, std::string& reason);

private:
    struct Pass {
        VkRenderPass renderPass = VK_NULL_HANDLE;
        VkPipeline depth = VK_NULL_HANDLE;
        VkPipeline stencil = VK_NULL_HANDLE;
    };

    void createShared();
    Pass& passFor(VkFormat format, VkImageAspectFlags aspects, std::uint32_t samples);
    VkPipeline createPipeline(VkRenderPass renderPass, bool stencil, std::uint32_t samples);

    const Graphics::Context context;
    VkDescriptorSetLayout setLayout = VK_NULL_HANDLE;
    VkPipelineLayout scanLayout = VK_NULL_HANDLE;
    VkPipelineLayout clearLayout = VK_NULL_HANDLE;
    VkPipeline scan = VK_NULL_HANDLE;
    VkShaderModule vertex = VK_NULL_HANDLE;
    std::map<std::pair<VkFormat, std::uint32_t>, Pass> passes;
    VkDescriptorPool pool = VK_NULL_HANDLE;
    std::uint64_t poolBatch = 0;
    struct PoolCache;
    std::shared_ptr<PoolCache> poolCache;
    std::shared_ptr<Graphics::Buffer> resultRing;
    std::uint64_t resultStride = 0;
    std::uint32_t nextResultSlot = 0;
    std::array<std::uint64_t, 512> resultSlotSerials{};
    struct Tally {
        std::atomic<std::uint64_t> cleared{0};
        std::atomic<std::uint64_t> untouched{0};
        std::atomic<std::uint64_t> mixed{0};
    };
    std::shared_ptr<Tally> tally = std::make_shared<Tally>();
};

[[nodiscard]] std::uint32_t ExpandedHtileWord(bool stencilInTiles);

}

#endif
