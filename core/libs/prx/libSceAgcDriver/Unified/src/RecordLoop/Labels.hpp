#ifndef CORE_LIBS_PRX_LIBSCEAGCDRIVER_UNIFIED_SRC_RECORDLOOP_LABELS_HPP
#define CORE_LIBS_PRX_LIBSCEAGCDRIVER_UNIFIED_SRC_RECORDLOOP_LABELS_HPP

#include "prx/libSceAgcDriver/Unified/src/RecordLoop/Shared.hpp"

namespace AgcDriver::Unified::Loop {

namespace {

struct Progress {
    std::mutex mutex;
    std::condition_variable advanced;
    std::atomic<std::uint64_t> seq{0};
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

bool reached(const Progress& progress, std::uint64_t submission, std::uint32_t offset) {
    if (!progress.any.load(std::memory_order_acquire)) return false;
    for (;;) {
        const auto s0 = progress.seq.load(std::memory_order_acquire);
        if ((s0 & 1u) != 0u) continue;
        const auto doneSub = progress.submission.load(std::memory_order_relaxed);
        const auto doneOff = progress.offset.load(std::memory_order_relaxed);
        std::atomic_thread_fence(std::memory_order_acquire);
        if (progress.seq.load(std::memory_order_relaxed) == s0) {
            return doneSub > submission || (doneSub == submission && doneOff >= offset);
        }
    }
}

Labels::PendingRanges& pendingLabels() {
    static auto& held = *new Labels::PendingRanges();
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

void notifyLabelWaiters() {
    auto& changes = labelChanges();
    if (changes.waiters.load(std::memory_order_acquire) == 0u) return;
    {
        std::lock_guard lock(changes.mutex);
    }
    changes.changed.notify_all();
}

void noteLabelChange(bool wake = true) {
    auto& changes = labelChanges();
    changes.serial.fetch_add(1, std::memory_order_release);
    if (!wake) return;
    Wake();
    notifyLabelWaiters();
}

void dropPendingLabel(std::uint64_t address, std::uint64_t bytes, bool wake) {
    pendingLabels().Drop(address, bytes);
    noteLabelChange(wake);
}

void dropPendingLabel(std::uint64_t address, std::uint64_t bytes) {
    dropPendingLabel(address, bytes, true);
}

bool LabelsPending(std::uint64_t address, std::uint64_t bytes) {
    return pendingLabels().Overlaps(address, bytes);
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

}

}

#endif
