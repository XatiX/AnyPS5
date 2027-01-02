#include "prx/libSceAgcDriver/Unified/src/PageTable/Shared.hpp"

namespace AgcDriver::Unified {

PageTable::Fate PageTable::fateOf(Region& region, std::uint64_t page, ConsumeSlice* slice) {
    const auto slot = slotOf(page);
    const auto bit = std::uint64_t{1} << (slot % 64);
    if (((region.gpuWritten[slot / 64].load(std::memory_order_acquire) | region.shared[slot / 64].load(std::memory_order_acquire) | region.unproven[slot / 64].load(std::memory_order_acquire) | region.drawn[slot / 64].load(std::memory_order_acquire)) & bit) != 0u) return Fate::Taken;
    const auto early = slice != nullptr && slice->early != nullptr ? slice->early->Of(page, slice->earlyAt) : EarlyCheck::Unknown;
    if (walkLeavesBusy && region.busyUntil[slot] > frameEpoch) {
        if (early != EarlyCheck::Unknown) return early == EarlyCheck::Changed ? Fate::Taken : Fate::LeftChecked;
        return mayLeave(region, slot) ? Fate::LeftForFrame : Fate::Taken;
    }
    const auto epoch = framePaced ? frameEpoch : consumeEpoch;
    if (early != EarlyCheck::Same || region.busyUntil[slot] <= epoch || epoch - region.lastConsume[slot] >= (framePaced && windowed ? HistoryFrames : QuietEpochs)) return Fate::Taken;
    return Fate::Unchanged;
}

bool PageTable::staysOpen(const Region& region, std::size_t slot) const {
    const auto bit = std::uint64_t{1} << (slot % 64);
    if (((region.mirrorAhead[slot / 64].load(std::memory_order_acquire) | region.drawn[slot / 64].load(std::memory_order_acquire)) & bit) != 0u) return false;
    return (framePaced ? frameEpoch : consumeEpoch) - region.lastConsume[slot] < (framePaced && windowed ? HistoryFrames : QuietEpochs);
}

void PageTable::arm(Region& region, std::uint64_t page, std::vector<ProtectionChange>& changes) {
    unlist(page);
    setBusy(region, slotOf(page), 0u);
    ++counts.rearmed;
    setState(page, PageState::CpuClean);
    appendChange(changes, page, Protection::ReadOnly);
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
        const bool leaves = written && framePaced && busyHashedOnce && busyHashedEpoch == frameEpoch && (rest.empty() || walkLeavesBusy);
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
                auto* region = regionOf(page, false);
                if (region == nullptr) return true;
                const auto slot = slotOf(page);
                const auto bit = std::uint64_t{1} << (slot % 64);
                if ((region->listed[slot / 64].load(std::memory_order_relaxed) & bit) == 0) return true;
                const bool pageGpuWritten = (region->gpuWritten[slot / 64].load(std::memory_order_acquire) & bit) != 0u;
                if (!pageGpuWritten && !drawnPage(*region, slot) && (region->unproven[slot / 64].load(std::memory_order_acquire) & bit) == 0 && region->states[slot] == PageState::CpuDirty && mayLeave(*region, slot)) return false;
                found.push_back(page);
                return true;
            });
        }
        if (written && std::exchange(endsSleep, false)) takeSleeping(found);
        sortPages(found);
        if (written) putToSleep(found);
        walkPages = std::move(found);
        walkNext = 0;
        walkLeavesBusy = leaves;
        walkFrame = frameEpoch;
        ++walkSerial;
        if (slice != nullptr) slice->walk = walkSerial;
    }
    const auto rest = walkRest();
    const bool sliced = slice != nullptr && slice->most != 0u;
    const auto mostLooks = sliced ? std::min(rest.size(), slice->most * LooksPerTaken) : rest.size();
    auto& fates = consumeFatesScratch;
    auto& taken = consumeTakenScratch;
    fates.clear();
    taken.clear();
    while (fates.size() < mostLooks && !(sliced && taken.size() == slice->most)) {
        const auto page = rest[fates.size()];
        auto* region = regionOf(page, false);
        const auto fate = region != nullptr ? fateOf(*region, page, slice) : Fate::Taken;
        if (region != nullptr && fate == Fate::Taken) taken.push_back(page);
        fates.push_back(fate);
    }
    const auto pages = rest.first(fates.size());
    walkNext += pages.size();
    if (slice != nullptr) slice->more = walkNext < walkPages.size();
    if (notice.takes != nullptr && !taken.empty()) notice.takes(notice.context, taken);
    std::vector<DirtyRange> ranges;
    for (std::size_t index = 0; index < pages.size(); ++index) {
        const auto page = pages[index];
        auto* region = regionOf(page, false);
        if (region == nullptr) continue;
        const auto slot = slotOf(page);
        const auto bit = std::uint64_t{1} << (slot % 64);
        if ((region->listed[slot / 64].load(std::memory_order_relaxed) & bit) == 0) continue;
        if (region->states[slot] != PageState::CpuDirty) {
            unlist(page);
            continue;
        }
        const bool shared = (region->shared[slot / 64].load(std::memory_order_acquire) & bit) != 0u;
        const bool pageGpuWritten = !shared && (region->gpuWritten[slot / 64].load(std::memory_order_acquire) & bit) != 0u;
        const bool closes = pageGpuWritten || drawnPage(*region, slot);
        const auto checkedEpoch = slice != nullptr ? slice->checkedEpoch : std::uint64_t{0};
        if (fates[index] == Fate::LeftForFrame || fates[index] == Fate::LeftChecked) {
            ++counts.busyLeftForFrame;
            parkedBusy.push_back(page);
            if (fates[index] == Fate::LeftChecked) markCollected(*region, slot, checkedEpoch);
            else markLeft(*region, slot);
            continue;
        }
        if (fates[index] == Fate::Unchanged) {
            ++counts.unchangedBusy;
            dirty.push_back(page);
            markCollected(*region, slot, checkedEpoch);
            continue;
        }
        if ((region->unproven[slot / 64].load(std::memory_order_acquire) & bit) != 0) {
            region->unproven[slot / 64].fetch_and(~bit, std::memory_order_acq_rel);
            std::uint64_t now = 0;
            const auto storedHash = region->openHash[slot].load(std::memory_order_acquire);
            if (hasher != nullptr && hasher(page, now) && now == storedHash) {
                unlist(page);
                ++counts.unprovenUnchanged;
                region->streak[slot] = std::uint8_t{0};
                setState(page, PageState::CpuClean);
                appendChange(changes, page, Protection::ReadOnly);
                rearmedUnproven.push_back({page, storedHash});
                continue;
            }
            ++counts.unprovenChanged;
        }
        if (!shared && region->busyUntil[slot] != 0 && written && !written(page, false)) {
            ++counts.unchangedBusy;
            const auto epoch = framePaced ? frameEpoch : consumeEpoch;
            if (!closes && region->busyUntil[slot] > epoch && epoch - region->lastConsume[slot] < (framePaced && windowed ? HistoryFrames : QuietEpochs)) {
                dirty.push_back(page);
                if (slice != nullptr && slice->lastUnreadable != nullptr && !*slice->lastUnreadable) markCollected(*region, slot, checkedEpoch);
                continue;
            }
            forget(*region, slot);
            arm(*region, page, changes);
            continue;
        }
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
        if (shared && busyUntil != 0) {
            if (staysOpen(*region, slot)) {
                ++counts.sharedKeptOpen;
                dirty.push_back(page);
                markCollected(*region, slot, checkedEpoch);
                continue;
            }
            forget(*region, slot);
            arm(*region, page, changes);
            continue;
        }
        const auto epoch = framePaced ? frameEpoch : consumeEpoch;
        const auto streak = noteWritten(*region, page, epoch);
        if (!closes && busyUntil > epoch) {
            dirty.push_back(page);
            markCollected(*region, slot, checkedEpoch);
            continue;
        }
        if (!closes && busyUntil == 0 && streak >= BusyAfterWrites && (!shared || staysOpen(*region, slot))) {
            setBusy(*region, slot, epoch + BusyConsumes);
            ++counts.keptBusy;
            if (written && !shared) static_cast<void>(written(page, true));
            dirty.push_back(page);
            if (shared || (slice != nullptr && slice->lastUnreadable != nullptr && !*slice->lastUnreadable)) markCollected(*region, slot, checkedEpoch);
            continue;
        }
        if (busyUntil != 0) forget(*region, slot);
        arm(*region, page, changes);
    }
    return ranges;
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
                        if (region->states[bitSlot] == PageState::CpuDirty && !writtenLater(*region, bitSlot, callbacks.busyFloor)) {
                            noteRead(*region, word, std::uint64_t{1} << bit);
                            if ((region->asleep[word].load(std::memory_order_relaxed) & (std::uint64_t{1} << bit)) != 0u) {
                                wake(*region, regionBase + bitSlot);
                                if (!wokenAhead) noteWoken(*region, word, std::uint64_t{1} << bit);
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
            if (hasher != nullptr && hasher(page, now) && now == region->openHash[slot].load(std::memory_order_acquire)) {
                if (skipEpoch != 0u) markBusyChecked(*region, slot, skipEpoch, busyFloor);
                continue;
            }
        }
        const bool shared = (region->shared[slot / 64].load(std::memory_order_acquire) & bit) != 0u;
        const bool pageGpuWritten = !shared && (region->gpuWritten[slot / 64].load(std::memory_order_acquire) & bit) != 0u;
        const bool closes = pageGpuWritten || drawnPage(*region, slot);
        if (region->busyUntil[slot] != 0) {
            if (!shared && callbacks.written != nullptr && !callbacks.written(callbacks.context, page, false, idx)) {
                const bool unreadable = callbacks.lastUnreadable != nullptr && *callbacks.lastUnreadable;
                if (closes && !unreadable) {
                    forget(*region, slot);
                    arm(*region, page, changes);
                    if (callbacks.unchanged != nullptr) callbacks.unchanged->push_back(page);
                    continue;
                }
                if (skipEpoch != 0u && !wasUnproven && !unreadable) markBusyChecked(*region, slot, skipEpoch, busyFloor);
                continue;
            }
            if (closes) {
                forget(*region, slot);
                arm(*region, page, changes);
            } else {
                if (skipEpoch != 0u) {
                    if (callbacks.busyFloor != 0u) markBusyChecked(*region, slot, skipEpoch, busyFloor);
                    else markBusyChanged(*region, slot, skipEpoch, busyFloor);
                }
                if (!shared) region->lastConsume[slot] = epoch;
            }
            if (!ranges.empty() && ranges.back().address + ranges.back().size == address) ranges.back().size += PageBytes;
            else ranges.push_back({address, PageBytes});
            continue;
        }
        const auto streak = noteWritten(*region, page, epoch);
        if (!closes && framePaced && streak >= BusyAfterWrites && (!shared || staysOpen(*region, slot))) {
            setBusy(*region, slot, epoch + BusyConsumes);
            region->unproven[slot / 64].fetch_and(~bit, std::memory_order_acq_rel);
            ++counts.keptBusy;
            ++counts.rangedBusy;
            if (callbacks.written != nullptr && !shared) static_cast<void>(callbacks.written(callbacks.context, page, true, idx));
            if (!ranges.empty() && ranges.back().address + ranges.back().size == address) ranges.back().size += PageBytes;
            else ranges.push_back({address, PageBytes});
            continue;
        }
        unlist(page);
        region->unproven[slot / 64].fetch_and(~bit, std::memory_order_acq_rel);
        setState(page, PageState::CpuClean);
        appendChange(changes, page, Protection::ReadOnly);
        if (!ranges.empty() && ranges.back().address + ranges.back().size == address) ranges.back().size += PageBytes;
        else ranges.push_back({address, PageBytes});
    }
    return ranges;
}

}
