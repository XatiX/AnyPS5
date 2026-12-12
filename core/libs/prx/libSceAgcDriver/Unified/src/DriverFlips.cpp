#include "prx/libSceAgcDriver/Execution/include/Driver/Driver.hpp"
#include "prx/libSceAgcDriver/Execution/include/GuestMemory.hpp"
#include "prx/libSceAgcDriver/Execution/include/PerformanceTimer.hpp"
#include "prx/libSceAgcDriver/Execution/include/VulkanDevice.hpp"
#include "prx/libSceAgcDriver/Unified/include/DrawRecorder.hpp"
#include "prx/libSceAgcDriver/Unified/include/ReadbackAhead.hpp"
#include "prx/libSceAgcDriver/Unified/include/RecordLoop.hpp"
#include "prx/libSceAgcDriver/Unified/include/Releases.hpp"
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <mutex>

namespace AgcDriver::DriverDetail {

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
        GuestMemory::NoteFrame();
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
                    static const bool syncAhead = std::getenv("APS5_RECODE_READBACK_AHEAD_SYNC") != nullptr;
                    if (syncAhead) Unified::ReadbackAhead::BeforeRelease(std::span(&fence, 1));
                    Unified::Releases::Queue([this, flip, frame, handle, fence] {
                        flip->GpuReady(frame);
                        endFlipReady(handle);
                        Unified::ReadbackAhead::Released(fence);
                    });
                });
            }, false);
        }
        static const bool traces = std::getenv("APS5_RECODE_TRACE_FLIPS") != nullptr;
        if (traces) std::fprintf(stderr, "[recode-flip-hand] queue 0x%x submission %llu flip %zu %s\n", queueId, static_cast<unsigned long long>(serial), cursor, queued ? "queued behind recorded work" : "released at once");
        if (queued) return;
        Unified::Releases::NoteDirect();
        flip->GpuReady(frame);
        endFlipReady(handle);
        Unified::ReadbackAhead::Released(fence);
    });
}

}
