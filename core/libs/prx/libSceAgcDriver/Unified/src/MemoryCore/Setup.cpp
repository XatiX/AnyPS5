#include "prx/libSceAgcDriver/Execution/include/GuestMemory.hpp"
#include "prx/libSceAgcDriver/Unified/src/MemoryCore/Shared.hpp"

namespace AgcDriver::Unified {

namespace {

void reportDeclinedFaults() noexcept {
    const auto count = declinedCount.load(std::memory_order_relaxed);
    std::fprintf(stderr, "[recode-memory] faults the memory core declined: %llu; the last ones, in no order:\n", static_cast<unsigned long long>(count));
    for (const auto& entry : declinedFaults) {
        const char* reason = entry.reason.load(std::memory_order_acquire);
        if (reason == nullptr) continue;
        std::fprintf(stderr, "[recode-memory]   %s of 0x%llx, page state %u: %s\n", entry.write.load(std::memory_order_relaxed) ? "write" : "read", static_cast<unsigned long long>(entry.address.load(std::memory_order_relaxed)), entry.state.load(std::memory_order_relaxed), reason);
    }
}

bool handleGuestFault(std::uintptr_t address, bool write) {
    if (probeReadDepth() != 0u) return false;
    if (landingCount.load(std::memory_order_relaxed) != 0u && landing) return declined(address, write, PageState::Untracked, "inside the core's own landing copy (state not read)");
    if (CoreMutex::HeldByThisThread()) return declined(address, write, PageState::Untracked, "while this thread already holds the memory core's lock");
    const auto start = std::chrono::steady_clock::now();
    const bool handled = MemoryCore::Get().HandleFault(address, write);
    faultCalls.fetch_add(1, std::memory_order_relaxed);
    faultNanoseconds.fetch_add(static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - start).count()), std::memory_order_relaxed);
    return handled;
}

bool prepareGuestHostWrite(std::uintptr_t address, std::size_t bytes) {
    MemoryCore::Get().NoteHostWriteBegin(address, bytes);
    return MemoryCore::Get().PrepareHostWrite(address, bytes);
}

#ifdef __linux__
void notifyGuestHostWrite(std::uintptr_t address, std::size_t bytes) {
    static_cast<void>(prepareGuestHostWrite(address, bytes));
}
#endif

[[maybe_unused]] bool tryPrepareGuestHostWrite(std::uintptr_t address, std::size_t bytes) {
    MemoryCore::Get().NoteHostWriteBegin(address, bytes);
    return MemoryCore::Get().TryPrepareHostWrite(address, bytes);
}

[[maybe_unused]] void finishGuestHostWrite(std::uintptr_t address, std::size_t bytes) {
    MemoryCore::Get().FinishHostWrite(address, bytes);
}

void landBeforeUnmap(std::uintptr_t address, std::size_t bytes) {
    MemoryCore::Get().LandBeforeUnmap(address, bytes);
}

}

MemoryCore& MemoryCore::Get() {
    static MemoryCore& core = *new MemoryCore();
    return core;
}

bool MemoryCore::Install() {
    pages.SetHasher(&MemoryCore::readableHash);
    pages.SetWindowed(true);
    pages.SetSleeping(RouteMemory::SleepsUnread(), {.worthwhilePages = 1024u, .afterWrites = 2});
    pages.SetWakeNote([](std::uint64_t address) { Events::Shared().NoteCpuFound(address, PageBytes, "a page that woke"); });
    Events::Shared().AskAbout(RouteMemory::SleepsUnread() ? &pages : nullptr);
    FaultSites::Install();
    LibcRegisterFailureReport_nid_no_patch(reportDeclinedFaults);
    GuestArena::GuestArenaSetGpuUnmapHook_nid_no_patch(landBeforeUnmap);
#ifdef _WIN32
    static_cast<void>(ensureProbeTlsSlot());
    if (!GuestArena::GuestArenaSetGpuFaultHandler_nid_no_patch(handleGuestFault)) return false;
    GuestMemory::TrackWritesOnceRead();
    GuestArena::GuestArenaSetGpuHostWriteGate_nid_no_patch(prepareGuestHostWrite);
    GuestArena::GuestArenaSetGpuHostWriteFastHook_nid_no_patch(tryPrepareGuestHostWrite);
    GuestArena::GuestArenaSetGpuHostWriteDoneHook_nid_no_patch(finishGuestHostWrite);
    protector.Track(GuestArena::GuestArenaTrackProtect_nid_no_patch);
    return true;
#else
    if (!GuestArena::GuestArenaSetGpuFaultHandler_nid_no_patch(handleGuestFault)) return false;
    GuestArena::GuestArenaSetGpuHostWriteGate_nid_no_patch(prepareGuestHostWrite);
#ifdef __linux__
    GuestArena::GuestArenaSetGpuHostWriteHook_nid_no_patch(notifyGuestHostWrite);
    GuestArena::GuestArenaSetGpuHostWriteDoneHook_nid_no_patch(finishGuestHostWrite);
    protector.Track(GuestArena::GuestArenaTrackProtect_nid_no_patch);
    protector.KeepStacksDirty(pages, GuestArena::GuestArenaStackIn_nid_postfix, [this] {
        BumpConsumeEpoch();
        writeFaultEpoch.fetch_add(1, std::memory_order_release);
    });
    if (GuestArena::GuestArenaFastHostWrites_nid_no_patch()) GuestArena::GuestArenaSetGpuHostWriteFastHook_nid_no_patch(tryPrepareGuestHostWrite);
#endif
    return true;
#endif
}

void MemoryCore::AdvanceFrame() {
    const auto frame = watchFrame.fetch_add(1, std::memory_order_relaxed) + 1u;
    readableGen.fetch_add(1, std::memory_order_release);
    static_cast<void>(BumpCheckEpoch());
    pages.AdvanceFrame();
    if ((frame & 7u) == 0u && pages.AnyWatched()) {
        MemoryCoreHold lock(mutex);
        const auto demoted = pages.DemoteIdleWatched(frame, 3600u);
        if (!demoted.empty()) {
            protector.Apply(demoted);
            reopenRacedDirty(demoted);
            std::vector<DirtyRange> runs;
            runs.reserve(demoted.size());
            for (const auto& change : demoted) runs.push_back({change.address, change.size});
            std::vector<DirtyRange> watchedRanges;
            std::vector<ProtectionChange> fallbackRearm;
            pollWatchedRuns(runs, watchedRanges, fallbackRearm);
            if (!watchedRanges.empty()) {
                std::vector<ProtectionChange> dirtyChanges;
                for (const auto& range : watchedRanges) {
                    const auto stop = range.address + range.size;
                    for (auto page = range.address & ~(PageBytes - 1u); page < stop; page += PageBytes) {
                        static_cast<void>(pages.HandleWrite(page, dirtyChanges));
                    }
                }
                if (!dirtyChanges.empty()) protector.Apply(dirtyChanges);
            }
        }
    }
    return;
}

void MemoryCore::Uninstall() {
    GuestArena::GuestArenaSetGpuUnmapHook_nid_no_patch(nullptr);
    GuestArena::GuestArenaSetGpuHostWriteDoneHook_nid_no_patch(nullptr);
    GuestArena::GuestArenaSetGpuHostWriteFastHook_nid_no_patch(nullptr);
    GuestArena::GuestArenaSetGpuHostWriteGate_nid_no_patch(nullptr);
    GuestArena::GuestArenaSetGpuHostWriteHook_nid_no_patch(nullptr);
    GuestArena::GuestArenaSetGpuFaultHandler_nid_no_patch(nullptr);
#if defined(_WIN32) || defined(__linux__)
    protector.Track(nullptr);
#endif
}

void MemoryCore::Register(std::uint64_t address, std::uint64_t size) {
    if (size == 0u || pages.RegisteredIn(address, size)) return;
    MemoryCoreHold lock(mutex);
    const CleaningScope cleaning(*this);
    auto changes = pages.Register(address, size);
    if (changes.empty()) return;
    tryPromoteToWatch(changes);
    protector.Apply(changes);
    consumeEpoch.fetch_add(1, std::memory_order_release);
    writeFaultEpoch.fetch_add(1, std::memory_order_release);
}

void MemoryCore::Reserve(std::uint64_t address, std::uint64_t size) {
    if (!pages.NeedsReserve(address, size)) return;
    readableGen.fetch_add(1, std::memory_order_release);
    pages.Reserve(address, size);
}

void MemoryCore::MakeResident(std::uint64_t address, std::uint64_t size) {
    if (!pages.HasReserved(address, size)) return;
    MemoryCoreHold lock(mutex);
    auto changes = pages.MakeResident(address, size);
    tryPromoteToWatch(changes);
    protector.Apply(changes);
    consumeEpoch.fetch_add(1, std::memory_order_release);
    writeFaultEpoch.fetch_add(1, std::memory_order_release);
}

void MemoryCore::LandBeforeUnmap(std::uint64_t address, std::uint64_t size) {
    auto* current = host.load(std::memory_order_acquire);
    if (current == nullptr || current->Bypass() || CoreMutex::HeldByThisThread()) return;
    FlushGpuWrites(address, size);
}

void MemoryCore::Unregister(std::uint64_t address, std::uint64_t size) {
    if (size == 0u) return;
    MemoryCoreHold lock(mutex);
    readableGen.fetch_add(1, std::memory_order_release);
    if (const auto changes = pages.Unregister(address, size); !changes.empty()) protector.Apply(changes);
    const auto startPage = address & ~(PageBytes - 1u);
    const auto endPage = (address + std::min(size, std::numeric_limits<std::uint64_t>::max() - address) + PageBytes - 1u) & ~(PageBytes - 1u);
    const auto eraseIn = [&](auto& map) {
        if (map.empty()) return;
        const auto pageCount = endPage > startPage ? (endPage - startPage) / PageBytes : 0u;
        if (pageCount <= map.size()) {
            for (auto page = startPage; page < endPage; page += PageBytes) map.erase(page);
        } else {
            std::erase_if(map, [&](const auto& entry) { return entry.first >= startPage && entry.first < endPage; });
        }
    };
    eraseIn(landedPages);
    eraseIn(preImages);
    activePreImages.store(preImages.size(), std::memory_order_release);
    eraseIn(sharedImages());
    eraseIn(landedInShared);
    if (endPage > startPage) written.Discard(startPage, endPage - startPage);
    ForgetBusy(address, size);
    consumeEpoch.fetch_add(1, std::memory_order_release);
    writeFaultEpoch.fetch_add(1, std::memory_order_release);
    BumpStateEpoch();
}

}
