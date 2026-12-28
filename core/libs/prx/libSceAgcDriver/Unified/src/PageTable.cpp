#include "prx/libSceAgcDriver/Unified/include/PageTable.hpp"
#include "prx/libSceAgcDriver/Unified/include/FastLock.hpp"
#include "prx/libSceAgcDriver/Unified/include/CpuCacheProfile.hpp"
#include <algorithm>
#include <bit>
#include <cstdlib>
#include <cstring>
#include <thread>
#include <utility>

namespace AgcDriver::Unified {

namespace {

std::uint64_t firstPage(std::uint64_t address) {
    return address / PageBytes;
}

std::uint64_t endPage(std::uint64_t address, std::uint64_t size) {
    return (address + size + PageBytes - 1) / PageBytes;
}

std::size_t slotOf(std::uint64_t page) {
    return static_cast<std::size_t>(page % RegionPages);
}

bool hashesBusyOncePerFrame() {
    static const bool once = std::getenv("APS5_RECODE_BUSY_HASH_EVERY_CONSUME") == nullptr;
    return once;
}

}

std::uint8_t PageTable::noteWritten(Region& region, std::uint64_t page, std::uint32_t epoch) {
    const auto slot = slotOf(page);
    const auto bit = std::uint64_t{1} << (slot % 64);
    if ((region.failedOpen[slot / 64].load(std::memory_order_acquire) & bit) != 0u) return 0;
    if (streams) noteStreamWrite(region, page);
    auto& streak = region.streak[slot];
    auto& last = region.lastConsume[slot];
    if (last == epoch) {
        ++counts.sameFrameWrites;
        auto& same = region.sameFrameCount[slot];
        if (same < 255u) ++same;
        if (framePaced && same >= 2u && streak < BusyAfterWrites) streak = BusyAfterWrites;
        return streak;
    }
    region.sameFrameCount[slot] = 0;
    const auto consecutive = last + 1 == epoch ? static_cast<std::uint8_t>(std::min<int>(streak + 1, 255)) : std::uint8_t{1};
    if (framePaced) {
        auto& history = region.history[slot];
        const auto gap = epoch - last;
        history = gap >= HistoryFrames ? std::uint8_t{0} : static_cast<std::uint8_t>(history << gap);
        ++counts.writesByHistory[static_cast<std::size_t>(std::popcount(history))];
        history |= 1u;
        streak = windowed ? static_cast<std::uint8_t>(std::popcount(history)) : consecutive;
    } else {
        streak = consecutive;
    }
    last = epoch;
    return streak;
}

void PageTable::forget(Region& region, std::size_t slot) {
    region.streak[slot] = 0;
    region.history[slot] = 0;
    region.sameFrameCount[slot] = 0;
}

PageTable::Region* PageTable::tracked(std::uint64_t page) const {
    const auto index = page / RegionPages;
    if (index >= LeafCount * LeafRegions) return nullptr;
    const auto* leaf = leaves[index >> LeafBits].load(std::memory_order_acquire);
    return leaf == nullptr ? nullptr : leaf->regions[index & (LeafRegions - 1)].load(std::memory_order_acquire);
}

PageTable::Region* PageTable::regionOf(std::uint64_t page, bool create) {
    const auto index = page / RegionPages;
    const bool farRegion = index >= LeafCount * LeafRegions;
    if (farRegion) {
        if (const auto found = farRegions.find(index); found != farRegions.end()) return found->second;
    } else if (auto* found = tracked(page)) {
        return found;
    }
    if (!create) return nullptr;
    auto* region = regions.emplace_back(index, std::make_unique<Region>()).second.get();
    region->regionIndex = index;
    if (farRegion) {
        farRegions.emplace(index, region);
        return region;
    }
    const auto leafIndex = index >> LeafBits;
    const auto regionInLeaf = index & (LeafRegions - 1);
    auto* leaf = leaves[leafIndex].load(std::memory_order_acquire);
    if (leaf == nullptr) {
        leaf = ownedLeaves.emplace_back(std::make_unique<Leaf>()).get();
        leaves[leafIndex].store(leaf, std::memory_order_release);
        leafPresent[leafIndex / 64u].fetch_or(std::uint64_t{1} << (leafIndex % 64u), std::memory_order_release);
    }
    leaf->regions[regionInLeaf].store(region, std::memory_order_release);
    leaf->present[regionInLeaf / 64u].fetch_or(std::uint64_t{1} << (regionInLeaf % 64u), std::memory_order_release);
    return region;
}

const PageTable::Region* PageTable::regionOf(std::uint64_t page) const {
    const auto index = page / RegionPages;
    if (index < LeafCount * LeafRegions) return tracked(page);
    const auto found = farRegions.find(index);
    return found == farRegions.end() ? nullptr : found->second;
}

Protection PageTable::protectionOf(PageState state) {
    switch (state) {
        case PageState::CpuClean: return Protection::ReadOnly;
        case PageState::GpuOwned: return Protection::NoAccess;
        default: return Protection::ReadWrite;
    }
}

void PageTable::appendChange(std::vector<ProtectionChange>& changes, std::uint64_t page, Protection protection) {
    const auto address = page * PageBytes;
    if (!changes.empty()) {
        auto& last = changes.back();
        if (last.protection == protection && last.address + last.size == address) {
            last.size += PageBytes;
            return;
        }
    }
    changes.push_back({address, PageBytes, protection});
}

void PageTable::list(std::uint64_t page) {
    auto* region = regionOf(page, true);
    const auto slot = slotOf(page);
    if (streamPage(*region, slot)) return;
    auto& word = region->listed[slot / 64];
    const auto bit = std::uint64_t{1} << (slot % 64);
    const auto prev = word.load(std::memory_order_relaxed);
    clearBusyChecked(*region, slot);
    if ((prev & bit) != 0) return;
    region->dirtyPages.fetch_add(1, std::memory_order_acq_rel);
    markRegionDirty(region->regionIndex);
    word.store(prev | bit, std::memory_order_release);
    dirty.push_back(page);
    dirtyMutationEpoch.fetch_add(1, std::memory_order_release);
}

void PageTable::noteRead(const Region& region, std::size_t word, std::uint64_t mask) noexcept {
    if (mask != 0u && (region.readNow[word].load(std::memory_order_relaxed) & mask) != mask) region.readNow[word].fetch_or(mask, std::memory_order_relaxed);
}

template <typename Visit>
void PageTable::eachWordIn(std::uint64_t address, std::uint64_t size, Visit&& visit) const noexcept {
    const auto end = endPage(address, size);
    for (auto page = firstPage(address); page < end;) {
        const auto slot = slotOf(page);
        const auto stop = slot + static_cast<std::size_t>(std::min<std::uint64_t>(end - page, RegionPages - slot));
        if (const auto* region = tracked(page); region != nullptr) {
            for (auto word = slot / 64u; word <= (stop - 1u) / 64u; ++word) {
                auto mask = ~std::uint64_t{0};
                if (word == slot / 64u) mask &= ~std::uint64_t{0} << (slot % 64u);
                if (word == (stop - 1u) / 64u) mask &= ~std::uint64_t{0} >> (63u - (stop - 1u) % 64u);
                if (visit(*region, word, mask)) return;
            }
        }
        page += stop - slot;
    }
}

bool PageTable::SleepingIn(std::uint64_t address, std::uint64_t size, std::uint64_t busyFloor) const noexcept {
    if (size == 0u || !AnySleeping() || !sleepFilter.MayOverlap(address, size)) return false;
    bool found = false;
    eachWordIn(address, size, [&](const Region& region, std::size_t word, std::uint64_t mask) {
        const auto bits = region.asleep[word].load(std::memory_order_acquire) & mask;
        return found = bits != 0u && (busyFloor == 0u || anyWrittenBefore(region, word, bits, busyFloor));
    });
    return found;
}

bool PageTable::AskedAsleep(std::uint64_t address, std::uint64_t size) const noexcept {
    if (size == 0u || !sleeps) return false;
    const auto first = firstPage(address);
    const auto end = endPage(address, size);
    const bool looks = AnySleeping() && sleepFilter.MayOverlap(address, size);
    bool found = false;
    static_cast<void>(forEachDirtyRegion(first / RegionPages, (end - 1u) / RegionPages + 1u, [&](std::uint64_t regionIndex, const Region& region) {
        if (region.dirtyPages.load(std::memory_order_acquire) == 0u) return false;
        const auto regionStart = regionIndex * RegionPages;
        const auto slot = static_cast<std::size_t>(std::max(first, regionStart) - regionStart);
        const auto last = static_cast<std::size_t>(std::min(end, regionStart + RegionPages) - regionStart) - 1u;
        for (auto word = slot / 64u; word <= last / 64u; ++word) {
            auto mask = region.listed[word].load(std::memory_order_acquire);
            if (word == slot / 64u) mask &= ~std::uint64_t{0} << (slot % 64u);
            if (word == last / 64u) mask &= ~std::uint64_t{0} >> (63u - last % 64u);
            noteRead(region, word, mask);
            if (looks && (region.asleep[word].load(std::memory_order_acquire) & mask) != 0u) found = true;
        }
        return false;
    }));
    return found;
}

void PageTable::AppendSleeping(std::uint64_t address, std::uint64_t size, std::vector<std::pair<std::uint64_t, std::uint64_t>>& ranges) const {
    if (size == 0u || !AnySleeping()) return;
    eachWordIn(address, size, [&](const Region& region, std::size_t word, std::uint64_t mask) {
        for (auto bits = region.asleep[word].load(std::memory_order_acquire) & mask; bits != 0u; bits &= bits - 1u) {
            const auto begin = (region.regionIndex * RegionPages + word * 64u + static_cast<std::size_t>(std::countr_zero(bits))) * PageBytes;
            ranges.emplace_back(std::max(begin, address), std::min(begin + PageBytes, address + size));
        }
        return false;
    });
}

void PageTable::Watch(std::uint64_t address, std::uint64_t size) const noexcept {
    if (size == 0u || !sleeps) return;
    eachWordIn(address, size, [](const Region& region, std::size_t word, std::uint64_t mask) {
        if ((region.watchedReads[word].load(std::memory_order_relaxed) & mask) != mask) region.watchedReads[word].fetch_or(mask, std::memory_order_release);
        return false;
    });
}

std::uint64_t PageTable::sleepingHalf(std::uint64_t address) const noexcept {
    const auto base = address & ~(StreamRegionBytes - 1u);
    const auto page = base / PageBytes;
    const auto* region = tracked(page);
    if (region == nullptr || region->asleepPages.load(std::memory_order_acquire) == 0u) return 0u;
    const auto first = slotOf(page) / 64u;
    for (auto word = first; word < first + StreamRegionBytes / PageBytes / 64u; ++word) {
        if (region->asleep[word].load(std::memory_order_acquire) != 0u) return base;
    }
    return 0u;
}

void PageTable::KeepAwake(std::uint64_t address) {
    std::lock_guard lock(mutex);
    const auto page = firstPage(address);
    if (auto* region = regionOf(page, false); region != nullptr) region->awakeHalves.fetch_or(static_cast<std::uint8_t>(1u << (slotOf(page) * PageBytes / StreamRegionBytes)), std::memory_order_release);
}

namespace {

FastTlsScalar& wakingAhead() {
    static FastTlsScalar ahead;
    return ahead;
}

}

PageTable::WakesAhead::WakesAhead() noexcept : before(wakingAhead().Get()) { wakingAhead().Get() = 1u; }

PageTable::WakesAhead::~WakesAhead() noexcept { wakingAhead().Get() = before; }

void PageTable::wake(Region& region, std::uint64_t page) {
    const auto slot = slotOf(page);
    const auto bit = std::uint64_t{1} << (slot % 64);
    if ((region.asleep[slot / 64].load(std::memory_order_relaxed) & bit) == 0u) return;
    if (wakeNote) wakeNote(page * PageBytes);
    region.asleep[slot / 64].fetch_and(~bit, std::memory_order_acq_rel);
    region.asleepPages.fetch_sub(1u, std::memory_order_acq_rel);
    sleepingPages.fetch_sub(1u, std::memory_order_acq_rel);
    sleepFilter.Unmark(page * PageBytes);
    ++counts.woken;
}

void PageTable::putToSleep(std::vector<std::uint64_t>& found) {
    if (!sleeps || !framePaced || frameEpoch < std::max(UnreadFrames * 2u, restsUntil)) return;
    sleepRounds.fetch_add(1u, std::memory_order_seq_cst);
    std::erase_if(found, [&](std::uint64_t page) {
        auto* region = regionOf(page, false);
        if (region == nullptr) return false;
        const auto slot = slotOf(page);
        const auto word = slot / 64;
        const auto bit = std::uint64_t{1} << (slot % 64);
        if ((region->listed[word].load(std::memory_order_relaxed) & bit) == 0u || region->states[slot] != PageState::CpuDirty || streamPage(*region, slot)) return false;
        if (((region->readNow[word].load(std::memory_order_relaxed) | region->readBefore[word].load(std::memory_order_relaxed) | region->watchedReads[word].load(std::memory_order_acquire) | region->restless[word]) & bit) != 0u) return false;
        if (((region->gpuWritten[word].load(std::memory_order_acquire) | region->unproven[word].load(std::memory_order_acquire) | region->failedOpen[word].load(std::memory_order_acquire) | region->mirrorAhead[word].load(std::memory_order_acquire)) & bit) != 0u) return false;
        if ((region->awakeHalves.load(std::memory_order_acquire) >> (slot * PageBytes / StreamRegionBytes) & 1u) != 0u) return false;
        const auto gap = frameEpoch - region->lastConsume[slot];
        if (gap >= HistoryFrames || std::popcount(static_cast<std::uint8_t>(region->history[slot] << gap)) < sleepRules.afterWrites) return false;
        setBusy(*region, slot, 0u);
        forget(*region, slot);
        sleepFilter.Mark(page * PageBytes);
        region->asleep[word].fetch_or(bit, std::memory_order_acq_rel);
        if (region->asleepPages.fetch_add(1u, std::memory_order_acq_rel) == 0u) sleepGeneration.fetch_add(1u, std::memory_order_acq_rel);
        sleepingPages.fetch_add(1u, std::memory_order_acq_rel);
        ++counts.fellAsleep;
        return true;
    });
    sleepRounds.fetch_add(1u, std::memory_order_seq_cst);
    counts.leftAsleep += sleepingPages.load(std::memory_order_relaxed);
}

void PageTable::takeSleeping(std::vector<std::uint64_t>& found) {
    for (const auto& [index, region] : regions) {
        for (std::size_t word = 0; word < region->asleep.size() && region->asleepPages.load(std::memory_order_relaxed) != 0u; ++word) {
            for (auto bits = region->asleep[word].load(std::memory_order_relaxed); bits != 0u; bits &= bits - 1u) {
                const auto page = index * RegionPages + word * 64u + static_cast<std::size_t>(std::countr_zero(bits));
                wake(*region, page);
                found.push_back(page);
            }
        }
    }
}

void PageTable::unlist(std::uint64_t page) {
    auto* region = regionOf(page, false);
    if (region == nullptr) return;
    const auto slot = slotOf(page);
    auto& word = region->listed[slot / 64];
    const auto bit = std::uint64_t{1} << (slot % 64);
    wake(*region, page);
    const auto prev = word.load(std::memory_order_relaxed);
    if ((prev & bit) == 0) return;
    word.store(prev & ~bit, std::memory_order_release);
    if (region->dirtyPages.fetch_sub(1, std::memory_order_acq_rel) == 1u) maybeClearRegionDirtyLocked(*region);
}

void PageTable::setBusy(Region& region, std::size_t slot, std::uint32_t until) {
    region.busyUntil[slot] = until;
    clearBusyChecked(region, slot);
    const auto bit = std::uint64_t{1} << (slot % 64u);
    if (until != 0u) region.busy[slot / 64u].fetch_or(bit, std::memory_order_release);
    else region.busy[slot / 64u].fetch_and(~bit, std::memory_order_release);
}

void PageTable::account(Region& region, std::size_t slot, PageState state, PageState next) {
    if ((state == PageState::Untracked) != (next == PageState::Untracked)) next == PageState::Untracked ? region.untrackedPages.fetch_add(1, std::memory_order_release) : region.untrackedPages.fetch_sub(1, std::memory_order_release);
    if ((state == PageState::Reserved) != (next == PageState::Reserved)) next == PageState::Reserved ? region.reservedPages.fetch_add(1, std::memory_order_release) : region.reservedPages.fetch_sub(1, std::memory_order_release);
    if (state == PageState::GpuOwned && next != PageState::GpuOwned) {
        --counts.gpuOwnedPages;
        gpuOwnedCount.fetch_sub(1, std::memory_order_release);
        region.gpuOwnedPages.fetch_sub(1, std::memory_order_release);
    }
    if (state != PageState::GpuOwned && next == PageState::GpuOwned) {
        ++counts.gpuOwnedPages;
        gpuOwnedCount.fetch_add(1, std::memory_order_release);
        region.gpuOwnedPages.fetch_add(1, std::memory_order_release);
    }
    const auto followed = [](PageState value) { return value == PageState::CpuClean || value == PageState::CpuDirty; };
    if (followed(state) != followed(next)) followed(next) ? ++region.trackedPages : --region.trackedPages;
    const bool dirtyChanged = (state == PageState::CpuDirty) != (next == PageState::CpuDirty);
    if (dirtyChanged) next == PageState::CpuDirty ? ++region.writablePages : --region.writablePages;
    const auto bit = std::uint64_t{1} << (slot % 64);
    if (dirtyChanged || (!followed(state) && followed(next))) {
        auto& word = region.unreported[slot / 64];
        if ((word & bit) == 0) {
            word |= bit;
            ++region.unreportedPages;
        }
        if (next == PageState::CpuDirty && (state == PageState::Reserved || state == PageState::Untracked)) region.written[slot / 64] &= ~bit;
        else if (next == PageState::CpuDirty) region.written[slot / 64] |= bit;
    }
    if (!followed(next) || next == PageState::CpuDirty) region.device[slot / 64] &= ~bit;
}

void PageTable::settle(Region& region, std::uint64_t page, bool listed) {
    const auto slot = slotOf(page);
    const auto bit = std::uint64_t{1} << (slot % 64);
    while ((region.opening[slot / 64].load(std::memory_order_acquire) & bit) != 0) std::this_thread::yield();
    if ((region.faulted[slot / 64].load(std::memory_order_acquire) & bit) == 0) return;
    ++counts.writeFaults;
    clearBusyChecked(region, slot);
    account(region, slot, PageState::CpuClean, PageState::CpuDirty);
    if (listed && region.states[slot].load(std::memory_order_acquire) == PageState::CpuDirty) list(page);
    if ((region.faulted[slot / 64].fetch_and(~bit, std::memory_order_acq_rel) & bit) != 0u) {
        const auto prevFaulted = region.faultedPages.fetch_sub(1, std::memory_order_acq_rel);
        pendingFaults.fetch_sub(1, std::memory_order_acq_rel);
        if (prevFaulted == 1u) maybeClearRegionDirtyLocked(region);
    }
}

void PageTable::drainFaults() {
    if (pendingFaults.load(std::memory_order_acquire) == 0) return;
    for (std::size_t at = 0; at < regions.size(); ++at) {
        auto& region = *regions[at].second;
        if (!region.hasFaults.load(std::memory_order_acquire)) continue;
        if (!region.hasFaults.exchange(false, std::memory_order_acq_rel)) continue;
        for (std::size_t word = 0; word < region.faulted.size(); ++word) {
            auto bits = region.faulted[word].load(std::memory_order_acquire);
            while (bits != 0) {
                const auto slot = word * 64 + static_cast<std::size_t>(std::countr_zero(bits));
                bits &= bits - 1;
                settle(region, regions[at].first * RegionPages + slot, true);
            }
        }
    }
}

bool PageTable::beginOpening(Region& region, std::size_t slot, bool requireHash) {
    const auto bit = std::uint64_t{1} << (slot % 64);
    if ((region.opening[slot / 64].fetch_or(bit, std::memory_order_acq_rel) & bit) != 0u) return false;
    openingFaults.fetch_add(1, std::memory_order_acq_rel);
    region.openingPages.fetch_add(1, std::memory_order_seq_cst);
    markRegionDirty(region.regionIndex);
    auto expected = PageState::CpuClean;
    if ((!requireHash || (region.hashed[slot / 64].load(std::memory_order_acquire) & bit) != 0u) &&
        region.states[slot].compare_exchange_strong(expected, PageState::CpuDirty, std::memory_order_acq_rel)) {
        if ((region.watched[slot / 64].fetch_and(~bit, std::memory_order_acq_rel) & bit) != 0u) {
            region.watchedPages.fetch_sub(1, std::memory_order_acq_rel);
            totalWatchedPages.fetch_sub(1, std::memory_order_acq_rel);
        }
        return true;
    }
    region.opening[slot / 64].fetch_and(~bit, std::memory_order_acq_rel);
    region.openingPages.fetch_sub(1, std::memory_order_acq_rel);
    openingFaults.fetch_sub(1, std::memory_order_acq_rel);
    return false;
}

bool PageTable::BeginWriteFault(std::uint64_t address, std::uint64_t epoch) {
    const auto page = firstPage(address);
    auto* region = tracked(page);
    const auto slot = slotOf(page);
    if (region == nullptr || !beginOpening(*region, slot, false)) return false;
    const auto bit = std::uint64_t{1} << (slot % 64);
    const bool uploaded = (region->hashed[slot / 64].load(std::memory_order_acquire) & bit) != 0u;
    region->firstWriteEpoch[slot].store(uploaded ? epoch : std::uint64_t{0}, std::memory_order_release);
    const auto pendingAt = [&](std::size_t other) { return (region->faulted[other / 64].load(std::memory_order_relaxed) & (std::uint64_t{1} << (other % 64))) != 0; };
    if ((slot > 0 && pendingAt(slot - 1)) || (slot + 1 < RegionPages && pendingAt(slot + 1))) adjacentFaults.fetch_add(1, std::memory_order_relaxed);
    const auto chunk = slot & ~std::size_t{15};
    bool first = true;
    for (std::size_t other = chunk; other < chunk + 16 && first; ++other) first = !pendingAt(other);
    if (first) chunkFirstFaults.fetch_add(1, std::memory_order_relaxed);
    region->faultedPages.fetch_add(1, std::memory_order_seq_cst);
    markRegionDirty(region->regionIndex);
    region->faulted[slot / 64].fetch_or(bit, std::memory_order_acq_rel);
    region->hasFaults.store(true, std::memory_order_release);
    pendingFaults.fetch_add(1, std::memory_order_acq_rel);
    dirtyMutationEpoch.fetch_add(1, std::memory_order_release);
    return true;
}

void PageTable::EndWriteFault(std::uint64_t address, bool opened) {
    const auto page = firstPage(address);
    auto* region = tracked(page);
    if (region == nullptr) return;
    const auto slot = slotOf(page);
    const auto bit = std::uint64_t{1} << (slot % 64);
    if (!opened) region->failedOpen[slot / 64].fetch_or(bit, std::memory_order_release);
    dirtyMutationEpoch.fetch_add(1, std::memory_order_release);
    if ((region->opening[slot / 64].fetch_and(~bit, std::memory_order_acq_rel) & bit) != 0u) {
        region->openingPages.fetch_sub(1, std::memory_order_acq_rel);
        openingFaults.fetch_sub(1, std::memory_order_acq_rel);
    }
}

bool PageTable::OpeningForWrite(std::uint64_t address) const {
    if (!HasOpeningFaults()) return false;
    const auto page = firstPage(address);
    const auto* region = tracked(page);
    if (region == nullptr) return false;
    const auto slot = slotOf(page);
    const auto bit = std::uint64_t{1} << (slot % 64);
    return (region->opening[slot / 64].load(std::memory_order_acquire) & bit) != 0u &&
           (region->failedOpen[slot / 64].load(std::memory_order_acquire) & bit) == 0u &&
           region->states[slot].load(std::memory_order_acquire) == PageState::CpuDirty;
}

bool PageTable::WaitOpening(std::uint64_t address) const {
    const auto page = firstPage(address);
    const auto* region = tracked(page);
    if (region == nullptr) return false;
    const auto slot = slotOf(page);
    const auto bit = std::uint64_t{1} << (slot % 64);
    if ((region->opening[slot / 64].load(std::memory_order_acquire) & bit) == 0u) return false;
    for (int spin = 0; spin < 4096; ++spin) {
        if ((region->opening[slot / 64].load(std::memory_order_acquire) & bit) == 0u) {
            return region->states[slot].load(std::memory_order_acquire) == PageState::CpuDirty;
        }
        if ((spin & 63) == 63) std::this_thread::yield();
    }
    return false;
}

std::vector<DirtyRange> PageTable::GrowWriteFault(std::uint64_t address, std::uint64_t epoch) {
    std::vector<DirtyRange> runs;
    if (hasher == nullptr) return runs;
    const auto page = firstPage(address);
    auto* region = tracked(page);
    if (region == nullptr) return runs;
    const auto slot = slotOf(page);
    const auto test = [&](const std::array<std::atomic<std::uint64_t>, RegionPages / 64>& bits, std::size_t at) { return (bits[at / 64].load(std::memory_order_acquire) & (std::uint64_t{1} << (at % 64))) != 0; };
    std::size_t first = slot;
    std::size_t last = slot;
    if (test(region->whole, slot)) {
        while (first > 0 && slot - (first - 1) < WholeLimitPages && test(region->whole, first - 1)) --first;
        while (last + 1 < RegionPages && last + 1 - first < WholeLimitPages && test(region->whole, last + 1)) ++last;
        wholeFaults.fetch_add(1, std::memory_order_relaxed);
    } else if ((slot > 0 && test(region->faulted, slot - 1)) || (slot + 1 < RegionPages && test(region->faulted, slot + 1))) {
        first = slot & ~(GrowChunkPages - 1);
        last = first + GrowChunkPages - 1;
    } else {
        return runs;
    }
    const auto base = page - slot;
    for (auto at = first; at <= last; ++at) {
        if (at == slot) continue;
        const auto bit = std::uint64_t{1} << (at % 64);
        if (region->states[at].load(std::memory_order_acquire) != PageState::CpuClean || !test(region->hashed, at) || test(region->gpuWritten, at)) continue;
        if (!beginOpening(*region, at, true)) continue;
        region->unproven[at / 64].fetch_or(bit, std::memory_order_acq_rel);
        region->firstWriteEpoch[at].store(epoch, std::memory_order_release);
        region->faultedPages.fetch_add(1, std::memory_order_seq_cst);
        markRegionDirty(region->regionIndex);
        region->faulted[at / 64].fetch_or(bit, std::memory_order_acq_rel);
        pendingFaults.fetch_add(1, std::memory_order_acq_rel);
        const auto address = (base + at) * PageBytes;
        if (!runs.empty() && runs.back().address + runs.back().size == address) runs.back().size += PageBytes;
        else runs.push_back({address, PageBytes});
        grownPages.fetch_add(1, std::memory_order_relaxed);
    }
    if (!runs.empty()) {
        region->hasFaults.store(true, std::memory_order_release);
        dirtyMutationEpoch.fetch_add(1, std::memory_order_release);
        grownFaults.fetch_add(1, std::memory_order_relaxed);
    }
    return runs;
}

void PageTable::NoteHostWrite(std::uint64_t address, std::uint64_t size, std::uint64_t epoch) {
    if (size == 0u) return;
    const auto end = (endPage(address, size) + 63u) / 64u;
    for (auto word = firstPage(address) / 64u; word < end; ++word) {
        auto* region = tracked(word * 64u);
        if (region == nullptr) continue;
        auto& held = region->hostWriteEpoch[slotOf(word * 64u) / 64u];
        for (auto prev = held.load(std::memory_order_relaxed); prev < epoch && !held.compare_exchange_weak(prev, epoch, std::memory_order_seq_cst, std::memory_order_relaxed);) {
        }
    }
}

bool PageTable::writtenLater(const Region& region, std::size_t slot, std::uint64_t floor) {
    if (floor == 0u || region.firstWriteEpoch[slot].load(std::memory_order_acquire) < floor) return false;
    const auto bit = std::uint64_t{1} << (slot % 64u);
    return region.hostWriteEpoch[slot / 64u].load(std::memory_order_seq_cst) < floor && (region.gpuWritten[slot / 64u].load(std::memory_order_acquire) & bit) == 0u;
}

bool PageTable::anyWrittenBefore(const Region& region, std::size_t word, std::uint64_t bits, std::uint64_t floor) {
    for (; bits != 0u; bits &= bits - 1u) {
        if (!writtenLater(region, word * 64u + static_cast<std::size_t>(std::countr_zero(bits)), floor)) return true;
    }
    return false;
}

void PageTable::StoreHash(std::uint64_t page, std::uint64_t hash) {
    auto* region = tracked(page);
    if (region == nullptr) return;
    const auto slot = slotOf(page);
    const auto bit = std::uint64_t{1} << (slot % 64);
    if (region->states[slot].load(std::memory_order_acquire) != PageState::CpuClean) return;
    region->openHash[slot] = hash;
    region->hashed[slot / 64].fetch_or(bit, std::memory_order_acq_rel);
    if (region->states[slot].load(std::memory_order_acquire) != PageState::CpuClean) region->hashed[slot / 64].fetch_and(~bit, std::memory_order_acq_rel);
}

void PageTable::EndGrow(std::span<const DirtyRange> runs) {
    for (const auto& run : runs) {
        for (auto at = run.address; at < run.address + run.size; at += PageBytes) EndWriteFault(at);
    }
}

void PageTable::OpenWhole(std::uint64_t address, std::uint64_t size) {
    if (size == 0) return;
    std::lock_guard lock(mutex);
    const auto end = endPage(address, size);
    for (auto page = firstPage(address); page < end;) {
        auto* region = regionOf(page, false);
        const auto slot = slotOf(page);
        const auto stop = slot + static_cast<std::size_t>(std::min<std::uint64_t>(end - page, RegionPages - slot));
        page += stop - slot;
        if (region == nullptr) continue;
        for (auto at = slot; at < stop;) {
            const auto span = std::min<std::size_t>(stop - at, 64u - at % 64u);
            const auto mask = (span == 64u ? ~std::uint64_t{0} : (std::uint64_t{1} << span) - 1u) << (at % 64u);
            region->whole[at / 64].fetch_or(mask, std::memory_order_acq_rel);
            at += span;
        }
    }
}

void PageTable::ClearWhole(std::uint64_t address, std::uint64_t size) {
    if (size == 0) return;
    std::lock_guard lock(mutex);
    const auto end = endPage(address, size);
    for (auto page = firstPage(address); page < end;) {
        auto* region = regionOf(page, false);
        const auto slot = slotOf(page);
        const auto stop = slot + static_cast<std::size_t>(std::min<std::uint64_t>(end - page, RegionPages - slot));
        page += stop - slot;
        if (region == nullptr) continue;
        for (auto at = slot; at < stop;) {
            const auto span = std::min<std::size_t>(stop - at, 64u - at % 64u);
            const auto mask = (span == 64u ? ~std::uint64_t{0} : (std::uint64_t{1} << span) - 1u) << (at % 64u);
            region->whole[at / 64].fetch_and(~mask, std::memory_order_acq_rel);
            at += span;
        }
    }
}

void PageTable::ClearBusyChecked(std::uint64_t address, std::uint64_t size) {
    if (size == 0u) return;
    std::lock_guard lock(mutex);
    const auto end = endPage(address, size);
    for (auto page = firstPage(address); page < end;) {
        auto* region = regionOf(page, false);
        const auto slot = slotOf(page);
        const auto stop = slot + static_cast<std::size_t>(std::min<std::uint64_t>(end - page, RegionPages - slot));
        page += stop - slot;
        if (region == nullptr || region->busyCheckedEpoch.load(std::memory_order_relaxed) == 0u) continue;
        for (auto at = slot; at < stop;) {
            const auto span = std::min<std::size_t>(stop - at, 64u - at % 64u);
            const auto mask = (span == 64u ? ~std::uint64_t{0} : (std::uint64_t{1} << span) - 1u) << (at % 64u);
            region->busyChecked[at / 64u].fetch_and(~mask, std::memory_order_acq_rel);
            region->busyChangedInEpoch[at / 64u] &= ~mask;
            at += span;
        }
    }
}

void PageTable::ClearAllBusyChecked() {
    std::lock_guard lock(mutex);
    for (auto& entry : regions) {
        if (entry.second != nullptr) entry.second->busyCheckedEpoch.store(0u, std::memory_order_release);
    }
}

std::vector<UnprovenPage> PageTable::TakeRearmedUnproven() {
    std::lock_guard lock(mutex);
    return std::exchange(rearmedUnproven, {});
}

PageState PageTable::setState(std::uint64_t page, PageState next) {
    auto* region = regionOf(page, true);
    const auto slot = slotOf(page);
    auto& cell = region->states[slot];
    region->hashed[slot / 64].fetch_and(~(std::uint64_t{1} << (slot % 64)), std::memory_order_acq_rel);
    region->firstWriteEpoch[slot].store(0u, std::memory_order_release);
    if (next != PageState::CpuClean) {
        const auto bit = std::uint64_t{1} << (slot % 64);
        if ((region->watched[slot / 64].fetch_and(~bit, std::memory_order_acq_rel) & bit) != 0u) {
            const auto prevWatched = region->watchedPages.fetch_sub(1, std::memory_order_acq_rel);
            totalWatchedPages.fetch_sub(1, std::memory_order_acq_rel);
            if (prevWatched == 1u) maybeClearRegionDirtyLocked(*region);
        }
    }
    auto state = cell.load(std::memory_order_acquire);
    if (state == PageState::CpuClean && next == PageState::CpuClean) return state;
    if (state == PageState::CpuClean && cell.compare_exchange_strong(state, next, std::memory_order_acq_rel)) {
        account(*region, slot, PageState::CpuClean, next);
        return PageState::CpuClean;
    }
    settle(*region, page, false);
    const auto bit = std::uint64_t{1} << (slot % 64);
    auto& failed = region->failedOpen[slot / 64];
    if ((failed.load(std::memory_order_acquire) & bit) != 0u) failed.fetch_and(~bit, std::memory_order_acq_rel);
    state = cell.exchange(next, std::memory_order_acq_rel);
    account(*region, slot, state, next);
    return state;
}

std::vector<ProtectionChange> PageTable::Register(std::uint64_t address, std::uint64_t size) {
    Reserve(address, size);
    return MakeResident(address, size);
}

void PageTable::Reserve(std::uint64_t address, std::uint64_t size) {
    std::lock_guard lock(mutex);
    Region* region = nullptr;
    const auto end = endPage(address, size);
    for (auto page = firstPage(address); page < end; ++page) {
        if (region == nullptr || slotOf(page) == 0) region = regionOf(page, true);
        if (region->untrackedPages.load(std::memory_order_relaxed) == 0u) {
            page |= RegionPages - 1;
            continue;
        }
        if (region->states[slotOf(page)].load(std::memory_order_relaxed) == PageState::Untracked) setState(page, PageState::Reserved);
    }
}

bool PageTable::NeedsReserve(std::uint64_t address, std::uint64_t size) const {
    const auto end = endPage(address, size);
    if (end == 0u || (end - 1u) / RegionPages >= LeafCount * LeafRegions) return true;
    for (auto page = firstPage(address); page < end; page = (page | (RegionPages - 1)) + 1u) {
        const auto* region = tracked(page);
        if (region == nullptr || region->untrackedPages.load(std::memory_order_acquire) != 0u) return true;
    }
    return false;
}

bool PageTable::HasReserved(std::uint64_t address, std::uint64_t size) const {
    const auto end = endPage(address, size);
    if (end == 0u || (end - 1u) / RegionPages >= LeafCount * LeafRegions) return true;
    for (auto page = firstPage(address); page < end; page = (page | (RegionPages - 1)) + 1u) {
        const auto* region = tracked(page);
        if (region != nullptr && region->reservedPages.load(std::memory_order_acquire) != 0u) return true;
    }
    return false;
}

std::vector<ProtectionChange> PageTable::MakeResident(std::uint64_t address, std::uint64_t size) {
    std::lock_guard lock(mutex);
    for (auto page = firstPage(address); page < endPage(address, size); ++page) {
        auto* region = regionOf(page, false);
        if (region == nullptr || region->reservedPages.load(std::memory_order_relaxed) == 0u) {
            page |= RegionPages - 1;
            continue;
        }
        if (region->states[slotOf(page)] != PageState::Reserved) continue;
        setState(page, PageState::CpuDirty);
        setBusy(*region, slotOf(page), 0u);
        forget(*region, slotOf(page));
        noteRead(*region, slotOf(page) / 64u, std::uint64_t{1} << (slotOf(page) % 64u));
        list(page);
    }
    return {};
}

bool PageTable::OwnedBy(std::uint64_t address, std::uint64_t size) const {
    std::lock_guard lock(mutex);
    if (size == 0) return false;
    for (auto page = firstPage(address); page < endPage(address, size); ++page) {
        const auto* region = regionOf(page);
        if (region == nullptr || region->states[slotOf(page)] == PageState::Untracked) return false;
    }
    return true;
}

std::vector<std::uint64_t> PageTable::BusyPages() const {
    std::lock_guard lock(mutex);
    std::vector<std::uint64_t> busy;
    for (const auto list : {std::span<const std::uint64_t>(dirty), std::span<const std::uint64_t>(parkedBusy), walkRest()}) {
        for (const auto page : list) {
            const auto* region = regionOf(page);
            if (region == nullptr) continue;
            const auto slot = slotOf(page);
            if (region->busyUntil[slot] != 0 && region->states[slot] == PageState::CpuDirty) busy.push_back(page);
        }
    }
    std::sort(busy.begin(), busy.end());
    busy.erase(std::unique(busy.begin(), busy.end()), busy.end());
    return busy;
}

bool PageTable::BusyHashDue() const {
    std::lock_guard lock(mutex);
    return !hashesBusyOncePerFrame() || !framePaced || !busyHashedOnce || busyHashedEpoch != frameEpoch || (!walkRest().empty() && !walkLeavesBusy);
}

std::vector<ProtectionChange> PageTable::Unregister(std::uint64_t address, std::uint64_t size) {
    std::lock_guard lock(mutex);
    blockStream(address, size, StreamReason::Unmapped);
    std::vector<ProtectionChange> changes;
    for (auto page = firstPage(address); page < endPage(address, size); ++page) {
        auto* region = regionOf(page, false);
        if (region == nullptr) continue;
        const auto slot = slotOf(page);
        const auto clearMask = ~(std::uint64_t{1} << (slot % 64));
        region->unchangedOpen[slot / 64].fetch_and(clearMask, std::memory_order_acq_rel);
        region->whole[slot / 64].fetch_and(clearMask, std::memory_order_acq_rel);
        const auto state = region->states[slot].load(std::memory_order_acquire);
        if (state == PageState::Untracked) continue;
        if (protectionOf(state) != Protection::ReadWrite) appendChange(changes, page, Protection::ReadWrite);
        unlist(page);
        setBusy(*region, slot, 0u);
        setState(page, PageState::Untracked);
    }
    return changes;
}

bool PageTable::HandleWrite(std::uint64_t address, std::vector<ProtectionChange>& changes) {
    std::lock_guard lock(mutex);
    const auto page = firstPage(address);
    auto* region = regionOf(page, false);
    if (region == nullptr) return false;
    switch (region->states[slotOf(page)].load(std::memory_order_acquire)) {
        case PageState::CpuClean:
            if (setState(page, PageState::CpuDirty) == PageState::CpuClean) ++counts.writeFaults;
            list(page);
            appendChange(changes, page, Protection::ReadWrite);
            return true;
        case PageState::CpuDirty: return true;
        default: return false;
    }
}

void PageTable::AdvanceFrame() {
    std::lock_guard lock(mutex);
    framePaced = true;
    ++frameEpoch;
    if (!sleeps || frameEpoch % UnreadFrames != 0u) return;
    const bool settles = frameEpoch % sleepRules.restlessFrames == 0u;
    for (const auto& [index, region] : regions) {
        if (settles) region->restless.fill(0u);
        for (std::size_t word = 0; word < region->readNow.size(); ++word) region->readBefore[word].store(region->readNow[word].exchange(0u, std::memory_order_relaxed), std::memory_order_relaxed);
    }
    const auto asleep = sleepingPages.load(std::memory_order_relaxed);
    poorRounds = asleep != 0u && asleep < sleepRules.worthwhilePages ? poorRounds + 1u : 0u;
    if (poorRounds < PoorSleepRounds) return;
    poorRounds = 0;
    endsSleep = true;
    restsUntil = frameEpoch + RestFrames;
}

std::vector<DirtyRange> PageTable::ConsumeDirty(std::vector<ProtectionChange>& changes, const WriteCheck& written, const TakeNotice& notice, ConsumeSlice* slice) {
    std::lock_guard lock(mutex);
    if (slice != nullptr) slice->more = false;
    if (slice != nullptr && slice->walk != 0u && slice->walk != walkSerial) return {};
    drainFaults();
    if (slice == nullptr || slice->walk == 0u) {
        ++consumeEpoch;
        ++counts.consumes;
        std::vector<std::uint64_t> found;
        found.swap(dirty);
        const auto rest = walkRest();
        const bool leaves = written && hashesBusyOncePerFrame() && framePaced && busyHashedOnce && busyHashedEpoch == frameEpoch && (rest.empty() || walkLeavesBusy);
        found.insert(found.end(), rest.begin(), rest.end());
        if (written) {
            busyHashedOnce = true;
            busyHashedEpoch = frameEpoch;
        }
        if (!leaves) {
            found.insert(found.end(), parkedBusy.begin(), parkedBusy.end());
            parkedBusy.clear();
        } else if (!parkedBusy.empty()) {
            std::erase_if(parkedBusy, [&](std::uint64_t page) {
                const auto* region = regionOf(page, false);
                if (region == nullptr) return true;
                const auto slot = slotOf(page);
                const auto bit = std::uint64_t{1} << (slot % 64);
                if ((region->listed[slot / 64].load(std::memory_order_relaxed) & bit) == 0) return true;
                const bool pageGpuWritten = (region->gpuWritten[slot / 64].load(std::memory_order_acquire) & bit) != 0u;
                if (!pageGpuWritten && (region->unproven[slot / 64].load(std::memory_order_acquire) & bit) == 0 && region->states[slot] == PageState::CpuDirty) return false;
                found.push_back(page);
                return true;
            });
        }
        if (written && std::exchange(endsSleep, false)) takeSleeping(found);
        std::sort(found.begin(), found.end());
        found.erase(std::unique(found.begin(), found.end()), found.end());
        if (written) putToSleep(found);
        walkPages = std::move(found);
        walkNext = 0;
        walkLeavesBusy = leaves;
        ++walkSerial;
        if (slice != nullptr) slice->walk = walkSerial;
    }
    const bool leavesBusy = walkLeavesBusy;
    const auto rest = walkRest();
    const auto pages = slice != nullptr && slice->most != 0u ? rest.first(std::min(rest.size(), slice->most)) : rest;
    walkNext += pages.size();
    if (slice != nullptr) slice->more = walkNext < walkPages.size();
    std::vector<DirtyRange> ranges;
    const auto staysBusy = [&](const Region& region, std::size_t slot, std::uint64_t bit) {
        return leavesBusy && region.busyUntil[slot] > frameEpoch && (region.gpuWritten[slot / 64].load(std::memory_order_acquire) & bit) == 0u && (region.unproven[slot / 64].load(std::memory_order_acquire) & bit) == 0u;
    };
    std::vector<std::uint8_t> left;
    if (notice.takes != nullptr && !pages.empty()) {
        left.assign(pages.size(), 0u);
        std::vector<std::uint64_t> taken;
        taken.reserve(pages.size());
        for (std::size_t index = 0; index < pages.size(); ++index) {
            const auto* region = regionOf(pages[index], false);
            if (region == nullptr) continue;
            const auto slot = slotOf(pages[index]);
            if (staysBusy(*region, slot, std::uint64_t{1} << (slot % 64))) left[index] = 1u;
            else taken.push_back(pages[index]);
        }
        if (!taken.empty()) notice.takes(notice.context, taken);
    }
    for (std::size_t index = 0; index < pages.size(); ++index) {
        const auto page = pages[index];
        auto* region = regionOf(page, false);
        if (region == nullptr) continue;
        const auto slot = slotOf(page);
        const auto bit = std::uint64_t{1} << (slot % 64);
        if ((region->listed[slot / 64].load(std::memory_order_relaxed) & bit) == 0) continue;
        if (region->states[slot] != PageState::CpuDirty || streamPage(*region, slot)) {
            unlist(page);
            continue;
        }
        const bool pageGpuWritten = (region->gpuWritten[slot / 64].load(std::memory_order_acquire) & bit) != 0u;
        if (left.empty() ? staysBusy(*region, slot, bit) : left[index] != 0u) {
            ++counts.busyLeftForFrame;
            if (parksBusy()) parkedBusy.push_back(page);
            else dirty.push_back(page);
            continue;
        }
        if ((region->unproven[slot / 64].load(std::memory_order_acquire) & bit) != 0) {
            region->unproven[slot / 64].fetch_and(~bit, std::memory_order_acq_rel);
            std::uint64_t now = 0;
            if (hasher != nullptr && hasher(page, now) && now == region->openHash[slot]) {
                unlist(page);
                ++counts.unprovenUnchanged;
                region->streak[slot] = std::uint8_t{0};
                setState(page, PageState::CpuClean);
                appendChange(changes, page, Protection::ReadOnly);
                rearmedUnproven.push_back({page, region->openHash[slot]});
                continue;
            }
            ++counts.unprovenChanged;
        }
        if (region->busyUntil[slot] != 0 && written && !written(page, false)) {
            ++counts.unchangedBusy;
            const auto epoch = framePaced ? frameEpoch : consumeEpoch;
            if (!pageGpuWritten && region->busyUntil[slot] > epoch && epoch - region->lastConsume[slot] < (framePaced && windowed ? HistoryFrames : QuietEpochs)) {
                dirty.push_back(page);
                continue;
            }
            unlist(page);
            setBusy(*region, slot, 0u);
            forget(*region, slot);
            ++counts.rearmed;
            setState(page, PageState::CpuClean);
            appendChange(changes, page, Protection::ReadOnly);
            continue;
        }
        ++counts.consumedPages;
        const auto address = page * PageBytes;
        const auto gapSafe = [&] {
            for (auto gap = (ranges.back().address + ranges.back().size) / PageBytes; gap < page; ++gap) {
                const auto* holder = regionOf(gap);
                if (holder == nullptr) return false;
                const auto gSlot = slotOf(gap);
                const auto state = holder->states[gSlot].load(std::memory_order_acquire);
                if (state != PageState::CpuClean && state != PageState::CpuDirty) return false;
                if ((holder->gpuWritten[gSlot / 64].load(std::memory_order_acquire) & (std::uint64_t{1} << (gSlot % 64))) != 0u) return false;
            }
            return true;
        };
        if (!ranges.empty() && address <= ranges.back().address + ranges.back().size + MaxGapPages * PageBytes && gapSafe()) {
            ranges.back().size = address + PageBytes - ranges.back().address;
        } else {
            ranges.push_back({address, PageBytes});
        }
        auto& busyUntil = region->busyUntil[slot];
        const auto epoch = framePaced ? frameEpoch : consumeEpoch;
        const auto streak = noteWritten(*region, page, epoch);
        if (!pageGpuWritten && busyUntil > epoch) {
            dirty.push_back(page);
            continue;
        }
        if (!pageGpuWritten && busyUntil == 0 && streak >= BusyAfterWrites) {
            setBusy(*region, slot, epoch + BusyConsumes);
            ++counts.keptBusy;
            if (written) static_cast<void>(written(page, true));
            dirty.push_back(page);
            continue;
        }
        if (busyUntil != 0) forget(*region, slot);
        unlist(page);
        setBusy(*region, slot, 0u);
        ++counts.rearmed;
        setState(page, PageState::CpuClean);
        appendChange(changes, page, Protection::ReadOnly);
    }
    return ranges;
}

bool PageTable::parksBusy() {
    static const bool enabled = std::getenv("APS5_RECODE_NO_PARKED_BUSY") == nullptr;
    return enabled;
}

std::vector<DirtyRange> PageTable::ConsumeDirtyIn(std::span<const std::pair<std::uint64_t, std::uint64_t>> spans, std::vector<ProtectionChange>& changes, const WriteCheck& written, const std::function<void(std::span<const std::uint64_t>, std::span<const std::uint8_t>)>& prepare, std::size_t* pageCursor) {
    struct Adapter {
        const WriteCheck* written;
        const std::function<void(std::span<const std::uint64_t>, std::span<const std::uint8_t>)>* prepare;
        std::size_t* pageCursor;
    };
    Adapter adapter{&written, &prepare, pageCursor};
    ConsumeCallbacks callbacks{};
    callbacks.context = &adapter;
    if (written) {
        callbacks.written = [](void* context, std::uint64_t page, bool proven, std::size_t pageIndex) -> bool {
            auto* state = static_cast<Adapter*>(context);
            if (state->pageCursor != nullptr) *state->pageCursor = pageIndex;
            return (*state->written)(page, proven);
        };
    }
    if (prepare) {
        callbacks.prepare = [](void* context, std::span<const std::uint64_t> pages, std::span<const std::uint8_t> checkMask) {
            auto* state = static_cast<Adapter*>(context);
            (*state->prepare)(pages, checkMask);
        };
    }
    return ConsumeDirtyIn(spans, changes, callbacks);
}

std::vector<DirtyRange> PageTable::ConsumeDirtyIn(std::span<const std::pair<std::uint64_t, std::uint64_t>> spans, std::vector<ProtectionChange>& changes, const ConsumeCallbacks& callbacks) {
    if (spans.empty()) return {};
    std::lock_guard lock(mutex);
    auto& mergedSpans = consumeSpansScratch;
    mergedSpans.clear();
    for (const auto& [address, size] : spans) {
        if (size == 0u) continue;
        mergedSpans.emplace_back(firstPage(address), endPage(address, size));
    }
    if (mergedSpans.empty()) return {};
    if (mergedSpans.size() > 1u) {
        std::sort(mergedSpans.begin(), mergedSpans.end());
        std::size_t out = 0;
        for (std::size_t i = 0; i < mergedSpans.size(); ++i) {
            if (out != 0u && mergedSpans[i].first <= mergedSpans[out - 1u].second) {
                if (mergedSpans[i].second > mergedSpans[out - 1u].second) mergedSpans[out - 1u].second = mergedSpans[i].second;
            } else {
                mergedSpans[out++] = mergedSpans[i];
            }
        }
        mergedSpans.resize(out);
    }
    auto& pages = consumePagesScratch;
    auto& regionsScratch = consumeRegionsScratch;
    auto& slotsScratch = consumeSlotsScratch;
    pages.clear();
    regionsScratch.clear();
    slotsScratch.clear();
    const bool wokenAhead = wakingAhead().Get() != 0u;
    const auto skipEpoch = callbacks.skipBusyEpoch;
    const auto busyFloor = callbacks.busyFloor != 0u ? std::min(callbacks.busyFloor, skipEpoch) : skipEpoch;
    for (const auto& [first, end] : mergedSpans) {
        for (auto page = first; page < end;) {
            auto* region = regionOf(page, false);
            const auto slot = slotOf(page);
            const auto stop = slot + static_cast<std::size_t>(std::min<std::uint64_t>(end - page, RegionPages - slot));
            if (region != nullptr && pendingFaults.load(std::memory_order_acquire) != 0 && region->hasFaults.load(std::memory_order_acquire) && region->hasFaults.exchange(false, std::memory_order_acq_rel)) {
                const auto regionBase = (page / RegionPages) * RegionPages;
                for (std::size_t word = 0; word < region->faulted.size(); ++word) {
                    auto bits = region->faulted[word].load(std::memory_order_acquire);
                    while (bits != 0) {
                        const auto bitSlot = word * 64 + static_cast<std::size_t>(std::countr_zero(bits));
                        bits &= bits - 1;
                        settle(*region, regionBase + bitSlot, true);
                    }
                }
            }
            if (region != nullptr && region->dirtyPages.load(std::memory_order_relaxed) != 0) {
                const auto regionBase = (page / RegionPages) * RegionPages;
                const bool hasSkip = skipEpoch != 0u && region->busyCheckedEpoch.load(std::memory_order_relaxed) >= busyFloor;
                for (auto at = slot; at < stop;) {
                    const auto word = at / 64u;
                    const auto bitOffset = at % 64u;
                    const auto span = std::min<std::size_t>(stop - at, 64u - bitOffset);
                    const auto mask = (span == 64u ? ~std::uint64_t{0} : (std::uint64_t{1} << span) - 1u) << bitOffset;
                    const auto skipMask = hasSkip ? region->busyChecked[word].load(std::memory_order_relaxed) : 0u;
                    auto bits = region->listed[word].load(std::memory_order_relaxed) & mask & ~skipMask;
                    while (bits != 0u) {
                        const auto bit = static_cast<std::size_t>(std::countr_zero(bits));
                        const auto bitSlot = word * 64u + bit;
                        if (region->states[bitSlot] == PageState::CpuDirty && !streamPage(*region, bitSlot) && !writtenLater(*region, bitSlot, callbacks.busyFloor)) {
                            noteRead(*region, word, std::uint64_t{1} << bit);
                            if ((region->asleep[word].load(std::memory_order_relaxed) & (std::uint64_t{1} << bit)) != 0u) {
                                wake(*region, regionBase + bitSlot);
                                if (!wokenAhead) region->restless[word] |= std::uint64_t{1} << bit;
                                dirty.push_back(regionBase + bitSlot);
                            }
                            pages.push_back(regionBase + bitSlot);
                            regionsScratch.push_back(region);
                            slotsScratch.push_back(static_cast<std::uint16_t>(bitSlot));
                        }
                        bits &= bits - 1u;
                    }
                    at += span;
                }
            }
            page += stop - slot;
        }
    }
    std::vector<DirtyRange> ranges;
    const auto epoch = framePaced ? frameEpoch : consumeEpoch;
    if (callbacks.prepare != nullptr && pages.size() > 1u) {
        auto& checkMask = consumeCheckScratch;
        checkMask.assign(pages.size(), 0u);
        std::size_t checkCount = 0;
        for (std::size_t idx = 0; idx < pages.size(); ++idx) {
            const auto* prepRegion = regionsScratch[idx];
            const auto slot = static_cast<std::size_t>(slotsScratch[idx]);
            if (prepRegion->busyUntil[slot] != 0 || (framePaced && (prepRegion->streak[slot] != 0 || prepRegion->history[slot] != 0))) {
                checkMask[idx] = 1u;
                ++checkCount;
            }
        }
        if (checkCount > 1u) callbacks.prepare(callbacks.context, pages, checkMask);
    }
    struct LoopScope {
        const ConsumeCallbacks& cb;
        bool active = false;
        LoopScope(const ConsumeCallbacks& callbacksRef, bool run) : cb(callbacksRef), active(run) {
            if (active && cb.onLoopBegin != nullptr) cb.onLoopBegin(cb.context);
        }
        ~LoopScope() {
            if (active && cb.onLoopEnd != nullptr) cb.onLoopEnd(cb.context);
        }
    } loopScope(callbacks, !pages.empty());
    for (std::size_t idx = 0; idx < pages.size(); ++idx) {
        const auto page = pages[idx];
        auto* region = regionsScratch[idx];
        const auto slot = static_cast<std::size_t>(slotsScratch[idx]);
        const auto address = page * PageBytes;
        const auto bit = std::uint64_t{1} << (slot % 64);
        const bool wasUnproven = (region->unproven[slot / 64].load(std::memory_order_acquire) & bit) != 0u;
        if (wasUnproven) {
            std::uint64_t now = 0;
            if (hasher != nullptr && hasher(page, now) && now == region->openHash[slot]) {
                if (skipEpoch != 0u) markBusyChecked(*region, slot, skipEpoch, busyFloor);
                continue;
            }
        }
        const bool pageGpuWritten = (region->gpuWritten[slot / 64].load(std::memory_order_acquire) & bit) != 0u;
        if (region->busyUntil[slot] != 0) {
            if (callbacks.written != nullptr && !callbacks.written(callbacks.context, page, false, idx)) {
                const bool unreadable = callbacks.lastUnreadable != nullptr && *callbacks.lastUnreadable;
                if (pageGpuWritten && !unreadable) {
                    unlist(page);
                    setBusy(*region, slot, 0u);
                    forget(*region, slot);
                    ++counts.rearmed;
                    setState(page, PageState::CpuClean);
                    appendChange(changes, page, Protection::ReadOnly);
                    if (callbacks.unchanged != nullptr) callbacks.unchanged->push_back(page);
                    continue;
                }
                if (skipEpoch != 0u && !wasUnproven && !unreadable) markBusyChecked(*region, slot, skipEpoch, busyFloor);
                continue;
            }
            if (pageGpuWritten) {
                unlist(page);
                setBusy(*region, slot, 0u);
                forget(*region, slot);
                ++counts.rearmed;
                setState(page, PageState::CpuClean);
                appendChange(changes, page, Protection::ReadOnly);
            } else {
                if (skipEpoch != 0u) {
                    if (callbacks.busyFloor != 0u) markBusyChecked(*region, slot, skipEpoch, busyFloor);
                    else markBusyChanged(*region, slot, skipEpoch, busyFloor);
                }
                region->lastConsume[slot] = epoch;
                if (streams) noteStreamWrite(*region, page);
            }
            if (!ranges.empty() && ranges.back().address + ranges.back().size == address) ranges.back().size += PageBytes;
            else ranges.push_back({address, PageBytes});
            ++counts.rangedPages;
            continue;
        }
        const auto streak = noteWritten(*region, page, epoch);
        if (!pageGpuWritten && framePaced && streak >= BusyAfterWrites) {
            setBusy(*region, slot, epoch + BusyConsumes);
            region->unproven[slot / 64].fetch_and(~bit, std::memory_order_acq_rel);
            ++counts.keptBusy;
            ++counts.rangedBusy;
            if (callbacks.written != nullptr) static_cast<void>(callbacks.written(callbacks.context, page, true, idx));
            if (!ranges.empty() && ranges.back().address + ranges.back().size == address) ranges.back().size += PageBytes;
            else ranges.push_back({address, PageBytes});
            ++counts.rangedPages;
            continue;
        }
        unlist(page);
        region->unproven[slot / 64].fetch_and(~bit, std::memory_order_acq_rel);
        setState(page, PageState::CpuClean);
        appendChange(changes, page, Protection::ReadOnly);
        if (!ranges.empty() && ranges.back().address + ranges.back().size == address) ranges.back().size += PageBytes;
        else ranges.push_back({address, PageBytes});
        ++counts.rangedPages;
    }
    ++counts.rangedConsumes;
    return ranges;
}

std::vector<ProtectionChange> PageTable::MarkGpuOwned(std::uint64_t address, std::uint64_t size) {
    std::lock_guard lock(mutex);
    blockStream(address, size, StreamReason::GpuOwned);
    std::vector<ProtectionChange> changes;
    for (auto page = firstPage(address); page < endPage(address, size); ++page) {
        auto* region = regionOf(page, false);
        if (region == nullptr) continue;
        const auto slot = slotOf(page);
        const auto clearMask = ~(std::uint64_t{1} << (slot % 64));
        region->unchangedOpen[slot / 64].fetch_and(clearMask, std::memory_order_acq_rel);
        region->whole[slot / 64].fetch_and(clearMask, std::memory_order_acq_rel);
        const auto state = region->states[slot].load(std::memory_order_acquire);
        if (state == PageState::Untracked || state == PageState::GpuOwned || state == PageState::Reserved) continue;
        unlist(page);
        setBusy(*region, slot, 0u);
        forget(*region, slot);
        setState(page, PageState::GpuOwned);
        appendChange(changes, page, Protection::NoAccess);
    }
    return changes;
}

bool PageTable::TryOwnPlanes(std::span<const DirtyRange> planes, const std::function<bool(std::span<const ProtectionChange>)>& arm) {
    if (!arm || planes.empty()) return false;
    std::lock_guard lock(mutex);
    std::vector<ProtectionChange> prior;
    for (const auto& [address, size] : planes) {
        if (size == 0 || address + size < address || ((address | size) & (PageBytes - 1u)) != 0u) return false;
        for (auto page = firstPage(address); page < endPage(address, size); ++page) {
            auto* region = regionOf(page, false);
            if (region == nullptr) return false;
            const auto slot = slotOf(page);
            const auto busy = region->opening[slot / 64].load(std::memory_order_acquire) | region->faulted[slot / 64].load(std::memory_order_acquire);
            if ((busy & (std::uint64_t{1} << (slot % 64))) != 0u) return false;
            const auto state = region->states[slot].load(std::memory_order_acquire);
            if (state != PageState::GpuOwned && state != PageState::CpuClean && state != PageState::CpuDirty) return false;
            if (region->busyUntil[slot] != 0 || unchangedOpenPage(*region, slot) || streamPage(*region, slot) ||
                (region->watched[slot / 64].load(std::memory_order_acquire) & (std::uint64_t{1} << (slot % 64))) != 0u) return false;
            appendChange(prior, page, protectionOf(state));
        }
    }
    const auto finish = [&](bool armed) {
        for (const auto& [address, size, protection] : prior) {
            if (protection == Protection::NoAccess) continue;
            const auto state = protection == Protection::ReadOnly ? PageState::CpuClean : PageState::CpuDirty;
            for (auto page = firstPage(address); page < endPage(address, size); ++page) {
                auto& region = *regionOf(page, false);
                const auto slot = slotOf(page);
                auto& cell = region.states[slot];
                if (cell.load(std::memory_order_acquire) != PageState::Arming) continue;
                if (!armed) {
                    cell.store(state, std::memory_order_release);
                    continue;
                }
                unlist(page);
                forget(region, slot);
                const auto mask = ~(std::uint64_t{1} << (slot % 64));
                region.whole[slot / 64].fetch_and(mask, std::memory_order_acq_rel);
                region.hashed[slot / 64].fetch_and(mask, std::memory_order_acq_rel);
                cell.store(PageState::GpuOwned, std::memory_order_release);
                account(region, slot, state, PageState::GpuOwned);
            }
        }
        return armed;
    };
    for (const auto& [address, size, protection] : prior) {
        if (protection == Protection::NoAccess) continue;
        for (auto page = firstPage(address); page < endPage(address, size); ++page) {
            auto expected = protection == Protection::ReadOnly ? PageState::CpuClean : PageState::CpuDirty;
            auto& region = *regionOf(page, false);
            const auto slot = slotOf(page);
            if (!region.states[slot].compare_exchange_strong(expected, PageState::Arming, std::memory_order_acq_rel)) return finish(false);
            const auto busy = region.opening[slot / 64].load(std::memory_order_acquire) | region.faulted[slot / 64].load(std::memory_order_acquire);
            if ((busy & (std::uint64_t{1} << (slot % 64))) != 0u) return finish(false);
        }
    }
    if (!arm(prior)) return finish(false);
    for (const auto& [address, size] : planes) blockStream(address, size, StreamReason::GpuOwned);
    return finish(true);
}

void PageTable::MarkUnchangedOpen(std::uint64_t page) {
    std::lock_guard lock(mutex);
    const auto p = firstPage(page);
    auto* region = regionOf(p, false);
    if (region == nullptr) return;
    const auto slot = slotOf(p);
    region->unchangedOpen[slot / 64].fetch_or(std::uint64_t{1} << (slot % 64), std::memory_order_acq_rel);
}

bool PageTable::ClearUnchangedOpen(std::uint64_t address, std::uint64_t size) {
    if (size == 0) return false;
    std::lock_guard lock(mutex);
    bool cleared = false;
    for (auto page = firstPage(address); page < endPage(address, size); ++page) {
        auto* region = regionOf(page, false);
        if (region == nullptr) continue;
        const auto slot = slotOf(page);
        const auto bit = std::uint64_t{1} << (slot % 64);
        if ((region->unchangedOpen[slot / 64].fetch_and(~bit, std::memory_order_acq_rel) & bit) != 0) cleared = true;
    }
    return cleared;
}

bool PageTable::UnchangedOpenIn(std::uint64_t address, std::uint64_t size) const {
    if (size == 0) return false;
    const auto end = endPage(address, size);
    for (auto page = firstPage(address); page < end;) {
        const auto* region = tracked(page);
        if (region == nullptr) return false;
        const auto slot = slotOf(page);
        const auto stop = slot + static_cast<std::size_t>(std::min<std::uint64_t>(end - page, RegionPages - slot));
        for (auto at = slot; at < stop;) {
            const auto span = std::min<std::size_t>(stop - at, 64u - at % 64u);
            const auto mask = (span == 64u ? ~std::uint64_t{0} : (std::uint64_t{1} << span) - 1u) << (at % 64u);
            if ((region->unchangedOpen[at / 64].load(std::memory_order_acquire) & mask) != mask) return false;
            at += span;
        }
        page += stop - slot;
    }
    return true;
}

GpuTake PageTable::TakeForGpu(std::uint64_t address, std::uint64_t size, bool takeDirty) {
    GpuTake take;
    if (size == 0) return take;
    const auto append = [](std::vector<DirtyRange>& list, std::uint64_t begin, std::uint64_t end) {
        if (end <= begin) return;
        if (!list.empty() && list.back().address + list.back().size == begin) list.back().size += end - begin;
        else list.push_back({begin, end - begin});
    };
    const auto end = address + size;
    const auto firstWhole = (address + PageBytes - 1) & ~(PageBytes - 1);
    const auto lastWhole = end & ~(PageBytes - 1);
    if (firstWhole >= lastWhole) {
        append(take.open, address, end);
        return take;
    }
    std::lock_guard lock(mutex);
    blockStream(address, size, StreamReason::GpuWrite);
    append(take.open, address, firstWhole);
    static_assert(sizeof(std::atomic<PageState>) == 1);
    constexpr std::uint64_t allOwned = 0x0101010101010101ull * static_cast<std::uint8_t>(PageState::GpuOwned);
    constexpr std::uint64_t allUntracked = 0x0101010101010101ull * static_cast<std::uint8_t>(PageState::Untracked);
    const auto endP = lastWhole / PageBytes;
    for (auto page = firstWhole / PageBytes; page < endP;) {
        auto* region = regionOf(page, false);
        const auto slot = slotOf(page);
        const auto stop = slot + static_cast<std::size_t>(std::min<std::uint64_t>(endP - page, RegionPages - slot));
        const auto base = page - slot;
        page = base + stop;
        if (region == nullptr) {
            append(take.open, (base + slot) * PageBytes, (base + stop) * PageBytes);
            continue;
        }
        const auto takeOne = [&](std::size_t idx, bool needsSettle) {
            const auto curPage = base + idx;
            const auto atBytes = curPage * PageBytes;
            if (needsSettle) settle(*region, curPage, true);
            const auto state = region->states[idx].load(std::memory_order_acquire);
            if (state == PageState::GpuOwned) {
                append(take.owned, atBytes, atBytes + PageBytes);
                return;
            }
            const bool followed = state == PageState::CpuClean || state == PageState::CpuDirty;
            if (!followed || region->busyUntil[idx] != 0 || unchangedOpenPage(*region, idx) || (!takeDirty && state == PageState::CpuDirty)) {
                append(take.open, atBytes, atBytes + PageBytes);
                return;
            }
            unlist(curPage);
            forget(*region, idx);
            const bool dirty = setState(curPage, PageState::GpuOwned) == PageState::CpuDirty;
            if (dirty && !takeDirty) {
                setState(curPage, PageState::CpuDirty);
                list(curPage);
                append(take.open, atBytes, atBytes + PageBytes);
                return;
            }
            if (dirty) append(take.dirty, atBytes, atBytes + PageBytes);
            appendChange(take.changes, curPage, Protection::NoAccess);
            append(take.owned, atBytes, atBytes + PageBytes);
        };
        for (auto at = slot; at < stop;) {
            const auto span = std::min<std::size_t>(stop - at, 64u - at % 64u);
            const auto wordEnd = at + span;
            const auto mask = (span == 64u ? ~std::uint64_t{0} : (std::uint64_t{1} << span) - 1u) << (at % 64u);
            const bool quietWord = ((region->opening[at / 64].load(std::memory_order_acquire) | region->faulted[at / 64].load(std::memory_order_acquire)) & mask) == 0u;
            if (!quietWord) {
                for (auto idx = at; idx < wordEnd; ++idx) takeOne(idx, true);
            } else {
                const auto count = wordEnd - at;
                if (count >= 32u && CpuCacheProfile::AllBytesEqual(&region->states[at], count, static_cast<std::uint8_t>(PageState::GpuOwned))) {
                    append(take.owned, (base + at) * PageBytes, (base + wordEnd) * PageBytes);
                } else if (count >= 32u && CpuCacheProfile::AllBytesEqual(&region->states[at], count, static_cast<std::uint8_t>(PageState::Untracked))) {
                    append(take.open, (base + at) * PageBytes, (base + wordEnd) * PageBytes);
                } else {
                    auto idx = at;
                    for (; idx < wordEnd && idx % 8u != 0u; ++idx) takeOne(idx, false);
                    for (; idx + 8u <= wordEnd; idx += 8u) {
                        std::uint64_t wide = 0;
                        std::memcpy(&wide, &region->states[idx], sizeof(wide));
                        if (wide == allOwned) append(take.owned, (base + idx) * PageBytes, (base + idx + 8u) * PageBytes);
                        else if (wide == allUntracked) append(take.open, (base + idx) * PageBytes, (base + idx + 8u) * PageBytes);
                        else {
                            for (std::size_t j = 0; j < 8u; ++j) takeOne(idx + j, false);
                        }
                    }
                    for (; idx < wordEnd; ++idx) takeOne(idx, false);
                }
            }
            at = wordEnd;
        }
    }
    append(take.open, lastWhole, end);
    return take;
}

std::vector<ProtectionChange> PageTable::MarkDeviceWritten(std::uint64_t address, std::uint64_t size, std::vector<std::uint64_t>* settledDirty) {
    std::lock_guard lock(mutex);
    blockStream(address, size, StreamReason::DriverStore);
    std::vector<ProtectionChange> changes;
    for (auto page = firstPage(address); page < endPage(address, size); ++page) {
        auto* region = regionOf(page, false);
        if (region == nullptr) continue;
        const auto slot = slotOf(page);
        settle(*region, page, true);
        const auto state = region->states[slot].load(std::memory_order_acquire);
        if (state != PageState::CpuClean && state != PageState::CpuDirty) continue;
        if (state == PageState::CpuDirty) {
            if (settledDirty != nullptr) settledDirty->push_back(page);
            unlist(page);
            setBusy(*region, slot, 0u);
            forget(*region, slot);
            setState(page, PageState::CpuClean);
            appendChange(changes, page, Protection::ReadOnly);
        }
        const auto bit = std::uint64_t{1} << (slot % 64);
        if ((region->unreported[slot / 64] & bit) != 0) {
            region->unreported[slot / 64] &= ~bit;
            --region->unreportedPages;
        }
        region->written[slot / 64] &= ~bit;
        region->device[slot / 64] |= bit;
    }
    return changes;
}

std::vector<DirtyRange> PageTable::GpuOwnedIn(std::uint64_t address, std::uint64_t size) const {
    std::lock_guard lock(mutex);
    std::vector<DirtyRange> ranges;
    if (counts.gpuOwnedPages == 0) return ranges;
    const auto end = endPage(address, size);
    for (auto page = firstPage(address); page < end;) {
        const auto* region = regionOf(page);
        const auto slot = slotOf(page);
        const auto stop = slot + static_cast<std::size_t>(std::min<std::uint64_t>(end - page, RegionPages - slot));
        const auto base = page - slot;
        page = base + stop;
        if (region == nullptr || region->gpuOwnedPages.load(std::memory_order_relaxed) == 0u) continue;
        for (auto at = slot; at < stop; ++at) {
            if (region->states[at] != PageState::GpuOwned) continue;
            const auto found = (base + at) * PageBytes;
            if (!ranges.empty() && ranges.back().address + ranges.back().size == found) ranges.back().size += PageBytes;
            else ranges.push_back({found, PageBytes});
        }
    }
    return ranges;
}

bool PageTable::NoGpuOwnedIn(std::uint64_t address, std::uint64_t bytes) const {
    if (bytes == 0u || gpuOwnedCount.load(std::memory_order_acquire) == 0u) return true;
    const auto end = endPage(address, bytes);
    if ((end - 1u) / RegionPages >= LeafCount * LeafRegions) return false;
    for (auto page = firstPage(address); page < end;) {
        const auto* region = tracked(page);
        const auto slot = slotOf(page);
        const auto stop = slot + static_cast<std::size_t>(std::min<std::uint64_t>(end - page, RegionPages - slot));
        if (region != nullptr && region->gpuOwnedPages.load(std::memory_order_acquire) != 0u) {
            for (auto at = slot; at < stop; ++at) {
                if (region->states[at].load(std::memory_order_acquire) == PageState::GpuOwned) return false;
            }
        }
        page += stop - slot;
    }
    return true;
}

bool PageTable::CpuDirtyTrackedIn(std::uint64_t address, std::uint64_t bytes) const {
    if (bytes == 0u) return false;
    const auto end = endPage(address, bytes);
    if ((end - 1u) / RegionPages >= LeafCount * LeafRegions) return false;
    bool anyDirty = false;
    for (auto page = firstPage(address); page < end;) {
        const auto* region = tracked(page);
        if (region == nullptr) return false;
        const auto slot = slotOf(page);
        const auto stop = slot + static_cast<std::size_t>(std::min<std::uint64_t>(end - page, RegionPages - slot));
        for (auto at = slot; at < stop; ++at) {
            const auto state = region->states[at].load(std::memory_order_acquire);
            if (state == PageState::CpuDirty) {
                anyDirty = true;
            } else if (state != PageState::CpuClean) {
                return false;
            }
        }
        page += stop - slot;
    }
    return anyDirty;
}

bool PageTable::CleanIn(std::uint64_t address, std::uint64_t size) const {
    if (size == 0) return false;
    std::lock_guard lock(mutex);
    return cleanLocked(address, size);
}

bool PageTable::cleanLocked(std::uint64_t address, std::uint64_t size) const {
    if (size == 0) return false;
    static_assert(sizeof(std::atomic<PageState>) == 1);
    constexpr std::uint64_t allClean = 0x0101010101010101ull * static_cast<std::uint8_t>(PageState::CpuClean);
    const auto end = endPage(address, size);
    for (auto page = firstPage(address); page < end;) {
        const auto* region = regionOf(page);
        if (region == nullptr) return false;
        const auto slot = slotOf(page);
        const auto stop = slot + static_cast<std::size_t>(std::min<std::uint64_t>(end - page, RegionPages - slot));
        if (region->watchedPages.load(std::memory_order_relaxed) != 0) {
            for (auto at = slot; at < stop;) {
                const auto span = std::min<std::size_t>(stop - at, 64u - at % 64u);
                const auto mask = (span == 64u ? ~std::uint64_t{0} : (std::uint64_t{1} << span) - 1u) << (at % 64u);
                if ((region->watched[at / 64].load(std::memory_order_relaxed) & mask) != 0) return false;
                at += span;
            }
        }
        if (region->gpuWrittenPages.load(std::memory_order_relaxed) != 0) {
            for (auto at = slot; at < stop;) {
                const auto span = std::min<std::size_t>(stop - at, 64u - at % 64u);
                const auto mask = (span == 64u ? ~std::uint64_t{0} : (std::uint64_t{1} << span) - 1u) << (at % 64u);
                if ((region->gpuWritten[at / 64].load(std::memory_order_relaxed) & mask) != 0) return false;
                at += span;
            }
        }
        auto at = slot;
        for (; at < stop && at % 8u != 0; ++at) {
            if (region->states[at] != PageState::CpuClean) return false;
        }
        for (; at + 8u <= stop; at += 8u) {
            std::uint64_t wide = 0;
            std::memcpy(&wide, &region->states[at], sizeof(wide));
            if (wide != allClean) return false;
        }
        for (; at < stop; ++at) {
            if (region->states[at] != PageState::CpuClean) return false;
        }
        page += stop - slot;
    }
    return true;
}

void PageTable::NoteGpuWritten(std::uint64_t address, std::uint64_t size) {
    const auto end = endPage(address, size);
    static const bool checksFirst = std::getenv("APS5_RECODE_LOCKED_GPU_WRITTEN_NOTE") == nullptr;
    if (checksFirst) {
        bool allNoted = true;
        for (auto page = firstPage(address); page < end && allNoted;) {
            const auto slot = slotOf(page);
            const auto* region = tracked(page);
            if (region == nullptr) {
                allNoted = false;
                break;
            }
            const auto span = std::min<std::uint64_t>(end - page, 64u - slot % 64u);
            const auto mask = (span == 64u ? ~std::uint64_t{0} : (std::uint64_t{1} << span) - 1u) << (slot % 64u);
            if ((region->gpuWritten[slot / 64].load(std::memory_order_acquire) & mask) != mask) allNoted = false;
            page += span;
        }
        if (allNoted) return;
    }
    std::lock_guard lock(mutex);
    blockStream(address, size, StreamReason::GpuWrite);
    for (auto page = firstPage(address); page < end; ++page) {
        auto* region = regionOf(page, true);
        const auto slot = slotOf(page);
        auto& word = region->gpuWritten[slot / 64];
        const auto bit = std::uint64_t{1} << (slot % 64);
        if ((word.fetch_or(bit, std::memory_order_release) & bit) != 0) continue;
        region->gpuWrittenPages.fetch_add(1, std::memory_order_release);
        ++counts.gpuWrittenPages;
        anyGpuWritten.store(true, std::memory_order_release);
        gpuWrittenEpoch.fetch_add(1, std::memory_order_release);
    }
}

void PageTable::NoteMirrorAhead(std::uint64_t address, std::uint64_t size) {
    const auto end = (address + size) / PageBytes;
    for (auto page = (address + PageBytes - 1u) / PageBytes; page < end;) {
        const auto slot = slotOf(page);
        const auto span = std::min<std::uint64_t>(end - page, 64u - slot % 64u);
        const auto mask = (span == 64u ? ~std::uint64_t{0} : (std::uint64_t{1} << span) - 1u) << (slot % 64u);
        page += span;
        auto* region = tracked(page - span);
        if (region == nullptr) {
            std::lock_guard lock(mutex);
            region = regionOf(page - span, true);
        }
        auto& word = region->mirrorAhead[slot / 64u];
        if ((word.load(std::memory_order_acquire) & mask) != mask) word.fetch_or(mask, std::memory_order_acq_rel);
    }
}

bool PageTable::TakeMirrorAhead(std::uint64_t address) {
    const auto page = firstPage(address);
    auto* region = tracked(page);
    if (region == nullptr) return false;
    const auto slot = slotOf(page);
    const auto bit = std::uint64_t{1} << (slot % 64u);
    auto& word = region->mirrorAhead[slot / 64u];
    if ((word.load(std::memory_order_acquire) & bit) == 0u) return false;
    return (word.fetch_and(~bit, std::memory_order_acq_rel) & bit) != 0u;
}

bool PageTable::GpuWrittenIn(std::uint64_t address, std::uint64_t size) const {
    static const bool lockFree = std::getenv("APS5_RECODE_LOCKED_GPU_WRITTEN") == nullptr;
    if (lockFree && !anyGpuWritten.load(std::memory_order_acquire)) return false;
    const auto end = endPage(address, size);
    std::unique_lock lock(mutex, std::defer_lock);
    if (!lockFree || (end - 1u) / RegionPages >= LeafCount * LeafRegions) lock.lock();
    if (counts.gpuWrittenPages == 0 && lock.owns_lock()) return false;
    static_assert(sizeof(std::atomic<std::uint64_t>) == sizeof(std::uint64_t));
    for (auto page = firstPage(address); page < end;) {
        const auto slot = slotOf(page);
        const auto stop = slot + static_cast<std::size_t>(std::min<std::uint64_t>(end - page, RegionPages - slot));
        const auto* region = lock.owns_lock() ? regionOf(page) : tracked(page);
        page += stop - slot;
        if (region == nullptr || region->gpuWrittenPages.load(std::memory_order_acquire) == 0) continue;
        auto at = slot;
        if (at < stop && (at % 64u != 0u || stop - at < 64u)) {
            const auto span = std::min<std::size_t>(stop - at, 64u - at % 64u);
            const auto mask = (span == 64u ? ~std::uint64_t{0} : (std::uint64_t{1} << span) - 1u) << (at % 64u);
            if ((region->gpuWritten[at / 64u].load(std::memory_order_acquire) & mask) != 0) return true;
            at += span;
        }
        const auto fullWords = (stop - at) / 64u;
        if (fullWords >= 4u) {
            if (CpuCacheProfile::AnyBitSet64(reinterpret_cast<const std::uint64_t*>(&region->gpuWritten[at / 64u]), fullWords)) return true;
        } else {
            for (std::size_t w = 0; w < fullWords; ++w) {
                if (region->gpuWritten[at / 64u + w].load(std::memory_order_acquire) != 0u) return true;
            }
        }
        at += fullWords * 64u;
        if (at < stop) {
            const auto span = stop - at;
            const auto mask = (std::uint64_t{1} << span) - 1u;
            if ((region->gpuWritten[at / 64u].load(std::memory_order_acquire) & mask) != 0) return true;
        }
    }
    return false;
}

std::vector<ProtectionChange> PageTable::Reclaim(std::uint64_t address, std::uint64_t size, bool forWrite) {
    std::lock_guard lock(mutex);
    std::vector<ProtectionChange> changes;
    ++counts.gpuFaults;
    for (auto page = firstPage(address); page < endPage(address, size); ++page) {
        auto* region = regionOf(page, false);
        if (region == nullptr || region->states[slotOf(page)] != PageState::GpuOwned) continue;
        if (forWrite) {
            setState(page, PageState::CpuDirty);
            list(page);
            appendChange(changes, page, Protection::ReadWrite);
        } else {
            setState(page, PageState::CpuClean);
            appendChange(changes, page, Protection::ReadOnly);
        }
    }
    return changes;
}

PageState PageTable::StateOf(std::uint64_t address) const {
    const auto page = firstPage(address);
    if (page / RegionPages < LeafCount * LeafRegions) {
        const auto* region = tracked(page);
        return region == nullptr ? PageState::Untracked : region->states[slotOf(page)].load(std::memory_order_acquire);
    }
    std::lock_guard lock(mutex);
    const auto* region = regionOf(page);
    return region == nullptr ? PageState::Untracked : region->states[slotOf(page)].load(std::memory_order_acquire);
}

bool PageTable::Covers(std::uint64_t address, std::uint64_t size) const {
    if (size == 0) return false;
    std::lock_guard lock(mutex);
    const auto end = endPage(address, size);
    for (auto page = firstPage(address); page < end;) {
        const auto* region = regionOf(page);
        if (region == nullptr) return false;
        const auto regionEnd = (page / RegionPages + 1) * RegionPages;
        if (region->trackedPages == RegionPages) {
            page = regionEnd;
            continue;
        }
        for (; page < std::min(end, regionEnd); ++page) {
            const auto state = region->states[slotOf(page)].load(std::memory_order_acquire);
            if (state != PageState::CpuClean && state != PageState::CpuDirty) return false;
        }
    }
    return true;
}

void PageTable::Collect(std::uint64_t address, std::uint64_t size, WrittenRun written, void* context, const WriteCheck& changed) {
    if (size == 0) return;
    std::lock_guard lock(mutex);
    drainFaults();
    const auto end = endPage(address, size);
    std::uint64_t runBegin = 0;
    std::uint64_t runEnd = 0;
    const auto flush = [&] {
        if (runEnd > runBegin) written(context, static_cast<std::uintptr_t>(runBegin * PageBytes), static_cast<std::uintptr_t>(runEnd * PageBytes));
        runBegin = runEnd = 0;
    };
    for (auto page = firstPage(address); page < end;) {
        auto* region = regionOf(page, false);
        const auto regionEnd = (page / RegionPages + 1) * RegionPages;
        if (region == nullptr || (region->writablePages == 0 && region->unreportedPages == 0)) {
            page = regionEnd;
            continue;
        }
        for (; page < std::min(end, regionEnd); ++page) {
            const auto slot = slotOf(page);
            auto& word = region->unreported[slot / 64];
            const auto bit = std::uint64_t{1} << (slot % 64);
            const bool unreported = (word & bit) != 0;
            auto& writtenWord = region->written[slot / 64];
            const bool proven = (writtenWord & bit) != 0;
            if (unreported) {
                word &= ~bit;
                writtenWord &= ~bit;
                --region->unreportedPages;
            }
            if (!unreported && region->states[slot] != PageState::CpuDirty) continue;
            const bool device = (region->device[slot / 64] & bit) != 0;
            if (device && !proven) {
                if (changed) static_cast<void>(changed(page, false));
                continue;
            }
            if (changed && !changed(page, proven)) continue;
            if (runEnd != page) {
                flush();
                runBegin = page;
            }
            runEnd = page + 1;
        }
    }
    flush();
}

bool PageTable::QuietIn(std::uint64_t address, std::uint64_t bytes) const {
    if (bytes == 0) return true;
    static_assert(sizeof(std::atomic<PageState>) == 1);
    constexpr std::uint64_t allClean = 0x0101010101010101ull * static_cast<std::uint8_t>(PageState::CpuClean);
    const auto end = endPage(address, bytes);
    for (auto page = firstPage(address); page < end;) {
        const auto* region = tracked(page);
        if (region == nullptr) return false;
        const auto slot = slotOf(page);
        const auto stop = slot + static_cast<std::size_t>(std::min<std::uint64_t>(end - page, RegionPages - slot));
        for (auto at = slot; at < stop;) {
            const auto span = std::min<std::size_t>(stop - at, 64u - at % 64u);
            const auto mask = (span == 64u ? ~std::uint64_t{0} : (std::uint64_t{1} << span) - 1u) << (at % 64u);
            if ((region->faulted[at / 64].load(std::memory_order_acquire) & mask) != 0u) return false;
            at += span;
        }
        if (region->watchedPages.load(std::memory_order_acquire) != 0u) {
            for (auto at = slot; at < stop;) {
                const auto span = std::min<std::size_t>(stop - at, 64u - at % 64u);
                const auto mask = (span == 64u ? ~std::uint64_t{0} : (std::uint64_t{1} << span) - 1u) << (at % 64u);
                if ((region->watched[at / 64].load(std::memory_order_acquire) & mask) != 0u) return false;
                at += span;
            }
        }
        if (!CpuCacheProfile::AllBytesEqual(&region->states[slot], stop - slot, static_cast<std::uint8_t>(PageState::CpuClean))) return false;
        page += stop - slot;
    }
    std::atomic_thread_fence(std::memory_order_acquire);
    return true;
}

PageTable::DirtyScan::DirtyScan(const Region& source, Mode mode, bool includeWatched, bool checkFaults)
    : region(source),
      opening(checkFaults || region.openingPages.load(std::memory_order_acquire) != 0u),
      faulted(opening || region.faultedPages.load(std::memory_order_acquire) != 0u),
      listed(mode != Mode::Faults && (faulted || region.dirtyPages.load(std::memory_order_acquire) != 0u)),
      watched(includeWatched && (faulted || listed || region.watchedPages.load(std::memory_order_acquire) != 0u)),
      maskBusy(mode == Mode::Fresh) {}

bool PageTable::DirtyScan::any(std::size_t slot, std::size_t stop) const {
    if ((!faulted && !listed && !watched) || slot >= stop) return false;
    const auto first = slot / 64u;
    const auto last = (stop - 1u) / 64u;
    for (auto word = first; word <= last; ++word) {
        std::uint64_t bits = 0u;
        if (opening) bits |= region.opening[word].load(std::memory_order_acquire);
        if (faulted) bits |= region.faulted[word].load(std::memory_order_acquire);
        if (listed) {
            auto dirty = region.listed[word].load(std::memory_order_acquire);
            if (maskBusy) dirty &= ~region.busy[word].load(std::memory_order_acquire);
            bits |= dirty;
        }
        if (watched) bits |= region.watched[word].load(std::memory_order_acquire);
        if (word == first) bits &= ~std::uint64_t{0} << (slot % 64u);
        if (word == last) bits &= ~std::uint64_t{0} >> (63u - (stop - 1u) % 64u);
        if (bits != 0u) return true;
    }
    return false;
}

bool PageTable::quietForConsume(std::uint64_t address, std::uint64_t bytes, bool checkFaults) const {
    if (bytes == 0) return true;
    const auto end = endPage(address, bytes);
    for (auto page = firstPage(address); page < end;) {
        const auto* region = tracked(page);
        const auto slot = slotOf(page);
        const auto stop = slot + static_cast<std::size_t>(std::min<std::uint64_t>(end - page, RegionPages - slot));
        if (region != nullptr && DirtyScan(*region, DirtyScan::Mode::All, true, checkFaults).any(slot, stop)) return false;
        page += stop - slot;
    }
    return true;
}

bool PageTable::needsConsumeLocked(std::uint64_t address, std::uint64_t size) const {
    if (size == 0) return false;
    const auto end = endPage(address, size);
    for (auto page = firstPage(address); page < end;) {
        const auto* region = regionOf(page);
        const auto slot = slotOf(page);
        const auto stop = slot + static_cast<std::size_t>(std::min<std::uint64_t>(end - page, RegionPages - slot));
        if (region != nullptr) {
            if (region->watchedPages.load(std::memory_order_relaxed) != 0) {
                for (auto at = slot; at < stop;) {
                    const auto span = std::min<std::size_t>(stop - at, 64u - at % 64u);
                    const auto mask = (span == 64u ? ~std::uint64_t{0} : (std::uint64_t{1} << span) - 1u) << (at % 64u);
                    if ((region->watched[at / 64].load(std::memory_order_relaxed) & mask) != 0u) return true;
                    at += span;
                }
            }
            if (region->dirtyPages.load(std::memory_order_relaxed) != 0) {
                for (auto at = slot; at < stop;) {
                    const auto span = std::min<std::size_t>(stop - at, 64u - at % 64u);
                    const auto mask = (span == 64u ? ~std::uint64_t{0} : (std::uint64_t{1} << span) - 1u) << (at % 64u);
                    if ((region->listed[at / 64].load(std::memory_order_relaxed) & mask) != 0u) return true;
                    at += span;
                }
            }
            if (region->faultedPages.load(std::memory_order_acquire) != 0u) {
                for (auto at = slot; at < stop;) {
                    const auto span = std::min<std::size_t>(stop - at, 64u - at % 64u);
                    const auto mask = (span == 64u ? ~std::uint64_t{0} : (std::uint64_t{1} << span) - 1u) << (at % 64u);
                    if ((region->faulted[at / 64].load(std::memory_order_acquire) & mask) != 0u) return true;
                    at += span;
                }
            }
        }
        page += stop - slot;
    }
    return false;
}

void PageTable::DirtyRangesIn(std::span<const std::pair<std::uint64_t, std::uint64_t>> ranges, bool quietFirst, std::vector<std::pair<std::uint64_t, std::uint64_t>>& dirty, std::uint64_t& quietCount, std::uint64_t& lockedCount, std::uint64_t busyFloor, bool* skippedBusy) const {
    dirty.clear();
    if (skippedBusy != nullptr) *skippedBusy = false;
    if (ranges.empty()) return;
    if (quietFirst) {
        for (const auto& range : ranges) {
            if (range.first == 0u || range.second == 0u) continue;
            const auto first = firstPage(range.first);
            const auto end = endPage(range.first, range.second);
            if ((end - 1u) / RegionPages >= LeafCount * LeafRegions) {
                dirty.push_back(range);
                lockedCount++;
                continue;
            }
            bool anyDirty = false;
            const auto rangeEnd = range.first + range.second;
            forEachDirtyRegion(first / RegionPages, (end - 1u) / RegionPages + 1u, [&](std::uint64_t regionIndex, const Region& region) {
                const auto regionStart = regionIndex * RegionPages;
                const auto page = std::max(first, regionStart);
                const auto pageEnd = std::min(end, regionStart + RegionPages);
                const auto slot = static_cast<std::size_t>(page - regionStart);
                const auto stop = static_cast<std::size_t>(pageEnd - regionStart);
                bool regionDirty = false;
                if (busyFloor == 0u) {
                    regionDirty = DirtyScan(region, DirtyScan::Mode::All).any(slot, stop);
                } else if (slot < stop) {
                    const bool opening = region.openingPages.load(std::memory_order_acquire) != 0u;
                    const bool faulted = opening || region.faultedPages.load(std::memory_order_acquire) != 0u;
                    const bool listed = faulted || region.dirtyPages.load(std::memory_order_acquire) != 0u;
                    const bool watched = faulted || listed || region.watchedPages.load(std::memory_order_acquire) != 0u;
                    if (faulted || listed || watched) {
                        const auto checkedEpoch = listed ? region.busyCheckedEpoch.load(std::memory_order_acquire) : std::uint64_t{0};
                        const bool hasSkip = checkedEpoch >= busyFloor;
                        const auto firstWord = slot / 64u;
                        const auto lastWord = (stop - 1u) / 64u;
                        bool maskedAny = false;
                        bool laterAny = false;
                        for (auto word = firstWord; word <= lastWord; ++word) {
                            auto mask = ~std::uint64_t{0};
                            if (word == firstWord) mask &= ~std::uint64_t{0} << (slot % 64u);
                            if (word == lastWord) mask &= ~std::uint64_t{0} >> (63u - (stop - 1u) % 64u);
                            std::uint64_t bits = 0u;
                            std::uint64_t written = 0u;
                            if (opening) bits |= region.opening[word].load(std::memory_order_acquire);
                            if (faulted) written |= region.faulted[word].load(std::memory_order_acquire);
                            bits &= ~written;
                            if (listed) {
                                auto dirtyBits = region.listed[word].load(std::memory_order_acquire);
                                if (hasSkip) {
                                    const auto checkedBits = region.busyChecked[word].load(std::memory_order_acquire);
                                    if ((dirtyBits & checkedBits & mask) != 0u) maskedAny = true;
                                    dirtyBits &= ~checkedBits;
                                }
                                written |= dirtyBits;
                            }
                            if (watched) bits |= region.watched[word].load(std::memory_order_acquire);
                            written &= mask;
                            if ((bits & mask) != 0u || anyWrittenBefore(region, word, written, busyFloor)) {
                                regionDirty = true;
                                break;
                            }
                            laterAny |= written != 0u;
                        }
                        if (!regionDirty && laterAny && skippedBusy != nullptr) *skippedBusy = true;
                        if (!regionDirty && hasSkip) {
                            std::atomic_thread_fence(std::memory_order_acquire);
                            if (region.busyCheckedEpoch.load(std::memory_order_relaxed) != checkedEpoch) {
                                regionDirty = true;
                            } else if (maskedAny && skippedBusy != nullptr) {
                                *skippedBusy = true;
                            }
                        }
                    }
                }
                if (regionDirty) {
                    const auto subBegin = std::max(range.first, page * PageBytes);
                    const auto subEnd = std::min(rangeEnd, pageEnd * PageBytes);
                    if (subEnd > subBegin) {
                        if (!dirty.empty() && dirty.back().first + dirty.back().second == subBegin) {
                            dirty.back().second += subEnd - subBegin;
                        } else {
                            dirty.emplace_back(subBegin, subEnd - subBegin);
                        }
                        anyDirty = true;
                    }
                }
                return false;
            });
            if (anyDirty) lockedCount++;
            else quietCount++;
        }
        return;
    }
    lockedCount += ranges.size();
    std::lock_guard lock(mutex);
    for (const auto& range : ranges) {
        if (range.first != 0u && range.second != 0u && needsConsumeLocked(range.first, range.second)) dirty.push_back(range);
    }
}

bool PageTable::NoDirtyIn(std::span<const std::pair<std::uint64_t, std::uint64_t>> spans, std::uint64_t pageLimit) const {
    std::uint64_t total = 0;
    for (const auto& [address, size] : spans) {
        if (size == 0u) continue;
        total += endPage(address, size) - firstPage(address);
        if (total > pageLimit) return false;
    }
    for (const auto& [address, size] : spans) {
        if (size == 0u) continue;
        const auto first = firstPage(address);
        const auto end = endPage(address, size);
        if ((end - 1u) / RegionPages >= LeafCount * LeafRegions) return false;
        if (forEachDirtyRegion(first / RegionPages, (end - 1u) / RegionPages + 1u, [&](std::uint64_t regionIndex, const Region& region) {
                const auto regionStart = regionIndex * RegionPages;
                const auto page = std::max(first, regionStart);
                const auto pageEnd = std::min(end, regionStart + RegionPages);
                return DirtyScan(region, DirtyScan::Mode::All).any(static_cast<std::size_t>(page - regionStart), static_cast<std::size_t>(pageEnd - regionStart));
            })) return false;
    }
    return true;
}

bool PageTable::AlreadyCheckedIn(std::span<const std::pair<std::uint64_t, std::uint64_t>> spans, std::uint64_t busyFloor, std::uint64_t pageLimit, bool skipsLaterWrites, bool reads) const {
    std::uint64_t total = 0;
    for (const auto& [address, size] : spans) {
        if (size == 0u) continue;
        total += endPage(address, size) - firstPage(address);
        if (total > pageLimit) return false;
    }
    for (const auto& [address, size] : spans) {
        if (size == 0u) continue;
        const auto first = firstPage(address);
        const auto end = endPage(address, size);
        if ((end - 1u) / RegionPages >= LeafCount * LeafRegions) return false;
        if (forEachDirtyRegion(first / RegionPages, (end - 1u) / RegionPages + 1u, [&](std::uint64_t regionIndex, const Region& region) {
                const auto regionStart = regionIndex * RegionPages;
                const auto slot = static_cast<std::size_t>(std::max(first, regionStart) - regionStart);
                const auto stop = static_cast<std::size_t>(std::min(end, regionStart + RegionPages) - regionStart);
                if (slot >= stop) return false;
                const bool opening = region.openingPages.load(std::memory_order_acquire) != 0u;
                const bool faulted = opening || region.faultedPages.load(std::memory_order_acquire) != 0u;
                const bool listed = faulted || region.dirtyPages.load(std::memory_order_acquire) != 0u;
                const bool watched = faulted || listed || region.watchedPages.load(std::memory_order_acquire) != 0u;
                if (!faulted && !listed && !watched) return false;
                const auto checkedEpoch = busyFloor != 0u && listed ? region.busyCheckedEpoch.load(std::memory_order_acquire) : std::uint64_t{0};
                const bool hasSkip = checkedEpoch != 0u && checkedEpoch >= busyFloor;
                const auto firstWord = slot / 64u;
                const auto lastWord = (stop - 1u) / 64u;
                for (auto word = firstWord; word <= lastWord; ++word) {
                    std::uint64_t bits = 0u;
                    std::uint64_t written = 0u;
                    if (opening) bits |= region.opening[word].load(std::memory_order_acquire);
                    if (faulted) written |= region.faulted[word].load(std::memory_order_acquire);
                    bits &= ~written;
                    if (listed) {
                        auto dirty = region.listed[word].load(std::memory_order_acquire);
                        const auto kept = dirty;
                        if (hasSkip) dirty &= ~region.busyChecked[word].load(std::memory_order_acquire);
                        written |= dirty;
                        if (sleeps && reads) {
                            auto asked = kept;
                            if (word == firstWord) asked &= ~std::uint64_t{0} << (slot % 64u);
                            if (word == lastWord) asked &= ~std::uint64_t{0} >> (63u - (stop - 1u) % 64u);
                            noteRead(region, word, asked);
                        }
                    }
                    if (watched) bits |= region.watched[word].load(std::memory_order_acquire);
                    auto mask = ~std::uint64_t{0};
                    if (word == firstWord) mask &= ~std::uint64_t{0} << (slot % 64u);
                    if (word == lastWord) mask &= ~std::uint64_t{0} >> (63u - (stop - 1u) % 64u);
                    if ((bits & mask) != 0u || anyWrittenBefore(region, word, written & mask, skipsLaterWrites ? busyFloor : 0u)) return true;
                }
                if (hasSkip) {
                    std::atomic_thread_fence(std::memory_order_acquire);
                    if (region.busyCheckedEpoch.load(std::memory_order_relaxed) != checkedEpoch) return true;
                }
                return false;
            })) return false;
    }
    return true;
}

bool PageTable::NoFaultsIn(std::uint64_t address, std::uint64_t size, std::uint64_t pageLimit) const {
    if (SleepingIn(address, size)) return false;
    if (size == 0u) return true;
    const auto first = firstPage(address);
    const auto end = endPage(address, size);
    if (end - first > pageLimit) return false;
    if ((end - 1u) / RegionPages >= LeafCount * LeafRegions) return false;
    return !forEachDirtyRegion(first / RegionPages, (end - 1u) / RegionPages + 1u, [&](std::uint64_t regionIndex, const Region& region) {
        const auto regionStart = regionIndex * RegionPages;
        const auto page = std::max(first, regionStart);
        const auto pageEnd = std::min(end, regionStart + RegionPages);
        return DirtyScan(region, DirtyScan::Mode::Faults).any(static_cast<std::size_t>(page - regionStart), static_cast<std::size_t>(pageEnd - regionStart));
    });
}

bool PageTable::NoFreshDirtyIn(std::uint64_t address, std::uint64_t size, std::uint64_t pageLimit, bool includeWatched) const {
    if (size == 0u) return true;
    const auto first = firstPage(address);
    const auto end = endPage(address, size);
    if (end - first > pageLimit) return false;
    if ((end - 1u) / RegionPages >= LeafCount * LeafRegions) return false;
    return !forEachDirtyRegion(first / RegionPages, (end - 1u) / RegionPages + 1u, [&](std::uint64_t regionIndex, const Region& region) {
        const auto regionStart = regionIndex * RegionPages;
        const auto page = std::max(first, regionStart);
        const auto pageEnd = std::min(end, regionStart + RegionPages);
        return DirtyScan(region, DirtyScan::Mode::Fresh, includeWatched).any(static_cast<std::size_t>(page - regionStart), static_cast<std::size_t>(pageEnd - regionStart));
    });
}

bool PageTable::HasBusyIn(std::uint64_t address, std::uint64_t size) const {
    if (size == 0u) return false;
    const auto first = firstPage(address);
    const auto end = endPage(address, size);
    if ((end - 1u) / RegionPages >= LeafCount * LeafRegions) return true;
    return forEachDirtyRegion(first / RegionPages, (end - 1u) / RegionPages + 1u, [&](std::uint64_t regionIndex, const Region& region) {
        if (region.dirtyPages.load(std::memory_order_acquire) == 0u) return false;
        const auto regionStart = regionIndex * RegionPages;
        const auto slot = static_cast<std::size_t>(std::max(first, regionStart) - regionStart);
        const auto stop = static_cast<std::size_t>(std::min(end, regionStart + RegionPages) - regionStart);
        auto at = slot;
        if (at < stop && (at % 64u != 0u || stop - at < 64u)) {
            const auto span = std::min<std::size_t>(stop - at, 64u - at % 64u);
            const auto mask = (span == 64u ? ~std::uint64_t{0} : (std::uint64_t{1} << span) - 1u) << (at % 64u);
            if ((region.busy[at / 64u].load(std::memory_order_acquire) & mask) != 0u) return true;
            at += span;
        }
        const auto fullWords = (stop - at) / 64u;
        if (fullWords >= 4u) {
            if (CpuCacheProfile::AnyBitSet64(reinterpret_cast<const std::uint64_t*>(&region.busy[at / 64u]), fullWords)) return true;
        } else {
            for (std::size_t w = 0; w < fullWords; ++w) {
                if (region.busy[at / 64u + w].load(std::memory_order_acquire) != 0u) return true;
            }
        }
        at += fullWords * 64u;
        if (at < stop) {
            const auto span = stop - at;
            const auto mask = (std::uint64_t{1} << span) - 1u;
            if ((region.busy[at / 64u].load(std::memory_order_acquire) & mask) != 0u) return true;
        }
        return false;
    });
}

bool PageTable::HasBusyCheckedIn(std::uint64_t address, std::uint64_t size) const {
    if (size == 0u) return false;
    const auto first = firstPage(address);
    const auto end = endPage(address, size);
    if ((end - 1u) / RegionPages >= LeafCount * LeafRegions) return true;
    return forEachDirtyRegion(first / RegionPages, (end - 1u) / RegionPages + 1u, [&](std::uint64_t regionIndex, const Region& region) {
        if (region.dirtyPages.load(std::memory_order_acquire) == 0u || region.busyCheckedEpoch.load(std::memory_order_acquire) == 0u) return false;
        const auto regionStart = regionIndex * RegionPages;
        const auto slot = static_cast<std::size_t>(std::max(first, regionStart) - regionStart);
        const auto stop = static_cast<std::size_t>(std::min(end, regionStart + RegionPages) - regionStart);
        auto at = slot;
        if (at < stop && (at % 64u != 0u || stop - at < 64u)) {
            const auto span = std::min<std::size_t>(stop - at, 64u - at % 64u);
            const auto mask = (span == 64u ? ~std::uint64_t{0} : (std::uint64_t{1} << span) - 1u) << (at % 64u);
            if ((region.busyChecked[at / 64u].load(std::memory_order_acquire) & mask) != 0u) return true;
            at += span;
        }
        const auto fullWords = (stop - at) / 64u;
        if (fullWords >= 4u) {
            if (CpuCacheProfile::AnyBitSet64(reinterpret_cast<const std::uint64_t*>(&region.busyChecked[at / 64u]), fullWords)) return true;
        } else {
            for (std::size_t w = 0; w < fullWords; ++w) {
                if (region.busyChecked[at / 64u + w].load(std::memory_order_acquire) != 0u) return true;
            }
        }
        at += fullWords * 64u;
        if (at < stop) {
            const auto span = stop - at;
            const auto mask = (std::uint64_t{1} << span) - 1u;
            if ((region.busyChecked[at / 64u].load(std::memory_order_acquire) & mask) != 0u) return true;
        }
        return false;
    });
}

bool PageTable::GpuOwnedQuiet(std::uint64_t address, std::uint64_t bytes) const {
    if (bytes == 0 || gpuOwnedCount.load(std::memory_order_acquire) == 0) return false;
    static_assert(sizeof(std::atomic<PageState>) == 1);
    constexpr std::uint64_t allOwned = 0x0101010101010101ull * static_cast<std::uint8_t>(PageState::GpuOwned);
    const auto end = endPage(address, bytes);
    for (auto page = firstPage(address); page < end;) {
        const auto* region = tracked(page);
        if (region == nullptr) return false;
        const auto ownedInRegion = region->gpuOwnedPages.load(std::memory_order_acquire);
        if (ownedInRegion == 0u) return false;
        const auto slot = slotOf(page);
        const auto stop = slot + static_cast<std::size_t>(std::min<std::uint64_t>(end - page, RegionPages - slot));
        if (ownedInRegion == RegionPages && !region->hasFaults.load(std::memory_order_acquire)) {
            page += stop - slot;
            continue;
        }
        for (auto at = slot; at < stop;) {
            const auto span = std::min<std::size_t>(stop - at, 64u - at % 64u);
            const auto mask = (span == 64u ? ~std::uint64_t{0} : (std::uint64_t{1} << span) - 1u) << (at % 64u);
            if (((region->faulted[at / 64].load(std::memory_order_acquire) | region->opening[at / 64].load(std::memory_order_acquire)) & mask) != 0u) return false;
            at += span;
        }
        auto at = slot;
        for (; at < stop && at % 8u != 0; ++at) {
            if (region->states[at].load(std::memory_order_acquire) != PageState::GpuOwned) return false;
        }
        for (; at + 8u <= stop; at += 8u) {
            std::uint64_t wide = 0;
            std::memcpy(&wide, &region->states[at], sizeof(wide));
            if (wide != allOwned) return false;
        }
        for (; at < stop; ++at) {
            if (region->states[at].load(std::memory_order_acquire) != PageState::GpuOwned) return false;
        }
        page += stop - slot;
    }
    return true;
}

bool PageTable::OpenForGpu(std::uint64_t address, std::uint64_t bytes) const {
    if (bytes == 0u || HasWatchedIn(address, bytes)) return false;
    const auto end = address + bytes;
    const auto firstWhole = (address + PageBytes - 1u) & ~(PageBytes - 1u);
    const auto lastWhole = end & ~(PageBytes - 1u);
    const auto isFollowed = [&](std::uint64_t at) {
        const auto state = StateOf(at);
        return state == PageState::CpuClean || state == PageState::CpuDirty || state == PageState::GpuOwned;
    };
    if (firstWhole >= lastWhole) return isFollowed(address) && isFollowed(end - 1u);
    return (address == firstWhole || isFollowed(address)) && (lastWhole == end || isFollowed(lastWhole)) && GpuOwnedQuiet(firstWhole, lastWhole - firstWhole);
}

bool PageTable::RegionDirty(std::uint64_t address) const {
    std::lock_guard lock(mutex);
    const_cast<PageTable*>(this)->drainFaults();
    const auto* region = regionOf(firstPage(address));
    return region != nullptr && region->dirtyPages.load(std::memory_order_acquire) != 0;
}

std::size_t PageTable::DirtyPages() const {
    std::lock_guard lock(mutex);
    const_cast<PageTable*>(this)->drainFaults();
    std::size_t total = 0;
    for (const auto& [index, region] : regions) total += region->dirtyPages.load(std::memory_order_relaxed);
    return total;
}

std::uint64_t& StreamProgram() {
    static FastTlsScalar program;
    return program.Get();
}

void PageTable::noteStreamWrite(Region& region, std::uint64_t page) {
    if (!framePaced) return;
    const auto slot = slotOf(page);
    const auto half = slot / StreamPages;
    const auto bit = static_cast<std::uint8_t>(1u << half);
    if ((region.blocked & bit) != 0u || (region.stream.load(std::memory_order_relaxed) & bit) != 0u) return;
    auto& history = region.streamHistory[half];
    auto& frame = region.streamFrame[half];
    if (frame == frameEpoch && (history & 1u) != 0u) return;
    const auto gap = frameEpoch - frame;
    history = gap >= HistoryFrames ? std::uint8_t{0} : static_cast<std::uint8_t>(history << gap);
    history |= 1u;
    frame = frameEpoch;
    if (static_cast<std::uint32_t>(std::popcount(history)) < StreamWrites || (region.candidate.load(std::memory_order_relaxed) & bit) != 0u) return;
    if (page / RegionPages >= LeafCount * LeafRegions) return;
    const auto base = (page - slot + half * StreamPages) * PageBytes;
    region.candidate.fetch_or(bit, std::memory_order_acq_rel);
    candidateHalves.fetch_add(1, std::memory_order_acq_rel);
    streamCandidates.push_back(base);
    ++streamCensus.candidatesCreated;
    if ((region.seenCandidate & bit) != 0u) ++streamCensus.candidatesRecreated;
    region.seenCandidate |= bit;
    streamGeneration.fetch_add(1, std::memory_order_acq_rel);
    for (auto low = streamLow.load(std::memory_order_relaxed); base < low && !streamLow.compare_exchange_weak(low, base, std::memory_order_acq_rel);) {
    }
    for (auto high = streamHigh.load(std::memory_order_relaxed); base + StreamRegionBytes > high && !streamHigh.compare_exchange_weak(high, base + StreamRegionBytes, std::memory_order_acq_rel);) {
    }
}

void PageTable::demoteHalf(Region& region, std::uint64_t base, std::size_t half, StreamReason reason) {
    region.stream.fetch_and(static_cast<std::uint8_t>(~(1u << half)), std::memory_order_acq_rel);
    streamHalves.fetch_sub(1, std::memory_order_acq_rel);
    std::erase(activeStreamBases, base);
    streamGeneration.fetch_add(1, std::memory_order_acq_rel);
    const auto first = base / PageBytes;
    const auto slot = slotOf(first);
    for (std::size_t at = slot; at < slot + StreamPages; ++at) {
        if (region.states[at].load(std::memory_order_acquire) == PageState::CpuDirty) list(first + (at - slot));
    }
    streamDemoted.push_back({base, StreamRegionBytes});
    demotedPending.store(true, std::memory_order_release);
    streamEvents.push_back({base, reason, StreamProgram()});
}

void PageTable::blockStream(std::uint64_t address, std::uint64_t bytes, StreamReason reason) {
    if (!streams || bytes == 0u) return;
    auto begin = address;
    auto end = address + bytes;
    if (reason != StreamReason::Unmapped) {
        if (streamHalves.load(std::memory_order_acquire) == 0u && candidateHalves.load(std::memory_order_acquire) == 0u) return;
        begin = std::max(begin, streamLow.load(std::memory_order_relaxed));
        end = std::min(end, streamHigh.load(std::memory_order_relaxed));
    }
    bool removed = false;
    for (auto base = begin & ~(StreamRegionBytes - 1u); base < end; base += StreamRegionBytes) {
        auto* region = regionOf(base / PageBytes, false);
        if (region == nullptr) continue;
        const auto half = slotOf(base / PageBytes) / StreamPages;
        const auto bit = static_cast<std::uint8_t>(1u << half);
        if ((region->stream.load(std::memory_order_acquire) & bit) != 0u) {
            demoteHalf(*region, base, half, reason);
            removed = true;
        }
        if ((region->candidate.load(std::memory_order_acquire) & bit) != 0u) {
            region->candidate.fetch_and(static_cast<std::uint8_t>(~bit), std::memory_order_acq_rel);
            candidateHalves.fetch_sub(1, std::memory_order_acq_rel);
            removed = true;
            if (reason != StreamReason::Unmapped) {
                blockedCandidates.fetch_add(1, std::memory_order_relaxed);
                ++streamCensus.blockedByReason[static_cast<std::size_t>(reason)];
                streamEvents.push_back({base, reason, StreamProgram(), false});
            }
        }
        if (reason == StreamReason::Unmapped) {
            region->streamHistory[half] = 0;
            region->streamLastCopyFrame[half] = 0;
            region->streamIdleBytes[half].store(0, std::memory_order_relaxed);
            region->blocked &= static_cast<std::uint8_t>(~bit);
            region->seenCandidate &= static_cast<std::uint8_t>(~bit);
            region->droppedCount[half] = 0;
            continue;
        }
        region->blocked |= bit;
    }
    if (removed) recomputeStreamWindow();
}

bool PageTable::StreamIn(std::uint64_t address, std::uint64_t bytes) const {
    if (bytes == 0u || streamHalves.load(std::memory_order_acquire) == 0u) return false;
    const auto end = std::min(address + bytes, streamHigh.load(std::memory_order_relaxed));
    for (auto base = std::max(address, streamLow.load(std::memory_order_relaxed)) & ~(StreamRegionBytes - 1u); base < end; base += StreamRegionBytes) {
        const auto page = base / PageBytes;
        if (page / RegionPages >= LeafCount * LeafRegions) continue;
        const auto* region = tracked(page);
        if (region != nullptr && streamPage(*region, slotOf(page))) return true;
    }
    return false;
}

bool PageTable::StreamOrCandidateAt(std::uint64_t address) const {
    if (address < streamLow.load(std::memory_order_relaxed) || address >= streamHigh.load(std::memory_order_relaxed)) return false;
    const auto page = address / PageBytes;
    if (page / RegionPages >= LeafCount * LeafRegions) return false;
    const auto* region = tracked(page);
    if (region == nullptr) return false;
    const auto bit = 1u << (slotOf(page) / StreamPages);
    return ((region->stream.load(std::memory_order_acquire) | region->candidate.load(std::memory_order_acquire)) & bit) != 0u;
}

bool PageTable::StreamOrCandidateIn(std::uint64_t address, std::uint64_t bytes) const {
    if (bytes == 0u || !AnyStreamOrCandidate()) return false;
    const auto end = std::min(address + bytes, streamHigh.load(std::memory_order_relaxed));
    for (auto base = std::max(address, streamLow.load(std::memory_order_relaxed)) & ~(StreamRegionBytes - 1u); base < end; base += StreamRegionBytes) {
        const auto page = base / PageBytes;
        if (page / RegionPages >= LeafCount * LeafRegions) continue;
        const auto* region = tracked(page);
        if (region == nullptr) continue;
        const auto bit = 1u << (slotOf(page) / StreamPages);
        if (((region->stream.load(std::memory_order_acquire) | region->candidate.load(std::memory_order_acquire)) & bit) != 0u) return true;
    }
    return false;
}

std::vector<ProtectionChange> PageTable::PromoteStream() {
    std::vector<ProtectionChange> changes;
    std::lock_guard lock(mutex);
    if (!streams || (streamCandidates.empty() && activeStreamBases.empty())) return changes;
    drainFaults();
    std::erase_if(streamCandidates, [&](std::uint64_t base) {
        const auto first = base / PageBytes;
        auto* region = regionOf(first, false);
        if (region == nullptr) return true;
        const auto slot = slotOf(first);
        const auto half = slot / StreamPages;
        const auto bit = static_cast<std::uint8_t>(1u << half);
        if ((region->candidate.load(std::memory_order_acquire) & bit) == 0u) return true;
        const auto drop = [&](bool block) {
            region->candidate.fetch_and(static_cast<std::uint8_t>(~bit), std::memory_order_acq_rel);
            candidateHalves.fetch_sub(1, std::memory_order_acq_rel);
            if (block) {
                region->blocked |= bit;
                blockedCandidates.fetch_add(1, std::memory_order_relaxed);
            }
            return true;
        };
        if ((region->blocked & bit) != 0u) return drop(false);
        const bool stale = frameEpoch - region->streamFrame[half] > 1u;
        const bool shortHistory = static_cast<std::uint32_t>(std::popcount(region->streamHistory[half])) < StreamWrites;
        if (stale || shortHistory) {
            if (stale) ++streamCensus.droppedStale;
            else ++streamCensus.droppedShort;
            if (region->droppedCount[half] < 255u) ++region->droppedCount[half];
            return drop(streamFinalRefusal && region->droppedCount[half] > 1u);
        }
        for (std::size_t word = slot / 64; word < (slot + StreamPages) / 64; ++word) {
            if (region->gpuWritten[word].load(std::memory_order_acquire) != 0u) {
                ++streamCensus.blockedByReason[static_cast<std::size_t>(StreamReason::GpuWrite)];
                return drop(true);
            }
        }
        if (region->gpuOwnedPages.load(std::memory_order_acquire) != 0u) {
            for (std::size_t at = slot; at < slot + StreamPages; ++at) {
                if (region->states[at].load(std::memory_order_acquire) == PageState::GpuOwned) {
                    ++streamCensus.blockedByReason[static_cast<std::size_t>(StreamReason::GpuOwned)];
                    return drop(true);
                }
            }
        }
        if (!streamPromote) {
            streamEvents.push_back({base, StreamReason::Promoted, 0u, false});
            return drop(false);
        }
        region->stream.fetch_or(bit, std::memory_order_acq_rel);
        streamHalves.fetch_add(1, std::memory_order_acq_rel);
        region->streamIdleBytes[half].store(0, std::memory_order_relaxed);
        region->streamLastCopyFrame[half] = frameEpoch;
        activeStreamBases.push_back(base);
        ++streamCensus.promoted;
        streamGeneration.fetch_add(1, std::memory_order_acq_rel);
        for (std::size_t at = slot; at < slot + StreamPages; ++at) {
            const auto page = first + (at - slot);
            const auto pageBit = std::uint64_t{1} << (at % 64);
            if ((region->watched[at / 64].fetch_and(~pageBit, std::memory_order_acq_rel) & pageBit) != 0u) {
                const auto prevWatched = region->watchedPages.fetch_sub(1, std::memory_order_acq_rel);
                totalWatchedPages.fetch_sub(1, std::memory_order_acq_rel);
                if (prevWatched == 1u) maybeClearRegionDirtyLocked(*region);
            }
            unlist(page);
            setBusy(*region, at, 0u);
            region->unproven[at / 64].fetch_and(~pageBit, std::memory_order_acq_rel);
            if (region->states[at].load(std::memory_order_acquire) != PageState::CpuClean) continue;
            setState(page, PageState::CpuDirty);
            appendChange(changes, page, Protection::ReadWrite);
        }
        streamEvents.push_back({base, StreamReason::Promoted, 0u});
        return drop(false);
    });
    if (streamIdleDemote && framePaced && !activeStreamBases.empty()) {
        const auto active = activeStreamBases;
        for (const auto base : active) {
            const auto first = base / PageBytes;
            auto* region = regionOf(first, false);
            if (region == nullptr) continue;
            const auto slot = slotOf(first);
            const auto half = slot / StreamPages;
            const auto bit = static_cast<std::uint8_t>(1u << half);
            if ((region->stream.load(std::memory_order_acquire) & bit) == 0u) continue;
            if (region->streamIdleBytes[half].load(std::memory_order_relaxed) >= StreamIdleMinBytes) {
                region->streamIdleBytes[half].store(0, std::memory_order_relaxed);
                region->streamLastCopyFrame[half] = frameEpoch;
                continue;
            }
            if (frameEpoch - region->streamLastCopyFrame[half] >= StreamIdleFrames) {
                demoteHalf(*region, base, half, StreamReason::Idle);
                region->blocked |= bit;
            }
        }
    }
    recomputeStreamWindow();
    return changes;
}

void PageTable::recomputeStreamWindow() {
    std::uint64_t low = ~std::uint64_t{0};
    std::uint64_t high = 0;
    const auto consider = [&](std::uint64_t base, bool isStream) {
        const auto page = base / PageBytes;
        const auto* region = regionOf(page, false);
        if (region == nullptr) return false;
        const auto bit = static_cast<std::uint8_t>(1u << (slotOf(page) / StreamPages));
        const auto mask = isStream ? region->stream.load(std::memory_order_relaxed) : region->candidate.load(std::memory_order_relaxed);
        if ((mask & bit) == 0u) return false;
        low = std::min(low, base);
        high = std::max(high, base + StreamRegionBytes);
        return true;
    };
    std::erase_if(activeStreamBases, [&](std::uint64_t base) { return !consider(base, true); });
    for (const auto base : streamCandidates) static_cast<void>(consider(base, false));
    streamLow.store(low, std::memory_order_release);
    streamHigh.store(high, std::memory_order_release);
}

void PageTable::DemoteStream(std::uint64_t address, std::uint64_t bytes, StreamReason reason) {
    std::lock_guard lock(mutex);
    blockStream(address, bytes, reason);
}

std::vector<DirtyRange> PageTable::TakeStreamDemoted() {
    std::lock_guard lock(mutex);
    demotedPending.store(false, std::memory_order_release);
    return std::exchange(streamDemoted, {});
}

std::vector<StreamEvent> PageTable::TakeStreamEvents() {
    std::lock_guard lock(mutex);
    return std::exchange(streamEvents, {});
}

std::vector<DirtyRange> PageTable::StreamRegions() const {
    std::vector<DirtyRange> found;
    if (streamHalves.load(std::memory_order_acquire) == 0u) return found;
    std::lock_guard lock(mutex);
    for (const auto& [index, region] : regions) {
        const auto bits = region->stream.load(std::memory_order_acquire);
        for (std::size_t half = 0; half < 2u; ++half) {
            if (((bits >> half) & 1u) != 0u) found.push_back({(index * RegionPages + half * StreamPages) * PageBytes, StreamRegionBytes});
        }
    }
    std::sort(found.begin(), found.end(), [](const DirtyRange& a, const DirtyRange& b) { return a.address < b.address; });
    return found;
}

void PageTable::NoteStreamCopy(std::uint64_t address, std::uint64_t bytes) {
    const auto page = firstPage(address);
    if (page / RegionPages >= LeafCount * LeafRegions) return;
    auto* region = tracked(page);
    if (region != nullptr) {
        const auto half = slotOf(page) / StreamPages;
        region->streamIdleBytes[half].fetch_add(bytes, std::memory_order_relaxed);
        region->streamCopied[half].fetch_add(bytes, std::memory_order_relaxed);
    }
}

std::vector<std::pair<std::uint64_t, std::uint64_t>> PageTable::TakeStreamCopied() {
    std::vector<std::pair<std::uint64_t, std::uint64_t>> copied;
    std::lock_guard lock(mutex);
    for (const auto& [index, region] : regions) {
        for (std::size_t half = 0; half < 2u; ++half) {
            if (const auto bytes = region->streamCopied[half].exchange(0, std::memory_order_relaxed); bytes != 0u) copied.emplace_back((index * RegionPages + half * StreamPages) * PageBytes, bytes);
        }
    }
    std::sort(copied.begin(), copied.end());
    return copied;
}

StreamCensusCounts PageTable::StreamCounts() const {
    std::lock_guard lock(mutex);
    auto out = streamCensus;
    const auto low = streamLow.load(std::memory_order_relaxed);
    const auto high = streamHigh.load(std::memory_order_relaxed);
    out.windowBytes = low < high ? high - low : 0u;
    return out;
}

PageTableCounts PageTable::Counts() const {
    std::lock_guard lock(mutex);
    const_cast<PageTable*>(this)->drainFaults();
    auto total = counts;
    total.adjacentFaults = adjacentFaults.load(std::memory_order_relaxed);
    total.grownFaults = grownFaults.load(std::memory_order_relaxed);
    total.grownPages = grownPages.load(std::memory_order_relaxed);
    total.wholeFaults = wholeFaults.load(std::memory_order_relaxed);
    total.chunkFirstFaults = chunkFirstFaults.load(std::memory_order_relaxed);
    return total;
}

void PageTable::MarkWatched(std::uint64_t address, std::uint64_t size, std::uint64_t frame) {
    if (size == 0u) return;
    std::lock_guard lock(mutex);
    bool anyMarked = false;
    const auto end = endPage(address, size);
    for (auto page = firstPage(address); page < end; ++page) {
        auto* region = regionOf(page, false);
        if (region == nullptr) continue;
        const auto slot = slotOf(page);
        const auto bit = std::uint64_t{1} << (slot % 64);
        region->watchedLastWrite[slot] = frame;
        if ((region->watched[slot / 64].load(std::memory_order_relaxed) & bit) == 0u) {
            if (region->watchedPages.fetch_add(1, std::memory_order_acq_rel) == 0u) watchedRegions.push_back(page / RegionPages);
            markRegionDirty(region->regionIndex);
            totalWatchedPages.fetch_add(1, std::memory_order_acq_rel);
            region->watched[slot / 64].fetch_or(bit, std::memory_order_acq_rel);
            anyMarked = true;
        }
        if (region->states[slot].load(std::memory_order_acquire) != PageState::CpuClean) setState(page, PageState::CpuClean);
        unlist(page);
        setBusy(*region, slot, 0u);
        forget(*region, slot);
        if ((region->faulted[slot / 64].fetch_and(~bit, std::memory_order_acq_rel) & bit) != 0u) {
            const auto prevFaulted = region->faultedPages.fetch_sub(1, std::memory_order_acq_rel);
            pendingFaults.fetch_sub(1, std::memory_order_acq_rel);
            if (prevFaulted == 1u) maybeClearRegionDirtyLocked(*region);
        }
        region->unproven[slot / 64].fetch_and(~bit, std::memory_order_acq_rel);
    }
    if (anyMarked) dirtyMutationEpoch.fetch_add(1, std::memory_order_release);
}

void PageTable::ClearWatched(std::uint64_t address, std::uint64_t size) {
    if (size == 0u) return;
    std::lock_guard lock(mutex);
    const auto end = endPage(address, size);
    for (auto page = firstPage(address); page < end; ++page) {
        auto* region = regionOf(page, false);
        if (region == nullptr) continue;
        const auto slot = slotOf(page);
        const auto bit = std::uint64_t{1} << (slot % 64);
        if ((region->watched[slot / 64].fetch_and(~bit, std::memory_order_acq_rel) & bit) != 0u) {
            const auto prevWatched = region->watchedPages.fetch_sub(1, std::memory_order_acq_rel);
            totalWatchedPages.fetch_sub(1, std::memory_order_acq_rel);
            if (prevWatched == 1u) maybeClearRegionDirtyLocked(*region);
        }
    }
}

void PageTable::NoteWatchedWrite(std::uint64_t page, std::uint64_t frame) {
    std::lock_guard lock(mutex);
    auto* region = regionOf(page, false);
    if (region == nullptr) return;
    region->watchedLastWrite[slotOf(page)] = frame;
}

bool PageTable::HasWatchedIn(std::uint64_t address, std::uint64_t size) const {
    if (size == 0u || totalWatchedPages.load(std::memory_order_acquire) == 0u) return false;
    const auto end = endPage(address, size);
    if ((end - 1u) / RegionPages >= LeafCount * LeafRegions) return false;
    for (auto page = firstPage(address); page < end;) {
        const auto* region = tracked(page);
        const auto slot = slotOf(page);
        const auto stop = slot + static_cast<std::size_t>(std::min<std::uint64_t>(end - page, RegionPages - slot));
        if (region != nullptr && region->watchedPages.load(std::memory_order_acquire) != 0u) {
            for (auto at = slot; at < stop;) {
                const auto span = std::min<std::size_t>(stop - at, 64u - at % 64u);
                const auto mask = (span == 64u ? ~std::uint64_t{0} : (std::uint64_t{1} << span) - 1u) << (at % 64u);
                if ((region->watched[at / 64].load(std::memory_order_acquire) & mask) != 0u) return true;
                at += span;
            }
        }
        page += stop - slot;
    }
    return false;
}

std::vector<DirtyRange> PageTable::WatchedRuns() const {
    std::vector<DirtyRange> runs;
    if (totalWatchedPages.load(std::memory_order_acquire) == 0u) return runs;
    std::lock_guard lock(mutex);
    std::erase_if(watchedRegions, [&](std::uint64_t regionIndex) {
        const auto* region = regionOf(regionIndex * RegionPages);
        return region == nullptr || region->watchedPages.load(std::memory_order_relaxed) == 0u;
    });
    std::sort(watchedRegions.begin(), watchedRegions.end());
    watchedRegions.erase(std::unique(watchedRegions.begin(), watchedRegions.end()), watchedRegions.end());
    for (const auto regionIndex : watchedRegions) {
        const auto* region = regionOf(regionIndex * RegionPages);
        if (region == nullptr) continue;
        const auto basePage = regionIndex * RegionPages;
        for (std::size_t w = 0; w < RegionPages / 64; ++w) {
            auto bits = region->watched[w].load(std::memory_order_relaxed);
            while (bits != 0u) {
                const auto bit = static_cast<unsigned>(std::countr_zero(bits));
                bits &= bits - 1u;
                const auto address = (basePage + w * 64u + bit) * PageBytes;
                if (!runs.empty() && runs.back().address + runs.back().size == address) runs.back().size += PageBytes;
                else runs.push_back({address, PageBytes});
            }
        }
    }
    return runs;
}

std::vector<DirtyRange> PageTable::WatchedRunsIn(std::span<const std::pair<std::uint64_t, std::uint64_t>> spans) const {
    std::vector<DirtyRange> runs;
    if (spans.empty() || totalWatchedPages.load(std::memory_order_acquire) == 0u) return runs;
    static FastTls<std::vector<std::pair<std::uint64_t, std::uint64_t>>> mergedWatchedSpansTls;
    auto& mergedWatchedSpans = mergedWatchedSpansTls.Get();
    mergedWatchedSpans.clear();
    for (const auto& [address, size] : spans) {
        if (size == 0u) continue;
        mergedWatchedSpans.emplace_back(firstPage(address), endPage(address, size));
    }
    if (mergedWatchedSpans.empty()) return runs;
    if (mergedWatchedSpans.size() > 1u) {
        std::sort(mergedWatchedSpans.begin(), mergedWatchedSpans.end());
        std::size_t out = 0;
        for (std::size_t i = 0; i < mergedWatchedSpans.size(); ++i) {
            if (out != 0u && mergedWatchedSpans[i].first <= mergedWatchedSpans[out - 1u].second) {
                if (mergedWatchedSpans[i].second > mergedWatchedSpans[out - 1u].second) mergedWatchedSpans[out - 1u].second = mergedWatchedSpans[i].second;
            } else {
                mergedWatchedSpans[out++] = mergedWatchedSpans[i];
            }
        }
        mergedWatchedSpans.resize(out);
    }
    bool anyPossiblyWatched = false;
    for (const auto& [first, end] : mergedWatchedSpans) {
        if ((end - 1u) / RegionPages >= LeafCount * LeafRegions) {
            anyPossiblyWatched = true;
            break;
        }
        for (auto page = first; page < end;) {
            const auto* region = tracked(page);
            const auto slot = slotOf(page);
            const auto stop = slot + static_cast<std::size_t>(std::min<std::uint64_t>(end - page, RegionPages - slot));
            if (region != nullptr && region->watchedPages.load(std::memory_order_acquire) != 0u) {
                anyPossiblyWatched = true;
                break;
            }
            page += stop - slot;
        }
        if (anyPossiblyWatched) break;
    }
    if (!anyPossiblyWatched) return runs;
    std::lock_guard lock(mutex);
    for (const auto& [first, end] : mergedWatchedSpans) {
        for (auto page = first; page < end;) {
            const auto* region = regionOf(page);
            const auto slot = slotOf(page);
            const auto stop = slot + static_cast<std::size_t>(std::min<std::uint64_t>(end - page, RegionPages - slot));
            if (region != nullptr && region->watchedPages.load(std::memory_order_relaxed) != 0u) {
                const auto basePage = page - slot;
                for (auto at = slot; at < stop;) {
                    const auto word = at / 64u;
                    const auto bitOffset = at % 64u;
                    const auto span = std::min<std::size_t>(stop - at, 64u - bitOffset);
                    const auto mask = (span == 64u ? ~std::uint64_t{0} : (std::uint64_t{1} << span) - 1u) << bitOffset;
                    auto bits = region->watched[word].load(std::memory_order_relaxed) & mask;
                    while (bits != 0u) {
                        const auto bit = static_cast<std::size_t>(std::countr_zero(bits));
                        bits &= bits - 1u;
                        const auto pageAddr = (basePage + word * 64u + bit) * PageBytes;
                        if (!runs.empty() && runs.back().address + runs.back().size == pageAddr) runs.back().size += PageBytes;
                        else runs.push_back({pageAddr, PageBytes});
                    }
                    at += span;
                }
            }
            page += stop - slot;
        }
    }
    return runs;
}

std::vector<ProtectionChange> PageTable::DemoteIdleWatched(std::uint64_t frame, std::uint64_t idleFrames) {
    std::vector<ProtectionChange> changes;
    if (totalWatchedPages.load(std::memory_order_acquire) == 0u) return changes;
    std::lock_guard lock(mutex);
    for (const auto regionIndex : watchedRegions) {
        auto* region = regionOf(regionIndex * RegionPages, false);
        if (region == nullptr || region->watchedPages.load(std::memory_order_relaxed) == 0u) continue;
        const auto basePage = regionIndex * RegionPages;
        for (std::size_t w = 0; w < RegionPages / 64; ++w) {
            auto bits = region->watched[w].load(std::memory_order_relaxed);
            while (bits != 0u) {
                const auto bitIndex = static_cast<unsigned>(std::countr_zero(bits));
                bits &= bits - 1u;
                const auto slot = w * 64u + bitIndex;
                if (frame <= region->watchedLastWrite[slot] + idleFrames) continue;
                const auto bit = std::uint64_t{1} << bitIndex;
                region->watched[w].fetch_and(~bit, std::memory_order_acq_rel);
                const auto prevWatched = region->watchedPages.fetch_sub(1, std::memory_order_acq_rel);
                totalWatchedPages.fetch_sub(1, std::memory_order_acq_rel);
                if (prevWatched == 1u) maybeClearRegionDirtyLocked(*region);
                appendChange(changes, basePage + slot, Protection::ReadOnly);
            }
        }
    }
    return changes;
}

}
