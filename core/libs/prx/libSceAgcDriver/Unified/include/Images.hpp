#ifndef CORE_LIBS_PRX_LIBSCEAGCDRIVER_UNIFIED_INCLUDE_IMAGES_HPP
#define CORE_LIBS_PRX_LIBSCEAGCDRIVER_UNIFIED_INCLUDE_IMAGES_HPP

#include "prx/libSceAgcDriver/Unified/include/Events.hpp"
#include "prx/libSceAgcDriver/Unified/include/FastLock.hpp"
#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <deque>
#include <limits>
#include <list>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace AgcDriver::Graphics {
struct GuestTextureResource;
}

namespace AgcDriver::Unified::Images {

inline constexpr std::uint64_t IndexedSurfaceBytes = std::uint64_t{4} << 20u;
inline constexpr std::uint64_t ParkedUnderPressureBytes = std::uint64_t{256} << 20u;
inline constexpr std::chrono::seconds IdleImageTime{30};
inline constexpr std::chrono::milliseconds RecentImageTime{500};
inline constexpr std::chrono::milliseconds BurialDelay{2000};
inline constexpr std::chrono::milliseconds RegistrationDelay{500};
inline constexpr std::chrono::milliseconds MemoryReuseGap{100};
inline constexpr std::size_t RegistrationsKept = 32768;
inline constexpr std::chrono::milliseconds UseMarkInterval{100};

struct SurfaceKey {
    std::uint64_t address = 0;
    std::uint64_t bytes = 0;
    std::uint32_t format = 0;
    std::uint32_t tileMode = 0;
    std::uint32_t dimension = 0;
    std::uint32_t width = 0;
    std::uint32_t height = 0;
    std::uint32_t depth = 0;
    std::uint32_t mips = 0;
    std::uint32_t pipeBankXor = 0;
    std::uint32_t pitch = 0;
    std::uint32_t samples = 1;
    bool operator==(const SurfaceKey&) const = default;
};

struct ViewKey {
    std::uint32_t baseLevel = 0;
    std::uint32_t lastLevel = 0;
    std::uint32_t baseArray = 0;
    std::uint32_t lastArray = 0;
    std::uint32_t swizzle = 0;
    std::uint32_t format = 0;
    std::uint32_t minLod = 0;
    bool operator==(const ViewKey&) const = default;
};

struct ImageKey {
    SurfaceKey surface;
    ViewKey view;
};

[[nodiscard]] std::optional<ImageKey> KeyOf(std::span<const std::uint32_t, 8> words, std::string& reason);
[[nodiscard]] std::optional<ImageKey> KeyOf(const Graphics::GuestTextureResource& resource, std::string& reason);
[[nodiscard]] bool HoldsImage(const SurfaceKey& held, const SurfaceKey& wanted);
[[nodiscard]] bool SameBacking(const SurfaceKey& left, const SurfaceKey& right);
[[nodiscard]] bool SameBlockTexels(const SurfaceKey& left, const SurfaceKey& right);
[[nodiscard]] bool MayServe(const SurfaceKey& made, const SurfaceKey& asked);
[[nodiscard]] bool CompressedSiblings(std::uint32_t left, std::uint32_t right);

enum class State : std::uint8_t { Pending, Ready, Stale };

class DeviceSurface {
public:
    virtual ~DeviceSurface() = default;
    [[nodiscard]] virtual std::uint64_t View(const ViewKey& view, std::uint32_t kind, std::string& reason) = 0;
    [[nodiscard]] virtual std::uint32_t Layout() const = 0;
    [[nodiscard]] virtual std::uintptr_t NativeImageHandle() const noexcept { return 0; }
    [[nodiscard]] virtual bool SupportsStorage() const noexcept { return true; }
    [[nodiscard]] virtual bool MatchesUsage(bool requireStorage) const noexcept { return requireStorage ? SupportsStorage() : !SupportsStorage(); }
    [[nodiscard]] virtual bool HasPendingClear() const noexcept { return false; }
    [[nodiscard]] virtual bool Matches(const Graphics::GuestTextureResource&) const { return false; }
    [[nodiscard]] virtual bool MatchesShape(const Graphics::GuestTextureResource&) const { return false; }
    virtual void Rebase(const Graphics::GuestTextureResource&) {}
    virtual void Recycle() {}
};

class SurfaceDevice {
public:
    virtual ~SurfaceDevice() = default;
    [[nodiscard]] virtual std::shared_ptr<DeviceSurface> Create(const SurfaceKey& key, std::span<const std::uint32_t, 8> words, std::string& reason) = 0;
    [[nodiscard]] virtual std::shared_ptr<DeviceSurface> CreateStorage(const SurfaceKey& key, std::span<const std::uint32_t, 8> words, std::string& reason) { return Create(key, words, reason); }
    [[nodiscard]] virtual std::shared_ptr<DeviceSurface> CreateFromResource(const SurfaceKey& key, const Graphics::GuestTextureResource& resource, std::string& reason);
    [[nodiscard]] virtual std::shared_ptr<DeviceSurface> CreateFromResourceWithUsage(const SurfaceKey& key, const Graphics::GuestTextureResource& resource, bool requireStorage, std::string& reason) {
        static_cast<void>(requireStorage);
        return CreateFromResource(key, resource, reason);
    }
};

struct BuriedImages {
    std::uint64_t records = 0;
    std::uint64_t bytes = 0;
    std::uint64_t heldBytes = 0;
    std::uint64_t idleBytes = 0;
    std::uint64_t changedBytes = 0;
};

struct Registration {
    std::uint64_t after = 0;
    std::uint64_t by = 0;
    std::uint64_t stamp = 0;
    bool fresh = false;
    bool settled = false;
    std::chrono::steady_clock::time_point at{};

    [[nodiscard]] bool Known() const { return by != 0u; }
};

struct Surface {
    SurfaceKey key;
    std::shared_ptr<DeviceSurface> device;
    State state = State::Pending;
    std::uint64_t stamp = 0;
    std::uint64_t imageStamp = 0;
    std::uint64_t used = 0;
    std::uint64_t born = 0;
    Registration registered;
    bool buried = false;
    std::chrono::steady_clock::time_point buriedAt{};
    std::uint64_t lastWriter = 0;
    bool retired = false;
    bool gpuNewer = false;
    bool seeded = false;
    bool mirrorStale = false;
    bool speculative = false;
    std::uint64_t checkedNotes = 0;
    bool rawWritten = false;
    std::uint64_t contentClock = 0;
    bool handedToWrite = false;
    std::uint64_t handedToWriteSerial = 0;
    std::uint64_t mirrorUse = 0;
    bool refreshing = false;
    bool queued = false;
    std::uint64_t generation = 0;
    std::uint64_t targetGeneration = 0;
    std::uint64_t readyGeneration = 0;
    std::vector<std::pair<std::uint64_t, std::uint64_t>> published{};
    std::vector<std::byte> guestAtFlush{};

    [[nodiscard]] std::shared_ptr<DeviceSurface> LoadDevice() const {
        while (deviceLock.test_and_set(std::memory_order_acquire)) {
        }
        auto held = device;
        deviceLock.clear(std::memory_order_release);
        return held;
    }

    void StoreDevice(std::shared_ptr<DeviceSurface> next) {
        std::shared_ptr<DeviceSurface> previous;
        while (deviceLock.test_and_set(std::memory_order_acquire)) {
        }
        previous = std::exchange(device, std::move(next));
        deviceLock.clear(std::memory_order_release);
    }

    [[nodiscard]] std::shared_ptr<void> SlotOwner() const {
        while (slotLeaseLock.test_and_set(std::memory_order_acquire)) {
        }
        auto owner = slotLease;
        slotLeaseLock.clear(std::memory_order_release);
        return owner;
    }

    [[nodiscard]] std::shared_ptr<void> StorageSlotOwner() const {
        while (slotLeaseLock.test_and_set(std::memory_order_acquire)) {
        }
        if (slotLease == nullptr) {
            slotLeaseLock.clear(std::memory_order_release);
            return nullptr;
        }
        if (storageSlotLease != nullptr) {
            auto owner = storageSlotLease;
            slotLeaseLock.clear(std::memory_order_release);
            return owner;
        }
        slotLeaseLock.clear(std::memory_order_release);
        auto created = std::make_shared<std::uint8_t>(0u);
        while (slotLeaseLock.test_and_set(std::memory_order_acquire)) {
        }
        if (slotLease == nullptr) {
            slotLeaseLock.clear(std::memory_order_release);
            return nullptr;
        }
        if (storageSlotLease == nullptr) storageSlotLease = std::move(created);
        auto owner = storageSlotLease;
        slotLeaseLock.clear(std::memory_order_release);
        return owner;
    }

    [[nodiscard]] std::shared_ptr<void> PeekStorageSlotOwner() const {
        while (slotLeaseLock.test_and_set(std::memory_order_acquire)) {
        }
        auto owner = storageSlotLease;
        slotLeaseLock.clear(std::memory_order_release);
        return owner;
    }

    void RestoreStorageSlotOwner(std::shared_ptr<void> owner) const {
        if (owner == nullptr) return;
        while (slotLeaseLock.test_and_set(std::memory_order_acquire)) {
        }
        if (slotLease != nullptr && storageSlotLease == nullptr) storageSlotLease = std::move(owner);
        slotLeaseLock.clear(std::memory_order_release);
    }

    std::shared_ptr<void> ReleaseSlotOwner() {
        std::shared_ptr<void> previousStorage;
        while (slotLeaseLock.test_and_set(std::memory_order_acquire)) {
        }
        auto previous = std::move(slotLease);
        previousStorage = std::move(storageSlotLease);
        slotLeaseLock.clear(std::memory_order_release);
        return previous;
    }

    std::shared_ptr<void> ReleaseStorageSlotOwner() {
        while (slotLeaseLock.test_and_set(std::memory_order_acquire)) {
        }
        auto previous = std::move(storageSlotLease);
        slotLeaseLock.clear(std::memory_order_release);
        return previous;
    }

    std::shared_ptr<void> RotateSlotOwner() {
        auto next = std::make_shared<std::uint8_t>(0u);
        while (slotLeaseLock.test_and_set(std::memory_order_acquire)) {
        }
        auto previous = std::exchange(slotLease, std::move(next));
        slotLeaseLock.clear(std::memory_order_release);
        return previous;
    }

private:
    mutable std::atomic_flag deviceLock{};
    mutable std::atomic_flag slotLeaseLock{};
    std::shared_ptr<void> slotLease = std::make_shared<std::uint8_t>(0u);
    mutable std::shared_ptr<void> storageSlotLease{};
};

[[nodiscard]] std::uint64_t NextGeneration();
void NoteLinearTarget();
[[nodiscard]] bool LinearTargetsDrawn();
void RaiseGeneration(Surface& surface);
void LogChangedSurfaces(bool on);
[[nodiscard]] bool HasChangedSurfaces();

struct ReadyImage {
    std::uint64_t address = 0;
    bool depth = false;
    std::uint32_t format = 0;
    std::uint32_t width = 0;
    std::uint32_t height = 0;
};

void LogReadyImages(bool on);
void NoteReadyImage(const ReadyImage& image);
[[nodiscard]] bool HasReadyImages();
[[nodiscard]] std::vector<ReadyImage> TakeReadyImages();
[[nodiscard]] std::vector<const void*> TakeChangedSurfaces(bool& overflowed);

[[nodiscard]] inline bool Current(const Surface& surface, std::uint64_t learned) {
    return !surface.retired && surface.generation == learned;
}

inline constexpr std::uint64_t OccupancyBlockBytes = 0x10000;
inline constexpr std::uint64_t OccupancyFlatBlocks = std::uint64_t{1} << 24u;

class Occupancy {
public:
    Occupancy();
    void Add(std::uint64_t address, std::uint64_t bytes);
    void Remove(std::uint64_t address, std::uint64_t bytes);
    [[nodiscard]] bool Occupied(std::uint64_t address, std::uint64_t bytes) const;
    [[nodiscard]] std::uint64_t Blocks() const { return blocks.load(std::memory_order_relaxed); }

private:
    static constexpr std::size_t Words = static_cast<std::size_t>(OccupancyFlatBlocks / 64u);
    static constexpr std::size_t ChunkBlocks = 4096u;
    static constexpr std::size_t Chunks = static_cast<std::size_t>(OccupancyFlatBlocks / ChunkBlocks);
    void set(std::uint64_t block, bool on);
    std::uint32_t& heldIn(std::uint64_t block);
    std::unique_ptr<std::atomic<std::uint64_t>[]> bits;
    std::vector<std::unique_ptr<std::uint32_t[]>> chunks;
    std::unordered_map<std::uint64_t, std::uint32_t> highCounts;
    std::unordered_map<std::uint64_t, std::uint32_t> high;
    std::atomic<std::size_t> highCount{0};
    std::atomic<std::uint64_t> blocks{0};
    mutable SrwMutex highMutex;
};

[[nodiscard]] inline std::uintptr_t OwnerOf(const Surface& surface) {
    return Events::ResourceOwner(&surface);
}

struct Found {
    std::shared_ptr<Surface> surface;
    bool ready = false;
    bool gpuWritten = false;
};

struct TableCounts {
    std::uint64_t lookups = 0;
    std::uint64_t created = 0;
    std::uint64_t ready = 0;
    std::uint64_t pending = 0;
    std::uint64_t stale = 0;
    std::uint64_t refused = 0;
    std::uint64_t detiled = 0;
    std::uint64_t gpuWritten = 0;
    std::uint64_t evicted = 0;
    std::uint64_t evictionsKept = 0;
    std::uint64_t ownWrites = 0;
    std::uint64_t ownServed = 0;
    std::uint64_t retired = 0;
    std::uint64_t revived = 0;
    std::uint64_t revivedElsewhere = 0;
    std::uint64_t releasedForMemory = 0;
    std::uint64_t retriedAfterRelease = 0;
    std::uint64_t recreatedSameKey = 0;
    std::uint64_t recreatedSameDevice = 0;
};

[[nodiscard]] bool WatchesRecords();
void WatchRecord(const char* event, const Surface& surface, const std::string& detail);

[[nodiscard]] bool Buries(const SurfaceKey& newer, const SurfaceKey& older);

class SurfaceTable {
public:
    SurfaceTable(SurfaceDevice& device, const Events::ChangeLog& shared, const Events::ChangeLog& gpuWrites, std::uint64_t budgetBytes = 0);
    ~SurfaceTable();
    SurfaceTable(const SurfaceTable&) = delete;
    SurfaceTable& operator=(const SurfaceTable&) = delete;

    [[nodiscard]] std::optional<Found> Find(const SurfaceKey& key, std::span<const std::uint32_t, 8> words, std::string& reason);
    [[nodiscard]] std::optional<Found> FindFromResource(const SurfaceKey& key, const Graphics::GuestTextureResource& resource, std::string& reason);
    [[nodiscard]] bool HasWork() const { return hasWork.load(std::memory_order_acquire); }
    [[nodiscard]] std::vector<std::shared_ptr<Surface>> TakeWork();
    void MarkReady(Surface& surface, std::uint64_t stamp, std::uint64_t imageStamp);
    [[nodiscard]] std::shared_ptr<Surface> Create(const SurfaceKey& key, std::span<const std::uint32_t, 8> words, std::string& reason, bool requireStorage = false);
    [[nodiscard]] std::shared_ptr<Surface> CreateResource(const SurfaceKey& key, const Graphics::GuestTextureResource& resource, std::string& reason, bool requireStorage = false);
    void MarkGpuWritten(Surface& surface);
    void ClearGpuNewer(Surface& surface);
    void MarkWrittenBack(Surface& surface);
    [[nodiscard]] std::vector<std::shared_ptr<Surface>> StaleOverlapping(std::uint64_t address, std::uint64_t bytes) const;
    [[nodiscard]] std::vector<std::shared_ptr<Surface>> StaleOverlappingIn(std::span<const std::pair<std::uint64_t, std::uint64_t>> ranges) const;
    [[nodiscard]] std::vector<std::shared_ptr<Surface>> GpuNewerOverlappingIn(std::span<const std::pair<std::uint64_t, std::uint64_t>> ranges) const;
    [[nodiscard]] bool HasStaleOverlapping(std::span<const std::pair<std::uint64_t, std::uint64_t>> ranges) const;
    [[nodiscard]] bool HasGpuNewerOverlapping(std::span<const std::pair<std::uint64_t, std::uint64_t>> ranges) const;
    [[nodiscard]] bool ChangedSinceWrite(const Surface& surface) const;
    [[nodiscard]] bool ChangedWithoutOwnerSinceWrite(const Surface& surface) const;
    [[nodiscard]] bool ChangedOnlyByLiveRecords(const Surface& surface) const;
    [[nodiscard]] bool ChangedOnlyByCpuSinceWrite(const Surface& surface) const;
    [[nodiscard]] std::string ChangeOf(const Surface& surface) const;
    bool RefreshIfChanged(const std::shared_ptr<Surface>& surface);
    void Touch(Surface& surface);
    [[nodiscard]] std::vector<std::shared_ptr<Surface>> Overlapping(std::uint64_t address, std::uint64_t bytes) const;
    void OverlappingInto(std::uint64_t address, std::uint64_t bytes, std::vector<std::shared_ptr<Surface>>& out) const;
    [[nodiscard]] bool Holds(std::uint64_t address, std::uint64_t bytes) const;
    [[nodiscard]] bool HoldsSeededBacking(const SurfaceKey& key) const;
    void NoteRefused(std::string_view reason);
    void Retire(const std::shared_ptr<Surface>& surface, const char* why = "unnamed");
    [[nodiscard]] std::shared_ptr<Surface> Seed(const std::shared_ptr<Surface>& surface);
    [[nodiscard]] std::string OwnersLine() const;
    [[nodiscard]] TableCounts TakeCounts();
    [[nodiscard]] std::uint64_t Reclaim(std::uint64_t bytes);
    std::uint64_t Relieve(std::uint64_t bytes, bool takesRecent, std::chrono::steady_clock::time_point now);
    std::uint64_t RelieveIdle(std::uint64_t bytes, std::chrono::steady_clock::time_point now);
    [[nodiscard]] std::size_t Size() const;
    [[nodiscard]] std::uint64_t HeldBytes() const;
    [[nodiscard]] std::uint64_t ParkedMemory() const;
    [[nodiscard]] std::uint64_t UseClock() const;
    [[nodiscard]] std::uint64_t IdleBytes(std::uint64_t since) const;
    [[nodiscard]] std::vector<std::pair<std::uint64_t, std::uint64_t>> Spans(bool written) const;
    [[nodiscard]] std::string Kinds() const;
    [[nodiscard]] std::array<BuriedImages, 2> Buried() const;
    void NoteRegistered(const std::shared_ptr<Surface>& surface, std::uint64_t after, std::uint64_t by, std::chrono::steady_clock::time_point now);
    void NoteSeen(const std::shared_ptr<Surface>& surface, std::uint64_t by, std::chrono::steady_clock::time_point now);
    std::size_t ExamineRegistrations(std::size_t limit, std::chrono::steady_clock::time_point now);
    [[nodiscard]] std::vector<std::shared_ptr<Surface>> TakeBuried(std::uint64_t bytes, std::chrono::steady_clock::time_point now);
    void GiveUp(const std::shared_ptr<Surface>& surface);
    struct MirrorSpans {
        std::vector<std::pair<std::uint64_t, std::uint64_t>> quiet;
        std::vector<std::pair<std::uint64_t, std::uint64_t>> busy;
        std::vector<std::pair<std::uint64_t, std::uint64_t>> written;
    };
    [[nodiscard]] MirrorSpans SpansForMirror(std::uint64_t quietBefore) const;
    [[nodiscard]] std::pair<std::uint64_t, std::uint64_t> RetiredAlive() const;
    [[nodiscard]] std::uint64_t Retirements() const { return retirements.load(std::memory_order_acquire); }
    bool RetiredSince(std::uint64_t& cursor, std::vector<const Surface*>& out) const;
    [[nodiscard]] std::uint64_t Creations() const { return creations.load(std::memory_order_acquire); }
    bool CreatedSince(std::uint64_t& cursor, std::vector<SurfaceKey>& shapes) const;
    [[nodiscard]] bool Occupied(std::uint64_t address, std::uint64_t bytes) const { return occupancy.Occupied(address, bytes); }
    [[nodiscard]] bool OccupiedIn(std::span<const std::pair<std::uint64_t, std::uint64_t>> ranges) const;
    [[nodiscard]] bool HasEvicted() const noexcept { return hasEvicted.load(std::memory_order_acquire); }
    [[nodiscard]] std::vector<std::shared_ptr<Surface>> TakeEvicted();
    void NoteStorageShape(const SurfaceKey& key);
    [[nodiscard]] bool NeedsStorageShape(const SurfaceKey& key) const;
    void ClearStorageShapes();
    [[nodiscard]] std::shared_ptr<DeviceSurface> TakeParked(const SurfaceKey& key, const Graphics::GuestTextureResource& resource, bool requireStorage) { return takeParked(key, resource, requireStorage); }
    void ReleaseAllStorageSlotOwners();

private:
    struct KeyHash {
        std::size_t operator()(const SurfaceKey& key) const;
    };

    struct ShapeKey {
        std::uint64_t bytes = 0;
        std::uint32_t format = 0;
        std::uint32_t tileMode = 0;
        std::uint32_t dimension = 0;
        std::uint32_t width = 0;
        std::uint32_t height = 0;
        std::uint32_t depth = 0;
        std::uint32_t mips = 0;
        std::uint32_t pitch = 0;
        std::uint32_t samples = 1;
        bool operator==(const ShapeKey&) const = default;
    };

    struct ShapeKeyHash {
        std::size_t operator()(const ShapeKey& key) const;
    };

    struct ParkedEntry {
        SurfaceKey key;
        std::shared_ptr<DeviceSurface> device;
        std::uint64_t parkedAt = 0;
    };

    using ParkedList = std::list<ParkedEntry>;

    static ShapeKey shapeOf(const SurfaceKey& key) noexcept;
    [[nodiscard]] std::uint64_t parkedByteBudget() const;
    ParkedList::iterator eraseParkedLocked(ParkedList::iterator it);
    void parkLocked(const SurfaceKey& key, std::shared_ptr<DeviceSurface> device);
    void evict();
    void evictEntryLocked(const SurfaceKey& key, const std::shared_ptr<Surface>& surface);
    [[nodiscard]] bool outdatesLocked(const Surface& newer, const Surface& older) const;
    void buryLocked(const std::shared_ptr<Surface>& surface, std::chrono::steady_clock::time_point now);
    void keepRegistrationLocked(const Surface& surface);
    void restoreRegistrationLocked(const std::shared_ptr<Surface>& surface);
    std::uint64_t reclaimLocked(std::uint64_t bytes, bool untilCompleted = false, std::uint64_t usedBefore = std::numeric_limits<std::uint64_t>::max());
    void markUse(std::chrono::steady_clock::time_point now);
    [[nodiscard]] std::uint64_t useMarkBefore(std::chrono::steady_clock::time_point time) const;
    std::uint64_t reclaimSurfacesLocked(std::uint64_t bytes, bool untilCompleted, std::uint64_t usedBefore);
    std::uint64_t relieveIdleLocked(std::uint64_t bytes, std::chrono::steady_clock::time_point now);
    void relievePendingLocked();
    void dropStale(Surface& surface);
    void indexSurface(const std::shared_ptr<Surface>& surface);
    void unindexSurface(const Surface& surface);
    [[nodiscard]] std::string changeOf(const Surface& surface) const;
    template<typename TVisit>
    bool visitOverlapping(std::uint64_t address, std::uint64_t bytes, TVisit&& visit) const;
    template<typename TCreate>
    std::optional<Found> findWith(const SurfaceKey& key, TCreate&& create, std::string& reason);
    template<typename TCreate>
    std::shared_ptr<Surface> createWith(const SurfaceKey& key, TCreate&& create, std::string& reason);
    std::shared_ptr<DeviceSurface> takeParked(const SurfaceKey& key, const Graphics::GuestTextureResource& resource, bool requireStorage = false);
    void noteRecreated(const SurfaceKey& key, const std::shared_ptr<DeviceSurface>& created);

    SurfaceDevice& device;
    const Events::ChangeLog& shared;
    const Events::ChangeLog& gpuWrites;
    mutable SrwMutex mutex;
    std::unordered_map<SurfaceKey, std::shared_ptr<Surface>, KeyHash> surfaces;
    std::unordered_map<SurfaceKey, std::weak_ptr<DeviceSurface>, KeyHash> recentlyRetired;
    void noteCreatedLocked(const SurfaceKey& shape);
    static constexpr std::uint64_t AddressBucketShift = 18u;
    static constexpr std::uint64_t AddressBucketSpanLimit = 17u;
    std::unordered_map<std::uint64_t, std::vector<std::shared_ptr<Surface>>> addressBuckets;
    std::vector<std::shared_ptr<Surface>> large;
    Occupancy occupancy;
    void queueWorkLocked(const std::shared_ptr<Surface>& surface);
    std::vector<std::shared_ptr<Surface>> work;
    std::atomic<bool> hasWork{false};
    std::vector<std::shared_ptr<Surface>> evictedHold;
    std::unordered_map<SurfaceKey, Registration, KeyHash> registrations;
    std::deque<std::pair<std::chrono::steady_clock::time_point, std::weak_ptr<Surface>>> unexamined;
    std::deque<std::weak_ptr<Surface>> buried;
    std::uint64_t registered = 0;
    std::uint64_t outdated = 0;
    std::uint64_t givenUp = 0;
    std::uint64_t givenUpBytes = 0;
    std::atomic<bool> hasEvicted{false};
    std::deque<std::pair<std::chrono::steady_clock::time_point, std::uint64_t>> useMarks;
    std::vector<std::shared_ptr<Surface>> newer;
    mutable std::vector<std::weak_ptr<Surface>> retiredSurfaces;
    ParkedList parked;
    std::unordered_map<ShapeKey, std::vector<ParkedList::iterator>, ShapeKeyHash> parkedByShape;
    std::uint64_t parkedBytes = 0;
    std::uint32_t parkedRetiresSinceTrim = 0;
    std::atomic<std::uint64_t> retirements{0};
    std::deque<std::pair<std::uint64_t, const Surface*>> retiredLog;
    std::atomic<std::uint64_t> creations{0};
    std::deque<std::pair<std::uint64_t, SurfaceKey>> createdLog;
    std::vector<std::pair<std::string, std::uint64_t>> refusals;
    std::uint64_t refusedImages = 0;
    mutable SrwMutex staleMutex;
    std::multimap<std::uint64_t, std::shared_ptr<Surface>> stale;
    struct StaleSpan {
        std::uint64_t begin = 0;
        std::uint64_t end = 0;
        std::uint64_t prefixMaxEnd = 0;
        const std::shared_ptr<Surface>* surface = nullptr;
    };
    struct SpanBloomFilter {
        enum class Verdict : std::uint8_t { Unknown, Empty, Hit };
        static constexpr std::size_t InlineCap = 64u;
        static constexpr std::uint32_t RegionShift = 21u;
        static constexpr std::size_t Buckets = 4096u;
        static constexpr std::size_t Words = Buckets / 64u;
        struct InlineSpan {
            std::atomic<std::uint64_t> begin{0};
            std::atomic<std::uint64_t> end{0};
            std::atomic<std::uint64_t> prefixMaxEnd{0};
        };
        std::atomic<std::uint64_t> seq{0};
        std::uint64_t version = 0;
        std::atomic<std::uint32_t> inlineCount{0};
        std::atomic<std::uint64_t> minAddr{~std::uint64_t{0}};
        std::atomic<std::uint64_t> maxEnd{0};
        std::atomic<bool> wide{false};
        std::array<InlineSpan, InlineCap> inlineSpans{};
        std::array<std::atomic<std::uint64_t>, Words> bits{};

        void InvalidateLocked() {
            version += 2u;
            seq.store(version - 1u, std::memory_order_release);
        }

        void PublishLocked(std::span<const StaleSpan> spans) {
            version += 2u;
            seq.store(version - 1u, std::memory_order_release);
            std::atomic_thread_fence(std::memory_order_release);
            if (spans.size() <= InlineCap) {
                std::uint32_t count = 0u;
                std::uint64_t lo = ~std::uint64_t{0};
                std::uint64_t hi = 0u;
                for (const auto& span : spans) {
                    if (span.begin >= span.end) continue;
                    lo = std::min(lo, span.begin);
                    hi = std::max(hi, span.end);
                    inlineSpans[count].begin.store(span.begin, std::memory_order_relaxed);
                    inlineSpans[count].end.store(span.end, std::memory_order_relaxed);
                    inlineSpans[count].prefixMaxEnd.store(hi, std::memory_order_relaxed);
                    ++count;
                }
                minAddr.store(lo, std::memory_order_relaxed);
                maxEnd.store(hi, std::memory_order_relaxed);
                wide.store(false, std::memory_order_relaxed);
                inlineCount.store(count, std::memory_order_relaxed);
                seq.store(version, std::memory_order_release);
                return;
            }
            std::uint64_t lo = ~std::uint64_t{0};
            std::uint64_t hi = 0u;
            bool isWide = false;
            std::array<std::uint64_t, Words> localBits{};
            for (const auto& span : spans) {
                if (span.begin >= span.end) continue;
                lo = std::min(lo, span.begin);
                hi = std::max(hi, span.end);
                if (isWide) continue;
                const auto first = span.begin >> RegionShift;
                const auto last = (span.end - 1u) >> RegionShift;
                if (last - first >= Buckets) {
                    isWide = true;
                    continue;
                }
                auto b = first;
                while (b <= last) {
                    const auto bucket = static_cast<std::size_t>(b & (Buckets - 1u));
                    const auto bitInWord = bucket & 63u;
                    const auto count = std::min<std::uint64_t>(64u - bitInWord, last - b + 1u);
                    const auto mask = (count == 64u ? ~std::uint64_t{0} : ((std::uint64_t{1} << count) - 1u)) << bitInWord;
                    localBits[bucket >> 6u] |= mask;
                    b += count;
                }
            }
            minAddr.store(lo, std::memory_order_relaxed);
            maxEnd.store(hi, std::memory_order_relaxed);
            wide.store(isWide, std::memory_order_relaxed);
            for (std::size_t w = 0; w < Words; ++w) bits[w].store(localBits[w], std::memory_order_relaxed);
            inlineCount.store(static_cast<std::uint32_t>(InlineCap + 1u), std::memory_order_relaxed);
            seq.store(version, std::memory_order_release);
        }

        [[nodiscard]] Verdict Query(std::span<const std::pair<std::uint64_t, std::uint64_t>> ranges) const {
            const auto seq1 = seq.load(std::memory_order_acquire);
            if (seq1 == 0u || (seq1 & 1u) != 0u) return Verdict::Unknown;
            const auto count = inlineCount.load(std::memory_order_relaxed);
            const auto lo = minAddr.load(std::memory_order_relaxed);
            const auto hi = maxEnd.load(std::memory_order_relaxed);
            if (count <= InlineCap) {
                bool hit = false;
                if (count != 0u && lo < hi) {
                    for (const auto& [address, bytes] : ranges) {
                        if (bytes == 0u) continue;
                        const auto end = address <= ~std::uint64_t{0} - bytes ? address + bytes : ~std::uint64_t{0};
                        if (end <= lo || address >= hi) continue;
                        std::uint32_t idx = 0u;
                        if (count > 16u) {
                            std::uint32_t left = 0u;
                            std::uint32_t right = count;
                            while (left < right) {
                                const auto mid = left + (right - left) / 2u;
                                if (inlineSpans[mid].prefixMaxEnd.load(std::memory_order_relaxed) <= address) left = mid + 1u;
                                else right = mid;
                            }
                            idx = left;
                        }
                        for (; idx < count; ++idx) {
                            const auto sBegin = inlineSpans[idx].begin.load(std::memory_order_relaxed);
                            if (sBegin >= end) break;
                            if (inlineSpans[idx].end.load(std::memory_order_relaxed) > address) {
                                hit = true;
                                break;
                            }
                        }
                        if (hit) break;
                    }
                }
                std::atomic_thread_fence(std::memory_order_acquire);
                if (seq.load(std::memory_order_relaxed) != seq1) return Verdict::Unknown;
                return hit ? Verdict::Hit : Verdict::Empty;
            }
            const bool isWide = wide.load(std::memory_order_relaxed);
            bool mayHit = false;
            if (lo < hi) {
                for (const auto& [address, bytes] : ranges) {
                    if (bytes == 0u) continue;
                    const auto end = address <= ~std::uint64_t{0} - bytes ? address + bytes : ~std::uint64_t{0};
                    if (end <= lo || address >= hi) continue;
                    if (isWide) {
                        mayHit = true;
                        break;
                    }
                    const auto first = address >> RegionShift;
                    const auto last = (end - 1u) >> RegionShift;
                    if (last - first >= Buckets) {
                        mayHit = true;
                        break;
                    }
                    auto b = first;
                    while (b <= last) {
                        const auto bucket = static_cast<std::size_t>(b & (Buckets - 1u));
                        const auto bitInWord = bucket & 63u;
                        const auto spanCount = std::min<std::uint64_t>(64u - bitInWord, last - b + 1u);
                        const auto mask = (spanCount == 64u ? ~std::uint64_t{0} : ((std::uint64_t{1} << spanCount) - 1u)) << bitInWord;
                        if ((bits[bucket >> 6u].load(std::memory_order_relaxed) & mask) != 0u) {
                            mayHit = true;
                            break;
                        }
                        b += spanCount;
                    }
                    if (mayHit) break;
                }
            }
            std::atomic_thread_fence(std::memory_order_acquire);
            if (seq.load(std::memory_order_relaxed) != seq1) return Verdict::Unknown;
            return mayHit ? Verdict::Unknown : Verdict::Empty;
        }

        [[nodiscard]] bool DefinitivelyEmptyFor(std::span<const std::pair<std::uint64_t, std::uint64_t>> ranges) const {
            return Query(ranges) == Verdict::Empty;
        }
    };
    void rebuildStaleFlatLocked() const;
    void rebuildNewerFlatLocked() const;
    mutable std::vector<StaleSpan> staleFlat;
    mutable bool staleFlatDirty = false;
    mutable SpanBloomFilter staleFilter;
    mutable std::vector<StaleSpan> newerFlat;
    mutable bool newerFlatDirty = true;
    mutable SpanBloomFilter newerFilter;
    std::atomic<std::size_t> staleCount{0};
    std::atomic<std::size_t> newerCount{0};
    std::uint64_t staleSpan = 0;
    struct StorageShapeKey {
        std::uint64_t address = 0;
        std::uint32_t width = 0;
        std::uint32_t height = 0;
        std::uint32_t depth = 0;
        std::uint32_t mips = 0;
        std::uint32_t format = 0;
        bool operator==(const StorageShapeKey&) const = default;
    };
    struct StorageShapeKeyHash {
        std::size_t operator()(const StorageShapeKey& k) const noexcept {
            std::uint64_t h = k.address * 0x9e3779b97f4a7c15ull;
            h ^= (static_cast<std::uint64_t>(k.width) << 32u) | k.height;
            h *= 0xbf58476d1ce4e5b9ull;
            h ^= (static_cast<std::uint64_t>(k.depth) << 32u) | (static_cast<std::uint64_t>(k.mips) << 16u) | k.format;
            h *= 0x94d049bb133111ebull;
            return static_cast<std::size_t>(h ^ (h >> 31u));
        }
    };
    static StorageShapeKey storageShapeKeyOf(const SurfaceKey& key) {
        return {key.address, key.width, key.height, key.depth, key.mips, key.format};
    }

    mutable SrwMutex storageShapesMutex;
    std::unordered_set<StorageShapeKey, StorageShapeKeyHash> storageShapes;
    std::atomic<std::size_t> storageShapeCount{0};
    TableCounts counts;
    std::uint64_t budget = 0;
    std::uint64_t heldBytes = 0;
    std::uint64_t evictRetryBytes = 0;
    std::uint64_t clock = 0;
};

using MemoryReliefHook = void (*)();
void SetMemoryReliefHook(MemoryReliefHook hook);

}

#endif
