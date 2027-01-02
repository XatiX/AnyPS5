#include "prx/libSceAgcDriver/Unified/src/MemoryCoreOwned/Shared.hpp"

namespace AgcDriver::Unified {

MemoryCore::AheadPages MemoryCore::TakeLandAheadPages() {
    auto* current = host.load(std::memory_order_acquire);
    if (current == nullptr || hotCount.load(std::memory_order_acquire) == 0u || written.Empty()) return {};
    const auto completed = current->Completed();
    std::vector<std::uint64_t> due;
    {
        MemoryCoreHold lock(mutex);
        std::erase_if(hot, [](const Hot& entry) { return entry.life == 0; });
        hotCount.store(hot.size(), std::memory_order_release);
        for (auto& entry : hot) {
            --entry.life;
            if (pages.StateOf(entry.page) == PageState::GpuOwned && written.Any(entry.page, PageBytes) && written.Pending(entry.page, PageBytes) <= completed) due.push_back(entry.page);
        }
    }
    const auto mapping = current->CurrentMapping();
    std::sort(due.begin(), due.end());
    due.erase(std::unique(due.begin(), due.end()), due.end());
    return {std::move(due), written.Capture(completed), mapping};
}

bool MemoryCore::HasHotPages() const noexcept {
    return hotCount.load(std::memory_order_acquire) != 0u || (ReadbackAhead::Enabled() && ReadbackAhead::HasLearnedBlocks());
}

MemoryCore::AheadPages MemoryCore::TakeHotPagesForBatch(std::uint64_t batchSerial) {
    auto* current = host.load(std::memory_order_acquire);
    if (current == nullptr || !HasHotPages() || written.Empty()) return {};
    const auto limit = batchSerial;
    std::vector<ReadbackAhead::LearnedBlock> aheadBlocks;
    if (ReadbackAhead::Enabled() && ReadbackAhead::HasLearnedBlocks()) ReadbackAhead::CopyLearnedBlocks(aheadBlocks);
    std::vector<std::uint64_t> due;
    constexpr std::size_t MaxBatchHotPages = 1024u;
    {
        MemoryCoreHold lock(mutex);
        std::erase_if(hot, [](const Hot& entry) { return entry.life == 0; });
        hotCount.store(hot.size(), std::memory_order_release);
        for (auto& entry : hot) {
            --entry.life;
            if (due.size() < MaxBatchHotPages && pages.StateOf(entry.page) == PageState::GpuOwned && written.Any(entry.page, PageBytes) && written.Pending(entry.page, PageBytes) <= limit) due.push_back(entry.page);
        }
        for (const auto& block : aheadBlocks) {
            if (due.size() >= MaxBatchHotPages) break;
            const auto first = pageOf(block.block);
            std::uint16_t mask = block.pageMask;
            while (mask != 0u && due.size() < MaxBatchHotPages) {
                const auto bit = static_cast<std::uint64_t>(std::countr_zero(mask));
                mask = static_cast<std::uint16_t>(mask & (mask - 1u));
                const auto page = first + bit * PageBytes;
                if (pages.StateOf(page) != PageState::GpuOwned || !written.Any(page, PageBytes) || written.Pending(page, PageBytes) > limit) continue;
                due.push_back(page);
            }
        }
    }
    const auto mapping = current->CurrentMapping();
    std::sort(due.begin(), due.end());
    due.erase(std::unique(due.begin(), due.end()), due.end());
    return {std::move(due), written.Capture(limit), mapping};
}

void MemoryCore::ApplyLandAhead(const AheadPages& due, std::span<const MirrorPiece> pieces) {
    applyLandAhead(due.pages, pieces, due.snapshot, due.mapping);
}

void MemoryCore::applyLandAhead(std::span<const std::uint64_t> due, std::span<const MirrorPiece> pieces, GpuWritten::Snapshot snapshot, std::pair<std::uint64_t, std::uint64_t> mapping) {
    if (due.empty() || pieces.empty()) return;
    auto* current = host.load(std::memory_order_acquire);
    if (current == nullptr) return;
    if (mapping.first == 0u && mapping.second == 0u) mapping = current->CurrentMapping();
    std::vector<std::byte*> views(due.size(), nullptr);
    for (std::size_t index = 0; index < due.size(); ++index) {
        if (pages.StateOf(due[index]) == PageState::GpuOwned) views[index] = current->PatientView(due[index], PageBytes);
    }
    std::vector<std::uint64_t> landedBlocks;
    std::uint64_t landedBytes = 0;
    {
        MemoryCoreHold lock(mutex);
        if (current != host.load(std::memory_order_acquire)) return;
        const auto generation = GuestAllocations::GuestAllocationsGeneration_nid_postfix();
        const auto nowMapping = current->CurrentMapping();
        snapshot.completed = std::min(snapshot.completed, current->Completed());
        std::vector<ProtectionChange> changes;
        for (std::size_t index = 0; index < due.size(); ++index) {
            const auto page = due[index];
            if (pages.StateOf(page) != PageState::GpuOwned) continue;
            const bool mappingValid = nowMapping == mapping || (nowMapping.second == mapping.second && GuestAllocations::GuestAllocationsMappingUnchanged_nid_no_patch(page, PageBytes, mapping.first, nowMapping.first));
            if (!mappingValid) continue;
            const MirrorPiece* found = nullptr;
            for (const auto& piece : pieces) {
                if (piece.address <= page && piece.address + piece.bytes.size() >= page + PageBytes) {
                    found = &piece;
                    break;
                }
            }
            if (found == nullptr) continue;
            auto* view = views[index] != nullptr ? views[index] : current->View(page, PageBytes);
            if (view == nullptr) continue;
            Downgrades::WatchTouch("a GPU-owned page landing ahead", page, PageBytes);
            auto retirement = written.TakeForRead(page, PageBytes, snapshot);
            if (!retirement) continue;
            const auto* src = found->bytes.data() + (page - found->address);
            if (const auto watched = watchedUnchangedDwords.find(page); watched != watchedUnchangedDwords.end() && watchedDwordsChanged(view, src, watched->second)) {
                if (pages.ClearUnchangedOpen(page, PageBytes)) unchangedOpenRevocations.fetch_add(1, std::memory_order_relaxed);
                watchedUnchangedDwords.erase(watched);
            }
            landWholePageThrough(page, view, src, snapshot.completed, generation);
            sharedImages().erase(page);
            const auto reclaimed = pages.Reclaim(page, PageBytes, false);
            retirement.unlock();
            changes.insert(changes.end(), reclaimed.begin(), reclaimed.end());
            if (!reclaimed.empty()) {
                landedBlocks.push_back(ReadbackAhead::BlockOf(page));
                landedBytes += PageBytes;
            }
            ownedLandedBytes.fetch_add(PageBytes, std::memory_order_relaxed);
            hotLandedPages.fetch_add(1, std::memory_order_relaxed);
        }
        tryPromoteToWatch(changes);
        protector.Apply(changes);
    }
    if (!landedBlocks.empty() && ReadbackAhead::Enabled()) {
        std::sort(landedBlocks.begin(), landedBlocks.end());
        landedBlocks.erase(std::unique(landedBlocks.begin(), landedBlocks.end()), landedBlocks.end());
        ReadbackAhead::NoteInlineLanded(landedBlocks, landedBytes);
    }
}

MemoryCore::BlockLanding MemoryCore::LandAheadBlocks(std::span<const std::uint64_t> blocks, std::uint64_t blockBytes, std::uint64_t budgetBytes) {
    BlockLanding landing;
    auto* current = host.load(std::memory_order_acquire);
    if (current == nullptr || blocks.empty() || blockBytes < PageBytes) return landing;
    const auto completed = current->Completed();
    std::vector<std::uint64_t> due;
    {
        MemoryCoreHold lock(mutex);
        for (const auto block : blocks) {
            if ((due.size() + 1u) * PageBytes > budgetBytes) {
                ++landing.overBudget;
                continue;
            }
            const auto first = pageOf(block);
            for (auto page = first; page < first + blockBytes && (due.size() + 1u) * PageBytes <= budgetBytes; page += PageBytes) {
                if (pages.StateOf(page) != PageState::GpuOwned || !written.Any(page, PageBytes) || written.Pending(page, PageBytes) > completed) continue;
                due.push_back(page);
            }
        }
    }
    if (due.empty()) return landing;
    std::ranges::sort(due);
    due.erase(std::unique(due.begin(), due.end()), due.end());
    constexpr std::uint64_t RunPages = 256;
    std::vector<DirtyRange> ranges;
    for (const auto page : due) {
        if (!ranges.empty() && ranges.back().address + ranges.back().size == page && ranges.back().size < RunPages * PageBytes) ranges.back().size += PageBytes;
        else ranges.push_back({page, PageBytes});
    }
    std::vector<std::byte> mirror(due.size() * PageBytes);
    const auto mapping = current->CurrentMapping();
    const auto readStarted = std::chrono::steady_clock::now();
    const auto snapshot = written.Capture(completed);
    const bool read = current->ReadMirrorRanges(ranges, mirror);
    ThreadReadBackNanoseconds() += static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - readStarted).count());
    if (!read) return landing;
    std::vector<std::byte*> views(due.size(), nullptr);
    std::size_t viewIndex = 0;
    for (const auto& range : ranges) {
        for (auto page = range.address; page < range.address + range.size; page += PageBytes, ++viewIndex) {
            if (pages.StateOf(page) == PageState::GpuOwned) views[viewIndex] = current->PatientView(page, PageBytes);
        }
    }
    MemoryCoreHold lock(mutex);
    if (current != host.load(std::memory_order_acquire)) return landing;
    const auto generation = GuestAllocations::GuestAllocationsGeneration_nid_postfix();
    const auto nowMapping = current->CurrentMapping();
    struct ReclaimedPage {
        std::uint64_t page = 0;
        std::vector<ProtectionChange> changes;
    };
    std::vector<ReclaimedPage> landed;
    std::size_t offset = 0;
    viewIndex = 0;
    for (const auto& range : ranges) {
        for (auto page = range.address; page < range.address + range.size; page += PageBytes, offset += PageBytes, ++viewIndex) {
            if (pages.StateOf(page) != PageState::GpuOwned) continue;
            const bool mappingValid = nowMapping == mapping || (nowMapping.second == mapping.second && GuestAllocations::GuestAllocationsMappingUnchanged_nid_no_patch(page, PageBytes, mapping.first, nowMapping.first));
            if (!mappingValid) continue;
            auto* view = views[viewIndex] != nullptr ? views[viewIndex] : current->View(page, PageBytes);
            if (view == nullptr) continue;
            Downgrades::WatchTouch("a GPU-owned page landing ahead of its fence", page, PageBytes);
            auto retirement = written.TakeForRead(page, PageBytes, snapshot);
            if (!retirement) continue;
            const auto* mirrorPage = mirror.data() + offset;
            landWholePageThrough(page, view, mirrorPage, snapshot.completed, generation);
            sharedImages().erase(page);
            auto reclaimed = pages.Reclaim(page, PageBytes, false);
            retirement.unlock();
            landed.push_back({page, std::move(reclaimed)});
        }
    }
    std::atomic_thread_fence(std::memory_order_seq_cst);
    std::vector<ProtectionChange> changes;
    for (auto& entry : landed) {
        if (written.Pending(entry.page, PageBytes) <= completed) {
            const auto block = entry.page & ~(blockBytes - 1u);
            if (landing.blocks.empty() || landing.blocks.back() != block) landing.blocks.push_back(block);
            landing.bytes += PageBytes;
            changes.insert(changes.end(), entry.changes.begin(), entry.changes.end());
            continue;
        }
        if (pages.UnchangedOpenIn(entry.page, PageBytes)) {
            changes.insert(changes.end(), entry.changes.begin(), entry.changes.end());
            continue;
        }
        static_cast<void>(pages.MarkGpuOwned(entry.page, PageBytes));
        ++landing.reowned;
    }
    if (!changes.empty()) {
        tryPromoteToWatch(changes);
        protector.Apply(changes);
    }
    ownedLandedBytes.fetch_add(landing.bytes, std::memory_order_relaxed);
    aheadLandedPages.fetch_add(landing.bytes / PageBytes, std::memory_order_relaxed);
    aheadReowned.fetch_add(landing.reowned, std::memory_order_relaxed);
    return landing;
}

void MemoryCore::LandAhead() {
    auto* current = host.load(std::memory_order_acquire);
    if (current == nullptr) return;
    const auto ahead = TakeLandAheadPages();
    if (ahead.pages.empty()) return;
    std::vector<std::uint64_t> due;
    std::vector<std::uint64_t> stagedBlocks;
    std::uint64_t stagedBytes = 0;
    if (writeBackCount.load(std::memory_order_acquire) != 0u) {
        due.reserve(ahead.pages.size());
        const auto completed = current->Completed();
        std::vector<ProtectionChange> stagedChanges;
        MemoryCoreHold lock(mutex);
        for (const auto page : ahead.pages) {
            if (pages.StateOf(page) != PageState::GpuOwned) continue;
            if (landStaged(page, completed, *current, false, false, {}, nullptr, &stagedChanges)) {
                hotLandedPages.fetch_add(1, std::memory_order_relaxed);
                stagedBlocks.push_back(ReadbackAhead::BlockOf(page));
                stagedBytes += PageBytes;
                continue;
            }
            due.push_back(page);
        }
        applyStagedReclaimChanges(stagedChanges);
    } else {
        due = ahead.pages;
    }
    if (!stagedBlocks.empty() && ReadbackAhead::Enabled()) {
        std::sort(stagedBlocks.begin(), stagedBlocks.end());
        stagedBlocks.erase(std::unique(stagedBlocks.begin(), stagedBlocks.end()), stagedBlocks.end());
        ReadbackAhead::NoteInlineLanded(stagedBlocks, stagedBytes);
    }
    if (due.empty()) return;
    constexpr std::size_t FlushRunPages = 256;
    std::vector<std::byte> mirror;
    for (std::size_t first = 0; first < due.size();) {
        const auto chunkLimit = std::min(due.size(), first + FlushRunPages);
        std::vector<DirtyRange> ranges;
        const auto chunkStart = first;
        while (first < chunkLimit) {
            auto last = first + 1;
            while (last < chunkLimit && due[last] == due[last - 1] + PageBytes) ++last;
            ranges.push_back({due[first], (last - first) * PageBytes});
            first = last;
        }
        const auto chunkCount = first - chunkStart;
        mirror.resize(chunkCount * PageBytes);
        if (ranges.size() == 1u) {
            if (current->ReadMirror(ranges.front().address, mirror)) {
                const std::array piece{MirrorPiece{ranges.front().address, mirror}};
                applyLandAhead(std::span<const std::uint64_t>(due.data() + chunkStart, chunkCount), piece, ahead.snapshot, ahead.mapping);
            }
        } else if (current->ReadMirrorRanges(ranges, mirror)) {
            std::vector<MirrorPiece> pieces;
            pieces.reserve(ranges.size());
            std::size_t offset = 0;
            for (const auto& range : ranges) {
                pieces.push_back({range.address, std::span<const std::byte>(mirror.data() + offset, static_cast<std::size_t>(range.size))});
                offset += static_cast<std::size_t>(range.size);
            }
            applyLandAhead(std::span<const std::uint64_t>(due.data() + chunkStart, chunkCount), pieces, ahead.snapshot, ahead.mapping);
        } else {
            for (const auto& range : ranges) {
                mirror.resize(static_cast<std::size_t>(range.size));
                if (!current->ReadMirror(range.address, mirror)) continue;
                std::vector<std::uint64_t> subDue;
                for (auto p = range.address; p < range.address + range.size; p += PageBytes) subDue.push_back(p);
                const std::array piece{MirrorPiece{range.address, mirror}};
                applyLandAhead(subDue, piece, ahead.snapshot, ahead.mapping);
            }
        }
    }
}

void MemoryCore::LandOpened() {
    auto* current = host.load(std::memory_order_acquire);
    if (current == nullptr || activePreImages.load(std::memory_order_acquire) == 0u || written.Empty()) return;
    const auto completed = current->Completed();
    std::vector<OpenCandidate> due;
    {
        MemoryCoreHold lock(mutex);
        for (auto it = preImages.begin(); it != preImages.end();) {
            const auto page = it->first;
            if (!written.Any(page, PageBytes)) {
                it = preImages.erase(it);
                continue;
            }
            const auto pieces = written.In(page, PageBytes);
            if (std::ranges::any_of(pieces, [&](const WrittenRange& piece) { return piece.serial <= completed; })) {
                due.push_back({page, page, page + PageBytes});
            }
            ++it;
        }
        activePreImages.store(preImages.size(), std::memory_order_release);
    }
    if (due.empty()) return;
    std::ranges::sort(due, {}, &OpenCandidate::page);
    std::uint64_t ignoredPending = 0;
    static_cast<void>(landOpenBatch(*current, due, completed, due.size() <= WriteBackNotePages, ignoredPending));
}

std::vector<DirtyRange> MemoryCore::WithoutGpuWritten(std::span<const DirtyRange> ranges) const {
    if (ranges.empty()) return {};
    std::shared_lock storedLock(storedMutex);
    const bool noStored = storedBefore.empty();
    const bool noWritten = written.Empty();
    if (noStored && noWritten) return {ranges.begin(), ranges.end()};
    std::vector<DirtyRange> kept;
    kept.reserve(ranges.size());
    std::size_t single = 0;
    const auto anyStoredIn = [&](std::uint64_t first, std::uint64_t last) {
        if (noStored) return false;
        const auto it = storedBefore.lower_bound(first >= 64u ? first - 64u : 0u);
        return it != storedBefore.end() && it->first < last;
    };
    std::vector<std::byte> current;
    for (std::size_t index = 0; index < ranges.size(); ++index) {
        if (index >= single) {
            const auto runs = ranges.subspan(index, SamePageRuns(ranges.subspan(index)));
            const auto first = runs.front().address;
            const auto last = runs.back().address + runs.back().size;
            if (runs.size() > 1u && (noWritten || !written.Any(first, last - first)) && !anyStoredIn(first, last)) {
                kept.insert(kept.end(), runs.begin(), runs.end());
                index += runs.size() - 1u;
                continue;
            }
            single = index + runs.size();
        }
        const auto& range = ranges[index];
        auto cursor = range.address;
        const auto end = range.address + range.size;
        if (!noWritten && written.Any(range.address, range.size)) {
            for (const auto& piece : written.In(range.address, range.size)) {
                if (piece.begin > cursor) kept.push_back({cursor, piece.begin - cursor});
                cursor = std::max(cursor, piece.end);
            }
        }
        if (cursor < end) kept.push_back({cursor, end - cursor});
        if (noStored) continue;
        auto it = storedBefore.lower_bound(range.address >= 64u ? range.address - 64u : 0u);
        for (; it != storedBefore.end() && it->first < end; ++it) {
            const auto from = it->first;
            const auto to = from + it->second.bytes.size();
            if (to <= range.address || !Protector::Readable(from) || !Protector::Readable(to - 1u)) continue;
            current.resize(it->second.bytes.size());
            if (!tryCopyGuest(from, current.data(), current.size())) continue;
            if (std::memcmp(current.data(), it->second.bytes.data(), current.size()) == 0) continue;
            const auto begin = std::max(from, range.address);
            const auto stop = std::min(to, end);
            if (begin < stop) kept.push_back({begin, stop - begin});
        }
    }
    return kept;
}

}
