#include "prx/libSceAgcDriver/Graphics/include/PipelineLibrary.hpp"
#include "prx/libSceAgcDriver/Unified/include/CpuCacheProfile.hpp"
#include <cstdio>
#include <cstdlib>
#include <sched.h>
#include <string_view>
#include <thread>

namespace {

std::uint64_t affinity() {
    cpu_set_t set;
    CPU_ZERO(&set);
    if (sched_getaffinity(0, sizeof(set), &set) != 0) return 0;
    std::uint64_t mask = 0;
    for (unsigned i = 0; i < 64; ++i) {
        if (CPU_ISSET(i, &set)) mask |= std::uint64_t{1} << i;
    }
    return mask;
}

}

int main(int argc, char** argv) {
    using namespace AgcDriver::Graphics;
    using namespace AgcDriver::Unified::CpuCacheProfile;
    if (argc != 2) return 1;
    const std::string_view mode(argv[1]);
    if (mode != "inherited" && mode != "broad" && mode != "explicit" && mode != "empty" && mode != "reserved") return 1;
    const auto parent = affinity();
    const auto& profile = Current();
    const auto& masks = profile.stageMasks;
    const auto stages = masks[0] | masks[1] | masks[2];
    auto available = parent & ~stages;
    for (const auto& cpu : profile.hardware.cpuSets) {
        if (cpu.group || cpu.logical >= 64) continue;
        for (const auto& sibling : profile.hardware.cpuSets) {
            if (!sibling.group && sibling.logical < 64 && cpu.core == sibling.core &&
                (stages & (std::uint64_t{1} << sibling.logical))) available &= ~(std::uint64_t{1} << cpu.logical);
        }
    }
    if (!profile.canPinStages || !masks[0] || (parent & stages) != stages || !available) {
        std::puts("No usable stage and builder partition");
        return 77;
    }
    const auto one = available & -available;
    if (mode == "explicit" || mode == "empty") {
        char text[32];
        const auto requested = stages | (mode == "explicit" ? one : 0);
        std::snprintf(text, sizeof(text), "%llx", static_cast<unsigned long long>(requested));
        if (setenv("APS5_HELPER_AFFINITY_MASK", text, 1) != 0) return 1;
    }
    if (mode == "reserved") CpuTopology::UnreservedMask().store(one);
    std::uint64_t pinned = 0;
    const auto pin = [&] { pinned = PinStageThread(StageThread::Record, "record"); };
    if (mode == "broad") std::thread(pin).join();
    else pin();
    const auto creator = affinity();
    if (pinned != masks[0] || creator != (mode == "broad" ? parent : pinned)) return 1;
    auto expected = available;
    if (mode == "broad") expected = parent;
    if (mode == "explicit" || mode == "reserved") expected = one;
    if (mode == "empty") expected = pinned;
    const auto device = reinterpret_cast<VkDevice>(std::uintptr_t{1});
    std::thread::id worker;
    bool ok = true;
    for (int i = 0; i < 2; ++i) {
        std::thread::id observed;
        std::uint64_t actual = 0;
        OptimizedPipeline job;
        job.device = device;
        job.deferred = true;
        job.relink = [&] {
            observed = std::this_thread::get_id();
            actual = affinity();
        };
        job.Schedule();
        WaitForOptimizedPipelines(device);
        std::printf("job=%d creator=%llx expected=%llx actual=%llx\n", i,
                    static_cast<unsigned long long>(creator), static_cast<unsigned long long>(expected),
                    static_cast<unsigned long long>(actual));
        if (i == 0) worker = observed;
        if (worker != observed || observed == std::this_thread::get_id() || actual != expected || affinity() != creator) ok = false;
    }
    StopPipelineLibraryWorker();
    return ok && PipelineLibraryWorkers() == 0 ? 0 : 1;
}
