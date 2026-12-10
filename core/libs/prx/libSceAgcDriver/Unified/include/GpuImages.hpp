#ifndef CORE_LIBS_PRX_LIBSCEAGCDRIVER_UNIFIED_INCLUDE_GPUIMAGES_HPP
#define CORE_LIBS_PRX_LIBSCEAGCDRIVER_UNIFIED_INCLUDE_GPUIMAGES_HPP

#include "prx/libSceAgcDriver/Graphics/include/DeviceImageKeys.hpp"
#include "prx/libSceAgcDriver/Unified/include/SlotRequests.hpp"
#include "BindlessImageAbi.hpp"
#include "DeviceImageTableAbi.hpp"
#include "Recompiler.hpp"
#include <array>
#include <atomic>
#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace AgcDriver::Graphics {
class Buffer;
class Recorder;
struct Context;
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

struct Settings {
    bool enabled = false;
    bool graphics = false;
    std::string programs;
};

[[nodiscard]] Settings ParseSettings(const char* enabled, const char* stages, const char* programs);
[[nodiscard]] const Settings& Current();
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

struct Bound {
    std::uint32_t slot = 0;
    std::uint32_t samplerSlot = 0;
    std::shared_ptr<const void> owner;
    std::shared_ptr<const void> samplerOwner;
    std::function<bool()> current;
    const void* source = nullptr;
};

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
    std::uint64_t dropped = 0;
    std::uint64_t drains = 0;
    std::uint64_t released = 0;
    std::uint64_t primed = 0;
    std::uint64_t primeSkips = 0;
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
    std::size_t Retire(const std::function<bool(const Key&)>& drop, std::uint64_t serial);
    std::size_t Check(std::uint64_t serial, const Binder& binder = {});
    std::size_t CheckChanged(std::span<const void* const> sources, std::uint64_t serial, const Binder& binder);
    std::size_t Release(std::uint64_t completedThrough);
    void NoteMisses(std::span<const Graphics::DeviceImageMiss> misses);
    std::size_t NoteUsed(std::span<const std::uint32_t> used, std::uint64_t layout);
    std::size_t Evict();
    std::size_t Compact();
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

private:
    struct KeyHash {
        std::size_t operator()(const Key& key) const;
    };
    struct Entry {
        Bound bound;
        KeyRequests requests;
        std::uint64_t lastUsed = 0;
    };
    struct Held {
        std::uint64_t serial = 0;
        Bound bound;
    };
    struct Registered {
        Use use;
        std::uint64_t cursor = 0;
    };

    std::size_t retire(const std::function<bool(const Key&)>& drop, std::uint64_t serial);
    std::size_t retireKeys(std::span<const Key> dropped, std::uint64_t serial);
    std::size_t retireStale(const std::vector<Key>& stale, std::uint64_t serial, const Binder& binder);
    bool checkEntry(const Key& key, Entry& entry, std::uint64_t serial, const Binder& binder);
    void indexSource(const Key& key, const void* source);
    void unindexSource(const Key& key, const void* source);
    std::size_t evictOldest(std::size_t target);
    std::size_t purge();

    Graphics::DeviceImageKeys keys;
    std::unordered_map<Key, Entry, KeyHash> entries;
    std::unordered_set<Key, KeyHash> dead;
    std::unordered_map<const void*, std::vector<Key>> bySource;
    std::unordered_map<Key, std::uint32_t, KeyHash> retired;
    std::deque<Held> held;
    std::deque<Key> wanted;
    std::unordered_map<Key, bool, KeyHash> queued;
    std::vector<Registered> uses;
    std::uint64_t primedEnd = 0;
    std::size_t primedUses = 0;
    std::uint64_t now = 0;
    std::uint64_t openSerial = 0;
    std::uint64_t primeFrame = ~std::uint64_t{0};
    std::size_t primedThisFrame = 0;
    std::uint64_t compactedFrame = 0;
    bool clearSeen = false;
    Counts counts;
};

struct PrepareNotes {
    std::uint64_t refused = 0;
    std::uint64_t unbound = 0;
    std::uint64_t full = 0;
    bool published = false;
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
    [[nodiscard]] bool Prepare(Graphics::Recorder& recorder, const Directory::Binder& binder, std::span<const void* const> changed, bool changedOverflowed, PrepareNotes& notes, std::string& reason);
    void Served();
    void NoteEligible(bool readList, bool plan);
    [[nodiscard]] Counts Totals() const;
    [[nodiscard]] std::uint64_t Misses() const { return missesSeen.load(std::memory_order_relaxed); }

private:
    struct Rings;
    bool publish(Graphics::Recorder& recorder, bool& published);
    static void drain(const std::shared_ptr<Rings>& rings, const std::shared_ptr<Graphics::Buffer>& ring);
    static void readUsed(const std::shared_ptr<Rings>& rings, const std::shared_ptr<Graphics::Buffer>& readback, std::uint64_t layout);

    const Graphics::Context& context;
    mutable std::mutex mutex;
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
    std::uint64_t usedCopyFrame = 0;
    std::uint64_t ringBatch = 0;
    std::uint64_t discardBatch = 0;
    bool republish = true;
    std::uint64_t checkedStamp = ~std::uint64_t{0};
    std::atomic<std::uint64_t> missesSeen{0};
    std::atomic<std::uint64_t> served{0};
    std::atomic<std::uint64_t> readLists{0};
    std::atomic<std::uint64_t> plans{0};
};

void Install(DeviceTable* table);
[[nodiscard]] DeviceTable* Installed();
[[nodiscard]] std::string CensusLine(std::uint64_t frame);
void MaybeReport();

}

#endif
