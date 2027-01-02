#include "prx/libSceAgcDriver/Unified/src/PageTable/Shared.hpp"

namespace AgcDriver::Unified {

void PageTable::drainFaults() {
    if (pendingFaults.load(std::memory_order_acquire) == 0) return;
    const auto drain = [&](std::uint64_t index, Region& region) {
        if (!region.hasFaults.load(std::memory_order_acquire) || !region.hasFaults.exchange(false, std::memory_order_acq_rel)) return;
        for (std::size_t word = 0; word < region.faulted.size(); ++word) {
            auto bits = region.faulted[word].load(std::memory_order_acquire);
            while (bits != 0) {
                const auto slot = word * 64 + static_cast<std::size_t>(std::countr_zero(bits));
                bits &= bits - 1;
                settle(region, index * RegionPages + slot, true);
            }
        }
    };
    static_cast<void>(forEachDirtyRegion(0u, LeafCount * LeafRegions, [&](std::uint64_t index, const Region& region) {
        drain(index, const_cast<Region&>(region));
        return false;
    }));
    for (const auto& [index, region] : farRegions) drain(index, *region);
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
    if ((region->opening[slot / 64].load(std::memory_order_acquire) >> (slot % 64) & 1u) == 0u) return false;
    return openingEnds(*region, slot, std::chrono::steady_clock::now() + OpeningPatience) && region->states[slot].load(std::memory_order_acquire) == PageState::CpuDirty;
}

bool PageTable::openingEnds(const Region& region, std::size_t slot, std::chrono::steady_clock::time_point latest) {
    for (std::uint32_t spin = 1; (region.opening[slot / 64].load(std::memory_order_acquire) >> (slot % 64) & 1u) != 0u; ++spin) {
        if (spin % 64u != 0u) Waits::Pause();
        else if (std::chrono::steady_clock::now() >= latest) return false;
        else std::this_thread::yield();
    }
    return true;
}

void PageTable::AwaitOpenings(std::uint64_t address, std::uint64_t size) const {
    if (size == 0u || !HasOpeningFaults()) return;
    const auto latest = std::chrono::steady_clock::now() + OpeningPatience;
    const auto end = endPage(address, size);
    for (auto page = firstPage(address); page < end; ++page) {
        const auto* region = tracked(page);
        if (region != nullptr && !openingEnds(*region, slotOf(page), latest)) return;
    }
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
    if (test(region->whole, slot) && !test(region->drawn, slot)) {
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
    const auto epochBefore = dirtyMutationEpoch.load(std::memory_order_acquire);
    if (region->states[slot].load(std::memory_order_acquire) != PageState::CpuClean) return;
    region->openHash[slot].store(hash, std::memory_order_release);
    region->hashed[slot / 64].fetch_or(bit, std::memory_order_acq_rel);
    if (region->states[slot].load(std::memory_order_acquire) != PageState::CpuClean || dirtyMutationEpoch.load(std::memory_order_acquire) != epochBefore) {
        region->hashed[slot / 64].fetch_and(~bit, std::memory_order_acq_rel);
    }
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

bool PageTable::MarkDrawn(std::uint64_t address, std::uint64_t size) {
    if (size == 0) return false;
    std::lock_guard lock(mutex);
    bool added = false;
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
            added = (region->drawn[at / 64].fetch_or(mask, std::memory_order_acq_rel) & mask) != mask || added;
            at += span;
        }
    }
    return added;
}

void PageTable::ClearDrawn(std::uint64_t address, std::uint64_t size) {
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
            region->drawn[at / 64].fetch_and(~mask, std::memory_order_acq_rel);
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

}
