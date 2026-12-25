#ifndef CORE_LIBS_PRX_LIBSCEAGCDRIVER_UNIFIED_INCLUDE_RESIDENCYSERVICE_HPP
#define CORE_LIBS_PRX_LIBSCEAGCDRIVER_UNIFIED_INCLUDE_RESIDENCYSERVICE_HPP

#include "prx/libSceAgcDriver/Graphics/include/Context.hpp"
#include "prx/libSceAgcDriver/Unified/include/FastLock.hpp"
#include "prx/libSceAgcDriver/Unified/include/ResidentUploads.hpp"
#include "prx/libSceAgcDriver/Unified/include/VulkanResidency.hpp"
#include "BdaAbi.hpp"
#include <array>
#include <atomic>
#include <functional>
#include <map>
#include <span>
#include <memory>
#include <mutex>
#include <optional>
#include <shared_mutex>
#include <string>
#include <utility>
#include <vector>

namespace AgcDriver::Graphics {
class Buffer;
}

namespace AgcDriver::Unified {

class ResidencyService {
public:
    static ResidencyService& Get();
    static bool Enabled();
    static bool MirrorAddressing();
    static VkMemoryPropertyFlags ShaderReadMemory(const Graphics::Context& context, VkDeviceSize bytes);

    bool Attach(const Graphics::Context& context);
    [[nodiscard]] bool Attached() const;
    void Detach();
    void Add(std::uint64_t address, std::uint64_t size);
    void NoteDirty(std::span<const DirtyRange> ranges);
    void NoteDirtyUnlessWrittenAfter(std::span<const DirtyRange> ranges, std::uint64_t writtenSeq);
    bool Prepare(std::uint64_t address, std::uint64_t size);
    [[nodiscard]] std::optional<DeviceSpan> Translate(std::uint64_t address, std::uint64_t size) const;
    [[nodiscard]] std::uint64_t TranslateMapped(std::uint64_t address, std::uint64_t size) const;
    [[nodiscard]] std::pair<std::uint64_t, std::uint64_t> MappedPrefix(std::uint64_t address, std::uint64_t size) const;
    std::optional<DeviceSpan> Serve(std::uint64_t address, std::uint64_t size, std::span<const std::pair<std::uint64_t, std::uint64_t>> committed, std::uint64_t owner = 0, std::uint64_t ownerSize = 0);
    bool ServeFaultPage(std::uint64_t page, std::uint64_t allocation, std::uint64_t allocationBytes, std::span<const std::pair<std::uint64_t, std::uint64_t>> committed);
    void MapImports(std::uint64_t serial, std::shared_ptr<const std::vector<ShaderRecompiler::BdaAbi::Range>> ranges);
    [[nodiscard]] std::vector<std::uint64_t> UnmappedPages(std::uint64_t address, std::uint64_t size) const;
    [[nodiscard]] std::vector<std::uint64_t> UnmappedPagesIn(std::span<const std::pair<std::uint64_t, std::uint64_t>> ranges) const;
    [[nodiscard]] std::shared_ptr<Graphics::Buffer> MirrorTable() const;
    struct AsyncReadBack {
        std::uint32_t slot = ~std::uint32_t{0};
        std::vector<PendingUpload> pieces;
        std::size_t totalBytes = 0;
    };
    struct InlinePiece {
        std::uint64_t handle = 0;
        std::uint64_t offset = 0;
        std::uint64_t guest = 0;
        std::size_t size = 0;
        std::size_t stagingOffset = 0;
    };
    struct InlineReadBack {
        std::unique_ptr<Graphics::Buffer> staging;
        std::vector<InlinePiece> pieces;
        std::size_t totalBytes = 0;
    };
    std::vector<PendingUpload> ReadBack(std::span<const std::pair<std::uint64_t, std::uint64_t>> ranges);
    std::optional<AsyncReadBack> SubmitReadBack(std::span<const std::pair<std::uint64_t, std::uint64_t>> ranges);
    bool PollReadBack(AsyncReadBack& ticket, bool wait);
    std::optional<InlineReadBack> RecordInlineReadBack(const Graphics::Context& ctx, VkCommandBuffer commands, std::span<const std::pair<std::uint64_t, std::uint64_t>> ranges);
    void CompleteInlineReadBack(InlineReadBack& readBack);
    void ReleaseInlineReadBack(InlineReadBack& readBack);
    [[nodiscard]] bool Pending() const;
    [[nodiscard]] bool PendingOverlaps(const std::function<bool(std::uint64_t, std::uint64_t)>& overlaps) const;
    [[nodiscard]] bool PendingOverlapsRanges(std::span<const std::pair<std::uint64_t, std::uint64_t>> ranges, const std::function<bool(std::uint64_t, std::uint64_t)>& extra = {}, std::uint64_t* probes = nullptr) const;
    [[nodiscard]] std::optional<std::size_t> Record(VkCommandBuffer commands, std::vector<std::shared_ptr<void>>& kept, bool required = false);
    [[nodiscard]] VkResult BindFailure() const { return bindFailure.load(std::memory_order_acquire); }
    void AdvanceFrame();
    void SetKeep(Residency::Keep next);
    void SetBatchedBinds(bool enabled);
    [[nodiscard]] bool PreparesOffRecordMutex() const noexcept { return preparesOffRecordMutex.load(std::memory_order_acquire); }
    [[nodiscard]] bool ReadsOffGpuMutex() const;
    std::optional<DeviceSpan> MirrorSpan(std::uint64_t address, std::uint64_t size);
    [[nodiscard]] std::uint64_t Frame() const { return frame.load(std::memory_order_relaxed); }
    [[nodiscard]] std::uint64_t Detaches() const { return detaches.load(std::memory_order_acquire); }
    [[nodiscard]] std::uint64_t Removals() const;
    [[nodiscard]] std::uint64_t ReadBackBytes() const;
    [[nodiscard]] std::uint64_t BoundBytes() const;
    [[nodiscard]] std::uint64_t IdleBytes(std::uint64_t since) const;
    [[nodiscard]] std::uint64_t BoundWithin(std::vector<GuestSpan> spans) const;
    std::uint64_t ReleaseUnderImages(std::vector<GuestSpan> quiet, std::vector<GuestSpan> excluded);
    void NoteUse(std::uint64_t address, std::uint64_t size) const;
    std::uint64_t ReleaseIdle(std::uint64_t idleFrames, std::vector<GuestSpan> excluded, const std::function<bool(std::uint64_t, std::uint64_t)>& keeps);
    [[nodiscard]] std::vector<GuestSpan> UseSpans(std::uint64_t idleFrames, bool never) const;
    [[nodiscard]] std::string Line() const;

private:
    ResidencyService() = default;
    struct BindLock;
    std::shared_ptr<Graphics::Buffer> staging(std::size_t bytes);
    struct SpaceCommit {
        std::uint64_t address = 0;
        std::uint64_t size = 0;
        std::vector<std::pair<std::uint64_t, std::uint64_t>> committed;
    };

    void serveSpaces(std::span<const SpaceCommit> commits);
    void refreshPendingLocked();
    void prepareServedLocked(std::span<const DirtyRange> ranges, std::uint64_t now);
    bool claim(std::uint64_t address, std::uint64_t size, const char* user);
    void noteRefusal(const char* why, std::uint64_t address, std::uint64_t size);
    bool readOnSettleQueue(std::span<const PendingUpload> pieces, VkBuffer staging);

    mutable SrwMutex mutex;
    std::optional<Graphics::Context> context;
    std::unique_ptr<VulkanResidency> device;
    std::unique_ptr<Residency> ledger;
    Residency::Keep keep = nullptr;
    bool batchedBinds = false;
    std::uint64_t settleReadBacks = 0;
    std::uint64_t readBackFailures = 0;
    std::uint64_t spacesServed = 0;
    std::uint64_t spacesRefused = 0;
    std::uint64_t spaceBytes = 0;
    std::unique_ptr<ResidentUploads> uploads;
    std::shared_ptr<Graphics::Buffer> mirrorTable;
    std::uint64_t faultPagesServed = 0;
    std::uint64_t faultPagesRefused = 0;
    std::uint64_t readBacks = 0;
    std::uint64_t readBackBytes = 0;
    std::uint64_t readBackMissedBytes = 0;
    std::vector<std::pair<std::uint64_t, std::uint64_t>> queued;
    std::map<std::uint64_t, std::uint64_t> served;
    std::map<std::uint64_t, std::uint64_t> imageServed;
    std::uint64_t servedVersion = 1;
    std::uint64_t touchedFrame = 0;
    std::uint64_t imageReleases = 0;
    std::uint64_t idleReleases = 0;
    std::uint64_t idleReleasedBytes = 0;
    std::uint64_t imageReleasedBytes = 0;
    std::uint64_t importSerial = 0;
    std::array<std::pair<std::uint64_t, std::uint64_t>, 8> importStamps{};
    std::size_t importStampNext = 0;
    std::unique_ptr<std::atomic<std::uint32_t>[]> useStamps;
    std::size_t useGranules = 0;
    std::uint64_t importMaps = 0;
    std::uint64_t faultPagesMapped = 0;
    std::uint64_t serveRefusals = 0;
    std::uint64_t refusalLines = 0;
    std::uint64_t coveredSpans = 0;
    std::uint64_t ownerRanges = 0;
    std::atomic<std::uint64_t> frame{1};
    std::atomic<bool> attached{false};
    std::atomic<bool> preparesOffRecordMutex{false};
    std::atomic<bool> bindBlocked{false};
    std::atomic<VkResult> bindFailure{VK_SUCCESS};
    std::atomic<bool> pendingWork{false};
    std::atomic<bool> refused{false};
    std::atomic<std::uint64_t> detaches{0};
    std::uint64_t recordedUploads = 0;
    std::uint64_t recordedBytes = 0;
    std::vector<std::shared_ptr<Graphics::Buffer>> stagingPool;
    std::shared_ptr<Graphics::Buffer> activeStaging;
    std::size_t activeStagingOffset = 0;
    std::uint64_t stagingCreated = 0;
    std::uint64_t stagingReused = 0;
    std::mutex readBackStagingMutex;
    std::vector<std::unique_ptr<Graphics::Buffer>> readBackStagingPool;
    static constexpr std::size_t MaxAsyncReadBacks = 12;
    struct AsyncReadBackSlot {
        bool inUse = false;
        VkFence fence = VK_NULL_HANDLE;
        VkCommandBuffer commands = VK_NULL_HANDLE;
        std::unique_ptr<Graphics::Buffer> staging;
    };
    std::array<AsyncReadBackSlot, MaxAsyncReadBacks> asyncReadBackSlots{};
    std::unique_ptr<Graphics::Buffer> acquireReadBackStaging(std::size_t total);
    void releaseReadBackStaging(std::unique_ptr<Graphics::Buffer> buffer);
    void ensureSettleFunctions(const Graphics::Context& c);
    void recordReadBackCopies(VkCommandBuffer commands, PFN_vkCmdCopyBuffer copyFn, std::span<const PendingUpload> pieces, VkBuffer staging);
    std::vector<VkFence> settleFreeFences;
    std::vector<VkCommandBuffer> settleFreeCmds;
    PFN_vkAllocateCommandBuffers settleAllocateFn = nullptr;
    PFN_vkBeginCommandBuffer settleBeginFn = nullptr;
    PFN_vkCmdCopyBuffer settleCopyFn = nullptr;
    PFN_vkEndCommandBuffer settleEndFn = nullptr;
    PFN_vkCreateFence settleCreateFenceFn = nullptr;
    PFN_vkDestroyFence settleDestroyFenceFn = nullptr;
    PFN_vkResetFences settleResetFencesFn = nullptr;
    PFN_vkQueueSubmit settleQueueSubmitFn = nullptr;
    PFN_vkWaitForFences settleWaitForFencesFn = nullptr;
    PFN_vkGetFenceStatus settleGetFenceStatusFn = nullptr;
    PFN_vkFreeCommandBuffers settleFreeCmdFn = nullptr;
    PFN_vkCmdCopyBuffer cmdCopyBufferFn = nullptr;
    std::vector<VkBufferCopy> copyRegionsScratch;
    std::vector<FlatUpload> takenUploadsScratch;
    UploadByteSlab takenBytesScratch;
    void clearMappedCache() const;
    mutable std::array<std::atomic<std::uint64_t>, 65536> mappedChunkCache{};
    mutable std::atomic<std::uint64_t> mappedCacheUnbinds{0};
    mutable std::atomic<std::uint64_t> mappedCacheDetaches{0};
    mutable std::atomic<std::uint64_t> windowDevice{0};
};

}

#endif
