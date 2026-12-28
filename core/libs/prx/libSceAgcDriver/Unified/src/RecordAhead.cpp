#include "prx/libSceAgcDriver/Unified/include/RecordAhead.hpp"
#include "prx/libSceAgcDriver/Unified/include/RouteDefaults.hpp"
#include "prx/libSceAgcDriver/Unified/include/Waits.hpp"
#include <algorithm>
#include <array>
#include <chrono>
#include <cstdio>
#include <mutex>
#include <thread>
#include <utility>

namespace AgcDriver::Unified::RecordAhead {

namespace {

constexpr std::size_t BatchLimit = 16u;
constexpr std::chrono::milliseconds SafetyWait{100};
constexpr unsigned FewestThreads = 8u;

struct Signal {
    std::atomic<std::uint64_t> serial{0};
    std::atomic<bool> sleeping{false};
    SrwMutex mutex;
    SrwCondVar changed;
};

struct Totals {
    std::atomic<std::uint64_t> looked{0};
    std::atomic<std::uint64_t> late{0};
    std::atomic<std::uint64_t> consumed{0};
    std::atomic<std::uint64_t> ranges{0};
    std::atomic<std::uint64_t> pipelines{0};
    std::atomic<std::uint64_t> again{0};
    std::atomic<std::uint64_t> againTaken{0};
    std::array<std::atomic<std::uint64_t>, static_cast<std::size_t>(Stop::Count)> stops{};
};

struct Shared {
    SrwMutex mutex;
    std::vector<std::unique_ptr<Feed>> feeds;
    std::atomic<std::uint64_t> attached{0};
    bool running = false;
};

Signal& signal() {
    static auto& held = *new Signal();
    return held;
}

Totals& totals() {
    static auto& held = *new Totals();
    return held;
}

Shared& shared() {
    static auto& held = *new Shared();
    return held;
}

void wake() noexcept {
    auto& held = signal();
    held.serial.fetch_add(1u, std::memory_order_seq_cst);
    if (!held.sleeping.exchange(false, std::memory_order_seq_cst)) return;
    Waits::NoteWake(Waits::Kind::Ahead);
    { std::lock_guard lock(held.mutex); }
    held.changed.notify_one();
}

void waitForWake(std::uint64_t seen) {
    auto& held = signal();
    const auto changed = [&] { return held.serial.load(std::memory_order_seq_cst) != seen; };
    if (Waits::Spin(Waits::Kind::Ahead, changed)) return;
    const auto sleptAt = Waits::Now();
    bool woken = true;
    {
        std::unique_lock lock(held.mutex);
        held.sleeping.store(true, std::memory_order_seq_cst);
        woken = held.changed.wait_for(lock, SafetyWait, changed);
        held.sleeping.store(false, std::memory_order_relaxed);
    }
    Waits::NoteSleep(Waits::Kind::Ahead, sleptAt, !woken);
}

}

void Feed::Push(Entry entry) {
    if (!open.load(std::memory_order_acquire)) return;
    {
        std::lock_guard lock(mutex);
        incoming.push_back(std::move(entry));
        anyIncoming.store(true, std::memory_order_release);
    }
    if (wakeAt.load(std::memory_order_seq_cst) == Never && !held.load(std::memory_order_seq_cst)) wake();
}

void Feed::NotePopped(std::uint64_t count) noexcept {
    popped.store(count, std::memory_order_seq_cst);
    auto awaited = wakeAt.load(std::memory_order_seq_cst);
    if (count < awaited) return;
    wakeAt.compare_exchange_strong(awaited, Never, std::memory_order_seq_cst);
    wake();
}

void Feed::Hold(bool hold) noexcept {
    const bool was = held.exchange(hold, std::memory_order_seq_cst);
    if (was && !hold) wake();
}

bool Feed::stopAt(std::uint64_t count, Stop reason) noexcept {
    stopped = reason;
    resumeAt = count;
    wakeAt.store(count, std::memory_order_seq_cst);
    if (popped.load(std::memory_order_seq_cst) < count) return true;
    wakeAt.store(Never, std::memory_order_relaxed);
    resumeAt = 0;
    stopped = Stop::None;
    return false;
}

std::size_t Feed::Take(std::vector<Entry>& out, std::size_t limit) {
    if (anyIncoming.load(std::memory_order_acquire)) {
        {
            std::lock_guard lock(mutex);
            taking.swap(incoming);
            anyIncoming.store(false, std::memory_order_relaxed);
        }
        for (auto& entry : taking) ahead.push_back(std::move(entry));
        taking.clear();
    }
    if (held.load(std::memory_order_seq_cst)) {
        stopped = Stop::Held;
        return 0;
    }
    if (popped.load(std::memory_order_seq_cst) < resumeAt) return 0;
    if (resumeAt != 0u) wakeAt.store(Never, std::memory_order_seq_cst);
    resumeAt = 0;
    stopped = Stop::None;
    std::size_t taken = 0;
    while (!ahead.empty() && taken < limit) {
        auto& front = ahead.front();
        const auto passed = popped.load(std::memory_order_acquire);
        if (front.index < passed) {
            if (!front.gate) ++late;
            ahead.pop_front();
            continue;
        }
        if (front.gate) {
            if (taken != 0u || stopAt(front.index + 1u, Stop::Gate)) break;
            continue;
        }
        if (front.index >= passed + Lead) {
            if (taken != 0u || stopAt(front.index - Lead / 2u, Stop::Lead)) break;
            continue;
        }
        out.push_back(std::move(front));
        ahead.pop_front();
        ++taken;
    }
    return taken;
}

std::size_t Feed::TakeKept(std::uint64_t floor, std::vector<Entry>& out) {
    const auto passed = popped.load(std::memory_order_acquire);
    while (!kept.empty() && kept.front().index < passed) kept.pop_front();
    if (held.load(std::memory_order_seq_cst)) return 0;
    if (floor == keptFloor) return 0;
    keptFloor = floor;
    const auto count = kept.size();
    for (auto& entry : kept) out.push_back(std::move(entry));
    kept.clear();
    return count;
}

void Run(Prepare prepare, Floor floor) {
    std::vector<Feed*> feeds;
    std::vector<Entry> batch;
    std::uint64_t seenAttached = 0;
    {
        std::lock_guard lock(shared().mutex);
        shared().running = true;
        for (const auto& feed : shared().feeds) feed->Open();
    }
    auto& counts = totals();
    for (;;) {
        const auto seen = WakeSerial();
        if (const auto attached = shared().attached.load(std::memory_order_acquire); attached != seenAttached) {
            std::lock_guard lock(shared().mutex);
            seenAttached = attached;
            feeds.clear();
            for (const auto& feed : shared().feeds) feeds.push_back(feed.get());
        }
        bool worked = false;
        for (auto* feed : feeds) {
            batch.clear();
            if (floor != nullptr && feed->TakeKept(floor(), batch) != 0u) {
                worked = true;
                for (auto& entry : batch) {
                    if (feed->Popped() > entry.index) continue;
                    counts.again.fetch_add(1u, std::memory_order_relaxed);
                    const auto prepared = prepare(*entry.work, entry.submission, true);
                    if (prepared.ranges != 0u) counts.againTaken.fetch_add(1u, std::memory_order_relaxed);
                    if (prepared.busy) feed->Keep(std::move(entry));
                }
                batch.clear();
            }
            const auto lateBefore = feed->Late();
            if (feed->Take(batch, BatchLimit) == 0u) {
                counts.late.fetch_add(feed->Late() - lateBefore, std::memory_order_relaxed);
                counts.stops[static_cast<std::size_t>(feed->Stopped())].fetch_add(1u, std::memory_order_relaxed);
                continue;
            }
            worked = true;
            std::uint64_t late = feed->Late() - lateBefore;
            for (auto& entry : batch) {
                if (feed->Popped() > entry.index) {
                    ++late;
                    continue;
                }
                counts.looked.fetch_add(1u, std::memory_order_relaxed);
                const auto prepared = prepare(*entry.work, entry.submission, false);
                if (floor != nullptr && prepared.busy) feed->Keep(std::move(entry));
                if (prepared.pipeline) counts.pipelines.fetch_add(1u, std::memory_order_relaxed);
                if (prepared.ranges == 0u) continue;
                counts.consumed.fetch_add(1u, std::memory_order_relaxed);
                counts.ranges.fetch_add(prepared.ranges, std::memory_order_relaxed);
            }
            counts.late.fetch_add(late, std::memory_order_relaxed);
        }
        batch.clear();
        if (!worked) waitForWake(seen);
    }
}

bool Enabled() {
    static const bool enabled = [] {
        const char* value = RouteValue("APS5_RECODE_RECORD_AHEAD");
        if (value != nullptr && value[0] != '\0') return value[0] != '0';
        return std::thread::hardware_concurrency() >= FewestThreads;
    }();
    return enabled;
}

bool PassesWaits() {
    static const bool passes = [] {
        const char* value = RouteValue("APS5_RECODE_AHEAD_PAST_WAITS");
        return value == nullptr || value[0] != '0';
    }();
    return passes;
}

bool OnBuilders() {
    static const bool prepares = [] {
        const char* value = RouteValue("APS5_RECODE_PREPARE_ON_BUILDERS");
        return Enabled() && (value == nullptr || value[0] != '0');
    }();
    return prepares;
}

void FloorRaised() noexcept {
    if (Enabled() && PassesWaits()) wake();
}

Feed* Attach() {
    if (!Enabled()) return nullptr;
    auto& held = shared();
    std::lock_guard lock(held.mutex);
    held.feeds.push_back(std::make_unique<Feed>(held.running));
    held.attached.fetch_add(1u, std::memory_order_release);
    wake();
    return held.feeds.back().get();
}

std::uint64_t WakeSerial() noexcept {
    return signal().serial.load(std::memory_order_seq_cst);
}

std::string CensusLine() {
    auto& counts = totals();
    const auto take = [](std::atomic<std::uint64_t>& count) { return static_cast<unsigned long long>(count.exchange(0u, std::memory_order_relaxed)); };
    char text[512];
    std::snprintf(text, sizeof(text), "[recode-ahead] operations looked at ahead of the record thread %llu, reached too late %llu; memory taken for %llu (%llu ranges), pipelines found for %llu; looked at again %llu, memory taken for %llu of them; stops: lead %llu, wait %llu, held %llu, nothing queued %llu",
                  take(counts.looked), take(counts.late), take(counts.consumed), take(counts.ranges), take(counts.pipelines), take(counts.again), take(counts.againTaken),
                  take(counts.stops[static_cast<std::size_t>(Stop::Lead)]), take(counts.stops[static_cast<std::size_t>(Stop::Gate)]),
                  take(counts.stops[static_cast<std::size_t>(Stop::Held)]), take(counts.stops[static_cast<std::size_t>(Stop::None)]));
    return text;
}

}
