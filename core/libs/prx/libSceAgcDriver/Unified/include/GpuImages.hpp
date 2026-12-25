#ifndef CORE_LIBS_PRX_LIBSCEAGCDRIVER_UNIFIED_INCLUDE_GPUIMAGES_HPP
#define CORE_LIBS_PRX_LIBSCEAGCDRIVER_UNIFIED_INCLUDE_GPUIMAGES_HPP

#include "prx/libSceAgcDriver/Graphics/include/DeviceImageKeys.hpp"
#include "prx/libSceAgcDriver/Unified/include/FastLock.hpp"
#include "prx/libSceAgcDriver/Unified/include/SlotRequests.hpp"
#include "BindlessImageAbi.hpp"
#include "DeviceImageTableAbi.hpp"
#include "Recompiler.hpp"
#include <array>
#include <atomic>
#include <cstdint>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <shared_mutex>
#include <span>
#include <string>
#include <string_view>
#include <tuple>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace AgcDriver::Graphics {
class Buffer;
class Recorder;
struct Context;
}

namespace ShaderRecompiler {
struct IrResourcePlan;
}

namespace AgcDriver::Unified::GpuImages {

using Key = ShaderRecompiler::DeviceImageTableAbi::Key;
using Use = ShaderRecompiler::BindlessImageAbi::TableUse;

inline constexpr std::uint32_t InitialBuckets = 4096u;
inline constexpr std::uint32_t MaxBuckets = 1u << 16u;
inline constexpr std::uint32_t RingRecords = 1024u;
inline constexpr std::size_t PrimerBound = 16384u;
inline constexpr std::size_t BindBudget = 256u;
inline constexpr std::size_t PrimeBudget = 1024u;
inline constexpr std::uint32_t RefusedFault = 1u;
inline constexpr std::uint64_t UnusedFrames = 64u;
inline constexpr std::uint64_t UsedReadFrames = 8u;
inline constexpr std::uint32_t DeadSamplerSlot = 0xffffffffu;
inline constexpr std::size_t EvictedMemory = 65536u;
inline constexpr std::size_t CheckedSets = 4096u;
inline constexpr std::size_t KeyMemos = 4096u;
inline constexpr std::size_t ReadyShapes = 64u;
inline constexpr std::size_t ReadyShapeKeys = 32u;

struct Settings {
    bool enabled = false;
    bool graphics = true;
    bool keys = true;
    std::string programs;
};

[[nodiscard]] Settings ParseSettings(const char* enabled, const char* stages, const char* programs, const char* keys = nullptr);
[[nodiscard]] const Settings& Current();
[[nodiscard]] bool PrepareOnceEnabled();
[[nodiscard]] bool Lowers(const Settings& settings, ShaderRecompiler::ShaderStage stage, std::uint64_t programHash);
void Apply(ShaderRecompiler::RecompileRequest& request, std::uint64_t codeAddress);
[[nodiscard]] bool Served(const ShaderRecompiler::RecompileResult* result, const ShaderRecompiler::CompiledShaderInfo& compiled);

struct KeyRequests {
    std::uint32_t mode = 0;
    bool settled = false;
    Heap::SlotRequest image;
    bool sampled = false;
    Heap::SlotRequest sampler;
    bool creates = false;
};

[[nodiscard]] bool RequestsFor(const Key& key, KeyRequests& out, std::string& refusal);
[[nodiscard]] std::vector<Use> UsesOf(const ShaderRecompiler::CompiledShaderInfo& compiled, const ShaderRecompiler::ResourceSnapshot& snapshot);
[[nodiscard]] std::uint32_t DirectSamplerWord0(std::uint32_t word);

struct StreamKey {
    Key key{};
    std::uint32_t hash = 0;

    bool operator==(const StreamKey& other) const = default;
};

struct KeySet {
    std::vector<StreamKey> keys;
    std::uint64_t id = 0;
};

[[nodiscard]] StreamKey Hashed(const Key& key);
[[nodiscard]] std::uint64_t KeyAddress(const Key& key);
[[nodiscard]] Key KeyAt(const Key& key, std::uint64_t address);
[[nodiscard]] Key KeyMovedTo(const Key& key, std::uint64_t address);

enum class TableRead : std::uint8_t { Ok, GpuWritten, Unreadable };
using TableReader = TableRead (*)(void* context, std::uint64_t address, std::uint32_t* words, std::size_t count);

struct TableSource {
    TableReader read = nullptr;
    void* context = nullptr;
};

enum class TableSkip : std::size_t { GpuWritten, TooLarge, Shape, Unreadable, TableSampler, Count };
inline constexpr std::size_t TableSkips = static_cast<std::size_t>(TableSkip::Count);

struct FormNotes {
    std::uint32_t tables = 0;
    std::array<std::uint32_t, TableSkips> skipped{};
    std::vector<std::pair<std::uint64_t, std::uint64_t>> ranges;
};

struct FormTotals {
    std::uint64_t sets = 0;
    std::uint64_t memoHits = 0;
    std::uint64_t tables = 0;
    std::uint64_t keys = 0;
    std::array<std::uint64_t, TableSkips> skipped{};
};

[[nodiscard]] std::shared_ptr<const KeySet> FormKeys(const ShaderRecompiler::IrResourcePlan& plan, const ShaderRecompiler::CompiledShaderInfo& compiled, const ShaderRecompiler::ResourceSnapshot& snapshot, std::span<const std::uint32_t> userData, std::uint64_t shaderBase, const TableSource& source, FormNotes& notes);
[[nodiscard]] std::shared_ptr<const KeySet> StageKeys(const ShaderRecompiler::IrResourcePlan& plan, const ShaderRecompiler::CompiledShaderInfo& compiled, const ShaderRecompiler::ResourceSnapshot& snapshot, std::span<const std::uint32_t> userData, std::uint64_t codeAddress);
[[nodiscard]] TableSource GuestTables();
[[nodiscard]] FormTotals FormCounts();

enum class ImageKind : std::uint8_t { Other, Depth, Color };

inline constexpr const char* ClearedDepth = "cleared depth";

struct Bound {
    std::uint32_t slot = 0;
    std::uint32_t samplerSlot = 0;
    std::shared_ptr<const void> owner;
    std::shared_ptr<const void> slotOwner;
    std::shared_ptr<const void> samplerOwner;
    std::function<bool()> current;
    std::function<bool()> refresh;
    const void* source = nullptr;
    std::uint64_t address = 0;
    std::uint64_t bytes = 0;
    ImageKind kind = ImageKind::Other;
    std::uint32_t format = 0;
    std::uint32_t width = 0;
    std::uint32_t height = 0;
};

struct ReadyImage {
    std::uint64_t address = 0;
    ImageKind kind = ImageKind::Depth;
    std::uint32_t format = 0;
    std::uint32_t width = 0;
    std::uint32_t height = 0;
};

enum class PassCause : std::uint32_t { Insert, Batch, Rebuild, SlotChange, Check, Evict, Miss, Clear, Readback, Count };
inline constexpr std::size_t PassCauses = static_cast<std::size_t>(PassCause::Count);

struct Counts {
    std::uint64_t served = 0;
    std::uint64_t inserts = 0;
    std::uint64_t updates = 0;
    std::uint64_t refreshes = 0;
    std::uint64_t retires = 0;
    std::uint64_t reinserts = 0;
    std::uint64_t refusals = 0;
    std::uint64_t unbound = 0;
    std::uint64_t unheld = 0;
    std::uint64_t clearedDepths = 0;
    std::uint64_t full = 0;
    std::uint64_t evictedUnused = 0;
    std::uint64_t evictedPressure = 0;
    std::uint64_t stampsRead = 0;
    std::uint64_t usedReads = 0;
    std::uint64_t staleReads = 0;
    std::uint64_t revived = 0;
    std::uint64_t compactions = 0;
    std::uint64_t rechecked = 0;
    std::uint64_t misses = 0;
    std::uint64_t missesLive = 0;
    std::uint64_t missesChanged = 0;
    std::uint64_t missesOther = 0;
    std::uint64_t missesEvicted = 0;
    std::uint64_t keysChecked = 0;
    std::uint64_t keysCurrent = 0;
    std::uint64_t keysRefreshed = 0;
    std::uint64_t keysRebound = 0;
    std::uint64_t keysInserted = 0;
    std::uint64_t keysUnbound = 0;
    std::uint64_t keysFull = 0;
    std::uint64_t setsCurrent = 0;
    std::uint64_t prepareFast = 0;
    std::uint64_t bytesRefreshed = 0;
    std::uint64_t directBuckets = 0;
    std::uint64_t streamedRings = 0;
    std::uint64_t deferred = 0;
    std::array<std::uint64_t, PassCauses> passBreakCauses{};
    FormTotals forming;
    std::uint64_t dropped = 0;
    std::uint64_t drains = 0;
    std::uint64_t released = 0;
    std::uint64_t primed = 0;
    std::uint64_t primeSkips = 0;
    std::uint64_t imagesReady = 0;
    std::uint64_t readyKeys = 0;
    std::uint64_t primerWords = 0;
    std::uint64_t publications = 0;
    std::uint64_t uploads = 0;
    std::uint64_t bucketUpdates = 0;
    std::uint64_t seenClears = 0;
    std::uint64_t passBreaks = 0;
    std::uint64_t readLists = 0;
    std::uint64_t plans = 0;
    std::uint64_t live = 0;
    std::uint64_t dead = 0;
    std::uint64_t pending = 0;
};

class Primer {
public:
    explicit Primer(std::size_t bound = PrimerBound) : bound(bound) {}
    void Note(const std::array<std::uint32_t, 8>& words);
    [[nodiscard]] std::uint64_t End() const;
    [[nodiscard]] std::uint64_t Begin() const;
    [[nodiscard]] std::vector<std::array<std::uint32_t, 8>> Since(std::uint64_t from, std::size_t limit, std::uint64_t& next) const;

private:
    struct WordsHash {
        std::size_t operator()(const std::array<std::uint32_t, 8>& words) const;
    };
    mutable std::mutex mutex;
    std::size_t bound;
    std::deque<std::array<std::uint32_t, 8>> log;
    std::uint64_t first = 0;
    std::atomic<std::uint64_t> endCount{0};
    std::unordered_set<std::array<std::uint32_t, 8>, WordsHash> seen;
};

[[nodiscard]] Primer& SharedPrimer();
void NoteDescriptor(const std::array<std::uint32_t, 8>& words);

class Directory {
public:
    using Binder = std::function<bool(const KeyRequests& requests, Bound& out, std::string& refusal)>;

    explicit Directory(std::uint32_t buckets = InitialBuckets, std::uint32_t maxBuckets = MaxBuckets);

    void Advance(std::uint64_t frame, std::uint64_t serial);
    void Want(const Key& key, bool missed = false);
    void Register(std::span<const Use> uses);
    [[nodiscard]] std::size_t Wanted() const { return wanted.size(); }
    [[nodiscard]] bool Present(const Key& key) const { return entries.contains(key); }
    [[nodiscard]] std::optional<Graphics::DeviceImageValue> Find(const Key& key) const { return entries.contains(key) ? keys.Find(key) : std::nullopt; }
    [[nodiscard]] std::optional<std::uint64_t> LastUsed(const Key& key) const;
    std::size_t Prime(const Primer& primer, std::size_t budget);
    std::size_t Bind(const Binder& binder, std::size_t budget);
    [[nodiscard]] bool ReadsAny(std::span<const ReadyImage> ready) const;
    std::size_t BindReady(std::span<const ReadyImage> ready, const Binder& binder, std::uint64_t serial);
    std::size_t BindInOrder(const KeySet& set, const Binder& binder, std::uint64_t serial, std::uint64_t events);
    [[nodiscard]] bool SetCurrent(const KeySet& set, std::uint64_t events);
    std::size_t Retire(const std::function<bool(const Key&)>& drop, std::uint64_t serial);
    std::size_t Check(std::uint64_t serial, const Binder& binder = {}, bool includeOrdered = false);
    std::size_t CheckUnsourced(std::uint64_t serial, const Binder& binder = {});
    std::size_t CheckChanged(std::span<const void* const> sources, std::uint64_t serial, const Binder& binder);
    std::size_t Release(std::uint64_t completedThrough);
    void NoteMisses(std::span<const Graphics::DeviceImageMiss> misses);
    void NoteRecordChanges() { ++epoch; }
    std::size_t NoteUsed(std::span<const std::uint32_t> used, std::uint64_t layout);
    std::size_t Evict();
    std::size_t Compact();
    [[nodiscard]] bool Ordered(const Key& key) const;
    [[nodiscard]] std::vector<std::uint32_t> TakeInserted() { return std::exchange(inserted, {}); }
    [[nodiscard]] std::uint32_t TakeCauses() { return std::exchange(causes, 0u); }
    [[nodiscard]] std::size_t TakeRefreshed() { return std::exchange(refreshed, 0u); }
    [[nodiscard]] std::size_t Dead() const { return dead.size(); }
    [[nodiscard]] Graphics::DeviceImageKeys& Keys() { return keys; }
    [[nodiscard]] const Graphics::DeviceImageKeys& Keys() const { return keys; }
    [[nodiscard]] std::size_t Capacity() const { return keys.MaxEntries(); }
    [[nodiscard]] std::uint64_t Now() const { return now; }
    [[nodiscard]] std::size_t Live() const { return entries.size(); }
    [[nodiscard]] std::size_t Pending() const;
    [[nodiscard]] bool TakeClearSeen() { return std::exchange(clearSeen, false); }
    [[nodiscard]] const Counts& Totals() const { return counts; }
    [[nodiscard]] Counts& Mutable() { return counts; }
    [[nodiscard]] std::uint64_t SpanVersion() const noexcept { return spanVersion; }
    [[nodiscard]] bool OverlapsLive(std::uint64_t begin, std::uint64_t end) const;
    void CopyLiveSpans(std::vector<std::pair<std::uint64_t, std::uint64_t>>& out, bool& unbounded) const;

private:
    struct Probe {
        const Key* key = nullptr;
        std::uint32_t hash = 0;
    };
    struct KeyHash {
        using is_transparent = void;
        std::size_t operator()(const Key& key) const;
        std::size_t operator()(const Probe& probe) const { return probe.hash; }
    };
    struct KeyEqual {
        using is_transparent = void;
        bool operator()(const Key& left, const Key& right) const { return left == right; }
        bool operator()(const Probe& left, const Key& right) const { return *left.key == right; }
        bool operator()(const Key& left, const Probe& right) const { return left == *right.key; }
    };
    struct Entry {
        Bound bound;
        KeyRequests requests;
        std::uint64_t lastUsed = 0;
        bool ordered = false;
        std::uint64_t cleanEvents = 0;
        bool noBacking = false;
    };
    struct CheckedSet {
        std::uint64_t epoch = 0;
        std::uint64_t events = 0;
        std::vector<std::uint32_t> regions;
        bool hasUnrangedRefresh = false;
    };
    enum class Recheck : std::uint8_t { Current, Refreshed, Updated, Failed };
    struct Held {
        std::uint64_t serial = 0;
        Bound bound;
    };
    struct Registered {
        Use use;
        std::uint64_t cursor = 0;
    };
    struct LiveSpanCount {
        std::uint64_t begin = 0;
        std::uint64_t end = 0;
        std::uint32_t count = 0;
    };
    static constexpr std::uint32_t LiveBucketShift = 22u;
    static constexpr std::uint64_t LargeLiveSpanBytes = std::uint64_t{16} << 20u;

    enum class Wanting : std::uint8_t { Primed, Missed, Ready };
    bool bindKey(const Key& key, Wanting wanting, const Binder& binder, std::vector<Key>& later);
    void learnReady(const Key& key, const Bound& bound, bool missed);
    std::size_t retire(const std::function<bool(const Key&)>& drop, std::uint64_t serial);
    std::size_t retireKeys(std::span<const Key> dropped, std::uint64_t serial);
    std::size_t retireStale(const std::vector<Key>& stale, std::uint64_t serial, const Binder& binder);
    Recheck checkEntry(const Key& key, Entry& entry, std::uint64_t serial, const Binder& binder, bool creates, PassCause cause);
    void indexSource(const Key& key, const void* source, bool hasCurrent);
    void unindexSource(const Key& key, const void* source);
    void indexLiveSpan(const Bound& bound, bool noBacking);
    void unindexLiveSpan(const Bound& bound, bool noBacking);
    void noteInsertion(const Key& key, Graphics::DeviceImageKeys::Insertion insertion, PassCause cause);
    void noteCause(PassCause cause) { causes |= 1u << static_cast<std::uint32_t>(cause); }
    void rememberEvicted(std::span<const Key> evictedKeys);
    std::size_t evictOldest(std::size_t target);
    std::size_t purge();

    Graphics::DeviceImageKeys keys;
    std::unordered_map<Key, Entry, KeyHash, KeyEqual> entries;
    std::unordered_set<Key, KeyHash> dead;
    std::unordered_map<const void*, std::vector<Key>> bySource;
    std::unordered_set<Key, KeyHash> unsourcedChecked;
    std::unordered_map<Key, std::uint32_t, KeyHash> retired;
    std::deque<Held> held;
    std::deque<Key> wanted;
    std::unordered_map<Key, bool, KeyHash> queued;
    std::map<std::tuple<ImageKind, std::uint32_t, std::uint32_t, std::uint32_t>, std::deque<Key>> readyKeys;
    std::vector<Registered> uses;
    std::uint64_t primedEnd = 0;
    std::size_t primedUses = 0;
    std::uint64_t now = 0;
    std::uint64_t openSerial = 0;
    std::uint64_t primeFrame = ~std::uint64_t{0};
    std::size_t primedThisFrame = 0;
    std::uint64_t compactedFrame = 0;
    bool clearSeen = false;
    std::uint64_t epoch = 1;
    std::uint64_t spanVersion = 1;
    std::size_t unboundedLiveCount = 0;
    std::unordered_map<std::uint64_t, std::vector<LiveSpanCount>> liveBuckets;
    std::vector<LiveSpanCount> largeLiveSpans;
    std::unordered_map<std::uint64_t, CheckedSet> checkedSets;
    std::vector<std::uint32_t> inserted;
    std::uint32_t causes = 0;
    std::size_t refreshed = 0;
    std::deque<Key> evictedOrder;
    std::unordered_set<Key, KeyHash> evicted;
    Counts counts;
};

struct PrepareNotes {
    std::uint64_t refused = 0;
    std::uint64_t unbound = 0;
    std::uint64_t full = 0;
    std::uint64_t refreshed = 0;
    bool published = false;
};

struct OrderedKeys {
    const KeySet* keys = nullptr;
    Directory::Binder binder;
};

class DeviceTable {
public:
    explicit DeviceTable(const Graphics::Context& context, std::uint32_t ringCapacity = RingRecords);
    ~DeviceTable();
    DeviceTable(const DeviceTable&) = delete;
    DeviceTable& operator=(const DeviceTable&) = delete;

    [[nodiscard]] std::uint64_t HeaderBuffer() const;
    [[nodiscard]] std::uint64_t HeaderBytes() const;
    void Register(std::span<const Use> uses);
    void PrepareBatch(Graphics::Recorder& recorder);
    [[nodiscard]] bool Prepare(Graphics::Recorder& recorder, const Directory::Binder& binder, std::span<const OrderedKeys> ordered, std::span<const void* const> changed, bool changedOverflowed, PrepareNotes& notes, std::string& reason, std::uint64_t unsourcedStamp = 0, const void* heapTag = nullptr, std::span<const ReadyImage> ready = {});
    void Served();
    void NoteEligible(bool readList, bool plan);
    [[nodiscard]] Counts Totals() const;
    [[nodiscard]] std::uint64_t Misses() const { return missesSeen.load(std::memory_order_relaxed); }
    [[nodiscard]] bool Mapped() const { return mapped; }
    void SetPrepareOnce(bool enabled) { prepareOnce = enabled; }
    [[nodiscard]] bool OverlapsLive(std::uint64_t begin, std::uint64_t end) const;

private:
    struct Rings;
    bool publish(Graphics::Recorder& recorder, bool& published);
    std::array<std::uint32_t, 3> assignRing(Graphics::Recorder& recorder, std::uint64_t batch, std::uint64_t frame);
    [[nodiscard]] bool ringHasMisses() const;
    [[nodiscard]] bool ringNeedsSwap(std::uint64_t frame) const;
    void recordTableBarrier(void* commands, bool before) const;
    void writeBucket(std::uint32_t bucket);
    void writeHeader(std::uint32_t first, std::span<const std::uint32_t> fields);
    std::shared_ptr<Graphics::Buffer> tableBuffer(std::size_t bytes) const;
    static void drain(const std::shared_ptr<Rings>& rings, const std::shared_ptr<Graphics::Buffer>& ring);
    static void readUsed(const std::shared_ptr<Rings>& rings, const std::shared_ptr<Graphics::Buffer>& readback, std::uint64_t layout);

    const Graphics::Context& context;
    mutable SrwMutex mutex;
    Directory directory;
    std::uint32_t ringCapacity;
    std::uint32_t seenSlots = 0;
    std::shared_ptr<Rings> rings;
    std::shared_ptr<Graphics::Buffer> header;
    std::shared_ptr<Graphics::Buffer> seen;
    std::shared_ptr<Graphics::Buffer> table;
    std::shared_ptr<Graphics::Buffer> ring;
    std::shared_ptr<Graphics::Buffer> used;
    std::uint32_t tableBuckets = 0;
    std::uint64_t tableLayout = 0;
    bool mapped = false;
    bool coalesce = true;
    bool frameRing = true;
    bool headerReady = false;
    bool usedPublished = false;
    bool pendingClear = false;
    bool pendingCheck = false;
    bool pendingUnsourced = false;
    bool pendingOverflow = false;
    std::uint64_t checkedUnsourcedStamp = ~std::uint64_t{0};
    const void* checkedHeapTag = nullptr;
    bool heapTagSeen = false;
    std::vector<const void*> pendingChanged;
    std::vector<std::uint32_t> pendingUsed;
    std::uint64_t pendingUsedLayout = 0;
    bool pendingUsedReady = false;
    std::uint64_t usedCopyFrame = 0;
    std::uint64_t ringBatch = 0;
    std::uint64_t ringFrame = ~std::uint64_t{0};
    std::uint64_t ringStampFrame = ~std::uint64_t{0};
    std::uint64_t keptBatch = 0;
    std::uint64_t discardBatch = 0;
    bool republish = true;
    bool prepareOnce = true;
    std::uint64_t preparedFrame = ~std::uint64_t{0};
    std::uint64_t checkedStamp = ~std::uint64_t{0};
    std::atomic<std::uint64_t> preparedBatch{0};
    std::atomic<std::uint64_t> missesSeen{0};
    std::atomic<std::uint64_t> served{0};
    std::atomic<std::uint64_t> readLists{0};
    std::atomic<std::uint64_t> plans{0};
};

void Install(DeviceTable* table);
[[nodiscard]] DeviceTable* Installed();
[[nodiscard]] bool CoalesceEnabled();
[[nodiscard]] bool FrameRingEnabled();
[[nodiscard]] std::string CensusLine(std::uint64_t frame);
void MaybeReport();

}

#endif
