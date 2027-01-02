#ifndef CORE_LIBS_PRX_LIBSCEAGCDRIVER_UNIFIED_INCLUDE_RESIDENCYSERVICE_HPP
#define CORE_LIBS_PRX_LIBSCEAGCDRIVER_UNIFIED_INCLUDE_RESIDENCYSERVICE_HPP

#include "prx/libSceAgcDriver/Graphics/include/Context.hpp"
#include "prx/libSceAgcDriver/Unified/include/FastLock.hpp"
#include "prx/libSceAgcDriver/Unified/include/MappedPages.hpp"
#include "prx/libSceAgcDriver/Unified/include/ResidentUploads.hpp"
#include "prx/libSceAgcDriver/Unified/include/UploadScatter.hpp"
#include "prx/libSceAgcDriver/Unified/include/VulkanResidency.hpp"
#include "BdaAbi.hpp"
#include <array>
#include <atomic>
#include <condition_variable>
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
    std::vector<std::pair<std::uint64_t, std::uint64_t>> NoteMappingChanged(std::span<const std::pair<std::uint64_t, std::uint64_t>> spans);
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
    [[nodiscard]] bool Announced() const;
    [[nodiscard]] bool PendingOverlaps(const std::function<bool(std::uint64_t, std::uint64_t)>& overlaps) const;
    [[nodiscard]] bool PendingOverlapsRanges(std::span<const std::pair<std::uint64_t, std::uint64_t>> ranges, const std::function<bool(std::uint64_t, std::uint64_t)>& extra = {}, std::uint64_t* probes = nullptr) const;
    [[nodiscard]] std::optional<std::size_t> Record(VkCommandBuffer commands, std::vector<std::shared_ptr<void>>& kept, bool required = false);
    [[nodiscard]] bool BindsQueued() const noexcept { return bindsQueued.load(std::memory_order_acquire); }
    [[nodiscard]] VkResult FlushBinds(Graphics::Recorder* recorder, bool required = true);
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
    std::atomic<bool> detaching{false};
    std::atomic<std::uint32_t> activeReadBacks{0};
    std::mutex readBackDrainMutex;
    std::condition_variable readBackDrainCv;
    struct ReadBackGuard {
        ResidencyService* service = nullptr;
        explicit ReadBackGuard(ResidencyService& s) : service(&s) {
            service->activeReadBacks.fetch_add(1u, std::memory_order_acq_rel);
        }
        ~ReadBackGuard() {
            if (service != nullptr && service->activeReadBacks.fetch_sub(1u, std::memory_order_acq_rel) == 1u && service->detaching.load(std::memory_order_acquire)) {
                std::lock_guard g(service->readBackDrainMutex);
                service->readBackDrainCv.notify_all();
            }
        }
        ReadBackGuard(const ReadBackGuard&) = delete;
        ReadBackGuard& operator=(const ReadBackGuard&) = delete;
    };
    std::atomic<bool> preparesOffRecordMutex{false};
    std::atomic<bool> bindBlocked{false};
    std::atomic<VkResult> bindFailure{VK_SUCCESS};
    std::atomic<bool> pendingWork{false};
    std::atomic<bool> bindsQueued{false};
    PendingFilter pendingFilter;
    std::atomic<bool> refused{false};
    std::atomic<std::uint64_t> detaches{0};
    std::atomic<std::uint64_t> mappingInvalidations{0};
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
    [[nodiscard]] bool scattersLocked(std::vector<FlatUpload>& taken, std::vector<MaskedUpload>& masks);
    struct StagingRoom {
        std::shared_ptr<Graphics::Buffer> buffer;
        std::size_t offset = 0;
        bool shared = false;
    };
    [[nodiscard]] StagingRoom stagingRoom(std::size_t bytes);
    struct RoomPool {
        static constexpr std::size_t FewestIdle = 4;
        static constexpr std::size_t Most = 128;
        static constexpr std::uint32_t Supplies = 1024;

        SrwMutex mutex;
        std::vector<std::shared_ptr<Graphics::Buffer>> buffers;
        std::size_t next = 0;
        std::size_t asked = 0;
        std::size_t idle = FewestIdle;
        std::uint32_t supplies = 0;
        bool unusable = false;
    };
    [[nodiscard]] UploadRoom openRoom();
    void supplyRooms();
    std::size_t recordFromRooms(VkCommandBuffer commands, std::vector<std::shared_ptr<void>>& kept);
    RoomPool rooms;
    std::vector<UploadRoom> takenRoomsScratch;
    std::vector<FlatUpload> restUploadsScratch;
    std::uint64_t roomUploads = 0;
    std::uint64_t roomBytes = 0;
    std::uint32_t recordMasks(VkCommandBuffer commands, std::span<const MaskedUpload> masks, std::vector<std::shared_ptr<void>>& kept);
    std::shared_ptr<UploadScatter> scatter;
    bool scatterMade = false;
    std::uint64_t scatterJobs = 0;
    std::uint64_t scatterBlocks = 0;
    std::uint64_t scatterMasks = 0;
    std::uint64_t scatterOverlaps = 0;
    std::vector<FlatUpload> takenUploadsScratch;
    UploadByteSlab takenBytesScratch;
    std::vector<MaskedUpload> takenMasksScratch;
    UploadByteSlab takenMaskBytesScratch;
    struct KnownSpan {
        std::uint64_t handle = 0;
        std::uint64_t offset = 0;
        std::uint64_t address = 0;
    };
    void publishSegment(std::uint64_t base, std::uint64_t bytes, const DeviceBuffer& buffer);
    [[nodiscard]] KnownSpan knownSpan(std::uint64_t address, std::uint64_t size) const;
    [[nodiscard]] std::uint64_t knownAddress(std::uint64_t address, std::uint64_t size) const;
    void learnSpanLocked(std::uint64_t address, std::uint64_t size, std::uint64_t device) const;
    void renewMappedPagesLocked() const;
    bool learnMappedLocked(std::uint64_t chunk) const;
    mutable MappedPages mappedPages;
    mutable std::atomic<std::uint64_t> mappedCacheDetaches{0};
    mutable std::atomic<std::uint64_t> windowDevice{0};
    mutable std::atomic<std::uint64_t> windowHandle{0};
    std::array<std::atomic<std::uint64_t>, ShaderRecompiler::BdaAbi::MirrorSegmentSlots> segmentDevices{};
    std::array<std::atomic<std::uint64_t>, ShaderRecompiler::BdaAbi::MirrorSegmentSlots> segmentHandles{};
    std::array<std::atomic<std::uint64_t>, ShaderRecompiler::BdaAbi::MirrorSegmentSlots> segmentOffsets{};
};

}

#endif
