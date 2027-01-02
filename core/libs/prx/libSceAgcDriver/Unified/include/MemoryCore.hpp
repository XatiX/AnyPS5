#ifndef CORE_LIBS_PRX_LIBSCEAGCDRIVER_UNIFIED_INCLUDE_MEMORYCORE_HPP
#define CORE_LIBS_PRX_LIBSCEAGCDRIVER_UNIFIED_INCLUDE_MEMORYCORE_HPP

#include "prx/libSceAgcDriver/Unified/include/FastLock.hpp"
#include "prx/libSceAgcDriver/Unified/include/GpuWritten.hpp"
#include "prx/libSceAgcDriver/Unified/include/PageHashes.hpp"
#include "prx/libSceAgcDriver/Unified/include/PageTable.hpp"
#include "prx/libSceAgcDriver/Unified/include/Protector.hpp"
#include "prx/libSceAgcDriver/Unified/include/SideGate.hpp"
#include <array>
#include <atomic>
#include <utility>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <new>
#include <optional>
#include <shared_mutex>
#include <source_location>
#include <span>
#include <string>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace AgcDriver::Unified {

struct VertexPageHashes {
    struct Generation {
        std::uint64_t mapping = 0;
        std::uint64_t allocation = 0;
        std::uint64_t residency = 0;

        bool operator==(const Generation&) const = default;
    };
#ifdef __linux__
    using Words = std::array<std::uint64_t, PageBytes / sizeof(std::uint64_t)>;
    struct Entry {
        std::uint64_t page = 0;
        Generation generation;
        std::uint64_t hash = 0;
        Words words;
    };
    static constexpr std::size_t Slots = 1024;
    std::unique_ptr<Entry[]> entries{new (std::nothrow) Entry[Slots]};
#endif
    Generation generation;
    std::uint64_t hashed = 0;
    std::uint64_t reused = 0;
    std::uint64_t failed = 0;
};

void WriteFaultMessage(const char* format, ...);

struct MemoryCoreCounts {
    std::uint64_t writesOpened = 0;
    std::uint64_t hostWritesOpened = 0;
    std::uint64_t hostWritesLanded = 0;
    std::uint64_t mirrorAheadUploads = 0;
    std::uint64_t gpuOwnedFaults = 0;
    std::uint64_t foreignFaults = 0;
    std::uint64_t staleFaults = 0;
    std::uint64_t landedBytes = 0;
    std::uint64_t driverPagesSettled = 0;
    std::uint64_t driverDirtyPages = 0;
    std::uint64_t rearmedChanged = 0;
    std::uint64_t ownedPages = 0;
    std::uint64_t openBytes = 0;
    std::uint64_t faultsParked = 0;
    std::uint64_t faultsBypassed = 0;
    std::uint64_t faultsResolved = 0;
    std::uint64_t faultsOpenedStale = 0;
    std::uint64_t readAheadPages = 0;
    std::uint64_t ownedLandedBytes = 0;
    std::uint64_t parkNanoseconds = 0;
    std::uint64_t resolveWaits = 0;
    std::uint64_t resolveWaitNanoseconds = 0;
    std::uint64_t resolveReadNanoseconds = 0;
    std::uint64_t resolveReadPages = 0;
    std::uint64_t diffLandedBytes = 0;
    std::uint64_t diffUnchangedBytes = 0;
    std::uint64_t flushes = 0;
    std::uint64_t flushPendingBytes = 0;
    std::uint64_t hotLandedPages = 0;
    std::uint64_t preImages = 0;
    std::uint64_t unviewedBytes = 0;
    std::uint64_t unreadableHashes = 0;
    std::uint64_t gpuOnlyBytes = 0;
    std::uint64_t bypassLanded = 0;
    std::uint64_t smallReads = 0;
    std::uint64_t smallReadBytes = 0;
    std::uint64_t imageFaults = 0;
    std::uint64_t imageWriteFaults = 0;
    std::uint64_t pieceWrites = 0;
    std::uint64_t quietOwnedTakes = 0;
    std::uint64_t openTakes = 0;
    std::uint64_t openTakesCompared = 0;
    std::uint64_t openTakesDiffered = 0;
    std::uint64_t quietConsumes = 0;
    std::uint64_t ownedUnviewedBytes = 0;
    std::uint64_t diffChainedBytes = 0;
    std::uint64_t diffForeignBytes = 0;
    std::uint64_t faultCalls = 0;
    std::uint64_t faultNanoseconds = 0;
    std::uint64_t faultLockNanoseconds = 0;
    std::uint64_t faultTableNanoseconds = 0;
    std::uint64_t faultProtectNanoseconds = 0;
    std::uint64_t lockFreeWrites = 0;
    std::uint64_t aheadLandedPages = 0;
    std::uint64_t aheadReowned = 0;
    std::uint64_t quietRetakes = 0;
    std::uint64_t unchangedFaults = 0;
    std::uint64_t unchangedOpenPromotions = 0;
    std::uint64_t unchangedOpenRevocations = 0;
    std::uint64_t unwrittenOwnedReads = 0;
};

struct GpuWriteMark {
    std::vector<DirtyRange> owned;
    std::vector<DirtyRange> open;
    std::vector<DirtyRange> upload;
    std::uint64_t sequence = 0;
    bool hadEarlierWrite = false;
};

class CoreMutex {
public:
    CoreMutex() = default;
    CoreMutex(const CoreMutex&) = delete;
    CoreMutex& operator=(const CoreMutex&) = delete;
    void lock();
    bool try_lock();
    void unlock();
    static bool HeldByThisThread() noexcept;
    [[nodiscard]] std::uint32_t Waiting() const noexcept { return turns.Waiting(); }

private:
    LockTurns turns;
#ifdef _WIN32
    void* native = nullptr;
#else
    std::mutex native;
#endif
};

class MemoryCoreHold {
public:
    explicit MemoryCoreHold(CoreMutex& held, std::source_location site = std::source_location::current());
    ~MemoryCoreHold();
    MemoryCoreHold(const MemoryCoreHold&) = delete;
    MemoryCoreHold& operator=(const MemoryCoreHold&) = delete;
    static std::string Report();

private:
    CoreMutex& mutex;
    std::uint32_t line;
    std::int64_t started = 0;
};

class MemoryCoreTimedMutex {
public:
    explicit MemoryCoreTimedMutex(CoreMutex& held, std::source_location site = std::source_location::current());
    void lock();
    void unlock();
    bool try_lock();

private:
    CoreMutex& mutex;
    std::uint32_t line;
    std::int64_t started = 0;
};

class MemoryHost {
public:
    virtual ~MemoryHost() = default;
    virtual std::uint64_t Completed() = 0;
    virtual bool WaitFor(std::uint64_t serial) = 0;
    virtual bool ReadMirror(std::uint64_t address, std::span<std::byte> out) = 0;
    using Mapping = std::pair<std::uint64_t, std::uint64_t>;
    virtual Mapping CurrentMapping() { return {}; }
    virtual bool ReadFaultMirror(std::uint64_t address, std::span<std::byte> out) { return ReadMirror(address, out); }
    virtual bool ReadMirrorRanges(std::span<const DirtyRange> ranges, std::span<std::byte> out) {
        std::size_t offset = 0;
        for (const auto& range : ranges) {
            if (offset + range.size > out.size() || !ReadMirror(range.address, out.subspan(offset, static_cast<std::size_t>(range.size)))) return false;
            offset += static_cast<std::size_t>(range.size);
        }
        return true;
    }
    virtual std::byte* View(std::uint64_t address, std::size_t bytes) = 0;
    virtual std::byte* PatientView(std::uint64_t address, std::size_t bytes) { return View(address, bytes); }
    virtual std::byte* FaultView(std::uint64_t address, std::size_t bytes) { return PatientView(address, bytes); }
    virtual std::vector<DirtyRange> ViewedPieces(std::uint64_t address, std::uint64_t size) { return View(address, static_cast<std::size_t>(size)) != nullptr ? std::vector<DirtyRange>{{address, size}} : std::vector<DirtyRange>{}; }
    virtual bool FullyViewed(std::uint64_t address, std::uint64_t size) {
        if (size == 0) return false;
        const auto pieces = ViewedPieces(address, size);
        if (pieces.empty()) return false;
        auto cursor = address;
        for (const auto& piece : pieces) {
            if (piece.size == 0 || piece.address != cursor) return false;
            if (cursor != address && (cursor & (PageBytes - 1)) != 0) return false;
            cursor += piece.size;
        }
        return cursor == address + size;
    }
    virtual void Upload(std::uint64_t address, std::uint64_t size) = 0;
    virtual bool Bypass() = 0;
    virtual bool ImagePage(std::uint64_t) { return false; }
};

struct ConsumeHooks {
    void* context = nullptr;
    void (*begin)(void* context) = nullptr;
    void (*takesPages)(void* context, std::span<const std::uint64_t> pages) = nullptr;
    void (*takesRanges)(void* context, std::span<const DirtyRange> ranges) = nullptr;
};

class MemoryCore {
public:
    static constexpr std::uint64_t ReadAheadPages = 16;
    static constexpr std::uint64_t ReadAroundPages = 256;
    static constexpr std::size_t HotPages = 512;
    static constexpr std::uint32_t HotLifetime = 4096;
    static constexpr std::uint64_t SmallReadBytes = 256;
    static constexpr int ResolveAttempts = 8;
    static constexpr std::uint64_t UnviewedReports = 8;
    static constexpr std::uint64_t LandedDiffBudgetBytes = 32u * 1024u * 1024u;
    static constexpr std::size_t LandedPageLimit = static_cast<std::size_t>(LandedDiffBudgetBytes / PageBytes);
    static constexpr std::uint64_t DiffReports = 16;

    static MemoryCore& Get();

    static std::uint64_t& ThreadParkedNanoseconds() {
        static FastTlsScalar parked;
        return parked.Get();
    }
    static std::uint64_t& ThreadReadBackNanoseconds() {
        static FastTlsScalar readBack;
        return readBack.Get();
    }
    struct FlushCosts {
        std::uint64_t lockWait = 0;
        std::uint64_t staged = 0;
        std::uint64_t protect = 0;
    };

    class OpensOwnedReads {
    public:
        OpensOwnedReads();
        ~OpensOwnedReads();
        OpensOwnedReads(const OpensOwnedReads&) = delete;
        OpensOwnedReads& operator=(const OpensOwnedReads&) = delete;

    private:
        bool previous;
    };

    MemoryCore() = default;
    ~MemoryCore();
    MemoryCore(const MemoryCore&) = delete;
    MemoryCore& operator=(const MemoryCore&) = delete;

    bool Install();
    void Uninstall();
    void SetStagedHashes(bool enabled);
    void StageBusy(std::uint64_t address, std::span<const std::byte> bytes);
    [[nodiscard]] bool TakeCompared(std::uint64_t address, std::span<std::byte> read);
    [[nodiscard]] std::uint64_t UploadReadStamp(std::uint64_t address, std::uint64_t size) const;
    void SettleUploadRead(std::uint64_t address, std::span<std::byte> read, std::uint64_t stamp) { settleRead(address, read, stamp, StoredBytes::FromMemory); }
    void SettleCardRead(std::uint64_t address, std::span<std::byte> read, std::uint64_t stamp) { settleRead(address, read, stamp, StoredBytes::FromCopy); }
    void SettleUnmirrored(std::uint64_t address, std::uint64_t size);
    void ForgetBusy(std::uint64_t address, std::uint64_t size);
    void Register(std::uint64_t address, std::uint64_t size);
    void Reserve(std::uint64_t address, std::uint64_t size);
    void OpenWhole(std::uint64_t address, std::uint64_t size) { pages.OpenWhole(address, size); }
    void MarkDrawn(std::uint64_t address, std::uint64_t size) {
        if (!pages.MarkDrawn(address, size) || !pages.HasBusyIn(address, size)) return;
        pages.ClearBusyChecked(address, size);
        BumpStateEpoch();
    }
    void ClearDrawn(std::uint64_t address, std::uint64_t size) { pages.ClearDrawn(address, size); }
    void ClearWhole(std::uint64_t address, std::uint64_t size) { pages.ClearWhole(address, size); }
    void MakeResident(std::uint64_t address, std::uint64_t size);
    [[nodiscard]] bool OwnedBy(std::uint64_t address, std::uint64_t size) const { return pages.OwnedBy(address, size); }
    static bool TryCopyGuest(std::uint64_t address, void* destination, std::size_t bytes);
    void Unregister(std::uint64_t address, std::uint64_t size);
    void LandBeforeUnmap(std::uint64_t address, std::uint64_t size);
    struct DeferredConsumeWork {
        std::vector<ProtectionChange> changes;
        std::vector<DirtyRange> notifyRanges;
        const char* watchLabel = nullptr;
    };
    struct ConsumeWalk {
        ConsumeSlice slice;
        EarlyChecks early;
        std::size_t earlyAt = 0;
    };
    std::vector<DirtyRange> ConsumeDirty(DeferredConsumeWork* deferred = nullptr, const ConsumeHooks& hooks = {}, ConsumeWalk* walk = nullptr);
    void LetWaitersPass();
    static std::string ConsumeReport();
    std::vector<DirtyRange> ConsumeDirtyQuick();
    std::vector<DirtyRange> ConsumeDirtyIn(std::span<const std::pair<std::uint64_t, std::uint64_t>> spans, VertexPageHashes* vertex = nullptr, DeferredConsumeWork* deferred = nullptr, std::uint64_t busyFloor = 0u, const ConsumeHooks& hooks = {}, bool* lockTaken = nullptr);
    void FinishConsume(const DeferredConsumeWork& deferred);
    void NotifyConsume(const DeferredConsumeWork& deferred);
    void StoreHashes(std::span<const ProtectionChange> changes);
    std::uint64_t BumpCheckEpoch() {
        consumeEpoch.fetch_add(1, std::memory_order_release);
        return busyCheckEpoch.fetch_add(1, std::memory_order_acq_rel) + 1u;
    }
    void BumpConsumeEpoch() {
        const auto epoch = BumpCheckEpoch();
        for (auto prev = busyFloorEpoch.load(std::memory_order_relaxed); prev < epoch && !busyFloorEpoch.compare_exchange_weak(prev, epoch, std::memory_order_release, std::memory_order_relaxed);) {
        }
    }
    void NoteSubmissionEpoch(std::uint64_t submission);
    [[nodiscard]] std::uint64_t SubmissionEpochOf(std::uint64_t submission) const;
    [[nodiscard]] std::uint64_t QuietWaitFloor(std::uint64_t submission, std::uint64_t address, std::size_t bytes, std::uint64_t labelFloor, bool allowSubmission = true) const;
    void NoteCollected(std::uint64_t epoch, std::uint64_t sharedStamp = 0) {
        if (sharedStamp != 0u) {
            std::lock_guard lock(collectedStampMutex);
            if (epoch > collectedStampEpoch.load(std::memory_order_relaxed)) {
                collectedStampSeq.fetch_add(1u, std::memory_order_release);
                collectedStampEpoch.store(epoch, std::memory_order_relaxed);
                collectedSharedStamp.store(sharedStamp, std::memory_order_relaxed);
                collectedStampSeq.fetch_add(1u, std::memory_order_release);
            }
        }
        for (auto held = collectedEpoch.load(std::memory_order_relaxed); held < epoch && !collectedEpoch.compare_exchange_weak(held, epoch, std::memory_order_release, std::memory_order_relaxed);) {
        }
    }
    [[nodiscard]] std::uint64_t CollectedEpoch() const { return collectedEpoch.load(std::memory_order_acquire); }
    class RecordingSubmission {
    public:
        explicit RecordingSubmission(std::uint64_t submission, std::uint64_t handedFloor = 0);
        ~RecordingSubmission() { recordingEpoch().Get() = 0u; }
        RecordingSubmission(const RecordingSubmission&) = delete;
        RecordingSubmission& operator=(const RecordingSubmission&) = delete;
    };
    void BumpStateEpoch() { consumeEpoch.fetch_add(1, std::memory_order_release); }
    void InvalidateBusyCheckedIn(std::uint64_t address, std::uint64_t size) {
        pages.NoteHostWrite(address, size, BusyCheckEpoch());
        if (size != 0u && pages.HasBusyCheckedIn(address, size)) pages.ClearBusyChecked(address, size);
        BumpStateEpoch();
    }
    [[nodiscard]] std::uint64_t ConsumeEpoch() const { return consumeEpoch.load(std::memory_order_acquire); }
    [[nodiscard]] std::uint64_t BusyFloorEpoch() const { return busyFloorEpoch.load(std::memory_order_acquire); }
    [[nodiscard]] std::uint64_t BusyCheckEpoch() const { return busyCheckEpoch.load(std::memory_order_acquire); }
    [[nodiscard]] static std::uint64_t RecordingEpoch() { return recordingEpoch().Get(); }
    [[nodiscard]] std::uint64_t BusyCheckFloor() const {
        const auto recording = recordingEpoch().Get();
        return recording == 0u ? BusyCheckEpoch() : std::max(recording, busyFloorEpoch.load(std::memory_order_acquire));
    }
    [[nodiscard]] std::uint64_t WriteFaultEpoch() const noexcept { return writeFaultEpoch.load(std::memory_order_acquire); }
    void AdvanceFrame();
    void MarkGpuOwned(std::uint64_t address, std::uint64_t size);
    bool HandleFault(std::uint64_t address, bool write);
    bool PrepareHostWrite(std::uint64_t address, std::uint64_t size);
    // Before a host read that keeps its bytes: lands what can land, lets the fault path open or wait out
    // the rest, and is false while a page of the range stays GPU-owned (a failed mirror read).
    bool PrepareHostRead(std::uint64_t address, std::uint64_t size);
    [[nodiscard]] bool TryReadUnwrittenOwned(std::uint64_t address, void* destination, std::size_t size) const;
    void BeginViewWrite() noexcept {
        viewWriteActive.fetch_add(1u, std::memory_order_acq_rel);
        viewWriteSeq.fetch_add(1u, std::memory_order_release);
    }
    void EndViewWrite() noexcept {
        viewWriteSeq.fetch_add(1u, std::memory_order_release);
        viewWriteActive.fetch_sub(1u, std::memory_order_acq_rel);
    }
    enum class FastHostWrite : std::size_t { Ready, Opened, GpuOwned, Shared, Locked, Raced, Count };
    bool TryPrepareHostWrite(std::uint64_t address, std::uint64_t size);
    void NoteHostWriteBegin(std::uint64_t address, std::uint64_t size);
    // A host write the kernel carries out lands without a fault even in a page a consume closed meanwhile,
    // so its end reopens what a consume could have read too early.
    void FinishHostWrite(std::uint64_t address, std::uint64_t size);
    [[nodiscard]] std::uint64_t HostWritesReopened() const { return hostWritesReopened.load(std::memory_order_relaxed); }
    [[nodiscard]] std::array<std::uint64_t, static_cast<std::size_t>(FastHostWrite::Count)> FastHostWriteCounts() const;
    bool OpenCleanForImport(std::uint64_t address, std::uint64_t size);
    void LandGpuWrite(std::uint64_t address, std::span<const std::byte> bytes, void* view = nullptr, std::uint64_t serial = 0u);
    void CollectWrites(std::uint64_t address, std::uint64_t size, PageTable::WrittenRun written, void* context);
    std::vector<DirtyRange> NoteDriverWrite(std::uint64_t address, std::uint64_t size, std::uint64_t storedAddress, std::uint64_t storedSize);
    void SetHost(MemoryHost* next);
    [[nodiscard]] std::uint64_t CompletedSerial() const {
        auto* current = host.load(std::memory_order_acquire);
        return current != nullptr ? current->Completed() : 0u;
    }
    [[nodiscard]] bool TryNotePlaneWrites(std::span<const DirtyRange> planes, std::uint64_t serial);
    GpuWriteMark NoteGpuWrite(std::uint64_t address, std::uint64_t size, std::uint64_t serial, bool takeDirty = true);
    void NoteLandedGpuWrite(std::uint64_t address, std::uint64_t size, std::uint64_t serial);
    void ReleaseLandedWrite(std::uint64_t address, std::uint64_t size, std::uint64_t sequence);
    std::uint64_t NoteWrittenBytes(std::uint64_t address, std::uint64_t size, std::uint64_t serial);
    std::uint64_t NoteStoredBytes(std::uint64_t address, std::span<const std::byte> before, std::uint64_t serial);
    void ReleaseStoredBytes(std::uint64_t address, std::uint64_t size, std::uint64_t sequence);
    void TrackGpuShared(std::uint64_t address, std::uint64_t size);
    struct SharedFaultCounts {
        std::uint64_t faults = 0;
        std::uint64_t pages = 0;
        std::uint64_t comparedReads = 0;
        std::uint64_t lockedReads = 0;
    };
    [[nodiscard]] SharedFaultCounts SharedFaults() const;
    void NoteMirrorAhead(std::uint64_t address, std::uint64_t size);
    void NoteStoredBeside(std::uint64_t address, std::uint64_t size);
    void NoteStoredBeside(std::span<const std::pair<std::uint64_t, std::uint64_t>> stored);
    struct StorePart {
        std::uint64_t address = 0;
        std::byte* view = nullptr;
        std::span<const std::byte> bytes;
    };
    [[nodiscard]] std::size_t StoreParts(std::span<const StorePart> parts);
    [[nodiscard]] bool HoldsStoredBeside(std::uint64_t address, std::uint64_t size);
    void LandDiff(std::uint64_t address, std::span<const std::byte> before, std::span<const std::byte> after, std::uint64_t serial, bool pipelined = false);
    void FlushGpuWrites(std::uint64_t address, std::uint64_t size);
    bool SettleGpuWrites(std::uint64_t address, std::uint64_t size);
    [[nodiscard]] bool GpuWritesPending(std::uint64_t address, std::uint64_t size) const;
    [[nodiscard]] std::uint64_t WriterAwaited(std::uint64_t address) const;
    [[nodiscard]] bool LandsLater(std::uint64_t address, std::uint64_t size);
    struct MirrorPiece {
        std::uint64_t address = 0;
        std::span<const std::byte> bytes;
    };
    void LandAhead();
    struct AheadPages {
        std::vector<std::uint64_t> pages;
        GpuWritten::Snapshot snapshot;
        std::pair<std::uint64_t, std::uint64_t> mapping{};
        auto begin() const { return pages.begin(); }
        auto end() const { return pages.end(); }
    };
    [[nodiscard]] AheadPages TakeLandAheadPages();
    [[nodiscard]] AheadPages TakeHotPagesForBatch(std::uint64_t batchSerial);
    [[nodiscard]] bool HasHotPages() const noexcept;
    void ApplyLandAhead(const AheadPages& due, std::span<const MirrorPiece> pieces);
    struct BlockLanding {
        std::vector<std::uint64_t> blocks;
        std::uint64_t bytes = 0;
        std::uint64_t overBudget = 0;
        std::uint64_t reowned = 0;
    };
    BlockLanding LandAheadBlocks(std::span<const std::uint64_t> blocks, std::uint64_t blockBytes, std::uint64_t budgetBytes);
    void LandOpened();
    struct WriteBackCopy {
        std::uint64_t page = 0;
        std::uint32_t slot = 0;
    };
    static constexpr std::uint32_t WriteBackSlots = 4096;
    static constexpr std::uint32_t WriteBackLifetime = 1024;
    static constexpr std::uint32_t NoWriteBackSlot = ~std::uint32_t{0};
    static constexpr std::uint64_t WriteBackNoteBytes = 16u * PageBytes;
    static constexpr std::size_t WriteBackNotePages = 128u;
    void SetWriteBackStaging(const std::byte* bytes, std::function<void()> invalidate);
    [[nodiscard]] std::vector<WriteBackCopy> TakeWriteBacks(std::uint64_t serial);
    void DropWriteBack(std::uint64_t page, std::uint64_t serial);
    void LandStagedPages(std::span<const std::uint64_t> stagedPages, std::uint64_t serial);
    struct WriteBackTally {
        std::uint64_t copied = 0;
        std::uint64_t landed = 0;
        std::array<std::uint64_t, 4> missed{};
        std::uint64_t slotsUsed = 0;
    };
    [[nodiscard]] WriteBackTally WriteBackCounts();
    [[nodiscard]] std::vector<DirtyRange> WithoutGpuWritten(std::span<const DirtyRange> ranges) const;
    [[nodiscard]] GpuWritten& Written() { return written; }
    [[nodiscard]] PageTable& Pages() { return pages; }
    [[nodiscard]] Protector& Protection() { return protector; }
    [[nodiscard]] MemoryCoreCounts Counts() const;

private:
    struct Parked {
        std::uint64_t page = 0;
        bool write = false;
        bool done = false;
        bool opened = false;
        std::uint16_t faultOffset = 0;
        bool trackSubpage = true;
    };
    struct Hot {
        std::uint64_t page = 0;
        std::uint32_t life = 0;
    };

    static bool hashBytes(const std::byte* data, std::uint64_t& hash, bool guarded = false);
#ifdef __linux__
    static bool readVertexHash(VertexPageHashes& cache, std::uint64_t page, std::uint64_t& hash);
#endif
    static bool tryPageHash(std::uint64_t page, std::uint64_t& hash, Protector::ProbeWalk* walk = nullptr, bool guarded = false);
    static bool tryCopyGuest(std::uint64_t address, void* destination, std::size_t bytes);
    static bool tryStoreGuest(std::uint64_t destination, const void* source, std::size_t bytes);
    static bool readableHash(std::uint64_t page, std::uint64_t& hash);
    bool pageReadableCached(std::uint64_t address, std::uint64_t& okBegin, std::uint64_t& okEnd);
    void storeHashes(std::span<const ProtectionChange> changes);
    void reopenRacedDirty(std::span<const ProtectionChange> changes);
    bool rehash(std::uint64_t page, bool proven);
    bool rehash(std::uint64_t page, bool proven, std::uint64_t& okBegin, std::uint64_t& okEnd, int readableHint = -1, VertexPageHashes* vertex = nullptr, Protector::ProbeWalk* walk = nullptr, bool* unreadable = nullptr, bool* skipped = nullptr, bool guarded = false, std::shared_lock<SrwMutex>* busySharedLock = nullptr);
    bool rehashKnown(std::uint64_t page, bool proven, std::uint64_t hash, std::shared_lock<SrwMutex>* busySharedLock = nullptr);
    bool changedSinceHashed(std::uint64_t page, std::uint64_t& okBegin, std::uint64_t& okEnd, bool guarded = false);
    [[nodiscard]] bool copiesWithoutProbe(std::uint64_t page) const;
    std::vector<DirtyRange> narrowShared(std::vector<DirtyRange> ranges, bool useView = false);
    std::vector<DirtyRange> withoutUnlandedWrites(std::vector<DirtyRange> ranges);
    std::vector<DirtyRange> withoutQuietOpen(std::vector<DirtyRange> ranges);
    void pollWatchedRuns(std::span<const DirtyRange> runs, std::vector<DirtyRange>& dirtyRanges, std::vector<ProtectionChange>& fallbackRearm, const ConsumeHooks& hooks = {});
    void applyLandAhead(std::span<const std::uint64_t> due, std::span<const MirrorPiece> pieces, GpuWritten::Snapshot snapshot, std::pair<std::uint64_t, std::uint64_t> mapping = {});
    void tryPromoteToWatch(std::vector<ProtectionChange>& changes);
    bool handleFault(std::uint64_t address, bool write, bool trackSubpage);
    bool resolveOwnedFault(std::uint64_t address, bool write, bool trackSubpage = true);
    bool resolvePage(std::uint64_t page, bool write, std::span<const std::uint16_t> faultOffsets = {});
    void takeViewed(GpuWriteMark& mark, std::uint64_t address, std::uint64_t size, bool takeDirty);
    void compareOpenTake(std::uint64_t address, std::uint64_t size, const GpuTake& take, bool wasRegistered);
    void dropEarlierWrites(GpuWriteMark& mark, const std::vector<WrittenRange>& earlier);
    void leaveUnviewed(GpuWriteMark& mark, std::uint64_t address, std::uint64_t size, MemoryHost* current);
    void landDiffThrough(std::byte* view, std::uint64_t generation, MemoryHost::Mapping mappingBefore, std::uint64_t address, std::span<const std::byte> before, std::span<const std::byte> after, std::uint64_t serial, MemoryHost& current, bool pipelined = false);
    void landGpuWriteThrough(std::uint64_t address, std::byte* view, std::span<const std::byte> bytes, std::uint64_t serial, std::uint64_t generation);
    void landWholePageThrough(std::uint64_t page, std::byte* view, const std::byte* data, std::uint64_t serial, std::uint64_t generation);
    void recordLandedRange(std::uint64_t address, const std::byte* view, std::span<const std::byte> data, std::uint64_t serial, std::uint64_t generation);
    void recordLandedPage(std::uint64_t page, const std::byte* view, const std::byte* data, std::uint64_t serial, std::uint64_t generation);
    void evictLandedPagesIfNeeded();
    void takeOpenPieces(std::uint64_t address, std::uint64_t bytes, std::uint64_t serial);
    void openWithPreImage(std::uint64_t page, std::byte* preResolvedView = nullptr);
    void keepSharedPreImage(std::uint64_t page);
    struct CleaningScope {
        explicit CleaningScope(MemoryCore& owner) : core(owner) { core.cleaningsStarted.fetch_add(1, std::memory_order_seq_cst); }
        ~CleaningScope() { core.cleaningsFinished.fetch_add(1, std::memory_order_seq_cst); }
        CleaningScope(const CleaningScope&) = delete;
        CleaningScope& operator=(const CleaningScope&) = delete;
        MemoryCore& core;
    };
    [[nodiscard]] bool isSharedPage(std::uint64_t page) const noexcept { return pages.SharedPage(page); }
    [[nodiscard]] bool anySharedPage() const noexcept { return sharedPageCount.load(std::memory_order_acquire) != 0u; }
    struct OpenCandidate {
        std::uint64_t page = 0;
        std::uint64_t begin = 0;
        std::uint64_t end = 0;
    };
    std::uint64_t applyLandOpenPieces(MemoryHost& current, std::uint64_t page, std::uint64_t begin, std::uint64_t end, std::span<const std::byte> mirror, GpuWritten::Snapshot snapshot, MemoryHost::Mapping mapping, bool staged, std::uint64_t landedSerial);
    std::uint64_t landOpenBatch(MemoryHost& current, std::span<const OpenCandidate> candidates, std::uint64_t completed, bool notesWriteBack, std::uint64_t& pendingBytes);
    std::uint64_t landOpenPieces(std::uint64_t page, std::uint64_t completed, std::uint64_t begin, std::uint64_t end, bool notesWriteBack = false);
    void noteHot(std::uint64_t page);
    void unlinkWriteBackLru(std::uint32_t slot) noexcept;
    void pushFrontWriteBackLru(std::uint32_t slot, std::uint64_t page) noexcept;
    void touchWriteBackLru(std::uint32_t slot) noexcept;
    void noteWriteBack(std::uint64_t page);
    const std::byte* stagedPage(std::uint64_t page, std::uint64_t completed);
    void applyStagedReclaimChanges(std::vector<ProtectionChange>& changes);
    bool landStaged(std::uint64_t page, std::uint64_t completed, MemoryHost& current, bool write = false, bool fromFault = false, std::span<const std::uint16_t> faultOffsets = {}, std::byte* preResolvedView = nullptr, std::vector<ProtectionChange>* deferredChanges = nullptr);
    void resolverLoop();
    [[nodiscard]] EarlyCheck compareStored(std::uint64_t page, std::uint64_t hash) const;
    void checkBusyEarly(EarlyChecks& early, bool onlyRead);

    CountedMutex hashMutex;
    SrwMutex collectMutex;
    CoreMutex mutex;
    PageTable pages;
    SrwMutex busyMutex;
    bool stagedHashes = false;
    std::atomic<bool> stagedHashesActive{false};
    std::atomic<std::size_t> busyHashCount{0};
    static constexpr std::size_t BusyFilterWords = 4096;
    std::array<std::atomic<std::uint64_t>, BusyFilterWords> busyFilter{};
    PageHashes busyHashes;
    static constexpr std::size_t FastCacheSlots = 32768u;
    static constexpr unsigned FastCacheShift = 49u;
    struct ReadablePageEntry {
        std::uint64_t page = 0;
        std::uint64_t gen = 0;
        std::uint64_t allocGen = 0;
        std::uint64_t mapGen = 0;
    };
    std::array<ReadablePageEntry, FastCacheSlots> readablePageFast{};
    std::atomic<std::uint64_t> consumeEpoch{1};
    struct SubmissionEpoch {
        std::atomic<std::uint64_t> submission{0};
        std::atomic<std::uint64_t> epoch{0};
        std::atomic<std::uint64_t> sharedStamp{0};
    };
    static constexpr std::size_t SubmissionEpochSlots = 4096u;
    std::atomic<std::uint64_t> busyCheckEpoch{1};
    std::atomic<std::uint64_t> busyFloorEpoch{1};
    std::atomic<std::uint64_t> collectedEpoch{0};
    mutable SrwMutex collectedStampMutex;
    std::atomic<std::uint64_t> collectedStampSeq{0};
    std::atomic<std::uint64_t> collectedStampEpoch{0};
    std::atomic<std::uint64_t> collectedSharedStamp{0};
    static FastTlsScalar& recordingEpoch();
    [[nodiscard]] std::uint64_t firstWriteEpoch() const;
    std::array<SubmissionEpoch, SubmissionEpochSlots> submissionEpochs{};
    std::atomic<std::uint64_t> writeFaultEpoch{1};
    std::unordered_map<std::uint64_t, std::uint64_t> collectHashes;
    std::atomic<std::uint64_t> readableGen{0};
    std::vector<ProtectionChange> consumeChangesScratch;
    std::vector<std::uint8_t> consumeBatchReadableScratch;
    std::vector<std::uint64_t> consumeBatchAddrsScratch;
    std::vector<std::size_t> consumeBatchIndicesScratch;
    std::vector<std::uint8_t> consumeBatchOutScratch;
    std::vector<DirtyRange> consumeWatchedScratch;
    std::vector<ProtectionChange> consumeFallbackScratch;
    Protector protector;
    GpuWritten written;
    std::atomic<MemoryHost*> host{nullptr};
    std::unordered_map<std::uint64_t, std::vector<std::byte>> preImages;
    std::atomic<std::size_t> activePreImages{0};
    struct LandedSerialSpan {
        std::uint16_t begin = 0;
        std::uint16_t end = 0;
        std::uint64_t serial = 0;
    };
    struct LandedPage {
        std::array<std::byte, PageBytes> bytes{};
        std::array<std::uint64_t, PageBytes / 64u> valid{};
        std::vector<LandedSerialSpan> serials;
        std::uintptr_t view = 0;
        std::uint64_t generation = 0;
        std::uint64_t useOrder = 0;

        [[nodiscard]] std::uint64_t serialAt(std::uint16_t offset) const;
        [[nodiscard]] bool hasSerialAbove(std::uint16_t begin, std::uint16_t end, std::uint64_t serial) const;
        void recordSerial(std::uint16_t begin, std::uint16_t end, std::uint64_t serial);
        void clearSerial(std::uint16_t begin, std::uint16_t end);
    };
    std::unordered_map<std::uint64_t, LandedPage> landedPages;
    std::uint64_t landedPageClock = 0;
    struct StoredBefore {
        std::vector<std::byte> bytes;
        std::uint64_t sequence = 0;
    };
    std::atomic<std::uint64_t> sharedFaults{0};
    std::atomic<std::uint64_t> comparedReads{0};
    std::atomic<std::uint64_t> lockedReads{0};
    std::atomic<std::uint64_t> compares{0};
    std::atomic<std::uint64_t> sharedPageCount{0};
    std::array<std::atomic<std::uint64_t>, static_cast<std::size_t>(FastHostWrite::Count)> fastHostWrites{};
    using PageImages = std::unordered_map<std::uint64_t, std::vector<std::byte>>;
    struct OpenedImage {
        OpenedImage* next = nullptr;
        std::uint64_t page = 0;
        std::vector<std::byte> bytes;
    };
    void keepOpenedImage(std::uint64_t page);
    enum class StoredBytes : std::uint8_t { FromMemory, FromCopy };
    void settleRead(std::uint64_t address, std::span<std::byte> read, std::uint64_t stamp, StoredBytes stored);
    void readCompared(std::uint64_t page, std::uint64_t address, std::span<std::byte> read, StoredBytes storedFrom);
    [[nodiscard]] PageImages& sharedImages();
    void closePages(std::span<const ProtectionChange> changes);
    PageImages sharedPreImages;
    std::atomic<OpenedImage*> openedImages{nullptr};
    SideGate imageGate;
    std::unordered_map<std::uint64_t, std::vector<std::pair<std::size_t, std::size_t>>> landedInShared;
    std::vector<DirtyRange> quietOpen;
    std::vector<std::uint64_t> changedOpenScratch;
    std::atomic<std::uint64_t> cleaningsStarted{0};
    std::atomic<std::uint64_t> cleaningsFinished{0};
    std::atomic<std::uint64_t> hostWritesReopened{0};
    mutable SrwMutex storedMutex;
    std::map<std::uint64_t, StoredBefore> storedBefore;
    std::vector<Hot> hot;
    std::atomic<std::size_t> hotCount{0};
    using DwordMask = std::array<std::uint64_t, 16>;
    std::unordered_map<std::uint64_t, std::uint32_t> unchangedFaultStreak;
    std::unordered_map<std::uint64_t, DwordMask> watchedUnchangedDwords;
    struct WriteBack {
        std::uint32_t slot = 0;
        std::uint32_t life = 0;
        std::uint64_t serial = 0;
        std::uint64_t inFlightSerial = 0;
        GpuWritten::Snapshot snapshot{};
        MemoryHost::Mapping mapping{};
        MemoryHost* source = nullptr;
        std::byte* view = nullptr;
    };
    struct WriteBackLruNode {
        std::uint64_t page = 0;
        std::uint32_t prev = NoWriteBackSlot;
        std::uint32_t next = NoWriteBackSlot;
    };
    std::unordered_map<std::uint64_t, WriteBack> writeBacks;
    std::array<WriteBackLruNode, WriteBackSlots> writeBackLru{};
    std::uint32_t writeBackHead = NoWriteBackSlot;
    std::uint32_t writeBackTail = NoWriteBackSlot;
    std::atomic<std::size_t> writeBackCount{0};
    std::atomic<std::uint64_t> lastGpuWriteSerial{0};
    std::vector<std::uint32_t> freeWriteBackSlots;
    const std::byte* writeBackBytes = nullptr;
    std::function<void()> writeBackInvalidate;
    std::atomic<std::uint64_t> writeBackCopies{0};
    std::atomic<std::uint64_t> writeBackLanded{0};
    std::array<std::atomic<std::uint64_t>, 4> writeBackMisses{};
    std::mutex parkMutex;
    std::condition_variable parkSignal;
    std::deque<Parked*> parked;
    std::thread resolver;
    bool resolverStarted = false;
    bool resolverStop = false;
    std::thread::id resolverThread;
    std::atomic<std::uint64_t> writesOpened{0};
    std::atomic<std::uint64_t> hostWritesOpened{0};
    std::atomic<std::uint64_t> hostWritesLanded{0};
    std::atomic<std::uint64_t> mirrorAheadUploads{0};
    std::atomic<std::uint64_t> gpuOwnedFaults{0};
    std::atomic<std::uint64_t> foreignFaults{0};
    std::atomic<std::uint64_t> staleFaults{0};
    std::atomic<std::uint64_t> landedBytes{0};
    std::atomic<std::uint64_t> keptGpuPages{0};
    std::atomic<std::uint64_t> uploadedBesideGpuBytes{0};
    std::atomic<std::uint64_t> driverPagesSettled{0};
    std::atomic<std::uint64_t> driverDirtyPages{0};
    std::atomic<std::uint64_t> rearmedChanged{0};
    std::atomic<std::uint64_t> ownedPages{0};
    std::atomic<std::uint64_t> openBytes{0};
    std::atomic<std::uint64_t> faultsParked{0};
    std::atomic<std::uint64_t> faultsBypassed{0};
    std::atomic<std::uint64_t> faultsResolved{0};
    std::atomic<std::uint64_t> faultsOpenedStale{0};
    std::atomic<std::uint64_t> readAheadPages{0};
    std::atomic<std::uint64_t> ownedLandedBytes{0};
    std::atomic<std::uint64_t> parkNanoseconds{0};
    std::atomic<std::uint64_t> resolveWaits{0};
    std::atomic<std::uint64_t> resolveWaitNanoseconds{0};
    std::atomic<std::uint64_t> resolveReadNanoseconds{0};
    std::atomic<std::uint64_t> resolveReadPages{0};
    std::atomic<std::uint64_t> diffLandedBytes{0};
    std::atomic<std::uint64_t> diffUnchangedBytes{0};
    std::atomic<std::uint64_t> flushes{0};
    std::atomic<std::uint64_t> flushPendingBytes{0};
    struct InFlightFlush {
        std::uint64_t begin = 0;
        std::uint64_t end = 0;
        std::uint64_t token = 0;
    };
    std::mutex flushWaitMutex;
    std::condition_variable flushWaitCv;
    std::vector<InFlightFlush> inFlightFlushes;
    std::atomic<std::size_t> inFlightFlushCount{0};
    std::atomic<std::uint64_t> nextFlushToken{1};
    std::atomic<std::uint64_t> hotLandedPages{0};
    std::atomic<std::uint64_t> preImageCount{0};
    std::atomic<std::uint64_t> unviewedBytes{0};
    std::atomic<std::uint64_t> unreadableHashes{0};
    std::atomic<std::uint64_t> gpuOnlyBytes{0};
    std::atomic<std::uint64_t> unviewedReports{0};
    std::atomic<std::uint64_t> bypassLanded{0};
    std::atomic<std::uint64_t> imageFaults{0};
    std::atomic<std::uint64_t> imageWriteFaults{0};
    std::atomic<std::uint64_t> smallReads{0};
    std::atomic<std::uint64_t> smallReadBytes{0};
    std::atomic<std::uint64_t> pieceWrites{0};
    std::atomic<std::uint64_t> quietOwnedTakes{0};
    std::atomic<std::uint64_t> openTakeCount{0};
    std::atomic<std::uint64_t> openTakesCompared{0};
    std::atomic<std::uint64_t> openTakesDiffered{0};
    std::atomic<std::uint64_t> quietConsumes{0};
    std::atomic<std::uint64_t> ownedUnviewedBytes{0};
    std::atomic<std::uint64_t> diffChainedBytes{0};
    std::atomic<std::uint64_t> diffForeignBytes{0};
    std::atomic<std::uint64_t> diffReports{0};
    std::atomic<std::uint64_t> aheadLandedPages{0};
    std::atomic<std::uint64_t> aheadReowned{0};
    std::atomic<std::uint64_t> quietRetakes{0};
    std::atomic<std::uint64_t> unchangedFaults{0};
    std::atomic<std::uint64_t> unchangedOpenPromotions{0};
    std::atomic<std::uint64_t> unchangedOpenRevocations{0};
    mutable std::atomic<std::uint64_t> unwrittenOwnedReads{0};
    std::atomic<std::uint64_t> viewWriteSeq{0};
    std::atomic<std::uint32_t> viewWriteActive{0};
    std::atomic<std::uint64_t> watchFrame{1};
};

}

#endif
