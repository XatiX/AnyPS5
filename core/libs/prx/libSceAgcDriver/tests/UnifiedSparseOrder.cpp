#include "UnifiedSparseMock.hpp"
#include <chrono>
#include <future>
#include <thread>

namespace {

int run(std::string_view mode) {
    using namespace std::chrono_literals;
    const bool prepare = mode == "prepare";
    const bool release = mode == "release";
    const bool dedicated = mode == "dedicated";
    const bool owner = mode == "owner";
    require(prepare || release || dedicated || owner || mode == "flush", "unknown mode");
    std::mutex sparseMutex;
    auto context = mockContext();
    if (dedicated) {
        probe.dedicated = true;
        context.sparseQueue = probe.queue = handle<VkQueue>();
        context.sparseQueueMutex = &sparseMutex;
    }
    auto& service = ResidencyService::Get();
    service.SetBatchedBinds(!prepare);
    require(service.Attach(context), "attach failed");
    const auto address = reinterpret_cast<std::uintptr_t>(guest.data());
    service.Add(address, ChunkBytes);
    if (!prepare) require(service.Prepare(address, ChunkBytes), "prepare failed");
    std::vector<std::shared_ptr<void>> kept;
    const auto commands = handle<VkCommandBuffer>();
    if (release) require(service.Record(commands, kept) == 1, "initial upload failed");
    const auto operate = [&] {
        if (prepare) return service.Prepare(address, ChunkBytes);
        if (release) return service.ReleaseUnderImages({{address, ChunkBytes}}, {}) == ChunkBytes;
        return service.Record(commands, kept) == 1;
    };
    auto& recorder = Loop::RecordMutex();
    std::unique_lock held(recorder);
    bool completed = false;
    bool available = false;
    if (owner) {
        completed = operate();
        available = recorder.DepthOnThisThread() == 1;
        held.unlock();
    } else {
        auto worker = std::async(std::launch::async, operate);
        const auto deadline = std::chrono::steady_clock::now() + 3s;
        while (recorder.Waiters() == 0 && worker.wait_for(0ms) != std::future_status::ready &&
               std::chrono::steady_clock::now() < deadline) std::this_thread::yield();
        const bool waiting = recorder.Waiters() != 0;
        auto reader = std::async(std::launch::async, [&] { return service.BoundBytes(); });
        const bool read = reader.wait_for(2s) == std::future_status::ready;
        available = read && (dedicated ? !waiting && worker.wait_for(0ms) == std::future_status::ready : waiting);
        held.unlock();
        const auto bytes = reader.get();
        completed = worker.get();
        std::printf("waiter=%d residency_available=%d bytes=%llu completed=%d\n", waiting, read,
                    static_cast<unsigned long long>(bytes), completed);
    }
    probe.teardown = true;
    kept.clear();
    service.Detach();
    require(completed && !probe.wrongOwner, "wrong sparse queue or missing ownership");
    require(probe.syncBinds == (prepare ? 1u : 0u) && probe.unbinds == (release ? 1u : 0u) &&
            probe.attempts == (prepare ? 0u : 1u), "wrong submit counts");
    require(available, "residency blocked behind fallback recorder");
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
