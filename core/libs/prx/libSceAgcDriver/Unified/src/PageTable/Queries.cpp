#include "prx/libSceAgcDriver/Unified/src/PageTable/Shared.hpp"

namespace AgcDriver::Unified {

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
    const auto end = endPage(address, bytes);
    for (auto page = firstPage(address); page < end;) {
        const auto* region = tracked(page);
        if (region == nullptr) return false;
        const auto slot = slotOf(page);
        const auto stop = slot + static_cast<std::size_t>(std::min<std::uint64_t>(end - page, RegionPages - slot));
        if (region->openingPages.load(std::memory_order_acquire) != 0u || region->faultedPages.load(std::memory_order_acquire) != 0u) {
            for (auto at = slot; at < stop;) {
                const auto span = std::min<std::size_t>(stop - at, 64u - at % 64u);
                const auto mask = (span == 64u ? ~std::uint64_t{0} : (std::uint64_t{1} << span) - 1u) << (at % 64u);
                if ((region->faulted[at / 64].load(std::memory_order_acquire) & mask) != 0u) return false;
                at += span;
            }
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

bool PageTable::RegisteredIn(std::uint64_t address, std::uint64_t bytes) const {
    const auto end = endPage(address, bytes);
    for (auto page = firstPage(address); page < end;) {
        const auto* region = tracked(page);
        if (region == nullptr) return false;
        const auto slot = slotOf(page);
        const auto stop = slot + static_cast<std::size_t>(std::min<std::uint64_t>(end - page, RegionPages - slot));
        for (auto at = slot; at < stop; ++at) {
            const auto state = region->states[at].load(std::memory_order_acquire);
            if (state != PageState::CpuClean && state != PageState::CpuDirty && state != PageState::GpuOwned) return false;
        }
        page += stop - slot;
    }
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
                                    if (const auto answered = dirtyBits & checkedBits & mask; answered != 0u) {
                                        maskedAny = true;
                                        if (sleeps) noteRead(region, word, answered);
                                    }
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

}
