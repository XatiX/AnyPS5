#ifndef CORE_LIBS_PRX_LIBSCEAGCDRIVER_UNIFIED_INCLUDE_TABLEMIRROR_HPP
#define CORE_LIBS_PRX_LIBSCEAGCDRIVER_UNIFIED_INCLUDE_TABLEMIRROR_HPP

#include "prx/libSceAgcDriver/Unified/include/Events.hpp"
#include "prx/libSceAgcDriver/Unified/include/Refill.hpp"
#include "prx/libSceAgcDriver/Unified/include/TableUploads.hpp"
#include "Optimization/ResourceMaterializer.hpp"
#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <span>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

namespace AgcDriver::Unified::Tables {

inline constexpr std::size_t MirrorCacheBound = 4096;
inline constexpr std::size_t ShapePredecessorsPerKey = 4;
inline constexpr std::size_t MirrorPruneFloor = 16;
inline constexpr std::size_t TableUseSpans = 64;
inline constexpr std::uint32_t NoSpan = ~0u;

struct Mirror {
    std::uint64_t id = 0;
    std::uint64_t lineage = 0;
    std::vector<std::uint32_t> map;
    std::vector<std::shared_ptr<const void>> owners;
    std::uint32_t slotBase = 0;
    std::vector<Heap::DeferredImage> deferred;
    std::shared_ptr<const Mirror> source;
    std::vector<std::pair<std::uint32_t, std::uint32_t>> overrides;
    std::vector<std::uint32_t> tail;
    std::shared_ptr<const Upload> upload;
};

struct PreparedTables {
    std::uint64_t key = 0;
    std::uint64_t shape = 0;
    std::vector<std::uint32_t> map;
    std::vector<Heap::SlotRequest> requests;
    std::shared_ptr<const Upload> upload;
    std::atomic<bool> taken{false};
};

struct MirrorCounts {
    std::uint64_t built = 0;
    std::uint64_t reused = 0;
    std::uint64_t unchanged = 0;
    std::uint64_t elements = 0;
    std::uint64_t kept = 0;
    std::uint64_t inherited = 0;
    std::uint64_t clears = 0;
    std::uint64_t dropped = 0;
    std::uint64_t inPlace = 0;
};

[[nodiscard]] bool ElementRequests(const ShaderRecompiler::ResolvedImageTables& tables, std::vector<Heap::SlotRequest>& requests, std::string& reason);
[[nodiscard]] std::shared_ptr<PreparedTables> PrepareTables(const ShaderRecompiler::ResolvedImageTables& tables);
struct MapTail {
    std::vector<std::uint32_t> words;
    std::vector<std::pair<std::uint32_t, std::uint32_t>> early;
};

void WriteMap(const Mirror& mirror, std::span<std::byte> out, bool headWritten, std::vector<std::uint32_t>& scratch);

using MapChange = std::function<void(std::size_t position, std::span<const std::uint32_t> words)>;

void MapDelta(std::span<const std::uint32_t> words, std::span<const std::pair<std::uint32_t, std::uint32_t>> overrides, std::size_t slotBase, std::span<const std::uint32_t> held, MapTail& scratch, const MapChange& changed);
[[nodiscard]] std::vector<std::uint32_t> MirrorMap(std::span<const std::uint32_t> map, std::span<const std::uint32_t> slots);

[[nodiscard]] std::vector<std::pair<std::uint64_t, std::uint64_t>> CoalescedSpans(std::span<const Heap::ImageUse> uses);
[[nodiscard]] std::vector<std::pair<std::uint64_t, std::uint64_t>> BoundedSpans(std::span<const std::pair<std::uint64_t, std::uint64_t>> spans, std::size_t limit);
[[nodiscard]] std::vector<std::pair<std::uint64_t, std::uint64_t>> Outside(std::pair<std::uint64_t, std::uint64_t> span, std::vector<std::pair<std::uint64_t, std::uint64_t>> holes);

class ElementIndex {
public:
    void Build(std::span<const Heap::Span> memory);
    void Update(std::span<const Heap::Span> memory, std::span<const std::size_t> positions);
    void Changed(const Events::ChangeLog& shared, std::uint64_t sharedStamp, const Events::ChangeLog& images, std::uint64_t imagesStamp, std::vector<std::uint32_t>& elements) const;
    void Changed(const Events::ChangeLog& shared, std::uint64_t sharedStamp, const Events::ChangeLog& images, std::uint64_t imagesStamp, std::vector<std::uint32_t>& elements, std::vector<std::uint32_t>& candidates) const;
    void AtAddress(std::uint64_t address, std::vector<std::uint32_t>& elements) const;

private:
    struct AddressBucket {
        std::uint64_t address = 0;
        std::uint32_t head = NoSpan;
    };
    std::vector<std::pair<std::uint64_t, std::uint64_t>> spans;
    std::vector<std::uint32_t> spanStarts;
    std::vector<std::uint32_t> spanElements;
    std::vector<std::uint32_t> regions;
    std::vector<std::uint32_t> regionStarts;
    std::vector<std::uint32_t> regionSpans;
    std::vector<Heap::Span> memory;
    std::vector<std::uint32_t> moved;
    std::vector<std::uint8_t> isMoved;
    std::vector<AddressBucket> addrBuckets;
    std::vector<std::uint32_t> addrNext;
    std::uint32_t addrMask = 0;
    std::vector<std::pair<std::uint64_t, std::uint32_t>> movedAddresses;
};

class TableMirror {
public:
    TableMirror(Heap::Refill& refill, const Events::ChangeLog& shared, const Events::ChangeLog& images) : refill(refill), shared(shared), images(images) {}
    void SetDeferredStable(bool stable) { deferredStable = stable; }

    [[nodiscard]] std::shared_ptr<const Mirror> Build(const std::shared_ptr<const ShaderRecompiler::ResolvedImageTables>& tables, std::string& reason, std::vector<Heap::ImageUse>* uses = nullptr, PreparedTables* prepared = nullptr);
    [[nodiscard]] MirrorCounts Counts() const { return counts; }
    [[nodiscard]] std::size_t Size() const { return cache.size(); }
    [[nodiscard]] std::size_t Expired() const;
    [[nodiscard]] std::size_t Named() const {
        std::size_t count = predecessors.size();
        for (const auto& [shape, list] : shapePredecessors) count += list.size();
        return count;
    }

private:
    struct Cached {
        std::weak_ptr<const ShaderRecompiler::ResolvedImageTables> tables;
        std::vector<Heap::SlotRequest> requests;
        std::vector<std::uint32_t> slots;
        std::vector<Heap::Span> memory;
        std::vector<std::shared_ptr<const void>> owners;
        std::vector<bool> placeholders;
        std::vector<bool> deferred;
        std::shared_ptr<const Mirror> mirror;
        std::uint64_t sharedStamp = 0;
        std::uint64_t imagesStamp = 0;
        std::vector<std::pair<std::uint64_t, std::uint64_t>> spans;
        std::vector<std::uint32_t> regions;
        std::vector<std::uint32_t> spanStarts;
        std::vector<std::uint32_t> spanElements;
        std::vector<std::uint32_t> regionStarts;
        std::vector<std::uint32_t> regionSpans;
        std::vector<std::uint32_t> pending;
        std::vector<Heap::ImageUse> uses;
        bool complete = false;
    };

    struct SpanScan {
        std::uint64_t sharedStamp = 0;
        std::uint64_t imagesStamp = 0;
        std::vector<std::uint32_t> spans;
    };

    [[nodiscard]] SpanScan scanSpans(const Cached& cached) const;
    [[nodiscard]] bool regionsQuiet(const Cached& cached) const;
    [[nodiscard]] bool unchanged(const Cached& cached) const;
    [[nodiscard]] std::vector<std::pair<std::uint64_t, std::uint64_t>> changedSpans(const Cached& cached) const;
    [[nodiscard]] bool fill(const Cached* base, Cached& out, std::string& reason);
    void index(Cached& out);
    [[nodiscard]] bool refillInPlace(Cached& entry, const SpanScan& scan, std::string& reason, bool& slotsChanged, std::span<const std::uint32_t> differing = {});
    [[nodiscard]] std::shared_ptr<Mirror> makeMirror(const Cached& entry, std::span<const std::uint32_t> map, const Mirror* previous, PreparedTables* prepared);
    [[nodiscard]] std::shared_ptr<const Mirror> publish(Cached& entry, const ShaderRecompiler::ResolvedImageTables& tables, bool slotsChanged, std::vector<Heap::ImageUse>* uses, PreparedTables* prepared = nullptr);
    [[nodiscard]] bool inherit(const std::shared_ptr<const ShaderRecompiler::ResolvedImageTables>& tables, std::uint64_t key, std::uint64_t shape, std::string& reason, std::shared_ptr<const Mirror>& out, std::vector<Heap::ImageUse>* uses, PreparedTables* prepared);
    void recordShapePredecessor(std::uint64_t shape, const void* tables, const void* replaced = nullptr);
    void prune();

    Heap::Refill& refill;
    const Events::ChangeLog& shared;
    const Events::ChangeLog& images;
    std::unordered_map<const void*, Cached> cache;
    std::unordered_map<std::uint64_t, const void*> predecessors;
    std::unordered_map<std::uint64_t, std::vector<const void*>> shapePredecessors;
    std::vector<std::uint32_t> requestHashScratch;
    std::vector<std::uint32_t> matchScratch;
    std::vector<std::uint32_t> candidateMatchScratch;
    bool deferredStable = false;
    std::uint64_t nextId = 1;
    std::size_t pruneAt = MirrorPruneFloor;
    MirrorCounts counts;
};

}

#endif
