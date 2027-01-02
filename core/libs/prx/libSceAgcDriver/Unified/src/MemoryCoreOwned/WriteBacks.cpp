#include "prx/libSceAgcDriver/Unified/src/MemoryCoreOwned/Shared.hpp"

namespace AgcDriver::Unified {

void MemoryCore::unlinkWriteBackLru(std::uint32_t slot) noexcept {
    auto& node = writeBackLru[slot];
    if (node.prev != NoWriteBackSlot) writeBackLru[node.prev].next = node.next;
    else if (writeBackHead == slot) writeBackHead = node.next;
    if (node.next != NoWriteBackSlot) writeBackLru[node.next].prev = node.prev;
    else if (writeBackTail == slot) writeBackTail = node.prev;
    node.prev = NoWriteBackSlot;
    node.next = NoWriteBackSlot;
    node.page = 0u;
}

void MemoryCore::pushFrontWriteBackLru(std::uint32_t slot, std::uint64_t page) noexcept {
    auto& node = writeBackLru[slot];
    node.page = page;
    node.prev = NoWriteBackSlot;
    node.next = writeBackHead;
    if (writeBackHead != NoWriteBackSlot) writeBackLru[writeBackHead].prev = slot;
    else writeBackTail = slot;
    writeBackHead = slot;
}

void MemoryCore::touchWriteBackLru(std::uint32_t slot) noexcept {
    if (writeBackHead == slot) return;
    const auto page = writeBackLru[slot].page;
    unlinkWriteBackLru(slot);
    pushFrontWriteBackLru(slot, page);
}

void MemoryCore::SetWriteBackStaging(const std::byte* bytes, std::function<void()> invalidate) {
    MemoryCoreHold lock(mutex);
    writeBackBytes = bytes;
    writeBackInvalidate = std::move(invalidate);
    writeBacks.clear();
    writeBackLru.fill({});
    writeBackHead = NoWriteBackSlot;
    writeBackTail = NoWriteBackSlot;
    writeBackCount.store(0u, std::memory_order_release);
    freeWriteBackSlots.clear();
    freeWriteBackSlots.reserve(WriteBackSlots);
    for (std::uint32_t slot = WriteBackSlots; slot != 0; --slot) freeWriteBackSlots.push_back(slot - 1);
}

void MemoryCore::noteWriteBack(std::uint64_t page) {
    if (writeBackBytes == nullptr) return;
    if (const auto found = writeBacks.find(page); found != writeBacks.end()) {
        found->second.life = WriteBackLifetime;
        touchWriteBackLru(found->second.slot);
        return;
    }
    std::uint32_t slot = NoWriteBackSlot;
    if (!freeWriteBackSlots.empty()) {
        slot = freeWriteBackSlots.back();
        freeWriteBackSlots.pop_back();
    } else {
        auto* currentHost = host.load(std::memory_order_acquire);
        const auto completedSerial = currentHost != nullptr ? currentHost->Completed() : ~std::uint64_t{0};
        std::uint32_t cursor = writeBackTail;
        for (std::uint32_t steps = 0; cursor != NoWriteBackSlot && steps < 64u; ++steps) {
            const auto prevSlot = writeBackLru[cursor].prev;
            const auto victimPage = writeBackLru[cursor].page;
            const auto victim = writeBacks.find(victimPage);
            if (victim != writeBacks.end() && (victim->second.inFlightSerial == 0u || victim->second.inFlightSerial <= completedSerial)) {
                slot = cursor;
                unlinkWriteBackLru(cursor);
                writeBacks.erase(victim);
                break;
            }
            cursor = prevSlot;
        }
        if (slot == NoWriteBackSlot) return;
    }
    writeBacks.emplace(page, WriteBack{slot, WriteBackLifetime, 0});
    pushFrontWriteBackLru(slot, page);
    writeBackCount.store(writeBacks.size(), std::memory_order_release);
}

std::vector<MemoryCore::WriteBackCopy> MemoryCore::TakeWriteBacks(std::uint64_t serial) {
    std::vector<WriteBackCopy> copies;
    if (writeBackCount.load(std::memory_order_acquire) == 0u || lastGpuWriteSerial.load(std::memory_order_acquire) < serial) return copies;
    MemoryCoreHold lock(mutex);
    auto* currentHost = host.load(std::memory_order_acquire);
    const auto completedSerial = currentHost != nullptr ? currentHost->Completed() : ~std::uint64_t{0};
    const auto currentMapping = currentHost != nullptr ? currentHost->CurrentMapping() : MemoryHost::Mapping{};
    for (auto entry = writeBacks.begin(); entry != writeBacks.end();) {
        auto& back = entry->second;
        if (back.life == 0) {
            if (back.inFlightSerial != 0u && back.inFlightSerial > completedSerial) {
                ++entry;
                continue;
            }
            unlinkWriteBackLru(back.slot);
            freeWriteBackSlots.push_back(back.slot);
            entry = writeBacks.erase(entry);
            continue;
        }
        --back.life;
        if (written.Any(entry->first, PageBytes) && written.Pending(entry->first, PageBytes) == serial) {
            if (currentHost == nullptr) {
                back.serial = 0;
                ++entry;
                continue;
            }
            const bool sameMapping = back.source == currentHost && back.mapping == currentMapping && back.view != nullptr;
            if (!sameMapping) {
                back.source = currentHost;
                back.mapping = currentMapping;
                back.view = currentHost->View(entry->first, PageBytes);
            }
            if (back.view == nullptr) {
                back.serial = 0;
                ++entry;
                continue;
            }
            back.serial = serial;
            back.inFlightSerial = std::max(back.inFlightSerial, serial);
            back.snapshot = written.Capture(serial);
            copies.push_back({entry->first, back.slot});
        }
        ++entry;
    }
    writeBackCount.store(writeBacks.size(), std::memory_order_release);
    writeBackCopies.fetch_add(copies.size(), std::memory_order_relaxed);
    return copies;
}

MemoryCore::WriteBackTally MemoryCore::WriteBackCounts() {
    WriteBackTally tally;
    tally.copied = writeBackCopies.load(std::memory_order_relaxed);
    tally.landed = writeBackLanded.load(std::memory_order_relaxed);
    for (std::size_t index = 0; index < tally.missed.size(); ++index) tally.missed[index] = writeBackMisses[index].load(std::memory_order_relaxed);
    MemoryCoreHold lock(mutex);
    tally.slotsUsed = writeBacks.size();
    return tally;
}

void MemoryCore::DropWriteBack(std::uint64_t page, std::uint64_t serial) {
    MemoryCoreHold lock(mutex);
    if (const auto found = writeBacks.find(page); found != writeBacks.end() && found->second.serial == serial) found->second.serial = 0;
}

void MemoryCore::LandStagedPages(std::span<const std::uint64_t> stagedPages, std::uint64_t serial) {
    if (stagedPages.empty()) return;
    auto* current = host.load(std::memory_order_acquire);
    if (current == nullptr) return;
    const auto completed = current->Completed();
    if (completed < serial) return;
    std::vector<std::byte*> views(stagedPages.size(), nullptr);
    for (std::size_t index = 0; index < stagedPages.size(); ++index) {
        if (pages.StateOf(stagedPages[index]) == PageState::GpuOwned) views[index] = current->PatientView(stagedPages[index], PageBytes);
    }
    std::vector<ProtectionChange> stagedChanges;
    MemoryCoreHold lock(mutex);
    for (std::size_t index = 0; index < stagedPages.size(); ++index) {
        const auto page = stagedPages[index];
        if (pages.StateOf(page) != PageState::GpuOwned) continue;
        static_cast<void>(landStaged(page, completed, *current, false, false, {}, views[index], &stagedChanges));
    }
    applyStagedReclaimChanges(stagedChanges);
}

const std::byte* MemoryCore::stagedPage(std::uint64_t page, std::uint64_t completed) {
    const auto found = writeBacks.find(page);
    if (found == writeBacks.end()) {
        if (writeBackBytes != nullptr) writeBackMisses[0].fetch_add(1, std::memory_order_relaxed);
        return nullptr;
    }
    auto& back = found->second;
    if (back.source == nullptr || back.source != host.load(std::memory_order_acquire) || back.source->CurrentMapping() != back.mapping) return nullptr;
    const auto landsNewer = [&] {
        if (written.Pending(page, PageBytes) <= back.serial) return false;
        const auto pieces = written.In(page, PageBytes);
        return std::ranges::any_of(pieces, [&](const WrittenRange& piece) { return piece.serial > back.serial && piece.serial <= completed; });
    };
    const auto missed = back.serial == 0 ? 1 : back.serial > completed ? 2 : landsNewer() ? 3 : 0;
    if (missed != 0) {
        writeBackMisses[missed].fetch_add(1, std::memory_order_relaxed);
        return nullptr;
    }
    back.life = WriteBackLifetime;
    touchWriteBackLru(back.slot);
    if (writeBackInvalidate) writeBackInvalidate();
    if (back.source != host.load(std::memory_order_acquire) || back.source->View(page, PageBytes) != back.view || back.source->CurrentMapping() != back.mapping) {
        back.serial = 0;
        return nullptr;
    }
    return writeBackBytes + static_cast<std::size_t>(back.slot) * PageBytes;
}

void MemoryCore::applyStagedReclaimChanges(std::vector<ProtectionChange>& changes) {
    if (changes.empty()) return;
    std::erase_if(changes, [&](const ProtectionChange& change) {
        return change.protection == Protection::ReadOnly && change.size == PageBytes && pages.StateOf(change.address) != PageState::CpuClean;
    });
    if (changes.empty()) return;
    tryPromoteToWatch(changes);
    protector.Apply(changes);
    reopenRacedDirty(changes);
}

bool MemoryCore::landStaged(std::uint64_t page, std::uint64_t completed, MemoryHost& current, bool write, bool fromFault, std::span<const std::uint16_t> faultOffsets, std::byte* preResolvedView, std::vector<ProtectionChange>* deferredChanges) {
    if (written.Pending(page, PageBytes) > completed) return false;
    const auto* staged = stagedPage(page, completed);
    if (staged == nullptr) return false;
    auto& back = writeBacks.at(page);
    if (back.source != &current || (preResolvedView != nullptr && preResolvedView != back.view)) {
        back.serial = 0;
        return false;
    }
    auto* view = back.view;
    const auto stagedSerial = back.serial;
    const auto generation = GuestAllocations::GuestAllocationsGeneration_nid_postfix();
    Downgrades::WatchTouch("a GPU-owned page landing from its write-back", page, PageBytes);
    auto retirement = written.TakeForRead(page, PageBytes, back.snapshot);
    if (!retirement) return false;
    std::array<std::byte, PageBytes> viewCopy{};
    if (!tryCopyGuest(reinterpret_cast<std::uintptr_t>(view), viewCopy.data(), PageBytes)) {
        back.serial = 0;
        return false;
    }
    const bool unchanged = std::memcmp(viewCopy.data(), staged, PageBytes) == 0;
    if (!unchanged) {
        DwordMask faultMask{};
        const bool dwordsUnchanged = fromFault && !write && collectUnchangedFaultDwords(viewCopy.data(), staged, faultOffsets, faultMask);
        if (!fromFault) {
            if (const auto watched = watchedUnchangedDwords.find(page); watched != watchedUnchangedDwords.end() && watchedDwordsChanged(viewCopy.data(), staged, watched->second)) {
                if (pages.ClearUnchangedOpen(page, PageBytes)) unchangedOpenRevocations.fetch_add(1, std::memory_order_relaxed);
                watchedUnchangedDwords.erase(watched);
            }
        }
        landWholePageThrough(page, view, staged, stagedSerial, generation);
        if (dwordsUnchanged) {
            unchangedFaults.fetch_add(1, std::memory_order_relaxed);
            auto& streak = unchangedFaultStreak[page];
            ++streak;
            if (streak >= 2u) {
                pages.MarkUnchangedOpen(page);
                orDwordMask(watchedUnchangedDwords[page], faultMask);
                unchangedFaultStreak.erase(page);
                unchangedOpenPromotions.fetch_add(1, std::memory_order_relaxed);
            }
        } else if (fromFault) {
            unchangedFaultStreak.erase(page);
            watchedUnchangedDwords.erase(page);
        }
    } else {
        recordLandedPage(page, view, staged, stagedSerial, generation);
        if (fromFault) {
            unchangedFaults.fetch_add(1, std::memory_order_relaxed);
            if (!write) {
                auto& streak = unchangedFaultStreak[page];
                ++streak;
                if (streak >= 2u) {
                    pages.MarkUnchangedOpen(page);
                    DwordMask faultMask{};
                    if (collectUnchangedFaultDwords(viewCopy.data(), staged, faultOffsets, faultMask)) orDwordMask(watchedUnchangedDwords[page], faultMask);
                    unchangedFaultStreak.erase(page);
                    unchangedOpenPromotions.fetch_add(1, std::memory_order_relaxed);
                }
            }
        }
    }
    if (write) {
        if (isSharedPage(page)) {
            if (!unchanged) sharedImages()[page].assign(staged, staged + PageBytes);
            else sharedImages()[page].assign(viewCopy.begin(), viewCopy.end());
        }
    } else {
        sharedImages().erase(page);
    }
    if (write) {
        consumeEpoch.fetch_add(1, std::memory_order_release);
        writeFaultEpoch.fetch_add(1, std::memory_order_release);
    }
    auto changes = pages.Reclaim(page, PageBytes, write);
    retirement.unlock();
    if (!write && deferredChanges != nullptr) {
        deferredChanges->insert(deferredChanges->end(), changes.begin(), changes.end());
    } else {
        if (!write) tryPromoteToWatch(changes);
        protector.Apply(changes);
        if (!write) reopenRacedDirty(changes);
    }
    if (write) {
        consumeEpoch.fetch_add(1, std::memory_order_release);
        writeFaultEpoch.fetch_add(1, std::memory_order_release);
    }
    ownedLandedBytes.fetch_add(PageBytes, std::memory_order_relaxed);
    writeBackLanded.fetch_add(1, std::memory_order_relaxed);
    return true;
}

}
