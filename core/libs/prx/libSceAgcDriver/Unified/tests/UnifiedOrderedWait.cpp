#include "prx/libSceAgcDriver/Execution/include/Driver/Driver.hpp"
#include "prx/libSceAgcDriver/Execution/include/VideoOutput.hpp"
#include "prx/libSceAgcDriver/Unified/include/Decoder.hpp"
#include "prx/libSceAgcDriver/Unified/include/Intake.hpp"
#include "prx/libSceVideoOut/include/BufferReuseTracker.hpp"
#include "prx/libSceAgcDriver/Execution/include/GuestMemory.hpp"
#include "prx/libSceAgcDriver/Unified/include/RecordLoop.hpp"
#include "prx/libSceAgcDriver/Unified/include/RecordQueue.hpp"
#include <atomic>
#include <chrono>
#include <future>
#include <string_view>
#include <thread>
#include <cstdint>
#include <cstdio>
#include <exception>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <vector>

static_assert(ANYPS5_UNIFIED == 1);

namespace AgcDriver::DriverDetail {

struct DriverTestAccess {
    static Submission Scan(const std::vector<std::uint32_t>& words, std::uint64_t serial) {
        auto& driver = Driver::Get();
        Submission submission{};
        submission.queue = 0;
        submission.serial = serial;
        Driver::copyCommands(submission, words.data(), words.size());
        Driver::validate(submission, words.data(), false);
        Driver::readRegisterLists(submission);
        if (submission.commands != words) throw std::runtime_error("packet copy changed the scan input");
        std::lock_guard lock(driver.mutex);
        driver.rethrowFailure();
        driver.checkStopping();
        driver.reserveOutputs(submission, false);
        return submission;
    }

    static bool Idle() {
        auto& driver = Driver::Get();
        std::lock_guard lock(driver.mutex);
        return driver.accepted == 0 && driver.workers.empty() && !driver.device;
    }
};

}

namespace {

using namespace AgcDriver;
using namespace AgcDriver::Unified;
using DriverDetail::Driver;
using DriverDetail::DriverTestAccess;
using Words = std::vector<std::uint32_t>;

constexpr FlipInfo Target{7, 2, 1, 0};
constexpr std::uint32_t Index = Target.index;
const Words Ordinary{FlipPacketHeader, Target.handle, Index, Target.mode, 0, 0};

void check(bool condition, const char* message) {
    if (!condition) throw std::runtime_error(message);
}

struct Request final : IFlipRequest {
    explicit Request(BufferReuseTracker& tracker) : tracker(tracker), ticket(tracker.Reserve()) {}
    std::uint64_t ReuseTicket() const noexcept override { return ticket; }
    void GpuReady(const std::shared_ptr<FrameTiming>&) override { throw std::runtime_error("unexpected ready callback"); }
    void Fail(std::exception_ptr) noexcept override { failed = true; }
    void Retire() {
        check(!retired, "duplicate retirement");
        tracker.Complete(ticket);
        retired = true;
    }

    BufferReuseTracker& tracker;
    const std::uint64_t ticket;
    bool retired = false;
    bool failed = false;
};

struct Output;

struct Snapshot final : IRenderingWait {
    explicit Snapshot(Output& output);
    std::optional<bool> Poll() override;
    void Wait() override { throw std::runtime_error("polled wait started a blocking helper"); }

    Output& output;
    const std::uint64_t through;
    std::promise<std::thread::id> pending;
    bool notified = false;
};

struct Output final : IVideoOutput {
    std::shared_ptr<IFlipRequest> Reserve(const FlipInfo& info) override {
        check(info.handle == Target.handle && info.index == Target.index, "wrong target");
        requests.push_back(std::make_shared<Request>(tracker));
        return requests.back();
    }
    std::shared_ptr<IRenderingWait> CaptureRenderingWait(std::uint32_t index) override {
        check(index == Index, "wrong index");
        snapshots.push_back(std::make_shared<Snapshot>(*this));
        return snapshots.back();
    }
    void Fail(std::exception_ptr) noexcept override { failed = true; }

    std::mutex mutex;
    BufferReuseTracker tracker;
    std::vector<std::shared_ptr<Request>> requests;
    std::vector<std::shared_ptr<Snapshot>> snapshots;
    std::atomic<bool> failed{false};
};

Snapshot::Snapshot(Output& output) : output(output), through(output.tracker.Capture()) {}

std::optional<bool> Snapshot::Poll() {
    std::lock_guard lock(output.mutex);
    const bool ready = output.tracker.IsComplete(through, unsubmitted);
    if (!ready && !notified) {
        notified = true;
        pending.set_value(std::this_thread::get_id());
    }
    return ready;
}

const Words Wait{RenderingWaitPacketHeader, Target.handle, Index, 0};

Words release(std::uint64_t& label, std::uint32_t token) {
    const auto address = reinterpret_cast<std::uintptr_t>(&label);
    return {0xc0064900u, 0x06200504u, 0x42010000u, static_cast<std::uint32_t>(address), static_cast<std::uint32_t>(address >> 32u), 1, 0, token};
}

void boundary(Output& output) {
    auto& driver = Driver::Get();
    alignas(8) std::uint64_t label = 0;
    const auto future = driver.ReserveEopFlip(Target);
    const auto prior = driver.ReserveEopFlip(Target);
    check(future && prior && future != prior, "missing reservations");
    const auto first = DriverTestAccess::Scan(Wait, 1);
    check(first.renderingWaits.at(0)->Poll() == true, "a future submission blocked reuse");
    Words words = release(label, prior);
    words.insert(words.end(), Wait.begin(), Wait.end());
    const auto later = release(label, future);
    words.insert(words.end(), later.begin(), later.end());
    words.insert(words.end(), Wait.begin(), Wait.end());
    const auto scan = DriverTestAccess::Scan(words, 2);
    check(driver.PendingEopFlipTokens().empty() && output.requests.size() == 2, "incorrect token consumption");
    const auto& a = output.requests[0];
    const auto& b = output.requests[1];
    check(scan.flips.at(0) == b && scan.flips.at(12) == a, "release order changed");
    const auto middle = scan.renderingWaits.at(8);
    const auto end = scan.renderingWaits.at(20);
    check(middle->Poll() == false && end->Poll() == false, "lost an earlier release");
    b->Retire();
    check(middle->Poll() == true, "a later release on this queue blocked progress");
    check(end->Poll() == false, "excluded an already submitted release");
    a->Retire();
    check(end->Poll() == true && label == 0, "incorrect final fence");
    std::puts("Reservation order reversed, only earlier releases held the wait");
}

struct Trace final : Sink {
    void Emit(const Operation& operation) override { operations.push_back(operation); }
    void MakeRoom() override { throw std::runtime_error("unexpected snapshot pressure"); }
    std::vector<Operation> operations;
};

struct Surface {
    std::atomic<unsigned> pixel{1};
    std::atomic<unsigned> writes{0};
    std::thread::id presenter;
    unsigned sampled = 0;
    bool locked = false;
};

void visibility(const std::shared_ptr<Output>& output) {
    using namespace std::chrono_literals;
    const auto earlier = DriverTestAccess::Scan(Ordinary, 1);
    Words words = Wait;
    words.insert(words.end(), Ordinary.begin(), Ordinary.end());
    const auto submission = Intake::Copy(DriverTestAccess::Scan(words, 2));
    check(output->requests.size() == 2 && earlier.flips.at(0) == output->requests[0], "ordinary flip lost");
    DecodeState state(0);
    Trace trace;
    DecodeSubmission(*submission, state, trace);
    check(trace.operations.size() == 2 && trace.operations[1].kind == OpKind::Flip && trace.operations[1].packetOffset == 4, "trailing flip lost");
    check(trace.operations[0].kind == OpKind::RenderingWait && state.Counts().waits == 1, "captured wait decoded as no-op");
    auto pending = output->snapshots.at(0)->pending.get_future();
    auto surface = std::make_shared<Surface>();
    Loop::HandFlip(0, 2, 4, [surface, output] {
        surface->pixel.store(2);
        ++surface->writes;
    });
    for (const auto& op : trace.operations) {
        Loop::Item item{};
        item.operation = op;
        item.submission = submission;
        Loop::QueueFor(0).Push(std::move(item));
    }
    Loop::Ensure(0);
    check(pending.wait_for(5s) == std::future_status::ready, "wait never parked");
    GuestMemory::RunGpuSection(GuestMemory::GpuLockSite::Present, [](void* data) {
        auto& image = *static_cast<Surface*>(data);
        image.presenter = std::this_thread::get_id();
        image.locked = GuestMemory::GpuMutex().HeldByThisThread();
        image.sampled = image.pixel.load();
    }, surface.get());
    check(surface->presenter != std::this_thread::get_id() && surface->presenter == pending.get() && surface->locked, "presentation did not run on the parked record thread");
    check(surface->sampled == 1 && !surface->writes && !Loop::Passed(0, 2, 0), "reuse passed the pending ticket");
    {
        std::lock_guard lock(output->mutex);
        output->requests[0]->Retire();
    }
    check(Loop::WaitPassed(0, 2, 4, 5s), "record loop stalled after earlier release");
    check(surface->pixel == 2 && surface->writes == 1, "later write missing or duplicated");
    check(!output->tracker.IsComplete(output->tracker.Capture()), "later reservation did not stay pending");
    output->requests[1]->Retire();
    std::puts("Presenter saw original pixel, one later write followed retirement");
}

}

int main(int argc, char** argv) {
    try {
        auto& driver = Driver::Get();
        check(argc == 2 && DriverTestAccess::Idle(), "invalid test setup");
        auto output = std::make_shared<Output>();
        driver.RegisterVideoOutput(Target.handle, output);
        if (std::string_view(argv[1]) == "boundary") boundary(*output);
        else if (std::string_view(argv[1]) == "visibility") visibility(output);
        else throw std::runtime_error("unknown case");
        driver.UnregisterVideoOutput(Target.handle, output);
        driver.CheckFailure();
        check(!output->failed && DriverTestAccess::Idle(), "output failed or device started");
        return 0;
    } catch (const std::exception& error) {
        std::fprintf(stderr, "FAIL: %s\n", error.what());
        return 1;
    }
}
