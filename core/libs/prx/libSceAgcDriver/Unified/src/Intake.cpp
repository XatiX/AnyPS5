#include "prx/libSceAgcDriver/Unified/include/ConsumeTickets.hpp"
#include "prx/libSceAgcDriver/Unified/include/Intake.hpp"
#include "prx/libSceAgcDriver/Unified/include/TableUpdates.hpp"
#include "prx/libSceAgcDriver/Unified/include/FrameTimeline.hpp"
#include "prx/libSceAgcDriver/Unified/include/Reports.hpp"
#include "prx/libSceAgcDriver/Unified/include/RouteMemory.hpp"
#include "prx/libSceAgcDriver/Unified/include/RouteDefaults.hpp"
#include "prx/libSceAgcDriver/Unified/include/Downgrades.hpp"
#include "prx/libSceAgcDriver/Unified/include/FaultSites.hpp"
#include "prx/libSceAgcDriver/Unified/include/Front.hpp"
#include "prx/libSceAgcDriver/Unified/include/MemoryCore.hpp"
#include "prx/libSceAgcDriver/Unified/include/MirrorHost.hpp"
#include "prx/libSceAgcDriver/Unified/include/ResidencyService.hpp"
#include "prx/libSceAgcDriver/Unified/include/Events.hpp"
#include "prx/libSceAgcDriver/Unified/include/ProofVerdict.hpp"
#include "prx/libc/include/GuestAllocations.hpp"
#include "prx/libc/include/GuestArena.hpp"
#include "prx/libSceAgcDriver/Execution/include/GuestMemory.hpp"
#include "prx/libSceAgcDriver/Unified/include/RecordVerify.hpp"
#include "prx/libSceAgcDriver/Unified/include/DrawRecorder.hpp"
#include "prx/libSceAgcDriver/Unified/include/RecordDraw.hpp"
#include "prx/libSceAgcDriver/Unified/include/RecordQueue.hpp"
#include "prx/libSceAgcDriver/Unified/include/Resolve.hpp"
#include "prx/libSceAgcDriver/Unified/include/UploadClash.hpp"
#include "prx/libSceAgcDriver/Unified/include/DepthRecords.hpp"
#include "prx/libSceAgcDriver/Unified/include/Images.hpp"
#include "prx/libSceAgcDriver/Unified/include/MetadataWatch.hpp"
#include "prx/libSceAgcDriver/Unified/include/StreamMemory.hpp"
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
    if (Record::VerifyActive()) Record::SharedVerifier().NoteDecoded(operation, state);
    if (Record::DrawActive() && !Loop::OwnsLoop()) Record::SharedHandoff().Offer(operation, state);
    if (Resolve::Active()) Resolve::Consume(operation, state);
}

bool recording() {
    return Record::VerifyActive() || Record::DrawActive() || Resolve::Active();
}

ConsumeTickets& consumeTickets() {
    static ConsumeTickets tickets;
    return tickets;
}

bool recordsDeviceWork(const DriverDetail::Submission& submission) {
    static const bool always = std::getenv("APS5_RECODE_CONSUME_EVERY_SUBMISSION") != nullptr;
    if (always || !submission.flips.empty()) return true;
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
    const bool needsSnapshots = Record::VerifyActive() || (Record::DrawActive() && !Loop::OwnsLoop());
    static Front& shared = *new Front(recording() ? Front::Consumer(consumeDecoded) : Front::Consumer(), std::getenv("APS5_RECODE_RESOLVE") != nullptr || RouteMemory::DrawScope() || recording(), RouteMemory::DrawScope() ? UseSink(RouteMemory::RegisterUses) : UseSink(), needsSnapshots);
    return shared;
}

bool Active() {
    static const bool active = std::getenv("APS5_RECODE_SHADOW") != nullptr;
    return active;
}

bool Takes() {
    static const bool teeing = Active() || RouteMemory::Active() || recording();
    return teeing;
}

std::shared_ptr<QueueState> RecordedState(const DriverDetail::Submission& submission, std::size_t packetOffset) {
    if (!Record::DrawActive()) return nullptr;
    return Record::SharedHandoff().Take(submission.queue, submission.serial, packetOffset, std::chrono::milliseconds(100));
}

void AttachDevice(const std::shared_ptr<VulkanDevice>& device) {
    Resolve::Attach(device);
    Mirror::Attach(device);
}

void NoteDriverDraw(const QueueState& queue, const DriverDetail::Submission& submission, std::size_t packetOffset) {
    if (!Record::VerifyActive()) return;
    Record::SharedVerifier().NoteDriverDraw(queue, submission.queue, submission.serial, packetOffset);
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
    const bool decoding = Active() || RouteMemory::DrawScope() || recording();
    if (submission.suspend && decoding) Lanes().NoteSuspend();
    if (submission.suspend || submission.commands.empty()) return;
    FrameTimeline::NoteSubmission(!submission.flips.empty());
    FrameTimeline::NoteSubmitted(submission.serial);
    if (RouteMemory::Active()) MemoryCore::Get().NoteSubmissionEpoch(submission.serial);
    if (RouteMemory::Active() && !recordsDeviceWork(submission)) {
        RouteMemory::Counts().consumesSkipped.fetch_add(1, std::memory_order_relaxed);
        MemoryCore::Get().BumpStateEpoch();
    } else if (RouteMemory::Active()) {
        static const bool onLane = [] {
            const char* value = RouteValue("APS5_RECODE_CONSUME_ON_LANE");
            return value == nullptr || value[0] != '0';
        }();
        if (decoding && onLane) {
            static const bool hooked = [] {
                Lanes().SetPrepare([](std::uint64_t ticket, bool frameEnd) {
                    if (!consumeTickets().Cover(ticket, [] { RouteMemory::ConsumeNow(); })) RouteMemory::Counts().consumesCovered.fetch_add(1, std::memory_order_relaxed);
                    MemoryCore::Get().BumpStateEpoch();
                    if (frameEnd) RouteMemory::AdvanceFrame();
                    StreamMemory::NoteSubmission();
                });
                return true;
            }();
            static_cast<void>(hooked);
            MemoryCore::Get().BumpStateEpoch();
            const bool hasFlips = !submission.flips.empty();
            if (Loop::OwnsLoop()) Loop::QueueFor(submission.queue).Expect(submission.serial);
            auto taken = take();
            TableUpdates::NotePushed(taken);
            Lanes().Push(std::move(taken), consumeTickets().Take(), hasFlips);
            Reports::Report();
            return;
        }
        const auto consumeStarted = FrameTimeline::Now();
        MemoryCore::Get().BumpStateEpoch();
        RouteMemory::ConsumeNow();
        MemoryCore::Get().BumpStateEpoch();
        FrameTimeline::NoteConsume(consumeStarted);
        if (!submission.flips.empty()) RouteMemory::AdvanceFrame();
        StreamMemory::NoteSubmission();
    }
    if (decoding && Loop::OwnsLoop()) Loop::QueueFor(submission.queue).Expect(submission.serial);
    if (decoding) {
        auto taken = take();
        TableUpdates::NotePushed(taken);
        Lanes().Push(std::move(taken));
    }
    Reports::Report();
}

void Submit(const DriverDetail::Submission& submission) {
    submitWith(submission, [&] { return Copy(submission); });
}

void Submit(DriverDetail::Submission&& submission) {
    submitWith(submission, [&] { return moveSubmission(std::move(submission)); });
}

}
