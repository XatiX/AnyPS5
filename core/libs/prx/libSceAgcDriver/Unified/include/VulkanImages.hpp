#ifndef CORE_LIBS_PRX_LIBSCEAGCDRIVER_UNIFIED_INCLUDE_VULKANIMAGES_HPP
#define CORE_LIBS_PRX_LIBSCEAGCDRIVER_UNIFIED_INCLUDE_VULKANIMAGES_HPP

#include "prx/libSceAgcDriver/Graphics/include/Context.hpp"
#include "prx/libSceAgcDriver/Graphics/include/GuestTextureResource.hpp"
#include "prx/libSceAgcDriver/Graphics/include/TextureTiling.hpp"
#include "prx/libSceAgcDriver/Unified/include/ImagePool.hpp"
#include "prx/libSceAgcDriver/Unified/include/Images.hpp"
#include <map>
#include <memory>
#include <mutex>
#include <tuple>
#include <utility>

namespace AgcDriver::Unified::Images {

enum class StorageShape : std::uint32_t { Flat, Array, Volume, Line, LineArray };

class VulkanSurface final : public DeviceSurface {
public:
    VulkanSurface(const Graphics::Context& context, const Graphics::GuestTextureResource& resource, Graphics::SurfaceGeometry geometry, VkFormat format);
    ~VulkanSurface() override;
    VulkanSurface(const VulkanSurface&) = delete;
    VulkanSurface& operator=(const VulkanSurface&) = delete;

    [[nodiscard]] std::uint64_t View(const ViewKey& view, std::uint32_t kind, std::string& reason) override;
    [[nodiscard]] std::uint32_t Layout() const override { return VK_IMAGE_LAYOUT_GENERAL; }
    [[nodiscard]] VkImageView StorageView(std::uint32_t level, std::uint32_t layer, std::uint32_t elementBytes);
    [[nodiscard]] VkImageView SlicesStorageView(std::uint32_t level, std::uint32_t elementBytes);
    [[nodiscard]] std::uint32_t Slices(std::uint32_t level) const;
    [[nodiscard]] bool Volume() const { return resource.dimension == Graphics::TextureDimension::k3D; }
    [[nodiscard]] bool Line() const { return resource.dimension == Graphics::TextureDimension::k1D || resource.dimension == Graphics::TextureDimension::k1DArray; }
    [[nodiscard]] VkImageView ShapedStorageView(std::uint32_t level, StorageShape shape, bool uintView, bool atomic, std::string& reason, std::uint32_t layer = 0, std::uint32_t guestFormat = 0);
    [[nodiscard]] VkImageView AttachmentView(VkFormat viewFormat, std::uint32_t level, std::uint32_t layer, std::uint32_t layers, std::string& reason);
    [[nodiscard]] bool Attachable() const { return attachable; }
    [[nodiscard]] VkImage Image() const { return image; }
    [[nodiscard]] std::uintptr_t NativeImageHandle() const noexcept override { return reinterpret_cast<std::uintptr_t>(image); }
    [[nodiscard]] bool HasPendingClear() const noexcept override { return pendingClear; }
    [[nodiscard]] VkFormat Format() const { return format; }
    [[nodiscard]] const Graphics::GuestTextureResource& Resource() const { return resource; }
    [[nodiscard]] const Graphics::SurfaceGeometry& Geometry() const { return geometry; }
    [[nodiscard]] bool Initialized() const { return initialized; }
    [[nodiscard]] bool Matches(const Graphics::GuestTextureResource& other) const override;
    [[nodiscard]] bool MatchesShape(const Graphics::GuestTextureResource& other) const override;
    void Rebase(const Graphics::GuestTextureResource& other) override { resource = other; }
    void Recycle() override {
        initialized = false;
        recycled = true;
        pendingClear = false;
    }
    [[nodiscard]] bool TakeRecycled() { return std::exchange(recycled, false); }
    [[nodiscard]] bool Compressed() const { return compressed; }
    void SetInitialized() {
        initialized = true;
        pendingClear = false;
    }
    void SetPendingClear(const VkClearColorValue& value) {
        pendingClear = true;
        pendingClearValue = value;
    }
    [[nodiscard]] bool PendingClear() const { return pendingClear; }
    bool TakePendingClear(VkClearColorValue& value) {
        if (!pendingClear) return false;
        pendingClear = false;
        value = pendingClearValue;
        return true;
    }
    void TransitionForAttachmentClear(VkCommandBuffer commands);
    void FlushPendingClear(VkCommandBuffer commands);
    void EnsureGeneral(VkCommandBuffer commands);

private:
    const Graphics::Context& context;
    Graphics::GuestTextureResource resource;
    Graphics::SurfaceGeometry geometry;
    VkFormat format = VK_FORMAT_UNDEFINED;
    VkImage image = VK_NULL_HANDLE;
    VkDeviceMemory memory = VK_NULL_HANDLE;
    std::shared_ptr<ImagePool> pool;
    PooledMemory pooled;
    bool initialized = false;
    bool recycled = false;
    bool pendingClear = false;
    VkClearColorValue pendingClearValue{};
    bool compressed = false;
    bool blockStorage = false;
    bool identity = false;
    std::mutex mutex;
    std::map<std::tuple<std::uint32_t, std::uint32_t, std::uint32_t, std::uint32_t, std::uint32_t, std::uint32_t, std::uint32_t, std::uint32_t>, VkImageView> views;
    std::map<std::tuple<std::uint32_t, std::uint32_t, std::uint32_t>, VkImageView> storageViews;
    std::map<std::tuple<std::uint32_t, std::uint32_t, bool, bool, std::uint32_t, std::uint32_t>, VkImageView> shapedStorageViews;
    std::map<std::tuple<std::uint32_t, std::uint32_t, std::uint32_t, std::uint32_t>, VkImageView> attachmentViews;
    bool attachable = false;
};

void CopyImageContent(const Graphics::Context& context, VkCommandBuffer commands, VkImage source, VkImage destination, std::uint32_t width, std::uint32_t height, std::uint32_t levels, std::uint32_t layers, std::uint32_t destinationLayer = 0);

class VulkanSurfaceDevice final : public SurfaceDevice {
public:
    explicit VulkanSurfaceDevice(const Graphics::Context& context) : context(context) {}

    [[nodiscard]] std::shared_ptr<DeviceSurface> Create(const SurfaceKey& key, std::span<const std::uint32_t, 8> words, std::string& reason) override;
    [[nodiscard]] std::shared_ptr<DeviceSurface> CreateFromResource(const SurfaceKey& key, const Graphics::GuestTextureResource& resource, std::string& reason) override;

private:
    const Graphics::Context& context;
};

}

#endif
