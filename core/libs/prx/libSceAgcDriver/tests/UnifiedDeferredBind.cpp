#include "UnifiedSparseMock.hpp"
#include "prx/libSceAgcDriver/Unified/include/RecordQueue.hpp"
#include "prx/libSceAgcDriver/Graphics/include/Recorder.hpp"
#include "prx/libSceAgcDriver/Graphics/include/Resources.hpp"
#include "prx/libSceAgcDriver/Execution/include/GuestMemory.hpp"
#include <future>
#include <thread>
#include <cstdlib>
#include <string>

namespace {

struct Observation {
    std::size_t recorded;
    bool pending, queued, translated, failed;
    unsigned creates, attempts, waits, copies, ordered, exact, reports;
};

int synchronous(std::string_view mode) {
    auto context = mockContext();
    Graphics::SetDeviceLostHook([] { ++probe.reports; });
    VulkanResidency device(context);
    const auto buffer = device.CreateBuffer(ChunkBytes);
    require(buffer && device.CreatePool(0), "allocation failed");
    probe.offset = 0;
    const std::array add{ChunkBind{0, {}, true}};
    const std::array remove{ChunkBind{0, {}, false}};
    device.SetBatched(true);
    require(device.Bind(buffer->handle, add) && device.Queued(), "positive bind missing");
    if (mode == "prerequisite") {
        probe.bindResult = VK_ERROR_OUT_OF_DEVICE_MEMORY;
        const bool released = device.Bind(buffer->handle, remove);
        require(!released && device.Queued() && probe.attempts == 1 && !probe.unbinds, "unbind bypassed rejection");
        probe.bindResult = VK_SUCCESS;
        require(device.Bind(buffer->handle, remove) && probe.attempts == 2 && probe.waits == 1 &&
                probe.unbinds == 1 && !device.Queued(), "prerequisite retry failed");
    } else if (mode == "uncertain") {
        probe.fenceResult = VK_ERROR_OUT_OF_HOST_MEMORY;
        require(!device.Bind(buffer->handle, remove) && !probe.destroyed && probe.fenceWaits == 2,
                "unconfirmed fence destroyed");
        probe.fenceResult = VK_SUCCESS;
        require(!device.Bind(buffer->handle, remove) && probe.unbinds == 1, "unconfirmed unbind replayed");
        device.DestroyPool(0);
        device.DestroyBuffer(buffer->handle);
        require(!probe.memory.empty() && probe.buffers.contains(probe.target), "unconfirmed work lost storage");
        Graphics::SetDeviceLostHook({});
        return 0;
    } else {
        probe.transientFence = mode == "fence";
        if (!probe.transientFence) probe.fenceResult = VK_ERROR_DEVICE_LOST;
        const bool released = device.Bind(buffer->handle, remove);
        if (probe.transientFence) {
            require(released && probe.fenceWaits == 2 && probe.destroyed == 1, "accepted fence did not complete exactly once");
        } else {
            require(!released && probe.reports == 1 && !device.Bind(buffer->handle, remove) &&
                    probe.fenceWaits == 1, "lost fence retried or unreported");
        }
        require(probe.attempts == 1 && probe.unbinds == 1, "accepted bind replayed");
    }
    device.DestroyBuffer(buffer->handle);
    Graphics::SetDeviceLostHook({});
    return 0;
}

template<class Service>
std::optional<std::size_t> requiredRecord(Service& service, VkCommandBuffer commands, std::vector<std::shared_ptr<void>>& kept) {
    if constexpr (requires { service.Record(commands, kept, true); }) return service.Record(commands, kept, true);
    else return service.Record(commands, kept);
}

void checkTerminal() {
    static std::promise<bool> completion;
    auto ready = completion.get_future();
    Loop::SetCompletionHook([](void*, std::uint64_t serial, auto... error) {
        completion.set_value(serial == 42 && (false || ... || static_cast<bool>(error)));
    }, nullptr);
    Loop::Item item{};
    item.operation.kind = OpKind::SubmissionEnd;
    item.operation.submission = 42;
    item.operation.packetOffset = 4;
    Loop::QueueFor(0).Push(std::move(item));
    Loop::Ensure(0);
    require(ready.wait_for(std::chrono::seconds(5)) == std::future_status::ready, "missing terminal result");
    require(ready.get() && !Loop::Passed(0, 42, 4), "terminal bind failure retired as success");
}

void checkOpen(Graphics::Recorder& recorder) {
    using namespace std::chrono_literals;
    static std::promise<bool> notification;
    static std::atomic<unsigned> reports{0};
    auto delivered = notification.get_future();
    Loop::SetCompletionHook([](void*, std::uint64_t, auto... error) {
        if (++reports == 1) notification.set_value((false || ... || static_cast<bool>(error)) && !Loop::RecordMutex().HeldByThisThread());
    }, nullptr);
    Loop::Ensure(0);
    const bool idleFailure = delivered.wait_for(2s) == std::future_status::ready;
    Loop::RequestSubmit(1);
    Loop::Item item{};
    item.operation.kind = OpKind::SubmissionEnd;
    item.operation.submission = 71;
    item.operation.packetOffset = 4;
    Loop::QueueFor(0).Push(std::move(item));
    const bool notified = delivered.wait_for(2s) == std::future_status::ready && delivered.get();
    const bool passed = Loop::WaitPassed(0, 71, 4, 100ms);
    bool refused = false;
    std::lock_guard lock(AgcDriver::GuestMemory::GpuMutex());
    require(recorder.Recording(), "recorder was not open");
    try {
        recorder.Submit();
    } catch (const std::exception& error) {
        refused = std::string_view(error.what()).find("sparse residency") != std::string_view::npos;
    }
    std::printf("idle_failure=%d notified=%d passed=%d refused=%d submits=%u\n", idleFailure, notified, passed, refused, probe.graphics);
    require(idleFailure && notified && !passed && refused && reports == 1 && !probe.graphics, "terminal worker accepted later work");
}

int run(std::string_view mode) {
    if (mode == "prerequisite" || mode == "fence" || mode == "fence_lost" || mode == "uncertain") return synchronous(mode);
    const bool idle = mode == "idle", success = mode == "success", create = mode == "create";
    const bool reject = mode == "reject", wait = mode == "wait" || mode == "wait_lost";
    const bool lost = mode == "lost" || mode == "wait_lost";
    const bool open = mode == "open_idle" || mode == "open_request";
    const bool terminal = open || mode == "terminal", recover = mode == "recover";
    require(idle || success || create || reject || lost || wait || terminal || recover, "unknown mode");
    const auto start = std::to_string(reinterpret_cast<std::uintptr_t>(guest.data()));
    require(setenv("APS5_RECODE_MIRROR_GUEST_BASE", start.c_str(), 1) == 0, "mirror base");
    auto context = mockContext();
    Graphics::SetDeviceLostHook([] { ++probe.reports; });
    std::unique_ptr<Graphics::Recorder> recorder;
    if (open) {
        recorder = std::make_unique<Graphics::Recorder>(context, false);
        context.recorder = recorder.get();
    }
    auto& service = ResidencyService::Get();
    service.SetBatchedBinds(true);
    require(service.Attach(context), "attach failed");
    const auto address = reinterpret_cast<std::uintptr_t>(guest.data());
    for (std::size_t i = 0; i < guest.size(); ++i) guest[i] = std::byte(1u + i % 251u);

    expected = guest;

    const auto queued = [&] { return service.PendingOverlaps([](auto, auto) { return false; }); };
    if (!idle) {
        service.Add(address, guest.size());
        require(service.Prepare(address, guest.size()), "prepare failed");
        for (auto& byte : guest) byte ^= std::byte{0xff};
        const auto span = service.Translate(address, guest.size());
        require(span && queued() && !probe.attempts && !probe.creates, "expected held chunk before deferred submission");
        require(service.TranslateMapped(address, guest.size()) == span->address, "mapped prewarm failed");
        probe.target = reinterpret_cast<VkBuffer>(span->handle);
        probe.offset = span->offset;
    }
    if (create) probe.createResult = VK_ERROR_OUT_OF_HOST_MEMORY;
    if (reject) probe.bindResult = VK_ERROR_OUT_OF_DEVICE_MEMORY;
    if (mode == "lost") probe.bindResult = VK_ERROR_DEVICE_LOST;
    if (wait) probe.waitResult = lost ? VK_ERROR_DEVICE_LOST : VK_ERROR_OUT_OF_HOST_MEMORY;
    std::vector<std::shared_ptr<void>> kept;
    if (terminal || recover) {
        probe.bindResult = VK_ERROR_OUT_OF_DEVICE_MEMORY;
        probe.transientBind = recover;
        if (mode == "open_request") Loop::RequestSubmit(1);
        const auto recorded = [&] {
            std::lock_guard lock(AgcDriver::GuestMemory::GpuMutex());
            return requiredRecord(service, open ? recorder->Commands() : handle<VkCommandBuffer>(), kept);
        }();
        if (terminal) {
            if (open) checkOpen(*recorder);
            else checkTerminal();
            require(!recorded && probe.attempts == 2 && !probe.copies && service.Pending(), "persistent refusal consumed work");
        } else {
            require(recorded == 1 && probe.attempts == 2 && probe.copies == 1 && probe.ordered == 1 &&
                    probe.exact == 1 && !service.Pending(), "transient refusal did not recover in place");
        }
        probe.teardown = true;
        kept.clear();
        if (recorder) {
            std::lock_guard lock(AgcDriver::GuestMemory::GpuMutex());
            recorder.reset();
        }
        service.Detach();
        Graphics::SetDeviceLostHook({});
        return 0;
    }
    const auto record = [&](const char* phase) {
        const std::optional<std::size_t> recorded = service.Record(handle<VkCommandBuffer>(), kept);
        const auto count = recorded.value_or(0);
        if (!recorded) {
            require(!service.TranslateMapped(address, guest.size()), "cached mapping escaped");
            require(!service.MirrorSpan(address, guest.size()), "served mapping escaped");
            require(!service.ServeFaultPage(address, address, guest.size(), {}), "fault page escaped");
            require(service.UnmappedPages(address, guest.size()).size() == 1, "failed page marked ready");
            const std::array ranges{std::pair<std::uint64_t, std::uint64_t>{address, guest.size()}};
            require(service.UnmappedPagesIn(ranges).size() == 1, "cached page marked ready");
            require(service.ReadBack(ranges).empty(), "readback escaped");
            require(!service.RecordInlineReadBack(context, handle<VkCommandBuffer>(), ranges), "inline readback escaped");
            require(!service.ReleaseUnderImages({{address, guest.size()}}, {}), "failed upload evicted");
        }
        Observation state{count, service.Pending(), queued(), service.Translate(address, guest.size()).has_value(), !recorded,
                          probe.creates, probe.attempts, probe.waits, probe.copies, probe.ordered, probe.exact, probe.reports};
        std::printf("%s recorded=%zu pending=%d queued=%d translated=%d cumulative creates=%u binds=%u waits=%u copies=%u ordered=%u exact=%u loss=%u\n",
                    phase, count, state.pending, state.queued, state.translated, state.creates, state.attempts,
                    state.waits, state.copies, state.ordered, state.exact, state.reports);
        return state;
    };
    const auto first = record("first");
    probe.createResult = probe.bindResult = probe.waitResult = VK_SUCCESS;
    const auto second = record("second");
    if (!lost && !idle && !success) {
        const auto third = record("drain check");
        require(!third.recorded && !third.pending && third.attempts == second.attempts &&
                third.waits == second.waits && third.copies == second.copies &&
                third.creates == second.creates && third.reports == second.reports, "drain changed sparse state");
    }
    probe.teardown = true;
    kept.clear();
    service.Detach();
    Graphics::SetDeviceLostHook({});

    require(first.reports == (lost ? 1u : 0u) && second.reports == first.reports, "wrong device loss report count");
    require(first.creates == (idle ? 0u : 1u) && first.attempts == (idle || create ? 0u : 1u), "failure point not reached");
    if (idle) {
        require(!first.failed && !second.failed && !first.pending && !first.recorded && !second.recorded && !second.pending &&
                !second.creates && !second.attempts && !second.waits && !second.copies, "idle emitted work");
        return 0;
    }
    if (success) {
        require(first.recorded == 1 && !first.pending && first.translated && first.ordered == 1 && first.exact == 1 &&
                !second.recorded && second.attempts == 1, "success must record once and drain");
    } else {
        require(first.waits == (wait ? 1u : 0u), "wrong first wait count");
        const bool stopped = first.failed && !first.recorded && !first.copies && !first.translated;
        if (first.translated) std::fprintf(stderr, "FAIL: translation exposed after failure\n");
        if (lost) {
            require(stopped && !second.recorded && !second.translated && second.copies == 0 &&
                    second.attempts == first.attempts && second.waits == first.waits, "work exposed after device loss");
            return 0;
        }
        const bool retried = second.recorded == 1 && second.attempts == first.attempts + (wait ? 0u : 1u) &&
                             second.exact == first.exact + 1 && second.ordered == first.ordered + 1;
        if (first.copies || first.recorded) std::fprintf(stderr, "FAIL: recorded without successful ordering\n");
        if (!retried) std::fprintf(stderr, "FAIL: no ordered byte-exact retry\n");
        require(stopped && first.pending && first.queued && retried, "deferred failure must preserve work until retry");
    }
    require(!second.pending && second.translated && second.copies == 1 && second.waits == (wait ? 2u : 1u) &&
            second.ordered == 1 && second.exact == 1, "expected one ordered byte-exact copy");
    return 0;
}
}

int main(int argc, char** argv) {
    try {
        require(argc == 2, "expected one mode");
        return run(argv[1]);
    } catch (const std::exception& error) {
        std::fprintf(stderr, "FAIL: %s\n", error.what());
        return 1;
    }
}
