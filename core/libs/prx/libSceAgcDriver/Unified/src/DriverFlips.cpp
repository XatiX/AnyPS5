#include "prx/libSceAgcDriver/Execution/include/Driver/Driver.hpp"
#include "prx/libSceAgcDriver/Execution/include/GuestMemory.hpp"
#include "prx/libSceAgcDriver/Execution/include/PerformanceTimer.hpp"
#include "prx/libSceAgcDriver/Execution/include/VulkanDevice.hpp"
#include "prx/libSceAgcDriver/Unified/include/DrawRecorder.hpp"
#include "prx/libSceAgcDriver/Unified/include/FrameTimeline.hpp"
#include "prx/libSceAgcDriver/Unified/include/Intake.hpp"
#include "prx/libSceAgcDriver/Unified/include/ReadbackAhead.hpp"
#include "prx/libSceAgcDriver/Unified/include/RecordLoop.hpp"
#include "prx/libSceAgcDriver/Unified/include/RecordQueue.hpp"
#include "prx/libSceAgcDriver/Unified/include/Releases.hpp"
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <mutex>
#include <utility>

namespace AgcDriver::DriverDetail {

void Driver::hookRouted() {
    static std::once_flag hooked;
    std::call_once(hooked, [this] {
        Unified::Loop::SetInterruptHook([](void* owner, std::uint32_t target, std::uint32_t context) {
            static_cast<Driver*>(owner)->deliverGuestEopInterrupt(target, context);
        }, this);
        Unified::Loop::SetCompletionHook([](void* owner, std::uint64_t serial, std::exception_ptr error) {
            auto* self = static_cast<Driver*>(owner);
            if (!error) self->completeRouted(serial);
            else if (!self->Failed()) self->ReportFailure(error);
        }, this);
    });
}

void Driver::finishTrailingFlip(std::uint64_t serial) {
    if (trailingFlipCount.load(std::memory_order_acquire) == 0u) return;
    std::shared_ptr<FlipWork> work;
    {
        std::lock_guard lock(trailingMutex);
        const auto found = trailingFlips.find(serial);
        if (found == trailingFlips.end()) return;
        work = std::move(found->second);
        trailingFlips.erase(found);
        trailingFlipCount.fetch_sub(1u, std::memory_order_release);
    }
    const auto workSerial = submitFlipWork(0u, SubmitCause::EndOfSubmission);
    if (std::unique_lock isFree(mutex, std::try_to_lock); !isFree.owns_lock()) {
        Unified::Releases::Queue([this, work = std::move(work), workSerial] { finishFlipWork(work, workSerial); });
        return;
    }
    finishFlipWork(work, workSerial);
}

void Driver::completeRouted(std::uint64_t serial) {
    finishTrailingFlip(serial);
    markCompleted(serial);
    if (idleWaiters.load(std::memory_order_seq_cst) == 0u) return;
    {
        std::lock_guard lock(mutex);
    }
    changed.notify_all();
}

void Driver::attachRouted(const Submission& submission) {
    if (!Unified::Record::RecordActive() || submission.commands.empty()) return;
    std::shared_lock use(deviceReplacement);
    auto local = device.Load();
    if (local == nullptr) {
        use.unlock();
        {
            GuestMemory::TagGpuLockSite(GuestMemory::GpuLockSite::Dispatch);
            std::lock_guard gpuLock(GuestMemory::GpuMutex());
            if (device == nullptr) device = std::make_shared<VulkanDevice>();
        }
        use.lock();
        local = device.Load();
    }
    if (local != nullptr) Unified::Intake::AttachDevice(local);
}

void Driver::submitRouted(const Submission& submission) {
    if (!Unified::Intake::Takes()) return;
    attachRouted(submission);
    Unified::Intake::Submit(submission);
}

bool Driver::enqueueRouted(Submission& submission) {
    if (!Unified::Intake::Takes()) return false;
    const auto existing = workers.find(submission.queue);
    const bool workerBusy = existing != workers.end() && (existing->second.executing || !existing->second.pending.empty());
    const bool routed = submission.rewindTail == nullptr && !workerBusy;
    if (routed) hookRouted();
    attachRouted(submission);
    if (!routed) {
        return false;
    }
    bool holds = submission.holdsFlip;
    bool working = submission.flipWork != nullptr;
    if (working && submission.flipWork->trails) {
        std::lock_guard lock(trailingMutex);
        trailingFlips.emplace(submission.serial, submission.flipWork);
        trailingFlipCount.fetch_add(1u, std::memory_order_release);
        working = false;
    }
    for (const auto& [cursor, flip] : submission.flips) handFlipToRecode(submission, cursor, std::exchange(holds, false), std::exchange(working, false));
    const auto serial = submission.serial;
    const bool emptyOrSuspend = submission.suspend || submission.commands.empty();
    Unified::Intake::Submit(std::move(submission));
    if (emptyOrSuspend) markCompleted(serial);
    return true;
}

bool Driver::takeRouted(const Submission& submission, std::size_t cursor, std::span<const std::uint32_t> packet, bool& holds, bool& working) {
    if (!Unified::Loop::OwnsLoop()) return false;
    const auto header = packet.front();
    const auto opcode = (header >> 8u) & 0xffu;
    hookRouted();
    if (submission.flips.contains(cursor)) {
        handFlipToRecode(submission, cursor, std::exchange(holds, false), std::exchange(working, false));
        return true;
    }
    if (header != RenderingWaitPacketHeader && Unified::Loop::Takes(packet, opcode, submission.queue)) return true;
    Unified::Record::NoteExistingPacket(packet, submission.queue);
    return false;
}

void Driver::recodeAwaitsTitle(bool awaits) {
    if (!awaits) {
        queue0AwaitsTitle.store(false, std::memory_order_release);
        return;
    }
    if (flipHolders.load(std::memory_order_acquire) == 0 || queue0AwaitsTitle.load(std::memory_order_acquire)) return;
    std::lock_guard lock(mutex);
    queue0AwaitsTitle.store(true, std::memory_order_release);
    changed.notify_all();
}

void Driver::handFlipToRecode(const Submission& submission, std::size_t cursor, bool holds, bool working) {
    static std::once_flag hooked;
    std::call_once(hooked, [] { Unified::Loop::SetParkedStallHook([](bool stalled) { Driver::Get().recodeAwaitsTitle(stalled); }); });
    auto flip = submission.flips.at(cursor);
    const auto handle = submission.flipHandles.at(cursor);
    const auto queueId = submission.queue;
    const auto serial = submission.serial;
    auto work = submission.flipWork;
    Unified::Loop::HandFlip(queueId, serial, static_cast<std::uint32_t>(cursor), [this, flip, handle, queueId, serial, cursor, work, holds, working] {
        if (holds) releaseFlipHold();
        ++flipsCounted;
        auto frame = std::make_shared<FrameTiming>(++frameSerial);
        const auto now = FrameTiming::Clock::now();
        frame->IncludeSubmission(serial, now, now, now, true);
        frame->SetFlip(serial, cursor, now, now);
        const auto workSerial = submitFlipWork(queueId, SubmitCause::EndOfSubmission);
        if (working) finishFlipWork(work, workSerial);
        beginFlipReady(handle);
        bool queued = false;
        const Unified::ReadbackAhead::Fence fence{Unified::ReadbackAhead::FenceKind::Flip, 0, queueId, 0};
        {
            std::lock_guard recordLock(Unified::Loop::RecordMutex());
            const auto localDevice = device.Load();
            queued = localDevice != nullptr && localDevice->AfterRecordedWork([this, flip, frame, handle, fence] {
                Unified::Record::AfterLandings([this, flip, frame, handle, fence] {
                    Unified::Releases::Queue([this, flip, frame, handle, fence] {
                        Unified::FrameTimeline::Trace(Unified::FrameTimeline::Event::FlipReady, handle);
                        flip->GpuReady(frame);
                        endFlipReady(handle);
                        Unified::ReadbackAhead::Released(fence);
                    });
                });
            }, false);
        }
        if (queued) return;
        Unified::Releases::NoteDirect();
        flip->GpuReady(frame);
        endFlipReady(handle);
        Unified::ReadbackAhead::Released(fence);
    });
}

}
