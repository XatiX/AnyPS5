#include "prx/libSceAgcDriver/Unified/include/ConsumePublishes.hpp"
#include "prx/libSceAgcDriver/Unified/include/FastLock.hpp"
#include "prx/libSceAgcDriver/Unified/include/RouteDefaults.hpp"
#include "prx/libSceAgcDriver/Unified/include/Waits.hpp"
#include <algorithm>
#include <array>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <mutex>
#include <shared_mutex>
#include <vector>

namespace AgcDriver::Unified::ConsumePublishes {

namespace {

constexpr std::uint32_t SlotCount = 16u;
constexpr std::size_t CoverCount = 64u;

struct alignas(64) Slot {
    std::atomic<bool> taken{false};
    std::atomic<std::uint32_t> owner{0};
    SrwMutex mutex;
    std::vector<std::pair<std::uint64_t, std::uint64_t>> ranges;
    bool everything = false;
};

std::array<Slot, SlotCount>& slots = *new std::array<Slot, SlotCount>;
std::atomic<std::uint32_t> active{0};
std::atomic<std::uint32_t> unslotted{0};
std::atomic<std::uint32_t> ended{0};
std::atomic<std::uint32_t> waiters{0};
std::atomic<std::uint64_t> passed{0};
std::atomic<std::uint64_t> overlapped{0};
std::atomic<std::uint64_t> covered{0};
FastTlsScalar localDepth;
FastTlsScalar localUnslotted;

void addRanges(Slot& slot, std::span<const std::pair<std::uint64_t, std::uint64_t>> added) {
    auto& ranges = slot.ranges;
    ranges.insert(ranges.end(), added.begin(), added.end());
    std::ranges::sort(ranges);
    std::size_t kept = 0;
    for (const auto& range : ranges) {
        if (kept != 0u && range.first <= ranges[kept - 1u].second) ranges[kept - 1u].second = std::max(ranges[kept - 1u].second, range.second);
        else ranges[kept++] = range;
    }
    ranges.resize(kept);
}

bool overlaps(const std::vector<std::pair<std::uint64_t, std::uint64_t>>& held, GuestRanges asked) {
    if (held.empty()) return false;
    return std::ranges::any_of(asked, [&](const auto& range) {
        if (range.second <= range.first) return false;
        const auto next = std::ranges::upper_bound(held, range.first, {}, [](const auto& entry) { return entry.second; });
        return next != held.end() && next->first < range.second;
    });
}

bool blocks(const GuestRanges* asked) noexcept {
    if (active.load(std::memory_order_acquire) <= localDepth.Get()) return false;
    if (asked == nullptr || unslotted.load(std::memory_order_acquire) > localUnslotted.Get()) return true;
    const auto self = CurrentThreadIdFast();
    return std::ranges::any_of(slots, [&](Slot& slot) {
        const auto owner = slot.owner.load(std::memory_order_acquire);
        if (owner == 0u || owner == self) return false;
        std::shared_lock lock(slot.mutex);
        return slot.everything || overlaps(slot.ranges, *asked);
    });
}

void awaitWhile(const GuestRanges* asked) noexcept {
    bool spun = false;
    for (;;) {
        const auto seen = ended.load(std::memory_order_acquire);
        if (!blocks(asked)) return;
        if (!spun) {
            spun = true;
            if (Waits::Spin(Waits::Kind::Publish, [&] { return ended.load(std::memory_order_acquire) != seen; })) continue;
        }
        const auto sleptAt = Waits::Now();
        waiters.fetch_add(1u, std::memory_order_seq_cst);
        if (ended.load(std::memory_order_seq_cst) == seen) ended.wait(seen, std::memory_order_acquire);
        waiters.fetch_sub(1u, std::memory_order_release);
        Waits::NoteSleep(Waits::Kind::Publish, sleptAt);
    }
}

Cover& waitedFor(std::uint64_t submission) noexcept {
    static FastTls<std::array<Cover, CoverCount>> waitedTls;
    return waitedTls.Get()[submission % CoverCount];
}

}

bool Covered(const Cover& cover) noexcept {
    if (cover.submission == 0u) return false;
    const auto& waited = waitedFor(cover.submission);
    if (waited.submission != cover.submission || waited.floor != cover.floor) return false;
    covered.fetch_add(1u, std::memory_order_relaxed);
    return true;
}

void NoteCovered(const Cover& cover) noexcept {
    if (cover.submission != 0u) waitedFor(cover.submission) = cover;
}

Scope::Scope() noexcept : slot(SlotCount) {
    for (std::uint32_t index = 0; index < SlotCount; ++index) {
        if (slots[index].taken.load(std::memory_order_relaxed) || slots[index].taken.exchange(true, std::memory_order_acquire)) continue;
        slot = index;
        slots[index].owner.store(CurrentThreadIdFast(), std::memory_order_seq_cst);
        break;
    }
    if (slot == SlotCount) {
        ++localUnslotted.Get();
        unslotted.fetch_add(1u, std::memory_order_seq_cst);
    }
    ++localDepth.Get();
    active.fetch_add(1u, std::memory_order_seq_cst);
}

Scope::~Scope() noexcept {
    if (slot == SlotCount) {
        --localUnslotted.Get();
        unslotted.fetch_sub(1u, std::memory_order_seq_cst);
    } else {
        auto& held = slots[slot];
        held.owner.store(0u, std::memory_order_seq_cst);
        {
            std::lock_guard lock(held.mutex);
            held.ranges.clear();
            held.everything = false;
        }
        held.taken.store(false, std::memory_order_release);
    }
    --localDepth.Get();
    active.fetch_sub(1u, std::memory_order_seq_cst);
    ended.fetch_add(1u, std::memory_order_seq_cst);
    if (waiters.load(std::memory_order_seq_cst) != 0u) {
        Waits::NoteWake(Waits::Kind::Publish);
        ended.notify_all();
    }
}

void Scope::AnnounceEverything() {
    if (slot == SlotCount) return;
    std::lock_guard lock(slots[slot].mutex);
    slots[slot].everything = true;
}

void Scope::AnnouncePages(std::span<const std::uint64_t> pages) {
    if (slot == SlotCount || pages.empty()) return;
    static FastTls<std::vector<std::pair<std::uint64_t, std::uint64_t>>> runsTls;
    auto& runs = runsTls.Get();
    runs.clear();
    for (const auto page : pages) {
        const auto address = page * PageBytes;
        if (!runs.empty() && runs.back().second == address) runs.back().second += PageBytes;
        else runs.emplace_back(address, address + PageBytes);
    }
    std::lock_guard lock(slots[slot].mutex);
    addRanges(slots[slot], runs);
}

void Scope::Announce(std::span<const DirtyRange> ranges) {
    if (slot == SlotCount || ranges.empty()) return;
    static FastTls<std::vector<std::pair<std::uint64_t, std::uint64_t>>> runsTls;
    auto& runs = runsTls.Get();
    runs.clear();
    for (const auto& range : ranges) {
        if (range.size == 0u) continue;
        const auto first = range.address & ~(PageBytes - 1u);
        const auto last = (range.address + range.size + PageBytes - 1u) & ~(PageBytes - 1u);
        if (!runs.empty() && first <= runs.back().second && last >= runs.back().first) {
            if (first < runs.back().first) runs.back().first = first;
            if (last > runs.back().second) runs.back().second = last;
        } else {
            runs.emplace_back(first, last);
        }
    }
    if (runs.empty()) return;
    std::lock_guard lock(slots[slot].mutex);
    addRanges(slots[slot], runs);
}

void Scope::AnnounceSpans(std::span<const std::pair<std::uint64_t, std::uint64_t>> spans) {
    if (slot == SlotCount || spans.empty()) return;
    static FastTls<std::vector<std::pair<std::uint64_t, std::uint64_t>>> runsTls;
    auto& runs = runsTls.Get();
    runs.clear();
    for (const auto& [address, size] : spans) {
        if (size == 0u) continue;
        const auto first = address & ~(PageBytes - 1u);
        const auto last = (address + size + PageBytes - 1u) & ~(PageBytes - 1u);
        if (!runs.empty() && first <= runs.back().second && last >= runs.back().first) {
            if (first < runs.back().first) runs.back().first = first;
            if (last > runs.back().second) runs.back().second = last;
        } else {
            runs.emplace_back(first, last);
        }
    }
    if (runs.empty()) return;
    std::lock_guard lock(slots[slot].mutex);
    addRanges(slots[slot], runs);
}

bool InFlight() noexcept {
    return active.load(std::memory_order_acquire) > localDepth.Get();
}

void Await() noexcept {
    if (InFlight()) awaitWhile(nullptr);
}

void AwaitOver(GuestRanges ranges) noexcept {
    if (!InFlight()) return;
    if (!blocks(&ranges)) {
        passed.fetch_add(1u, std::memory_order_relaxed);
        return;
    }
    overlapped.fetch_add(1u, std::memory_order_relaxed);
    awaitWhile(&ranges);
}

std::string CensusLine() {
    char text[224];
    std::snprintf(text, sizeof(text), "[recode-publishes] operations recorded beside a consume of other memory %llu, held for one of their own %llu, with unknown addresses but covered by an earlier wait %llu", static_cast<unsigned long long>(passed.exchange(0u, std::memory_order_relaxed)), static_cast<unsigned long long>(overlapped.exchange(0u, std::memory_order_relaxed)), static_cast<unsigned long long>(covered.exchange(0u, std::memory_order_relaxed)));
    return text;
}

}
