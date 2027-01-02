#include "prx/libSceAgcDriver/Execution/include/Driver/Queues/WorkerAffinity.hpp"
#include "prx/libSceAgcDriver/Execution/include/HostStall.hpp"
#include "prx/libSceAgcDriver/Unified/include/CpuCacheProfile.hpp"
#include "prx/libSceAgcDriver/Unified/include/HelperCrew.hpp"
#include "prx/libSceAgcDriver/Unified/src/MemoryCore/Shared.hpp"

namespace AgcDriver::Unified {

namespace {

std::atomic<std::uint64_t> consumeHashes{0};
std::atomic<std::uint64_t> earlyHashesKept{0};
std::atomic<std::uint64_t> unlockedHashNanoseconds{0};

struct DirtyRegionTally {
    std::uint64_t perOperation = 0;
    std::uint64_t global = 0;
};

std::mutex dirtyRegionMutex;
std::unordered_map<std::uint64_t, DirtyRegionTally> dirtyRegions;

std::string dirtyRegionReport() {
    std::vector<std::pair<std::uint64_t, DirtyRegionTally>> top;
    {
        std::lock_guard lock(dirtyRegionMutex);
        top.assign(dirtyRegions.begin(), dirtyRegions.end());
        dirtyRegions.clear();
    }
    std::ranges::sort(top, [](const auto& a, const auto& b) { return a.second.perOperation + a.second.global > b.second.perOperation + b.second.global; });
    std::uint64_t perOperation = 0;
    std::uint64_t global = 0;
    for (const auto& [region, tally] : top) {
        perOperation += tally.perOperation;
        global += tally.global;
    }
    std::string line = "; dirty pages consumed by operations " + std::to_string(perOperation) + ", globally " + std::to_string(global) + " in " + std::to_string(top.size()) + " 2 MiB regions, top:";
    for (std::size_t index = 0; index < top.size() && index < 12u; ++index) {
        const auto address = top[index].first << 21u;
        char part[200];
        const auto found = GuestAllocations::GuestAllocationsLookup_nid_postfix(static_cast<std::uintptr_t>(address), false);
        std::snprintf(part, sizeof(part), " [0x%llx ops %llu pages, global %llu; allocation 0x%llx+0x%llx]", static_cast<unsigned long long>(address), static_cast<unsigned long long>(top[index].second.perOperation), static_cast<unsigned long long>(top[index].second.global), static_cast<unsigned long long>(found ? found->address : 0u), static_cast<unsigned long long>(found ? found->bytes : 0u));
        line += part;
    }
    return line;
}

}

HelperCrew& MemoryCoreCheckCrew() {
    static auto& crew = *new HelperCrew(CpuCacheProfile::Current().checkHelpers, [](std::size_t helper) {
        char name[16];
        std::snprintf(name, sizeof(name), "rc check %zu", helper);
        AgcDriver::DriverDetail::NameDriverThread(name);
        CpuCacheProfile::PinBackgroundThread(name);
        HostStall::MarkGuestBlockingThread();
    });
    return crew;
}

std::string MemoryCore::ConsumeReport() {
    char text[160];
    std::snprintf(text, sizeof(text), "hashing before the lock %.1f ms, %llu pages hashed under it, %llu settled by their early hash", static_cast<double>(unlockedHashNanoseconds.exchange(0, std::memory_order_relaxed)) / 1e6, static_cast<unsigned long long>(consumeHashes.exchange(0, std::memory_order_relaxed)), static_cast<unsigned long long>(earlyHashesKept.exchange(0, std::memory_order_relaxed)));
    return text + dirtyRegionReport();
}

void MemoryCore::LetWaitersPass() {
    constexpr std::uint32_t MostPauses = 1500u;
    for (std::uint32_t pause = 0; pause < MostPauses && (hashMutex.Waiting() != 0u || mutex.Waiting() != 0u); ++pause) Waits::Pause();
}

EarlyCheck MemoryCore::compareStored(std::uint64_t page, std::uint64_t hash) const {
    const auto* found = busyHashes.Find(page);
    if (found == nullptr) return EarlyCheck::Unknown;
    return found->Is(hash) ? EarlyCheck::Same : EarlyCheck::Changed;
}

void MemoryCore::checkBusyEarly(EarlyChecks& early, bool onlyRead) {
    constexpr std::size_t Part = 64;
    constexpr std::size_t WorthHelp = 2;
    early.pages = pages.BusyPages(onlyRead);
    std::erase_if(early.pages, [&](std::uint64_t page) { return page == 0u || pages.StateOf(page * PageBytes) == PageState::GpuOwned; });
    early.results.assign(early.pages.size(), EarlyCheck::Unknown);
    if (early.pages.empty()) return;
    std::vector<std::uint8_t> readable;
    if (probesBeforeGuardedHash()) {
        std::vector<std::uint64_t> addresses;
        addresses.reserve(early.pages.size());
        for (const auto page : early.pages) addresses.push_back(page * PageBytes);
        Protector::QueryReadableBatch(addresses, readable);
    }
    const auto check = [&](std::size_t part) {
        const auto first = part * Part;
        const auto count = std::min(Part, early.pages.size() - first);
        std::array<std::uint64_t, Part> hashes{};
        std::array<bool, Part> known{};
        {
            const ProbeReadGuard probeGuard;
            for (std::size_t index = 0; index < count; ++index) known[index] = (readable.empty() || readable[first + index] != 0u) && tryPageHash(early.pages[first + index], hashes[index], nullptr, true);
        }
        std::shared_lock lock(busyMutex);
        for (std::size_t index = 0; index < count; ++index) {
            if (known[index]) early.results[first + index] = compareStored(early.pages[first + index], hashes[index]);
        }
    };
    const auto parts = (early.pages.size() + Part - 1u) / Part;
    if (parts < WorthHelp) {
        for (std::size_t part = 0; part < parts; ++part) check(part);
        return;
    }
    MemoryCoreCheckCrew().Run(parts, check);
}

std::vector<DirtyRange> MemoryCore::ConsumeDirty(DeferredConsumeWork* deferred, const ConsumeHooks& hooks, ConsumeWalk* walk) {
    ConsumeWalk whole;
    auto& current = walk != nullptr ? *walk : whole;
    const bool begins = current.slice.walk == 0u;
    if (begins && stagedHashesActive.load(std::memory_order_acquire)) {
        current.slice.checkedEpoch = busyCheckEpoch.load(std::memory_order_acquire);
        checkBusyEarly(current.early, !pages.BusyHashDue());
        current.slice.early = &current.early;
    }
    bool publishEntered = false;
    const auto enterPublish = [&] {
        if (!publishEntered && hooks.begin != nullptr) {
            publishEntered = true;
            hooks.begin(hooks.context);
        }
    };
    std::unique_lock hashLock(hashMutex);
    std::uint64_t okBegin = 0;
    std::uint64_t okEnd = 0;
    MemoryCoreTimedMutex timedMutex(mutex);
    std::unique_lock lock(timedMutex);
    const CleaningScope cleaning(*this);
    enterPublish();
    std::vector<DirtyRange> watchedRanges;
    std::vector<ProtectionChange> fallbackRearm;
    if (begins && pages.AnyWatched()) pollWatchedRuns(pages.WatchedRuns(), watchedRanges, fallbackRearm, hooks);
    std::vector<ProtectionChange> changes;
    std::vector<std::uint64_t> unchanged;
    const int directReadableHint = probesBeforeGuardedHash() ? -1 : 1;
    std::shared_lock<SrwMutex> busySharedLock(busyMutex, std::defer_lock);
    bool lastUnreadable = false;
    current.slice.lastUnreadable = &lastUnreadable;
    const PageTable::WriteCheck written = [this, &current, &busySharedLock, &unchanged, &okBegin, &okEnd, directReadableHint, &lastUnreadable](std::uint64_t page, bool proven) {
        lastUnreadable = false;
        const auto early = proven ? EarlyCheck::Unknown : current.early.Of(page, current.earlyAt);
        if (early != EarlyCheck::Unknown) earlyHashesKept.fetch_add(1, std::memory_order_relaxed);
        if (early == EarlyCheck::Changed) return true;
        if (early == EarlyCheck::Same) {
            unchanged.push_back(page);
            return false;
        }
        if (!busySharedLock.owns_lock()) busySharedLock.lock();
        consumeHashes.fetch_add(1, std::memory_order_relaxed);
        bool unreadable = false;
        const bool changed = rehash(page, proven, okBegin, okEnd, directReadableHint, nullptr, nullptr, &unreadable, nullptr, true, &busySharedLock);
        lastUnreadable = unreadable;
        if (!changed) unchanged.push_back(page);
        return changed;
    };
    auto ranges = [&] {
        const ProbeReadGuard probeGuard;
        return pages.ConsumeDirty(changes, written, TakeNotice{hooks.context, hooks.takesPages}, &current.slice);
    }();
    current.slice.lastUnreadable = nullptr;
    if (busySharedLock.owns_lock()) busySharedLock.unlock();
    tryPromoteToWatch(changes);
    if (!fallbackRearm.empty()) changes.insert(changes.end(), fallbackRearm.begin(), fallbackRearm.end());
    closePages(changes);
    reopenRacedDirty(changes);
    if (!watchedRanges.empty()) ranges.insert(ranges.end(), watchedRanges.begin(), watchedRanges.end());
    okBegin = okEnd = 0;
    const auto rearmed = pages.TakeRearmedUnproven();
    if (!rearmed.empty()) {
        struct RearmedBatchScratch {
            std::vector<std::uint64_t> addrs;
            std::vector<std::uint64_t> hashes;
            std::vector<std::uint8_t> readable;
            std::vector<std::uint8_t> flags;
        };
        static FastTls<RearmedBatchScratch> rearmedScratchTls;
        auto& rearmedScratch = rearmedScratchTls.Get();
        auto& rearmedAddrs = rearmedScratch.addrs;
        auto& rearmedHashes = rearmedScratch.hashes;
        auto& rearmedReadable = rearmedScratch.readable;
        auto& rearmedFlags = rearmedScratch.flags;
        rearmedAddrs.clear();
        rearmedHashes.clear();
        for (const auto& [page, hash] : rearmed) {
            if (pages.StateOf(page * PageBytes) != PageState::CpuClean) continue;
            rearmedAddrs.push_back(page * PageBytes);
            rearmedHashes.push_back(hash);
        }
        if (!rearmedAddrs.empty()) {
            const bool probeFirst = probesBeforeGuardedHash();
            if (probeFirst) Protector::QueryReadableBatch(rearmedAddrs, rearmedReadable);
            constexpr std::size_t Part = 64u;
            const auto parts = (rearmedAddrs.size() + Part - 1u) / Part;
            if (parts >= 2u && CpuCacheProfile::Current().checkHelpers >= 1u) {
                rearmedFlags.assign(rearmedAddrs.size(), 0u);
                MemoryCoreCheckCrew().Run(parts, [&](std::size_t part) {
                    const auto first = part * Part;
                    const auto count = std::min(Part, rearmedAddrs.size() - first);
                    const ProbeReadGuard probeGuard;
                    for (std::size_t i = 0; i < count; ++i) {
                        const auto idx = first + i;
                        const auto page = rearmedAddrs[idx] / PageBytes;
                        std::uint64_t cur = 0;
                        if ((probeFirst && rearmedReadable[idx] == 0u) || !tryPageHash(page, cur, nullptr, true)) {
                            rearmedFlags[idx] = 2u;
                        } else if (cur != rearmedHashes[idx]) {
                            rearmedFlags[idx] = 1u;
                        }
                    }
                });
                for (std::size_t idx = 0; idx < rearmedAddrs.size(); ++idx) {
                    if (rearmedFlags[idx] == 2u) {
                        unreadableHashes.fetch_add(1, std::memory_order_relaxed);
                    } else if (rearmedFlags[idx] == 1u) {
                        ranges.push_back({rearmedAddrs[idx], PageBytes});
                        rearmedChanged.fetch_add(1, std::memory_order_relaxed);
                    }
                }
            } else {
                const ProbeReadGuard probeGuard;
                for (std::size_t index = 0; index < rearmedAddrs.size(); ++index) {
                    const auto page = rearmedAddrs[index] / PageBytes;
                    std::uint64_t current = 0;
                    if ((probeFirst && rearmedReadable[index] == 0u) || !tryPageHash(page, current, nullptr, true)) {
                        unreadableHashes.fetch_add(1, std::memory_order_relaxed);
                        continue;
                    }
                    if (current == rearmedHashes[index]) continue;
                    ranges.push_back({page * PageBytes, PageBytes});
                    rearmedChanged.fetch_add(1, std::memory_order_relaxed);
                }
            }
        }
    }
    if (!unchanged.empty()) {
        constexpr std::size_t Part = 64u;
        if (unchanged.size() >= 128u && CpuCacheProfile::Current().checkHelpers >= 1u) {
            struct UnchangedBatchScratch {
                std::vector<std::uint64_t> cleanPages;
                std::vector<std::uint64_t> addrs;
                std::vector<std::uint8_t> readable;
                std::vector<std::uint64_t> hashes;
                std::vector<std::uint8_t> ok;
            };
            static FastTls<UnchangedBatchScratch> scratchTls;
            auto& sc = scratchTls.Get();
            sc.cleanPages.clear();
            sc.addrs.clear();
            for (const auto page : unchanged) {
                if (pages.StateOf(page * PageBytes) != PageState::CpuClean) continue;
                sc.cleanPages.push_back(page);
                sc.addrs.push_back(page * PageBytes);
            }
            if (!sc.cleanPages.empty()) {
                const bool probeFirst = probesBeforeGuardedHash();
                if (probeFirst) Protector::QueryReadableBatch(sc.addrs, sc.readable);
                sc.hashes.assign(sc.cleanPages.size(), 0u);
                sc.ok.assign(sc.cleanPages.size(), 0u);
                const auto parts = (sc.cleanPages.size() + Part - 1u) / Part;
                MemoryCoreCheckCrew().Run(parts, [&](std::size_t part) {
                    const auto first = part * Part;
                    const auto count = std::min(Part, sc.cleanPages.size() - first);
                    const ProbeReadGuard probeGuard;
                    for (std::size_t i = 0; i < count; ++i) {
                        const auto idx = first + i;
                        if (probeFirst && sc.readable[idx] == 0u) continue;
                        if (tryPageHash(sc.cleanPages[idx], sc.hashes[idx], nullptr, true)) sc.ok[idx] = 1u;
                    }
                });
                {
                    std::shared_lock busyLock(busyMutex);
                    for (std::size_t idx = 0; idx < sc.cleanPages.size(); ++idx) {
                        if (sc.ok[idx] == 0u) continue;
                        const auto page = sc.cleanPages[idx];
                        if (compareStored(page, sc.hashes[idx]) == EarlyCheck::Same) continue;
                        if (!rehashKnown(page, false, sc.hashes[idx], &busyLock)) continue;
                        ranges.push_back({page * PageBytes, PageBytes});
                        rearmedChanged.fetch_add(1, std::memory_order_relaxed);
                    }
                }
            }
        } else {
            const ProbeReadGuard probeGuard;
            for (const auto page : unchanged) {
                if (pages.StateOf(page * PageBytes) != PageState::CpuClean || !changedSinceHashed(page, okBegin, okEnd, true)) continue;
                ranges.push_back({page * PageBytes, PageBytes});
                rearmedChanged.fetch_add(1, std::memory_order_relaxed);
            }
        }
    }
    if (!ranges.empty() && hooks.takesRanges != nullptr) hooks.takesRanges(hooks.context, ranges);
    std::vector<DirtyRange> notifyRanges;
    if (!ranges.empty()) notifyRanges = ranges;
    quietOpen.clear();
    auto narrowed = withoutUnlandedWrites(narrowShared(std::move(ranges)));
    notifyRanges = withoutQuietOpen(std::move(notifyRanges));
    lock.unlock();
    hashLock.unlock();
    if (deferred != nullptr) {
        deferred->changes = std::move(changes);
        deferred->notifyRanges = std::move(notifyRanges);
        deferred->watchLabel = "a CPU change found on consume";
        return narrowed;
    }
    for (const auto& range : notifyRanges) {
        Downgrades::WatchTouch("a CPU change found on consume", range.address, range.size);
        Events::Shared().NoteCpuFound(range.address, range.size, "CPU dirty ranges");
    }
    storeHashes(changes);
    return narrowed;
}

void MemoryCore::NotifyConsume(const DeferredConsumeWork& deferred) {
    if (!deferred.notifyRanges.empty()) {
        const char* label = deferred.watchLabel != nullptr ? deferred.watchLabel : "a CPU change found on consume";
        for (const auto& range : deferred.notifyRanges) {
            Downgrades::WatchTouch(label, range.address, range.size);
            Events::Shared().NoteCpuFound(range.address, range.size, "CPU dirty ranges");
        }
    }
}

void MemoryCore::StoreHashes(std::span<const ProtectionChange> changes) {
    if (!changes.empty()) storeHashes(changes);
}

void MemoryCore::FinishConsume(const DeferredConsumeWork& deferred) {
    NotifyConsume(deferred);
    StoreHashes(deferred.changes);
}

void MemoryCore::storeHashes(std::span<const ProtectionChange> changes) {
    constexpr std::uint64_t MaxPagesPerCall = 4096u;
    constexpr std::size_t ChunkPages = 1024u;
    struct StoreHashScratch {
        std::vector<std::uint64_t> addrs;
        std::vector<std::uint8_t> readable;
        std::vector<std::uint64_t> hashes;
        std::vector<std::uint8_t> ok;
    };
    static FastTls<StoreHashScratch> scratchTls;
    auto& scratch = scratchTls.Get();
    auto& batchAddrs = scratch.addrs;
    auto& batchReadable = scratch.readable;
    auto& batchHashes = scratch.hashes;
    auto& batchOk = scratch.ok;
    batchAddrs.clear();
    std::uint64_t hashedPages = 0;
    const auto flush = [&] {
        if (batchAddrs.empty()) return;
        const bool probeFirst = probesBeforeGuardedHash();
        if (probeFirst) Protector::QueryReadableBatch(batchAddrs, batchReadable);
        constexpr std::size_t Part = 64u;
        const auto todo = std::min<std::size_t>(batchAddrs.size(), static_cast<std::size_t>(MaxPagesPerCall - hashedPages));
        if (todo >= 128u && CpuCacheProfile::Current().checkHelpers >= 1u) {
            batchHashes.assign(todo, 0u);
            batchOk.assign(todo, 0u);
            const auto parts = (todo + Part - 1u) / Part;
            MemoryCoreCheckCrew().Run(parts, [&](std::size_t part) {
                const auto first = part * Part;
                const auto count = std::min(Part, todo - first);
                const ProbeReadGuard probeGuard;
                for (std::size_t i = 0; i < count; ++i) {
                    const auto idx = first + i;
                    if (probeFirst && batchReadable[idx] == 0u) continue;
                    const auto page = batchAddrs[idx] / PageBytes;
                    if (!probeFirst && pages.StateOf(batchAddrs[idx]) == PageState::GpuOwned) continue;
                    if (tryPageHash(page, batchHashes[idx], nullptr, true)) batchOk[idx] = 1u;
                }
            });
            for (std::size_t idx = 0; idx < todo; ++idx) {
                if (batchOk[idx] == 0u) continue;
                pages.StoreHash(batchAddrs[idx] / PageBytes, batchHashes[idx]);
                ++hashedPages;
            }
        } else {
            const ProbeReadGuard probeGuard;
            for (std::size_t index = 0; index < todo; ++index) {
                if (probeFirst && batchReadable[index] == 0u) continue;
                const auto page = batchAddrs[index] / PageBytes;
                if (!probeFirst && pages.StateOf(batchAddrs[index]) == PageState::GpuOwned) continue;
                std::uint64_t hash = 0;
                if (!tryPageHash(page, hash, nullptr, true)) {
                    continue;
                }
                pages.StoreHash(page, hash);
                ++hashedPages;
            }
        }
        batchAddrs.clear();
    };
    for (const auto& change : changes) {
        if (hashedPages >= MaxPagesPerCall) return;
        if (change.protection != Protection::ReadOnly || change.size == 0) continue;
        const auto first = change.address / PageBytes;
        const auto end = (change.address + change.size) / PageBytes;
        for (auto page = first; page < end; ++page) {
            batchAddrs.push_back(page * PageBytes);
            const auto limit = std::min<std::size_t>(ChunkPages, static_cast<std::size_t>(MaxPagesPerCall - hashedPages));
            if (batchAddrs.size() >= limit) {
                flush();
                if (hashedPages >= MaxPagesPerCall) return;
            }
        }
    }
    flush();
}

void MemoryCore::reopenRacedDirty(std::span<const ProtectionChange> changes) {
    bool reopened = false;
    for (const auto& change : changes) {
        if (change.protection != Protection::ReadOnly) continue;
        for (auto at = change.address; at < change.address + change.size; at += PageBytes) {
            if (pages.StateOf(at) == PageState::CpuDirty) {
                pages.AwaitOpenings(at, PageBytes);
                protector.Open(at, PageBytes);
                pages.ClearBusyChecked(at, PageBytes);
                reopened = true;
            }
        }
    }
    if (reopened) {
        BumpStateEpoch();
        writeFaultEpoch.fetch_add(1, std::memory_order_release);
    }
}

std::vector<DirtyRange> MemoryCore::ConsumeDirtyQuick() {
    std::vector<DirtyRange> notifyRanges;
    std::vector<DirtyRange> narrowed;
    {
        MemoryCoreHold lock(mutex);
        const CleaningScope cleaning(*this);
        std::vector<ProtectionChange> changes;
        auto ranges = pages.ConsumeDirty(changes);
        tryPromoteToWatch(changes);
        closePages(changes);
        reopenRacedDirty(changes);
        if (!ranges.empty()) notifyRanges = ranges;
        quietOpen.clear();
        narrowed = narrowShared(std::move(ranges));
        notifyRanges = withoutQuietOpen(std::move(notifyRanges));
    }
    for (const auto& range : notifyRanges) Events::Shared().NoteCpuFound(range.address, range.size, "CPU dirty ranges");
    return narrowed;
}

void MemoryCore::NoteSubmissionEpoch(std::uint64_t submission) {
    const auto stamp = Events::Shared().SettledSerial();
    const auto epoch = busyCheckEpoch.fetch_add(1, std::memory_order_acq_rel) + 1u;
    auto& slot = submissionEpochs[submission % SubmissionEpochSlots];
    slot.submission.store(0u, std::memory_order_release);
    slot.epoch.store(epoch, std::memory_order_release);
    slot.sharedStamp.store(stamp, std::memory_order_release);
    slot.submission.store(submission, std::memory_order_release);
}

std::uint64_t MemoryCore::SubmissionEpochOf(std::uint64_t submission) const {
    const auto& slot = submissionEpochs[submission % SubmissionEpochSlots];
    if (submission == 0u || slot.submission.load(std::memory_order_acquire) != submission) return 0u;
    const auto epoch = slot.epoch.load(std::memory_order_acquire);
    return slot.submission.load(std::memory_order_acquire) == submission ? epoch : 0u;
}

std::uint64_t MemoryCore::QuietWaitFloor(std::uint64_t submission, std::uint64_t address, std::size_t bytes, std::uint64_t labelFloor, bool allowSubmission) const {
    if (address == 0u || bytes == 0u || !pages.RegisteredIn(address, bytes) || !pages.QuietIn(address, bytes)) return 0u;
    if (allowSubmission && submission != 0u) {
        const auto& slot = submissionEpochs[submission % SubmissionEpochSlots];
        if (slot.submission.load(std::memory_order_acquire) == submission) {
            const auto subEpoch = slot.epoch.load(std::memory_order_acquire);
            const auto subStamp = slot.sharedStamp.load(std::memory_order_acquire);
            if (slot.submission.load(std::memory_order_acquire) == submission
                && subEpoch != 0u
                && labelFloor <= subEpoch
                && !Events::Shared().ChangedSincePrecise(address, bytes, subStamp, 0u)
                && pages.QuietIn(address, bytes)) {
                return subEpoch;
            }
        }
    }
    for (int tries = 0; tries < 4; ++tries) {
        const auto seq1 = collectedStampSeq.load(std::memory_order_acquire);
        if ((seq1 & 1u) != 0u) continue;
        const auto colEpoch = collectedStampEpoch.load(std::memory_order_relaxed);
        const auto colStamp = collectedSharedStamp.load(std::memory_order_relaxed);
        if (collectedStampSeq.load(std::memory_order_acquire) != seq1) continue;
        if (colEpoch != 0u
            && colStamp != 0u
            && labelFloor <= colEpoch
            && !Events::Shared().ChangedSincePrecise(address, bytes, colStamp, 0u)
            && pages.QuietIn(address, bytes)) {
            return colEpoch;
        }
        break;
    }
    return 0u;
}

MemoryCore::RecordingSubmission::RecordingSubmission(std::uint64_t submission, std::uint64_t handedFloor) {
    if (const auto epoch = Get().SubmissionEpochOf(submission); epoch != 0u) recordingEpoch().Get() = std::max(epoch, handedFloor);
}

FastTlsScalar& MemoryCore::recordingEpoch() {
    static FastTlsScalar epoch;
    return epoch;
}

std::vector<DirtyRange> MemoryCore::ConsumeDirtyIn(std::span<const std::pair<std::uint64_t, std::uint64_t>> spans, VertexPageHashes* vertex, DeferredConsumeWork* deferred, std::uint64_t busyFloor, const ConsumeHooks& hooks, bool* lockTaken) {
    const auto fastEpoch = busyCheckEpoch.load(std::memory_order_acquire);
    const auto fastFloor = busyFloor != 0u ? busyFloor : fastEpoch;
    if (fastEpoch != 0u && pages.AlreadyCheckedIn(spans, fastFloor, 262144u, busyFloor != 0u) && (busyFloor != 0u || busyCheckEpoch.load(std::memory_order_acquire) == fastEpoch)) {
        quietConsumes.fetch_add(1, std::memory_order_relaxed);
        return {};
    }
    std::unique_lock hashLock(hashMutex, std::defer_lock);
    MemoryCoreTimedMutex timedMutex(mutex);
    std::unique_lock lock(timedMutex, std::defer_lock);
    if (lockTaken == nullptr) {
        hashLock.lock();
        lock.lock();
    } else if (hashMutex.Waiting() != 0u || !hashLock.try_lock() || !lock.try_lock()) {
        *lockTaken = true;
        return {};
    }
    const CleaningScope cleaning(*this);
    if (hooks.begin != nullptr) hooks.begin(hooks.context);
    auto& changes = consumeChangesScratch;
    changes.clear();
    struct ConsumeInCtx {
        VertexPageHashes* vertex;
        MemoryCore* self;
        std::uint64_t okBegin;
        std::uint64_t okEnd;
        std::vector<std::uint8_t>& batchReadable;
        std::vector<std::uint64_t>& batchAddrs;
        std::vector<std::size_t>& batchIndices;
        std::vector<std::uint8_t>& batchOut;
        std::shared_lock<SrwMutex> busySharedLock;
        Protector::ProbeWalk walk{};
        bool lastUnreadable = false;
    };
    consumeBatchReadableScratch.clear();
    ConsumeInCtx ctx{vertex, this, 0u, 0u, consumeBatchReadableScratch, consumeBatchAddrsScratch, consumeBatchIndicesScratch, consumeBatchOutScratch, std::shared_lock<SrwMutex>(busyMutex, std::defer_lock)};
    const auto prepareFn = [](void* context, std::span<const std::uint64_t> dirtyPages, std::span<const std::uint8_t> checkMask) {
        if (!probesBeforeGuardedHash()) return;
        auto* c = static_cast<ConsumeInCtx*>(context);
        auto* self = c->self;
        c->batchReadable.assign(dirtyPages.size(), 2u);
        c->batchAddrs.clear();
        c->batchIndices.clear();
        const auto curReadableGen = self->readableGen.load(std::memory_order_acquire);
        const auto curAllocGen = GuestAllocations::GuestAllocationsGeneration_nid_postfix();
        const auto curMapGen = GuestAllocations::GuestAllocationsMapGeneration_nid_postfix();
        for (std::size_t i = 0; i < dirtyPages.size(); ++i) {
            if (i < checkMask.size() && checkMask[i] == 0u) continue;
            const auto page = dirtyPages[i];
            const auto& rEntry = self->readablePageFast[(page * 0x9e3779b97f4a7c15ull) >> FastCacheShift];
            if (page != 0u && rEntry.page == page && rEntry.gen == curReadableGen && rEntry.allocGen == curAllocGen && rEntry.mapGen == curMapGen) {
                c->batchReadable[i] = 1u;
                continue;
            }
            c->batchIndices.push_back(i);
            c->batchAddrs.push_back(page * PageBytes);
        }
        if (!c->batchAddrs.empty()) {
            Protector::QueryReadableBatch(c->batchAddrs, c->batchOut);
            const bool mapStable = GuestAllocations::GuestAllocationsMapGeneration_nid_postfix() == curMapGen;
            for (std::size_t k = 0; k < c->batchIndices.size(); ++k) {
                const auto idx = c->batchIndices[k];
                c->batchReadable[idx] = c->batchOut[k];
                if (mapStable && c->batchOut[k] != 0u) {
                    const auto page = dirtyPages[idx];
                    if (page != 0u) {
                        self->readablePageFast[(page * 0x9e3779b97f4a7c15ull) >> FastCacheShift] = {page, curReadableGen, curAllocGen, curMapGen};
                    }
                }
            }
        }
    };
    const auto writtenFn = [](void* context, std::uint64_t page, bool proven, std::size_t pageIndex) -> bool {
        auto* c = static_cast<ConsumeInCtx*>(context);
        auto* self = c->self;
        const int hint = !probesBeforeGuardedHash()
            ? 1
            : (pageIndex < c->batchReadable.size() && c->batchReadable[pageIndex] != 2u ? static_cast<int>(c->batchReadable[pageIndex]) : -1);
        bool unreadable = false;
        bool skipped = false;
        const bool changed = self->rehash(page, proven, c->okBegin, c->okEnd, hint, proven ? nullptr : c->vertex, &c->walk, &unreadable, &skipped, true, &c->busySharedLock);
        c->lastUnreadable = unreadable;
        return changed;
    };
    const auto loopBeginFn = [](void* context) {
        auto* c = static_cast<ConsumeInCtx*>(context);
        if (!c->busySharedLock.owns_lock()) c->busySharedLock.lock();
    };
    const auto loopEndFn = [](void* context) {
        auto* c = static_cast<ConsumeInCtx*>(context);
        if (c->busySharedLock.owns_lock()) c->busySharedLock.unlock();
    };
    auto& watchedRanges = consumeWatchedScratch;
    auto& fallbackRearm = consumeFallbackScratch;
    watchedRanges.clear();
    fallbackRearm.clear();
    if (pages.AnyWatched()) pollWatchedRuns(pages.WatchedRunsIn(spans), watchedRanges, fallbackRearm);
    const auto skipBusyEpoch = busyCheckEpoch.load(std::memory_order_acquire);
    std::vector<std::uint64_t> unchanged;
    const PageTable::ConsumeCallbacks callbacks{&ctx, writtenFn, prepareFn, skipBusyEpoch, busyFloor, &ctx.lastUnreadable, &unchanged, loopBeginFn, loopEndFn};
    auto ranges = [&] {
        const ProbeReadGuard probeGuard;
        return pages.ConsumeDirtyIn(spans, changes, callbacks);
    }();
    if (changes.empty() && ranges.empty() && watchedRanges.empty() && fallbackRearm.empty()) return {};
    tryPromoteToWatch(changes);
    if (!fallbackRearm.empty()) changes.insert(changes.end(), fallbackRearm.begin(), fallbackRearm.end());
    closePages(changes);
    reopenRacedDirty(changes);
    if (!unchanged.empty()) {
        constexpr std::size_t Part = 64u;
        if (unchanged.size() >= 128u && CpuCacheProfile::Current().checkHelpers >= 1u) {
            struct UnchangedInScratch {
                std::vector<std::uint64_t> cleanPages;
                std::vector<std::uint64_t> addrs;
                std::vector<std::uint8_t> readable;
                std::vector<std::uint64_t> hashes;
                std::vector<std::uint8_t> ok;
            };
            static FastTls<UnchangedInScratch> scratchTls;
            auto& sc = scratchTls.Get();
            sc.cleanPages.clear();
            sc.addrs.clear();
            for (const auto page : unchanged) {
                if (pages.StateOf(page * PageBytes) != PageState::CpuClean) continue;
                sc.cleanPages.push_back(page);
                sc.addrs.push_back(page * PageBytes);
            }
            if (!sc.cleanPages.empty()) {
                const bool probeFirst = probesBeforeGuardedHash();
                if (probeFirst) Protector::QueryReadableBatch(sc.addrs, sc.readable);
                sc.hashes.assign(sc.cleanPages.size(), 0u);
                sc.ok.assign(sc.cleanPages.size(), 0u);
                const auto parts = (sc.cleanPages.size() + Part - 1u) / Part;
                MemoryCoreCheckCrew().Run(parts, [&](std::size_t part) {
                    const auto first = part * Part;
                    const auto count = std::min(Part, sc.cleanPages.size() - first);
                    const ProbeReadGuard probeGuard;
                    for (std::size_t i = 0; i < count; ++i) {
                        const auto idx = first + i;
                        if (probeFirst && sc.readable[idx] == 0u) continue;
                        if (tryPageHash(sc.cleanPages[idx], sc.hashes[idx], nullptr, true)) sc.ok[idx] = 1u;
                    }
                });
                {
                    std::shared_lock busyLock(busyMutex);
                    for (std::size_t idx = 0; idx < sc.cleanPages.size(); ++idx) {
                        if (sc.ok[idx] == 0u) continue;
                        const auto page = sc.cleanPages[idx];
                        if (compareStored(page, sc.hashes[idx]) == EarlyCheck::Same) continue;
                        if (!rehashKnown(page, false, sc.hashes[idx], &busyLock)) continue;
                        ranges.push_back({page * PageBytes, PageBytes});
                        rearmedChanged.fetch_add(1, std::memory_order_relaxed);
                    }
                }
            }
        } else {
            const ProbeReadGuard probeGuard;
            std::uint64_t okBegin = 0;
            std::uint64_t okEnd = 0;
            for (const auto page : unchanged) {
                if (pages.StateOf(page * PageBytes) != PageState::CpuClean || !changedSinceHashed(page, okBegin, okEnd, true)) continue;
                ranges.push_back({page * PageBytes, PageBytes});
                rearmedChanged.fetch_add(1, std::memory_order_relaxed);
            }
        }
    }
    if (!watchedRanges.empty()) ranges.insert(ranges.end(), watchedRanges.begin(), watchedRanges.end());
    std::vector<DirtyRange> notifyRanges;
    if (!ranges.empty()) notifyRanges = ranges;
    quietOpen.clear();
    auto narrowed = withoutUnlandedWrites(narrowShared(std::move(ranges)));
    notifyRanges = withoutQuietOpen(std::move(notifyRanges));
    std::vector<ProtectionChange> toHash;
    if (!changes.empty()) toHash.swap(changes);
    lock.unlock();
    hashLock.unlock();
    if (deferred != nullptr) {
        deferred->changes = std::move(toHash);
        deferred->notifyRanges = std::move(notifyRanges);
        deferred->watchLabel = "a CPU change found on an operation's consume";
        return narrowed;
    }
    for (const auto& range : notifyRanges) {
        Downgrades::WatchTouch("a CPU change found on an operation's consume", range.address, range.size);
        Events::Shared().NoteCpuFound(range.address, range.size, "CPU dirty ranges");
    }
    if (!toHash.empty()) {
        storeHashes(toHash);
    }
    return narrowed;
}

}
