#include "prx/libSceAgcDriver/Unified/include/RecordQueue.hpp"
#include "prx/libSceAgcDriver/Unified/include/RouteDefaults.hpp"
#include "prx/libSceAgcDriver/Unified/include/Waits.hpp"
#include <algorithm>
#include <array>
#include <atomic>
#include <condition_variable>
#include <cstdlib>
#include <map>
#include <string_view>

namespace AgcDriver::Unified::Loop {

namespace {

struct WakeSignal {
    SrwMutex mutex;
    SrwCondVar changed;
    std::atomic<std::uint64_t> serial{0};
    std::atomic<std::uint32_t> waiters{0};
};

WakeSignal& wakeSignal() {
    static auto& signal = *new WakeSignal();
    return signal;
}

}

std::uint64_t WakeSerial() {
    return wakeSignal().serial.load(std::memory_order_acquire);
}

void Wake() {
    auto& signal = wakeSignal();
    signal.serial.fetch_add(1, std::memory_order_seq_cst);
    if (signal.waiters.load(std::memory_order_seq_cst) == 0u) return;
    if (Waits::Enabled()) Waits::NoteWake(Waits::Kind::Record);
    { std::lock_guard lock(signal.mutex); }
    signal.changed.notify_all();
}

void WaitForWake(std::uint64_t seen, std::chrono::microseconds limit) {
    auto& signal = wakeSignal();
    const auto changed = [&] { return signal.serial.load(std::memory_order_seq_cst) != seen; };
    if (!Waits::Enabled()) {
        std::unique_lock lock(signal.mutex);
        signal.waiters.fetch_add(1, std::memory_order_seq_cst);
        signal.changed.wait_for(lock, limit, changed);
        signal.waiters.fetch_sub(1, std::memory_order_seq_cst);
        return;
    }
    if (Waits::Spin(Waits::Kind::Record, changed)) return;
    const auto sleptAt = Waits::Now();
    bool woken = true;
    {
        std::unique_lock lock(signal.mutex);
        signal.waiters.fetch_add(1, std::memory_order_seq_cst);
        if (limit == std::chrono::microseconds::max()) signal.changed.wait(lock, changed);
        else woken = signal.changed.wait_for(lock, limit, changed);
        signal.waiters.fetch_sub(1, std::memory_order_seq_cst);
    }
    Waits::NoteSleep(Waits::Kind::Record, sleptAt, !woken);
}

void RecordQueue::syncFrontLocked() {
    if (items.empty()) {
        hasFront.store(false, std::memory_order_release);
    } else {
        frontSubmission.store(items.front().operation.submission, std::memory_order_relaxed);
        hasFront.store(true, std::memory_order_release);
    }
}

bool EarlierWork::Holds(std::uint64_t awaited, std::chrono::steady_clock::time_point now) {
    if (awaited != awaiting) {
        awaiting = awaited;
        spent = std::chrono::microseconds{0};
        since.reset();
    }
    if (spent >= limit) return false;
    if (!since) {
        since = now;
        ++holds;
        return true;
    }
    spent += std::chrono::duration_cast<std::chrono::microseconds>(now - *since);
    since = now;
    if (spent < limit) return true;
    ++givenUp;
    return false;
}

void RecordQueue::syncExpectedLocked() {
    expectedSubmission.store(expected.empty() ? NoSubmission : expected.front(), std::memory_order_release);
}

void RecordQueue::noteTakenLocked(const Item& item) {
    if (item.operation.kind != OpKind::SubmissionEnd || expected.empty()) return;
    while (!expected.empty() && expected.front() <= item.operation.submission) expected.pop_front();
    syncExpectedLocked();
}

void RecordQueue::Expect(std::uint64_t submission) {
    std::lock_guard lock(mutex);
    expected.push_back(submission);
    syncExpectedLocked();
}

std::optional<std::uint64_t> RecordQueue::ExpectedSubmission() const {
    const auto submission = expectedSubmission.load(std::memory_order_acquire);
    if (submission == NoSubmission) return std::nullopt;
    return submission;
}

void RecordQueue::Push(Item item) {
    bool notify = false;
    {
        std::lock_guard lock(mutex);
        items.push_back(std::move(item));
        counts.pushed++;
        counts.deepest = std::max(counts.deepest, items.size());
        syncFrontLocked();
        notify = popWaiters != 0u;
    }
    if (notify) ready.notify_one();
    Wake();
}

std::optional<Item> RecordQueue::TryPop() {
    if (!hasFront.load(std::memory_order_acquire)) return std::nullopt;
    std::lock_guard lock(mutex);
    if (items.empty()) return std::nullopt;
    auto item = std::move(items.front());
    items.pop_front();
    noteTakenLocked(item);
    counts.popped++;
    syncFrontLocked();
    return item;
}

void RecordQueue::ForEachLeading(const std::function<bool(const Item&)>& visitor) const {
    if (!hasFront.load(std::memory_order_acquire)) return;
    std::lock_guard lock(mutex);
    for (const auto& item : items) {
        if (!visitor(item)) break;
    }
}

bool RecordQueue::TryForEachLeading(const std::function<bool(const Item&)>& visitor) const {
    if (!hasFront.load(std::memory_order_acquire)) return true;
    std::unique_lock lock(mutex, std::try_to_lock);
    if (!lock.owns_lock()) return false;
    for (const auto& item : items) {
        if (!visitor(item)) break;
    }
    return true;
}

std::size_t RecordQueue::CollectLeadingDraws(std::size_t skip, std::size_t limit, std::vector<std::shared_ptr<const Resolve::ResolvedDraw>>& out) const {
    if (!hasFront.load(std::memory_order_acquire)) return 0u;
    std::lock_guard lock(mutex);
    if (skip >= items.size()) return 0u;
    const auto end = skip + std::min(limit, items.size() - skip);
    for (auto at = skip; at < end; ++at) {
        const auto& item = items[at];
        if (IsDraw(item.operation.kind) && item.resolved != nullptr && !item.ReplacesDraw()) out.push_back(item.resolved);
    }
    return end - skip;
}

std::size_t RecordQueue::CollectLeadingPipelineOps(std::size_t skip, std::size_t limit, std::vector<std::pair<bool, std::shared_ptr<const Resolve::ResolvedDraw>>>& out) const {
    if (!hasFront.load(std::memory_order_acquire)) return 0u;
    std::lock_guard lock(mutex);
    if (skip >= items.size()) return 0u;
    const auto end = skip + std::min(limit, items.size() - skip);
    for (auto at = skip; at < end; ++at) {
        const auto& item = items[at];
        if (item.resolved == nullptr) continue;
        if (IsDraw(item.operation.kind) && !item.ReplacesDraw()) out.emplace_back(false, item.resolved);
        else if (IsDispatch(item.operation.kind)) out.emplace_back(true, item.resolved);
    }
    return end - skip;
}

std::optional<Item> RecordQueue::Pop(std::chrono::milliseconds wait) {
    std::unique_lock lock(mutex);
    if (items.empty() && !closed) {
        counts.waited++;
        ++popWaiters;
        ready.wait_for(lock, wait, [&] { return !items.empty() || closed; });
        --popWaiters;
    }
    if (items.empty()) return std::nullopt;
    auto item = std::move(items.front());
    items.pop_front();
    noteTakenLocked(item);
    counts.popped++;
    syncFrontLocked();
    return item;
}

void RecordQueue::Close() {
    {
        std::lock_guard lock(mutex);
        closed = true;
    }
    ready.notify_all();
}

std::size_t RecordQueue::Size() const {
    std::lock_guard lock(mutex);
    return items.size();
}

std::optional<std::uint64_t> RecordQueue::FrontSubmission() const {
    if (!hasFront.load(std::memory_order_acquire)) return std::nullopt;
    const auto submission = frontSubmission.load(std::memory_order_relaxed);
    if (!hasFront.load(std::memory_order_acquire)) return std::nullopt;
    return submission;
}

std::uint64_t RecordQueue::Popped() const {
    std::lock_guard lock(mutex);
    return counts.popped;
}

QueueCounts RecordQueue::Counts() const {
    std::lock_guard lock(mutex);
    return counts;
}

RecordQueue& QueueFor(std::uint32_t queue) {
    struct Entry {
        std::uint32_t id = 0;
        RecordQueue items;
    };
    static constexpr std::size_t KnownQueues = 64u;
    static SrwMutex queuesMutex;
    static std::map<std::uint32_t, std::unique_ptr<Entry>> queues;
    static std::array<std::atomic<Entry*>, KnownQueues> known{};
    const auto first = static_cast<std::size_t>((queue * 0x9e3779b9u) >> 26u);
    for (std::size_t step = 0; step < KnownQueues; ++step) {
        auto* entry = known[(first + step) % KnownQueues].load(std::memory_order_acquire);
        if (entry == nullptr) break;
        if (entry->id == queue) return entry->items;
    }
    std::lock_guard lock(queuesMutex);
    auto& held = queues[queue];
    if (held == nullptr) {
        held = std::make_unique<Entry>();
        held->id = queue;
        for (std::size_t step = 0; step < KnownQueues; ++step) {
            auto& slot = known[(first + step) % KnownQueues];
            if (slot.load(std::memory_order_relaxed) != nullptr) continue;
            slot.store(held.get(), std::memory_order_release);
            break;
        }
    }
    return held->items;
}

bool OwnsLoop() {
    static const bool owns = [] {
        const char* value = std::getenv("APS5_RECODE_OWN_LOOP");
        if (value != nullptr) return std::string_view(value) != "0";
        const char* route = RouteValue("APS5_RECODE_DRAW");
        return route != nullptr && std::string_view(route) == "record";
    }();
    return owns;
}

}
