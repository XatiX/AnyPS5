#include "prx/libSceAgcDriver/Unified/src/ResidencyService/Shared.hpp"

namespace AgcDriver::Unified {

void ResidencyService::Add(std::uint64_t address, std::uint64_t size) {
    if (size == 0) return;
    std::lock_guard lock(mutex);
    if (ledger) ledger->Add(address, size);
    else if (!refused.load(std::memory_order_relaxed)) queued.emplace_back(address, size);
}

void ResidencyService::prepareServedLocked(std::span<const DirtyRange> ranges, std::uint64_t now) {
    std::uint64_t preparedPage = ~std::uint64_t{0};
    std::uint64_t preparedEnd = 0;
    renewMappedPagesLocked();
    auto next = served.end();
    for (const auto& range : ranges) {
        if (range.address / PageBytes == preparedPage && range.address + range.size <= preparedEnd) continue;
        if (range.size != 0u && mappedPages.Holds(range.address, range.size)) continue;
        const bool follows = next != served.begin() && (next == served.end() || range.address < next->first) && range.address >= std::prev(next)->first;
        if (!follows) next = served.upper_bound(range.address);
        if (next == served.begin()) continue;
        const auto it = std::prev(next);
        if (range.address >= it->second) continue;
        const auto bytes = std::min(range.size, it->second - range.address);
        if (!uploads->Prepare(range.address, bytes, now)) continue;
        const auto resident = ledger->Translate(range.address, std::min(PageBytes - range.address % PageBytes, it->second - range.address));
        if (!resident) continue;
        preparedPage = range.address / PageBytes;
        preparedEnd = range.address + resident->bytes;
        static_cast<void>(learnMappedLocked(range.address));
    }
}

void ResidencyService::NoteDirty(std::span<const DirtyRange> ranges) {
    if (!Attached() || ranges.empty()) return;
    if (Downgrades::Watching()) {
        for (const auto& range : ranges) Downgrades::WatchTouch("any range queued for upload", range.address, range.size);
    }
    BindLock lock(*this, BindLock::Work::Prepare);
    if (!Attached()) return;
    const MemoryCore::OpensOwnedReads opens;
    uploads->NoteDirty(ranges);
    if (served.empty() || bindBlocked.load(std::memory_order_acquire)) {
        refreshPendingLocked();
        return;
    }
    const auto now = frame.load(std::memory_order_relaxed);
    prepareServedLocked(ranges, now);
    refreshPendingLocked();
}

void ResidencyService::NoteDirtyUnlessWrittenAfter(std::span<const DirtyRange> ranges, std::uint64_t writtenSeq) {
    if (!Attached() || ranges.empty()) return;
    if (Downgrades::Watching()) {
        for (const auto& range : ranges) Downgrades::WatchTouch("any range queued for upload", range.address, range.size);
    }
    BindLock lock(*this, BindLock::Work::Prepare);
    if (!Attached()) return;
    const MemoryCore::OpensOwnedReads opens;
    uploads->NoteDirtyUnlessWrittenAfter(ranges, writtenSeq);
    if (served.empty() || bindBlocked.load(std::memory_order_acquire)) {
        refreshPendingLocked();
        return;
    }
    const auto now = frame.load(std::memory_order_relaxed);
    prepareServedLocked(ranges, now);
    refreshPendingLocked();
}

std::optional<DeviceSpan> ResidencyService::Serve(std::uint64_t address, std::uint64_t size, std::span<const std::pair<std::uint64_t, std::uint64_t>> committed, std::uint64_t owner, std::uint64_t ownerSize) {
    if (!Attached() || size == 0) return std::nullopt;
    BindLock lock(*this, BindLock::Work::Prepare);
    if (!Attached()) return std::nullopt;
    if (bindBlocked.load(std::memory_order_acquire)) return std::nullopt;
    struct PendingSync {
        ResidencyService& service;
        ~PendingSync() { service.refreshPendingLocked(); }
    } sync{*this};
    const MemoryCore::OpensOwnedReads opens;
    const auto end = address + size;
    NoteUse(address, size);
    if (!ledger->Owns(address, size)) {
        if (ownerSize != 0 && owner <= address && end - owner <= ownerSize) {
            ledger->RemoveUnboundInside(owner, ownerSize);
            if (ledger->Add(owner, ownerSize)) ++ownerRanges;
        }
        if (!claim(address, size, ownerSize != 0 ? "owned" : "mirror")) {
            ++serveRefusals;
            noteRefusal("the ledger takes no range there", address, size);
            return std::nullopt;
        }
    }
    if (auto [at, added] = served.try_emplace(address, end); !added) at->second = std::max(at->second, end);
    if (Residency::ImageBinds::Active()) {
        if (auto [at, added] = imageServed.try_emplace(address, end); !added) at->second = std::max(at->second, end);
    }
    const auto now = frame.load(std::memory_order_relaxed);
    ledger->Touch(address, now);
    for (const auto& [from, to] : committed) {
        const auto first = std::max(from, address);
        const auto last = std::min(to, end);
        if (first < last && !uploads->Prepare(first, last - first, now, true)) {
            ++serveRefusals;
            noteRefusal("a committed part could not be made resident", first, last - first);
            return std::nullopt;
        }
    }
    if (auto whole = ledger->Translate(address, size)) return whole;
    auto base = ledger->Base(address);
    if (base) base->bytes = std::min(base->bytes, size);
    return base;
}

bool ResidencyService::ServeFaultPage(std::uint64_t page, std::uint64_t allocation, std::uint64_t allocationBytes, std::span<const std::pair<std::uint64_t, std::uint64_t>> committed) {
    if (!Attached()) return false;
    BindLock lock(*this, BindLock::Work::Prepare);
    if (!Attached()) return false;
    if (bindBlocked.load(std::memory_order_acquire)) return false;
    struct PendingSync {
        ResidencyService& service;
        ~PendingSync() { service.refreshPendingLocked(); }
    } sync{*this};
    const MemoryCore::OpensOwnedReads opens;
    const auto end = page + ChunkBytes;
    NoteUse(page, ChunkBytes);
    if (ledger->Translate(page, ChunkBytes)) {
        ++faultPagesMapped;
        return true;
    }
    if (!ledger->Owns(page, ChunkBytes)) {
        bool added = false;
        if (allocationBytes != 0 && allocation <= page && end - allocation <= allocationBytes) {
            ledger->RemoveUnboundInside(allocation, allocationBytes);
            added = ledger->Add(allocation, allocationBytes);
        }
        if (!added) added = claim(page, ChunkBytes, "page");
        if (!added) {
            ++faultPagesRefused;
            return false;
        }
    }
    const auto now = frame.load(std::memory_order_relaxed);
    for (const auto& [from, to] : committed) {
        const auto first = std::max(from, page);
        const auto last = std::min(to, end);
        if (first < last && !uploads->Prepare(first, last - first, now, true)) {
            ++faultPagesRefused;
            return false;
        }
    }
    if (served.try_emplace(page, end).second) ledger->Touch(page, now);
    ++faultPagesServed;
    return true;
}

void ResidencyService::MapImports(std::uint64_t serial, std::shared_ptr<const std::vector<Abi::Range>> ranges) {
    if (!Attached() || ranges == nullptr) return;
    std::vector<SpaceCommit> commits;
    commits.reserve(ranges->size());
    for (const auto& range : *ranges) {
        if (range.end > range.begin) commits.push_back({range.begin, range.end - range.begin, GuestMemory::CommittedRanges(range.begin, static_cast<std::size_t>(range.end - range.begin))});
    }
    BindLock lock(*this, BindLock::Work::Prepare);
    if (!Attached()) return;
    if (bindBlocked.load(std::memory_order_acquire)) return;
    const auto now = frame.load(std::memory_order_relaxed);
    if (std::find(importStamps.begin(), importStamps.end(), std::pair(serial, now)) == importStamps.end()) {
        importStamps[importStampNext++ % importStamps.size()] = {serial, now};
        for (const auto& commit : commits) NoteUse(commit.address, commit.size);
    }
    if (serial == importSerial) return;
    serveSpaces(commits);
    importSerial = serial;
    ++importMaps;
}

std::vector<std::uint64_t> ResidencyService::UnmappedPages(std::uint64_t address, std::uint64_t size) const {
    std::vector<std::uint64_t> missing;
    if (!Attached() || size == 0) return missing;
    std::shared_lock lock(mutex);
    if (ledger == nullptr) return missing;
    for (auto page = address & ~(ChunkBytes - 1); page < address + size; page += ChunkBytes) {
        if (bindBlocked.load(std::memory_order_acquire) || !ledger->Translate(page, ChunkBytes)) missing.push_back(page);
    }
    return missing;
}

void ResidencyService::renewMappedPagesLocked() const {
    const auto curDetaches = detaches.load(std::memory_order_acquire);
    if (curDetaches != mappedCacheDetaches.load(std::memory_order_acquire)) {
        mappedPages.Clear();
        mappedCacheDetaches.store(curDetaches, std::memory_order_release);
    }
    mappedPages.Renew();
}

bool ResidencyService::learnMappedLocked(std::uint64_t chunk) const {
    return mappedPages.Learn(chunk, [&](std::uint64_t address, std::uint64_t size) { return ledger->HeldPrefix(address, size); });
}

std::vector<std::uint64_t> ResidencyService::UnmappedPagesIn(std::span<const std::pair<std::uint64_t, std::uint64_t>> ranges) const {
    std::vector<std::uint64_t> missing;
    if (!Attached() || ranges.empty()) return missing;
    const auto unbinds = Residency::UnbindEpoch();
    const auto detachGen = detaches.load(std::memory_order_acquire);
    if ((unbinds & 1u) == 0u && unbinds == mappedPages.LearnedAt() && detachGen == mappedCacheDetaches.load(std::memory_order_acquire)) {
        const bool allHit = std::ranges::all_of(ranges, [&](const auto& range) {
            const auto [address, size] = range;
            if (address == 0 || size == 0) return true;
            const auto first = address & ~(ChunkBytes - 1);
            return mappedPages.Holds(first, ((address + size + ChunkBytes - 1) & ~(ChunkBytes - 1)) - first);
        });
        if (allHit && Residency::UnbindEpoch() == unbinds && detaches.load(std::memory_order_acquire) == detachGen && !bindBlocked.load(std::memory_order_acquire)) return missing;
    }
    {
        std::shared_lock lock(mutex);
        if (ledger == nullptr) return missing;
        bool renewed = false;
        for (const auto& [address, size] : ranges) {
            if (address == 0 || size == 0) continue;
            for (auto page = address & ~(ChunkBytes - 1); page < address + size; page += ChunkBytes) {
                if (bindBlocked.load(std::memory_order_acquire)) {
                    if (std::ranges::find(missing, page) == missing.end()) missing.push_back(page);
                    continue;
                }
                if (ledger->Translate(page, ChunkBytes)) {
                    if (!mappedPages.HoldsWhole(page)) {
                        if (!std::exchange(renewed, true)) renewMappedPagesLocked();
                        static_cast<void>(learnMappedLocked(page));
                    }
                    continue;
                }
                if (std::ranges::find(missing, page) == missing.end()) missing.push_back(page);
            }
        }
    }
    return missing;
}

std::shared_ptr<Graphics::Buffer> ResidencyService::MirrorTable() const {
    if (!Attached()) return nullptr;
    std::shared_lock lock(mutex);
    if (bindBlocked.load(std::memory_order_acquire)) return nullptr;
    return mirrorTable;
}

}
