#include "prx/libSceAgcDriver/Unified/include/ConsumeTickets.hpp"
#include "prx/libSceAgcDriver/Unified/include/CpuCacheProfile.hpp"
#include "prx/libSceAgcDriver/Unified/include/Intake.hpp"
#include "prx/libSceAgcDriver/Unified/include/TableUpdates.hpp"
#include "prx/libSceAgcDriver/Unified/include/FrameTimeline.hpp"
#include "prx/libSceAgcDriver/Unified/include/Reports.hpp"
#include "prx/libSceAgcDriver/Unified/include/RouteMemory.hpp"
#include "prx/libSceAgcDriver/Unified/include/RouteDefaults.hpp"
#include "prx/libSceAgcDriver/Unified/include/Downgrades.hpp"
#include "prx/libSceAgcDriver/Unified/include/FaultSites.hpp"
#include "prx/libSceAgcDriver/Unified/include/Front.hpp"
#include "prx/libSceAgcDriver/Unified/include/LabelTable.hpp"
#include "prx/libSceAgcDriver/Unified/include/MemoryCore.hpp"
#include "prx/libSceAgcDriver/Unified/include/MirrorHost.hpp"
#include "prx/libSceAgcDriver/Unified/include/ResidencyService.hpp"
#include "prx/libSceAgcDriver/Unified/include/Events.hpp"
#include "prx/libc/include/GuestAllocations.hpp"
#include "prx/libc/include/GuestArena.hpp"
#include "prx/libSceAgcDriver/Execution/include/GuestMemory.hpp"
#include "prx/libSceAgcDriver/Execution/include/HostStall.hpp"
#include "prx/libSceAgcDriver/Execution/include/Driver/Queues/WorkerAffinity.hpp"
#include "prx/libSceAgcDriver/Unified/include/DrawRecorder.hpp"
#include "prx/libSceAgcDriver/Unified/include/RecordQueue.hpp"
#include "prx/libSceAgcDriver/Unified/include/Resolve.hpp"
#include "prx/libSceAgcDriver/Unified/include/DepthRecords.hpp"
#include "prx/libSceAgcDriver/Unified/include/Images.hpp"
#include <atomic>
#include "prx/libSceAgcDriver/Execution/include/PerformanceOverlay.hpp"
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <map>
#include <set>
#include <algorithm>
#include <unordered_map>
#include <vector>
#include <span>
#include <utility>
#include <string>
#include <string_view>
#include <array>

namespace AgcDriver::Unified::Intake {

namespace {

void consumeDecoded(const Operation& operation, const DecodeState& state) {
    if (operation.kind == OpKind::Flip) FrameTimeline::Note(FrameTimeline::Point::LaneFlip);
    Resolve::Consume(operation, state);
}

ConsumeTickets& consumeTickets() {
    static ConsumeTickets tickets;
    return tickets;
}

bool collectsBeside() {
    static const bool beside = [] {
        const char* const value = std::getenv("APS5_RECODE_CONSUME_AHEAD");
        return value == nullptr || std::string_view(value) != "0";
    }();
    return beside;
}

void collectMemory(bool beside) {
    const auto started = FrameTimeline::Tracing() ? FrameTimeline::SteadyNow() : std::int64_t{0};
    RouteMemory::ConsumeInSlices();
    if (beside) RouteMemory::Counts().consumesAhead.fetch_add(1, std::memory_order_relaxed);
    if (started != 0) FrameTimeline::Trace(FrameTimeline::Event::Consumed, static_cast<std::uint64_t>(FrameTimeline::SteadyNow() - started), beside ? 1u : 0u);
}

void endFrames(std::size_t frames) {
    MemoryCore::Get().BumpStateEpoch();
    for (; frames != 0u; --frames) RouteMemory::AdvanceFrame();
}

void coverTicket(std::uint64_t ticket, bool beside) {
    if (consumeTickets().Cover(ticket, [&] { collectMemory(beside); }, endFrames)) {
        Resolve::NoteMemoryCollected(consumeTickets().Covered());
        Loop::NoteMemoryCollected();
    } else {
        RouteMemory::Counts().consumesCovered.fetch_add(1, std::memory_order_relaxed);
    }
}

ConsumeAhead& consumeHelper() {
    static auto& helper = *new ConsumeAhead([](std::uint64_t ticket) { coverTicket(ticket, true); }, [] {
        AgcDriver::DriverDetail::NameDriverThread("rc consume");
        CpuCacheProfile::PinBackgroundThread("rc consume");
        HostStall::MarkGuestBlockingThread();
    });
    return helper;
}

std::atomic<std::uint64_t>& newestTicketEpoch() {
    static std::atomic<std::uint64_t> newest{0};
    return newest;
}

std::uint64_t takeTicket(bool endsFrame) {
    const auto epoch = MemoryCore::Get().BusyCheckEpoch();
    const auto ticket = consumeTickets().Take(endsFrame);
    auto& newest = newestTicketEpoch();
    for (auto held = newest.load(std::memory_order_relaxed); held < epoch && !newest.compare_exchange_weak(held, epoch, std::memory_order_release, std::memory_order_relaxed);) {
    }
    return ticket;
}

bool recordsDeviceWork(const DriverDetail::Submission& submission) {
    if (!submission.flips.empty()) return true;
    const auto& commands = submission.commands;
    for (std::size_t cursor = 0; cursor < commands.size();) {
        const auto header = commands[cursor];
        if (Pm4::FillerPacket(header)) {
            ++cursor;
            continue;
        }
        const auto count = Pm4::PacketWords(header);
        if (count > commands.size() - cursor) return true;
        if ((header >> 30u) == 3u) {
            const auto opcode = (header >> 8u) & 0xffu;
            if (Pm4::DrawOpcode(opcode) || opcode == 0x15u || opcode == 0x16u || opcode == 0x40u || opcode == 0x50u || opcode == 0x83u || opcode == 0x46u) return true;
        }
        cursor += count;
    }
    return false;
}

}

Front& Lanes() {
    static Front& shared = *new Front(Front::Consumer(consumeDecoded), true, UseSink(RouteMemory::RegisterUses), false);
    return shared;
}

bool Takes() {
    return RouteOn();
}

bool MemoryCollected(std::uint64_t ticket) {
    return consumeTickets().Covered() >= ticket;
}

void AwaitMemory(std::uint64_t ticket) {
    consumeTickets().Await(ticket);
}

bool CollectedFor(std::uint64_t epoch) {
    if (MemoryCore::Get().CollectedEpoch() >= epoch) return true;
    if (!collectsBeside()) RouteMemory::ConsumeNow();
    else if (newestTicketEpoch().load(std::memory_order_acquire) < epoch) consumeHelper().Want(takeTicket(false));
    return MemoryCore::Get().CollectedEpoch() >= epoch;
}

void AttachDevice(const std::shared_ptr<VulkanDevice>& device) {
    Resolve::Attach(device);
    Mirror::Attach(device);
}

std::shared_ptr<DriverDetail::Submission> Copy(const DriverDetail::Submission& submission) {
    auto copy = std::make_shared<DriverDetail::Submission>();
    copy->serial = submission.serial;
    copy->queue = submission.queue;
    copy->commands = submission.commands;
    copy->conditionalEnds = submission.conditionalEnds;
    copy->registerLists = submission.registerLists;
    copy->shaders = submission.shaders;
    copy->flipHandles = submission.flipHandles;
    for (const auto& [cursor, request] : submission.flips) copy->flips.emplace(cursor, nullptr);
    for (const auto& [cursor, wait] : submission.renderingWaits) copy->renderingWaits.emplace(cursor, wait);
    return copy;
}

static std::shared_ptr<DriverDetail::Submission> moveSubmission(DriverDetail::Submission&& submission) {
    auto moved = std::make_shared<DriverDetail::Submission>();
    moved->serial = submission.serial;
    moved->queue = submission.queue;
    moved->commands = std::move(submission.commands);
    moved->conditionalEnds = std::move(submission.conditionalEnds);
    moved->registerLists = std::move(submission.registerLists);
    moved->shaders = std::move(submission.shaders);
    moved->flipHandles = std::move(submission.flipHandles);
    for (const auto& [cursor, request] : submission.flips) moved->flips.emplace(cursor, nullptr);
    moved->renderingWaits = std::move(submission.renderingWaits);
    return moved;
}

template <typename Take>
static void submitWith(const DriverDetail::Submission& submission, Take&& take) {
    const FrameTimeline::SubmitCost submitCost;
    if (submission.suspend) Lanes().NoteSuspend();
    if (submission.suspend || submission.commands.empty()) return;
    FrameTimeline::NoteSubmission(!submission.flips.empty());
    FrameTimeline::NoteSubmitted(submission.serial);
    FrameTimeline::Trace(FrameTimeline::Event::Submitted, submission.serial, submission.queue | (submission.flips.empty() ? 0u : 0x10000u));
    MemoryCore::Get().NoteSubmissionEpoch(submission.serial);
    Labels::Table().NoteSubmitted(submission.serial);
    if (!recordsDeviceWork(submission)) {
        RouteMemory::Counts().consumesSkipped.fetch_add(1, std::memory_order_relaxed);
        MemoryCore::Get().BumpStateEpoch();
    } else {
        static const bool hooked = [] {
            Lanes().SetPrepare([](std::uint64_t ticket) -> std::uint64_t {
                if (collectsBeside()) return MemoryCollected(ticket) ? 0u : ticket;
                coverTicket(ticket, false);
                return 0u;
            });
            return true;
        }();
        static_cast<void>(hooked);
        MemoryCore::Get().BumpStateEpoch();
        const bool hasFlips = !submission.flips.empty();
        Loop::QueueFor(submission.queue).Expect(submission.serial);
        auto taken = take();
        TableUpdates::NotePushed(taken);
        const auto ticket = takeTicket(hasFlips);
        if (collectsBeside()) consumeHelper().Want(ticket);
        Lanes().Push(std::move(taken), ticket);
        Reports::Report();
        return;
    }
    Loop::QueueFor(submission.queue).Expect(submission.serial);
    auto taken = take();
    TableUpdates::NotePushed(taken);
    Lanes().Push(std::move(taken));
    Reports::Report();
}

void Submit(const DriverDetail::Submission& submission) {
    submitWith(submission, [&] { return Copy(submission); });
}

void Submit(DriverDetail::Submission&& submission) {
    submitWith(submission, [&] { return moveSubmission(std::move(submission)); });
}

}
