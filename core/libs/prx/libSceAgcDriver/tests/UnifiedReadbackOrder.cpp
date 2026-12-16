#include "prx/libSceAgcDriver/Unified/include/MemoryCore.hpp"
#include <algorithm>
#include <array>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <functional>
#include <memory>
#include <thread>
#include <vector>

using namespace AgcDriver::Unified;

namespace {

int failures = 0;

void Expect(bool condition, const char* what) {
    if (condition) return;
    std::fprintf(stderr, "FAIL: %s\n", what);
    ++failures;
}

struct FakeHost final : MemoryHost {
    std::uint64_t base = 0;
    std::vector<std::byte> mirror = std::vector<std::byte>(4 * PageBytes);
    std::vector<std::byte> shadow = std::vector<std::byte>(4 * PageBytes);
    std::atomic<std::uint64_t> completed{0};
    std::atomic<bool> bypass{false};
    std::function<void()> onReadMirror;

    std::uint64_t Completed() override { return completed.load(); }
    bool WaitFor(std::uint64_t serial) override { return Completed() >= serial; }
    bool ReadMirror(std::uint64_t address, std::span<std::byte> out) override {
        std::memcpy(out.data(), mirror.data() + (address - base), out.size());
        if (onReadMirror) onReadMirror();
        return true;
    }
    std::byte* View(std::uint64_t address, std::size_t) override { return shadow.data() + (address - base); }
    void Upload(std::uint64_t, std::uint64_t) override {}
    bool Bypass() override { return bypass.load(); }
};

struct OwnedFixture {
    alignas(PageBytes) std::array<std::byte, 4 * PageBytes> guest{};
    FakeHost host;
    std::unique_ptr<MemoryCore> core = std::make_unique<MemoryCore>();

    OwnedFixture() {
        host.base = reinterpret_cast<std::uintptr_t>(guest.data());
        core->Protection().Track([](std::uintptr_t, std::size_t, std::uint32_t, bool* held) {
            *held = false;
            return true;
        });
        core->SetHost(&host);
        core->Register(host.base, guest.size());
        static_cast<void>(core->ConsumeDirty());
    }

    ~OwnedFixture() {
        core->Unregister(host.base, guest.size());
        core->SetHost(nullptr);
    }

    void write(std::uint64_t serial, int pattern) {
        static_cast<void>(core->NoteGpuWrite(host.base, PageBytes, serial));
        std::memset(host.mirror.data(), pattern, PageBytes);
    }

    bool held(std::uint64_t serial) const {
        return core->Pages().StateOf(host.base) == PageState::GpuOwned && core->Written().Pending(host.base, PageBytes) == serial;
    }

    bool landed(std::byte pattern) const {
        return core->Pages().StateOf(host.base) != PageState::GpuOwned && !core->Written().Any(host.base, PageBytes) &&
               std::all_of(host.shadow.begin(), host.shadow.begin() + PageBytes, [=](auto value) { return value == pattern; });
    }
};

enum class Delivery { Queued, Inline, Blocks, Staged, Settle };

void testDelayedSnapshot(Delivery delivery) {
    std::printf("delivery %d\n", static_cast<int>(delivery));
    OwnedFixture f;
    auto& core = *f.core;
    const auto page = f.host.base;
    const std::array pages{page};
    std::vector<std::byte> staging(PageBytes, std::byte{0x33});
    if (delivery == Delivery::Staged) core.SetWriteBackStaging(staging.data(), {});
    f.write(1, 0x11);
    f.host.completed.store(1);
    Expect(core.HandleFault(page, false) && f.landed(std::byte{0x11}), "the initial readback primes one page");
    f.write(2, 0x33);
    Expect(f.held(2), "the test page is owned for the second write");
    const auto replace = [&] {
        f.write(2, 0x55);
        f.host.completed.store(2);
    };
    if (delivery != Delivery::Inline) f.host.completed.store(2);
    if (delivery == Delivery::Queued || delivery == Delivery::Inline) {
        const auto due = delivery == Delivery::Inline ? core.TakeHotPagesForBatch(2) : core.TakeLandAheadPages();
        Expect(std::ranges::find(due, page) != due.end(), "the scheduled snapshot contains the hot page");
        const std::array pieces{MemoryCore::MirrorPiece{page, staging}};
        if (delivery == Delivery::Inline) {
            core.ApplyLandAhead(due, pieces);
            Expect(f.held(2) && f.host.shadow[0] == std::byte{0x11}, "an unfinished inline read cannot open its page");
        }
        replace();
        core.ApplyLandAhead(due, pieces);
    } else if (delivery == Delivery::Staged) {
        const auto copies = core.TakeWriteBacks(2);
        Expect(copies.size() == 1 && copies.front().page == page && copies.front().slot == 0, "the staged copy was scheduled");
        replace();
        core.LandStagedPages(pages, 2);
    } else {
        f.host.onReadMirror = replace;
        if (delivery == Delivery::Blocks) {
            const auto result = core.LandAheadBlocks(pages, PageBytes, PageBytes);
            Expect(result.bytes == 0 && result.blocks.empty(), "a superseded block is not counted as landed");
        } else {
            Expect(!core.SettleGpuWrites(page, PageBytes), "a superseded flush cannot report a settled page");
        }
        f.host.onReadMirror = {};
    }
    Expect(f.held(2) && f.host.shadow[0] == std::byte{0x11}, "a same-serial replacement stays protected");
    Expect(core.SettleGpuWrites(page, PageBytes) && f.landed(std::byte{0x55}), "fresh readback settles the replacement");
    if (delivery == Delivery::Staged) core.SetWriteBackStaging(nullptr, {});
}

void testOpenOverlap() {
    const auto priorFailures = failures;
    for (std::size_t round = 0; round < 100; ++round) {
        OwnedFixture f;
        auto& core = *f.core;
        auto& host = f.host;
        const auto page = host.base;
        f.write(1, 0x11);
        host.bypass.store(true);
        Expect(core.HandleFault(page, false) && core.Pages().StateOf(page) == PageState::CpuDirty && core.Written().Pending(page, PageBytes) == 1,
               "the open page retains its initial GPU claim");
        host.bypass.store(false);
        host.completed.store(2);
        host.shadow[4] = std::byte{0x77};
        host.mirror[4] = std::byte{0};
        const auto start = 16 + (round * 37) % 1800;
        const auto length = 1 + round % 63;
        const auto pending = start + 2048;
        bool replaced = false;
        host.onReadMirror = [&] {
            std::thread writer([&] {
                static_cast<void>(core.NoteWrittenBytes(page + start, length, 2));
                static_cast<void>(core.NoteWrittenBytes(page + pending, length, 3));
                std::memset(host.mirror.data() + start, 0x22, length);
                std::memset(host.mirror.data() + pending, 0x33, length);
                replaced = true;
            });
            writer.join();
        };
        core.FlushGpuWrites(page, PageBytes);
        host.onReadMirror = {};
        const std::vector<WrittenRange> remaining{{page + start, page + start + length, 2}, {page + pending, page + pending + length, 3}};
        Expect(replaced && core.Written().In(page, PageBytes) == remaining, "only the two replacements remain on an open page");
        const auto matches = [&](bool final) {
            for (std::size_t i = 0; i < PageBytes; ++i) {
                auto expected = i == 4 ? std::byte{0x77} : std::byte{0x11};
                if (start <= i && i < start + length) expected = final ? std::byte{0x22} : std::byte{0};
                if (pending <= i && i < pending + length) expected = final ? std::byte{0x33} : std::byte{0};
                if (host.shadow[i] != expected) return false;
            }
            return true;
        };
        Expect(matches(false), "an open snapshot publishes only covered bytes and preserves CPU changes");
        host.completed.store(3);
        Expect(core.SettleGpuWrites(page, PageBytes) && matches(true), "both newer partial writes land without overwriting the CPU change");
        if (failures != priorFailures) return;
    }
    std::puts("100 open-page overlaps passed");
}

void testCurrentCopies() {
    for (auto delivery : {Delivery::Queued, Delivery::Inline, Delivery::Blocks, Delivery::Staged}) {
        OwnedFixture f;
        auto& core = *f.core;
        const auto page = f.host.base;
        const std::array pages{page};
        std::vector<std::byte> staging(PageBytes, std::byte{0x46});
        if (delivery == Delivery::Staged) core.SetWriteBackStaging(staging.data(), {});
        f.write(1, 0x11);
        f.host.completed.store(1);
        Expect(core.HandleFault(page, false) && f.landed(std::byte{0x11}), "prime a current readback");
        f.write(2, 0x46);
        if (delivery == Delivery::Inline || delivery == Delivery::Queued) {
            if (delivery == Delivery::Queued) f.host.completed.store(2);
            const auto due = delivery == Delivery::Inline ? core.TakeHotPagesForBatch(2) : core.TakeLandAheadPages();
            const std::array pieces{MemoryCore::MirrorPiece{page, staging}};
            f.host.completed.store(2);
            core.ApplyLandAhead(due, pieces);
        } else if (delivery == Delivery::Blocks) {
            f.host.completed.store(2);
            const auto result = core.LandAheadBlocks(pages, PageBytes, PageBytes);
            Expect(result.bytes == PageBytes && result.blocks == std::vector<std::uint64_t>{page}, "one current block lands");
        } else {
            Expect(core.TakeWriteBacks(2).size() == 1, "schedule a current staging slot");
            f.host.completed.store(2);
            core.LandStagedPages(pages, 2);
            core.SetWriteBackStaging(nullptr, {});
        }
        Expect(f.landed(std::byte{0x46}), "a current readback publishes the whole page");
    }
}

void testIndependentPages() {
    for (bool immediate : {false, true}) {
        OwnedFixture f;
        const auto page = f.host.base;
        f.host.completed.store(1);
        f.write(1, 0x11);
        Expect(f.core->HandleFault(page, false), "prime first page");
        static_cast<void>(f.core->NoteGpuWrite(page + PageBytes, PageBytes, 1));
        Expect(f.core->HandleFault(page + PageBytes, false), "prime second page");
        static_cast<void>(f.core->NoteGpuWrite(page, 2 * PageBytes, 2));
        f.host.completed.store(2);
        std::memset(f.host.mirror.data(), 0x22, 2 * PageBytes);
        f.host.onReadMirror = [&] {
            f.write(3, 0x33);
            f.host.completed.store(3);
        };
        if (immediate) f.core->LandAhead();
        else f.core->FlushGpuWrites(page, 2 * PageBytes);
        f.host.onReadMirror = {};
        Expect(f.held(3) && f.host.shadow[0] == std::byte{0x11}, "later completion cannot authorize an older copy");
        Expect(f.core->Pages().StateOf(page + PageBytes) == PageState::CpuClean &&
               !f.core->Written().Any(page + PageBytes, PageBytes) &&
               std::all_of(f.host.shadow.begin() + PageBytes, f.host.shadow.begin() + 2 * PageBytes,
                           [](auto b) { return b == std::byte{0x22}; }), "an unaffected neighbor still lands");
        Expect(f.core->SettleGpuWrites(page, PageBytes) && f.landed(std::byte{0x33}), "a fresh copy catches up");
    }
}

}

int main() {
    for (auto delivery : {Delivery::Queued, Delivery::Inline, Delivery::Blocks, Delivery::Staged, Delivery::Settle}) testDelayedSnapshot(delivery);
    testCurrentCopies();
    testIndependentPages();
    testOpenOverlap();
    if (failures != 0) return 1;
    std::puts("Delayed readback kept new writers and landed current bytes");
    return 0;
}
