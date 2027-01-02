#include "prx/libSceAgcDriver/Unified/include/RouteMemory.hpp"
#include "prx/libSceAgcDriver/Unified/include/ConsumePublishes.hpp"
#include "prx/libSceAgcDriver/Unified/include/RouteDefaults.hpp"
#include "prx/libSceAgcDriver/Unified/include/Downgrades.hpp"
#include "prx/libSceAgcDriver/Unified/include/FaultSites.hpp"
#include "prx/libSceAgcDriver/Unified/include/FastLock.hpp"
#include "prx/libSceAgcDriver/Unified/include/Front.hpp"
#include "prx/libSceAgcDriver/Unified/include/MemoryCore.hpp"
#include "prx/libSceAgcDriver/Unified/include/MirrorHost.hpp"
#include "prx/libSceAgcDriver/Unified/include/ResidencyService.hpp"
#include "prx/libSceAgcDriver/Unified/include/Events.hpp"
#include "prx/libc/include/GuestAllocations.hpp"
#include "prx/libc/include/GuestArena.hpp"
#include "prx/libSceAgcDriver/Execution/include/GuestMemory.hpp"
#include "prx/libSceAgcDriver/Unified/include/DrawRecorder.hpp"
#include "prx/libSceAgcDriver/Unified/include/RecordLoop.hpp"
#include "prx/libSceAgcDriver/Unified/include/RecordQueue.hpp"
#include "prx/libSceAgcDriver/Unified/include/Resolve.hpp"
#include "prx/libSceAgcDriver/Unified/include/Waits.hpp"
#include "prx/libSceAgcDriver/Unified/include/DepthRecords.hpp"
#include "prx/libSceAgcDriver/Unified/include/ImagePool.hpp"
#include "prx/libSceAgcDriver/Unified/include/Images.hpp"
#include <atomic>
#include "prx/libSceAgcDriver/Execution/include/PerformanceOverlay.hpp"
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <map>
#include <set>
#include <algorithm>
#include <limits>
#include <unordered_map>
#include <vector>
#include <span>
#include <utility>
#include <string>
#include <string_view>
#include <array>

namespace AgcDriver::Unified::RouteMemory {

namespace {

std::uint64_t nanosecondsSince(std::chrono::steady_clock::time_point start) {
    return static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - start).count());
}

std::atomic<bool>& refusedFlag() {
    static std::atomic<bool> refused{false};
    return refused;
}

}

bool DrawScope() {
    return RouteOn();
}

Totals& Counts() {
    static Totals& totals = *new Totals();
    return totals;
}

bool Refused() {
    return refusedFlag().load(std::memory_order_relaxed);
}

bool Installed() {
    static const bool installed = [] {
        const bool ok = MemoryCore::Get().Install();
        if (ok) {
            static const GuestMemory::ViewWriteHooks hooks{
                [] { MemoryCore::Get().BeginViewWrite(); },
                [] { MemoryCore::Get().EndViewWrite(); },
                +[](GuestRanges ranges) { MemoryCore::Get().NoteStoredBeside(ranges); },
            };
            GuestMemory::SetViewWriteHooks(&hooks);
        } else {
            refusedFlag().store(true, std::memory_order_relaxed);
            std::fputs("[recode-memory] write faults refused (the title was relinked without --frame-red-zone and APS5_PROTECT_TRACKING is not set, or APS5_NO_PROTECT_TRACKING is set); memory core off\n", stderr);
        }
        return ok;
    }();
    return installed;
}

namespace {

struct RangePairHash {
    std::size_t operator()(const std::pair<std::uint64_t, std::uint64_t>& value) const noexcept {
        return static_cast<std::size_t>((value.first * 0x9e3779b97f4a7c15ull) ^ (value.second * 0xbf58476d1ce4e5b9ull));
    }
};

SrwMutex seenMutex;
std::atomic<std::uint64_t> seenGen{1};

std::unordered_map<std::pair<std::uint64_t, std::uint64_t>, bool, RangePairHash>& seenRanges() {
    static auto& value = *new std::unordered_map<std::pair<std::uint64_t, std::uint64_t>, bool, RangePairHash>();
    return value;
}

SrwMutex markedMutex;
std::atomic<std::uint64_t> markedGen{1};

std::map<std::uint64_t, std::uint64_t>& markedRanges() {
    static auto& value = *new std::map<std::uint64_t, std::uint64_t>();
    return value;
}

SrwMutex mappingChangesMutex;
SrwMutex mappingDrainMutex;
std::atomic<std::uint64_t> mappingQueuedGen{0};
std::atomic<std::uint64_t> mappingDrainedGen{0};

std::vector<std::pair<std::uint64_t, std::uint64_t>>& mappingChangesQueue() {
    static auto& value = *new std::vector<std::pair<std::uint64_t, std::uint64_t>>();
    return value;
}

bool registerRange(std::uint64_t begin, std::uint64_t end) {
    if (begin == 0 || end <= begin) return false;
    auto& seen = seenRanges();
    const auto first = begin & ~(PageBytes - 1);
    const auto last = (end + PageBytes - 1) & ~(PageBytes - 1);
    const std::pair key{first, last};
    const auto gen = seenGen.load(std::memory_order_acquire);
    struct Known {
        std::pair<std::uint64_t, std::uint64_t> range{};
        std::uint64_t gen = 0;
        bool inside = false;
    };
    static FastTls<std::array<Known, 2048>> knownTls;
    auto& known = knownTls.Get()[static_cast<std::size_t>(((first * 0x9e3779b97f4a7c15ull) ^ (last * 0xc2b2ae3d27d4eb4full)) >> 53u)];
    if (known.gen == gen && known.range == key) return known.inside;
    {
        std::shared_lock lock(seenMutex);
        if (const auto found = seen.find(key); found != seen.end()) {
            known = {key, seenGen.load(std::memory_order_acquire), found->second};
            return found->second;
        }
    }
    const bool inside = GuestArena::GuestArenaContains_nid_postfix(reinterpret_cast<const void*>(first), static_cast<std::size_t>(last - first));
    {
        std::lock_guard lock(seenMutex);
        if (!seen.emplace(key, inside).second) return inside;
    }
    if (!inside) {
        Counts().outsideArena.fetch_add(1, std::memory_order_relaxed);
        return false;
    }
    MemoryCore::Get().Register(first, last - first);
    ResidencyService::Get().Add(first, last - first);
    auto& totals = Counts();
    totals.registrations.fetch_add(1, std::memory_order_relaxed);
    totals.registeredBytes.fetch_add(last - first, std::memory_order_relaxed);
    return true;
}

bool publishesHeldBack() {
    return (Loop::RecordMutex().HeldByThisThread() || GuestMemory::GpuMutex().HeldByThisThread()) && !ResidencyService::Get().PreparesOffRecordMutex();
}

ConsumePublishes::Cover recordingCover() {
    const auto submission = MemoryCore::RecordingEpoch();
    return {submission, submission == 0u ? 0u : MemoryCore::Get().BusyCheckFloor()};
}

constexpr std::size_t ConsumeSlicePages = 32;

std::vector<DirtyRange> consumeSlice(MemoryCore::ConsumeWalk& walk, std::vector<ProtectionChange>& hashChanges) {
    MemoryCore::DeferredConsumeWork deferred;
    std::vector<DirtyRange> ranges;
    {
        struct Publish {
            std::optional<ConsumePublishes::Scope> scope;
            std::uint64_t writtenSeq = 0;
        } publish;
        const ConsumeHooks hooks{
            &publish,
            [](void* context) {
                auto& started = *static_cast<Publish*>(context);
                started.scope.emplace();
                started.writtenSeq = MemoryCore::Get().Written().Capture(0u).sequence;
            },
            [](void* context, std::span<const std::uint64_t> pages) { static_cast<Publish*>(context)->scope->AnnouncePages(pages); },
            [](void* context, std::span<const DirtyRange> taken) { static_cast<Publish*>(context)->scope->Announce(taken); },
        };
        ranges = MemoryCore::Get().ConsumeDirty(&deferred, hooks, &walk);
        if (Downgrades::Watching()) {
            for (const auto& range : ranges) Downgrades::WatchTouch("a CPU-dirty range", range.address, range.size);
            Downgrades::WatchPoll();
        }
        const auto upload = MemoryCore::Get().WithoutGpuWritten(ranges);
        Images::Depths().NoteCpuWrites(upload);
        if (Downgrades::Watching()) {
            for (const auto& range : upload) Downgrades::WatchTouch("a CPU-dirty range queued for upload by the consume", range.address, range.size);
        }
        ResidencyService::Get().NoteDirtyUnlessWrittenAfter(upload, publish.writtenSeq);
    }
    MemoryCore::Get().NotifyConsume(deferred);
    if (!deferred.changes.empty()) hashChanges.insert(hashChanges.end(), deferred.changes.begin(), deferred.changes.end());
    return ranges;
}

void consumeMemory(std::size_t pagesPerSlice) {
    DrainMappingChanges();
    const auto through = MemoryCore::Get().BusyCheckEpoch();
    const auto startStamp = Events::Shared().SettledSerial();
    if (!Installed()) {
        MemoryCore::Get().NoteCollected(through, startStamp);
        return;
    }
    const auto start = std::chrono::steady_clock::now();
    auto& totals = Counts();
    MemoryCore::ConsumeWalk walk;
    walk.slice.most = pagesPerSlice;
    std::vector<ProtectionChange> hashChanges;
    std::uint64_t bytes = 0;
    std::uint64_t found = 0;
    for (;;) {
        const auto ranges = consumeSlice(walk, hashChanges);
        for (const auto& range : ranges) bytes += range.size;
        found += ranges.size();
        if (!walk.slice.more) break;
        MemoryCore::Get().LetWaitersPass();
    }
    if (!hashChanges.empty()) MemoryCore::Get().StoreHashes(hashChanges);
    MemoryCore::Get().Pages().ForgetLeft();
    MemoryCore::Get().NoteCollected(through, startStamp);
    Loop::Wake();
    MemoryCore::Get().LandAhead();
    MemoryCore::Get().LandOpened();
    const auto nanoseconds = static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - start).count());
    totals.consumes.fetch_add(1, std::memory_order_relaxed);
    totals.ranges.fetch_add(found, std::memory_order_relaxed);
    totals.dirtyBytes.fetch_add(bytes, std::memory_order_relaxed);
    totals.consumeNanoseconds.fetch_add(nanoseconds, std::memory_order_relaxed);
    auto seen = totals.maxConsumeNanoseconds.load(std::memory_order_relaxed);
    while (nanoseconds > seen && !totals.maxConsumeNanoseconds.compare_exchange_weak(seen, nanoseconds, std::memory_order_relaxed)) {
    }
}

}

bool SleepsUnread() {
    static const bool on = Mirror::WritesEnabled();
    return on;
}

void WakeFor(std::uint64_t address, std::uint64_t bytes) {
    DrainMappingChanges();
    if (!MemoryCore::Get().Pages().SleepingIn(address, bytes)) return;
    const std::array<std::pair<std::uint64_t, std::uint64_t>, 1> span{{{address, bytes}}};
    static_cast<void>(ConsumeIn(span));
}

void RegisterUses(std::span<const GuestUse> uses) {
    if (!Installed()) return;
    DrainMappingChanges();
    for (const auto& use : uses) registerRange(use.address, use.address + use.size);
}

bool Active() {
    return RouteOn();
}

void NoteMappingChanged(std::uint64_t address, std::uint64_t bytes) {
    if (!Active() || bytes == 0u) return;
    const auto maxAddr = std::numeric_limits<std::uint64_t>::max();
    const auto clamped = std::min(bytes, maxAddr - address);
    const auto first = address & ~(PageBytes - 1u);
    const auto end = address + clamped;
    const auto last = end > maxAddr - (PageBytes - 1u) ? (maxAddr & ~(PageBytes - 1u)) : ((end + PageBytes - 1u) & ~(PageBytes - 1u));
    if (last <= first) return;
    static_cast<void>(Events::Shared().NoteCpu(first, last - first, "mapping changed"));
    std::lock_guard lock(mappingChangesMutex);
    mappingChangesQueue().emplace_back(first, last);
    mappingQueuedGen.fetch_add(1, std::memory_order_release);
}

void DrainMappingChanges() {
    const auto target = mappingQueuedGen.load(std::memory_order_acquire);
    if (mappingDrainedGen.load(std::memory_order_acquire) >= target) return;
    std::lock_guard drainLock(mappingDrainMutex);
    for (;;) {
        std::uint64_t batchGen = 0;
        std::vector<std::pair<std::uint64_t, std::uint64_t>> spans;
        {
            std::lock_guard lock(mappingChangesMutex);
            batchGen = mappingQueuedGen.load(std::memory_order_relaxed);
            auto& queue = mappingChangesQueue();
            if (queue.empty()) {
                mappingDrainedGen.store(batchGen, std::memory_order_release);
                return;
            }
            spans.swap(queue);
        }
        std::ranges::sort(spans);
        std::size_t out = 0;
        for (const auto& span : spans) {
            if (span.second <= span.first) continue;
            if (out != 0u && span.first <= spans[out - 1u].second) spans[out - 1u].second = std::max(spans[out - 1u].second, span.second);
            else spans[out++] = span;
        }
        spans.resize(out);
        if (!spans.empty()) {
            {
                std::lock_guard lock(seenMutex);
                seenGen.fetch_add(1, std::memory_order_release);
                std::erase_if(seenRanges(), [&](const auto& entry) {
                    const auto [sFirst, sLast] = entry.first;
                    const auto it = std::lower_bound(spans.begin(), spans.end(), sFirst, [](const auto& span, std::uint64_t value) { return span.second <= value; });
                    return it != spans.end() && it->first < sLast;
                });
            }
            {
                std::lock_guard lock(markedMutex);
                markedGen.fetch_add(1, std::memory_order_release);
                auto& marked = markedRanges();
                for (const auto& [first, last] : spans) {
                    auto it = marked.lower_bound(first);
                    if (it != marked.begin() && std::prev(it)->second > first) --it;
                    while (it != marked.end() && it->first < last) {
                        const auto [mFirst, mLast] = *it;
                        it = marked.erase(it);
                        if (mFirst < first) marked.emplace(mFirst, first);
                        if (mLast > last) marked.emplace(last, mLast);
                    }
                }
            }
            std::vector<DirtyRange> depthRanges;
            depthRanges.reserve(spans.size());
            for (const auto& [first, last] : spans) depthRanges.push_back({first, last - first});
            Images::Depths().NoteCpuWrites(depthRanges);
            const bool installed = Installed();
            if (installed) {
                auto& core = MemoryCore::Get();
                for (const auto& [first, last] : spans) core.Unregister(first, last - first);
            }
            const auto resident = ResidencyService::Get().NoteMappingChanged(spans);
            if (installed && !resident.empty()) {
                auto& core = MemoryCore::Get();
                for (const auto& [rFirst, rLast] : resident) {
                    for (const auto& [cFirst, cLast] : GuestMemory::CommittedRanges(rFirst, static_cast<std::size_t>(rLast - rFirst))) {
                        if (cLast > cFirst) core.Register(cFirst, cLast - cFirst);
                    }
                }
            }
        }
        mappingDrainedGen.store(batchGen, std::memory_order_release);
        if (mappingQueuedGen.load(std::memory_order_acquire) == batchGen) return;
    }
}

void RegisterAccess(GuestRanges reads, GuestRanges writes, bool unknown) {
    if (!DrawScope() || !Installed()) return;
    DrainMappingChanges();
    auto& totals = Counts();
    totals.accesses.fetch_add(1, std::memory_order_relaxed);
    if (unknown) totals.unknownAccesses.fetch_add(1, std::memory_order_relaxed);
    for (const auto& [begin, end] : reads) registerRange(begin, end);
    for (const auto& [begin, end] : writes) registerRange(begin, end);
}

void RegisterMapping(const GuestAllocations::Mapped& ranges) {
    if (!Active()) return;
    DrainMappingChanges();
    if (DrawScope() || !Installed()) return;
    auto& totals = Counts();
    for (const auto& weak : ranges) {
        const auto range = weak.lock();
        if (!range || range->bytes == 0) continue;
        const auto first = range->address & ~(PageBytes - 1);
        const auto last = (range->address + range->bytes + PageBytes - 1) & ~(PageBytes - 1);
        MemoryCore::Get().Register(first, last - first);
        ResidencyService::Get().Add(first, last - first);
        totals.registrations.fetch_add(1, std::memory_order_relaxed);
        totals.registeredBytes.fetch_add(last - first, std::memory_order_relaxed);
    }
}

namespace {

struct WriteAudit {
    SrwMutex mutex;
    std::unordered_map<std::uint64_t, std::uint64_t> hashes;
    std::vector<std::pair<std::uintptr_t, std::uintptr_t>> reported;
    std::atomic<std::uint64_t> pages{0};
    std::atomic<std::uint64_t> misses{0};
    std::vector<std::uintptr_t> listed;
};

WriteAudit& writeAudit() {
    static auto* audit = new WriteAudit;
    return *audit;
}

}

std::string WriteAuditLine() {
    auto& state = writeAudit();
    if (state.pages.load(std::memory_order_relaxed) == 0) return {};
    std::string pages;
    {
        std::lock_guard lock(state.mutex);
        for (const auto page : state.listed) {
            char one[32];
            std::snprintf(one, sizeof(one), " 0x%llx", static_cast<unsigned long long>(page));
            pages += one;
        }
    }
    char text[160];
    std::snprintf(text, sizeof(text), "[recode-audit] pages hashed %llu, missed writes %llu, first missed pages", static_cast<unsigned long long>(state.pages.load(std::memory_order_relaxed)), static_cast<unsigned long long>(state.misses.load(std::memory_order_relaxed)));
    return std::string(text) + pages + "\n";
}

namespace {

void noteDeviceWrite(std::uint64_t address, std::uint64_t bytes, std::uint64_t storedAddress, std::uint64_t storedBytes) {
    const auto cpuBytes = MemoryCore::Get().NoteDriverWrite(address, bytes, storedAddress, storedBytes);
    if (!cpuBytes.empty()) ResidencyService::Get().NoteDirty(cpuBytes);
    if (Images::Depths().NoteHtileWrites(address, bytes) != 0u) {
        static std::atomic<bool> told{false};
        if (!told.exchange(true)) std::fprintf(stderr, "[recode-depth] first driver write over a depth record's HTILE: 0x%llx+0x%llx\n", static_cast<unsigned long long>(address), static_cast<unsigned long long>(bytes));
    }
}

std::pair<std::uint64_t, std::uint64_t> allocationAround(std::uint64_t first, std::uint64_t last) {
    std::uint64_t address = 0;
    std::uint64_t bytes = 0;
    bool readable = false;
    if (auto found = GuestAllocations::GuestAllocationsLookup_nid_postfix(static_cast<std::uintptr_t>(first), false)) {
        address = found->address;
        bytes = found->bytes;
        readable = found->readable;
    }
    const auto begin = address & ~(PageBytes - 1);
    const auto end = (address + bytes + PageBytes - 1) & ~(PageBytes - 1);
    if (bytes == 0 || !readable || begin > first || last > end) return {first, last};
    if (!GuestArena::GuestArenaContains_nid_postfix(reinterpret_cast<const void*>(begin), static_cast<std::size_t>(end - begin))) return {first, last};
    return {begin, end};
}

}

bool ServesOwned() {
    if (!Installed()) return false;
    return true;
}

namespace {

struct OwnedServe {
    std::uint64_t to = 0;
    std::uint64_t frame = 0;
    std::uint64_t removals = 0;
    std::uint64_t generation = 0;
    std::vector<std::pair<std::uint64_t, std::uint64_t>> committed;
    OwnedSpan span;
};

SrwMutex ownedServesMutex;
std::uint64_t ownedServesGen = 0;
std::uint64_t ownedOverflowGen = 0;
std::atomic<std::uint64_t> ownedServesVersion{1};
std::vector<std::pair<std::uint64_t, std::uint64_t>> ownedChangesScratch;

std::map<std::uint64_t, OwnedServe>& ownedServes() {
    static auto& value = *new std::map<std::uint64_t, OwnedServe>();
    return value;
}

struct OwnedServeCacheSlot {
    std::uint64_t from = 0;
    std::uint64_t to = 0;
    std::uint64_t frame = 0;
    std::uint64_t removals = 0;
    std::uint64_t generation = 0;
    std::uint64_t overflowGen = 0;
    std::uint64_t gen = 0;
    std::uint64_t version = 0;
    OwnedSpan span;
};

struct OwnedServesTls {
    static constexpr std::size_t Slots = 512;
    OwnedServeCacheSlot last{};
    std::array<OwnedServeCacheSlot, Slots> slots{};

    [[nodiscard]] static std::size_t slotOf(std::uint64_t first) {
        return static_cast<std::size_t>(((first >> 16u) * 0x9e3779b97f4a7c15ull) >> 55u) & (Slots - 1u);
    }

    [[nodiscard]] bool find(std::uint64_t ver, std::uint64_t generation, std::uint64_t first, std::uint64_t lastAddr, std::uint64_t removals, std::uint64_t requiredFrame, std::uint64_t address, OwnedSpan* span) {
        const auto matches = [&](const OwnedServeCacheSlot& entry) {
            return entry.version == ver
                && entry.gen == generation
                && entry.from <= first
                && lastAddr <= entry.to
                && entry.removals == removals
                && entry.generation >= entry.overflowGen
                && (requiredFrame == 0u || entry.frame == requiredFrame);
        };
        if (matches(last)) {
            *span = last.span;
            span->address += address - last.from;
            return true;
        }
        const auto& entry = slots[slotOf(first)];
        if (!matches(entry)) return false;
        last = entry;
        *span = entry.span;
        span->address += address - entry.from;
        return true;
    }

    void put(std::uint64_t first, const OwnedServeCacheSlot& entry) {
        slots[slotOf(first)] = entry;
        last = entry;
    }
};

OwnedServesTls& ownedServesTls() {
    static FastTls<OwnedServesTls> tlsStorage;
    return tlsStorage.Get();
}

void syncOwnedServesLocked(std::map<std::uint64_t, OwnedServe>& served, std::uint64_t generation) {
    if (generation == ownedServesGen) return;
    if (ownedServesGen == 0u) {
        ownedServesGen = generation;
        ownedServesVersion.fetch_add(1, std::memory_order_release);
        return;
    }
    ownedChangesScratch.clear();
    std::uint64_t current = generation;
    if (GuestAllocations::GuestAllocationsChangesSince_nid_no_patch(ownedServesGen, ownedChangesScratch, current)) {
        for (const auto& [begin, end] : ownedChangesScratch) {
            if (end <= begin) continue;
            auto it = served.lower_bound(begin);
            if (it != served.begin()) {
                auto prev = std::prev(it);
                if (prev->second.to > begin) it = prev;
            }
            while (it != served.end() && it->first < end) {
                it = served.erase(it);
            }
        }
        ownedServesGen = current;
    } else {
        served.clear();
        ownedOverflowGen = current;
        ownedServesGen = current;
    }
    ownedServesVersion.fetch_add(1, std::memory_order_release);
}

void insertOwnedServeLocked(std::map<std::uint64_t, OwnedServe>& served, std::uint64_t from, OwnedServe entry) {
    bool invalidated = false;
    auto to = entry.to;
    auto it = served.lower_bound(from);
    if (it != served.begin()) {
        auto prev = std::prev(it);
        if (prev->second.to >= from) it = prev;
    }
    while (it != served.end() && it->first <= to) {
        const auto curFrom = it->first;
        const auto curTo = it->second.to;
        const bool curValid = it->second.removals == entry.removals && it->second.generation >= ownedOverflowGen;
        if (!curValid) {
            if (curFrom < to && curTo > from) {
                it = served.erase(it);
                invalidated = true;
                continue;
            }
            ++it;
            continue;
        }
        if (curFrom <= from && curTo >= to) return;
        const bool sameBacking = it->second.span.handle == entry.span.handle && (curFrom >= from ? it->second.span.address == entry.span.address + (curFrom - from) : entry.span.address == it->second.span.address + (from - curFrom));
        if (sameBacking) {
            if (curFrom < from) {
                entry.span.address = it->second.span.address;
                from = curFrom;
            }
            if (curTo > to) {
                to = curTo;
                entry.to = to;
            }
            if (!it->second.committed.empty()) {
                entry.committed.insert(entry.committed.end(), it->second.committed.begin(), it->second.committed.end());
                std::ranges::sort(entry.committed);
                std::size_t out = 0;
                for (const auto& [cBegin, cEnd] : entry.committed) {
                    if (out != 0u && cBegin <= entry.committed[out - 1u].second) entry.committed[out - 1u].second = std::max(entry.committed[out - 1u].second, cEnd);
                    else entry.committed[out++] = {cBegin, cEnd};
                }
                entry.committed.resize(out);
            }
            it = served.erase(it);
            invalidated = true;
            continue;
        }
        if (curFrom < to && curTo > from) {
            it = served.erase(it);
            invalidated = true;
        } else {
            ++it;
        }
    }
    const bool inserted = served.insert_or_assign(from, std::move(entry)).second;
    if (invalidated || !inserted) ownedServesVersion.fetch_add(1, std::memory_order_release);
}

}

std::vector<std::pair<std::uint64_t, std::uint64_t>> OwnedServedSince(std::uint64_t frame) {
    std::vector<std::pair<std::uint64_t, std::uint64_t>> spans;
    std::shared_lock lock(ownedServesMutex);
    for (const auto& [from, kept] : ownedServes()) {
        if (kept.frame >= frame) spans.emplace_back(from, kept.to - from);
    }
    return spans;
}

static std::size_t consumeIn(std::span<const std::pair<std::uint64_t, std::uint64_t>> spans, VertexPageHashes* vertex, std::uint64_t busyFloor, bool* written, bool* lockTaken = nullptr, bool drain = true);

namespace {

void takeDirtyIn(std::span<const std::pair<std::uint64_t, std::uint64_t>> spans) {
    auto& core = MemoryCore::Get();
    if (core.Pages().NoDirtyIn(spans, 32768u)) return;
    static_cast<void>(consumeIn(spans, nullptr, core.BusyCheckFloor(), nullptr, nullptr, false));
}

}

bool FindServed(std::uint64_t address, std::uint64_t size, OwnedSpan* span) {
    if (size == 0 || span == nullptr || !ServesOwned()) return false;
    DrainMappingChanges();
    auto& service = ResidencyService::Get();
    if (!service.Attached()) return false;
    const auto first = address & ~(PageBytes - 1);
    const auto last = (address + size + PageBytes - 1) & ~(PageBytes - 1);
    const auto removals = service.Removals();
    const auto generation = GuestAllocations::GuestAllocationsGeneration_nid_postfix();
    auto& tls = ownedServesTls();
    const auto ver = ownedServesVersion.load(std::memory_order_acquire);
    if (tls.find(ver, generation, first, last, removals, 0u, address, span)) {
        service.NoteUse(first, last - first);
        return true;
    }
    std::shared_lock readLock(ownedServesMutex);
    if (ownedServesGen != generation) return false;
    const auto& served = ownedServes();
    auto found = served.upper_bound(first);
    if (found == served.begin()) return false;
    --found;
    const auto& kept = found->second;
    if (first >= kept.to || kept.removals != removals || kept.generation < ownedOverflowGen) return false;
    auto curTo = kept.to;
    bool covers = last <= curTo;
    if (!covers) {
        auto next = std::next(found);
        while (next != served.end() && next->first == curTo && next->second.removals == removals && next->second.generation >= ownedOverflowGen && next->second.span.handle == kept.span.handle && next->second.span.address == kept.span.address + (next->first - found->first)) {
            curTo = next->second.to;
            if (last <= curTo) {
                covers = true;
                break;
            }
            ++next;
        }
    }
    if (!covers) return false;
    const auto lockedVer = ownedServesVersion.load(std::memory_order_relaxed);
    tls.put(first, {found->first, curTo, kept.frame, removals, kept.generation, ownedOverflowGen, ownedServesGen, lockedVer, kept.span});
    service.NoteUse(first, last - first);
    *span = kept.span;
    span->address += address - found->first;
    return true;
}

bool ServeOwned(const Graphics::Context& context, std::uint64_t address, std::uint64_t size, OwnedSpan* span) {
    if (size == 0 || !ServesOwned()) return false;
    DrainMappingChanges();
    auto& service = ResidencyService::Get();
    if (!service.Attach(context)) return false;
    const auto first = address & ~(PageBytes - 1);
    const auto last = (address + size + PageBytes - 1) & ~(PageBytes - 1);
    auto& totals = Counts();
    totals.ownedServes.fetch_add(1, std::memory_order_relaxed);
    auto& servedMutex = ownedServesMutex;
    auto& served = ownedServes();
    const auto frame = service.Frame();
    const auto removals = service.Removals();
    const auto generation = GuestAllocations::GuestAllocationsGeneration_nid_postfix();
    auto& tls = ownedServesTls();
    const auto ver = ownedServesVersion.load(std::memory_order_acquire);
    if (tls.find(ver, generation, first, last, removals, frame, address, span)) {
        service.NoteUse(first, last - first);
        return true;
    }
    std::lock_guard lock(servedMutex);
    syncOwnedServesLocked(served, generation);
    if (auto upper = served.upper_bound(first); upper != served.begin()) {
        const auto found = std::prev(upper);
        auto& kept = found->second;
        if (first < kept.to && kept.removals == removals) {
            auto curTo = kept.to;
            bool covers = last <= curTo;
            if (!covers) {
                auto next = std::next(found);
                while (next != served.end() && next->first == curTo && next->second.removals == removals && next->second.generation >= ownedOverflowGen && next->second.span.handle == kept.span.handle && next->second.span.address == kept.span.address + (next->first - found->first)) {
                    curTo = next->second.to;
                    if (last <= curTo) {
                        covers = true;
                        break;
                    }
                    ++next;
                }
            }
            if (covers) {
                const bool genValid = kept.generation >= ownedOverflowGen;
                bool current = kept.frame == frame && genValid;
                if (!current && genValid) {
                    kept.frame = frame;
                    kept.generation = generation;
                    totals.ownedKept.fetch_add(1, std::memory_order_relaxed);
                    current = true;
                }
                if (current) {
                    const auto lockedVer = ownedServesVersion.load(std::memory_order_relaxed);
                    tls.put(first, {found->first, curTo, frame, removals, kept.generation, ownedOverflowGen, ownedServesGen, lockedVer, kept.span});
                    service.NoteUse(first, last - first);
                    *span = kept.span;
                    span->address += address - found->first;
                    return true;
                }
            }
        }
    }
    if (!GuestArena::GuestArenaContains_nid_postfix(reinterpret_cast<const void*>(first), static_cast<std::size_t>(last - first))) return false;
    const auto start = std::chrono::steady_clock::now();
    const auto [owner, ownerEnd] = allocationAround(first, last);
    const auto from = std::max(owner, first & ~(ChunkBytes - 1));
    const auto to = std::min(ownerEnd, (last + ChunkBytes - 1) & ~(ChunkBytes - 1));
    auto committed = GuestMemory::CommittedRanges(from, static_cast<std::size_t>(to - from));
    auto& core = MemoryCore::Get();
    core.Reserve(from, to - from);
    std::vector<std::pair<std::uint64_t, std::uint64_t>> spans;
    spans.reserve(committed.size());
    for (const auto& [begin, end] : committed) {
        core.MakeResident(begin, end - begin);
        spans.emplace_back(begin, end - begin);
    }
    takeDirtyIn(spans);
    const auto base = service.Serve(from, to - from, committed, owner, ownerEnd - owner);
    totals.ownedWalks.fetch_add(1, std::memory_order_relaxed);
    totals.ownedWalkNanoseconds.fetch_add(nanosecondsSince(start), std::memory_order_relaxed);
    if (!base) {
        if (served.erase(from) != 0u) ownedServesVersion.fetch_add(1, std::memory_order_release);
        return false;
    }
    const OwnedSpan whole{base->handle, base->address, from - base->offset};
    const auto serveRemovals = service.Removals();
    insertOwnedServeLocked(served, from, {to, frame, serveRemovals, generation, std::move(committed), whole});
    const auto lockedVer = ownedServesVersion.load(std::memory_order_relaxed);
    tls.put(first, {from, to, frame, serveRemovals, generation, ownedOverflowGen, ownedServesGen, lockedVer, whole});
    *span = whole;
    span->address += address - from;
    return true;
}

void ServeFaultPages(std::span<const std::uint64_t> pages) {
    if (pages.empty() || !ServesOwned()) return;
    DrainMappingChanges();
    auto& service = ResidencyService::Get();
    if (!service.Attached()) return;
    struct FaultPage {
        std::uint64_t page = 0;
        std::uint64_t first = 0;
        std::uint64_t last = 0;
    };
    std::vector<FaultPage> found;
    found.reserve(pages.size());
    {
        const auto lease = GuestAllocations::GuestAllocationsAcquire_nid_postfix();
        for (const auto address : pages) {
            const auto page = address & ~(ChunkBytes - 1);
            FaultPage entry{page, page, page + ChunkBytes};
            auto range = std::upper_bound(lease.begin(), lease.end(), page, [](std::uint64_t at, const auto& candidate) { return at < candidate->address; });
            if (range != lease.begin()) {
                const auto& allocation = *--range;
                const auto first = allocation->address & ~(PageBytes - 1);
                const auto last = (allocation->address + allocation->bytes + PageBytes - 1) & ~(PageBytes - 1);
                if (allocation->bytes != 0 && first <= page && page + ChunkBytes <= last) {
                    entry.first = first;
                    entry.last = last;
                }
            }
            found.push_back(entry);
        }
    }
    auto& core = MemoryCore::Get();
    for (const auto& [page, first, last] : found) {
        if (!GuestArena::GuestArenaContains_nid_postfix(reinterpret_cast<const void*>(page), static_cast<std::size_t>(ChunkBytes))) continue;
        const bool whole = registerRange(first, last);
        if (!whole && first != page) registerRange(page, page + ChunkBytes);
        const auto committed = GuestMemory::CommittedRanges(page, static_cast<std::size_t>(ChunkBytes));
        core.Reserve(page, ChunkBytes);
        for (const auto& [from, to] : committed) core.MakeResident(from, to - from);
        if (whole) service.ServeFaultPage(page, first, last - first, committed);
        else service.ServeFaultPage(page, 0, 0, committed);
    }
}

void LandGpuWrites(GuestRanges ranges, std::span<const std::uint64_t> serials) {
    if (ranges.empty() || !ServesOwned()) return;
    std::unique_lock<Loop::RecordMutexType> recordLock(Loop::RecordMutex(), std::defer_lock);
    if (!GuestMemory::GpuMutex().HeldByThisThread() && !Loop::RecordMutex().HeldByThisThread() && !ResidencyService::Get().ReadsOffGpuMutex()) recordLock.lock();
    const auto pieces = ResidencyService::Get().ReadBack(ranges);
    auto& core = MemoryCore::Get();
    for (const auto& piece : pieces) {
        std::uint64_t pieceSerial = 0;
        const auto pieceEnd = piece.guest + piece.bytes.size();
        for (std::size_t index = 0; index < ranges.size() && index < serials.size(); ++index) {
            const auto [begin, size] = ranges[index];
            if (begin < pieceEnd && piece.guest < begin + size && serials[index] > pieceSerial) pieceSerial = serials[index];
        }
        core.LandGpuWrite(piece.guest, piece.bytes, GuestMemory::OwnStoreTarget(piece.guest, piece.bytes.size()), pieceSerial);
    }
}

void NoteDriverStore(std::uint64_t address, std::uint64_t bytes) {
    if (bytes == 0u) return;
    MemoryCore::Get().InvalidateBusyCheckedIn(address, bytes);
    if (ResidentDrawInputs()) {
        const std::array written{std::pair{address, address + bytes}};
        NoteGpuWrites(written);
    }
    noteDeviceWrite(address, bytes, address, bytes);
    static_cast<void>(Events::Shared().NoteCpu(address, bytes, "driver stores"));
    const std::array stored{DirtyRange{address, bytes}};
    if (Downgrades::Watching()) {
        for (const auto& range : stored) Downgrades::WatchTouch("a driver store queued for upload", range.address, range.size);
    }
    ResidencyService::Get().NoteDirty(stored);
}

bool ResidentDrawInputs() {
    static const bool resident = [] {
        GuestMemory::SetGpuWriteHook([](std::uint64_t address, std::uint64_t bytes) {
            const std::array written{std::pair{address, address + bytes}};
            NoteGpuWrites(written);
        });
        return true;
    }();
    return resident;
}

void NoteGpuWrites(GuestRanges ranges) {
    if (Downgrades::Watching()) {
        for (const auto& [begin, end] : ranges) {
            if (end > begin) Downgrades::WatchTouch("a GPU write note", begin, end - begin);
        }
    }
    if (ranges.empty() || !ResidentDrawInputs() || !Installed()) return;
    DrainMappingChanges();
    struct MarkedHit {
        std::uint64_t page = 0;
        std::uint64_t gen = 0;
    };
    static FastTls<std::array<MarkedHit, 512>> markedTls;
    std::uint64_t singlePage = 0;
    const auto gen = markedGen.load(std::memory_order_acquire);
    if (ranges.size() == 1u && ranges[0].second > ranges[0].first) {
        const auto first = ranges[0].first & ~(PageBytes - 1);
        const auto end = (ranges[0].second + PageBytes - 1) & ~(PageBytes - 1);
        if (end == first + PageBytes) {
            singlePage = first;
            const auto& slot = markedTls.Get()[static_cast<std::size_t>((first * 0x9e3779b97f4a7c15ull) >> 55u)];
            if (slot.gen == gen && slot.page == first) return;
        }
    }
    auto& marked = markedRanges();
    {
        std::shared_lock sharedLock(markedMutex);
        bool allMarked = true;
        for (auto [begin, end] : ranges) {
            if (end <= begin) continue;
            begin &= ~(PageBytes - 1);
            end = (end + PageBytes - 1) & ~(PageBytes - 1);
            auto next = marked.upper_bound(begin);
            if (next == marked.begin() || std::prev(next)->second < end) {
                allMarked = false;
                break;
            }
        }
        if (allMarked) {
            if (singlePage != 0u) {
                markedTls.Get()[static_cast<std::size_t>((singlePage * 0x9e3779b97f4a7c15ull) >> 55u)] = {singlePage, markedGen.load(std::memory_order_acquire)};
            }
            return;
        }
    }
    std::lock_guard lock(markedMutex);
    for (auto [begin, end] : ranges) {
        if (end <= begin) continue;
        begin &= ~(PageBytes - 1);
        end = (end + PageBytes - 1) & ~(PageBytes - 1);
        auto next = marked.upper_bound(begin);
        if (next != marked.begin()) {
            const auto previous = std::prev(next);
            if (previous->second >= end) continue;
            if (previous->second >= begin) {
                begin = previous->first;
                next = marked.erase(previous);
            }
        }
        while (next != marked.end() && next->first <= end) {
            end = std::max(end, next->second);
            next = marked.erase(next);
        }
        marked.emplace(begin, end);
        MemoryCore::Get().Pages().NoteGpuWritten(begin, end - begin);
        if (registerRange(begin, end)) MemoryCore::Get().TrackGpuShared(begin, end - begin);
    }
    if (singlePage != 0u) {
        markedTls.Get()[static_cast<std::size_t>((singlePage * 0x9e3779b97f4a7c15ull) >> 55u)] = {singlePage, markedGen.load(std::memory_order_acquire)};
    }
}

void ConsumeNow() {
    consumeMemory(0u);
}

void ConsumeInSlices() {
    consumeMemory(ConsumeSlicePages);
}

static std::size_t consumeIn(std::span<const std::pair<std::uint64_t, std::uint64_t>> spans, VertexPageHashes* vertex, std::uint64_t busyFloor, bool* written, bool* lockTaken, bool drain) {
    if (!Installed()) return 0;
    if (drain) DrainMappingChanges();
    MemoryCore::DeferredConsumeWork deferred;
    std::vector<DirtyRange> ranges;
    {
        struct Publish {
            std::span<const std::pair<std::uint64_t, std::uint64_t>> spans;
            std::optional<ConsumePublishes::Scope> scope;
            std::uint64_t writtenSeq = 0;
        } publish{spans, std::nullopt, 0u};
        const auto begin = [](void* context) {
            auto& started = *static_cast<Publish*>(context);
            started.scope.emplace();
            if (started.spans.empty()) started.scope->AnnounceEverything();
            else started.scope->AnnounceSpans(started.spans);
            started.writtenSeq = MemoryCore::Get().Written().Capture(0u).sequence;
        };
        if (spans.empty()) {
            begin(&publish);
            ranges = MemoryCore::Get().ConsumeDirtyQuick();
        } else {
            ranges = MemoryCore::Get().ConsumeDirtyIn(spans, vertex, &deferred, busyFloor, ConsumeHooks{&publish, begin}, lockTaken);
        }
        if (!ranges.empty()) {
            const auto upload = MemoryCore::Get().WithoutGpuWritten(ranges);
            if (written != nullptr) *written = !upload.empty();
            Images::Depths().NoteCpuWrites(upload);
            if (Downgrades::Watching()) {
                for (const auto& range : upload) Downgrades::WatchTouch("a CPU-dirty range queued for upload by a consume of a draw's reads", range.address, range.size);
            }
            ResidencyService::Get().NoteDirtyUnlessWrittenAfter(upload, publish.writtenSeq);
        }
    }
    if (!deferred.changes.empty() || !deferred.notifyRanges.empty()) MemoryCore::Get().FinishConsume(deferred);
    return ranges.size();
}

std::size_t ConsumeIn(std::span<const std::pair<std::uint64_t, std::uint64_t>> spans, VertexPageHashes* vertex, std::uint64_t busyFloor) {
    return consumeIn(spans, vertex, busyFloor, nullptr);
}

std::optional<std::size_t> TryConsumeIn(std::span<const std::pair<std::uint64_t, std::uint64_t>> spans, std::uint64_t busyFloor) {
    bool lockTaken = false;
    const auto count = consumeIn(spans, nullptr, busyFloor, nullptr, &lockTaken);
    return lockTaken ? std::nullopt : std::optional(count);
}

bool TakeCpuWritesIn(std::uint64_t address, std::uint64_t bytes) {
    const std::array span{std::pair{address, bytes}};
    bool written = false;
    static_cast<void>(consumeIn(span, nullptr, MemoryCore::Get().BusyCheckFloor(), &written));
    return written;
}

void StartGpuContent(std::span<const std::pair<std::uint64_t, std::uint64_t>> spans) {
    if (!Installed()) return;
    DrainMappingChanges();
    for (const auto& [address, size] : spans) {
        if (size != 0u) registerRange(address, address + size);
    }
    takeDirtyIn(spans);
}

bool PublishesInFlight() {
    return ServesOwned() && ConsumePublishes::InFlight() && !publishesHeldBack();
}

bool PublishesSettled() {
    if (!ServesOwned() || publishesHeldBack()) return true;
    const auto cover = recordingCover();
    if (ConsumePublishes::InFlight()) return false;
    ConsumePublishes::NoteCovered(cover);
    return true;
}

bool PublishesCovered() {
    return ConsumePublishes::Covered(recordingCover());
}

void AwaitPublishes() {
    if (!PublishesInFlight()) return;
    const auto cover = recordingCover();
    ConsumePublishes::Await();
    ConsumePublishes::NoteCovered(cover);
}

void AwaitPublishesOver(GuestRanges ranges) {
    if (PublishesInFlight()) ConsumePublishes::AwaitOver(ranges);
}

bool UploadsPendingNow() {
    return ServesOwned() && ResidencyService::Get().Pending();
}

bool UploadsAnnounced() {
    return ServesOwned() && ResidencyService::Get().Announced();
}

bool UploadsPending() {
    AwaitPublishes();
    return UploadsAnnounced();
}

bool UploadsPendingBeside(GuestRanges ranges) {
    AwaitPublishesOver(ranges);
    return UploadsAnnounced();
}

bool UploadsPendingNowOverlappingRanges(GuestRanges ranges, const std::function<bool(std::uint64_t, std::uint64_t)>& extra, std::uint64_t* probes) {
    return ServesOwned() && ResidencyService::Get().PendingOverlapsRanges(ranges, extra, probes);
}

std::size_t RecordUploads(VkCommandBuffer commands, std::vector<std::shared_ptr<void>>& kept) {
    AwaitPublishes();
    return RecordPendingUploads(commands, kept);
}

std::size_t RecordPendingUploads(VkCommandBuffer commands, std::vector<std::shared_ptr<void>>& kept) {
    if (!ServesOwned()) return 0;
    DrainMappingChanges();
    const auto start = std::chrono::steady_clock::now();
    auto& service = ResidencyService::Get();
    const auto result = service.Record(commands, kept, true);
    if (!result) Graphics::Check(service.BindFailure(), "sparse residency before recording");
    const auto recorded = result.value();
    if (recorded != 0) {
        auto& totals = Counts();
        totals.ownedRecords.fetch_add(1, std::memory_order_relaxed);
        totals.ownedRecordNanoseconds.fetch_add(nanosecondsSince(start), std::memory_order_relaxed);
    }
    return recorded;
}

void AdvanceFrame() {
    if (!Installed()) return;
    MemoryCore::Get().AdvanceFrame();
    ResidencyService::Get().AdvanceFrame();
    Images::RelievePoolsInPlay();
    if (auto* surfaces = Resolve::Surfaces(); surfaces != nullptr) {
        const auto now = std::chrono::steady_clock::now();
        surfaces->RelieveIdle(Images::TakeIdleReliefBytes(), now);
        if (const auto relief = Images::TakePressureRelief(); relief.bytes != 0u) surfaces->Relieve(relief.bytes, relief.takesRecent, now);
    }
    Counts().frames.fetch_add(1, std::memory_order_relaxed);
}

}
