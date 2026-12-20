#ifndef CORE_LIBS_PRX_LIBSCEAGCDRIVER_UNIFIED_INCLUDE_VULKANIMAGES_HPP
#define CORE_LIBS_PRX_LIBSCEAGCDRIVER_UNIFIED_INCLUDE_VULKANIMAGES_HPP

#include "prx/libSceAgcDriver/Graphics/include/Context.hpp"
#include "prx/libSceAgcDriver/Graphics/include/GuestTextureResource.hpp"
#include "prx/libSceAgcDriver/Graphics/include/TextureTiling.hpp"
#include "prx/libSceAgcDriver/Unified/include/ImagePool.hpp"
#include "prx/libSceAgcDriver/Unified/include/Images.hpp"
#include <algorithm>
#include <array>
#include <atomic>
#include <map>
#include <memory>
#include <mutex>
#include <tuple>
#include <utility>

namespace AgcDriver::Unified::Images {

enum class StorageShape : std::uint32_t { Flat, Array, Volume, Line, LineArray };

[[nodiscard]] bool ColorOptimalLayoutEnabled();
[[nodiscard]] bool Atomic64Resource(const Graphics::GuestTextureResource& resource);
[[nodiscard]] VkFormat Atomic64StorageFormat(const Graphics::Context& context);

class VulkanSurface final : public DeviceSurface {
public:
    VulkanSurface(const Graphics::Context& context, const Graphics::GuestTextureResource& resource, Graphics::SurfaceGeometry geometry, VkFormat format, bool allowStorage = true);
    ~VulkanSurface() override;
    VulkanSurface(const VulkanSurface&) = delete;
    VulkanSurface& operator=(const VulkanSurface&) = delete;

    [[nodiscard]] std::uint64_t View(const ViewKey& view, std::uint32_t kind, std::string& reason) override;
    [[nodiscard]] std::uint32_t Layout() const override { return OptimalLayout() ? VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL : VK_IMAGE_LAYOUT_GENERAL; }
    [[nodiscard]] bool SupportsStorage() const noexcept override { return storageUsage; }
    [[nodiscard]] bool MatchesUsage(bool requireStorage) const noexcept override {
        if (Samples() > 1u) return !requireStorage;
        if (compressed) return !requireStorage || storageUsage;
        const bool wantStorage = requireStorage || !ColorOptimalLayoutEnabled();
        return storageUsage == wantStorage;
    }
    [[nodiscard]] bool OptimalLayout() const noexcept { return !storageUsage && ColorOptimalLayoutEnabled(); }
    [[nodiscard]] bool AllowsFormat(VkFormat viewFormat) const noexcept {
        if (allowedFormatCount == 0u) return true;
        for (std::uint32_t index = 0; index < allowedFormatCount; ++index) {
            if (allowedFormats[index] == viewFormat) return true;
        }
        return false;
    }
    [[nodiscard]] bool AllowsAllFormats() const noexcept { return allowedFormatCount == 0u; }
    [[nodiscard]] VkImageLayout CurrentLayout() const noexcept { return currentLayout.load(std::memory_order_acquire); }
    void SetLayout(VkImageLayout layout) noexcept { currentLayout.store(layout, std::memory_order_release); }
    [[nodiscard]] VkImageLayout DefaultLayout() const noexcept { return OptimalLayout() ? VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL : VK_IMAGE_LAYOUT_GENERAL; }
    void EnsureLayout(VkCommandBuffer commands, VkImageLayout target);
    [[nodiscard]] VkImageView StorageView(std::uint32_t level, std::uint32_t layer, std::uint32_t elementBytes);
    [[nodiscard]] VkImageView SlicesStorageView(std::uint32_t level, std::uint32_t elementBytes);
    [[nodiscard]] std::uint32_t Slices(std::uint32_t level) const;
    [[nodiscard]] bool Volume() const { return resource.dimension == Graphics::TextureDimension::k3D; }
    [[nodiscard]] bool Line() const { return resource.dimension == Graphics::TextureDimension::k1D || resource.dimension == Graphics::TextureDimension::k1DArray; }
    [[nodiscard]] std::uint32_t Samples() const noexcept { return std::max(resource.samples, 1u); }
    [[nodiscard]] VkImageView ShapedStorageView(std::uint32_t level, StorageShape shape, bool uintView, bool atomic, std::string& reason, std::uint32_t layer = 0, std::uint32_t guestFormat = 0, bool atomic64 = false);
    [[nodiscard]] VkImageView AttachmentView(VkFormat viewFormat, std::uint32_t level, std::uint32_t layer, std::uint32_t layers, std::string& reason);
    [[nodiscard]] std::shared_ptr<void> MetadataFramebuffer(VkRenderPass renderPass, VkFormat viewFormat, std::uint32_t layer);
    void SetMetadataFramebuffer(VkRenderPass renderPass, VkFormat viewFormat, std::uint32_t layer, std::shared_ptr<void> framebuffer);
    [[nodiscard]] bool Attachable() const { return attachable; }
    [[nodiscard]] VkImage Image() const { return image; }
    [[nodiscard]] const Graphics::Context& DeviceContext() const noexcept { return context; }
    [[nodiscard]] std::uintptr_t NativeImageHandle() const noexcept override { return reinterpret_cast<std::uintptr_t>(image); }
    [[nodiscard]] bool HasPendingClear() const noexcept override { return pendingClear.load(std::memory_order_acquire); }
    [[nodiscard]] VkFormat Format() const { return format; }
    [[nodiscard]] const Graphics::GuestTextureResource& Resource() const { return resource; }
    [[nodiscard]] const Graphics::SurfaceGeometry& Geometry() const { return geometry; }
    [[nodiscard]] bool Initialized() const { return initialized.load(std::memory_order_acquire); }
    [[nodiscard]] bool Matches(const Graphics::GuestTextureResource& other) const override;
    [[nodiscard]] bool MatchesShape(const Graphics::GuestTextureResource& other) const override;
    void Rebase(const Graphics::GuestTextureResource& other) override { resource = other; }
    void Recycle() override {
        initialized.store(false, std::memory_order_release);
        recycled.store(true, std::memory_order_release);
        pendingClear.store(false, std::memory_order_release);
        currentLayout.store(VK_IMAGE_LAYOUT_UNDEFINED, std::memory_order_release);
    }
    [[nodiscard]] bool TakeRecycled() { return recycled.exchange(false, std::memory_order_acq_rel); }
    [[nodiscard]] bool Compressed() const { return compressed; }
    void SetInitialized() {
        pendingClear.store(false, std::memory_order_release);
        initialized.store(true, std::memory_order_release);
    }
    void SetPendingClear(const VkClearColorValue& value) {
        pendingClearValue = value;
        pendingClear.store(true, std::memory_order_release);
    }
    [[nodiscard]] bool PendingClear() const { return pendingClear.load(std::memory_order_acquire); }
    bool TakePendingClear(VkClearColorValue& value) {
        if (!pendingClear.exchange(false, std::memory_order_acq_rel)) return false;
        value = pendingClearValue;
        return true;
    }
    void TransitionForAttachmentClear(VkCommandBuffer commands, VkImageLayout targetLayout = VK_IMAGE_LAYOUT_GENERAL);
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
    std::atomic<VkImageLayout> currentLayout{VK_IMAGE_LAYOUT_UNDEFINED};
    std::atomic<bool> initialized{false};
    std::atomic<bool> recycled{false};
    std::atomic<bool> pendingClear{false};
    VkClearColorValue pendingClearValue{};
    bool compressed = false;
    bool blockStorage = false;
    bool storageUsage = true;
    bool identity = false;
    std::array<VkFormat, 2> allowedFormats{};
    std::uint32_t allowedFormatCount = 0;
    std::mutex mutex;
    std::map<std::tuple<std::uint32_t, std::uint32_t, std::uint32_t, std::uint32_t, std::uint32_t, std::uint32_t, std::uint32_t, std::uint32_t>, VkImageView> views;
    std::map<std::tuple<std::uint32_t, std::uint32_t, std::uint32_t>, VkImageView> storageViews;
    std::map<std::tuple<std::uint32_t, std::uint32_t, bool, bool, std::uint32_t, std::uint32_t, bool>, VkImageView> shapedStorageViews;
    std::map<std::tuple<std::uint32_t, std::uint32_t, std::uint32_t, std::uint32_t>, VkImageView> attachmentViews;
    std::map<std::tuple<VkRenderPass, VkFormat, std::uint32_t>, std::shared_ptr<void>> metadataFramebuffers;
    bool attachable = false;
};

void CopyImageContent(const Graphics::Context& context, VkCommandBuffer commands, VkImage source, VkImage destination, std::uint32_t width, std::uint32_t height, std::uint32_t levels, std::uint32_t layers, std::uint32_t destinationLayer = 0);
void CopySurfaceContent(const Graphics::Context& context, VkCommandBuffer commands, VulkanSurface& source, VulkanSurface& destination, std::uint32_t levels, std::uint32_t layers, std::uint32_t destinationLayer = 0);

class VulkanSurfaceDevice final : public SurfaceDevice {
public:
    explicit VulkanSurfaceDevice(const Graphics::Context& context) : context(context) {}

    [[nodiscard]] std::shared_ptr<DeviceSurface> Create(const SurfaceKey& key, std::span<const std::uint32_t, 8> words, std::string& reason) override;
    [[nodiscard]] std::shared_ptr<DeviceSurface> CreateStorage(const SurfaceKey& key, std::span<const std::uint32_t, 8> words, std::string& reason) override;
    [[nodiscard]] std::shared_ptr<DeviceSurface> CreateFromResource(const SurfaceKey& key, const Graphics::GuestTextureResource& resource, std::string& reason) override;
    [[nodiscard]] std::shared_ptr<DeviceSurface> CreateFromResourceWithUsage(const SurfaceKey& key, const Graphics::GuestTextureResource& resource, bool requireStorage, std::string& reason) override;

private:
    const Graphics::Context& context;
};

}

#endif
