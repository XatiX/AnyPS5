#ifndef CORE_LIBS_PRX_LIBSCEAGCDRIVER_UNIFIED_SRC_RECORDLOOP_SHARED_HPP
#define CORE_LIBS_PRX_LIBSCEAGCDRIVER_UNIFIED_SRC_RECORDLOOP_SHARED_HPP

#include "prx/libkernel/Time/include/SleepWake.hpp"
#include "prx/libc/include/StoryWait.hpp"
#include "prx/libc/include/StoryFrame.hpp"
#include "prx/libSceAgcDriver/Unified/include/TickClock.hpp"
#include "prx/libSceAgcDriver/Unified/include/RecordLoop.hpp"
#include "prx/libSceAgcDriver/Unified/include/ConsumePublishes.hpp"
#include "prx/libSceAgcDriver/Unified/include/CpuCacheProfile.hpp"
#include "prx/libSceAgcDriver/Unified/include/CommandEncoder.hpp"
#include "prx/libSceAgcDriver/Unified/include/DrawPacks.hpp"
#include "prx/libSceAgcDriver/Unified/include/DrawRecorder.hpp"
#include "prx/libSceAgcDriver/Unified/include/Downgrades.hpp"
#include "prx/libSceAgcDriver/Unified/include/FrameTimeline.hpp"
#include "prx/libSceAgcDriver/Unified/include/GdsMemory.hpp"
#include "prx/libSceAgcDriver/Unified/include/Intake.hpp"
#include "prx/libSceAgcDriver/Unified/include/Events.hpp"
#include "prx/libSceAgcDriver/Unified/include/LabelTable.hpp"
#include "prx/libSceAgcDriver/Unified/include/MemoryCore.hpp"
#include "prx/libSceAgcDriver/Unified/include/PendingRanges.hpp"
#include "prx/libSceAgcDriver/Unified/include/RecordAhead.hpp"
#include "prx/libSceAgcDriver/Unified/include/RecordQueue.hpp"
#include "prx/libSceAgcDriver/Unified/include/ResidencyService.hpp"
#include "prx/libSceAgcDriver/Unified/include/Releases.hpp"
#include "prx/libSceAgcDriver/Unified/include/Resolve.hpp"
#include "prx/libSceAgcDriver/Unified/include/RouteDefaults.hpp"
#include "prx/libSceAgcDriver/Unified/include/RouteMemory.hpp"
#include "prx/libSceAgcDriver/Unified/include/ReadbackAhead.hpp"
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
#include <deque>
#include <list>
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

constexpr auto WaitReport = std::chrono::seconds(5);
constexpr auto WaitSubmitInterval = std::chrono::microseconds(8000);

constexpr auto UrgentLabelDeadline = std::chrono::microseconds(250);
constexpr auto UrgentPassDeadline = std::chrono::microseconds(2000);

enum class SubmitCause : std::uint32_t { Interrupt, Label, Full, Asked, Parked, Idle, Settled, Store, Counters, Count };
constexpr std::array<const char*, static_cast<std::size_t>(SubmitCause::Count)> SubmitCauseNames{"interrupt", "label", "full", "asked for", "every queue waits", "idle", "settled", "store", "occlusion counters"};

constexpr auto RecorderLabelDeadline = std::chrono::microseconds(3000);
constexpr auto PassLabelDeadline = std::chrono::microseconds(8000);

constexpr auto IdleSubmitDelay = std::chrono::microseconds(1500);
constexpr auto IdleCardSubmitDelay = std::chrono::microseconds(250);

std::chrono::microseconds idleSubmitDelay(const Graphics::Recorder* recorder) {
    const bool cardIdle = recorder != nullptr && recorder->HasTimeline() && !Graphics::Recorder::HasUnfinishedInFlight();
    return cardIdle && Graphics::Recorder::PendingLabelSince().has_value() ? IdleCardSubmitDelay : IdleSubmitDelay;
}

std::atomic<std::int64_t>& sharedLastSubmitTicks() {
    static std::atomic<std::int64_t> ticks{0};
    return ticks;
}

void noteSharedSubmit(TickClock::time_point at) {
    sharedLastSubmitTicks().store(at.time_since_epoch().count(), std::memory_order_relaxed);
}

TickClock::time_point loadSharedSubmit() {
    return TickClock::time_point(TickClock::duration(sharedLastSubmitTicks().load(std::memory_order_relaxed)));
}

struct Totals {
    std::atomic<std::uint64_t> draws{0};
    std::atomic<std::uint64_t> dispatches{0};
    std::atomic<std::uint64_t> refused{0};
    std::atomic<std::uint64_t> labels{0};
    std::atomic<std::uint64_t> labelsAtOnce{0};
    std::atomic<std::uint64_t> interrupts{0};
    std::atomic<std::uint64_t> interruptsTimed{0};
    std::atomic<std::uint64_t> interruptsJoined{0};
    std::atomic<std::uint64_t> timestamps{0};
    std::atomic<std::uint64_t> landings{0};
    std::atomic<std::uint64_t> landedPieces{0};
    std::atomic<std::uint64_t> landedInParts{0};
    std::atomic<std::uint64_t> interruptToDoneNanoseconds{0};
    std::atomic<std::uint64_t> interruptDoneToDeliveredNanoseconds{0};
    std::atomic<std::uint64_t> waits{0};
    std::atomic<std::uint64_t> waitsFromTable{0};
    std::atomic<std::uint64_t> waitsFromGuest{0};
    std::atomic<std::uint64_t> waitsFromOwnStores{0};
    std::atomic<std::uint64_t> waitsHandedOver{0};
    std::atomic<std::uint64_t> waitsHeldBack{0};
    std::atomic<std::uint64_t> waitsReachedLate{0};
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
    std::atomic<std::uint64_t> countersSent{0};
    std::atomic<std::uint64_t> seals{0};
    std::atomic<std::uint64_t> constantRamDumps{0};
    std::atomic<std::uint64_t> refreshedSegments{0};
    std::atomic<std::uint64_t> flipsReleased{0};
    std::atomic<std::uint64_t> copiedBytes{0};
    std::atomic<std::uint64_t> copiesOnGpu{0};
    std::atomic<std::uint64_t> copiesFromMirror{0};
    std::atomic<std::uint64_t> copiesTooLarge{0};
    std::atomic<std::uint64_t> copiesBesideLabels{0};
    std::atomic<std::uint64_t> copiesUnplaced{0};
    std::atomic<std::uint64_t> copiesBesideImages{0};
    std::atomic<std::uint64_t> submitsDeferred{0};
    std::atomic<std::uint64_t> keptSubmits{0};
    std::array<std::array<std::atomic<std::uint64_t>, 2>, static_cast<std::size_t>(SubmitCause::Count)> submitCauses{};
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

void noteLabelLanded(std::uint64_t address) {
    FrameTimeline::Trace(FrameTimeline::Event::LabelStored, address);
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

}

}

#endif
