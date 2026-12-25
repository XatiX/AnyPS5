#include "prx/libSceAgcDriver/Unified/include/CommandEncoder.hpp"
#include "prx/libSceAgcDriver/Unified/include/FaultSites.hpp"
#include "prx/libSceAgcDriver/Unified/include/Front.hpp"
#include "prx/libSceAgcDriver/Unified/include/RecordQueue.hpp"
#include "prx/libSceAgcDriver/Unified/include/Waits.hpp"
#include "prx/libSceAgcDriver/Execution/include/Driver/Queues/Submission.hpp"
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>
#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#else
#include <sys/resource.h>
#endif

using namespace AgcDriver;
using namespace AgcDriver::Unified;

namespace {

int failures = 0;

void Expect(bool condition, const char* what) {
    if (condition) return;
    std::fprintf(stderr, "FAIL: %s\n", what);
    ++failures;
}

double processCpuSeconds() {
#ifdef _WIN32
    FILETIME created{}, exited{}, kernel{}, user{};
    if (!GetProcessTimes(GetCurrentProcess(), &created, &exited, &kernel, &user)) return 0.0;
    const auto ticks = [](const FILETIME& time) { return (static_cast<std::uint64_t>(time.dwHighDateTime) << 32u) | time.dwLowDateTime; };
    return static_cast<double>(ticks(kernel) + ticks(user)) / 1e7;
#else
    rusage usage{};
    getrusage(RUSAGE_SELF, &usage);
    return static_cast<double>(usage.ru_utime.tv_sec + usage.ru_stime.tv_sec) + static_cast<double>(usage.ru_utime.tv_usec + usage.ru_stime.tv_usec) / 1e6;
#endif
}

void setEnvironment(const char* name, const char* value) {
#ifdef _WIN32
    _putenv_s(name, value);
#else
    setenv(name, value, 1);
#endif
}

struct Percentiles {
    double median = 0.0;
    double p99 = 0.0;
};

Percentiles percentiles(std::vector<std::int64_t> samples) {
    if (samples.empty()) return {};
    std::sort(samples.begin(), samples.end());
    const auto at = [&](double fraction) { return static_cast<double>(samples[std::min(samples.size() - 1u, static_cast<std::size_t>(fraction * static_cast<double>(samples.size())))]) / 1e3; };
    return {at(0.5), at(0.99)};
}

void pauseFor(std::chrono::microseconds span) {
    if (span >= std::chrono::milliseconds(2)) {
#ifdef _WIN32
        Sleep(static_cast<DWORD>(std::chrono::duration_cast<std::chrono::milliseconds>(span).count()));
#else
        std::this_thread::sleep_for(span);
#endif
        return;
    }
    const auto until = Waits::Now() + std::chrono::duration_cast<std::chrono::nanoseconds>(span).count();
    while (Waits::Now() < until) std::this_thread::yield();
}

std::shared_ptr<DriverDetail::Submission> submissionOf(std::uint32_t queue, std::uint64_t serial) {
    auto submission = std::make_shared<DriverDetail::Submission>();
    submission->queue = queue;
    submission->serial = serial;
    return submission;
}

const VkCommandBuffer OwnerCommands = reinterpret_cast<VkCommandBuffer>(std::uintptr_t{0x1000});

struct EncoderSeen {
    std::uint64_t ownerCalls = 0;
    std::uint32_t ownerNext = 0;
    std::uint64_t outOfOrder = 0;
    std::uint64_t otherCalls = 0;
    std::map<std::uint32_t, std::uint32_t> otherNext;
    std::atomic<std::int64_t> lastCall{0};
    std::atomic<std::uint32_t> stallEvery{0};
};

EncoderSeen& encoderSeen() {
    static EncoderSeen seen;
    return seen;
}

VKAPI_ATTR void VKAPI_CALL fakeDraw(VkCommandBuffer commands, std::uint32_t sequence, std::uint32_t producer, std::uint32_t, std::uint32_t) {
    auto& seen = encoderSeen();
    if (commands == OwnerCommands) {
        const auto called = Waits::Now();
        if (sequence != seen.ownerNext) ++seen.outOfOrder;
        seen.ownerNext = sequence + 1u;
        ++seen.ownerCalls;
        const auto every = seen.stallEvery.load(std::memory_order_relaxed);
        if (every != 0u && sequence % every == every - 1u) {
            const auto until = std::chrono::steady_clock::now() + std::chrono::milliseconds(20);
            while (std::chrono::steady_clock::now() < until) {
            }
        }
        seen.lastCall.store(called, std::memory_order_release);
        return;
    }
    auto& next = seen.otherNext[producer];
    if (sequence != next) ++seen.outOfOrder;
    next = sequence + 1u;
    ++seen.otherCalls;
}

VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL fakeProc(VkDevice, const char* name) {
    if (std::strcmp(name, "vkCmdDraw") == 0) return reinterpret_cast<PFN_vkVoidFunction>(&fakeDraw);
    return nullptr;
}

PFN_vkCmdDraw encoderDraw = nullptr;

void startEncoder() {
    setEnvironment("APS5_RECODE_ENCODER", "1");
    const auto device = reinterpret_cast<VkDevice>(std::uintptr_t{0x2000});
    const auto proc = CommandEncoder::Install(device, &fakeProc, 0u);
    Expect(proc != &fakeProc && proc != nullptr, "the encoder installs over a device");
    encoderDraw = reinterpret_cast<PFN_vkCmdDraw>(proc(device, "vkCmdDraw"));
    Expect(encoderDraw != nullptr && encoderDraw != &fakeDraw, "the encoder wraps vkCmdDraw");
    CommandEncoder::AttachThisThread();
}

void testEncoderDeliversEveryCommandInOrder() {
    constexpr std::uint32_t Commands = 3000000;
    constexpr std::uint32_t OtherThreads = 3;
    constexpr std::uint32_t OtherCalls = 20000;
    auto& seen = encoderSeen();
    const auto room = Waits::Total(Waits::Kind::EncoderRoom);
    const auto sleeps = Waits::Total(Waits::Kind::Encoder);
    seen.stallEvery.store(1u << 20u, std::memory_order_relaxed);
    std::atomic<bool> go{false};
    std::vector<std::thread> others;
    for (std::uint32_t producer = 0; producer < OtherThreads; ++producer) {
        others.emplace_back([&, producer] {
            while (!go.load(std::memory_order_acquire)) std::this_thread::yield();
            for (std::uint32_t sequence = 0; sequence < OtherCalls; ++sequence) {
                encoderDraw(reinterpret_cast<VkCommandBuffer>(std::uintptr_t{0x3000 + producer}), sequence, producer, 0u, 0u);
                if (sequence % 512u == 0u) pauseFor(std::chrono::microseconds(100));
            }
        });
    }
    go.store(true, std::memory_order_release);
    for (std::uint32_t sequence = 0; sequence < Commands; ++sequence) {
        encoderDraw(OwnerCommands, sequence, 0u, 0u, 0u);
        if (sequence % 100000u == 0u) pauseFor(std::chrono::microseconds(300));
    }
    for (auto& thread : others) thread.join();
    CommandEncoder::Drain();
    seen.stallEvery.store(0u, std::memory_order_relaxed);
    Expect(seen.ownerCalls == Commands, "the encoder issues every command the record thread deferred");
    Expect(seen.otherCalls == std::uint64_t{OtherThreads} * OtherCalls, "every call from another thread is issued");
    Expect(seen.outOfOrder == 0u, "commands are issued in the order each thread made them");
    const auto roomAfter = Waits::Total(Waits::Kind::EncoderRoom);
    Expect(roomAfter.sleeps + roomAfter.spinHits > room.sleeps + room.spinHits, "a full ring made the record thread wait for room");
    Expect(Waits::Total(Waits::Kind::Encoder).sleeps > sleeps.sleeps, "the encoder slept between bursts");
    std::printf("encoder: %u commands, %u from other threads; room waits %llu sleeps, %llu spins; encoder sleeps %llu\n", Commands, OtherThreads * OtherCalls, static_cast<unsigned long long>(roomAfter.sleeps - room.sleeps), static_cast<unsigned long long>(roomAfter.spinHits - room.spinHits), static_cast<unsigned long long>(Waits::Total(Waits::Kind::Encoder).sleeps - sleeps.sleeps));
}

void testEncoderDrainWhileAsleep() {
    auto& seen = encoderSeen();
    pauseFor(std::chrono::milliseconds(20));
    const auto started = std::chrono::steady_clock::now();
    CommandEncoder::Drain();
    Expect(std::chrono::steady_clock::now() - started < std::chrono::milliseconds(100), "a drain of an empty ring returns at once while the encoder sleeps");
    const auto before = seen.ownerCalls;
    const auto next = seen.ownerNext;
    pauseFor(std::chrono::milliseconds(20));
    encoderDraw(OwnerCommands, next, 0u, 0u, 0u);
    CommandEncoder::Drain();
    Expect(seen.ownerCalls == before + 1u, "a drain after a push to a sleeping encoder waits for the command");
}

Percentiles encoderLatency() {
    auto& seen = encoderSeen();
    std::vector<std::int64_t> samples;
    for (int round = 0; round < 1000; ++round) {
        pauseFor(std::chrono::microseconds(300));
        const auto next = seen.ownerNext;
        const auto previous = seen.lastCall.load(std::memory_order_acquire);
        const auto pushed = Waits::Now();
        encoderDraw(OwnerCommands, next, 0u, 0u, 0u);
        std::int64_t called = previous;
        while ((called = seen.lastCall.load(std::memory_order_acquire)) == previous) Waits::Pause();
        samples.push_back(called - pushed);
    }
    CommandEncoder::Drain();
    return percentiles(samples);
}

struct LaneSeen {
    std::mutex mutex;
    std::map<std::uint32_t, std::uint64_t> next;
    std::uint64_t ends = 0;
    std::uint64_t outOfOrder = 0;
    std::atomic<std::int64_t> lastEnd{0};
    std::atomic<std::uint32_t> slowEvery{0};
};

void testLanesDeliverEverySubmission(bool blocking, std::uint32_t perQueue) {
    Waits::SetEnabled(blocking);
    constexpr std::uint32_t Queues = 4;
    LaneSeen seen;
    const auto room = Waits::Total(Waits::Kind::LaneRoom);
    const auto lane = Waits::Total(Waits::Kind::Lane);
    seen.slowEvery.store(50000u, std::memory_order_relaxed);
    {
        Front front([&](const Operation& operation, const DecodeState&) {
            if (operation.kind != OpKind::SubmissionEnd) return;
            std::uint64_t count = 0;
            {
                std::lock_guard lock(seen.mutex);
                auto& next = seen.next[operation.queue];
                if (operation.submission != next) ++seen.outOfOrder;
                next = operation.submission + 1u;
                count = ++seen.ends;
            }
            const auto every = seen.slowEvery.load(std::memory_order_relaxed);
            if (every != 0u && count % every == 0u) pauseFor(std::chrono::milliseconds(5));
        });
        std::vector<std::thread> producers;
        for (std::uint32_t queue = 0; queue < Queues; ++queue) {
            producers.emplace_back([&, queue] {
                for (std::uint32_t serial = 0; serial < perQueue; ++serial) {
                    front.Push(submissionOf(queue * 8u, serial));
                    if (serial % 4096u == 4095u) pauseFor(std::chrono::microseconds(200));
                }
            });
        }
        for (auto& thread : producers) thread.join();
        front.Flush();
        {
            std::lock_guard lock(seen.mutex);
            Expect(seen.ends == std::uint64_t{Queues} * perQueue, blocking ? "every pushed submission reaches the consumer (blocking)" : "every pushed submission reaches the consumer (spinning)");
            Expect(seen.outOfOrder == 0u, "each lane keeps its queue's order");
        }
        for (const auto& totals : front.Totals()) Expect(totals.submissions == perQueue, "each lane decoded every submission of its queue");
    }
    if (blocking) {
        const auto roomAfter = Waits::Total(Waits::Kind::LaneRoom);
        const auto laneAfter = Waits::Total(Waits::Kind::Lane);
        Expect(laneAfter.sleeps > lane.sleeps, "the lanes slept when their rings ran empty");
        Expect(roomAfter.sleeps + roomAfter.spinHits > room.sleeps + room.spinHits, "a full lane ring made the producer wait");
        std::printf("lanes: %u submissions; lane sleeps %llu, room waits %llu sleeps, %llu spins\n", Queues * perQueue, static_cast<unsigned long long>(laneAfter.sleeps - lane.sleeps), static_cast<unsigned long long>(roomAfter.sleeps - room.sleeps), static_cast<unsigned long long>(roomAfter.spinHits - room.spinHits));
    }
}

void testLaneFlushAndShutdownWhileAsleep() {
    Waits::SetEnabled(true);
    std::atomic<std::uint64_t> ends{0};
    std::atomic<bool> finished{false};
    std::thread watched([&] {
        {
            Front front([&](const Operation& operation, const DecodeState&) {
                if (operation.kind == OpKind::SubmissionEnd) ends.fetch_add(1, std::memory_order_relaxed);
            });
            for (std::uint32_t serial = 0; serial < 10u; ++serial) front.Push(submissionOf(0u, serial));
            front.Flush();
            pauseFor(std::chrono::milliseconds(30));
            front.Flush();
            front.Push(submissionOf(0u, 10u));
            front.Push(submissionOf(0x20u, 0u));
            front.Flush();
            Expect(ends.load() == 12u, "a flush wakes a sleeping lane and waits for its work");
            pauseFor(std::chrono::milliseconds(30));
        }
        finished.store(true, std::memory_order_release);
    });
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    while (!finished.load(std::memory_order_acquire) && std::chrono::steady_clock::now() < deadline) pauseFor(std::chrono::milliseconds(1));
    Expect(finished.load(), "a front with sleeping lanes shuts down");
    if (finished.load()) watched.join();
    else watched.detach();
}

Percentiles laneLatency() {
    Waits::SetEnabled(true);
    std::atomic<std::int64_t> ended{0};
    std::vector<std::int64_t> samples;
    Front front([&](const Operation& operation, const DecodeState&) {
        if (operation.kind == OpKind::SubmissionEnd) ended.store(Waits::Now(), std::memory_order_release);
    });
    front.Push(submissionOf(0u, 0u));
    front.Flush();
    for (std::uint32_t round = 1; round <= 1000u; ++round) {
        pauseFor(std::chrono::microseconds(300));
        const auto previous = ended.load(std::memory_order_acquire);
        const auto pushed = Waits::Now();
        front.Push(submissionOf(0u, round));
        std::int64_t seen = previous;
        while ((seen = ended.load(std::memory_order_acquire)) == previous) Waits::Pause();
        samples.push_back(seen - pushed);
    }
    return percentiles(samples);
}

void testRecordQueuesWakeTheConsumer(bool blocking, std::uint32_t perProducer) {
    Waits::SetEnabled(blocking);
    constexpr std::uint32_t Producers = 4;
    std::vector<std::unique_ptr<Loop::RecordQueue>> queues;
    for (std::uint32_t index = 0; index < Producers; ++index) queues.push_back(std::make_unique<Loop::RecordQueue>());
    const auto before = Waits::Total(Waits::Kind::Record);
    std::atomic<bool> done{false};
    std::uint64_t received = 0;
    std::uint64_t outOfOrder = 0;
    std::vector<std::uint64_t> next(Producers, 0u);
    std::thread consumer([&] {
        for (;;) {
            const auto seen = Loop::WakeSerial();
            bool took = false;
            for (std::uint32_t index = 0; index < Producers; ++index) {
                while (auto item = queues[index]->TryPop()) {
                    took = true;
                    if (item->operation.sequence != next[index]) ++outOfOrder;
                    next[index] = item->operation.sequence + 1u;
                    ++received;
                }
            }
            if (took) continue;
            if (done.load(std::memory_order_acquire) && received == std::uint64_t{Producers} * perProducer) return;
            Loop::WaitForWake(seen, std::chrono::microseconds(2000000));
        }
    });
    std::vector<std::thread> producers;
    for (std::uint32_t index = 0; index < Producers; ++index) {
        producers.emplace_back([&, index] {
            for (std::uint32_t sequence = 0; sequence < perProducer; ++sequence) {
                Loop::Item item;
                item.operation.sequence = sequence;
                queues[index]->Push(std::move(item));
                if (sequence % 8192u == 8191u) pauseFor(std::chrono::microseconds(150));
            }
        });
    }
    for (auto& thread : producers) thread.join();
    done.store(true, std::memory_order_release);
    Loop::Wake();
    consumer.join();
    Expect(received == std::uint64_t{Producers} * perProducer, "the record consumer takes every pushed item");
    Expect(outOfOrder == 0u, "the record consumer takes each queue's items in order");
    if (blocking) {
        const auto after = Waits::Total(Waits::Kind::Record);
        Expect(after.timeouts == before.timeouts, "no record wait ran out its limit: no wake was lost");
        Expect(after.sleeps > before.sleeps, "the record consumer slept between bursts");
        std::printf("record queues: %u items; sleeps %llu, spins that found work %llu, timeouts %llu\n", Producers * perProducer, static_cast<unsigned long long>(after.sleeps - before.sleeps), static_cast<unsigned long long>(after.spinHits - before.spinHits), static_cast<unsigned long long>(after.timeouts - before.timeouts));
    }
}

Percentiles recordLatency() {
    Waits::SetEnabled(true);
    std::atomic<std::int64_t> resumed{0};
    std::atomic<bool> stop{false};
    std::atomic<bool> ready{false};
    std::thread consumer([&] {
        auto seen = Loop::WakeSerial();
        ready.store(true, std::memory_order_release);
        while (!stop.load(std::memory_order_acquire)) {
            Loop::WaitForWake(seen, std::chrono::microseconds::max());
            seen = Loop::WakeSerial();
            resumed.store(Waits::Now(), std::memory_order_release);
        }
    });
    while (!ready.load(std::memory_order_acquire)) std::this_thread::yield();
    std::vector<std::int64_t> samples;
    for (int round = 0; round < 1000; ++round) {
        pauseFor(std::chrono::microseconds(300));
        const auto previous = resumed.load(std::memory_order_acquire);
        const auto woken = Waits::Now();
        Loop::Wake();
        std::int64_t seen = previous;
        while ((seen = resumed.load(std::memory_order_acquire)) == previous) Waits::Pause();
        samples.push_back(seen - woken);
    }
    stop.store(true, std::memory_order_release);
    Loop::Wake();
    consumer.join();
    return percentiles(samples);
}

void testIdleThreadsUseNoCpu() {
    Waits::SetEnabled(true);
    Front front([](const Operation&, const DecodeState&) {});
    front.Push(submissionOf(0u, 0u));
    front.Push(submissionOf(0x20u, 0u));
    front.Flush();
    std::atomic<bool> stop{false};
    std::thread record([&] {
        for (;;) {
            const auto seen = Loop::WakeSerial();
            if (stop.load(std::memory_order_acquire)) return;
            Loop::WaitForWake(seen, std::chrono::microseconds::max());
        }
    });
    CommandEncoder::Drain();
    pauseFor(std::chrono::milliseconds(50));
    const auto cpuBefore = processCpuSeconds();
    const auto wallBefore = std::chrono::steady_clock::now();
    pauseFor(std::chrono::seconds(1));
    const auto cpu = processCpuSeconds() - cpuBefore;
    const auto wall = std::chrono::duration<double>(std::chrono::steady_clock::now() - wallBefore).count();
    stop.store(true, std::memory_order_release);
    Loop::Wake();
    record.join();
    std::printf("idle: encoder, two lanes and a record consumer used %.1f ms of CPU in %.2f s\n", cpu * 1e3, wall);
    Expect(cpu < 0.05 * wall, "sleeping consumers use under 5 % of a core over a second");
}

struct TeardownFakeState {
    VkDevice expectedDevice = VK_NULL_HANDLE;
    VkCommandPool createdPool = reinterpret_cast<VkCommandPool>(std::uintptr_t{0x9001});
    std::uint32_t createPoolCalls = 0;
    std::uint32_t destroyPoolCalls = 0;
    std::uint32_t destroyDeviceCalls = 0;
    std::uint32_t eventSequence = 0;
    std::uint32_t destroyPoolOrder = 0;
    std::uint32_t destroyDeviceOrder = 0;
    VkCommandPool destroyedPool = VK_NULL_HANDLE;
    const VkAllocationCallbacks* destroyedPoolAllocator = reinterpret_cast<const VkAllocationCallbacks*>(std::uintptr_t{0x1});
    VkDevice lastDestroyedDevice = VK_NULL_HANDLE;
};

TeardownFakeState& teardownFake() {
    static TeardownFakeState state;
    return state;
}

VKAPI_ATTR VkResult VKAPI_CALL fakeCreateCommandPool(VkDevice device, const VkCommandPoolCreateInfo*, const VkAllocationCallbacks*, VkCommandPool* pool) {
    auto& state = teardownFake();
    ++state.createPoolCalls;
    if (device != state.expectedDevice || pool == nullptr) return VK_ERROR_INITIALIZATION_FAILED;
    *pool = state.createdPool;
    return VK_SUCCESS;
}

VKAPI_ATTR void VKAPI_CALL fakeDestroyCommandPool(VkDevice device, VkCommandPool pool, const VkAllocationCallbacks* allocator) {
    auto& state = teardownFake();
    ++state.destroyPoolCalls;
    state.destroyPoolOrder = ++state.eventSequence;
    if (device == state.expectedDevice) {
        state.destroyedPool = pool;
        state.destroyedPoolAllocator = allocator;
    }
}

VKAPI_ATTR void VKAPI_CALL fakeDestroyDevice(VkDevice device, const VkAllocationCallbacks*) {
    auto& state = teardownFake();
    ++state.destroyDeviceCalls;
    state.destroyDeviceOrder = ++state.eventSequence;
    state.lastDestroyedDevice = device;
}

VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL fakeTeardownProc(VkDevice, const char* name) {
    if (std::strcmp(name, "vkCreateCommandPool") == 0) return reinterpret_cast<PFN_vkVoidFunction>(&fakeCreateCommandPool);
    if (std::strcmp(name, "vkDestroyCommandPool") == 0) return reinterpret_cast<PFN_vkVoidFunction>(&fakeDestroyCommandPool);
    if (std::strcmp(name, "vkDestroyDevice") == 0) return reinterpret_cast<PFN_vkVoidFunction>(&fakeDestroyDevice);
    return nullptr;
}

void testEncoderDestroysPrivatePoolOnDeviceDestroy() {
    auto& state = teardownFake();
    state = TeardownFakeState{};
    const auto device = reinterpret_cast<VkDevice>(std::uintptr_t{0x4000});
    const auto otherDevice = reinterpret_cast<VkDevice>(std::uintptr_t{0x5000});
    state.expectedDevice = device;

    const auto proc = CommandEncoder::Install(device, &fakeTeardownProc, 0u);
    Expect(proc != nullptr && proc != &fakeTeardownProc, "the encoder installs over the teardown test device");
    Expect(state.createPoolCalls == 1u, "installing the encoder creates its private command pool");

    const auto destroy = reinterpret_cast<PFN_vkDestroyDevice>(proc(device, "vkDestroyDevice"));
    Expect(destroy != nullptr && destroy != &fakeDestroyDevice, "the encoder wraps vkDestroyDevice");

    destroy(otherDevice, nullptr);
    Expect(state.destroyDeviceCalls == 1u && state.lastDestroyedDevice == otherDevice, "destroying a different device still forwards to vkDestroyDevice");
    Expect(state.destroyPoolCalls == 0u, "destroying a different device leaves the encoder private pool alive");

    destroy(device, nullptr);
    Expect(state.destroyPoolCalls == 1u, "destroying the encoder device destroys its private command pool");
    Expect(state.destroyedPool == state.createdPool, "vkDestroyDevice destroys the exact private pool created on install");
    Expect(state.destroyedPoolAllocator == nullptr, "private pool teardown passes null allocation callbacks");
    Expect(state.destroyDeviceCalls == 2u && state.lastDestroyedDevice == device, "vkDestroyDevice forwards to the underlying device destroy");
    Expect(state.destroyPoolOrder < state.destroyDeviceOrder, "private pool is destroyed before vkDestroyDevice");

    destroy(device, nullptr);
    Expect(state.destroyPoolCalls == 1u, "a second vkDestroyDevice does not destroy the private pool twice");
    Expect(state.destroyDeviceCalls == 3u, "a second vkDestroyDevice still forwards to the underlying destroy");
}

void testFaultLabels() {
    const std::uint32_t values[] = {0u, 9u, 10u, 0xdeadbeefu, 0xffffffffu};
    for (const char* kind : {"draw", "dispatch indirect", "a kind that is far too long for the label of a token"}) {
        for (const auto first : values) {
            for (const auto second : values) {
                char expected[48];
                char written[48];
                std::snprintf(expected, sizeof(expected), "recode %s %08x/%08x c=%u i=%u", kind, first, second, second, first);
                FaultSites::WriteLabel(written, kind, first, second, second, first);
                Expect(std::strcmp(expected, written) == 0, "a fault label reads as its printf format does, cut at the same length");
            }
        }
    }
}

}

int main() {
    std::thread([] {
        std::this_thread::sleep_for(std::chrono::seconds(300));
        std::fprintf(stderr, "FAIL: agc_unified_waits_tests ran past 300 s (a lost wakeup or a deadlock)\n");
        std::fflush(stderr);
        std::_Exit(1);
    }).detach();
    Waits::SetEnabled(true);
    const auto step = [](const char* name) {
        std::fprintf(stderr, "[waits-test] %s\n", name);
        std::fflush(stderr);
    };
    testFaultLabels();
    step("encoder order");
    startEncoder();
    testEncoderDeliversEveryCommandInOrder();
    step("encoder drain");
    testEncoderDrainWhileAsleep();
    step("encoder latency");
    const auto encoder = encoderLatency();
    step("lanes blocking");
    testLanesDeliverEverySubmission(true, 250000u);
    step("lanes spinning");
    testLanesDeliverEverySubmission(false, 20000u);
    step("lane flush and shutdown");
    testLaneFlushAndShutdownWhileAsleep();
    step("lane latency");
    const auto lane = laneLatency();
    step("record queues blocking");
    testRecordQueuesWakeTheConsumer(true, 500000u);
    step("record queues polling");
    testRecordQueuesWakeTheConsumer(false, 50000u);
    step("record latency");
    const auto record = recordLatency();
    step("idle cpu");
    testIdleThreadsUseNoCpu();
    step("encoder teardown");
    testEncoderDestroysPrivatePoolOnDeviceDestroy();
    std::printf("wake latency from push to resume (asleep consumer): encoder median %.1f us p99 %.1f us; lane median %.1f us p99 %.1f us; record median %.1f us p99 %.1f us\n", encoder.median, encoder.p99, lane.median, lane.p99, record.median, record.p99);
    Expect(encoder.p99 < 20000.0 && lane.p99 < 20000.0 && record.p99 < 20000.0, "a sleeping consumer resumes within 20 ms of a push at p99");
    std::printf("%s\n", Waits::CensusLine().c_str());
    if (failures != 0) return 1;
    std::printf("agc_unified_waits_tests passed\n");
    return 0;
}
