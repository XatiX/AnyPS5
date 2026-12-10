#include "prx/libSceAgcDriver/Unified/include/FrameTimeline.hpp"
#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <mutex>

namespace AgcDriver::Unified::FrameTimeline {

namespace {

constexpr std::size_t PointCount = static_cast<std::size_t>(Point::Count);
constexpr std::uint64_t Ring = 256;
constexpr std::uint64_t Window = 128;

struct State {
    std::array<std::atomic<std::uint64_t>, PointCount> counts{};
    std::array<std::array<std::atomic<std::int64_t>, Ring>, PointCount> stamps{};
    std::atomic<bool> armed{true};
    std::mutex gapMutex;
    std::int64_t lastSubmit = 0;
    std::int64_t frameLargest = 0;
    std::uint64_t submits = 0;
    std::uint64_t gapFrames = 0;
    double largestSum = 0.0;
    double longGapSum = 0.0;
    std::uint64_t longGaps = 0;
    std::uint64_t bigGaps = 0;
    double bigGapSum = 0.0;
    double bigGapAfterRelease = 0.0;
    double bigGapReleaseLag = 0.0;
    std::array<std::uint64_t, 4> bigGapLagCounts{};
    std::atomic<std::int64_t> submitCost{0};
    std::atomic<std::int64_t> submitCostMax{0};
    std::atomic<std::int64_t> consumeCost{0};
    std::atomic<std::int64_t> consumeCostMax{0};
    std::mutex reportMutex;
    std::chrono::steady_clock::time_point lastReport = std::chrono::steady_clock::now();
};

State& state() {
    static auto& shared = *new State();
    return shared;
}

std::int64_t now() {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

std::int64_t stampOf(State& s, Point point, std::uint64_t frame) {
    return s.stamps[static_cast<std::size_t>(point)][frame % Ring].load(std::memory_order_relaxed);
}

void report(State& s) {
    const auto released = s.counts[static_cast<std::size_t>(Point::Released)].load(std::memory_order_relaxed);
    std::uint64_t lowest = released;
    for (const auto& count : s.counts) lowest = std::min(lowest, count.load(std::memory_order_relaxed));
    if (lowest < Window + 3u) return;
    std::array<double, 7> sums{};
    std::uint64_t frames = 0;
    for (std::uint64_t frame = lowest - Window; frame < lowest; ++frame) {
        const auto first = stampOf(s, Point::GameFirst, frame);
        const auto flip = stampOf(s, Point::GameFlip, frame);
        const auto lane = stampOf(s, Point::LaneFlip, frame);
        const auto record = stampOf(s, Point::RecordFlip, frame);
        const auto done = stampOf(s, Point::Released, frame);
        const auto previousDone = stampOf(s, Point::Released, frame - 1u);
        const auto earlierDone = stampOf(s, Point::Released, frame - 2u);
        sums[0] += static_cast<double>(flip - first);
        sums[1] += static_cast<double>(lane - flip);
        sums[2] += static_cast<double>(record - lane);
        sums[3] += static_cast<double>(done - record);
        sums[4] += static_cast<double>(first - previousDone);
        sums[5] += static_cast<double>(first - earlierDone);
        sums[6] += static_cast<double>(done - previousDone);
        ++frames;
    }
    const auto ms = [&](std::size_t index) { return sums[index] / static_cast<double>(frames) / 1e6; };
    {
        std::lock_guard gapLock(s.gapMutex);
        if (s.gapFrames != 0u) {
            const auto perFrame = static_cast<double>(s.gapFrames);
            std::fprintf(stderr, "[recode-frame-gaps] %llu frames: %.1f submissions a frame, largest gap between submissions %.2f ms a frame, gaps over 1 ms %.1f a frame totalling %.2f ms; our Submit on the game's thread %.2f ms a frame (longest %.2f ms), of it the memory consume %.2f ms (longest %.2f ms)\n", static_cast<unsigned long long>(s.gapFrames), static_cast<double>(s.submits) / perFrame, s.largestSum / perFrame / 1e6, static_cast<double>(s.longGaps) / perFrame, s.longGapSum / perFrame / 1e6, static_cast<double>(s.submitCost.exchange(0)) / perFrame / 1e6, static_cast<double>(s.submitCostMax.exchange(0)) / 1e6, static_cast<double>(s.consumeCost.exchange(0)) / perFrame / 1e6, static_cast<double>(s.consumeCostMax.exchange(0)) / 1e6);
        }
        if (s.bigGaps != 0u) {
            const auto count = static_cast<double>(s.bigGaps);
            std::fprintf(stderr, "[recode-frame-gaps] gaps over 5 ms: %llu, %.2f ms each, ending %.2f ms after the latest flip release; game frames submitted but not released when they end %.2f (0: %llu, 1: %llu, 2: %llu, 3+: %llu)\n", static_cast<unsigned long long>(s.bigGaps), s.bigGapSum / count / 1e6, s.bigGapAfterRelease / count / 1e6, s.bigGapReleaseLag / count, static_cast<unsigned long long>(s.bigGapLagCounts[0]), static_cast<unsigned long long>(s.bigGapLagCounts[1]), static_cast<unsigned long long>(s.bigGapLagCounts[2]), static_cast<unsigned long long>(s.bigGapLagCounts[3]));
        }
        s.bigGaps = 0;
        s.bigGapSum = 0.0;
        s.bigGapAfterRelease = 0.0;
        s.bigGapReleaseLag = 0.0;
        s.bigGapLagCounts.fill(0);
        s.submits = 0;
        s.gapFrames = 0;
        s.largestSum = 0.0;
        s.longGapSum = 0.0;
        s.longGaps = 0;
    }
    std::fprintf(stderr, "[recode-frame-timeline] last %llu frames, ms: game submits %.2f, lane reaches flip %.2f later, record reaches it %.2f later, released %.2f later; next frame starts %.2f after the previous release (%.2f after the one before); release period %.2f (counts: first %llu flip %llu lane %llu record %llu released %llu)\n", static_cast<unsigned long long>(frames), ms(0), ms(1), ms(2), ms(3), ms(4), ms(5), ms(6), static_cast<unsigned long long>(s.counts[0].load()), static_cast<unsigned long long>(s.counts[1].load()), static_cast<unsigned long long>(s.counts[2].load()), static_cast<unsigned long long>(s.counts[3].load()), static_cast<unsigned long long>(s.counts[4].load()));
}

}

bool Active() {
    static const bool on = std::getenv("APS5_RECODE_FRAME_TIMELINE") != nullptr;
    return on;
}

void Note(Point point) {
    if (!Active()) return;
    auto& s = state();
    const auto index = static_cast<std::size_t>(point);
    const auto frame = s.counts[index].load(std::memory_order_relaxed);
    s.stamps[index][frame % Ring].store(now(), std::memory_order_relaxed);
    s.counts[index].store(frame + 1u, std::memory_order_release);
    if (point != Point::Released) return;
    std::lock_guard lock(s.reportMutex);
    const auto current = std::chrono::steady_clock::now();
    if (current - s.lastReport < std::chrono::seconds(10)) return;
    s.lastReport = current;
    report(s);
}

std::int64_t SteadyNow() {
    return now();
}

namespace {

struct SubmittedStamp {
    std::atomic<std::uint64_t> serial{0};
    std::atomic<std::int64_t> at{0};
};

std::array<SubmittedStamp, 4096>& submittedStamps() {
    static std::array<SubmittedStamp, 4096> stamps;
    return stamps;
}

}

void NoteSubmitted(std::uint64_t serial) {
    auto& stamp = submittedStamps()[serial % submittedStamps().size()];
    stamp.at.store(now(), std::memory_order_relaxed);
    stamp.serial.store(serial, std::memory_order_release);
}

std::int64_t SubmittedAt(std::uint64_t serial) {
    const auto& stamp = submittedStamps()[serial % submittedStamps().size()];
    if (stamp.serial.load(std::memory_order_acquire) != serial) return 0;
    return stamp.at.load(std::memory_order_relaxed);
}

std::int64_t Now() {
    return Active() ? now() : 0;
}

void NoteConsume(std::int64_t started) {
    if (started == 0) return;
    auto& s = state();
    const auto spent = now() - started;
    s.consumeCost.fetch_add(spent, std::memory_order_relaxed);
    auto seen = s.consumeCostMax.load(std::memory_order_relaxed);
    while (spent > seen && !s.consumeCostMax.compare_exchange_weak(seen, spent, std::memory_order_relaxed)) {
    }
}

SubmitCost::SubmitCost() {
    if (Active()) started = now();
}

SubmitCost::~SubmitCost() {
    if (started == 0) return;
    auto& s = state();
    const auto ended = now();
    const auto spent = ended - started;
    {
        std::lock_guard gapLock(s.gapMutex);
        s.lastSubmit = ended;
    }
    s.submitCost.fetch_add(spent, std::memory_order_relaxed);
    auto seen = s.submitCostMax.load(std::memory_order_relaxed);
    while (spent > seen && !s.submitCostMax.compare_exchange_weak(seen, spent, std::memory_order_relaxed)) {
    }
}

void NoteSubmission(bool flips) {
    if (!Active()) return;
    auto& s = state();
    {
        std::lock_guard gapLock(s.gapMutex);
        const auto t = now();
        if (!s.armed.load(std::memory_order_relaxed) && s.lastSubmit != 0) {
            const auto gap = t - s.lastSubmit;
            s.frameLargest = std::max(s.frameLargest, gap);
            if (gap > 1000000) {
                s.longGapSum += static_cast<double>(gap);
                ++s.longGaps;
            }
            if (gap > 5000000) {
                const auto released = s.counts[static_cast<std::size_t>(Point::Released)].load(std::memory_order_acquire);
                const auto flipped = s.counts[static_cast<std::size_t>(Point::GameFlip)].load(std::memory_order_relaxed);
                if (released != 0u) {
                    const auto lastRelease = stampOf(s, Point::Released, released - 1u);
                    const auto lag = flipped - released;
                    ++s.bigGaps;
                    s.bigGapSum += static_cast<double>(gap);
                    s.bigGapAfterRelease += static_cast<double>(t - lastRelease);
                    s.bigGapReleaseLag += static_cast<double>(lag);
                    ++s.bigGapLagCounts[std::min<std::uint64_t>(lag, 3u)];
                }
            }
        }
        ++s.submits;
        if (flips) {
            s.largestSum += static_cast<double>(s.frameLargest);
            s.frameLargest = 0;
            ++s.gapFrames;
        }
    }
    if (s.armed.exchange(false, std::memory_order_relaxed)) Note(Point::GameFirst);
    if (flips) {
        Note(Point::GameFlip);
        s.armed.store(true, std::memory_order_relaxed);
    }
}

}
