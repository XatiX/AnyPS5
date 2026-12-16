#ifndef CORE_LIBS_PRX_LIBSCEAGCDRIVER_EXECUTION_INCLUDE_OVERLAYSHAPERENDERER_HPP
#define CORE_LIBS_PRX_LIBSCEAGCDRIVER_EXECUTION_INCLUDE_OVERLAYSHAPERENDERER_HPP

#define VK_NO_PROTOTYPES
#include <vulkan/vulkan.h>
#include "prx/libSceAgcDriver/Execution/include/OverlayCanvas.hpp"
#include "prx/libSceAgcDriver/Graphics/include/Context.hpp"
#include "prx/libSceAgcDriver/Graphics/include/ImageMemory.hpp"
#include <array>
#include <cstddef>
#include <map>
#include <memory>
#include <span>
#include <tuple>
#include <vector>

namespace AgcDriver {

namespace Graphics {
class Buffer;
}

// A pass that blends over the target's content.
VkRenderPass CreateOverlayRenderPass(const Graphics::Context& context, VkFormat format, VkImageLayout initialLayout, VkImageLayout finalLayout);

struct OverlayTarget {
    VkImageView view = VK_NULL_HANDLE;
    VkFramebuffer framebuffer = VK_NULL_HANDLE;
};
OverlayTarget CreateOverlayTarget(const Graphics::Context& context, VkRenderPass pass, VkImage image, VkFormat format, VkExtent2D extent, VkImageLayout initialLayout, VkImageLayout finalLayout);
void DestroyOverlayTarget(const Graphics::Context& context, OverlayTarget& target) noexcept;

inline constexpr std::size_t OverlayShapeColorCount = 16;
using OverlayShapeColors = std::array<std::array<float, 4>, OverlayShapeColorCount>;

// Draws OverlayCanvas shapes. The font atlas is uploaded by the first Record.
class OverlayShapeRenderer {
public:
    OverlayShapeRenderer(const Graphics::Context& context, std::size_t slotCount);
    ~OverlayShapeRenderer();
    OverlayShapeRenderer(const OverlayShapeRenderer&) = delete;
    OverlayShapeRenderer& operator=(const OverlayShapeRenderer&) = delete;

    // colors are already encoded for the target. area bounds every shape and lies inside extent.
    void Record(VkCommandBuffer commands, std::size_t slot, VkImage destination, VkFormat format, VkExtent2D extent, VkImageLayout initialLayout, VkImageLayout finalLayout,
                std::span<const OverlayShape> shapes, const OverlayShapeColors& colors, VkRect2D area);
    void Release(std::size_t slot) noexcept;

private:
    struct Slot {
        std::unique_ptr<Graphics::Buffer> shapes;
        std::unique_ptr<Graphics::Buffer> colors;
        std::size_t capacity = 0;
        VkDescriptorSet set = VK_NULL_HANDLE;
        OverlayTarget target;
    };

    void createAtlas();
    void uploadAtlas(VkCommandBuffer commands);
    VkRenderPass renderPass(VkFormat format, VkImageLayout initialLayout, VkImageLayout finalLayout);
    VkPipeline pipeline(VkRenderPass compatible);
    void release() noexcept;

    Graphics::Context context;
    VkSampler sampler = VK_NULL_HANDLE;
    VkDescriptorSetLayout descriptorLayout = VK_NULL_HANDLE;
    VkDescriptorPool descriptorPool = VK_NULL_HANDLE;
    VkPipelineLayout pipelineLayout = VK_NULL_HANDLE;
    VkShaderModule vertex = VK_NULL_HANDLE;
    VkShaderModule fragment = VK_NULL_HANDLE;
    VkImage atlas = VK_NULL_HANDLE;
    Graphics::ImageAllocation atlasMemory;
    VkImageView atlasView = VK_NULL_HANDLE;
    std::unique_ptr<Graphics::Buffer> atlasStaging;
    bool atlasUploaded = false;
    std::map<std::tuple<VkFormat, VkImageLayout, VkImageLayout>, VkRenderPass> renderPasses;
    std::map<VkRenderPass, VkPipeline> pipelines;
    std::vector<Slot> slots;
};

}

#endif
