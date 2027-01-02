#include "prx/libSceAgcDriver/Unified/src/MemoryCore/Shared.hpp"

namespace AgcDriver::Unified {

namespace {

std::uint64_t since(std::chrono::steady_clock::time_point start) {
    return static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - start).count());
}

}

std::uint64_t MemoryCore::firstWriteEpoch() const {
    return recordingEpoch().Get() == 0u ? busyCheckEpoch.load(std::memory_order_acquire) : std::uint64_t{0};
}

bool MemoryCore::HandleFault(std::uint64_t address, bool write) {
    return handleFault(address, write, true);
}

bool MemoryCore::handleFault(std::uint64_t address, bool write, bool trackSubpage) {
    if (probeReadDepth() != 0u) return false;
    if (CoreMutex::HeldByThisThread()) return declined(address, write, PageState::Untracked, "while this thread already holds the memory core's lock");
    const auto entered = std::chrono::steady_clock::now();
    const auto writeEpoch = write ? firstWriteEpoch() : std::uint64_t{0};
    std::optional<RaisesHeld> raises;
    if (write) raises.emplace();
    if (write && pages.BeginWriteFault(address, writeEpoch)) {
        writeFaultEpoch.fetch_add(1, std::memory_order_release);
        const auto page = address & ~(PageBytes - 1);
        if (isSharedPage(page)) sharedFaults.fetch_add(1, std::memory_order_relaxed);
        keepOpenedImage(page);
        Downgrades::WatchTouch("a CPU write fault", page, PageBytes);
        Events::Shared().NoteCpuFound(page, PageBytes, "write faults");
        faultTableNanoseconds.fetch_add(since(entered), std::memory_order_relaxed);
        const auto grown = pages.GrowWriteFault(address, writeEpoch);
        bool held = false;
        const auto protectStart = std::chrono::steady_clock::now();
        auto first = page;
        auto last = page + PageBytes;
        for (const auto& run : grown) {
            if (run.address + run.size == first) first = run.address;
            else if (run.address == last) last = run.address + run.size;
        }
        protector.Open(first, last - first, &held);
        if (held && (first != page || last != page + PageBytes)) {
            held = false;
            protector.Open(page, PageBytes, &held);
        }
        pages.EndWriteFault(address);
        for (const auto& run : grown) {
            if (run.address < first || run.address >= last) protector.Open(run.address, run.size);
        }
        pages.EndGrow(grown);
        writeFaultEpoch.fetch_add(1, std::memory_order_release);
        faultProtectNanoseconds.fetch_add(since(protectStart), std::memory_order_relaxed);
        writesOpened.fetch_add(1, std::memory_order_relaxed);
        lockFreeWrites.fetch_add(1, std::memory_order_relaxed);
        return !held || declined(address, write, PageState::CpuClean, "opened without the lock, but a mapped view holds the page read-only");
    }
    raises.reset();
    if (write && pages.WaitOpening(address)) {
        staleFaults.fetch_add(1, std::memory_order_relaxed);
        return true;
    }
    MemoryCoreTimedMutex timedMutex(mutex);
    std::unique_lock lock(timedMutex);
    faultLockNanoseconds.fetch_add(since(entered), std::memory_order_relaxed);
    const auto state = pages.StateOf(address);
    if (state == PageState::Untracked || state == PageState::Reserved) {
        foreignFaults.fetch_add(1, std::memory_order_relaxed);
        return declined(address, write, state, "the page is not tracked");
    }
    if (state == PageState::GpuOwned) {
        gpuOwnedFaults.fetch_add(1, std::memory_order_relaxed);
        lock.unlock();
        if (!ReadbackAhead::CensusOn()) return resolveOwnedFault(address, write, trackSubpage);
        const auto parkStarted = std::chrono::steady_clock::now();
        const bool resolved = resolveOwnedFault(address, write, trackSubpage);
        ReadbackAhead::NoteFault(address, write, since(parkStarted));
        return resolved;
    }
    if (!write) {
        if (host.load(std::memory_order_acquire) == nullptr || !Protector::Readable(address)) return declined(address, write, state, "a read of a page that is not readable");
        staleFaults.fetch_add(1, std::memory_order_relaxed);
        return true;
    }
    if (state != PageState::CpuClean) {
        staleFaults.fetch_add(1, std::memory_order_relaxed);
        pages.AwaitOpenings(address, 1u);
        pages.NoteWriteProof(address);
        Events::Shared().NoteCpuFound(address & ~(PageBytes - 1), PageBytes, "write faults");
        const ProtectionChange reopen{address & ~(PageBytes - 1), PageBytes, Protection::ReadWrite};
        bool held = false;
        const bool applied = protector.Apply(std::span(&reopen, 1), &held) == 1;
        if (pages.HasBusyIn(reopen.address, reopen.size)) {
            pages.ClearBusyChecked(reopen.address, reopen.size);
            BumpStateEpoch();
        }
        writeFaultEpoch.fetch_add(1, std::memory_order_release);
        return (applied && !held) || declined(address, write, state, applied ? "reopened, but a mapped view holds the page read-only" : "the protection call to reopen the page failed");
    }
    std::vector<ProtectionChange> changes;
    const auto tableStart = std::chrono::steady_clock::now();
    if (!pages.HandleWrite(address, changes)) return declined(address, write, state, "the page table refused the write");
    consumeEpoch.fetch_add(1, std::memory_order_release);
    writeFaultEpoch.fetch_add(1, std::memory_order_release);
    Downgrades::WatchTouch("a CPU write fault", address & ~(PageBytes - 1), PageBytes);
    Events::Shared().NoteCpuFound(address & ~(PageBytes - 1), PageBytes, "write faults");
    faultTableNanoseconds.fetch_add(since(tableStart), std::memory_order_relaxed);
    if (isSharedPage(address & ~(PageBytes - 1u))) sharedFaults.fetch_add(1, std::memory_order_relaxed);
    if (anySharedPage()) {
        for (const auto& change : changes) {
            for (auto page = change.address; page < change.address + change.size; page += PageBytes) keepSharedPreImage(page);
        }
    }
    bool held = false;
    const auto protectStart = std::chrono::steady_clock::now();
    protector.Apply(changes, &held);
    if (held) {
        held = false;
        protector.Open(address & ~(PageBytes - 1), PageBytes, &held);
    }
    consumeEpoch.fetch_add(1, std::memory_order_release);
    writeFaultEpoch.fetch_add(1, std::memory_order_release);
    faultProtectNanoseconds.fetch_add(since(protectStart), std::memory_order_relaxed);
    writesOpened.fetch_add(1, std::memory_order_relaxed);
    return !held || declined(address, write, state, "opened, but a mapped view holds the page read-only");
}

}
