#include "prx/libSceAgcDriver/Unified/include/Events.hpp"
#include "prx/libSceAgcDriver/Unified/include/PageTable.hpp"
#include "prx/libSceAgcDriver/Execution/include/GuestMemory.hpp"
#include "prx/libSceAgcDriver/Unified/include/Downgrades.hpp"
#include "prx/libSceAgcDriver/Unified/include/RouteMemory.hpp"
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace AgcDriver::Unified::Events {

namespace {

constexpr std::size_t WindowNumbers = (std::size_t{1} << 48u) / WindowBytes;

struct ThreadNoted {
    std::uint64_t count = 0;
    std::array<std::pair<std::uint64_t, std::uint64_t>, ThreadNotesKept> ranges{};
};

FastTls<ThreadNoted> threadNotedTls;
std::array<std::atomic<std::uint16_t>, WindowNumbers> windowSlots{};

bool isSwitchedOn(const char* name) {
    const char* value = std::getenv(name);
    return value == nullptr || *value == '\0' || std::strcmp(value, "0") != 0;
}

std::atomic<std::uint16_t>& heldSlot(std::uint64_t address) {
    return windowSlots[address / WindowBytes % WindowNumbers];
}

std::size_t takeWindow(std::uint64_t address) {
    static std::mutex taking;
    static std::size_t taken = 0;
    auto& held = heldSlot(address);
    std::lock_guard lock(taking);
    if (const auto slot = held.load(std::memory_order_relaxed); slot != 0u) return slot - 1u;
    const auto slot = std::min(taken++, WindowCount - 1u);
    held.store(static_cast<std::uint16_t>(slot + 1u), std::memory_order_release);
    return slot;
}

std::size_t windowOf(std::uint64_t address) {
    const auto slot = heldSlot(address).load(std::memory_order_acquire);
    return slot != 0u ? slot - 1u : takeWindow(address);
}

std::size_t regionOf(std::uint64_t address) {
    return windowOf(address) * WindowRegions + address / RegionBytes % WindowRegions;
}

}

std::uint64_t ThreadNotes() {
    return threadNotedTls.Get().count;
}

bool ThreadNotesSince(std::uint64_t count, std::vector<std::pair<std::uint64_t, std::uint64_t>>& ranges) {
    const auto& noted = threadNotedTls.Get();
    ranges.clear();
    if (noted.count - count > ThreadNotesKept) return false;
    for (; count != noted.count; ++count) {
        const auto& range = noted.ranges[count % ThreadNotesKept];
        if (ranges.empty() || ranges.back() != range) ranges.push_back(range);
    }
    if (ranges.size() < 2u) return true;
    std::ranges::sort(ranges);
    std::size_t last = 0;
    for (std::size_t index = 1; index < ranges.size(); ++index) {
        if (ranges[index].first <= ranges[last].second) ranges[last].second = std::max(ranges[last].second, ranges[index].second);
        else ranges[++last] = ranges[index];
    }
    ranges.resize(last + 1u);
    return true;
}

std::uint64_t StripedCount::Sum() const noexcept {
    std::uint64_t total = 0;
    for (const auto& slot : slots) total += slot.value.load(std::memory_order_relaxed);
    return total;
}

ChangeLog::ChangeLog(bool answersExactly) : regions(new std::atomic<std::uint64_t>[RegionCount]) {
    for (std::size_t region = 0; region < RegionCount; ++region) regions[region].store(0, std::memory_order_relaxed);
    recent.reset(new Recent[RecentCount]);
    static const auto mode = [] {
        if (!isSwitchedOn("APS5_RECODE_CHANGE_PARTS")) return PartsMode::Off;
        const char* value = std::getenv("APS5_RECODE_CHANGE_PARTS");
        return value != nullptr && std::strcmp(value, "compare") == 0 ? PartsMode::Compare : PartsMode::On;
    }();
    if (answersExactly) partsMode = mode;
    tracksSources = false;
}

ChangeLog::~ChangeLog() {
    for (auto& window : windows) delete window.load(std::memory_order_acquire);
}

ChangeLog::Window::Window(bool keepsParts, bool tracksSources) {
    if (keepsParts) parts.reset(new Parts[WindowBuckets]);
    if (tracksSources) sources.reset(new std::atomic<const char*>[WindowBuckets]());
}

ChangeLog::Window& ChangeLog::windowAt(std::size_t slot) {
    if (auto* held = windows[slot].load(std::memory_order_acquire)) return *held;
    std::lock_guard lock(makingWindows);
    if (auto* held = windows[slot].load(std::memory_order_acquire)) return *held;
    auto* made = new Window(partsMode != PartsMode::Off, tracksSources);
    windows[slot].store(made, std::memory_order_release);
    return *made;
}

template <typename Look>
bool ChangeLog::anyIn(std::uint64_t address, std::uint64_t bytes, std::uint64_t stamp, Look&& look) const {
    if (widest.load(std::memory_order_acquire) > stamp) return true;
    const auto last = (address + bytes - 1u) / BucketBytes;
    for (auto index = address / BucketBytes; index <= last;) {
        const auto regionLast = std::min(last, index | (BucketsPerRegion - 1u));
        const std::size_t slot = heldSlot(index * BucketBytes).load(std::memory_order_acquire);
        if (slot != 0u && regions[(slot - 1u) * WindowRegions + index / BucketsPerRegion % WindowRegions].load(std::memory_order_acquire) > stamp) {
            const auto* window = windows[slot - 1u].load(std::memory_order_acquire);
            if (window == nullptr) return true;
            for (auto at = index; at <= regionLast; ++at) {
                const auto place = at % WindowBuckets;
                if ((at == index || at % BucketsPerBlock == 0u) && look(Mark{*window, window->blocks[place / BucketsPerBlock], at, true})) return true;
                if (look(Mark{*window, window->buckets[place], at, false})) return true;
            }
        }
        index = regionLast + 1u;
    }
    return false;
}

template <typename Visit>
ChangeLog::Walk ChangeLog::walkNotes(std::uint64_t next, std::uint64_t stamp, Visit&& visit) const {
    const auto count = std::min<std::uint64_t>(next, RecentCount);
    std::uint32_t older = 0;
    RecentEntry entry;
    for (std::uint64_t step = 1; step <= count; ++step) {
        const auto read = readRecent(next - step, entry);
        if (read == RecentRead::Busy || read == RecentRead::Overwritten) return Walk::Lost;
        if (entry.epoch <= stamp) {
            if (++older == 16u) return Walk::Ended;
            continue;
        }
        older = 0;
        if (visit(entry)) return Walk::Stopped;
    }
    return next <= RecentCount ? Walk::Ended : Walk::Lost;
}

bool ChangeLog::sleptIn(std::uint64_t address, std::uint64_t bytes) const noexcept {
    const auto* pages = sleepers.load(std::memory_order_acquire);
    return pages != nullptr && !isWide(address, bytes) && pages->AskedAsleep(address, bytes);
}

void ChangeLog::Watch(std::uint64_t address, std::uint64_t bytes) const noexcept {
    if (const auto* pages = sleepers.load(std::memory_order_acquire); pages != nullptr && bytes != 0u && !isWide(address, bytes)) pages->Watch(address, bytes);
}

bool ChangeLog::ChangedSincePrecise(std::uint64_t address, std::uint64_t bytes, std::uint64_t stamp, std::uintptr_t owner, std::uintptr_t* changedOwner) const {
    if (bytes != 0u && sleptIn(address, bytes)) {
        if (changedOwner != nullptr) *changedOwner = 0;
        return true;
    }
    if (!ChangedSince(address, bytes, stamp, owner)) return false;
    const auto coarse = [&] {
        if (changedOwner != nullptr) *changedOwner = ChangedOwner(address, bytes, stamp);
        return true;
    };
    if (!recent) return coarse();
    const auto settled = partsMode == PartsMode::Compare ? SettledSerial() : 0u;
    const auto before = recentNext.load(std::memory_order_acquire);
    if (const auto exact = exactSince(address, bytes, stamp, owner); exact == Exact::Unchanged || (exact == Exact::Changed && changedOwner == nullptr)) {
        knownExactly.Add();
        if (partsMode == PartsMode::Compare) compareWithNotes(address, bytes, stamp, owner, exact == Exact::Changed, before, settled);
        return exact == Exact::Changed;
    }
    searched.Add();
    const auto walk = walkNotes(recentNext.load(std::memory_order_acquire), stamp, [&](const RecentEntry& entry) {
        if (entry.begin >= address + bytes || entry.end <= address || (owner != 0u && entry.owner == owner)) return false;
        if (changedOwner != nullptr) *changedOwner = entry.owner;
        return true;
    });
    return walk == Walk::Lost ? coarse() : walk == Walk::Stopped;
}

void ChangeLog::compareWithNotes(std::uint64_t address, std::uint64_t bytes, std::uint64_t stamp, std::uintptr_t owner, bool answer, std::uint64_t before, std::uint64_t settled) const {
    constexpr std::uint64_t Printed = 8;
    const auto now = recentNext.load(std::memory_order_acquire);
    for (auto position = before; answer && position < now; ++position) {
        RecentEntry entry;
        if (readRecent(position, entry) != RecentRead::Read) return;
    }
    RecentEntry found;
    const auto walk = walkNotes(answer ? now : before, stamp, [&](const RecentEntry& entry) {
        if (entry.begin >= address + bytes || entry.end <= address || (owner != 0u && entry.owner == owner) || (!answer && entry.epoch > settled)) return false;
        found = entry;
        return true;
    });
    if (walk == Walk::Lost) return;
    compared.Add();
    if ((walk == Walk::Stopped) == answer) return;
    auto& differs = answer ? inventedChanges : missedChanges;
    differs.Add();
    if (differs.Sum() > Printed) return;
    std::fprintf(stderr, "[recode-events-compare] 0x%llx+0x%llx since %llu: the marks say %s, the list %s (0x%llx-0x%llx note %llu)\n", static_cast<unsigned long long>(address), static_cast<unsigned long long>(bytes), static_cast<unsigned long long>(stamp), answer ? "changed" : "unchanged", answer ? "knows no change" : "has a change", static_cast<unsigned long long>(found.begin), static_cast<unsigned long long>(found.end), static_cast<unsigned long long>(found.epoch));
}

bool ChangeLog::ChangedRangesSince(std::uint64_t address, std::uint64_t bytes, std::uint64_t stamp, std::uintptr_t owner, std::vector<std::pair<std::uint64_t, std::uint64_t>>& ranges) const {
    if (!recent || bytes == 0u) return false;
    if (sleptIn(address, bytes)) sleepers.load(std::memory_order_acquire)->AppendSleeping(address, bytes, ranges);
    const auto end = address + bytes;
    const auto walk = walkNotes(recentNext.load(std::memory_order_acquire), stamp, [&](const RecentEntry& entry) {
        if (entry.begin < end && entry.end > address && (owner == 0u || entry.owner != owner)) ranges.emplace_back(std::max(entry.begin, address), std::min(entry.end, end));
        return false;
    });
    return walk != Walk::Lost;
}

const char* ChangeLog::SourceWithoutOwner(std::uint64_t address, std::uint64_t bytes, std::uint64_t stamp) const {
    if (!tracksSources || bytes == 0 || isWide(address, bytes)) return nullptr;
    bool blockMoved = false;
    const char* found = nullptr;
    static_cast<void>(anyIn(address, bytes, stamp, [&](const Mark& mark) {
        const bool noted = mark.bucket.epochWithoutOwner.load(std::memory_order_acquire) > stamp;
        if (mark.isBlock) {
            blockMoved = noted;
            return false;
        }
        if (!noted && !blockMoved) return false;
        const auto* source = mark.window.sources[mark.index % WindowBuckets].load(std::memory_order_relaxed);
        found = source != nullptr ? source : "untagged";
        return true;
    }));
    return found;
}

ChangeLog::Part ChangeLog::partIn(std::uint64_t bucket, std::uint64_t begin, std::uint64_t end) {
    const auto start = bucket * BucketBytes;
    const auto from = std::max(begin, start) - start;
    const auto to = std::min(end, start + BucketBytes) - start;
    return {0u, static_cast<std::uint32_t>(from / PartBytes), static_cast<std::uint32_t>((to - 1u) / PartBytes), 0u};
}

ChangeLog::Wanted ChangeLog::wantedIn(std::uint64_t bucket, std::uint64_t begin, std::uint64_t end, std::uintptr_t owner) {
    const auto start = bucket * BucketBytes;
    const auto from = std::max(begin, start) - start;
    const auto to = std::min(end, start + BucketBytes) - start;
    return {static_cast<std::uint32_t>(from / PartBytes), static_cast<std::uint32_t>((to - 1u) / PartBytes), static_cast<std::uint32_t>((from + PartBytes - 1u) / PartBytes), static_cast<std::uint32_t>(to / PartBytes), ownerTag(owner)};
}

void ChangeLog::keepPart(Parts& held, const Part& part, bool found) {
    auto* oldest = &held.notes[0];
    auto least = oldest->load(std::memory_order_relaxed);
    for (std::size_t index = 1; index < held.notes.size(); ++index) {
        const auto word = held.notes[index].load(std::memory_order_relaxed);
        if (word >= least) continue;
        least = word;
        oldest = &held.notes[index];
    }
    oldest->store(packed(part), std::memory_order_relaxed);
    const auto epoch = static_cast<std::uint32_t>(part.epoch);
    const auto advance = [epoch](std::atomic<std::uint32_t>& last) {
        if (static_cast<std::int32_t>(epoch - last.load(std::memory_order_relaxed)) > 0) last.store(epoch, std::memory_order_relaxed);
    };
    for (auto page = part.first / PartsPerPage; page <= part.last / PartsPerPage; ++page) {
        advance(held.pages[page]);
        if (!found) advance(held.stored[page]);
    }
}

bool ChangeLog::pagesUntouched(const PageNotes& pages, const Wanted& wanted, std::uint64_t newest, std::uint64_t stamp) {
    constexpr std::uint64_t Comparable = std::uint64_t{1} << 31u;
    if (newest - stamp >= Comparable) return false;
    for (auto page = wanted.first / PartsPerPage; page <= wanted.last / PartsPerPage; ++page) {
        if (static_cast<std::int32_t>(pages[page].load(std::memory_order_relaxed) - static_cast<std::uint32_t>(stamp)) > 0) return false;
    }
    return true;
}

ChangeLog::Exact ChangeLog::exactIn(const Bucket& bucket, const Parts& held, const Wanted& wanted, std::uint64_t stamp) const {
    constexpr int Tries = 4;
    for (int attempt = 0; attempt < Tries; ++attempt) {
        const auto before = bucket.version.load(std::memory_order_acquire);
        if ((before & 1u) != 0u) continue;
        auto oldest = ~std::uint64_t{0};
        bool certain = false;
        bool possible = false;
        for (const auto& note : held.notes) {
            const auto part = unpacked(note.load(std::memory_order_relaxed));
            oldest = std::min(oldest, part.epoch);
            if (part.epoch <= stamp || part.last < wanted.first || wanted.last < part.first) continue;
            const bool overlaps = std::max(part.first, wanted.wholeBegin) < std::min(part.last + 1u, wanted.wholeEnd);
            (overlaps && (wanted.owner == 0u || part.owner != wanted.owner) ? certain : possible) = true;
        }
        const bool isOpen = !certain && (possible || oldest > stamp);
        const bool untouched = isOpen && pagesUntouched(held.pages, wanted, bucket.epoch.load(std::memory_order_relaxed), stamp);
        std::atomic_thread_fence(std::memory_order_acquire);
        if (bucket.version.load(std::memory_order_relaxed) != before) continue;
        return certain ? Exact::Changed : isOpen && !untouched ? Exact::Unknown : Exact::Unchanged;
    }
    return Exact::Unknown;
}

ChangeLog::Exact ChangeLog::exactSince(std::uint64_t address, std::uint64_t bytes, std::uint64_t stamp, std::uintptr_t owner) const {
    if (partsMode == PartsMode::Off || bytes > ExactBytes || widest.load(std::memory_order_acquire) > stamp) return Exact::Unknown;
    bool unknown = false;
    bool exempted = false;
    const bool isChanged = anyIn(address, bytes, stamp, [&](const Mark& mark) {
        if (mark.bucket.epoch.load(std::memory_order_acquire) <= stamp) return false;
        if (mark.isBlock) return moved(read(mark.bucket), stamp, owner, exempted);
        const auto exact = exactIn(mark.bucket, mark.window.parts[mark.index % WindowBuckets], wantedIn(mark.index, address, address + bytes, owner), stamp);
        unknown = unknown || exact == Exact::Unknown;
        return exact == Exact::Changed;
    });
    return isChanged ? Exact::Changed : unknown ? Exact::Unknown : Exact::Unchanged;
}

void ChangeLog::raise(std::atomic<std::uint64_t>& held, std::uint64_t epoch) {
    auto seen = held.load(std::memory_order_relaxed);
    while (seen < epoch && !held.compare_exchange_weak(seen, epoch, std::memory_order_release, std::memory_order_relaxed)) {
    }
}

void ChangeLog::noteBucket(Bucket& bucket, std::uint64_t epoch, std::uintptr_t owner, bool isCpu, bool found, Parts* parts, const Part& part) {
    const auto version = bucket.version.load(std::memory_order_relaxed);
    bucket.version.store(version + 1u, std::memory_order_relaxed);
    std::atomic_thread_fence(std::memory_order_release);
    const auto advance = [epoch](std::atomic<std::uint64_t>& held) {
        if (held.load(std::memory_order_relaxed) < epoch) held.store(epoch, std::memory_order_release);
    };
    const auto newest = bucket.epoch.load(std::memory_order_relaxed);
    const bool isNewest = newest < epoch;
    if (bucket.owner.load(std::memory_order_relaxed) != owner) {
        if (isNewest) {
            bucket.epochByOthers.store(newest, std::memory_order_relaxed);
            bucket.owner.store(owner, std::memory_order_relaxed);
        } else {
            advance(bucket.epochByOthers);
        }
    }
    advance(bucket.epoch);
    if (owner == 0) advance(bucket.epochWithoutOwner);
    if (isCpu) advance(bucket.epochCpu);
    if (!found) advance(bucket.epochStored);
    if (parts != nullptr) keepPart(*parts, part, found);
    bucket.version.store(version + 2u, std::memory_order_release);
}

bool ChangeLog::moved(const Seen& seen, std::uint64_t stamp, std::uintptr_t owner, bool& exempted) {
    if (seen.epoch <= stamp) return false;
    if (owner != 0 && seen.owner == owner && seen.epochByOthers <= stamp) {
        exempted = true;
        return false;
    }
    return true;
}

std::uint64_t ChangeLog::Note(std::uint64_t address, std::uint64_t bytes, std::uintptr_t owner, const char* source) {
    return noteImpl(address, bytes, owner, source, false);
}

std::uint64_t ChangeLog::noteImpl(std::uint64_t address, std::uint64_t bytes, std::uintptr_t owner, const char* source, bool isCpu, bool found) {
    if (bytes == 0) return Serial();
    const auto slot = writerSlot();
    std::unique_lock late(lateWriters, std::defer_lock);
    if (slot == WriterSlots - 1u) late.lock();
    writing[slot].store(Serial() + 1u, std::memory_order_relaxed);
    const auto epoch = (state.fetch_add(OneNote + 1u, std::memory_order_acq_rel) >> WriterBits) + 1u;
    if (!found) raise(storedSerial, epoch);
    notes.Add();
    auto& noted = threadNotedTls.Get();
    noted.ranges[noted.count++ % ThreadNotesKept] = {address, address + bytes};
    const auto last = (address + bytes - 1) / BucketBytes;
    const auto position = recent ? recentNext.fetch_add(1, std::memory_order_acq_rel) : 0u;
    auto* const kept = recent ? &recent[position & (RecentCount - 1)] : nullptr;
    if (kept != nullptr) {
        kept->sequence.store(position * 2u + 1u, std::memory_order_relaxed);
        std::atomic_thread_fence(std::memory_order_release);
        kept->begin.store(address, std::memory_order_relaxed);
        kept->end.store(address + bytes, std::memory_order_relaxed);
        kept->epoch.store(epoch, std::memory_order_relaxed);
        kept->owner.store(owner, std::memory_order_relaxed);
    }
    if (isWide(address, bytes)) {
        raise(widest, epoch);
        for (std::size_t region = 0; region < RegionCount; ++region) raise(regions[region], epoch);
    } else {
        for (auto index = address / BucketBytes; index <= last;) {
            auto& window = windowAt(windowOf(index * BucketBytes));
            const auto windowLast = std::min(last, index | (WindowBuckets - 1u));
            while (index <= windowLast) {
                const auto place = index % WindowBuckets;
                if (index % BucketsPerBlock == 0 && index * BucketBytes >= address && (index + BucketsPerBlock) * BucketBytes - address <= bytes) {
                    std::lock_guard lock(blockStripes[index / BucketsPerBlock % WriterStripes]);
                    noteBucket(window.blocks[place / BucketsPerBlock], epoch, owner, isCpu, found, nullptr, {});
                    if (window.sources && owner == 0u) {
                        for (std::uint64_t step = 0; step < BucketsPerBlock; ++step) window.sources[place + step].store(source, std::memory_order_relaxed);
                    }
                    index += BucketsPerBlock;
                    continue;
                }
                if (window.sources && owner == 0u) window.sources[place].store(source, std::memory_order_relaxed);
                auto part = partIn(index, address, address + bytes);
                part.epoch = epoch;
                part.owner = ownerTag(owner);
                std::lock_guard lock(stripes[index % WriterStripes]);
                noteBucket(window.buckets[place], epoch, owner, isCpu, found, window.parts ? &window.parts[place] : nullptr, part);
                ++index;
            }
        }
        for (auto region = address / RegionBytes; region <= (address + bytes - 1) / RegionBytes; ++region) raise(regions[regionOf(region * RegionBytes)], epoch);
    }
    if (kept != nullptr) kept->sequence.store(position * 2u + 2u, std::memory_order_release);
    writing[slot].store(0u, std::memory_order_release);
    state.fetch_sub(1u, std::memory_order_release);
    return epoch;
}

std::size_t ChangeLog::writerSlot() {
    constexpr std::size_t LineSlots = 64u / sizeof(std::uint64_t);
    constexpr std::size_t Lines = WriterSlots / LineSlots;
    static std::atomic<std::uint64_t> next{0};
    static FastTlsScalar cached;
    auto& held = cached.Get();
    if (held == 0u) held = std::min<std::uint64_t>(next.fetch_add(1u, std::memory_order_relaxed), WriterSlots - 1u) + 1u;
    const auto writer = static_cast<std::size_t>(held - 1u);
    return writer % Lines * LineSlots + writer / Lines;
}

std::uint64_t ChangeLog::SettledSerial() const {
    const auto seen = state.load(std::memory_order_acquire);
    auto settled = seen >> WriterBits;
    if ((seen & (OneNote - 1u)) == 0u) return settled;
    for (const auto& slot : writing) {
        if (const auto from = slot.load(std::memory_order_acquire); from != 0u) settled = std::min(settled, from - 1u);
    }
    return settled;
}

ChangeLog::RecentRead ChangeLog::readRecent(std::uint64_t index, RecentEntry& out) const {
    const auto& entry = recent[index & (RecentCount - 1)];
    const auto expected = index * 2u + 2u;
    const auto before = entry.sequence.load(std::memory_order_acquire);
    if (before > expected) return RecentRead::Overwritten;
    if (before != expected) return RecentRead::Busy;
    out = {entry.begin.load(std::memory_order_relaxed), entry.end.load(std::memory_order_relaxed), entry.epoch.load(std::memory_order_relaxed), entry.owner.load(std::memory_order_relaxed)};
    std::atomic_thread_fence(std::memory_order_acquire);
    const auto after = entry.sequence.load(std::memory_order_relaxed);
    if (after == expected) return RecentRead::Read;
    return after > expected ? RecentRead::Overwritten : RecentRead::Busy;
}

ChangeLog::Seen ChangeLog::read(const Bucket& bucket) const {
    for (;;) {
        const auto before = bucket.version.load(std::memory_order_acquire);
        if ((before & 1u) != 0) continue;
        Seen seen{bucket.epoch.load(std::memory_order_relaxed), bucket.owner.load(std::memory_order_relaxed), bucket.epochByOthers.load(std::memory_order_relaxed)};
        std::atomic_thread_fence(std::memory_order_acquire);
        if (bucket.version.load(std::memory_order_relaxed) == before) return seen;
    }
}

bool ChangeLog::ChangedSince(std::uint64_t address, std::uint64_t bytes, std::uint64_t stamp, std::uintptr_t owner, bool* exemptedOut) const {
    if (bytes == 0) return false;
    if (!sleptIn(address, bytes)) return changedSince(address, bytes, stamp, owner, exemptedOut);
    const auto stripe = StripedCount::Stripe();
    queries.Add(stripe);
    changed.Add(stripe);
    if (exemptedOut != nullptr) *exemptedOut = false;
    return true;
}

bool ChangeLog::RecordChangedSince(std::uint64_t address, std::uint64_t bytes, std::uint64_t stamp, std::uintptr_t owner) const {
    return bytes != 0u && changedSince(address, bytes, stamp, owner, nullptr);
}

bool ChangeLog::changedSince(std::uint64_t address, std::uint64_t bytes, std::uint64_t stamp, std::uintptr_t owner, bool* exemptedOut) const {
    const auto stripe = StripedCount::Stripe();
    queries.Add(stripe);
    if (stamp >= Serial()) {
        regionSkips.Add(stripe);
        if (exemptedOut != nullptr) *exemptedOut = false;
        return false;
    }
    bool looked = false;
    bool exempted = false;
    if (isWide(address, bytes) || anyIn(address, bytes, stamp, [&](const Mark& mark) {
            looked = true;
            return mark.bucket.epoch.load(std::memory_order_acquire) > stamp && (owner == 0u || moved(read(mark.bucket), stamp, owner, exempted));
        })) {
        changed.Add(stripe);
        return true;
    }
    if (!looked) regionSkips.Add(stripe);
    if (exempted) {
        ownerExempt.Add(stripe);
        if (exemptedOut != nullptr) *exemptedOut = true;
    }
    return false;
}

std::uintptr_t ChangeLog::ChangedOwner(std::uint64_t address, std::uint64_t bytes, std::uint64_t stamp) const {
    if (bytes == 0 || isWide(address, bytes)) return 0;
    Seen block;
    Seen latest;
    const bool found = anyIn(address, bytes, stamp, [&](const Mark& mark) {
        const auto seen = read(mark.bucket);
        if (mark.isBlock) {
            block = seen;
            return false;
        }
        latest = block.epoch > seen.epoch ? block : seen;
        return latest.epoch > stamp;
    });
    return found ? latest.owner : 0;
}

bool ChangeLog::ChangedWithoutOwnerSince(std::uint64_t address, std::uint64_t bytes, std::uint64_t stamp) const {
    if (bytes == 0) return false;
    return sleptIn(address, bytes) || isWide(address, bytes) || anyIn(address, bytes, stamp, [&](const Mark& mark) { return mark.bucket.epochWithoutOwner.load(std::memory_order_acquire) > stamp; });
}

bool ChangeLog::LatestHasOwnerlessWrite(std::uint64_t address, std::uint64_t bytes) const {
    if (bytes == 0) return false;
    if (sleptIn(address, bytes) || isWide(address, bytes)) return true;
    Seen block;
    return anyIn(address, bytes, 0u, [&](const Mark& mark) {
        const auto seen = read(mark.bucket);
        if (mark.isBlock) {
            block = seen;
            return false;
        }
        const auto latest = block.epoch > seen.epoch ? block : seen;
        return latest.epoch != 0u && latest.owner == 0u;
    });
}

std::uint64_t ChangeLog::NoteCpu(std::uint64_t address, std::uint64_t bytes, const char* source) {
    return noteImpl(address, bytes, 0, source, true);
}

std::uint64_t ChangeLog::NoteCpuFound(std::uint64_t address, std::uint64_t bytes, const char* source) {
    return noteImpl(address, bytes, 0, source, true, true);
}

bool ChangeLog::storedIn(const Mark& mark, const Wanted& wanted, std::uint64_t stamp) {
    if (mark.bucket.epochStored.load(std::memory_order_acquire) <= stamp) return false;
    if (mark.isBlock || mark.window.parts == nullptr) return true;
    constexpr int Tries = 4;
    const auto& held = mark.window.parts[mark.index % WindowBuckets];
    for (int attempt = 0; attempt < Tries; ++attempt) {
        const auto before = mark.bucket.version.load(std::memory_order_acquire);
        if ((before & 1u) != 0u) continue;
        const bool untouched = pagesUntouched(held.stored, wanted, mark.bucket.epoch.load(std::memory_order_relaxed), stamp);
        std::atomic_thread_fence(std::memory_order_acquire);
        if (mark.bucket.version.load(std::memory_order_relaxed) == before) return !untouched;
    }
    return true;
}

bool ChangeLog::StoredSince(std::uint64_t address, std::uint64_t bytes, std::uint64_t stamp) const {
    if (bytes == 0 || stamp >= Serial()) return false;
    if (isWide(address, bytes)) return true;
    if (stamp >= storedSerial.load(std::memory_order_acquire)) return false;
    return anyIn(address, bytes, stamp, [&](const Mark& mark) { return storedIn(mark, wantedIn(mark.index, address, address + bytes, 0u), stamp); });
}

bool ChangeLog::ChangedByCpuSince(std::uint64_t address, std::uint64_t bytes, std::uint64_t stamp) const {
    if (bytes == 0) return false;
    return sleptIn(address, bytes) || isWide(address, bytes) || anyIn(address, bytes, stamp, [&](const Mark& mark) { return mark.bucket.epochCpu.load(std::memory_order_acquire) > stamp; });
}

bool ChangeLog::RegionsChangedSince(std::span<const std::uint32_t> regionIndices, std::uint64_t stamp) const {
    return std::ranges::any_of(regionIndices, [&](std::uint32_t region) { return RegionChangedSince(region, stamp); });
}

ChangeLog::NoteRead ChangeLog::NoteAt(std::uint64_t position, Noted& note) const {
    RecentEntry entry;
    const auto read = readRecent(position, entry);
    if (read != RecentRead::Read) return read == RecentRead::Busy ? NoteRead::Busy : NoteRead::Lost;
    note = {entry.begin, entry.end};
    return NoteRead::Read;
}

void ChangeLog::AppendRegions(std::uint64_t address, std::uint64_t bytes, std::vector<std::uint32_t>& regionIndices) {
    if (bytes == 0) return;
    Shared().Watch(address, bytes);
    if (isWide(address, bytes)) {
        for (std::uint32_t region = 0; region < RegionCount; ++region) regionIndices.push_back(region);
        return;
    }
    for (auto region = address / RegionBytes; region <= (address + bytes - 1) / RegionBytes; ++region) regionIndices.push_back(static_cast<std::uint32_t>(regionOf(region * RegionBytes)));
}

ChangeLogCounts ChangeLog::Counts() const {
    const auto held = static_cast<std::uint64_t>(std::ranges::count_if(windows, [](const auto& window) { return window.load(std::memory_order_relaxed) != nullptr; }));
    return {knownExactly.Sum(), searched.Sum(), compared.Sum(), missedChanges.Sum(), inventedChanges.Sum(), held, notes.Sum(), queries.Sum(), regionSkips.Sum(), changed.Sum(), ownerExempt.Sum()};
}

namespace {

FastTlsScalar storeOwnerTls;

void noteStore(std::uint64_t address, std::uint64_t bytes) {
    const auto owner = static_cast<std::uintptr_t>(storeOwnerTls.Get());
    if (owner == 0u) Downgrades::WatchTouch("a guest store", address, bytes);
    Shared().Note(address, bytes, owner, "guest store");
}

}

StoreOwner::StoreOwner(std::uintptr_t owner) : previous(static_cast<std::uintptr_t>(storeOwnerTls.Get())) {
    storeOwnerTls.Get() = static_cast<std::uint64_t>(owner);
}

StoreOwner::~StoreOwner() {
    storeOwnerTls.Get() = static_cast<std::uint64_t>(previous);
}

ChangeLog& Shared() {
    static ChangeLog& log = []() -> ChangeLog& {
        auto& created = *new ChangeLog();
        GuestMemory::SetStoreHook(noteStore);
        return created;
    }();
    return log;
}

ChangeLog& Images() {
    static ChangeLog& log = *new ChangeLog(false);
    return log;
}

ChangeLog& GpuWrites() {
    static ChangeLog& log = *new ChangeLog();
    return log;
}

void NoteRanges(std::span<const std::pair<std::uint64_t, std::uint64_t>> ranges, std::uintptr_t owner, const char* source) {
    for (const auto& [begin, end] : ranges) {
        if (end > begin) Shared().Note(begin, end - begin, owner, source);
    }
    RouteMemory::NoteGpuWrites(ranges);
}

}
