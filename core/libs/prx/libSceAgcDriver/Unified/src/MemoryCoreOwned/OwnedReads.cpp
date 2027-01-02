#include "prx/libSceAgcDriver/Unified/src/MemoryCoreOwned/Shared.hpp"

namespace AgcDriver::Unified {

bool MemoryCore::resolvePage(std::uint64_t page, bool write, std::span<const std::uint16_t> faultOffsets) {
    const auto handedBack = [](PageState state) { return state == PageState::CpuClean || state == PageState::CpuDirty; };
    const char* why = "writer changed";
    for (int attempt = 0; attempt < ResolveAttempts; ++attempt) {
        auto* current = host.load(std::memory_order_acquire);
        if (current == nullptr) {
            why = "mirror host unavailable";
            break;
        }
        auto mapping = current->CurrentMapping();
        const auto initialGeneration = mapping.first;
        const auto mapped = [&] {
            if (current != host.load(std::memory_order_acquire)) return false;
            const auto now = current->CurrentMapping();
            if (now == mapping) return true;
            if (attempt == 0 || now.second != mapping.second) return false;
            if (!GuestAllocations::GuestAllocationsMappingUnchanged_nid_no_patch(page, PageBytes, mapping.first, now.first)) return false;
            mapping = now;
            return current == host.load(std::memory_order_acquire) && current->CurrentMapping() == mapping;
        };
        auto* pageView = current->FaultView(page, PageBytes);
        std::uint64_t count = 1;
        std::uint64_t first = page;
        std::uint64_t serial;
        {
            MemoryCoreHold lock(mutex);
            const auto state = pages.StateOf(page);
            if (state != PageState::GpuOwned) return handedBack(state);
            if (!mapped() || pageView == nullptr) {
                why = pageView == nullptr ? "view unavailable" : "mapping changed";
                continue;
            }
            if (landStaged(page, current->Completed(), *current, write, true, faultOffsets, pageView)) {
                noteHot(page);
                return true;
            }
            noteWriteBack(page);
            const auto limit = attempt == 0 ? MemoryCore::ReadAroundPages : 1u;
            while (count < limit && pages.StateOf(page + count * PageBytes) == PageState::GpuOwned) ++count;
            while (limit > ReadAheadPages && count < limit && first >= PageBytes && pages.StateOf(first - PageBytes) == PageState::GpuOwned) {
                first -= PageBytes;
                ++count;
            }
            serial = written.Pending(page, PageBytes);
        }
        if (serial > current->Completed()) {
            if (current->Bypass()) {
                why = "writer pending under driver lock";
                break;
            }
            const auto waitStarted = std::chrono::steady_clock::now();
            const bool waited = current->WaitFor(serial);
            resolveWaits.fetch_add(1, std::memory_order_relaxed);
            resolveWaitNanoseconds.fetch_add(static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - waitStarted).count()), std::memory_order_relaxed);
            if (!waited && current->Completed() < serial) {
                why = "writer wait failed";
                break;
            }
            if (!mapped() || current->FaultView(page, PageBytes) != pageView) {
                why = "mapping changed during wait";
                continue;
            }
            MemoryCoreHold lock(mutex);
            const auto state = pages.StateOf(page);
            if (state != PageState::GpuOwned) return handedBack(state);
            if (!mapped()) {
                why = "mapping changed after wait";
                continue;
            }
            if (landStaged(page, current->Completed(), *current, write, true, faultOffsets, pageView)) {
                noteHot(page);
                return true;
            }
        }
        const auto snapshot = written.Capture(current->Completed());
        if (written.Pending(page, PageBytes) > snapshot.completed) {
            why = "new writer pending";
            continue;
        }
        std::vector<std::byte> mirror(static_cast<std::size_t>(count * PageBytes));
        const auto readStarted = std::chrono::steady_clock::now();
        const bool read = current->ReadFaultMirror(first, mirror);
        const auto elapsed = static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - readStarted).count());
        ThreadReadBackNanoseconds() += elapsed;
        resolveReadNanoseconds.fetch_add(elapsed, std::memory_order_relaxed);
        resolveReadPages.fetch_add(count, std::memory_order_relaxed);
        if (!read) {
            why = "mirror read failed";
            continue;
        }
        std::vector<std::byte*> views(static_cast<std::size_t>(count), nullptr);
        for (std::uint64_t index = 0; index < count && mapped(); ++index) {
            const auto at = first + index * PageBytes;
            views[static_cast<std::size_t>(index)] = at == page ? current->FaultView(at, PageBytes) : current->View(at, PageBytes);
        }
        MemoryCoreHold lock(mutex);
        const auto state = pages.StateOf(page);
        if (state != PageState::GpuOwned) return handedBack(state);
        if (!mapped() || views[static_cast<std::size_t>((page - first) / PageBytes)] != pageView) {
            why = "view or mapping changed during copy";
            continue;
        }
        std::vector<ProtectionChange> changes;
        bool reclaimedWrite = false;
        const auto generation = GuestAllocations::GuestAllocationsGeneration_nid_postfix();
        for (std::uint64_t index = 0; index < count; ++index) {
            const auto at = first + index * PageBytes;
            auto* view = views[static_cast<std::size_t>(index)];
            if (!view || pages.StateOf(at) != PageState::GpuOwned || !mapped()) continue;
            Downgrades::WatchTouch("a GPU-owned page landing on a fault", at, PageBytes);
            auto retirement = written.TakeForRead(at, PageBytes, snapshot);
            if (!retirement) continue;
            const auto* mirrorPage = mirror.data() + index * PageBytes;
            std::array<std::byte, PageBytes> viewCopy{};
            if (!tryCopyGuest(reinterpret_cast<std::uintptr_t>(view), viewCopy.data(), PageBytes)) continue;
            const bool unchanged = std::memcmp(viewCopy.data(), mirrorPage, PageBytes) == 0;
            if (!unchanged) {
                DwordMask faultMask{};
                const bool dwordsUnchanged = at == page && !write && collectUnchangedFaultDwords(viewCopy.data(), mirrorPage, faultOffsets, faultMask);
                landWholePageThrough(at, view, mirrorPage, snapshot.completed, generation);
                if (dwordsUnchanged) {
                    unchangedFaults.fetch_add(1, std::memory_order_relaxed);
                    auto& streak = unchangedFaultStreak[at];
                    ++streak;
                    if (streak >= 2u) {
                        pages.MarkUnchangedOpen(at);
                        orDwordMask(watchedUnchangedDwords[at], faultMask);
                        unchangedFaultStreak.erase(at);
                        unchangedOpenPromotions.fetch_add(1, std::memory_order_relaxed);
                    }
                } else if (at == page) {
                    unchangedFaultStreak.erase(at);
                    watchedUnchangedDwords.erase(at);
                }
            } else {
                recordLandedPage(at, view, mirrorPage, snapshot.completed, generation);
                unchangedFaults.fetch_add(1, std::memory_order_relaxed);
                if (at == page && !write) {
                    auto& streak = unchangedFaultStreak[at];
                    ++streak;
                    if (streak >= 2u) {
                        pages.MarkUnchangedOpen(at);
                        DwordMask faultMask{};
                        if (collectUnchangedFaultDwords(view, mirrorPage, faultOffsets, faultMask)) orDwordMask(watchedUnchangedDwords[at], faultMask);
                        unchangedFaultStreak.erase(at);
                        unchangedOpenPromotions.fetch_add(1, std::memory_order_relaxed);
                    }
                }
            }
            if (at == page && write) {
                if (isSharedPage(at)) sharedImages()[at].assign(view, view + PageBytes);
                reclaimedWrite = true;
                consumeEpoch.fetch_add(1, std::memory_order_release);
                writeFaultEpoch.fetch_add(1, std::memory_order_release);
            } else {
                sharedImages().erase(at);
            }
            const auto reclaimed = pages.Reclaim(at, PageBytes, at == page && write);
            retirement.unlock();
            changes.insert(changes.end(), reclaimed.begin(), reclaimed.end());
            ownedLandedBytes.fetch_add(PageBytes, std::memory_order_relaxed);
            if (at != page) readAheadPages.fetch_add(1, std::memory_order_relaxed);
        }
        tryPromoteToWatch(changes);
        protector.Apply(changes);
        if (reclaimedWrite) {
            consumeEpoch.fetch_add(1, std::memory_order_release);
            writeFaultEpoch.fetch_add(1, std::memory_order_release);
        }
        if (pages.StateOf(page) != PageState::GpuOwned) {
            if (mapping.first != initialGeneration) {
                static std::atomic<unsigned> reported{0};
                if (reported.fetch_add(1, std::memory_order_relaxed) < 4u) {
                    WriteFaultMessage("[recode-owned-fault] resolved %s after verifying %llu unrelated mapping changes\n",
                                      write ? "write" : "read", static_cast<unsigned long long>(mapping.first - initialGeneration));
                }
            }
            noteHot(page);
            return true;
        }
        why = "writer or mapping changed";
    }
    std::uint64_t pending;
    {
        MemoryCoreHold lock(mutex);
        const auto state = pages.StateOf(page);
        if (state != PageState::GpuOwned) return handedBack(state);
        pending = written.Pending(page, PageBytes);
    }
    WriteFaultMessage("[recode-owned-fault] declined %s at 0x%llx after %s, retained writer %llu\n",
                      write ? "write" : "read", static_cast<unsigned long long>(page), why, static_cast<unsigned long long>(pending));
    return false;
}

bool MemoryCore::resolveOwnedFault(std::uint64_t address, bool write, bool trackSubpage) {
    const auto page = pageOf(address);
    const auto faultOffset = static_cast<std::uint16_t>(address & (PageBytes - 1u));
    auto* current = host.load(std::memory_order_acquire);
    if (current == nullptr) return false;
    if (current->ImagePage(page)) (write ? imageWriteFaults : imageFaults).fetch_add(1, std::memory_order_relaxed);
    const std::array<std::uint16_t, 1> singleOffset{faultOffset};
    const auto directOffsets = trackSubpage ? std::span<const std::uint16_t>(singleOffset) : std::span<const std::uint16_t>{};
    const bool opens = opensOwnedReads;
    if (opens || current->Bypass() || std::this_thread::get_id() == resolverThread) {
        if (!opens && std::this_thread::get_id() != resolverThread && written.Pending(page, PageBytes) <= current->Completed()) {
            bypassLanded.fetch_add(1, std::memory_order_relaxed);
            return resolvePage(page, write, directOffsets);
        }
        auto* bypassView = current->PatientView(page, PageBytes);
        MemoryCoreHold lock(mutex);
        if (pages.StateOf(page) == PageState::GpuOwned) openWithPreImage(page, bypassView);
        faultsBypassed.fetch_add(1, std::memory_order_relaxed);
        return true;
    }
    const bool pendingAtPark = written.Pending(page, PageBytes) > current->Completed();
    if (!pendingAtPark) {
        const auto started = std::chrono::steady_clock::now();
        const bool opened = resolvePage(page, write, directOffsets);
        if (opened) faultsResolved.fetch_add(1, std::memory_order_relaxed);
        const auto spent = static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - started).count());
        parkNanoseconds.fetch_add(spent, std::memory_order_relaxed);
        ThreadParkedNanoseconds() += spent;
        return opened;
    }
    Parked request{page, write, false, false, faultOffset, trackSubpage};
    std::unique_lock lock(parkMutex);
    if (!resolverStarted || resolverStop) {
        lock.unlock();
        return resolvePage(page, write, directOffsets);
    }
    parked.push_back(&request);
    faultsParked.fetch_add(1, std::memory_order_relaxed);
    parkSignal.notify_all();
    const auto site = FaultSites::PendingSite();
    const auto parkStarted = std::chrono::steady_clock::now();
    for (int waited = 0; !parkSignal.wait_for(lock, std::chrono::seconds(2), [&] { return request.done; }); waited += 2) {
        if (waited == 0) WriteFaultMessage("[recode-park] %s fault on page 0x%llx from %s has waited 2 s for the fault resolver; %zu faults parked\n", write ? "write" : "read", static_cast<unsigned long long>(page), FaultSites::Describe(site).c_str(), parked.size());
    }
    const auto parked = static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - parkStarted).count());
    parkNanoseconds.fetch_add(parked, std::memory_order_relaxed);
    ThreadParkedNanoseconds() += parked;
    return request.opened;
}

void MemoryCore::resolverLoop() {
    AgcDriver::DriverDetail::NameDriverThread("rc owned faults");
    std::unique_lock lock(parkMutex);
    std::vector<Parked*> coalesced;
    for (;;) {
        parkSignal.wait(lock, [&] { return resolverStop || !parked.empty(); });
        if (resolverStop) {
            for (auto* request : parked) {
                request->opened = false;
                request->done = true;
            }
            parked.clear();
            parkSignal.notify_all();
            return;
        }
        std::size_t pick = 0;
        if (parked.size() > 1u) {
            if (auto* current = host.load(std::memory_order_acquire); current != nullptr) {
                const auto completed = current->Completed();
                if (written.Pending(parked[0]->page, PageBytes) > completed) {
                    for (std::size_t i = 1u; i < parked.size(); ++i) {
                        if (written.Pending(parked[i]->page, PageBytes) <= completed) {
                            pick = i;
                            break;
                        }
                    }
                }
            }
        }
        auto* request = parked[pick];
        parked.erase(parked.begin() + static_cast<std::ptrdiff_t>(pick));
        coalesced.clear();
        coalesced.push_back(request);
        std::array<std::uint16_t, 16> offsets{};
        std::size_t offsetCount = 0u;
        bool allTrackSubpage = request->trackSubpage;
        if (request->trackSubpage) offsets[offsetCount++] = request->faultOffset;
        bool anyWrite = request->write;
        for (auto it = parked.begin(); it != parked.end();) {
            if ((*it)->page == request->page) {
                anyWrite = anyWrite || (*it)->write;
                allTrackSubpage = allTrackSubpage && (*it)->trackSubpage;
                if (allTrackSubpage) {
                    const auto off = (*it)->faultOffset;
                    bool seen = false;
                    for (std::size_t k = 0; k < offsetCount; ++k) {
                        if ((offsets[k] & ~std::uint16_t{3}) == (off & ~std::uint16_t{3})) {
                            seen = true;
                            break;
                        }
                    }
                    if (!seen && offsetCount < offsets.size()) offsets[offsetCount++] = off;
                }
                coalesced.push_back(*it);
                it = parked.erase(it);
            } else {
                ++it;
            }
        }
        lock.unlock();
        const bool opened = resolvePage(request->page, anyWrite, allTrackSubpage ? std::span<const std::uint16_t>(offsets.data(), offsetCount) : std::span<const std::uint16_t>{});
        if (opened) faultsResolved.fetch_add(coalesced.size(), std::memory_order_relaxed);
        lock.lock();
        for (auto* item : coalesced) {
            item->opened = opened;
            item->done = true;
        }
        parkSignal.notify_all();
    }
}

bool MemoryCore::GpuWritesPending(std::uint64_t address, std::uint64_t size) const {
    if (size == 0 || !written.Any(address, size)) return false;
    auto* current = host.load(std::memory_order_acquire);
    if (current == nullptr) return false;
    return written.Pending(address, size) > current->Completed();
}

std::uint64_t MemoryCore::WriterAwaited(std::uint64_t address) const {
    const auto page = pageOf(address);
    auto* current = host.load(std::memory_order_acquire);
    if (current == nullptr || pages.StateOf(page) != PageState::GpuOwned) return 0;
    const auto serial = written.Pending(page, PageBytes);
    return serial > current->Completed() ? serial : 0;
}

bool MemoryCore::LandsLater(std::uint64_t address, std::uint64_t size) {
    if (size == 0 || !written.Any(address, size)) return false;
    MemoryCoreHold lock(mutex);
    return std::ranges::any_of(written.In(address, size), [&](const WrittenRange& piece) {
        for (auto page = pageOf(piece.begin); page < piece.end; page += PageBytes) {
            if (pages.StateOf(page) != PageState::GpuOwned && !preImages.contains(page)) return true;
        }
        return false;
    });
}

bool MemoryCore::SettleGpuWrites(std::uint64_t address, std::uint64_t size) {
    if (size == 0 || !written.Any(address, size)) return true;
    auto* current = host.load(std::memory_order_acquire);
    if (current == nullptr) return false;
    const auto serial = written.Pending(address, size);
    if (current->Completed() < serial && !current->WaitFor(serial)) return false;
    FlushGpuWrites(address, size);
    if (written.Any(address, size)) {
        const auto end = size > std::numeric_limits<std::uint64_t>::max() - address ? std::numeric_limits<std::uint64_t>::max() : address + size;
        const auto firstPage = pageOf(address);
        const auto lastPage = pageOf(end - 1u);
        const auto span = (lastPage - firstPage) <= std::numeric_limits<std::uint64_t>::max() - PageBytes ? (lastPage - firstPage) + PageBytes : std::numeric_limits<std::uint64_t>::max() - firstPage;
        bool cleared = false;
        {
            MemoryCoreHold lock(mutex);
            if (pages.ClearUnchangedOpen(firstPage, span)) {
                cleared = true;
                unchangedOpenRevocations.fetch_add(1, std::memory_order_relaxed);
                for (auto page = firstPage; page <= lastPage; page += PageBytes) {
                    watchedUnchangedDwords.erase(page);
                    if (page > std::numeric_limits<std::uint64_t>::max() - PageBytes) break;
                }
            }
        }
        if (cleared) {
            FlushGpuWrites(address, size);
            if (written.Any(address, size)) {
                const auto snapshot = written.Capture(current->Completed());
                if (written.Pending(address, size) <= snapshot.completed) {
                    std::vector<std::byte> mirror(static_cast<std::size_t>(size));
                    if (timedReadMirror(*current, address, mirror)) {
                        const auto generation = GuestAllocations::GuestAllocationsGeneration_nid_postfix();
                        const auto mappingBefore = current->CurrentMapping();
                        auto* view = current->PatientView(address, static_cast<std::size_t>(size));
                        MemoryCoreHold lock(mutex);
                        if (view != nullptr && current->CurrentMapping() == mappingBefore) {
                            if (auto retirement = written.TakeForRead(address, size, snapshot)) {
                                landGpuWriteThrough(address, view, mirror, snapshot.completed, generation);
                            }
                        }
                    }
                }
            }
        }
    }
    return !written.Any(address, size);
}

bool MemoryCore::TryReadUnwrittenOwned(std::uint64_t address, void* destination, std::size_t size) const {
    if (size == 0u || destination == nullptr || address + size < address) return false;
    auto* current = host.load(std::memory_order_acquire);
    if (current == nullptr) return false;
    if (written.Any(address, size)) return false;
    const auto mappingBefore = current->CurrentMapping();
    const auto landSeqBefore = viewWriteSeq.load(std::memory_order_acquire);
    if (viewWriteActive.load(std::memory_order_acquire) != 0u) return false;
    const auto wfBefore = writeFaultEpoch.load(std::memory_order_acquire);
    const auto end = address + size;
    for (auto page = pageOf(address); page < end; page += PageBytes) {
        const auto state = pages.StateOf(page);
        if (state != PageState::GpuOwned && state != PageState::CpuClean && state != PageState::CpuDirty) return false;
    }
    auto* view = current->View(address, size);
    if (view == nullptr) return false;
    if (!tryCopyGuest(reinterpret_cast<std::uintptr_t>(view), destination, size)) return false;
    std::atomic_thread_fence(std::memory_order_acquire);
    if (host.load(std::memory_order_acquire) != current) return false;
    if (current->CurrentMapping() != mappingBefore) return false;
    if (viewWriteActive.load(std::memory_order_acquire) != 0u || viewWriteSeq.load(std::memory_order_acquire) != landSeqBefore) return false;
    if (writeFaultEpoch.load(std::memory_order_acquire) != wfBefore) return false;
    if (written.Any(address, size)) return false;
    for (auto page = pageOf(address); page < end; page += PageBytes) {
        const auto state = pages.StateOf(page);
        if (state != PageState::GpuOwned && state != PageState::CpuClean && state != PageState::CpuDirty) return false;
    }
    unwrittenOwnedReads.fetch_add(1u, std::memory_order_relaxed);
    return true;
}

bool MemoryCore::PrepareHostRead(std::uint64_t address, std::uint64_t size) {
    if (size == 0 || pages.NoGpuOwnedIn(address, size)) return true;
    if (address + size < address) return false;
    FlushGpuWrites(address, size);
    const auto end = address + size;
    // Not under the core mutex: HandleFault takes it itself and may wait for the writer.
    for (auto page = pageOf(address); page < end; page += PageBytes) {
        if (pages.StateOf(page) == PageState::GpuOwned) {
            if (!handleFault(page, false, false)) return false;
        }
    }
    return true;
}

}
