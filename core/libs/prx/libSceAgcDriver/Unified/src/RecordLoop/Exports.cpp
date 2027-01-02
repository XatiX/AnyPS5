#include "prx/libSceAgcDriver/Unified/src/RecordLoop/Runner.hpp"

namespace AgcDriver::Unified::Loop {

namespace {

constexpr auto SectionClaimLimit = std::chrono::milliseconds(100);

void reportGpuSections(GpuSections& sections) {
    const auto now = TickClock::now();
    if (now - sections.reported < std::chrono::seconds(10)) return;
    sections.reported = now;
    std::fprintf(stderr, "[recode-present] (10 s): %llu present sections run by the record loop, %llu under the GPU mutex on the presenter (no runner took them within %lld ms); waited %.1f ms, longest %.2f ms\n", static_cast<unsigned long long>(sections.onLoop), static_cast<unsigned long long>(sections.onCaller), static_cast<long long>(SectionClaimLimit.count()), sections.waitedMs, sections.maxWaitedMs);
    sections.onLoop = 0;
    sections.onCaller = 0;
    sections.waitedMs = 0.0;
    sections.maxWaitedMs = 0.0;
}

bool runGpuSectionOnLoop(void (*run)(void*), void* context) {
    if (GuestMemory::GpuMutex().HeldByThisThread() || RecordMutex().HeldByThisThread()) return false;
    auto& sections = gpuSections();
    GpuSection section{run, context};
    const auto began = TickClock::now();
    std::unique_lock lock(sections.mutex);
    const auto refuse = [&] {
        sections.onCaller++;
        reportGpuSections(sections);
        return false;
    };
    if (!sections.changed.wait_for(lock, SectionClaimLimit, [&] { return sections.pending == nullptr; })) return refuse();
    sections.pending = &section;
    sections.waiting.store(true, std::memory_order_release);
    if (Waits::Enabled()) Wake();
    if (!sections.changed.wait_for(lock, SectionClaimLimit, [&] { return sections.pending != &section; })) {
        sections.pending = nullptr;
        sections.waiting.store(false, std::memory_order_relaxed);
        return refuse();
    }
    sections.changed.wait(lock, [&] { return section.finished; });
    const auto waited = std::chrono::duration<double, std::milli>(TickClock::now() - began).count();
    sections.onLoop++;
    sections.waitedMs += waited;
    sections.maxWaitedMs = std::max(sections.maxWaitedMs, waited);
    reportGpuSections(sections);
    lock.unlock();
    if (section.error) std::rethrow_exception(section.error);
    return true;
}

std::mutex runnersMutex;
std::array<std::atomic<std::uint64_t>, 4> ensuredQueues{};

}

#ifdef AGC_LABEL_SEQUENCE_TEST
void StoreAroundLandingForTest(const Graphics::Context& context, std::uint64_t progress, std::uint64_t release, bool prime, std::function<void()> landing) {
    std::lock_guard lock(RecordMutex());
    Runner runner(0);
    if (prime) runner.StoreForTest(context, progress, 1);
    Record::LandAfterBatch(*context.recorder, std::move(landing));
    runner.StoreForTest(context, progress, 2);
    runner.StoreForTest(context, release, 1);
}

void StoreLabelSequenceForTest(const Graphics::Context& context, std::uint64_t address, std::span<const std::uint32_t> queues) {
    std::lock_guard lock(RecordMutex());
    std::map<std::uint32_t, Runner> runners;
    std::uint32_t value = 0;
    for (const auto queue : queues) runners.try_emplace(queue, queue).first->second.StoreForTest(context, address, ++value);
}
#endif

void SetInterruptHook(InterruptHook hook, void* owner) {
    static Hook held;
    held.hook = hook;
    held.owner = owner;
    interruptHook.store(&held, std::memory_order_release);
}

void SetCompletionHook(CompletionHook hook, void* owner) {
    static const CompletedHook held{hook, owner};
    completionHook.store(&held, std::memory_order_release);
}

void SetParkedStallHook(void (*hook)(bool stalled)) {
    parkedStallHook.store(hook, std::memory_order_release);
}

void HandFlip(std::uint32_t queue, std::uint64_t submission, std::uint32_t packetOffset, std::function<void()> release) {
    auto& shared = flipHandOver();
    const FlipKey key{queue, submission, packetOffset};
    {
        std::lock_guard lock(shared.mutex);
        if (shared.reached.erase(key) == 0u) {
            shared.handed.emplace(key, std::move(release));
            return;
        }
    }
    totals().flipsReleasedByWorker.fetch_add(1, std::memory_order_relaxed);
    runFlipRelease(release);
}

void NoteRefreshedSegment(std::uint32_t queue, std::uint64_t submission, std::size_t offset) {
    const auto seen = totals().refreshedSegments.fetch_add(1, std::memory_order_relaxed);
    if (seen < 8u) std::fprintf(stderr, "[recode-segments] queue 0x%x submission %llu: the indirect buffer at offset %zu changed after its submission was copied and is read again where it runs%s\n", queue, static_cast<unsigned long long>(submission), offset, OwnsLoop() ? "; the record loop ran the copy decoded at submission" : "");
}

void Ensure(std::uint32_t queue) {
    if (queue < 256u && ((ensuredQueues[queue >> 6u].load(std::memory_order_acquire) >> (queue & 63u)) & 1u) != 0u) return;
    std::lock_guard lock(runnersMutex);
    if (runners.contains(queue)) {
        if (queue < 256u) ensuredQueues[queue >> 6u].fetch_or(std::uint64_t{1} << (queue & 63u), std::memory_order_release);
        return;
    }
    runners.emplace(queue, std::thread());
    ensureShared(queue);
    GuestMemory::SetGpuSectionRunner(&runGpuSectionOnLoop);
    if (queue < 256u) ensuredQueues[queue >> 6u].fetch_or(std::uint64_t{1} << (queue & 63u), std::memory_order_release);
}

bool Takes(std::span<const std::uint32_t> packet, std::uint32_t opcode, std::uint32_t queue) {
    if (!OwnsLoop() || packet.empty()) return false;
    try {
        if (Pm4::DrawOpcode(opcode)) return true;
        switch (opcode) {
            case 0x15: case 0x16: return true;
            case 0x3c: case 0x93:
                static_cast<void>(Pm4::DecodeWait(packet));
                return true;
            case 0x37:
                if (Pm4::CopyDataToRegister(packet)) return false;
                return Pm4::DecodeLabelWrite(packet).has_value();
            case 0x49: return true;
            case 0x40:
                if (packet.size() >= 6u && Pm4::CopyDataToRegister(packet)) return false;
                return !Pm4::DecodeStores(packet).empty();
            case 0x50: case 0x83: return true;
            case 0x22: case 0x3f: return true;
            case 0x46: case 0x58: return true;
            default: return false;
        }
    } catch (const std::exception&) {
        return false;
    }
}

bool Passed(std::uint32_t queue, std::uint64_t submission, std::uint32_t packetOffset) {
    auto& progress = progressFor(queue);
    std::lock_guard lock(progress.mutex);
    return reached(progress, submission, packetOffset);
}

bool WaitCaughtUp(std::chrono::milliseconds limit) {
    const auto until = TickClock::now() + limit;
    struct Snapshot {
        std::uint32_t queue = 0;
        Progress* progress = nullptr;
        std::uint64_t pushed = 0;
    };
    std::vector<Snapshot> all;
    {
        std::lock_guard lock(progressMutex);
        for (const auto& [queue, progress] : progresses) all.push_back({queue, progress.get(), 0});
    }
    for (auto& entry : all) entry.pushed = QueueFor(entry.queue).Counts().pushed;
    for (;;) {
        bool pending = false;
        for (const auto& entry : all) {
            const std::string_view stage = entry.progress->stage.load(std::memory_order_relaxed);
            if (stage == "waiting on memory") continue;
            const auto popped = QueueFor(entry.queue).Popped();
            if (popped < entry.pushed || (popped == entry.pushed && entry.progress->busySince.load(std::memory_order_acquire) != 0)) {
                pending = true;
                break;
            }
        }
        if (!pending) return true;
        if (TickClock::now() >= until) {
            static std::atomic<std::uint32_t> reports{0};
            if (reports.fetch_add(1, std::memory_order_relaxed) < 20u) {
                for (const auto& entry : all) {
                    std::fprintf(stderr, "[recode-catch-up] queue 0x%x stage %s popped %llu of %llu pushed at entry, busy %d\n", entry.queue, std::string(entry.progress->stage.load(std::memory_order_relaxed)).c_str(), static_cast<unsigned long long>(QueueFor(entry.queue).Popped()), static_cast<unsigned long long>(entry.pushed), entry.progress->busySince.load(std::memory_order_acquire) != 0 ? 1 : 0);
                }
            }
            return false;
        }
        std::this_thread::sleep_for(std::chrono::microseconds(250));
    }
}

bool WaitPassed(std::uint32_t queue, std::uint64_t submission, std::uint32_t packetOffset, std::chrono::milliseconds limit) {
    auto& progress = progressFor(queue);
    std::unique_lock lock(progress.mutex);
    if (reached(progress, submission, packetOffset)) return true;
    progress.waiters.fetch_add(1, std::memory_order_acq_rel);
    struct ClearWaiter {
        std::atomic<std::uint32_t>& count;
        ~ClearWaiter() { count.fetch_sub(1, std::memory_order_release); }
    } clearWaiter{progress.waiters};
    return progress.advanced.wait_for(lock, limit, [&] { return reached(progress, submission, packetOffset); });
}

LoopCounts Counts() {
    const auto& held = totals();
    return {held.draws.load(), held.dispatches.load(), held.refused.load(), held.labels.load(), held.labelsAtOnce.load(), held.interrupts.load(), held.waits.load(), held.waitsFromTable.load(), held.waitsFromGuest.load(), held.waitPolls.load(), held.copies.load(), held.copiesOnCpu.load(), held.flips.load(), held.waitsFromOwnStores.load(), held.countersSent.load(), held.waitsHandedOver.load(), held.waitsReachedLate.load()};
}

bool KeepsRecorder() {
    return RouteOn();
}

bool LabelPending(std::uint64_t address, std::uint64_t bytes) {
    return LabelsPending(address, bytes);
}

void RequestSubmit(std::uint64_t serial) {
    if (ResidencyService::Get().BindFailure() != VK_SUCCESS) return;
    auto& requested = submitRequest();
    auto current = requested.load(std::memory_order_acquire);
    while (current < serial && !requested.compare_exchange_weak(current, serial, std::memory_order_acq_rel)) {
    }
    if (Waits::Enabled()) Wake();
}

void NoteMemoryCollected() {
    if (Waits::Enabled()) Wake();
    notifyLabelWaiters();
}

void PrintRecentWaits() {
    auto& history = waitHistory();
    std::lock_guard lock(history.mutex);
    for (const auto& [queue, entry] : history.rings) {
        const auto& [ring, next] = entry;
        for (std::size_t index = 0; index < ring.size(); ++index) {
            const auto& note = ring[(next + index) % ring.size()];
            if (note.address == 0u) continue;
            if (note.source == 'r' || note.source == 's') {
                std::fprintf(stderr, "[recode-hang-guard] %.3f s queue 0x%x submission %llu offset %u opcode 0x%llx %s at 0x%llx: %s\n", note.at, queue, static_cast<unsigned long long>(note.submission), note.offset, static_cast<unsigned long long>(note.reference), note.function == 100u ? "COND_EXEC" : "predication", static_cast<unsigned long long>(note.address), note.source == 'r' ? "runs" : "skipped");
                continue;
            }
            std::fprintf(stderr, "[recode-hang-wait] %.3f s queue 0x%x submission %llu offset %u at 0x%llx function %u ref 0x%llx mask 0x%llx passed by %s (guest 0x%llx) after %.3f s\n", note.at, queue, static_cast<unsigned long long>(note.submission), note.offset, static_cast<unsigned long long>(note.address), note.function, static_cast<unsigned long long>(note.reference), static_cast<unsigned long long>(note.mask), note.source == 'g' ? "guest memory" : "the label table", static_cast<unsigned long long>(note.guest), note.seconds);
        }
    }
}

std::string Line() {
    const auto counts = Counts();
    char text[1280];
    std::snprintf(text, sizeof(text), "draws %llu, dispatches %llu, refused %llu; label stores %llu (%llu at once on the CPU), interrupts %llu; waits %llu (%llu from the label table, %llu from guest memory, %llu of them stored by the GPU, %llu polls); copies %llu (%llu on the CPU in stream order, %.1f MiB; %llu in the mirror; %llu read from the mirror after their batch; %llu with an image over them; wanted in the mirror but left to the CPU: %llu over the limit, %llu beside a label, %llu with no place there); run-time stores %llu (%llu landed in order, %llu refused); occlusion dumps %llu; constant RAM dumps %llu; indirect buffers changed after decode %llu; pass write seals %llu; flips %llu (%llu released by the loop, %llu by the worker); guarded operations %llu (%llu skipped, %llu conditions read); predicated operations with no guard %llu; idle reaps %llu",
                  static_cast<unsigned long long>(counts.draws), static_cast<unsigned long long>(counts.dispatches), static_cast<unsigned long long>(counts.refused), static_cast<unsigned long long>(counts.labels), static_cast<unsigned long long>(counts.labelsAtOnce), static_cast<unsigned long long>(counts.interrupts), static_cast<unsigned long long>(counts.waits), static_cast<unsigned long long>(counts.waitsFromTable), static_cast<unsigned long long>(counts.waitsFromGuest), static_cast<unsigned long long>(counts.waitsFromOwnStores), static_cast<unsigned long long>(counts.waitPolls), static_cast<unsigned long long>(counts.copies), static_cast<unsigned long long>(counts.copiesOnCpu), static_cast<double>(totals().copiedBytes.load()) / 1048576.0, static_cast<unsigned long long>(totals().copiesOnGpu.load()), static_cast<unsigned long long>(totals().copiesFromMirror.load()), static_cast<unsigned long long>(totals().copiesBesideImages.load()), static_cast<unsigned long long>(totals().copiesTooLarge.load()), static_cast<unsigned long long>(totals().copiesBesideLabels.load()), static_cast<unsigned long long>(totals().copiesUnplaced.load()), static_cast<unsigned long long>(totals().runTimeStores.load()), static_cast<unsigned long long>(totals().runTimeStoresInOrder.load()), static_cast<unsigned long long>(totals().runTimeRefused.load()), static_cast<unsigned long long>(totals().sampleDumps.load()), static_cast<unsigned long long>(totals().constantRamDumps.load()), static_cast<unsigned long long>(totals().refreshedSegments.load()), static_cast<unsigned long long>(totals().seals.load()), static_cast<unsigned long long>(counts.flips), static_cast<unsigned long long>(totals().flipsReleased.load()), static_cast<unsigned long long>(totals().flipsReleasedByWorker.load()), static_cast<unsigned long long>(totals().guarded.load()), static_cast<unsigned long long>(totals().skipped.load()), static_cast<unsigned long long>(totals().conditionsRead.load()), static_cast<unsigned long long>(totals().predicated.load()), static_cast<unsigned long long>(totals().idleReaps.load()));
    std::size_t handed = 0;
    std::size_t reached = 0;
    {
        auto& shared = flipHandOver();
        std::lock_guard lock(shared.mutex);
        handed = shared.handed.size();
        reached = shared.reached.size();
    }
    char landingText[400];
    std::snprintf(landingText, sizeof(landingText), "; waits that took over the memory of a later submission %llu (%llu held back until it was collected), reached after the game had cleared their signal %llu; clock stamps %llu, interrupts joined with a later one %llu, landings %llu with %llu pieces, %llu of them stored in slices", static_cast<unsigned long long>(counts.waitsHandedOver), static_cast<unsigned long long>(totals().waitsHeldBack.load()), static_cast<unsigned long long>(counts.waitsReachedLate), static_cast<unsigned long long>(totals().timestamps.load()), static_cast<unsigned long long>(totals().interruptsJoined.load()), static_cast<unsigned long long>(totals().landings.load()), static_cast<unsigned long long>(totals().landedPieces.load()), static_cast<unsigned long long>(totals().landedInParts.load()));
    const auto timed = totals().interruptsTimed.load();
    char interruptText[200];
    std::snprintf(interruptText, sizeof(interruptText), "; interrupts timed %llu, packet to batch done %.2f ms, batch done to delivered %.2f ms on average", static_cast<unsigned long long>(timed), timed == 0u ? 0.0 : static_cast<double>(totals().interruptToDoneNanoseconds.load()) / 1e6 / static_cast<double>(timed), timed == 0u ? 0.0 : static_cast<double>(totals().interruptDoneToDeliveredNanoseconds.load()) / 1e6 / static_cast<double>(timed));
    std::string causes = "; batches submitted because";
    for (std::size_t index = 0; index < SubmitCauseNames.size(); ++index) {
        const auto between = totals().submitCauses[index][0].load(std::memory_order_relaxed);
        const auto inside = totals().submitCauses[index][1].load(std::memory_order_relaxed);
        if (between + inside != 0u) causes += std::string(" ") + SubmitCauseNames[index] + " " + std::to_string(between + inside) + " (" + std::to_string(inside) + " in a pass),";
    }
    return std::string(text) + interruptText + landingText + causes + " label submits deferred " +std::to_string(totals().submitsDeferred.load()) + "; recorder kept moving by the loop: " + std::to_string(totals().keptSubmits.load()) + " submits, " + std::to_string(totals().keptReaps.load()) + " reaps; " + Record::GdsTransferLine() + "; " + Gds::Line() + "; flips handed over but not reached " + std::to_string(handed) + ", reached but not handed over " + std::to_string(reached);
}

}
