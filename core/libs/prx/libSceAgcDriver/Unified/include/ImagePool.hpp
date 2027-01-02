#ifndef CORE_LIBS_PRX_LIBSCEAGCDRIVER_UNIFIED_INCLUDE_IMAGEPOOL_HPP
#define CORE_LIBS_PRX_LIBSCEAGCDRIVER_UNIFIED_INCLUDE_IMAGEPOOL_HPP

#include "prx/libSceAgcDriver/Graphics/include/Context.hpp"
#include <chrono>
#include <cstdint>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <vector>

namespace AgcDriver::Unified::Images {

inline constexpr VkDeviceSize PoolBlockBytes = VkDeviceSize{64} << 20u;
inline constexpr VkDeviceSize PooledLimitBytes = VkDeviceSize{32} << 20u;
inline constexpr VkDeviceSize DefaultDedicatedSpareBytes = VkDeviceSize{256} << 20u;
inline constexpr VkDeviceSize DefaultVideoLimitBytes = VkDeviceSize{12800} << 20u;
inline constexpr VkDeviceSize FullLimitCardBytes = VkDeviceSize{11776} << 20u;
inline constexpr VkDeviceSize SmallCardReserveBytes = VkDeviceSize{1} << 30u;
inline constexpr VkDeviceSize ReliefStepBytes = VkDeviceSize{256} << 20u;
inline constexpr VkDeviceSize ReliefInPlayBytes = VkDeviceSize{64} << 20u;
inline constexpr VkDeviceSize IdleReliefInPlayBytes = VkDeviceSize{16} << 20u;
inline constexpr VkDeviceSize ReliefGrowthBytes = VkDeviceSize{128} << 20u;

enum class VideoPressure : std::uint32_t { None, Raised, High };

struct PooledMemory {
    VkDeviceMemory memory = VK_NULL_HANDLE;
    VkDeviceSize offset = 0;
    VkDeviceSize size = 0;
    std::uint32_t block = 0;
    bool dedicated = false;
    std::uint32_t memoryType = 0;
};

struct PoolCounts {
    std::uint64_t blocks = 0;
    std::uint64_t blockBytes = 0;
    std::uint64_t pooled = 0;
    std::uint64_t pooledBytes = 0;
    std::uint64_t dedicated = 0;
    std::uint64_t dedicatedBytes = 0;
    std::uint64_t spareBlocks = 0;
    std::uint64_t spareDedicated = 0;
    std::uint64_t spareDedicatedBytes = 0;
    std::uint64_t blocksAllocated = 0;
    std::uint64_t dedicatedAllocated = 0;
    std::uint64_t dedicatedReused = 0;
    std::uint64_t sparesReleased = 0;
    std::uint64_t bufferBytesReclaimed = 0;
    std::uint64_t pressureReliefs = 0;
};

class ImagePool {
public:
    explicit ImagePool(const Graphics::Context& context);
    ~ImagePool();
    ImagePool(const ImagePool&) = delete;
    ImagePool& operator=(const ImagePool&) = delete;

    [[nodiscard]] VkResult Allocate(const VkMemoryRequirements& requirements, std::uint32_t memoryType, PooledMemory& out, VkDeviceSize pooledLimit = PooledLimitBytes);
    void Free(const PooledMemory& allocation);
    [[nodiscard]] PoolCounts Counts() const;
    [[nodiscard]] VkDevice Device() const { return device; }
    [[nodiscard]] std::uint64_t ReleaseSpares();
    void RelieveInPlay();

private:
    struct Block {
        VkDeviceMemory memory = VK_NULL_HANDLE;
        std::uint32_t memoryType = 0;
        std::map<VkDeviceSize, VkDeviceSize> free;
        VkDeviceSize used = 0;
        VkDeviceSize largestFree = PoolBlockBytes;
    };

    struct SpareDedicated {
        VkDeviceMemory memory = VK_NULL_HANDLE;
        std::uint32_t memoryType = 0;
        VkDeviceSize size = 0;
    };

    [[nodiscard]] bool take(Block& block, VkDeviceSize size, VkDeviceSize alignment, VkDeviceSize& offset);
    static void giveBack(Block& block, VkDeviceSize offset, VkDeviceSize size);
    VkDeviceSize releaseSpares(bool synchronous = false);

    VkDevice device = VK_NULL_HANDLE;
    VkDeviceSize blockBytes = PoolBlockBytes;
    std::uint64_t spareLimit = 1;
    VkDeviceSize dedicatedSpareLimit = DefaultDedicatedSpareBytes;
    PFN_vkAllocateMemory allocateMemory = nullptr;
    PFN_vkFreeMemory freeMemory = nullptr;
    std::shared_ptr<const Graphics::Context> accountingContext;
    std::shared_ptr<Graphics::BufferPool> buffers;
    std::shared_ptr<const Graphics::Context> budgetContext;
    std::chrono::steady_clock::time_point lastRelief{};
    VkDeviceSize grownSinceRelief = 0;
    std::optional<std::uint32_t> imageMemoryType;
    bool reclaimIdle(VkDeviceSize bytes);
    void relieve(std::uint32_t memoryType, bool inPlay = false);
    void account(VkDeviceMemory memory, const VkMemoryAllocateInfo& allocation, const char* category);
    void reportMemory();
    mutable std::mutex mutex;
    std::vector<std::unique_ptr<Block>> blocks;
    std::vector<SpareDedicated> spareDedicated;
    PoolCounts counts;
};

[[nodiscard]] std::shared_ptr<ImagePool> PoolFor(const Graphics::Context& context);
void DrainDeferredFrees(VkDevice device);
[[nodiscard]] PoolCounts TotalPoolCounts();
[[nodiscard]] VkDeviceSize ReliefNeeded(VkDeviceSize budget, VkDeviceSize usage, VkDeviceSize limit);
[[nodiscard]] VkDeviceSize VideoLimitBytes();
[[nodiscard]] VkDeviceSize VideoLimitFor(VkDeviceSize card, VkDeviceSize limit);
[[nodiscard]] VideoPressure PressureOf(VkDeviceSize budget, VkDeviceSize usage, VkDeviceSize limit);
[[nodiscard]] VideoPressure CurrentVideoPressure();
[[nodiscard]] std::uint64_t TakeIdleReliefBytes();
struct PressureRelief {
    std::uint64_t bytes = 0;
    bool takesRecent = false;
};

[[nodiscard]] bool CardNearlyFull(VkDeviceSize budget, VkDeviceSize usage);
[[nodiscard]] PressureRelief TakePressureRelief();
void RelievePoolsInPlay();
[[nodiscard]] std::uint64_t ReleaseAllSpares();

}

#endif
