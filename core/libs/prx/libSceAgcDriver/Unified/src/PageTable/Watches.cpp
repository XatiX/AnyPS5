#include "prx/libSceAgcDriver/Unified/src/PageTable/Shared.hpp"

namespace AgcDriver::Unified {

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
        if ((region->opening[slot / 64].load(std::memory_order_acquire) & bit) != 0u) continue;
        region->watchedLastWrite[slot] = frame;
        if ((region->watched[slot / 64].fetch_or(bit, std::memory_order_acq_rel) & bit) == 0u) {
            if (region->watchedPages.fetch_add(1, std::memory_order_acq_rel) == 0u) watchedRegions.push_back(page / RegionPages);
            markRegionDirty(region->regionIndex);
            totalWatchedPages.fetch_add(1, std::memory_order_acq_rel);
            anyMarked = true;
        }
        if ((region->opening[slot / 64].load(std::memory_order_acquire) & bit) != 0u) {
            if ((region->watched[slot / 64].fetch_and(~bit, std::memory_order_acq_rel) & bit) != 0u) {
                const auto prevWatched = region->watchedPages.fetch_sub(1, std::memory_order_acq_rel);
                totalWatchedPages.fetch_sub(1, std::memory_order_acq_rel);
                if (prevWatched == 1u) maybeClearRegionDirtyLocked(*region);
            }
            continue;
        }
        unlist(page);
        setBusy(*region, slot, 0u);
        forget(*region, slot);
        if (region->states[slot].load(std::memory_order_acquire) != PageState::CpuClean) setState(page, PageState::CpuClean);
        if ((region->opening[slot / 64].load(std::memory_order_acquire) & bit) == 0u && region->states[slot].load(std::memory_order_acquire) == PageState::CpuClean) {
            if ((region->faulted[slot / 64].fetch_and(~bit, std::memory_order_acq_rel) & bit) != 0u) {
                const auto prevFaulted = region->faultedPages.fetch_sub(1, std::memory_order_acq_rel);
                pendingFaults.fetch_sub(1, std::memory_order_acq_rel);
                if (prevFaulted == 1u) maybeClearRegionDirtyLocked(*region);
            }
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
                if ((region->watched[w].fetch_and(~bit, std::memory_order_acq_rel) & bit) != 0u) {
                    const auto prevWatched = region->watchedPages.fetch_sub(1, std::memory_order_acq_rel);
                    totalWatchedPages.fetch_sub(1, std::memory_order_acq_rel);
                    if (prevWatched == 1u) maybeClearRegionDirtyLocked(*region);
                    if (region->states[slot].load(std::memory_order_acquire) == PageState::CpuClean) {
                        appendChange(changes, basePage + slot, Protection::ReadOnly);
                    }
                }
            }
        }
    }
    return changes;
}

}
