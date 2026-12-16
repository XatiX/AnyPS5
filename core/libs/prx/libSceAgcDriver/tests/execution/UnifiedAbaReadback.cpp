#include "prx/libSceAgcDriver/Execution/include/GuestMemory.hpp"
#include "prx/libSceAgcDriver/Execution/include/VulkanDevice.hpp"
#include "prx/libSceAgcDriver/Graphics/include/Context.hpp"
#include "prx/libSceAgcDriver/Graphics/include/Recorder.hpp"
#include "prx/libSceAgcDriver/Unified/include/ResidencyService.hpp"
#include "prx/libc/include/GuestAllocations.hpp"
#include "prx/libc/include/GuestArena.hpp"
#include "Recompiler.hpp"
#include "VulkanTestDevice.hpp"
#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <sys/mman.h>
#include <unistd.h>
#endif
#include <array>
#include <cstdio>
#include <cstring>
#include <exception>
#include <mutex>
#include <utility>

#if defined(ANYPS5_UNIFIED) && (defined(__linux__) || defined(_WIN32))
#include "UnifiedReadbackBlock.hpp"

#include "prx/libSceAgcDriver/Unified/include/MemoryCore.hpp"
#include <string>
#include <string_view>

namespace {
using namespace AgcDriver::Unified;

void Run(AgcDriver::VulkanDevice& device, bool cancelOnly) {
    constexpr std::uint64_t bytes = 4096;
    GuestBlock guest(AgcDriver::Unified::ChunkBytes);
    auto& service = ResidencyService::Get();
    auto* recorder = device.graphicsContextRef().recorder;
    Require(recorder != nullptr, "busy upload requires an active recorder");
    const auto record = [&] {
        std::vector<std::shared_ptr<void>> kept;
        const auto recorded = service.Record(recorder->Commands(), kept);
        for (auto& object : kept) recorder->Keep(std::move(object));
        recorder->Submit();
        device.WaitIdle();
        return recorded;
    };
    const auto verify = [&](std::uint64_t offset) {
        const auto address = guest.Address() + offset;
        const std::array ranges{std::pair{address, bytes}};
        const auto result = service.ReadBack(ranges);
        return result.size() == 1 && result.front().guest == address && result.front().bytes.size() == bytes &&
            std::memcmp(result.front().bytes.data(), guest.Data() + offset, bytes) == 0;
    };
    std::memset(guest.Data(), 0xee, AgcDriver::Unified::ChunkBytes);
    service.Add(guest.Address(), AgcDriver::Unified::ChunkBytes);
    Require(service.Prepare(guest.Address(), AgcDriver::Unified::ChunkBytes), "first mapping failed");
    Require(record() != 0 && verify(0), "first upload failed GPU readback");
    std::puts("first mapping GPU readback passed");
    auto& core = MemoryCore::Get();
    const auto base = guest.Address();
    core.Register(base, bytes);
    struct Registration {
        std::uint64_t address;
        ~Registration() { MemoryCore::Get().Unregister(address, PageBytes); }
    } registration{base};
    const std::array span{std::pair{base, bytes}};
    const auto consume = [&] {
        const auto ranges = core.ConsumeDirtyIn(span);
        return core.WithoutGpuWritten(ranges);
    };
    for (unsigned i = 1; i <= 3; ++i) {
        core.AdvanceFrame();
        core.PrepareHostWrite(base, bytes);
        std::memset(guest.Data(), i, bytes);
        service.NoteDirty(consume());
        Require(record() && verify(0), "busy page setup lost a write");
    }
    Require(core.Pages().HasBusyIn(base, bytes) && consume().empty(), "no stable busy observation");
    for (unsigned i = 0; i < 100; ++i) {
        if (cancelOnly) {
            const auto previous = guest.Data()[0];
            const auto value = static_cast<std::uint8_t>(i + 4);
            guest.Data()[0] = value;
            service.NoteDirty(consume());
            std::vector<std::shared_ptr<void>> kept;
            Require(service.Record(recorder->Commands(), kept) == 1, "missing batch before cancellation");
            for (auto& object : kept) recorder->Keep(std::move(object));
            AgcDriver::Graphics::Recorder::FailNextSubmitsForTest(1);
            bool canceled = false;
            try {
                recorder->Submit();
            } catch (const std::exception& error) {
                canceled = std::string(error.what()).find("injected failure") != std::string::npos;
            }
            AgcDriver::Graphics::Recorder::FailNextSubmitsForTest(0);
            Require(canceled, "failed to inject a canceled submit");
            device.WaitIdle();
            guest.Data()[0] = previous;
            Require(verify(0), "canceled upload reached the mirror");
            guest.Data()[0] = value;
            service.NoteDirty(consume());
            Require(record() == 1 && verify(0), "cancellation suppressed a fresh upload");
            Require(consume().empty(), "successful retry did not settle");
            continue;
        }
        const auto a = i + 4;
        std::memset(guest.Data(), a, bytes);
        const auto dirty = consume();
        Require(dirty.size() == 1 && dirty.front().address == base && dirty.front().size == bytes, "missing A probe");
        guest.Data()[bytes - 1] = 0xfe;
        service.NoteDirty(dirty);
        Require(record() == 1 && verify(0), "GPU did not receive staged B");
        guest.Data()[bytes - 1] = static_cast<std::uint8_t>(a);
        service.NoteDirty(consume());
        const auto count = record();
        const bool restored = verify(0);
        if (count != 1 || !restored) {
            std::fprintf(stderr, "round %u B verified, restored A records %zu match %d\n", i, count, int(restored));
            Require(false, "GPU retained B after A was restored");
        }
        Require(consume().empty(), "unchanged restored A was sent again");
        guest.Data()[0] = 0xfd;
        const auto next = consume();
        guest.Data()[0] = 0xfe;
        service.NoteDirty(next);
        Require(record() == 1 && verify(0), "second staged B did not reach the mirror");
        Require(consume().empty(), "unchanged staged B was sent again");
    }
    std::puts(cancelOnly ? "100 canceled submissions recovered without a new dirty notification" : "100 staged B and restored A readbacks passed");
}
}

int main(int argc, char** argv) {
    try {
        auto device = OpenVulkanTestDevice();
        if (!device) return VulkanTestSkipped;
        auto& service = ResidencyService::Get();
        if (!service.Attach(device->graphicsContextRef())) {
            std::puts("skipped, sparse residency did not attach");
            return VulkanTestSkipped;
        }
        struct Detach {
            ~Detach() { ResidencyService::Get().Detach(); }
        } detach;
        Run(*device, argc == 2 && std::string_view(argv[1]) == "--cancel");
        return 0;
    } catch (const std::exception& error) {
        std::fprintf(stderr, "FAIL: %s\n", error.what());
        return 1;
    }
}
#else
int main() { return VulkanTestSkipped; }
#endif
