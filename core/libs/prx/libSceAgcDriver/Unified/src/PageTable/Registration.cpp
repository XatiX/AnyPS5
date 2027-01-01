#include "prx/libSceAgcDriver/Unified/src/PageTable/Shared.hpp"

namespace AgcDriver::Unified {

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

std::vector<std::uint64_t> PageTable::BusyPages(bool onlyRead) const {
    std::lock_guard lock(mutex);
    std::vector<std::uint64_t> busy;
    for (const auto list : {std::span<const std::uint64_t>(dirty), std::span<const std::uint64_t>(parkedBusy), walkRest()}) {
        for (const auto page : list) {
            const auto* region = regionOf(page);
            if (region == nullptr) continue;
            const auto slot = slotOf(page);
            if (region->busyUntil[slot] == 0 || region->states[slot] != PageState::CpuDirty) continue;
            const auto word = slot / 64u;
            if (((region->shared[word].load(std::memory_order_acquire) >> (slot % 64u)) & 1u) != 0u) continue;
            if (onlyRead && (((region->readNow[word].load(std::memory_order_relaxed) | region->readBefore[word].load(std::memory_order_relaxed) | region->watchedReads[word].load(std::memory_order_acquire)) >> (slot % 64u)) & 1u) == 0u) continue;
            busy.push_back(page);
        }
    }
    sortPages(busy);
    return busy;
}

bool PageTable::BusyHashDue() const {
    std::lock_guard lock(mutex);
    return !framePaced || !busyHashedOnce || busyHashedEpoch != frameEpoch || (!walkRest().empty() && !walkLeavesBusy);
}

std::vector<ProtectionChange> PageTable::Unregister(std::uint64_t address, std::uint64_t size) {
    if (size == 0u) return {};
    std::lock_guard lock(mutex);
    std::vector<ProtectionChange> changes;
    const auto end = endPage(address, size);
    bool clearedGpuWritten = false;
    bool mutated = false;
    for (auto page = firstPage(address); page < end; ++page) {
        auto* region = regionOf(page, false);
        if (region == nullptr || (region->untrackedPages.load(std::memory_order_relaxed) == RegionPages && region->gpuWrittenPages.load(std::memory_order_relaxed) == 0u)) {
            page |= RegionPages - 1;
            continue;
        }
        const auto slot = slotOf(page);
        const auto word = slot / 64u;
        const auto bit = std::uint64_t{1} << (slot % 64u);
        const auto clearMask = ~bit;
        region->unchangedOpen[word].fetch_and(clearMask, std::memory_order_acq_rel);
        region->whole[word].fetch_and(clearMask, std::memory_order_acq_rel);
        region->shared[word].fetch_and(clearMask, std::memory_order_acq_rel);
        region->mirrorAhead[word].fetch_and(clearMask, std::memory_order_acq_rel);
        region->drawn[word].fetch_and(clearMask, std::memory_order_acq_rel);
        region->unproven[word].fetch_and(clearMask, std::memory_order_acq_rel);
        region->writeProof[word].fetch_and(clearMask, std::memory_order_acq_rel);
        if ((region->gpuWritten[word].fetch_and(clearMask, std::memory_order_acq_rel) & bit) != 0u) {
            region->gpuWrittenPages.fetch_sub(1, std::memory_order_release);
            clearedGpuWritten = true;
        }
        region->streak[slot] = 0u;
        const auto state = region->states[slot].load(std::memory_order_acquire);
        if (state == PageState::Untracked) continue;
        if (protectionOf(state) != Protection::ReadWrite) appendChange(changes, page, Protection::ReadWrite);
        unlist(page);
        setBusy(*region, slot, 0u);
        setState(page, PageState::Untracked);
        mutated = true;
    }
    if (clearedGpuWritten) gpuWrittenEpoch.fetch_add(1, std::memory_order_release);
    if (mutated) dirtyMutationEpoch.fetch_add(1, std::memory_order_release);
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
    const bool ages = frameEpoch % sleepRules.wokenFrames == 0u;
    for (const auto& [index, region] : regions) {
        if (settles) region->restless.fill(0u);
        if (ages) region->wokenBefore = std::exchange(region->wokenNow, {});
        for (std::size_t word = 0; word < region->readNow.size(); ++word) {
            region->readBefore[word].store(region->readNow[word].exchange(0u, std::memory_order_relaxed), std::memory_order_relaxed);
            region->askedBefore[word].store(region->askedNow[word].exchange(0u, std::memory_order_relaxed), std::memory_order_relaxed);
        }
    }
    const auto asleep = sleepingPages.load(std::memory_order_relaxed);
    poorRounds = asleep != 0u && asleep < sleepRules.worthwhilePages ? poorRounds + 1u : 0u;
    if (poorRounds < PoorSleepRounds) return;
    poorRounds = 0;
    endsSleep = true;
    restsUntil = frameEpoch + RestFrames;
}

}
