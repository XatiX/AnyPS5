#include "prx/libc/include/StoryWait.hpp"
#include "prx/libc/include/StoryFrame.hpp"
#include "prx/libSceAgcDriver/Unified/include/TickClock.hpp"
#include "prx/libSceAgcDriver/Unified/include/RecordLoop.hpp"
#include "prx/libSceAgcDriver/Unified/include/ConsumePublishes.hpp"
#include "prx/libSceAgcDriver/Unified/include/CpuCacheProfile.hpp"
#include "prx/libSceAgcDriver/Unified/include/CommandEncoder.hpp"
#include "prx/libSceAgcDriver/Unified/include/DrawRecorder.hpp"
#include "prx/libSceAgcDriver/Unified/include/Downgrades.hpp"
#include "prx/libSceAgcDriver/Unified/include/FrameTimeline.hpp"
#include "prx/libSceAgcDriver/Unified/include/LabelTable.hpp"
#include "prx/libSceAgcDriver/Unified/include/MemoryCore.hpp"
#include "prx/libSceAgcDriver/Unified/include/RecordQueue.hpp"
#include "prx/libSceAgcDriver/Unified/include/ResidencyService.hpp"
#include "prx/libSceAgcDriver/Unified/include/RecordTape.hpp"
#include "prx/libSceAgcDriver/Unified/include/Releases.hpp"
#include "prx/libSceAgcDriver/Unified/include/Resolve.hpp"
#include "prx/libSceAgcDriver/Unified/include/RouteDefaults.hpp"
#include "prx/libSceAgcDriver/Unified/include/RouteMemory.hpp"
#include "prx/libSceAgcDriver/Unified/include/ReadbackAhead.hpp"
#include "prx/libSceAgcDriver/Unified/include/StreamMemory.hpp"
#include "prx/libSceAgcDriver/Unified/include/Waits.hpp"
#include "prx/libSceAgcDriver/Execution/include/GuestMemory.hpp"
#include "prx/libSceAgcDriver/Execution/include/HostStall.hpp"
#include "prx/libSceAgcDriver/Execution/include/Pm4.hpp"
#include "prx/libSceAgcDriver/Execution/include/VulkanDevice.hpp"
#include "prx/libSceAgcDriver/Execution/include/WorkerSampler.hpp"
#include "prx/libSceAgcDriver/Execution/include/Driver/Queues/WorkerAffinity.hpp"
#include "prx/libSceAgcDriver/Graphics/include/Recorder.hpp"
#include "prx/libSceAgcDriver/Graphics/include/Resources.hpp"
#include <algorithm>
#include <array>
#include <atomic>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <future>
#include <stdexcept>
#include "prx/libc/include/Shutdown.hpp"
#include <iterator>
#include <limits>
#include <map>
#include <optional>
#include <set>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <tuple>
#include <mutex>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>

namespace AgcDriver::Unified::Loop {

namespace {

constexpr std::size_t GpuStoreLimit = 65536;
constexpr auto WaitReport = std::chrono::seconds(5);
std::chrono::microseconds waitSubmitInterval() {
    static const auto interval = [] {
        const char* value = std::getenv("APS5_RECODE_WAIT_SUBMIT_US");
        const auto parsed = value != nullptr ? std::strtoull(value, nullptr, 10) : 0u;
        return std::chrono::microseconds(parsed != 0u ? parsed : 8000u);
    }();
    return interval;
}
constexpr auto WaitLongest = std::chrono::microseconds(1000);
std::chrono::microseconds urgentLabelDeadline() {
    static const auto deadline = [] {
        const char* value = std::getenv("APS5_RECODE_URGENT_LABEL_DEADLINE_US");
        const auto parsed = value != nullptr ? std::strtoull(value, nullptr, 10) : 0u;
        return std::chrono::microseconds(parsed != 0u ? parsed : 250u);
    }();
    return deadline;
}
std::chrono::microseconds recorderLabelDeadline() {
    static const auto deadline = [] {
        const char* value = std::getenv("APS5_RECODE_LABEL_DEADLINE_US");
        const auto parsed = value != nullptr ? std::strtoull(value, nullptr, 10) : 0u;
        return std::chrono::microseconds(parsed != 0u ? parsed : 3000u);
    }();
    return deadline;
}
std::chrono::microseconds passLabelDeadline() {
    static const auto deadline = [] {
        const char* value = std::getenv("APS5_RECODE_PASS_LABEL_DEADLINE_US");
        const auto parsed = value != nullptr ? std::strtoull(value, nullptr, 10) : 0u;
        return std::chrono::microseconds(parsed != 0u ? parsed : 8000u);
    }();
    return deadline;
}
std::chrono::microseconds earlierWorkLimit() {
    static const auto limit = [] {
        const char* value = std::getenv("APS5_RECODE_EARLIER_WORK_US");
        return std::chrono::microseconds(value != nullptr ? std::strtoull(value, nullptr, 10) : 1000u);
    }();
    return limit;
}

std::chrono::microseconds idleSubmitDelay() {
    static const auto delay = [] {
        const char* value = std::getenv("APS5_RECODE_IDLE_SUBMIT_US");
        const auto parsed = value != nullptr ? std::strtoull(value, nullptr, 10) : 0u;
        return std::chrono::microseconds(parsed != 0u ? parsed : 1500u);
    }();
    return delay;
}

std::atomic<std::int64_t>& sharedLastWorkTicks() {
    static std::atomic<std::int64_t> ticks{0};
    return ticks;
}

std::atomic<std::int64_t>& sharedLastSubmitTicks() {
    static std::atomic<std::int64_t> ticks{0};
    return ticks;
}

void noteSharedWork(TickClock::time_point at) {
    sharedLastWorkTicks().store(at.time_since_epoch().count(), std::memory_order_relaxed);
}

void noteSharedSubmit(TickClock::time_point at) {
    sharedLastSubmitTicks().store(at.time_since_epoch().count(), std::memory_order_relaxed);
}

TickClock::time_point loadSharedWork() {
    return TickClock::time_point(TickClock::duration(sharedLastWorkTicks().load(std::memory_order_relaxed)));
}

TickClock::time_point loadSharedSubmit() {
    return TickClock::time_point(TickClock::duration(sharedLastSubmitTicks().load(std::memory_order_relaxed)));
}
bool syncReadbackAhead() {
    static const bool enabled = std::getenv("APS5_RECODE_READBACK_AHEAD_SYNC") != nullptr;
    return enabled;
}
constexpr auto RecorderReapInterval = std::chrono::microseconds(1000);
constexpr std::uint64_t RecorderBatchCap = 2048;

struct Totals {
    std::atomic<std::uint64_t> draws{0};
    std::atomic<std::uint64_t> dispatches{0};
    std::atomic<std::uint64_t> refused{0};
    std::atomic<std::uint64_t> labels{0};
    std::atomic<std::uint64_t> labelsAtOnce{0};
    std::atomic<std::uint64_t> interrupts{0};
    std::atomic<std::uint64_t> interruptsTimed{0};
    std::atomic<std::uint64_t> interruptToDoneNanoseconds{0};
    std::atomic<std::uint64_t> interruptDoneToDeliveredNanoseconds{0};
    std::atomic<std::uint64_t> waits{0};
    std::atomic<std::uint64_t> waitsFromTable{0};
    std::atomic<std::uint64_t> waitsFromGuest{0};
    std::atomic<std::uint64_t> waitPolls{0};
    std::atomic<std::uint64_t> copies{0};
    std::atomic<std::uint64_t> copiesOnCpu{0};
    std::atomic<std::uint64_t> flips{0};
    std::atomic<std::uint64_t> predicated{0};
    std::atomic<std::uint64_t> idleReaps{0};
    std::atomic<std::uint64_t> runTimeStores{0};
    std::atomic<std::uint64_t> runTimeStoresInOrder{0};
    std::atomic<std::uint64_t> runTimeRefused{0};
    std::atomic<std::uint64_t> sampleDumps{0};
    std::atomic<std::uint64_t> seals{0};
    std::atomic<std::uint64_t> constantRamDumps{0};
    std::atomic<std::uint64_t> refreshedSegments{0};
    std::atomic<std::uint64_t> flipsReleased{0};
    std::atomic<std::uint64_t> copiedBytes{0};
    std::atomic<std::uint64_t> copiesOnGpu{0};
    std::atomic<std::uint64_t> copiesFromMirror{0};
    std::atomic<std::uint64_t> submitsDeferred{0};
    std::atomic<std::uint64_t> keptSubmits{0};
    std::atomic<std::uint64_t> keptReaps{0};
    std::atomic<std::uint64_t> flipsReleasedByWorker{0};
    std::atomic<std::uint64_t> guarded{0};
    std::atomic<std::uint64_t> skipped{0};
    std::atomic<std::uint64_t> conditionsRead{0};
};

Totals& totals() {
    static Totals held;
    return held;
}

bool tracksLabelLatency() {
    static const bool enabled = std::getenv("APS5_RECODE_LABEL_LATENCY") != nullptr;
    return enabled;
}

struct LabelLatency {
    struct Row {
        std::uint64_t count = 0;
        std::uint64_t steps = 0;
        std::uint64_t lastValue = 0;
        std::uint64_t sumMicroseconds = 0;
        std::uint64_t maxMicroseconds = 0;
        std::uint32_t bytes = 0;
    };
    std::mutex mutex;
    std::unordered_map<std::uint64_t, Row> rows;
    TickClock::time_point reported = TickClock::now();
};

LabelLatency& labelLatency() {
    static auto& held = *new LabelLatency();
    return held;
}

void noteLabelLanded(std::uint64_t address, std::span<const std::byte> bytes, TickClock::time_point stored) {
    if (stored == TickClock::time_point{}) return;
    const auto now = TickClock::now();
    const auto microseconds = static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::microseconds>(now - stored).count());
    std::uint64_t value = 0;
    std::memcpy(&value, bytes.data(), std::min<std::size_t>(bytes.size(), sizeof(value)));
    auto& shared = labelLatency();
    std::lock_guard lock(shared.mutex);
    auto& row = shared.rows[address];
    if (row.count != 0u && value == row.lastValue + 1u) row.steps++;
    row.count++;
    row.lastValue = value;
    row.bytes = static_cast<std::uint32_t>(bytes.size());
    row.sumMicroseconds += microseconds;
    row.maxMicroseconds = std::max(row.maxMicroseconds, microseconds);
    if (now - shared.reported < std::chrono::seconds(10)) return;
    shared.reported = now;
    std::vector<std::pair<std::uint64_t, LabelLatency::Row>> sorted(shared.rows.begin(), shared.rows.end());
    std::ranges::sort(sorted, [](const auto& left, const auto& right) { return left.second.steps > right.second.steps || (left.second.steps == right.second.steps && left.second.count > right.second.count); });
    std::string line = "[recode-label-latency] (10 s) stores from record to guest memory, by address, most +1 steps first:";
    for (std::size_t index = 0; index < sorted.size() && index < 8u; ++index) {
        const auto& [at, entry] = sorted[index];
        char text[192];
        std::snprintf(text, sizeof(text), " 0x%llx %u bytes: %llu stores (%llu +1 steps, last 0x%llx), mean %.2f ms, max %.2f ms;", static_cast<unsigned long long>(at), entry.bytes, static_cast<unsigned long long>(entry.count), static_cast<unsigned long long>(entry.steps), static_cast<unsigned long long>(entry.lastValue), static_cast<double>(entry.sumMicroseconds) / 1000.0 / static_cast<double>(std::max<std::uint64_t>(entry.count, 1u)), static_cast<double>(entry.maxMicroseconds) / 1000.0);
        line += text;
    }
    std::fprintf(stderr, "%s\n", line.c_str());
    shared.rows.clear();
}

std::uint64_t longFrameNanoseconds() {
    static const std::uint64_t limit = [] {
        const char* text = std::getenv("APS5_RECODE_LONG_FRAME_MS");
        return text != nullptr ? static_cast<std::uint64_t>(std::strtoull(text, nullptr, 10)) * 1000000u : std::uint64_t{0};
    }();
    return limit;
}

struct GapStages {
    std::vector<std::pair<const char*, std::uint64_t>> spent;
    TickClock::time_point lastFlip = TickClock::now();
    std::uint64_t draws = 0;
    std::uint64_t dispatches = 0;
    std::uint64_t waits = 0;
    std::uint64_t parkedNanoseconds = 0;
    std::uint64_t longWaits = 0;
    std::uint64_t longestWait = 0;
    std::uint32_t longestQueue = 0;
    std::uint64_t longestAddress = 0;
    std::uint64_t longestValue = 0;
    bool longestFromTable = false;
    std::uint64_t longestSubmission = 0;
};

GapStages& gapStages() {
    static FastTls<GapStages> held;
    return held.Get();
}

std::uint64_t tracedStoreAddress() {
    static const std::uint64_t address = [] {
        const char* text = std::getenv("APS5_RECODE_TRACE_STORE");
        return text != nullptr ? static_cast<std::uint64_t>(std::strtoull(text, nullptr, 16)) : std::uint64_t{0};
    }();
    return address;
}

std::atomic<int>& stallsOpen() {
    static std::atomic<int> open{0};
    return open;
}

TickClock::duration waitReport() {
    if (longFrameNanoseconds() != 0u) return std::chrono::milliseconds(1000);
    return WaitReport;
}

void noteGapStage(const char* name, std::uint64_t spent) {
    auto& gap = gapStages();
    const auto found = std::find_if(gap.spent.begin(), gap.spent.end(), [&](const auto& entry) { return entry.first == name; });
    if (found != gap.spent.end()) found->second += spent;
    else gap.spent.emplace_back(name, spent);
}

void reportGap() {
    const auto limit = longFrameNanoseconds();
    if (limit == 0u) return;
    static const auto started = TickClock::now();
    auto& gap = gapStages();
    const auto now = TickClock::now();
    const auto spent = static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(now - gap.lastFlip).count());
    const auto draws = totals().draws.load(std::memory_order_relaxed);
    const auto dispatches = totals().dispatches.load(std::memory_order_relaxed);
    const auto waits = totals().waits.load(std::memory_order_relaxed);
    if (spent >= limit) {
        std::ranges::sort(gap.spent, [](const auto& left, const auto& right) { return left.second > right.second; });
        std::string line;
        char text[128];
        for (const auto& [name, stageSpent] : gap.spent) {
            if (stageSpent < 1000000u) continue;
            std::snprintf(text, sizeof(text), "%s%s %.0f ms", line.empty() ? "" : ", ", name, static_cast<double>(stageSpent) / 1e6);
            line += text;
        }
        std::fprintf(stderr, "[recode-long-frame] %.0f ms between flips at %.1f s: %s; draws %llu, dispatches %llu, waits %llu (parked %.0f ms in all, %llu over 50 ms, longest %.0f ms on queue 0x%x at %s0x%llx for 0x%llx, %s, submission %llu)\n", static_cast<double>(spent) / 1e6, std::chrono::duration<double>(now - started).count(), line.c_str(), static_cast<unsigned long long>(draws - gap.draws), static_cast<unsigned long long>(dispatches - gap.dispatches), static_cast<unsigned long long>(waits - gap.waits), static_cast<double>(gap.parkedNanoseconds) / 1e6, static_cast<unsigned long long>(gap.longWaits), static_cast<double>(gap.longestWait) / 1e6, gap.longestQueue, gap.longestAddress == 0u ? "rendering " : "", static_cast<unsigned long long>(gap.longestAddress), static_cast<unsigned long long>(gap.longestValue), gap.longestFromTable ? "label table" : "guest memory", static_cast<unsigned long long>(gap.longestSubmission));
    }
    gap.parkedNanoseconds = 0;
    gap.longWaits = 0;
    gap.longestWait = 0;
    gap.spent.clear();
    gap.lastFlip = now;
    gap.draws = draws;
    gap.dispatches = dispatches;
    gap.waits = waits;
}

struct Progress {
    std::mutex mutex;
    std::condition_variable advanced;
    std::atomic<std::uint64_t> submission{0};
    std::atomic<std::uint32_t> offset{0};
    std::atomic<bool> any{false};
    std::atomic<std::int64_t> busySince{0};
    std::atomic<std::uint64_t> busySubmission{0};
    std::atomic<std::uint32_t> busyOffset{0};
    std::atomic<std::uint32_t> busyOpcode{0};
    std::atomic<const char*> stage{"idle"};
    std::atomic<std::uint32_t> waiters{0};
};

struct Hook {
    InterruptHook hook = nullptr;
    void* owner = nullptr;
};

struct CompletedHook {
    CompletionHook hook = nullptr;
    void* owner = nullptr;
};

std::atomic<Hook*> interruptHook{nullptr};
std::atomic<const CompletedHook*> completionHook{nullptr};

std::mutex progressMutex;
std::map<std::uint32_t, std::unique_ptr<Progress>> progresses;

Progress& progressFor(std::uint32_t queue) {
    std::lock_guard lock(progressMutex);
    auto& held = progresses[queue];
    if (held == nullptr) held = std::make_unique<Progress>();
    return *held;
}

std::int64_t nowNanoseconds() {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(TickClock::now().time_since_epoch()).count();
}

std::string stuckLine() {
    std::string line;
    const auto now = nowNanoseconds();
    std::lock_guard lock(progressMutex);
    for (const auto& [queue, progress] : progresses) {
        const auto since = progress->busySince.load(std::memory_order_acquire);
        if (since == 0 || now - since < 5'000'000'000ll) continue;
        char text[256];
        std::snprintf(text, sizeof(text), "\n[recode-loop] queue 0x%x stuck %.1f s in %s on submission %llu offset %u opcode 0x%x", queue, static_cast<double>(now - since) / 1e9, progress->stage.load(std::memory_order_relaxed), static_cast<unsigned long long>(progress->busySubmission.load(std::memory_order_relaxed)), progress->busyOffset.load(std::memory_order_relaxed), progress->busyOpcode.load(std::memory_order_relaxed));
        line += text;
    }
    return line;
}

bool reached(const Progress& progress, std::uint64_t submission, std::uint32_t offset) {
    if (!progress.any.load(std::memory_order_acquire)) return false;
    const auto doneSub = progress.submission.load(std::memory_order_acquire);
    return doneSub > submission || (doneSub == submission && progress.offset.load(std::memory_order_acquire) >= offset);
}

struct PendingLabels {
    std::mutex mutex;
    std::vector<std::pair<std::uint64_t, std::uint64_t>> ranges;
    std::atomic<std::size_t> count{0};
    std::array<std::atomic<std::uint64_t>, 4> bloom{};
};

std::uint32_t pendingLabelBloomBit(std::uint64_t page) noexcept {
    return static_cast<std::uint32_t>((page * 0x9e3779b97f4a7c15ull) >> 56u);
}

PendingLabels& pendingLabels() {
    static PendingLabels held;
    return held;
}

struct LabelChanges {
    std::mutex mutex;
    std::condition_variable changed;
    std::atomic<std::uint64_t> serial{0};
    std::atomic<std::uint32_t> waiters{0};
};

LabelChanges& labelChanges() {
    static LabelChanges held;
    return held;
}

void noteLabelChange() {
    auto& changes = labelChanges();
    changes.serial.fetch_add(1);
    static const bool wakesShared = std::getenv("APS5_RECODE_SHARED_WAKE_ON_WORK_ONLY") == nullptr;
    if (wakesShared || Waits::Enabled()) Wake();
    if (changes.waiters.load() == 0u) return;
    {
        std::lock_guard lock(changes.mutex);
    }
    changes.changed.notify_all();
}

void awaitLabelChange(std::uint64_t seen, std::chrono::microseconds longest) {
    auto& changes = labelChanges();
    changes.waiters.fetch_add(1);
    {
        std::unique_lock lock(changes.mutex);
        changes.changed.wait_for(lock, longest, [&] { return changes.serial.load() != seen; });
    }
    changes.waiters.fetch_sub(1);
}

void notePendingLabel(std::uint64_t address, std::uint64_t bytes) {
    auto& shared = pendingLabels();
    std::lock_guard lock(shared.mutex);
    const auto end = address + bytes;
    shared.ranges.emplace_back(address, end);
    if (bytes != 0u) {
        const auto firstPage = address >> 12u;
        const auto lastPage = (end - 1u) >> 12u;
        if (lastPage - firstPage >= 64u) {
            for (auto& word : shared.bloom) word.store(~std::uint64_t{0}, std::memory_order_release);
        } else {
            for (auto page = firstPage; page <= lastPage; ++page) {
                const auto bit = pendingLabelBloomBit(page);
                auto& word = shared.bloom[bit >> 6u];
                const auto updated = word.load(std::memory_order_relaxed) | (std::uint64_t{1} << (bit & 63u));
                word.store(updated, std::memory_order_release);
            }
        }
    }
    shared.count.store(shared.ranges.size(), std::memory_order_release);
}

void dropPendingLabel(std::uint64_t address, std::uint64_t bytes) {
    {
        auto& shared = pendingLabels();
        std::lock_guard lock(shared.mutex);
        const auto end = address + bytes;
        for (std::size_t index = 0; index < shared.ranges.size(); ++index) {
            if (shared.ranges[index].first != address || shared.ranges[index].second != end) continue;
            shared.ranges[index] = shared.ranges.back();
            shared.ranges.pop_back();
            break;
        }
        std::array<std::uint64_t, 4> nextBloom{};
        for (const auto& [begin, rangeEnd] : shared.ranges) {
            if (rangeEnd <= begin) continue;
            const auto firstPage = begin >> 12u;
            const auto lastPage = (rangeEnd - 1u) >> 12u;
            if (lastPage - firstPage >= 64u) {
                nextBloom.fill(~std::uint64_t{0});
                break;
            }
            for (auto page = firstPage; page <= lastPage; ++page) {
                const auto bit = pendingLabelBloomBit(page);
                nextBloom[bit >> 6u] |= std::uint64_t{1} << (bit & 63u);
            }
        }
        for (std::size_t word = 0; word < nextBloom.size(); ++word) {
            shared.bloom[word].store(nextBloom[word], std::memory_order_release);
        }
        shared.count.store(shared.ranges.size(), std::memory_order_release);
    }
    noteLabelChange();
}

bool LabelsPending(std::uint64_t address, std::uint64_t bytes) {
    if (bytes == 0u) return false;
    auto& shared = pendingLabels();
    if (shared.count.load(std::memory_order_acquire) == 0u) return false;
    const auto end = address + bytes;
    const auto firstPage = address >> 12u;
    const auto lastPage = (end - 1u) >> 12u;
    if (lastPage - firstPage < 64u) {
        bool hit = false;
        for (auto page = firstPage; page <= lastPage; ++page) {
            const auto bit = pendingLabelBloomBit(page);
            if ((shared.bloom[bit >> 6u].load(std::memory_order_acquire) & (std::uint64_t{1} << (bit & 63u))) != 0u) {
                hit = true;
                break;
            }
        }
        if (!hit) return false;
    }
    std::lock_guard lock(shared.mutex);
    for (const auto& [begin, rangeEnd] : shared.ranges) {
        if (begin < end && rangeEnd > address) return true;
    }
    return false;
}

using FlipKey = std::tuple<std::uint32_t, std::uint64_t, std::uint32_t>;

struct FlipHandOver {
    std::mutex mutex;
    std::map<FlipKey, std::function<void()>> handed;
    std::set<FlipKey> reached;
};

FlipHandOver& flipHandOver() {
    static FlipHandOver held;
    return held;
}

void runFlipRelease(const std::function<void()>& release) {
    try {
        release();
    } catch (const std::exception& error) {
        Record::RefuseUnrecorded("loop flip", 0, std::string("the flip release threw: ") + error.what());
    }
    FrameTimeline::Note(FrameTimeline::Point::Released);
}

ReadbackAhead::Fence labelFence(std::uint64_t address, std::span<const std::byte> bytes, std::uint32_t opcode) {
    std::uint64_t value = 0;
    if (!bytes.empty()) std::memcpy(&value, bytes.data(), std::min<std::size_t>(bytes.size(), sizeof(value)));
    return {ReadbackAhead::FenceKind::Label, opcode, address, value};
}

void deliverInterrupt(std::uint32_t queue, std::uint32_t context) {
    const auto* held = interruptHook.load(std::memory_order_acquire);
    if (held == nullptr || held->hook == nullptr) return;
    held->hook(held->owner, queue, context);
    totals().interrupts.fetch_add(1, std::memory_order_relaxed);
}

bool earlierWorkElsewhere(std::uint32_t self, std::uint64_t submission) {
    std::vector<std::pair<std::uint32_t, Progress*>> others;
    {
        std::lock_guard lock(progressMutex);
        for (const auto& [queue, progress] : progresses) {
            if (queue != self) others.emplace_back(queue, progress.get());
        }
    }
    for (const auto& [queue, progress] : others) {
        const std::string_view stage = progress->stage.load(std::memory_order_relaxed);
        if (stage == "waiting on memory") continue;
        if (progress->busySince.load(std::memory_order_acquire) != 0 && progress->busySubmission.load(std::memory_order_relaxed) < submission) return true;
        if (const auto front = QueueFor(queue).FrontSubmission(); front && *front < submission) return true;
    }
    return false;
}

std::atomic<std::uint64_t>& submitRequest() {
    static std::atomic<std::uint64_t> requested{0};
    return requested;
}

constexpr auto SectionClaimLimit = std::chrono::milliseconds(100);

struct GpuSection {
    void (*run)(void*) = nullptr;
    void* context = nullptr;
    std::exception_ptr error;
    bool finished = false;
};

struct GpuSections {
    std::mutex mutex;
    std::condition_variable changed;
    GpuSection* pending = nullptr;
    std::atomic<bool> waiting{false};
    std::uint64_t onLoop = 0;
    std::uint64_t onCaller = 0;
    double waitedMs = 0.0;
    double maxWaitedMs = 0.0;
    TickClock::time_point reported = TickClock::now();
};

GpuSections& gpuSections() {
    static auto& shared = *new GpuSections();
    return shared;
}

void runPendingGpuSection() {
    auto& sections = gpuSections();
    GpuSection* section = nullptr;
    {
        std::lock_guard lock(sections.mutex);
        section = std::exchange(sections.pending, nullptr);
        sections.waiting.store(false, std::memory_order_relaxed);
    }
    if (section == nullptr) return;
    sections.changed.notify_all();
    try {
        GuestMemory::TagGpuLockSite(GuestMemory::GpuLockSite::Present);
        std::lock_guard gpu(GuestMemory::GpuMutex());
        section->run(section->context);
    } catch (...) {
        section->error = std::current_exception();
    }
    {
        std::lock_guard lock(sections.mutex);
        section->finished = true;
    }
    sections.changed.notify_all();
}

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

bool presentsOnLoop() {
    static const bool enabled = [] {
        const char* value = RouteValue("APS5_RECODE_LOOP_PRESENT");
        return value != nullptr && std::string_view(value) == "1";
    }();
    return enabled;
}

struct WaitNote {
    std::uint64_t submission = 0;
    std::uint32_t offset = 0;
    std::uint64_t address = 0;
    std::uint64_t reference = 0;
    std::uint64_t mask = 0;
    std::uint32_t function = 0;
    std::uint64_t guest = 0;
    char source = ' ';
    double seconds = 0.0;
    double at = 0.0;
};

struct WaitHistory {
    std::mutex mutex;
    std::map<std::uint32_t, std::pair<std::array<WaitNote, 64>, std::size_t>> rings;
};

bool notesParkSites() {
    static const bool on = std::getenv("APS5_RECODE_PARK_SITES") != nullptr;
    return on;
}

struct ParkSite {
    std::uint64_t parks = 0;
    std::uint64_t nanoseconds = 0;
    std::uint64_t late = 0;
    std::int64_t lateNanoseconds = 0;
    std::uint64_t laterSubmission = 0;
    std::uint64_t missed = 0;
    std::uint32_t function = 0;
};

struct ParkSites {
    std::mutex mutex;
    std::map<std::tuple<std::uint32_t, std::uint64_t, std::uint32_t, bool>, ParkSite> sites;
    std::unordered_map<std::uint64_t, std::uint64_t> storeSubmissions;
    std::uint64_t parks = 0;
    std::uint64_t nanoseconds = 0;
    TickClock::time_point printed = TickClock::now();
};

ParkSites& parkSites() {
    static ParkSites sites;
    return sites;
}

void noteStoreSubmission(std::uint64_t address, std::uint64_t submission) {
    auto& state = parkSites();
    std::lock_guard lock(state.mutex);
    state.storeSubmissions[address] = submission;
}

void noteParkSite(std::uint32_t queue, std::uint64_t address, std::uint32_t producer, bool pendingAtPark, std::uint64_t nanoseconds, std::uint64_t waiterSubmission, std::int64_t parkedAt, bool missedAtPark, std::uint32_t function) {
    auto& state = parkSites();
    std::lock_guard lock(state.mutex);
    auto& entry = state.sites[{queue, address, producer, pendingAtPark}];
    entry.parks++;
    entry.nanoseconds += nanoseconds;
    if (missedAtPark) entry.missed++;
    entry.function = function;
    if (const auto found = state.storeSubmissions.find(address); found != state.storeSubmissions.end() && address != 0u) {
        if (found->second > waiterSubmission) entry.laterSubmission++;
        if (const auto submitted = FrameTimeline::SubmittedAt(found->second); submitted != 0 && submitted > parkedAt) {
            entry.late++;
            entry.lateNanoseconds += submitted - parkedAt;
        }
    }
    state.parks++;
    state.nanoseconds += nanoseconds;
    const auto now = TickClock::now();
    if (now - state.printed < std::chrono::seconds(10)) return;
    state.printed = now;
    std::vector<std::pair<std::tuple<std::uint32_t, std::uint64_t, std::uint32_t, bool>, ParkSite>> sorted(state.sites.begin(), state.sites.end());
    std::sort(sorted.begin(), sorted.end(), [](const auto& left, const auto& right) { return left.second.nanoseconds > right.second.nanoseconds; });
    std::string line;
    char text[160];
    char tail[128];
    for (std::size_t index = 0; index < sorted.size() && index < 8u; ++index) {
        const auto& [key, value] = sorted[index];
        const auto& [waiter, at, from, pending] = key;
        if (from == ~0u) std::snprintf(text, sizeof(text), "; q0x%x 0x%llx from guest%s: %llu parks %.1f ms", waiter, static_cast<unsigned long long>(at), pending ? " pending" : "", static_cast<unsigned long long>(value.parks), static_cast<double>(value.nanoseconds) / 1e6);
        else std::snprintf(text, sizeof(text), "; q0x%x 0x%llx from q0x%x%s: %llu parks %.1f ms", waiter, static_cast<unsigned long long>(at), from, pending ? " pending" : "", static_cast<unsigned long long>(value.parks), static_cast<double>(value.nanoseconds) / 1e6);
        std::snprintf(tail, sizeof(tail), " (function %u, an older recorded value passed it at the park %llu, store from a later submission %llu, submitted after the park %llu, %.1f ms after on average)", value.function, static_cast<unsigned long long>(value.missed), static_cast<unsigned long long>(value.laterSubmission), static_cast<unsigned long long>(value.late), value.late != 0u ? static_cast<double>(value.lateNanoseconds) / 1e6 / static_cast<double>(value.late) : 0.0);
        line += text;
        line += tail;
    }
    std::fprintf(stderr, "[recode-park-sites] 10 s: %llu parks %.1f ms%s\n", static_cast<unsigned long long>(state.parks), static_cast<double>(state.nanoseconds) / 1e6, line.c_str());
    state.sites.clear();
    state.parks = 0;
    state.nanoseconds = 0;
}

WaitHistory& waitHistory() {
    static WaitHistory history;
    return history;
}

class ItemReaper {
public:
    ItemReaper() {
        std::thread([this] { run(); }).detach();
    }

    void RetireBatch(std::vector<Item>& batch) {
        if (batch.empty()) return;
        {
            std::lock_guard lock(mutex);
            if (pending.empty()) {
                pending.swap(batch);
            } else {
                pending.insert(pending.end(), std::make_move_iterator(batch.begin()), std::make_move_iterator(batch.end()));
                batch.clear();
            }
        }
        wake.notify_one();
    }

private:
    void run() {
        AgcDriver::DriverDetail::NameDriverThread("rc item reaper");
        std::vector<Item> local;
        for (;;) {
            {
                std::unique_lock lock(mutex);
                wake.wait(lock, [&] { return !pending.empty(); });
                local.swap(pending);
            }
            local.clear();
        }
    }

    std::mutex mutex;
    std::condition_variable wake;
    std::vector<Item> pending;
};

ItemReaper& itemReaper() {
    static auto* reaper = new ItemReaper();
    return *reaper;
}

struct SparseFailure {
    std::uint64_t submission;
    VkResult result;
};

void requireResidency(std::uint64_t submission = 0) {
    const auto result = ResidencyService::Get().BindFailure();
    if (result != VK_SUCCESS) throw SparseFailure{submission, result};
}

void submitRecorder(Graphics::Recorder& recorder) {
    requireResidency();
    recorder.Submit();
}

template<class Run>
void runRecordWorker(Run run) {
    SparseFailure failure{};
    try {
        run();
        return;
    } catch (const SparseFailure& stopped) {
        failure = stopped;
    } catch (...) {
        failure.result = ResidencyService::Get().BindFailure();
        if (failure.result == VK_SUCCESS) throw;
    }
    if (const auto* hook = completionHook.load(std::memory_order_acquire); hook && hook->hook) {
        const auto reason = std::string("terminal sparse residency failure: Vulkan result ") + std::to_string(failure.result);
        hook->hook(hook->owner, failure.submission, std::make_exception_ptr(std::runtime_error(reason)));
    } else {
        std::fprintf(stderr, "[recode-loop] sparse bind failed without a completion hook: %d\n", static_cast<int>(failure.result));
    }
}

class Runner {
public:
    explicit Runner(std::uint32_t queue) : queue(queue) {}
#ifdef AGC_LABEL_SEQUENCE_TEST
    void StoreForTest(const Graphics::Context& context, std::uint64_t address, std::uint32_t value) {
        storeOpcode = 0x37u;
        storeBytes(context, address, std::as_bytes(std::span(&value, 1)));
    }
#endif
    ~Runner() {
        setDispatchPipelineWait(false);
        setPipelineHostStall(false);
        setPipelineClockPause(false);
    }
    Runner(const Runner&) = delete;
    Runner& operator=(const Runner&) = delete;

    void Run() {
        char name[16];
        std::snprintf(name, sizeof(name), "rc runner %x", static_cast<unsigned>(queue));
        AgcDriver::DriverDetail::NameDriverThread(name);
        HostStall::MarkGuestBlockingThread();
        StartLoopSampler(queue);
        auto& items = QueueFor(queue);
        Attach();
        for (;;) {
            stage("waiting for operations");
            auto item = items.Pop(std::chrono::milliseconds(1));
            Report();
            if (!item) {
                stage("reaping while idle");
                settleIdle();
                continue;
            }
            static const bool keepsSubmissionOrder = std::getenv("APS5_RECODE_SUBMISSION_ORDER") != nullptr;
            if (keepsSubmissionOrder && (item->operation.kind == OpKind::Dispatch || item->operation.kind == OpKind::DispatchIndirect || IsDraw(item->operation.kind))) {
                stage("yielding to earlier submissions");
                const auto yieldStarted = TickClock::now();
                while (earlierWorkElsewhere(queue, item->operation.submission) && TickClock::now() - yieldStarted < std::chrono::milliseconds(5)) std::this_thread::sleep_for(std::chrono::microseconds(50));
            }
            Step(std::move(*item));
        }
    }

    void Attach(bool sharedThread = false) {
        busy = &progressFor(queue);
        parkable = sharedThread;
    }

    void Report() {
        if (TickClock::now() - reported <= std::chrono::seconds(10)) return;
        reported = TickClock::now();
        std::fprintf(stderr, "[recode-loop] queue 0x%x: %s%s\n[recode-loop] queue 0x%x stages (10 s): %s\n", queue, Line().c_str(), stuckLine().c_str(), queue, stageLine().c_str());
        if (CommandEncoder::Enabled()) std::fprintf(stderr, "%s\n", CommandEncoder::Line().c_str());
        if (queue == 0u && RecordTape::CensusActive()) std::fprintf(stderr, "%s\n", RecordTape::CensusLine().c_str());
    }

    void Step(Item item) {
        if (renderingStopped) return;
        requireResidency(item.operation.submission);
        const MemoryCore::RecordingSubmission recordingSubmission(item.operation.submission);
        auto& progress = *busy;
        stage("operation");
        lastWork = TickClock::now();
        static FastTls<TickClock::time_point> lastThreadEpochBumpTls;
        auto& lastThreadEpochBump = lastThreadEpochBumpTls.Get();
        const bool newSubmission = item.operation.submission != lastSubmission;
        const bool safetyDue = lastThreadEpochBump != TickClock::time_point{} && lastWork - lastThreadEpochBump >= std::chrono::milliseconds(8);
        if (safetyDue) {
            lastSubmission = item.operation.submission;
            lastThreadEpochBump = lastWork;
            MemoryCore::Get().BumpConsumeEpoch();
        } else if (newSubmission) {
            lastSubmission = item.operation.submission;
            if (lastThreadEpochBump == TickClock::time_point{}) lastThreadEpochBump = lastWork;
            MemoryCore::Get().BumpStateEpoch();
        } else if (lastThreadEpochBump == TickClock::time_point{}) {
            lastThreadEpochBump = lastWork;
        }
        noteSharedWork(lastWork);
        progress.busySubmission.store(item.operation.submission, std::memory_order_relaxed);
        progress.busyOffset.store(item.operation.packetOffset, std::memory_order_relaxed);
        progress.busyOpcode.store(item.operation.opcode, std::memory_order_relaxed);
        progress.busySince.store(nowNanoseconds(), std::memory_order_release);
        try {
            if (!item.guards.empty()) stage("checking guards");
            if (item.guards.empty() || guardsPass(item)) handle(item);
            else if (item.operation.kind == OpKind::Flip) releaseFlip(item);
            else trace(item, "skip");
            if (renderingStopped) {
                progress.busySince.store(0, std::memory_order_release);
                return;
            }
            requireResidency(item.operation.submission);
            if (parkNext) {
                parkNext = false;
                parkedPending = notesParkSites() && item.operation.kind == OpKind::Wait && LabelsPending(item.operation.address, static_cast<std::size_t>(item.operation.size));
                if (notesParkSites()) {
                    parkedSteady = FrameTimeline::SteadyNow();
                    const auto& waited = item.operation;
                    parkedMissed = waited.kind == OpKind::Wait && Labels::Table().IssuedAfter(waited.address, static_cast<std::size_t>(waited.size), 0u, [&](std::uint64_t value) { return Pm4::WaitCompares(waited.function, waited.value, waited.mask, value); }).has_value();
                }
                parked = std::move(item);
                if (parkedForPipeline) {
                    setPipelineHostStall(true);
                    setPipelineClockPause(true);
                }
                parkedSince = lastWork;
                parkedWarned = lastWork;
                progress.busySince.store(0, std::memory_order_release);
                stage("waiting on memory");
                return;
            }
            stage("finishing an operation");
        } catch (const std::exception& error) {
            parkNext = false;
            parkedForPipeline = false;
            setPipelineHostStall(false);
            setDispatchPipelineWait(false);
            setPipelineClockPause(false);
            requireResidency(item.operation.submission);
            Record::RefuseUnrecorded("loop operation", 0, std::string("record loop threw: ") + error.what());
            totals().refused.fetch_add(1, std::memory_order_relaxed);
        }
        finish(item);
        CommandEncoder::Flush();
        retireItem(std::move(item));
    }

    [[nodiscard]] bool Parked() const {
        return parked.has_value();
    }

    [[nodiscard]] bool LockMissed() const {
        return lockMissed;
    }

    [[nodiscard]] bool AwaitsOwnWork() const {
        if (!parked) return false;
        if (parkedForPipeline || parked->operation.kind == OpKind::RenderingWait) return true;
        return LabelsPending(parked->operation.address, static_cast<std::size_t>(parked->operation.size));
    }

    [[nodiscard]] std::uint32_t Queue() const {
        return queue;
    }

    bool Resume() {
        if (!parked) return false;
        static const bool gatesThreads = std::getenv("APS5_SAMPLE_THREADS_GATED") != nullptr;
        if ((gatesThreads || tracedStoreAddress() != 0u) && !stallGateOpen && TickClock::now() - parkedSince > std::chrono::milliseconds(300)) {
            if (gatesThreads) GateThreadsSampler(true);
            stallsOpen().fetch_add(1, std::memory_order_relaxed);
            stallGateOpen = true;
        }
        const bool resumed = resumeParked();
        if (resumed && stallGateOpen) {
            if (gatesThreads) GateThreadsSampler(false);
            stallsOpen().fetch_sub(1, std::memory_order_relaxed);
            stallGateOpen = false;
        }
        return resumed;
    }

    bool resumeParked() {
        requireResidency(parked->operation.submission);
        const auto& operation = parked->operation;
        if (parkedForPipeline) {
            const auto device = Resolve::AttachedDevice();
            if (device != nullptr && parked->resolved != nullptr) {
                const bool pending = IsDraw(operation.kind) ? Record::RecordDrawPipelinePending(device->graphicsContextRef(), *parked->resolved, true) : Record::RecordDispatchPipelinePending(device->graphicsContextRef(), *device, *parked->resolved);
                if (pending) {
                    prebuildDrawsAhead(*device);
                    if (const auto now = TickClock::now(); now - parkedWarned > waitReport()) {
                        parkedWarned = now;
                        std::fprintf(stderr, "[recode-loop] queue 0x%x waits %.1f s for a %s pipeline build (parked on the shared record thread, submission %llu; %zu queued operations looked at, %llu draws behind it found building)\n", queue, std::chrono::duration<double>(now - parkedSince).count(), IsDraw(operation.kind) ? "draw" : "dispatch", static_cast<unsigned long long>(operation.submission), aheadScanned, static_cast<unsigned long long>(aheadPending));
                    }
                    return false;
                }
            }
            parkedForPipeline = false;
            setPipelineHostStall(false);
            setDispatchPipelineWait(false);
            setPipelineClockPause(false);
            StoryQueueParked_nid_no_patch(queue, false);
            auto item = std::move(*parked);
            parked.reset();
            MemoryCore::Get().BumpConsumeEpoch();
            Step(std::move(item));
            return true;
        }
        if (operation.kind == OpKind::RenderingWait) {
            if (!renderingReady(*parked)) {
                if (renderingStopped) {
                    parked.reset();
                    return true;
                }
                if (const auto now = TickClock::now(); now - parkedWarned > waitReport()) {
                    parkedWarned = now;
                    std::fprintf(stderr, "[recode-loop] queue 0x%x waits %.1f s for rendering (packet offset %llu; parked on the shared record thread, submission %llu)\n", queue, std::chrono::duration<double>(now - parkedSince).count(), static_cast<unsigned long long>(operation.packetOffset), static_cast<unsigned long long>(operation.submission));
                }
                return false;
            }
        } else if (!probeWait(operation, parkedSince)) {
            if (const auto now = TickClock::now(); now - parkedWarned > waitReport()) {
                parkedWarned = now;
                const auto latest = Labels::Table().Latest(operation.address, static_cast<std::size_t>(operation.size));
                const bool readable = GuestMemory::Accessible(reinterpret_cast<const void*>(static_cast<std::uintptr_t>(operation.address)), static_cast<std::size_t>(operation.size));
                std::fprintf(stderr, "[recode-loop] queue 0x%x waits %.1f s at 0x%llx (function %u ref 0x%llx mask 0x%llx; guest 0x%llx, label table %s0x%llx, pending %d; parked on the shared record thread, submission %llu)\n", queue, std::chrono::duration<double>(now - parkedSince).count(), static_cast<unsigned long long>(operation.address), static_cast<unsigned>(operation.function), static_cast<unsigned long long>(operation.value), static_cast<unsigned long long>(operation.mask), readable ? static_cast<unsigned long long>(Pm4::LoadLabel(operation.address, static_cast<std::size_t>(operation.size))) : 0ull, latest ? "" : "none ", latest ? static_cast<unsigned long long>(latest->value) : 0ull, LabelsPending(operation.address, static_cast<std::size_t>(operation.size)) ? 1 : 0, static_cast<unsigned long long>(operation.submission));
            }
            return false;
        }
        if (longFrameNanoseconds() != 0u) noteGapWait(*parked);
        if (notesParkSites()) {
            const auto latest = operation.kind == OpKind::RenderingWait ? std::nullopt : Labels::Table().Latest(operation.address, static_cast<std::size_t>(operation.size));
            noteParkSite(queue, operation.kind == OpKind::RenderingWait ? 0u : operation.address, latest ? latest->queue : ~0u, parkedPending, static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(TickClock::now() - parkedSince).count()), operation.submission, parkedSteady, parkedMissed, operation.function);
        }
        auto item = std::move(*parked);
        parked.reset();
        if (item.operation.kind == OpKind::RenderingWait) MemoryCore::Get().BumpConsumeEpoch();
        stage("finishing an operation");
        finish(item);
        CommandEncoder::Flush();
        retireItem(std::move(item));
        return true;
    }

    void noteGapWait(const Item& item) {
        const auto& operation = item.operation;
        const auto spent = static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(TickClock::now() - parkedSince).count());
        auto& gap = gapStages();
        gap.parkedNanoseconds += spent;
        if (spent >= 50000000u) gap.longWaits++;
        if (spent <= gap.longestWait) return;
        gap.longestWait = spent;
        gap.longestQueue = queue;
        gap.longestAddress = operation.kind == OpKind::RenderingWait ? 0u : operation.address;
        gap.longestValue = operation.value;
        gap.longestFromTable = operation.kind != OpKind::RenderingWait && Labels::Table().Latest(operation.address, static_cast<std::size_t>(operation.size)).has_value();
        gap.longestSubmission = operation.submission;
    }

    void Idle(bool settleRecorder = true) {
        if (!retiredItems.empty()) itemReaper().RetireBatch(retiredItems);
        if (settleRecorder) {
            stage("reaping while idle");
            settleIdle();
        } else {
            reportIdle();
        }
        stage("waiting for operations");
    }

    void SettleSharedIdle() {
        stage("reaping while idle");
        settleIdle();
        stage("waiting for operations");
    }

    void EndBurst() {
        if (burstNeedsFence) {
            burstNeedsFence = false;
            auto& progress = *busy;
            std::atomic_thread_fence(std::memory_order_seq_cst);
            if (progress.waiters.load(std::memory_order_seq_cst) != 0u) {
                std::lock_guard lock(progress.mutex);
                progress.advanced.notify_all();
            }
        }
        if (!Parked()) stage("waiting for other queues");
    }

private:
    std::vector<Item> retiredItems;

    void retireItem(Item&& item) {
        if (item.resolved == nullptr && item.submission == nullptr && item.words.empty() && item.guards.empty() && item.payload.empty()) return;
        retiredItems.push_back(std::move(item));
        if (retiredItems.size() >= 64u) itemReaper().RetireBatch(retiredItems);
    }

    void finish(const Item& item) {
        requireResidency(item.operation.submission);
        auto& progress = *busy;
        progress.busySince.store(0, std::memory_order_release);
        progress.offset.store(item.operation.packetOffset, std::memory_order_relaxed);
        progress.submission.store(item.operation.submission, std::memory_order_relaxed);
        progress.any.store(true, std::memory_order_release);
        const bool graphicsOp = IsDraw(item.operation.kind) || IsDispatch(item.operation.kind);
        if (!graphicsOp || progress.waiters.load(std::memory_order_relaxed) != 0u) {
            burstNeedsFence = false;
            std::atomic_thread_fence(std::memory_order_seq_cst);
            if (progress.waiters.load(std::memory_order_seq_cst) != 0u) {
                std::lock_guard lock(progress.mutex);
                progress.advanced.notify_all();
            }
        } else {
            burstNeedsFence = true;
        }
        if (item.operation.kind == OpKind::RenderingWait || item.operation.kind == OpKind::Flip) MemoryCore::Get().BumpConsumeEpoch();
        if (submitRequest().load(std::memory_order_relaxed) != 0u) honourSubmitRequest();
        if (++opsSinceKeep >= 8u || !graphicsOp) {
            opsSinceKeep = 0;
            stage("keeping recorder moving");
            keepRecorderMoving();
            stage("finishing an operation");
        }
        if (!RecordMutex().HeldByThisThread() && gpuSections().waiting.load(std::memory_order_acquire)) {
            stage("present section");
            runPendingGpuSection();
            stage("finishing an operation");
        }
    }

    void reportIdle() {
        const auto now = TickClock::now();
        if (lastWork.time_since_epoch().count() == 0 || now - lastWork < std::chrono::seconds(5) || now - lastIdleReport < std::chrono::seconds(5)) return;
        lastIdleReport = now;
        std::string line;
        for (const auto& stored : recent) {
            if (stored.address == 0u) continue;
            std::uint64_t guest = 0;
            if (GuestMemory::Accessible(reinterpret_cast<const void*>(static_cast<std::uintptr_t>(stored.address)), stored.bytes)) std::memcpy(&guest, reinterpret_cast<const void*>(static_cast<std::uintptr_t>(stored.address)), stored.bytes);
            char text[96];
            std::snprintf(text, sizeof(text), " 0x%llx stored 0x%llx guest 0x%llx;", static_cast<unsigned long long>(stored.address), static_cast<unsigned long long>(stored.value), static_cast<unsigned long long>(guest));
            line += text;
        }
        const auto device = Resolve::AttachedDevice();
        const auto* recorder = device != nullptr ? device->graphicsContextRef().recorder : nullptr;
        std::fprintf(stderr, "[recode-loop] queue 0x%x idle %.1f s, recorder %s; last label stores:%s\n%s\n[recode-lanes] %s\n", queue, std::chrono::duration<double>(now - lastWork).count(), recorder == nullptr ? "none" : recorder->Idle() ? "idle" : "busy", line.c_str(), Releases::Line().c_str(), Resolve::LaneLine().c_str());
    }

    void honourSubmitRequest() {
        const auto requested = submitRequest().load(std::memory_order_acquire);
        if (requested == 0u) return;
        const auto device = Resolve::AttachedDevice();
        if (device == nullptr) return;
        std::lock_guard lock(RecordMutex());
        auto* recorder = device->graphicsContextRef().recorder;
        if (recorder == nullptr) return;
        if (recorder->Submissions() < requested && !recorder->Idle()) {
            submitRecorder(*recorder);
            noteSharedSubmit(TickClock::now());
        }
        auto expected = requested;
        if (recorder->Submissions() >= requested || recorder->Idle()) submitRequest().compare_exchange_strong(expected, 0u, std::memory_order_acq_rel);
    }

    void keepRecorderMoving() {
        if (!KeepsRecorder()) return;
        const auto now = TickClock::now();
        const auto urgentPending = Graphics::Recorder::PendingUrgentSince();
        const auto pending = Graphics::Recorder::PendingLabelSince();
        bool labelDue = false;
        if (urgentPending.has_value() || pending.has_value()) {
            const auto steadyNow = std::chrono::steady_clock::now();
            if (urgentPending.has_value() && steadyNow - *urgentPending >= urgentLabelDeadline()) labelDue = true;
            else if (pending.has_value() && steadyNow - *pending >= recorderLabelDeadline()) labelDue = true;
        }
        const bool capped = Graphics::Recorder::RecordedWorkSinceSubmit() >= RecorderBatchCap;
        const bool completed = Graphics::Recorder::HasCompletedInFlight();
        const bool reapDue = completed || ((Graphics::Recorder::PendingCompletionLabels() != 0 || Graphics::Recorder::PendingWriteBackCompletions() != 0) && now - lastReap >= RecorderReapInterval);
        if (!labelDue && !capped && !reapDue) return;
        const auto device = Resolve::AttachedDevice();
        if (device == nullptr) return;
        std::unique_lock lock(RecordMutex(), std::defer_lock);
        if (labelDue || capped) lock.lock();
        else if (!lock.try_lock()) return;
        auto* recorder = device->graphicsContextRef().recorder;
        if (recorder == nullptr) return;
        const auto liveUrgent = Graphics::Recorder::PendingUrgentSince();
        const auto livePending = Graphics::Recorder::PendingLabelSince();
        bool submitForLabel = false;
        if (liveUrgent.has_value() || livePending.has_value()) {
            const auto steadyNow = std::chrono::steady_clock::now();
            if (liveUrgent.has_value() && steadyNow - *liveUrgent >= urgentLabelDeadline()) submitForLabel = true;
            else if (livePending.has_value()) {
                const auto effectiveDeadline = recorder->RenderPassOpen() ? std::max(recorderLabelDeadline(), passLabelDeadline()) : recorderLabelDeadline();
                submitForLabel = steadyNow - *livePending >= effectiveDeadline;
            }
        }
        if (submitForLabel || (capped && Graphics::Recorder::RecordedWorkSinceSubmit() >= RecorderBatchCap)) {
            submitRecorder(*recorder);
            lastSubmit = now;
            noteSharedSubmit(now);
            totals().keptSubmits.fetch_add(1, std::memory_order_relaxed);
        }
        if (reapDue) {
            lastReap = now;
            if (recorder->Reap()) totals().keptReaps.fetch_add(1, std::memory_order_relaxed);
        }
    }

    void settleIdle() {
        requireResidency();
        lockMissed = false;
        if (Record::RunNotesPending()) Record::FlushRunNotes();
        reportIdle();
        honourSubmitRequest();
        keepRecorderMoving();
        if (!RecordMutex().HeldByThisThread() && gpuSections().waiting.load(std::memory_order_acquire)) {
            stage("present section");
            runPendingGpuSection();
            stage("reaping while idle");
        }
        const auto device = Resolve::AttachedDevice();
        if (device == nullptr) return;
        std::unique_lock lock(RecordMutex(), std::try_to_lock);
        if (!lock.owns_lock()) {
            lockMissed = true;
            return;
        }
        auto* recorder = device->graphicsContextRef().recorder;
        if (recorder == nullptr || recorder->Idle()) return;
        const auto recentWork = loadSharedWork();
        const auto now = TickClock::now();
        const bool deferIdleSubmit = !Graphics::Recorder::PendingUrgentSince().has_value() && recentWork.time_since_epoch().count() != 0 && now - recentWork < idleSubmitDelay();
        if (!deferIdleSubmit) {
            submitRecorder(*recorder);
            noteSharedSubmit(now);
        }
        if (recorder->Reap()) totals().idleReaps.fetch_add(1, std::memory_order_relaxed);
    }

    void trace(const Item& item, const char* stage) const {
        static const bool traced = std::getenv("APS5_RECODE_TRACE_LOOP") != nullptr;
        static const std::uint64_t watched = [] {
            const char* value = std::getenv("APS5_RECODE_TRACE_LOOP_ADDRESS");
            return value != nullptr ? std::strtoull(value, nullptr, 16) : 0ull;
        }();
        static std::atomic<std::uint32_t> lines{0};
        const auto& operation = item.operation;
        if (watched != 0u && (operation.address > watched || operation.address + std::max<std::uint64_t>(operation.size, 1u) <= watched)) return;
        if ((!traced && watched == 0u) || lines.fetch_add(1, std::memory_order_relaxed) >= (watched != 0u ? 4000u : 400u)) return;
        const auto select = item.words.size() >= 8u && operation.opcode == 0x49u ? (item.words[2] >> 24u) & 7u : 0u;
        const auto context = item.words.size() >= 8u && operation.opcode == 0x49u ? item.words[7] : 0u;
        std::fprintf(stderr, "[recode-loop-trace] %s runner 0x%x q%u kind %u submission %llu offset %u opcode 0x%x address 0x%llx size %llu value 0x%llx function %u words %zu interrupt %u context 0x%x\n", stage, queue, operation.queue, static_cast<unsigned>(operation.kind), static_cast<unsigned long long>(operation.submission), operation.packetOffset, operation.opcode, static_cast<unsigned long long>(operation.address), static_cast<unsigned long long>(operation.size), static_cast<unsigned long long>(operation.value), static_cast<unsigned>(operation.function), item.words.size(), select, context);
    }

    bool renderingReady(const Item& item) {
        try {
            if (renderingDone.valid()) {
                if (renderingDone.wait_for(std::chrono::seconds(0)) != std::future_status::ready) return false;
                renderingDone.get();
                return true;
            }
            if (!item.submission) throw std::runtime_error("missing rendering submission");
            const auto& wait = item.submission->renderingWaits.at(item.operation.packetOffset);
            if (!wait) throw std::runtime_error("missing rendering ticket");
            if (!parkable) {
                wait->Wait();
                return true;
            }
            if (const auto ready = wait->Poll()) return *ready;
            std::packaged_task<void()> task([ticket = wait] { ticket->Wait(); });
            renderingDone = task.get_future();
            std::thread([task = std::move(task)]() mutable {
                task();
                Wake();
            }).detach();
            return false;
        } catch (const ProcessShutdown&) {
            renderingStopped = true;
        } catch (...) {
            renderingStopped = true;
            if (const auto* hook = completionHook.load(std::memory_order_acquire); hook != nullptr && hook->hook != nullptr) {
                hook->hook(hook->owner, item.operation.submission, std::current_exception());
            } else {
                std::fprintf(stderr, "[recode-loop] queue 0x%x rendering wait failed without a completion hook\n", queue);
            }
        }
        return false;
    }

    void handle(const Item& item) {
        trace(item, "take");
        if (Record::RunNotesPending()) {
            const auto kind = item.operation.kind;
            const bool operation = item.resolved != nullptr && item.guards.empty() && (kind == OpKind::Draw || kind == OpKind::DrawIndirect || kind == OpKind::Dispatch || kind == OpKind::DispatchIndirect);
            Record::NoteLoopItem(item.operation.queue, item.operation.structure.run, operation);
        }
        if (item.operation.predicated && item.guards.empty()) totals().predicated.fetch_add(1, std::memory_order_relaxed);
        if (item.operation.kind == OpKind::SubmissionEnd) {
            if (const auto* hook = completionHook.load(std::memory_order_acquire); hook != nullptr && hook->hook != nullptr) hook->hook(hook->owner, item.operation.submission, nullptr);
            return;
        }
        if (item.operation.kind == OpKind::RenderingWait) {
            stage("waiting for rendering");
            parkNext = !renderingReady(item) && !renderingStopped;
            return;
        }
        if (item.operation.kind == OpKind::Flip) {
            releaseFlip(item);
            return;
        }
        const auto device = Resolve::AttachedDevice();
        if (device == nullptr) {
            if (item.operation.kind != OpKind::Wait && item.operation.kind != OpKind::Flip && item.operation.kind != OpKind::Marker && item.operation.kind != OpKind::SubmissionEnd && item.operation.kind != OpKind::RenderingWait) Record::RefuseUnrecorded("loop operation", 0, "the recode has no device yet");
            return;
        }
        switch (item.operation.kind) {
            case OpKind::Draw:
            case OpKind::DrawIndirect:
                stage("recording a draw");
                draw(*device, item);
                return;
            case OpKind::Dispatch:
            case OpKind::DispatchIndirect:
                stage("recording a dispatch");
                dispatch(*device, item);
                return;
            case OpKind::LabelStore:
            case OpKind::Copy:
            case OpKind::Fill:
                noteComputeBarrier(*device);
                stage("storing");
                store(*device, item);
                if (item.operation.kind == OpKind::Copy || item.operation.kind == OpKind::Fill) MemoryCore::Get().BumpStateEpoch();
                return;
            case OpKind::Wait:
                noteComputeBarrier(*device);
                stage("waiting on memory");
                wait(*device, item);
                return;
            case OpKind::Flip:
            case OpKind::SubmissionEnd:
                noteComputeBarrier(*device);
                return;
            case OpKind::RenderingWait: return;
            case OpKind::Marker:
                stage("sealing pass writes");
                sealPassWrites(*device, item.operation.value != 0u);
                return;
        }
    }

    struct Decided {
        std::uint64_t submission = 0;
        std::size_t start = 0;
        bool condition = false;
        bool passes = true;
    };

    bool guardsPass(const Item& item) {
        totals().guarded.fetch_add(1, std::memory_order_relaxed);
        for (const auto& guard : item.guards) {
            const auto known = std::find_if(decided.begin(), decided.end(), [&](const Decided& entry) { return entry.submission == guard.submission && entry.start == guard.start && entry.condition == guard.condition; });
            const bool passes = known != decided.end() ? known->passes : evaluate(guard);
            if (known == decided.end()) decided[decidedNext++ % decided.size()] = {guard.submission, guard.start, guard.condition, passes};
            if (!passes) {
                totals().skipped.fetch_add(1, std::memory_order_relaxed);
                noteGuard(item, guard, false);
                return false;
            }
        }
        if (!item.guards.empty()) noteGuard(item, item.guards.front(), true);
        return true;
    }

    void noteGuard(const Item& item, const OperationGuard& guard, bool passes) const {
        static const bool noted = std::getenv("APS5_RECODE_HANG_PROGRAMS") != nullptr;
        if (!noted) return;
        static const auto origin = TickClock::now();
        const auto address = guard.condition ? (static_cast<std::uint64_t>(guard.words[1]) | (static_cast<std::uint64_t>(guard.words[2]) << 32u)) : guard.predication.address;
        auto& history = waitHistory();
        std::lock_guard lock(history.mutex);
        auto& [ring, next] = history.rings[queue];
        ring[next++ % ring.size()] = {item.operation.submission, static_cast<std::uint32_t>(item.operation.packetOffset), address, static_cast<std::uint64_t>(item.operation.opcode), 0u, guard.condition ? 100u : 101u, 0u, passes ? 'r' : 's', 0.0, std::chrono::duration<double>(TickClock::now() - origin).count()};
    }

    void settle(VulkanDevice& device, const char* why = "settling recorded work") {
        stage(why);
        static const bool polls = std::getenv("APS5_RECODE_SETTLE_POLLS") != nullptr;
        for (;;) {
            bool idle = true;
            std::uint64_t submitted = 0;
            Graphics::Recorder* recorder = nullptr;
            {
                std::lock_guard lock(RecordMutex());
                recorder = device.graphicsContextRef().recorder;
                if (recorder != nullptr && !recorder->Idle()) {
                    submitRecorder(*recorder);
                    static_cast<void>(recorder->Reap());
                    idle = recorder->Idle();
                    submitted = recorder->Submissions();
                }
            }
            if (idle) break;
            if (polls || recorder == nullptr || submitted == 0u || recorder->TimelineValue() == 0u) std::this_thread::sleep_for(std::chrono::microseconds(50));
            else recorder->WaitSerial(submitted);
        }
        Record::DrainHostCopies();
    }

    bool evaluate(const OperationGuard& guard) {
        totals().conditionsRead.fetch_add(1, std::memory_order_relaxed);
        const auto conditionAddress = guard.condition ? (static_cast<std::uint64_t>(guard.words[1]) | (static_cast<std::uint64_t>(guard.words[2]) << 32u)) : guard.predication.address;
        const auto conditionBytes = guard.condition ? 4u : Pm4::PredicationBytes(guard.predication);
        static const bool settlesEveryCondition = std::getenv("APS5_RECODE_SETTLE_CONDITIONS") != nullptr;
        if (const auto device = Resolve::AttachedDevice(); device != nullptr && settlesEveryCondition) settle(*device, "settling for every condition");
        else if (const auto device = Resolve::AttachedDevice(); device != nullptr && (guard.predication.operation == 1u || MemoryCore::Get().GpuWritesPending(conditionAddress, conditionBytes) || LabelsPending(conditionAddress, conditionBytes))) settle(*device, guard.predication.operation == 1u ? "settling for a Z-pass condition" : MemoryCore::Get().GpuWritesPending(conditionAddress, conditionBytes) ? "settling for a GPU-written condition" : "settling for a label condition");
        stage("reading a condition");
        if (guard.condition) {
            const auto address = static_cast<std::uint64_t>(guard.words[1]) | (static_cast<std::uint64_t>(guard.words[2]) << 32u);
            MemoryCore::Get().FlushGpuWrites(address, 4u);
            const auto value = Pm4::ReadCondition(guard.words);
            traceGuard(guard, address, value, value != 0u);
            return value != 0u;
        }
        static FastTls<QueueState> probeTls;
        auto& probe = probeTls.Get();
        probe.predication = guard.predication;
        probe.sampleDumpBlocks = guard.sampleDumpBlocks;
        MemoryCore::Get().FlushGpuWrites(guard.predication.address, Pm4::PredicationBytes(guard.predication));
        const bool passes = Pm4::PredicationPasses(probe);
        std::uint64_t first = 0;
        if (GuestMemory::Accessible(reinterpret_cast<const void*>(static_cast<std::uintptr_t>(guard.predication.address)), 16u)) std::memcpy(&first, reinterpret_cast<const void*>(static_cast<std::uintptr_t>(guard.predication.address + 8u)), 8u);
        traceGuard(guard, guard.predication.address, first, passes);
        return passes;
    }

    void traceGuard(const OperationGuard& guard, std::uint64_t address, std::uint64_t value, bool passes) const {
        static const bool traced = std::getenv("APS5_RECODE_TRACE_LOOP") != nullptr;
        static std::atomic<std::uint32_t> lines{0};
        if (!traced || lines.fetch_add(1, std::memory_order_relaxed) >= 300u) return;
        std::fprintf(stderr, "[recode-loop-trace] guard q%u submission %llu range %zu-%zu %s operation %u blocks 0x%x when-set %d at 0x%llx value 0x%llx: %s\n", queue, static_cast<unsigned long long>(guard.submission), guard.start, guard.end, guard.condition ? "COND_EXEC" : "predication", guard.predication.operation, guard.sampleDumpBlocks, guard.predication.executeWhenSet ? 1 : 0, static_cast<unsigned long long>(address), static_cast<unsigned long long>(value), passes ? "runs" : "skips");
    }

    void releaseFlip(const Item& item) {
        openLabelBatch.reset();
        stage("releasing a flip");
        FrameTimeline::Note(FrameTimeline::Point::RecordFlip);
        if (RecordTape::CensusActive()) RecordTape::NoteFrame();
        Record::NoteRecordFrame();
        totals().flips.fetch_add(1, std::memory_order_relaxed);
        auto& shared = flipHandOver();
        const FlipKey key{item.operation.queue, item.operation.submission, item.operation.packetOffset};
        static const bool traced = std::getenv("APS5_RECODE_TRACE_LOOP") != nullptr;
        if (traced) std::fprintf(stderr, "[recode-loop-trace] flip reached q%u submission %llu offset %u\n", item.operation.queue, static_cast<unsigned long long>(item.operation.submission), item.operation.packetOffset);
        std::function<void()> release;
        {
            std::lock_guard lock(shared.mutex);
            const auto found = shared.handed.find(key);
            if (found == shared.handed.end()) {
                shared.reached.insert(key);
                return;
            }
            release = std::move(found->second);
            shared.handed.erase(found);
        }
        totals().flipsReleased.fetch_add(1, std::memory_order_relaxed);
        Downgrades::NoteFrame();
        runFlipRelease(release);
        reportGap();
    }

    static std::uint64_t codeOf(const Item& item) {
        return item.resolved != nullptr && !item.resolved->stages.empty() ? item.resolved->stages.back().program.codeAddress : 0u;
    }

    static bool prebuildsAhead() {
        static const bool enabled = [] {
            const char* value = std::getenv("APS5_RECODE_PREBUILD_AHEAD");
            return value == nullptr || std::string_view(value) != "0";
        }();
        return enabled;
    }

    void startAhead(VulkanDevice& device) {
        aheadScanned = 0;
        aheadPending = 0;
        prebuildDrawsAhead(device);
    }

    void prebuildDrawsAhead(VulkanDevice& device) {
        if (!prebuildsAhead()) return;
        constexpr std::size_t aheadLimit = 512;
        static FastTls<std::vector<std::pair<bool, std::shared_ptr<const Resolve::ResolvedDraw>>>> aheadTls;
        auto& ahead = aheadTls.Get();
        ahead.clear();
        aheadScanned += QueueFor(queue).CollectLeadingPipelineOps(aheadScanned, aheadLimit, ahead);
        for (const auto& [isDispatch, next] : ahead) {
            if (isDispatch) Record::PrebuildDispatch(device.graphicsContextRef(), device, *next);
            else if (Record::RecordDrawPipelinePending(device.graphicsContextRef(), *next)) ++aheadPending;
        }
        ahead.clear();
    }

    void draw(VulkanDevice& device, const Item& item) {
        if (item.colorMetadataPass) {
            std::lock_guard lock(RecordMutex());
            stage("recording a metadata pass");
            std::string reason;
            if (Record::RecordColorMetadataPass(device.graphicsContextRef(), *item.colorMetadataPass, reason)) totals().draws.fetch_add(1, std::memory_order_relaxed);
            else {
                Record::RefuseUnrecorded("metadata pass", 0, reason);
                totals().refused.fetch_add(1, std::memory_order_relaxed);
            }
            return;
        }
        if (item.depthExpandPass) {
            std::string reason;
            if (!item.parameters) reason = "draw parameters not decoded";
            else if (item.parameters->indirect) reason = "indirect DB expand";
            else if (item.parameters->indexCount == 0u || item.parameters->instanceCount == 0u) return;
            std::lock_guard lock(RecordMutex());
            stage("recording a depth expand pass");
            if (reason.empty() && Record::RecordDepthExpandPass(device.graphicsContextRef(), *item.depthExpandPass, reason)) totals().draws.fetch_add(1, std::memory_order_relaxed);
            else {
                Record::RefuseUnrecorded("depth expand pass", 0, reason);
                totals().refused.fetch_add(1, std::memory_order_relaxed);
            }
            return;
        }
        if (item.resolved == nullptr || !item.parameters) {
            Record::RefuseUnrecorded("draw", codeOf(item), item.resolved == nullptr ? "" : "draw parameters not decoded");
            totals().refused.fetch_add(1, std::memory_order_relaxed);
            return;
        }
        if (RecordTape::CensusActive()) RecordTape::NoteOperation(*item.resolved, false);
        std::string reason;
        stage("draw precheck");
        if (item.offsetRefusal) reason = item.offsetRefusal;
        else if (!device.graphicsContextRef().drawIndirectFirstInstance && Resolve::NeedsIndirectFirstInstance(*item.parameters)) reason = "indirect draw: the device takes no first instance";
        if (!reason.empty() || !Record::RecordPrecheck(*item.resolved, *item.parameters, reason)) {
            Record::RefuseUnrecorded("draw", codeOf(item), reason);
            totals().refused.fetch_add(1, std::memory_order_relaxed);
            return;
        }
        stage("building a draw pipeline");
        static const bool buildsInline = std::getenv("APS5_RECODE_DRAW_PIPELINES_INLINE") != nullptr;
        if (parkable && !buildsInline) {
            if (Record::RecordDrawPipelinePending(device.graphicsContextRef(), *item.resolved, true)) {
                parkNext = true;
                parkedForPipeline = true;
                setPipelineHostStall(true);
                StoryQueueParked_nid_no_patch(queue, true);
                startAhead(device);
                return;
            }
        } else {
            const HostStall::ClockPauseScope clockPause;
            Record::PrebuildDraw(device.graphicsContextRef(), *item.resolved);
        }
        std::lock_guard lock(RecordMutex());
        {
            struct EncoderBatchGuard {
                bool active;
                explicit EncoderBatchGuard(bool enabled) : active(enabled) {
                    if (active) CommandEncoder::BeginBatch();
                }
                ~EncoderBatchGuard() {
                    if (active) CommandEncoder::EndBatch();
                }
            } encoderBatch(!parkable);
            stage("recording a draw");
            const auto& drawContext = device.graphicsContextRef();
            const bool passOpen = drawContext.recorder != nullptr && drawContext.recorder->RenderPassOpen();
            const bool selfNeedsPrepatch = Record::NeedsIndirectPrepatch(drawContext, *item.resolved, *item.parameters);
            if ((selfNeedsPrepatch || !passOpen) && item.resolved->state != nullptr) {
                const auto hasNonTargetWrite = [](const Resolve::ResolvedDraw& resolved) {
                    return Record::DrawHasNonTargetWrite(resolved);
                };
                const auto samePassTargets = [](const Graphics::State& a, const Graphics::State& b) {
                    if (a.colors.size() != b.colors.size() || a.depth.has_value() != b.depth.has_value()) return false;
                    for (std::size_t index = 0; index < a.colors.size(); ++index) {
                        if (a.colors[index].address != b.colors[index].address || a.colors[index].format != b.colors[index].format) return false;
                    }
                    if (a.depth.has_value() && a.depth->address != b.depth->address) return false;
                    return true;
                };
                if (!hasNonTargetWrite(*item.resolved)) {
                    static FastTls<std::vector<Record::IndirectPrepatchItem>> batchTls;
                    auto& batch = batchTls.Get();
                    batch.clear();
                    if (selfNeedsPrepatch) batch.push_back({item.resolved.get(), &*item.parameters});
                    static FastTls<std::vector<std::pair<std::uint64_t, std::uint64_t>>> writtenTargetsTls;
                    auto& writtenTargets = writtenTargetsTls.Get();
                    writtenTargets.clear();
                    const auto collectTargets = [&](const Resolve::ResolvedDraw& resolved) {
                        for (std::size_t index = resolved.targetBegin; index < resolved.targetEnd && index < resolved.uses.size(); ++index) {
                            if (resolved.uses[index].size != 0u) writtenTargets.emplace_back(resolved.uses[index].address, resolved.uses[index].address + resolved.uses[index].size);
                        }
                    };
                    const auto overlapsTargets = [&](std::uint64_t address, std::uint64_t bytes) {
                        if (address == 0u || bytes == 0u) return false;
                        const auto end = address + bytes;
                        for (const auto& [tBegin, tEnd] : writtenTargets) {
                            if (address < tEnd && tBegin < end) return true;
                        }
                        return false;
                    };
                    collectTargets(*item.resolved);
                    const std::size_t scanLimit = selfNeedsPrepatch ? 256u : 64u;
                    std::size_t scanned = 0u;
                    QueueFor(queue).ForEachLeading([&](const Item& next) -> bool {
                        if (batch.size() >= 256u || ++scanned > scanLimit) return false;
                        if (next.operation.kind != OpKind::Draw && next.operation.kind != OpKind::DrawIndirect) return false;
                        if (next.ReplacesDraw() || !next.guards.empty() || next.resolved == nullptr || next.resolved->state == nullptr || !next.parameters.has_value()) return false;
                        if (next.operation.submission != item.operation.submission) return false;
                        if ((passOpen || !selfNeedsPrepatch) && !samePassTargets(*item.resolved->state, *next.resolved->state)) return false;
                        if (hasNonTargetWrite(*next.resolved)) return false;
                        if (next.parameters->indirect.has_value()) {
                            if (next.offsetRefusal || (!drawContext.drawIndirectFirstInstance && Resolve::NeedsIndirectFirstInstance(*next.parameters))) return false;
                            const auto& ind = *next.parameters->indirect;
                            const auto indBytes = std::max<std::uint64_t>(static_cast<std::uint64_t>(ind.count) * ind.stride, ind.recordBytes);
                            if (overlapsTargets(ind.arguments, indBytes)) return false;
                            if (ind.countIndirect && overlapsTargets(ind.countAddress, 4u)) return false;
                            if (Record::NeedsIndirectPrepatch(drawContext, *next.resolved, *next.parameters)) {
                                batch.push_back({next.resolved.get(), &*next.parameters});
                            }
                        }
                        collectTargets(*next.resolved);
                        return true;
                    });
                    if (!batch.empty() && (batch.size() >= 2u || !passOpen)) Record::PrepatchIndirectArguments(drawContext, batch);
                }
            }
            if (Record::RecordResolved(device.graphicsContextRef(), *item.resolved, *item.parameters, reason)) totals().draws.fetch_add(1, std::memory_order_relaxed);
            drawnSinceSeal = true;
        }
        if (auto* recorder = device.graphicsContextRef().recorder; recorder != nullptr) recorder->BoundKeptBytes();
    }

    static bool computeEpochOverlapEnabled() {
        static const bool on = [] {
            const char* value = std::getenv("APS5_RECODE_COMPUTE_EPOCH_OVERLAP");
            return value != nullptr && std::strcmp(value, "1") == 0;
        }();
        return on;
    }

    void noteComputeBarrier(VulkanDevice& device) {
        if (!computeEpochOverlapEnabled()) return;
        if (auto* recorder = device.graphicsContextRef().recorder; recorder != nullptr) {
            std::lock_guard lock(RecordMutex());
            recorder->NoteComputeBarrier(queue + 1u);
        }
    }

    void sealPassWrites(VulkanDevice& device, bool sealsPass = true) {
        const bool seal = sealsPass && queue == 0u && std::exchange(drawnSinceSeal, false);
        const bool trackEpoch = computeEpochOverlapEnabled();
        auto* recorder = trackEpoch ? device.graphicsContextRef().recorder : nullptr;
        if (!seal && recorder == nullptr) return;
        std::lock_guard lock(RecordMutex());
        if (recorder != nullptr) recorder->NoteComputeBarrier(queue + 1u);
        if (seal) {
            device.SealPassWriteOnly();
            totals().seals.fetch_add(1, std::memory_order_relaxed);
        }
    }

    void dispatch(VulkanDevice& device, const Item& item) {
        if (item.resolved == nullptr) {
            Record::RefuseUnrecorded("dispatch", 0, "");
            totals().refused.fetch_add(1, std::memory_order_relaxed);
            return;
        }
        if (RecordTape::CensusActive()) RecordTape::NoteOperation(*item.resolved, true);
        const auto& context = device.graphicsContextRef();
        std::string reason;
        if (!item.resolved->readHashes.empty()) {
            static std::atomic<std::uint32_t> changedLines{0};
            const auto& uses = item.resolved->uses;
            for (std::size_t index = 0; index < uses.size() && index < item.resolved->readHashes.size(); ++index) {
                const auto before = item.resolved->readHashes[index];
                if (before == 0u) continue;
                const auto now = Resolve::HashGuestRange(uses[index].address, uses[index].size);
                if (now == before || changedLines.fetch_add(1, std::memory_order_relaxed) >= 200u) continue;
                std::fprintf(stderr, "[recode-read-check] queue 0x%x submission %llu program %016llx: read 0x%llx+0x%llx changed between resolve and record\n", queue, static_cast<unsigned long long>(item.operation.submission), static_cast<unsigned long long>(Downgrades::ProgramHash(item.resolved->stages.empty() ? 0u : item.resolved->stages.front().program.codeAddress)), static_cast<unsigned long long>(uses[index].address), static_cast<unsigned long long>(uses[index].size));
            }
        }
        if (parkable && Record::RecordDispatchPipelinePending(context, device, *item.resolved)) {
            setDispatchPipelineWait(true);
            parkNext = true;
            parkedForPipeline = true;
            setPipelineHostStall(true);
            StoryQueueParked_nid_no_patch(queue, true);
            startAhead(device);
            return;
        }
        stage("dispatch precheck");
        {
            const HostStall::ClockPauseScope clockPause(!parkable);
            if (!Record::RecordDispatchPrecheck(context, device, *item.resolved, reason)) {
                Record::RefuseUnrecorded("dispatch", codeOf(item), reason);
                totals().refused.fetch_add(1, std::memory_order_relaxed);
                return;
            }
        }
        std::lock_guard lock(RecordMutex());
        {
            struct EncoderBatchGuard {
                bool active;
                explicit EncoderBatchGuard(bool enabled) : active(enabled) {
                    if (active) CommandEncoder::BeginBatch();
                }
                ~EncoderBatchGuard() {
                    if (active) CommandEncoder::EndBatch();
                }
            } encoderBatch(!parkable);
            stage("recording a dispatch");
            if (Record::RecordDispatch(device.graphicsContextRef(), *item.resolved, item.groups, reason)) totals().dispatches.fetch_add(1, std::memory_order_relaxed);
        }
        if (auto* recorder = device.graphicsContextRef().recorder; recorder != nullptr) recorder->BoundKeptBytes();
    }

    void storeBytes(const Graphics::Context& context, std::uint64_t address, std::span<const std::byte> bytes, bool inStream = false, std::unique_lock<RecordMutexType>* heldLock = nullptr) {
        if (const auto traced = tracedStoreAddress(); traced != 0u && traced >= address && traced < address + bytes.size() && stallsOpen().load(std::memory_order_relaxed) > 0) traceStore(address, bytes);
        notePendingLabel(address, bytes.size());
        const auto stamp = Labels::Table().Note(address, bytes, queue);
        noteLabelChange();
        if (bytes.size() >= 4u) {
            std::uint64_t value = 0;
            std::memcpy(&value, bytes.data(), std::min<std::size_t>(bytes.size(), sizeof(value)));
            recent[recentNext++ % recent.size()] = {address, std::min<std::size_t>(bytes.size(), 8u), value};
        }
        totals().labels.fetch_add(1, std::memory_order_relaxed);
        static const bool mirrorLabels = std::getenv("APS5_RECODE_LOOP_MIRROR_LABELS") != nullptr;
        if ((mirrorLabels || inStream) && bytes.size() <= GpuStoreLimit && address % 4u == 0u && bytes.size() % 4u == 0u && !bytes.empty()) {
            if (Record::StoreToMirror(context, *context.recorder, address, bytes, stamp, queue) == 0) {
                dropPendingLabel(address, bytes.size());
                return;
            }
            if (heldLock != nullptr && heldLock->owns_lock()) heldLock->unlock();
            GuestMemory::Write(address, bytes, 4);
            dropPendingLabel(address, bytes.size());
            totals().labelsAtOnce.fetch_add(1, std::memory_order_relaxed);
            return;
        }
        if (bytes.size() <= 8u) {
            std::array<std::byte, 8> inlineBytes{};
            const auto len = static_cast<std::uint8_t>(bytes.size());
            if (len != 0u) std::memcpy(inlineBytes.data(), bytes.data(), len);
            const auto stored = tracksLabelLatency() ? TickClock::now() : TickClock::time_point{};
            const auto tail = context.recorder->OpenCompletionTail();
            const auto recorderId = context.recorder->Id();
            if (openLabelBatch != nullptr && openLabelRecorder == recorderId && openLabelTail == tail && tail.first != 0u) {
                std::lock_guard lock(openLabelBatch->mutex);
                openLabelBatch->entries.push_back({address, inlineBytes, len, stored, storeOpcode});
                return;
            }
            auto held = std::make_shared<LabelLandingBatch>();
            held->entries.push_back({address, inlineBytes, len, stored, storeOpcode});
            if (context.recorder->AfterRecordedWork([held] {
                    Record::AfterLandings([held] {
                        std::vector<LabelLandingEntry> entries;
                        {
                            std::lock_guard lock(held->mutex);
                            entries = std::move(held->entries);
                        }
                        if (syncReadbackAhead() && ReadbackAhead::Enabled()) {
                            std::vector<ReadbackAhead::Fence> fences;
                            fences.reserve(entries.size());
                            for (const auto& entry : entries) fences.push_back(labelFence(entry.address, std::span<const std::byte>(entry.bytes.data(), entry.length), entry.opcode));
                            ReadbackAhead::BeforeRelease(fences);
                        }
                        for (const auto& entry : entries) {
                            GuestMemory::Write(entry.address, std::span<const std::byte>(entry.bytes.data(), entry.length), 1);
                            dropPendingLabel(entry.address, entry.length);
                            noteLabelLanded(entry.address, std::span<const std::byte>(entry.bytes.data(), entry.length), entry.stored);
                            ReadbackAhead::Released(labelFence(entry.address, std::span<const std::byte>(entry.bytes.data(), entry.length), entry.opcode));
                        }
                    });
                })) {
                openLabelBatch = std::move(held);
                openLabelRecorder = recorderId;
                openLabelTail = context.recorder->OpenCompletionTail();
                return;
            }
            openLabelBatch.reset();
            Record::AfterLandings([address, inlineBytes, len, stored, opcode = storeOpcode] {
                const auto fence = labelFence(address, std::span<const std::byte>(inlineBytes.data(), len), opcode);
                if (syncReadbackAhead()) ReadbackAhead::BeforeRelease(std::span(&fence, 1));
                GuestMemory::Write(address, std::span<const std::byte>(inlineBytes.data(), len), 1);
                dropPendingLabel(address, len);
                noteLabelLanded(address, std::span<const std::byte>(inlineBytes.data(), len), stored);
                ReadbackAhead::Released(fence);
            });
            return;
        }
        openLabelBatch.reset();
        auto held = std::make_shared<std::vector<std::byte>>(bytes.begin(), bytes.end());
        auto land = [address, held = std::move(held), opcode = storeOpcode] {
            const auto fence = labelFence(address, *held, opcode);
            if (syncReadbackAhead()) ReadbackAhead::BeforeRelease(std::span(&fence, 1));
            GuestMemory::Write(address, *held, 1);
            dropPendingLabel(address, held->size());
            ReadbackAhead::Released(fence);
        };
        if (context.recorder->AfterRecordedWork([land] { Record::AfterLandings(land); })) return;
        Record::AfterLandings(std::move(land));
        totals().labelsAtOnce.fetch_add(1, std::memory_order_relaxed);
    }

    void traceStore(std::uint64_t address, std::span<const std::byte> bytes) {
        static const auto started = TickClock::now();
        std::uint64_t value = 0;
        std::memcpy(&value, bytes.data(), std::min<std::size_t>(bytes.size(), sizeof(value)));
        const auto submission = busy != nullptr ? busy->busySubmission.load(std::memory_order_relaxed) : 0u;
        std::fprintf(stderr, "[recode-store-trace] queue 0x%x submission %llu stores 0x%llx at 0x%llx (%zu bytes) at %.3f s during a stall\n", queue, static_cast<unsigned long long>(submission), static_cast<unsigned long long>(value), static_cast<unsigned long long>(address), bytes.size(), std::chrono::duration<double>(TickClock::now() - started).count());
    }

    static std::optional<Pm4::MemoryCopy> memoryCopyOf(std::span<const std::uint32_t> words) {
        if (auto copy = Pm4::DecodeMemoryCopy(words)) return copy;
        if (words.size() != 6u || ((words[0] >> 8u) & 0xffu) != 0x40u || Pm4::CopyDataToRegister(words)) return std::nullopt;
        const auto source = Pm4::CopyDataSource(words);
        if (source == 0u || source == Pm4::CopyDataSelectGds || source == Pm4::CopyDataGpuClockSource || Pm4::CopyDataImmediate(source)) return std::nullopt;
        const auto from = static_cast<std::uint64_t>(words[2]) | (static_cast<std::uint64_t>(words[3]) << 32u);
        const auto to = static_cast<std::uint64_t>(words[4]) | (static_cast<std::uint64_t>(words[5]) << 32u);
        const auto bytes = Pm4::CopyDataBytes(words);
        if (from == 0u || to == 0u || (from < to + bytes && to < from + bytes)) return std::nullopt;
        return Pm4::MemoryCopy{from, to, bytes};
    }

    void submitSoon(Graphics::Recorder& recorder) {
        const auto now = TickClock::now();
        const auto recentSubmit = loadSharedSubmit();
        if (recentSubmit.time_since_epoch().count() != 0 && now - recentSubmit < waitSubmitInterval()) {
            totals().submitsDeferred.fetch_add(1, std::memory_order_relaxed);
            return;
        }
        lastSubmit = now;
        noteSharedSubmit(now);
        submitRecorder(recorder);
    }

    static void writeCopy(std::uint64_t destination, std::span<const std::byte> bytes) {
        if (GuestMemory::Accessible(reinterpret_cast<const void*>(static_cast<std::uintptr_t>(destination)), bytes.size(), true)) {
            std::memcpy(reinterpret_cast<void*>(static_cast<std::uintptr_t>(destination)), bytes.data(), bytes.size());
            RouteMemory::NoteDriverStore(destination, bytes.size());
            return;
        }
        GuestMemory::Write(destination, bytes, 1);
    }

    void landNow(VulkanDevice& device, std::span<const std::uint32_t> words) {
        auto copy = memoryCopyOf(words);
        if (!copy && words.size() == 7u && ((words[0] >> 8u) & 0xffu) == 0x50u) {
            const auto end = [&](std::uint32_t select, std::uint32_t low, std::uint32_t high) -> std::optional<std::uint64_t> {
                if (select == 0u || select == 3u) return static_cast<std::uint64_t>(low) | (static_cast<std::uint64_t>(high) << 32u);
                if (select == Pm4::DmaSelectGds) return Pm4::GdsAddress() + low;
                return std::nullopt;
            };
            const auto from = end(Pm4::DmaSource(words), words[2], words[3]);
            const auto to = end(Pm4::DmaDestination(words), words[4], words[5]);
            const auto bytes = Pm4::DmaBytes(words);
            if (from && to && bytes != 0u && (*from + bytes <= *to || *to + bytes <= *from)) copy = Pm4::MemoryCopy{*from, *to, bytes};
        }
        if (copy) {
            const auto gds = Pm4::GdsAddress();
            const auto overlapsGds = [&](std::uint64_t address) { return address < gds + Pm4::GdsBytes && gds < address + copy->bytes; };
            if (overlapsGds(copy->source) || overlapsGds(copy->destination)) settle(device, "settling for a GDS copy");
        }
        if (copy && copy->bytes <= GpuStoreLimit && MemoryCore::Get().GpuWritesPending(copy->source, copy->bytes)) {
            const std::array source{DirtyRange{copy->source, copy->bytes}};
            std::shared_ptr<Graphics::Buffer> landing;
            if (MemoryCore::Get().WithoutGpuWritten(source).empty()) {
                static const bool ordersCopies = std::getenv("APS5_RECODE_NO_COPIES_IN_MIRROR") == nullptr;
                std::lock_guard lock(RecordMutex());
                auto* recorder = device.graphicsContextRef().recorder;
                if (ordersCopies && recorder != nullptr && !recorder->Idle() && !LabelsPending(copy->destination, copy->bytes) && Record::CopyInMirror(device.graphicsContextRef(), *recorder, *copy)) {
                    totals().copiesOnGpu.fetch_add(1, std::memory_order_relaxed);
                    return;
                }
                if (recorder != nullptr) landing = Record::ReadMirrorAfterBatch(device.graphicsContextRef(), *recorder, copy->source, copy->bytes);
            }
            if (landing != nullptr) {
                settle(device, "settling for a copy read from the mirror");
                stage("writing a copy destination");
                landing->Invalidate();
                writeCopy(copy->destination, std::span<const std::byte>(landing->Bytes().data(), static_cast<std::size_t>(copy->bytes)));
                totals().copiesFromMirror.fetch_add(1, std::memory_order_relaxed);
                return;
            }
        }
        if (copy) {
            const bool sourceReadable = GuestMemory::Accessible(reinterpret_cast<const void*>(static_cast<std::uintptr_t>(copy->source)), static_cast<std::size_t>(copy->bytes));
            if (MemoryCore::Get().GpuWritesPending(copy->source, copy->bytes) || LabelsPending(copy->source, copy->bytes) || !sourceReadable) settle(device, "settling for a copy source");
            stage("landing a copy source");
            MemoryCore::Get().FlushGpuWrites(copy->source, copy->bytes);
            stage("reading a copy source");
            totals().copiedBytes.fetch_add(copy->bytes, std::memory_order_relaxed);
            std::vector<std::byte> bytes(copy->bytes);
            if (GuestMemory::Accessible(reinterpret_cast<const void*>(static_cast<std::uintptr_t>(copy->source)), bytes.size())) std::memcpy(bytes.data(), reinterpret_cast<const void*>(static_cast<std::uintptr_t>(copy->source)), bytes.size());
            else GuestMemory::Read(copy->source, bytes, 1);
            stage("writing a copy destination");
            writeCopy(copy->destination, bytes);
            return;
        }
        const auto storeOpcode = (words[0] >> 8u) & 0xffu;
        const auto clock = storeOpcode == 0x40u && words.size() >= 2u && Pm4::CopyDataSource(words) == Pm4::CopyDataGpuClockSource;
        stage(storeOpcode == 0x50u ? "run-time DMA on the CPU" : clock ? "GPU clock store on the CPU" : storeOpcode == 0x40u ? "run-time COPY_DATA on the CPU" : "run-time store on the CPU");
        static const QueueState unwritten{};
        if (const auto resolved = Pm4::ResolveStore(words, unwritten, std::numeric_limits<std::size_t>::max())) {
            const auto bytes = resolved->Bytes();
            if (!bytes.empty()) GuestMemory::Write(resolved->address, bytes, 1);
            return;
        }
        totals().runTimeRefused.fetch_add(1, std::memory_order_relaxed);
        Record::RefuseUnrecorded("loop store", 0, "a store computed at run time has no CPU form (opcode 0x" + std::to_string((words[0] >> 8u) & 0xffu) + ")");
    }

    void timestamp(VulkanDevice& device, const Pm4::TimestampWrite& write) {
        struct Pending {
            std::uint64_t address;
            std::size_t bytes;
            std::uint64_t stamp;
            Pending(const Pm4::TimestampWrite& write, std::uint32_t queue)
                : address(write.address), bytes(write.bytes), stamp(Labels::Table().ReserveTimestamp(address, bytes, queue)) {
                notePendingLabel(address, bytes);
            }
            void finish(std::optional<std::uint64_t> value) {
                Labels::Table().FinishTimestamp(address, bytes, stamp, value);
                dropPendingLabel(address, bytes);
                stamp = 0;
            }
            ~Pending() {
                if (stamp != 0) finish(std::nullopt);
            }
        };
        const auto mapping = device.GuestClock(write.systemCounter);
        const auto stage = write.stage == Pm4::TimestampStage::ComputeShaders ? VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT :
                           write.stage == Pm4::TimestampStage::PixelShaders ? VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT : VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT;
        auto& recorder = *device.graphicsContextRef().recorder;
        openLabelBatch.reset();
        const auto stored = tracksLabelLatency() ? TickClock::now() : TickClock::time_point{};
        recorder.RecordTimestamp(stage, [pending = std::make_shared<Pending>(write, queue), mapping, opcode = storeOpcode, stored](std::uint64_t ticks) mutable {
            Record::AfterLandings([pending = std::move(pending), value = Graphics::GpuClock::ToGuest(mapping, ticks), opcode, stored] {
                const auto bytes = std::as_bytes(std::span(&value, 1)).first(pending->bytes);
                const auto fence = labelFence(pending->address, bytes, opcode);
                if (syncReadbackAhead()) ReadbackAhead::BeforeRelease(std::span(&fence, 1));
                GuestMemory::Write(pending->address, bytes, 1);
                pending->finish(value);
                noteLabelLanded(pending->address, bytes, stored);
                ReadbackAhead::Released(fence);
            });
        });
        totals().labels.fetch_add(1, std::memory_order_relaxed);
        submitSoon(recorder);
    }

    void store(VulkanDevice& device, const Item& item) {
        if (notesParkSites() && item.operation.address != 0u) noteStoreSubmission(item.operation.address, item.operation.submission);
        if (item.words.empty()) return;
        const auto opcode = (item.words[0] >> 8u) & 0xffu;
        storeOpcode = opcode;
        std::unique_lock lock(RecordMutex());
        const auto& context = device.graphicsContextRef();
        const auto stamp = Pm4::DecodeTimestampWrite(item.words);
        if (stamp) {
            timestamp(device, *stamp);
            if (opcode == 0x40u) return;
        }
        if (opcode == 0x37u || opcode == 0x49u) {
            if (const auto label = stamp ? std::nullopt : Pm4::DecodeLabelWrite(item.words)) {
                if (Record::CapturesLoopEvents()) {
                    std::uint64_t value = 0;
                    const auto bytes = label->Bytes();
                    std::memcpy(&value, bytes.data(), std::min<std::size_t>(bytes.size(), sizeof(value)));
                    captureLoopEvent("label store", item.operation, label->address, value, 's');
                }
                storeBytes(context, label->address, label->Bytes());
                submitSoon(*context.recorder);
            }
            if (opcode == 0x49u && item.words.size() >= 8u && item.operation.function == 0u) {
                const auto select = (item.words[2] >> 24u) & 7u;
                if (select != 0u && select != 3u) {
                    openLabelBatch.reset();
                    const auto interrupt = item.words[7] & 0x0fffffffu;
                    const auto target = queue;
                    const auto reached = TickClock::now();
                    if (!context.recorder->AfterRecordedWork([target, interrupt, reached] {
                            const auto done = TickClock::now();
                            Record::AfterLandings([target, interrupt, reached, done] {
                                const ReadbackAhead::Fence fence{ReadbackAhead::FenceKind::Interrupt, interrupt, target, 0};
                                if (syncReadbackAhead()) ReadbackAhead::BeforeRelease(std::span(&fence, 1));
                                const auto delivered = TickClock::now();
                                totals().interruptToDoneNanoseconds.fetch_add(static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(done - reached).count()), std::memory_order_relaxed);
                                totals().interruptDoneToDeliveredNanoseconds.fetch_add(static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(delivered - done).count()), std::memory_order_relaxed);
                                totals().interruptsTimed.fetch_add(1, std::memory_order_relaxed);
                                deliverInterrupt(target, interrupt);
                                ReadbackAhead::Released(fence);
                            });
                        }, true)) {
                        Record::AfterLandings([target, interrupt] {
                            deliverInterrupt(target, interrupt);
                            ReadbackAhead::Released({ReadbackAhead::FenceKind::Interrupt, interrupt, target, 0});
                        });
                    }
                    submitSoon(*context.recorder);
                }
            }
            return;
        }
        if (opcode == 0x83u) {
            const auto dump = Pm4::DecodeConstantRamDump(item.words);
            if (dump.words == 0u) return;
            totals().constantRamDumps.fetch_add(1, std::memory_order_relaxed);
            if (item.payload.size() != static_cast<std::size_t>(dump.words) * 4u) {
                totals().refused.fetch_add(1, std::memory_order_relaxed);
                Record::RefuseUnrecorded("loop constant RAM dump", 0, "the dump's constant RAM words were not resolved at decode");
                return;
            }
            storeBytes(context, dump.destination, item.payload, true, &lock);
            return;
        }
        if (opcode == 0x46u) {
            if (!Pm4::SampleDump(item.words)) return;
            totals().sampleDumps.fetch_add(1, std::memory_order_relaxed);
            if (Record::DumpSamplesToMirror(context, *context.recorder, Pm4::SampleDumpAddress(item.words), Pm4::SampleDumpBytes, item.sampleDumpBlocks)) return;
            totals().refused.fetch_add(1, std::memory_order_relaxed);
            Record::RefuseUnrecorded("loop sample dump", 0, "the occlusion counter dump was not recorded");
            return;
        }
        if (opcode == 0x50u && item.words.size() == 7u && (Pm4::DmaSource(item.words) == Pm4::DmaSelectGds || Pm4::DmaDestination(item.words) == Pm4::DmaSelectGds)) {
            static constexpr Record::GdsTransferHooks hooks{LabelsPending, notePendingLabel, dropPendingLabel};
            if (Record::TransferGds(context, *context.recorder, item.words, hooks)) {
                totals().runTimeStores.fetch_add(1, std::memory_order_relaxed);
                return;
            }
        }
        const auto pieces = Pm4::DecodeStores(item.words);
        bool onCpu = pieces.empty() && opcode == 0x50u && item.words.size() == 7u && Pm4::DmaDestination(item.words) == Pm4::DmaSelectGds;
        if (onCpu) totals().runTimeStores.fetch_add(1, std::memory_order_relaxed);
        for (const auto& piece : pieces) {
            if (piece.value == Pm4::PacketStore::Value::Bytes) {
                storeBytes(context, piece.address, piece.data);
                continue;
            }
            if (piece.value == Pm4::PacketStore::Value::Pattern) {
                std::vector<std::byte> filled(static_cast<std::size_t>(piece.bytes));
                for (std::size_t at = 0; at < filled.size() && !piece.data.empty(); at += piece.data.size()) std::memcpy(filled.data() + at, piece.data.data(), std::min(piece.data.size(), filled.size() - at));
                storeBytes(context, piece.address, filled);
                continue;
            }
            const auto copy = memoryCopyOf(item.words);
            if (copy) {
                StreamMemory::Demote(copy->source, copy->bytes, StreamReason::MirrorCopy);
                StreamMemory::Demote(copy->destination, copy->bytes, StreamReason::GpuWrite);
                totals().copies.fetch_add(1, std::memory_order_relaxed);
                if (Record::StoresToMirror(copy->bytes, copy->destination) && Record::CopyInMirror(context, *context.recorder, *copy)) {
                    totals().copiesOnGpu.fetch_add(1, std::memory_order_relaxed);
                    continue;
                }
                totals().copiesOnCpu.fetch_add(1, std::memory_order_relaxed);
            } else {
                totals().runTimeStores.fetch_add(1, std::memory_order_relaxed);
                static const bool atOnce = std::getenv("APS5_RECODE_RUNTIME_STORES_AT_ONCE") != nullptr;
                static const QueueState unwritten{};
                if (!atOnce && pieces.size() == 1u) {
                    if (const auto resolved = Pm4::ResolveStore(item.words, unwritten, std::numeric_limits<std::size_t>::max())) {
                        const auto bytes = resolved->Bytes();
                        if (!bytes.empty()) {
                            storeBytes(context, resolved->address, bytes);
                            totals().runTimeStoresInOrder.fetch_add(1, std::memory_order_relaxed);
                            continue;
                        }
                    }
                }
            }
            onCpu = true;
        }
        lock.unlock();
        if (onCpu) landNow(device, item.words);
    }

    void wait(VulkanDevice& device, const Item& item) {
        const auto& operation = item.operation;
        if (operation.address == 0u || (operation.size != 4u && operation.size != 8u) || operation.function == 0u) return;
        totals().waits.fetch_add(1, std::memory_order_relaxed);
        stage("waiting on memory");
        const auto started = TickClock::now();
        if (parkable) {
            if (!probeWait(operation, started)) {
                parkNext = true;
                captureLoopEvent("wait blocked", operation, operation.address, 0u, '-');
            }
            return;
        }
        const StoryWaitScope story("WaitRegMem", reinterpret_cast<const void*>(static_cast<std::uintptr_t>(operation.address)), "gpu label");
        auto warned = started;
        const auto readable = [&] { return GuestMemory::Accessible(reinterpret_cast<const void*>(static_cast<std::uintptr_t>(operation.address)), static_cast<std::size_t>(operation.size)); };
        static const bool polls = std::getenv("APS5_RECODE_WAITS_POLL") != nullptr;
        for (;;) {
            const auto seen = labelChanges().serial.load();
            if (probeWait(operation, started)) return;
            totals().waitPolls.fetch_add(1, std::memory_order_relaxed);
            if (const auto now = TickClock::now(); now - lastWaitSubmit >= waitSubmitInterval()) {
                lastWaitSubmit = now;
                std::lock_guard lock(RecordMutex());
                auto* recorder = device.graphicsContextRef().recorder;
                if (recorder != nullptr) {
                    submitRecorder(*recorder);
                    static_cast<void>(recorder->Reap());
                }
            }
            if (const auto now = TickClock::now(); now - warned > WaitReport) {
                warned = now;
                const auto latest = Labels::Table().Latest(operation.address, static_cast<std::size_t>(operation.size));
                std::fprintf(stderr, "[recode-loop] queue 0x%x waits %.1f s at 0x%llx (function %u ref 0x%llx mask 0x%llx; guest 0x%llx, label table %s0x%llx, pending %d, submission %llu)\n", queue, std::chrono::duration<double>(now - started).count(), static_cast<unsigned long long>(operation.address), static_cast<unsigned>(operation.function), static_cast<unsigned long long>(operation.value), static_cast<unsigned long long>(operation.mask), readable() ? static_cast<unsigned long long>(Pm4::LoadLabel(operation.address, static_cast<std::size_t>(operation.size))) : 0ull, latest ? "" : "none ", latest ? static_cast<unsigned long long>(latest->value) : 0ull, LabelsPending(operation.address, static_cast<std::size_t>(operation.size)) ? 1 : 0, static_cast<unsigned long long>(operation.submission));
            }
            if (polls) std::this_thread::sleep_for(std::chrono::microseconds(100));
            else awaitLabelChange(seen, WaitLongest);
        }
    }

    bool probeWait(const Operation& operation, TickClock::time_point started) {
        const auto compares = [&](std::uint64_t value) { return Pm4::WaitCompares(operation.function, operation.value, operation.mask, value); };
        const auto readable = [&] { return GuestMemory::Accessible(reinterpret_cast<const void*>(static_cast<std::uintptr_t>(operation.address)), static_cast<std::size_t>(operation.size)); };
        const bool pending = LabelsPending(operation.address, static_cast<std::size_t>(operation.size));
        if (!pending) {
            if (readable() && compares(Pm4::LoadLabel(operation.address, static_cast<std::size_t>(operation.size)))) {
                totals().waitsFromGuest.fetch_add(1, std::memory_order_relaxed);
                MemoryCore::Get().BumpConsumeEpoch();
                RouteMemory::ConsumeNow();
                noteWait(operation, 'g', Pm4::LoadLabel(operation.address, static_cast<std::size_t>(operation.size)), started);
                return true;
            }
            return false;
        }
        static const bool guestOnly = std::getenv("APS5_RECODE_WAITS_FROM_GUEST") != nullptr;
        if (guestOnly) return false;
        if (const auto latest = Labels::Table().Latest(operation.address, static_cast<std::size_t>(operation.size)); latest && compares(latest->value)) {
            totals().waitsFromTable.fetch_add(1, std::memory_order_relaxed);
            MemoryCore::Get().BumpStateEpoch();
            noteWait(operation, 't', readable() ? Pm4::LoadLabel(operation.address, static_cast<std::size_t>(operation.size)) : 0u, started);
            return true;
        }
        return false;
    }

    void captureLoopEvent(const char* what, const Operation& operation, std::uint64_t address, std::uint64_t value, char source) const {
        if (!Record::CapturesLoopEvents()) return;
        char line[256];
        std::snprintf(line, sizeof(line), "q%u submission %llu offset %u %s 0x%llx function %u ref 0x%llx mask 0x%llx value 0x%llx from %c", queue, static_cast<unsigned long long>(operation.submission), static_cast<unsigned>(operation.packetOffset), what, static_cast<unsigned long long>(address), static_cast<unsigned>(operation.function), static_cast<unsigned long long>(operation.value), static_cast<unsigned long long>(operation.mask), static_cast<unsigned long long>(value), source);
        Record::NoteCaptureEvent(line);
    }

    void noteWait(const auto& operation, char source, std::uint64_t guest, TickClock::time_point started) const {
        captureLoopEvent("wait passed", operation, operation.address, guest, source);
        static const bool noted = std::getenv("APS5_RECODE_HANG_PROGRAMS") != nullptr;
        if (!noted) return;
        static const auto origin = TickClock::now();
        const auto now = TickClock::now();
        auto& history = waitHistory();
        std::lock_guard lock(history.mutex);
        auto& [ring, next] = history.rings[queue];
        ring[next++ % ring.size()] = {operation.submission, static_cast<std::uint32_t>(operation.packetOffset), operation.address, operation.value, operation.mask, static_cast<std::uint32_t>(operation.function), guest, source, std::chrono::duration<double>(now - started).count(), std::chrono::duration<double>(now - origin).count()};
    }

    struct Stored {
        std::uint64_t address = 0;
        std::size_t bytes = 0;
        std::uint64_t value = 0;
    };

    void stage(const char* name) {
        if (busy != nullptr) busy->stage.store(name, std::memory_order_relaxed);
        const auto now = TickClock::now();
        const auto spent = static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(now - stageSince).count());
        stageSince = now;
        if (longFrameNanoseconds() != 0u) noteGapStage(stageName, spent);
        if (stageName == name && stageCount != 0u && stageTimes[lastStageSlot].first == stageName) {
            stageTimes[lastStageSlot].second += spent;
            return;
        }
        for (std::size_t index = 0; index < stageCount; ++index) {
            if (stageTimes[index].first == stageName) {
                stageTimes[index].second += spent;
                lastStageSlot = index;
                stageName = name;
                return;
            }
        }
        if (stageCount < stageTimes.size()) {
            lastStageSlot = stageCount;
            stageTimes[stageCount++] = {stageName, spent};
        }
        stageName = name;
    }

    std::string stageLine() {
        stage(stageName);
        std::uint64_t total = 0;
        for (std::size_t index = 0; index < stageCount; ++index) total += stageTimes[index].second;
        std::string line;
        char text[128];
        for (std::size_t index = 0; index < stageCount; ++index) {
            const auto& [name, spent] = stageTimes[index];
            if (spent * 1000u < total) continue;
            std::snprintf(text, sizeof(text), "%s%s %.0f ms", line.empty() ? "" : ", ", name, static_cast<double>(spent) / 1e6);
            line += text;
        }
        stageCount = 0;
        lastStageSlot = 0;
        return line;
    }

    std::uint32_t queue;
    Progress* busy = nullptr;
    bool drawnSinceSeal = false;
    TickClock::time_point lastSubmit{};
    TickClock::time_point lastReap{};
    std::uint32_t opsSinceKeep = 0;
    std::uint64_t lastSubmission = 0;
    const char* stageName = "idle";
    TickClock::time_point stageSince = TickClock::now();
    std::array<std::pair<const char*, std::uint64_t>, 32> stageTimes{};
    std::size_t stageCount = 0;
    std::size_t lastStageSlot = 0;
    std::array<Decided, 8> decided{};
    std::size_t decidedNext = 0;
    std::array<Stored, 6> recent{};
    std::size_t recentNext = 0;
    TickClock::time_point lastWork{};
    TickClock::time_point lastWaitSubmit{};
    TickClock::time_point lastIdleReport{};
    TickClock::time_point reported = TickClock::now();
    struct LabelLandingEntry {
        std::uint64_t address = 0;
        std::array<std::byte, 8> bytes{};
        std::uint8_t length = 0;
        TickClock::time_point stored{};
        std::uint32_t opcode = 0;
    };
    struct LabelLandingBatch {
        std::mutex mutex;
        std::vector<LabelLandingEntry> entries;
    };
    std::shared_ptr<LabelLandingBatch> openLabelBatch;
    std::uint32_t storeOpcode = 0;
    std::uint64_t openLabelRecorder = 0;
    std::pair<std::uint64_t, std::size_t> openLabelTail{};
    bool parkable = false;
    bool lockMissed = false;
    bool parkNext = false;
    bool parkedPending = false;
    bool burstNeedsFence = false;
    std::int64_t parkedSteady = 0;
    bool parkedMissed = false;
    std::optional<Item> parked;
    std::future<void> renderingDone;
    bool renderingStopped = false;
    void setDispatchPipelineWait(bool active) {
        if (dispatchPipelineWaitNoted == active) return;
        dispatchPipelineWaitNoted = active;
        if (active) Record::BeginDispatchPipelineWait();
        else Record::EndDispatchPipelineWait();
    }

    void setPipelineClockPause(bool active) {
        if (pipelineClockPaused == active) return;
        pipelineClockPaused = active;
        if (!HostStall::PauseClockForCompilation()) return;
        if (active) KernelPauseGuestClock_nid_no_patch();
        else KernelResumeGuestClock_nid_no_patch();
    }

    void setPipelineHostStall(bool active) {
        if (active) {
            if (pipelineHostStall == 0) pipelineHostStall = KernelBeginHostStall_nid_no_patch();
        } else if (pipelineHostStall != 0) {
            KernelEndHostStall_nid_no_patch(pipelineHostStall);
            pipelineHostStall = 0;
        }
    }

    std::uint64_t pipelineHostStall = 0;
    bool parkedForPipeline = false;
    bool dispatchPipelineWaitNoted = false;
    bool pipelineClockPaused = false;
    std::size_t aheadScanned = 0;
    std::uint64_t aheadPending = 0;
    TickClock::time_point parkedSince{};
    bool stallGateOpen = false;
    TickClock::time_point parkedWarned{};
};

std::mutex runnersMutex;
std::map<std::uint32_t, std::thread> runners;

bool oneRecordThread() {
    static const bool enabled = [] {
        const char* value = RouteValue("APS5_RECODE_ONE_RECORD_THREAD");
        return value == nullptr || std::string_view(value) != "0";
    }();
    return enabled;
}

bool holdsToken() {
    static const bool holds = std::getenv("APS5_RECODE_RECORD_THREAD_TOKEN") != nullptr;
    return holds;
}

constexpr auto TokenHoldLimit = std::chrono::milliseconds(2);
constexpr auto ParkedProbeInterval = std::chrono::microseconds(250);
constexpr auto ParkedStallLimit = std::chrono::milliseconds(20);
constexpr auto IdleSleep = std::chrono::microseconds(1000);
constexpr auto SafetySleep = std::chrono::microseconds(100000);
constexpr auto ShortestSleep = std::chrono::microseconds(50);

struct SharedThread {
    std::mutex mutex;
    std::vector<std::unique_ptr<Runner>> runners;
    std::atomic<std::uint64_t> registered{0};
    std::atomic<std::uint64_t> operations{0};
    std::atomic<std::uint64_t> parks{0};
    std::atomic<std::uint64_t> resumes{0};
    std::atomic<std::uint64_t> yields{0};
    std::atomic<std::uint64_t> idles{0};
    std::atomic<std::uint64_t> stallReleases{0};
    bool started = false;
};

SharedThread& sharedThread() {
    static auto& shared = *new SharedThread();
    return shared;
}

std::atomic<void (*)(bool)> parkedStallHook{nullptr};

bool submitsOnPark() {
    static const bool submits = std::getenv("APS5_RECODE_SHARED_WAKE_ON_WORK_ONLY") == nullptr;
    return submits;
}

std::chrono::microseconds blockingSleep(const std::vector<Runner*>& held, bool anyParked, bool anyAwaitsOwn, bool anyGuest, TickClock::time_point now, TickClock::time_point lastParkedSubmit) {
    auto limit = SafetySleep;
    auto reason = Waits::Timed::Safety;
    const auto pick = [&](std::chrono::microseconds candidate, Waits::Timed why) {
        if (candidate >= limit) return;
        limit = candidate;
        reason = why;
    };
    if (anyGuest) pick(std::chrono::duration_cast<std::chrono::microseconds>(ParkedProbeInterval), Waits::Timed::GuestLabel);
    if (anyParked) {
        const auto interval = anyAwaitsOwn ? std::min(waitSubmitInterval(), std::chrono::microseconds(1500)) : waitSubmitInterval();
        const auto since = std::chrono::duration_cast<std::chrono::microseconds>(now - lastParkedSubmit);
        pick(since < interval ? interval - since : ShortestSleep, Waits::Timed::ParkedSubmit);
    }
    for (const auto* runner : held) {
        if (!runner->Parked() && runner->LockMissed()) pick(std::chrono::duration_cast<std::chrono::microseconds>(ParkedProbeInterval), Waits::Timed::LockBusy);
    }
    if (Graphics::Recorder::PendingUrgentSince().has_value()) pick(urgentLabelDeadline(), Waits::Timed::ParkedSubmit);
    else if (Graphics::Recorder::PendingLabelSince().has_value()) pick(recorderLabelDeadline(), Waits::Timed::ParkedSubmit);
    else if (Graphics::Recorder::RecordedWorkSinceSubmit() != 0u) pick(idleSubmitDelay(), Waits::Timed::ParkedSubmit);
    if (const auto device = Resolve::AttachedDevice(); device != nullptr) {
        if (const auto* recorder = device->graphicsContextRef().recorder; recorder != nullptr && !recorder->HasTimeline()) pick(IdleSleep, Waits::Timed::NoTimeline);
    }
    Waits::NoteTimed(reason);
    return std::max(limit, ShortestSleep);
}

void runSharedThread() {
    AgcDriver::DriverDetail::NameDriverThread("rc record");
    HostStall::MarkGuestBlockingThread();
    CpuCacheProfile::PinStageThread(CpuCacheProfile::StageThread::Record, "rc record");
    CommandEncoder::AttachThisThread();
    auto& shared = sharedThread();
    StartLoopSampler(0);
    std::vector<Runner*> held;
    std::uint64_t seenRegistered = ~std::uint64_t{0};
    std::unique_lock<RecordMutexType> token(RecordMutex(), std::defer_lock);
    auto tokenSince = TickClock::now();
    auto lastParkedSubmit = TickClock::now();
    bool newlyParked = false;
    std::optional<TickClock::time_point> stalledSince;
    bool stallReported = false;
    auto reported = TickClock::now();
    const auto releaseToken = [&] {
        if (!token.owns_lock()) return;
        token.unlock();
        shared.yields.fetch_add(1, std::memory_order_relaxed);
    };
    auto now = TickClock::now();
    std::uint32_t opsSinceClock = 0;
    EarlierWork earlier(earlierWorkLimit());
    const bool blocks = Waits::Enabled();
    if (blocks) Graphics::Recorder::SetProgressHook(&Wake);
    for (;;) {
        if (const auto now = shared.registered.load(std::memory_order_acquire); now != seenRegistered) {
            std::lock_guard lock(shared.mutex);
            seenRegistered = now;
            held.clear();
            for (const auto& runner : shared.runners) held.push_back(runner.get());
        }
        const auto wakeSeen = WakeSerial();
        if (const auto requested = submitRequest().load(std::memory_order_acquire); requested != 0u) {
            requireResidency();
            if (const auto device = Resolve::AttachedDevice(); device != nullptr) {
                std::lock_guard lock(RecordMutex());
                if (auto* recorder = device->graphicsContextRef().recorder; recorder != nullptr) {
                    if (recorder->Submissions() < requested && !recorder->Idle()) {
                        submitRecorder(*recorder);
                        noteSharedSubmit(TickClock::now());
                    }
                    auto expected = requested;
                    if (recorder->Submissions() >= requested || recorder->Idle()) submitRequest().compare_exchange_strong(expected, 0u, std::memory_order_acq_rel);
                }
            }
        }
        if (Graphics::Recorder::HasCompletedInFlight()) {
            if (const auto device = Resolve::AttachedDevice(); device != nullptr) {
                std::unique_lock lock(RecordMutex(), std::defer_lock);
                if (token.owns_lock() || lock.try_lock()) {
                    if (auto* recorder = device->graphicsContextRef().recorder; recorder != nullptr && recorder->Reap()) {
                        totals().keptReaps.fetch_add(1, std::memory_order_relaxed);
                    }
                }
            }
        }
        bool ran = false;
        bool anyParked = false;
        bool allParked = !held.empty();
        bool anyAwaitsOwn = false;
        bool anyGuest = false;
        for (auto* runner : held) {
            if (!runner->Parked()) {
                allParked = false;
                continue;
            }
            if (runner->Resume()) {
                shared.resumes.fetch_add(1, std::memory_order_relaxed);
                ran = true;
                allParked = false;
            } else {
                anyParked = true;
                if (runner->AwaitsOwnWork()) anyAwaitsOwn = true;
                else anyGuest = true;
            }
        }
        Runner* chosen = nullptr;
        std::uint64_t lowest = ~std::uint64_t{0};
        for (auto* runner : held) {
            if (runner->Parked()) continue;
            const auto front = QueueFor(runner->Queue()).FrontSubmission();
            if (front && *front < lowest) {
                lowest = *front;
                chosen = runner;
            }
        }
        bool holding = false;
        if (chosen != nullptr) {
            auto awaited = lowest;
            for (auto* runner : held) {
                if (runner->Parked()) continue;
                const auto& queue = QueueFor(runner->Queue());
                const auto expected = queue.ExpectedSubmission();
                if (expected && *expected < awaited && !queue.FrontSubmission()) awaited = *expected;
            }
            holding = awaited < lowest && earlier.Holds(awaited, std::chrono::steady_clock::now());
            if (holding) chosen = nullptr;
            else earlier.Clear();
        }
        if (chosen != nullptr) {
            auto& queue = QueueFor(chosen->Queue());
            std::uint32_t stepped = 0;
            std::unique_lock<RecordMutexType> burstLock(RecordMutex(), std::defer_lock);
            bool encoderBatch = false;
            const auto closeBurstBatch = [&] {
                if (encoderBatch) {
                    encoderBatch = false;
                    CommandEncoder::EndBatch();
                }
                if (burstLock.owns_lock()) burstLock.unlock();
            };
            struct CloseBurstGuard {
                const decltype(closeBurstBatch)& close;
                ~CloseBurstGuard() { close(); }
            } closeBurstGuard{closeBurstBatch};
            for (std::uint32_t burst = 0; burst < 256u && !chosen->Parked(); ++burst) {
                if (burst != 0u) {
                    const auto next = queue.FrontSubmission();
                    if (!next || *next != lowest) break;
                    if (gpuSections().waiting.load(std::memory_order_relaxed) || submitRequest().load(std::memory_order_relaxed) != 0u || ((token.owns_lock() || burstLock.owns_lock()) && RecordMutex().Waiters() != 0u)) break;
                }
                auto item = queue.TryPop();
                if (!item) break;
                const bool guarded = !item->guards.empty();
                const bool graphicsOp = IsDraw(item->operation.kind) || IsDispatch(item->operation.kind);
                const bool simpleLabelStore = item->operation.kind == OpKind::LabelStore && (item->operation.opcode == 0x37u || item->operation.opcode == 0x49u);
                const bool maySettle = guarded || item->operation.kind == OpKind::Copy || item->operation.kind == OpKind::Fill || (item->operation.kind == OpKind::LabelStore && !simpleLabelStore);
                const bool keepBatchOp = !guarded && (graphicsOp || (encoderBatch && (item->operation.kind == OpKind::Marker || simpleLabelStore)));
                if (keepBatchOp) {
                    if (!token.owns_lock() && !burstLock.owns_lock()) burstLock.lock();
                    if (!encoderBatch) {
                        CommandEncoder::BeginBatch();
                        encoderBatch = true;
                    }
                } else {
                    closeBurstBatch();
                    if (maySettle) releaseToken();
                }
                if (!maySettle && holdsToken() && !token.owns_lock()) {
                    token.lock();
                    tokenSince = TickClock::now();
                }
                chosen->Step(std::move(*item));
                ++stepped;
                ran = true;
                if (chosen->Parked()) {
                    shared.parks.fetch_add(1, std::memory_order_relaxed);
                    newlyParked = true;
                    break;
                }
            }
            chosen->EndBurst();
            if (stepped != 0u) shared.operations.fetch_add(stepped, std::memory_order_relaxed);
        }
        if (!anyParked || newlyParked) {
            for (auto* runner : held) {
                if (runner->Parked()) {
                    anyParked = true;
                    if (runner->AwaitsOwnWork()) anyAwaitsOwn = true;
                }
            }
        }
        bool anyRunnable = false;
        if (anyParked) {
            for (auto* runner : held) {
                if (!runner->Parked() && QueueFor(runner->Queue()).FrontSubmission().has_value()) {
                    anyRunnable = true;
                    break;
                }
            }
        }
        if (!anyParked) {
            newlyParked = false;
        } else if (newlyParked && submitsOnPark()) {
            if (!anyRunnable && (anyAwaitsOwn || Graphics::Recorder::PendingUrgentSince().has_value())) {
                lastParkedSubmit = TickClock::time_point{};
                newlyParked = false;
            } else if (!anyRunnable) {
                newlyParked = false;
            }
        }
        if (++opsSinceClock >= 16u || anyParked || !ran || (token.owns_lock() && (RecordMutex().Waiters() != 0u || gpuSections().waiting.load(std::memory_order_acquire)))) {
            opsSinceClock = 0;
            now = TickClock::now();
        }
        const auto lastSubmitAt = std::max(lastParkedSubmit, loadSharedSubmit());
        const bool urgentPending = Graphics::Recorder::PendingUrgentSince().has_value();
        const auto parkedInterval = (!ran && !anyRunnable && (anyAwaitsOwn || urgentPending)) ? std::min(waitSubmitInterval(), std::chrono::microseconds(1500)) : (!anyRunnable ? waitSubmitInterval() : std::max(waitSubmitInterval(), std::chrono::microseconds(16000)));
        if (anyParked && now - lastSubmitAt >= parkedInterval) {
            requireResidency();
            lastParkedSubmit = now;
            if (const auto device = Resolve::AttachedDevice(); device != nullptr) {
                std::lock_guard lock(RecordMutex());
                if (auto* recorder = device->graphicsContextRef().recorder; recorder != nullptr && !recorder->Idle()) {
                    if (!recorder->RenderPassOpen() || !anyRunnable || urgentPending || now - lastSubmitAt >= passLabelDeadline()) {
                        submitRecorder(*recorder);
                        noteSharedSubmit(now);
                        static_cast<void>(recorder->Reap());
                    }
                }
            }
        }
        if (token.owns_lock() && (RecordMutex().Waiters() != 0u || gpuSections().waiting.load(std::memory_order_acquire) || now - tokenSince >= TokenHoldLimit)) releaseToken();
        if (gpuSections().waiting.load(std::memory_order_acquire)) runPendingGpuSection();
        if (now - reported > std::chrono::seconds(10)) {
            reported = now;
            for (auto* runner : held) runner->Report();
            std::fprintf(stderr, "[recode-record-thread] stalls with every queue parked that released a held flip: %llu\n", static_cast<unsigned long long>(shared.stallReleases.load()));
            std::fprintf(stderr, "[recode-record-thread] queues %zu, operations %llu, parks %llu, resumes %llu, token yields %llu, idle sleeps %llu, holds for earlier work %llu (%llu given up)\n", held.size(), static_cast<unsigned long long>(shared.operations.load()), static_cast<unsigned long long>(shared.parks.load()), static_cast<unsigned long long>(shared.resumes.load()), static_cast<unsigned long long>(shared.yields.load()), static_cast<unsigned long long>(shared.idles.load()), static_cast<unsigned long long>(earlier.Holding()), static_cast<unsigned long long>(earlier.GivenUp()));
            if (blocks) std::fprintf(stderr, "%s\n%s\n", Waits::CensusLine().c_str(), ConsumePublishes::CensusLine().c_str());
        }
        if (auto* hook = parkedStallHook.load(std::memory_order_acquire); hook != nullptr) {
            if (ran || !allParked || anyAwaitsOwn || chosen != nullptr) {
                stalledSince.reset();
                if (std::exchange(stallReported, false)) hook(false);
            } else if (!stalledSince) {
                stalledSince = now;
            } else if (!stallReported && now - *stalledSince >= ParkedStallLimit) {
                stallReported = true;
                shared.stallReleases.fetch_add(1, std::memory_order_relaxed);
                hook(true);
            }
        }
        if (holding && !ran) {
            CommandEncoder::Flush();
            releaseToken();
            static_cast<void>(Waits::Spin(Waits::Kind::Record, [&] { return WakeSerial() != wakeSeen; }));
            continue;
        }
        if (ran) continue;
        requireResidency();
        CommandEncoder::Flush();
        releaseToken();
        Runner* settler = nullptr;
        for (auto* runner : held) {
            if (!runner->Parked()) {
                runner->Idle(false);
                if (settler == nullptr) settler = runner;
            }
        }
        if (settler != nullptr) settler->SettleSharedIdle();
        shared.idles.fetch_add(1, std::memory_order_relaxed);
        if (blocks) {
            WaitForWake(wakeSeen, blockingSleep(held, anyParked, anyAwaitsOwn, anyGuest, now, lastParkedSubmit));
            continue;
        }
        WaitForWake(wakeSeen, anyParked ? std::chrono::duration_cast<std::chrono::microseconds>(ParkedProbeInterval) : IdleSleep);
    }
}

void ensureShared(std::uint32_t queue) {
    auto& shared = sharedThread();
    std::lock_guard lock(shared.mutex);
    auto runner = std::make_unique<Runner>(queue);
    runner->Attach(true);
    shared.runners.push_back(std::move(runner));
    shared.registered.fetch_add(1, std::memory_order_release);
    if (shared.started) return;
    shared.started = true;
    std::thread([] { runRecordWorker(runSharedThread); }).detach();
}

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

void TraceKept(std::span<const std::uint32_t> packet, std::uint32_t opcode, std::uint32_t queue, std::uint64_t submission, std::size_t offset, bool flip) {
    static const bool traced = std::getenv("APS5_RECODE_TRACE_LOOP") != nullptr;
    static std::atomic<std::uint32_t> lines{0};
    const bool memoryPacket = opcode == 0x37u || opcode == 0x3cu || opcode == 0x40u || opcode == 0x46u || opcode == 0x49u || opcode == 0x50u || opcode == 0x58u || opcode == 0x83u || opcode == 0x93u;
    if (!traced || packet.empty() || (!memoryPacket && !flip) || lines.fetch_add(1, std::memory_order_relaxed) >= 400u) return;
    const auto word = [&](std::size_t at) { return at < packet.size() ? packet[at] : 0u; };
    std::fprintf(stderr, "[recode-loop-trace] kept q%u submission %llu offset %zu opcode 0x%x%s words %zu: %08x %08x %08x %08x %08x %08x %08x\n", queue, static_cast<unsigned long long>(submission), offset, opcode, flip ? " flip" : "", packet.size(), word(1), word(2), word(3), word(4), word(5), word(6), word(7));
}

void TraceInterrupt(std::uint32_t queue, std::uint32_t context) {
    static const bool traced = std::getenv("APS5_RECODE_TRACE_LOOP") != nullptr;
    static const auto started = TickClock::now();
    if (traced) std::fprintf(stderr, "[recode-loop-trace] interrupt queue 0x%x context 0x%x at %.3f s\n", queue, context, std::chrono::duration<double>(TickClock::now() - started).count());
}

void SetParkedStallHook(void (*hook)(bool stalled)) {
    static const bool releases = std::getenv("APS5_RECODE_KEEP_FLIPS_HELD") == nullptr;
    if (releases) parkedStallHook.store(hook, std::memory_order_release);
}

void HandFlip(std::uint32_t queue, std::uint64_t submission, std::uint32_t packetOffset, std::function<void()> release) {
    auto& shared = flipHandOver();
    const FlipKey key{queue, submission, packetOffset};
    static const bool traced = std::getenv("APS5_RECODE_TRACE_LOOP") != nullptr;
    if (traced) std::fprintf(stderr, "[recode-loop-trace] flip handed over q%u submission %llu offset %u\n", queue, static_cast<unsigned long long>(submission), packetOffset);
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
    std::lock_guard lock(runnersMutex);
    if (runners.contains(queue)) return;
    if (oneRecordThread()) {
        runners.emplace(queue, std::thread());
        ensureShared(queue);
        if (presentsOnLoop()) GuestMemory::SetGpuSectionRunner(&runGpuSectionOnLoop);
        return;
    }
    runners.emplace(queue, std::thread([queue] { runRecordWorker([queue] { Runner(queue).Run(); }); }));
    runners[queue].detach();
    if (presentsOnLoop()) GuestMemory::SetGpuSectionRunner(&runGpuSectionOnLoop);
}

bool Takes(std::span<const std::uint32_t> packet, std::uint32_t opcode, std::uint32_t queue) {
    if (!OwnsLoop() || packet.empty()) return false;
    try {
        if (Pm4::DrawOpcode(opcode)) return true;
        switch (opcode) {
            case 0x15: case 0x16: return Resolve::DispatchesRoutedOn(queue);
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
    return {held.draws.load(), held.dispatches.load(), held.refused.load(), held.labels.load(), held.labelsAtOnce.load(), held.interrupts.load(), held.waits.load(), held.waitsFromTable.load(), held.waitsFromGuest.load(), held.waitPolls.load(), held.copies.load(), held.copiesOnCpu.load(), held.flips.load()};
}

bool KeepsRecorder() {
    static const bool keeps = [] {
        const char* value = RouteValue("APS5_RECODE_LOOP_KEEPS_RECORDER");
        return value != nullptr && std::string_view(value) == "1";
    }();
    return keeps && OwnsLoop();
}

void RequestSubmit(std::uint64_t serial) {
    if (ResidencyService::Get().BindFailure() != VK_SUCCESS) return;
    auto& requested = submitRequest();
    auto current = requested.load(std::memory_order_acquire);
    while (current < serial && !requested.compare_exchange_weak(current, serial, std::memory_order_acq_rel)) {
    }
    if (Waits::Enabled()) Wake();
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
    char text[1024];
    std::snprintf(text, sizeof(text), "draws %llu, dispatches %llu, refused %llu; label stores %llu (%llu at once on the CPU), interrupts %llu; waits %llu (%llu from the label table, %llu from guest memory, %llu polls); copies %llu (%llu on the CPU in stream order, %.1f MiB; %llu in the mirror; %llu read from the mirror after their batch); run-time stores %llu (%llu landed in order, %llu refused); occlusion dumps %llu; constant RAM dumps %llu; indirect buffers changed after decode %llu; pass write seals %llu; flips %llu (%llu released by the loop, %llu by the worker); guarded operations %llu (%llu skipped, %llu conditions read); predicated operations with no guard %llu; idle reaps %llu",
                  static_cast<unsigned long long>(counts.draws), static_cast<unsigned long long>(counts.dispatches), static_cast<unsigned long long>(counts.refused), static_cast<unsigned long long>(counts.labels), static_cast<unsigned long long>(counts.labelsAtOnce), static_cast<unsigned long long>(counts.interrupts), static_cast<unsigned long long>(counts.waits), static_cast<unsigned long long>(counts.waitsFromTable), static_cast<unsigned long long>(counts.waitsFromGuest), static_cast<unsigned long long>(counts.waitPolls), static_cast<unsigned long long>(counts.copies), static_cast<unsigned long long>(counts.copiesOnCpu), static_cast<double>(totals().copiedBytes.load()) / 1048576.0, static_cast<unsigned long long>(totals().copiesOnGpu.load()), static_cast<unsigned long long>(totals().copiesFromMirror.load()),static_cast<unsigned long long>(totals().runTimeStores.load()), static_cast<unsigned long long>(totals().runTimeStoresInOrder.load()), static_cast<unsigned long long>(totals().runTimeRefused.load()), static_cast<unsigned long long>(totals().sampleDumps.load()), static_cast<unsigned long long>(totals().constantRamDumps.load()), static_cast<unsigned long long>(totals().refreshedSegments.load()), static_cast<unsigned long long>(totals().seals.load()), static_cast<unsigned long long>(counts.flips), static_cast<unsigned long long>(totals().flipsReleased.load()), static_cast<unsigned long long>(totals().flipsReleasedByWorker.load()), static_cast<unsigned long long>(totals().guarded.load()), static_cast<unsigned long long>(totals().skipped.load()), static_cast<unsigned long long>(totals().conditionsRead.load()), static_cast<unsigned long long>(totals().predicated.load()), static_cast<unsigned long long>(totals().idleReaps.load()));
    std::size_t handed = 0;
    std::size_t reached = 0;
    {
        auto& shared = flipHandOver();
        std::lock_guard lock(shared.mutex);
        handed = shared.handed.size();
        reached = shared.reached.size();
    }
    const auto timed = totals().interruptsTimed.load();
    char interruptText[200];
    std::snprintf(interruptText, sizeof(interruptText), "; interrupts timed %llu, packet to batch done %.2f ms, batch done to delivered %.2f ms on average", static_cast<unsigned long long>(timed), timed == 0u ? 0.0 : static_cast<double>(totals().interruptToDoneNanoseconds.load()) / 1e6 / static_cast<double>(timed), timed == 0u ? 0.0 : static_cast<double>(totals().interruptDoneToDeliveredNanoseconds.load()) / 1e6 / static_cast<double>(timed));
    return std::string(text) + interruptText + "; label submits deferred " +std::to_string(totals().submitsDeferred.load()) + "; recorder kept moving by the loop: " + std::to_string(totals().keptSubmits.load()) + " submits, " + std::to_string(totals().keptReaps.load()) + " reaps; " + Record::GdsTransferLine() + "; flips handed over but not reached " + std::to_string(handed) + ", reached but not handed over " + std::to_string(reached);
}

}
