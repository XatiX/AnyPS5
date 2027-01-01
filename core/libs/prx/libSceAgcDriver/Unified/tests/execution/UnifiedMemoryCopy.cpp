#include "prx/libSceAgcDriver/Execution/include/Driver.hpp"
#include "prx/libSceAgcDriver/Execution/include/Driver/Driver.hpp"
#include "prx/libSceAgcDriver/Submit/include/Dcb.hpp"
#include "prx/libSceAgcDriver/Unified/include/MemoryCore.hpp"
#include "prx/libSceAgcDriver/Unified/include/RecordLoop.hpp"
#include "prx/libSceAgcDriver/Unified/include/RouteMemory.hpp"
#include "prx/libc/include/GuestAllocations.hpp"
#include "../ViewedGuestBlock.hpp"
#include "prx/libSceAgcDriver/tests/execution/VulkanTestDevice.hpp"
#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <initializer_list>
#include <iostream>
#include <span>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

#if defined(ANYPS5_UNIFIED)

namespace {

using AgcDriver::Graphics::Require;
namespace Loop = AgcDriver::Unified::Loop;

constexpr std::uint32_t Width = 256;
constexpr std::uint32_t Height = 128;
constexpr std::uint32_t PlaneBytes = Width * Height * 4u;
constexpr std::uint32_t TileBytes = 65536;
constexpr std::uint32_t FeedbackBytes = 240u * 135u * 4u;
constexpr std::uint32_t Threads = 1024;
constexpr std::uint32_t GroupBytes = Threads * 4u;
constexpr std::uint32_t Rounds = 4;
constexpr std::uint32_t Format32Float = 22;
constexpr std::uint32_t Type2D = 9;
constexpr std::uint32_t RenderTargetTileMode = 0x1b;
constexpr std::uint32_t StampWord = 16;
constexpr std::uint32_t PageBytes = 4096;
constexpr std::uint32_t SleeperBytes = 2048u * PageBytes;
constexpr std::uint32_t SleepFrames = 40;

constexpr std::array<std::uint32_t, 10> LoadCode{
    0x34020084u, 0xe0381000u, 0x80000201u, 0xbf8c3f70u, 0xf0001f08u, 0x00020602u, 0xbf8c3f70u, 0xe0781000u, 0x80010601u, 0xbf810000u,
};

constexpr std::array<std::uint32_t, 9> BufferCopyCode{
    0xd7460001u, 0x04011410u, 0x34020282u, 0xe0301000u, 0x80000201u, 0xbf8c3f70u, 0xe0701000u, 0x80010201u, 0xbf810000u,
};

constexpr std::array<std::uint32_t, 6> StoreCode{
    0x7e040300u, 0x7e060210u, 0x7e080204u, 0xf0201108u, 0x00020402u, 0xbf810000u,
};

class GuestBlock {
public:
    explicit GuestBlock(std::size_t bytes) : size(bytes) {
#if defined(_WIN32) || defined(__linux__)
        block = ViewedGuestBlock::Allocate(bytes);
#endif
        Require(block != nullptr, "memory copy: cannot allocate a guest block");
        std::memset(block, 0, bytes);
        GuestAllocations::Mutation().Add(block, bytes, true, true, true);
    }

    GuestBlock(const GuestBlock&) = delete;
    GuestBlock& operator=(const GuestBlock&) = delete;

    std::uint64_t At(std::size_t offset = 0) const { return static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(block + offset)); }

    void Write(std::size_t offset, std::span<const std::uint32_t> words) const { std::memcpy(block + offset, words.data(), words.size_bytes()); }

    std::vector<std::uint32_t> Read(std::size_t bytes) const {
        std::vector<std::uint32_t> words(bytes / 4u);
        std::memcpy(words.data(), block, bytes);
        return words;
    }

    std::vector<std::uint32_t> Landed(std::size_t bytes) const {
        std::vector<std::uint32_t> words(bytes / 4u);
#if defined(_WIN32) || defined(__linux__)
        const auto* view = ViewedGuestBlock::Resolve(reinterpret_cast<std::uintptr_t>(block), size);
        Require(view != nullptr, "memory copy: the block has no second view");
        std::memcpy(words.data(), view, bytes);
#endif
        return words;
    }

private:
    std::uint8_t* block = nullptr;
    std::size_t size = 0;
};

std::uint32_t Low(std::uint64_t address) { return static_cast<std::uint32_t>(address); }
std::uint32_t High(std::uint64_t address) { return static_cast<std::uint32_t>(address >> 32u); }

void Append(std::vector<std::uint32_t>& commands, std::uint32_t opcode, std::initializer_list<std::uint32_t> payload) {
    commands.push_back(0xc0000000u | (static_cast<std::uint32_t>(payload.size() - 1) << 16u) | (opcode << 8u));
    commands.insert(commands.end(), payload);
}

std::array<std::uint32_t, 4> BufferDescriptor(std::uint64_t address, std::uint32_t bytes) {
    return {Low(address), High(address) & 0xffffu, bytes, 0x31016facu};
}

std::array<std::uint32_t, 8> TextureDescriptor(std::uint64_t address) {
    return {
        static_cast<std::uint32_t>(address >> 8u),
        static_cast<std::uint32_t>((address >> 40u) & 0xffu) | (Format32Float << 20u) | (((Width - 1u) & 3u) << 30u),
        ((Width - 1u) >> 2u) | ((Height - 1u) << 14u),
        0xfacu | (RenderTargetTileMode << 20u) | (Type2D << 28u),
        0u, 0u, 0u, 0u,
    };
}

using UserData = std::array<std::uint32_t, 16>;

struct Texel {
    std::uint32_t x;
    std::uint32_t y;
};

class Scene {
public:
    Scene() {
        copyCode.Write(0, BufferCopyCode);
        storeCode.Write(0, StoreCode);
        loadCode.Write(0, LoadCode);
        std::vector<std::uint32_t> places(Threads * 4u);
        for (std::uint32_t thread = 0; thread < Threads; ++thread) {
            texels[thread] = {thread * 67u % Width, thread * 29u % Height};
            places[thread * 4u] = texels[thread].x;
            places[thread * 4u + 1u] = texels[thread].y;
        }
        coordinates.Write(0, places);
    }

    std::string Whole(std::uint32_t round) {
        const GuestBlock source(2u * TileBytes);
        const GuestBlock destination(2u * TileBytes);
        const auto written = pattern(round, FeedbackBytes);
        input.Write(0, written);
        std::vector<std::uint32_t> commands;
        copyByShader(commands, input.At(), source.At(), FeedbackBytes);
        copyByPacket(commands, source.At(), destination.At(), FeedbackBytes);
        return seen(commands, destination, written);
    }

    std::string PartlyFromCpu(std::uint32_t round) {
        const auto written = pattern(round + 100u, TileBytes);
        auto rest = pattern(round + 200u, FeedbackBytes - TileBytes);
        input.Write(0, written);
        kept.Write(TileBytes, rest);
        std::vector<std::uint32_t> commands;
        copyByShader(commands, input.At(), kept.At(), TileBytes);
        copyByPacket(commands, kept.At(), keptCopy.At(), FeedbackBytes);
        auto expected = written;
        expected.insert(expected.end(), rest.begin(), rest.end());
        return seen(commands, keptCopy, expected);
    }

    std::string FromImage(std::uint32_t round) {
        const GuestBlock image(PlaneBytes);
        const GuestBlock destination(PlaneBytes);
        const auto value = 0x3f000000u + round;
        std::vector<std::uint32_t> commands;
        storeImage(commands, image.At(), value);
        copyByPacket(commands, image.At(), destination.At(), PlaneBytes);
        return seen(commands, destination, std::vector<std::uint32_t>(PlaneBytes / 4u, value));
    }

    std::string OverImage(std::uint32_t round, std::uint32_t bytes, bool fromCpu) {
        const GuestBlock image(PlaneBytes);
        const GuestBlock source(PlaneBytes);
        const auto before = 0x3f100000u + round;
        const auto after = 0x3f200000u + round;
        input.Write(0, std::vector<std::uint32_t>(PlaneBytes / 4u, after));
        std::vector<std::uint32_t> commands;
        storeImage(commands, image.At(), before);
        if (!fromCpu) copyByShader(commands, input.At(), source.At(), PlaneBytes);
        copyByPacket(commands, fromCpu ? input.At() : source.At(), image.At(), bytes);
        loadImage(commands, image.At());
        std::vector<std::uint32_t> landed;
        submit(commands, 1u, [&] { landed = output.Read(Threads * 16u); });
        std::string failures;
        std::uint32_t wrong = 0;
        for (std::uint32_t thread = 0; thread < Threads; ++thread) {
            const bool covered = texels[thread].x * PlaneBytes / Width < bytes;
            const auto expected = covered ? after : before;
            const auto found = landed[thread * 4u];
            if (found != expected && wrong++ == 0u) failures = "texel (" + std::to_string(texels[thread].x) + ", " + std::to_string(texels[thread].y) + ") holds " + hex(found) + " and not " + hex(expected);
        }
        return wrong == 0u ? std::string() : failures + ", " + std::to_string(wrong) + " texels are wrong\n";
    }

    std::string IntoFormerImage(std::uint32_t round) {
        const GuestBlock image(PlaneBytes);
        std::vector<std::uint32_t> commands;
        storeImage(commands, image.At(), 0x3f300000u + round);
        submit(commands, 0u, [] {});
        const auto moved = pattern(round + 500u, TileBytes);
        const auto beside = pattern(round + 600u, PlaneBytes - TileBytes);
        input.Write(0, moved);
        image.Write(TileBytes, beside);
        commands.clear();
        copyByPacket(commands, input.At(), image.At(), TileBytes);
        auto expected = moved;
        expected.insert(expected.end(), beside.begin(), beside.end());
        return seen(commands, image, expected);
    }

    std::string OutOfFormerImage(std::uint32_t round) {
        const GuestBlock image(PlaneBytes);
        std::vector<std::uint32_t> commands;
        storeImage(commands, image.At(), 0x3f400000u + round);
        submit(commands, 0u, [] {});
        const auto fresh = pattern(round + 700u, TileBytes);
        image.Write(TileBytes, fresh);
        commands.clear();
        copyByPacket(commands, image.At(TileBytes), keptCopy.At(), TileBytes);
        return seen(commands, keptCopy, fresh);
    }

    std::string BesideLandedLabel(std::uint32_t round) {
        const auto stamp = 0x6b000000u + round;
        const auto place = stamped.At(TileBytes + StampWord * 4u);
        std::vector<std::uint32_t> commands;
        copyByShader(commands, stamped.At(), output.At(), FeedbackBytes);
        Append(commands, 0x49, {0x06200504u, 0x20000000u, Low(place), High(place), stamp, 0u, 0u});
        submit(commands, 0u, [] {});
        auto written = pattern(round + 400u, TileBytes);
        input.Write(0, written);
        commands.clear();
        copyByShader(commands, input.At(), stamped.At(), TileBytes);
        copyByPacket(commands, stamped.At(), keptCopy.At(), FeedbackBytes);
        written.resize(FeedbackBytes / 4u, 0u);
        written[TileBytes / 4u + StampWord] = stamp;
        return seen(commands, keptCopy, written);
    }

    std::string BesideLabel(std::uint32_t round) {
        const GuestBlock source(2u * TileBytes);
        const GuestBlock destination(2u * TileBytes);
        auto written = pattern(round + 300u, FeedbackBytes);
        input.Write(0, written);
        const auto stamp = 0x5a000000u + round;
        std::vector<std::uint32_t> commands;
        copyByShader(commands, input.At(), source.At(), FeedbackBytes);
        const auto place = source.At(StampWord * 4u);
        Append(commands, 0x49, {0x06200504u, 0x20000000u, Low(place), High(place), stamp, 0u, 0u});
        Append(commands, 0x3c, {0x13u, Low(place), High(place), stamp, 0xffffffffu, 0x10u});
        copyByPacket(commands, source.At(), destination.At(), FeedbackBytes);
        written[StampWord] = stamp;
        return seen(commands, destination, written);
    }

    std::string AfterWaitOnStore(std::uint32_t round) {
        const GuestBlock source(2u * TileBytes);
        const GuestBlock destination(2u * TileBytes);
        const auto written = pattern(round + 800u, FeedbackBytes);
        input.Write(0, written);
        std::vector<std::uint32_t> commands;
        copyByShader(commands, input.At(), source.At(), FeedbackBytes);
        const auto place = source.At(StampWord * 4u);
        Append(commands, 0x3c, {0x13u, Low(place), High(place), written[StampWord], 0xffffffffu, 0x10u});
        copyByPacket(commands, source.At(), destination.At(), FeedbackBytes);
        return seen(commands, destination, written);
    }

    std::string OutOfSleepingMemory(std::uint32_t round) {
        const GuestBlock sleeper(SleeperBytes);
        const GuestBlock destination(2u * TileBytes);
        const auto written = asleepWithNewBytes(sleeper, round);
        constexpr std::uint32_t Place = 1021u * PageBytes + 512u;
        std::vector<std::uint32_t> commands;
        copyByPacket(commands, sleeper.At(Place), destination.At(), FeedbackBytes);
        const auto from = written.begin() + Place / 4u;
        return seen(commands, destination, {from, from + FeedbackBytes / 4u});
    }

    std::string IntoSleepingMemory(std::uint32_t round) {
        const GuestBlock sleeper(SleeperBytes);
        auto written = asleepWithNewBytes(sleeper, round);
        constexpr std::uint32_t Place = PageBytes + 512u;
        const auto copied = pattern(round + 1100u, PageBytes);
        kept.Write(0, copied);
        std::vector<std::uint32_t> commands;
        copyByPacket(commands, kept.At(), sleeper.At(Place), PageBytes);
        std::ranges::copy(copied, written.begin() + Place / 4u);
        written.resize(FeedbackBytes / 4u);
        return seen(commands, sleeper, written);
    }

private:
    std::vector<std::uint32_t> asleepWithNewBytes(const GuestBlock& sleeper, std::uint32_t round) {
        const GuestBlock read(SleeperBytes);
        sleeper.Write(0, pattern(round + 900u, SleeperBytes));
        std::vector<std::uint32_t> commands;
        copyByShader(commands, sleeper.At(), read.At(), SleeperBytes);
        submit(commands, 0u, [] {});
        for (std::uint32_t frame = 0; frame < SleepFrames; ++frame) {
            const std::array changed{frame};
            for (std::uint32_t at = 0; at < SleeperBytes; at += PageBytes) sleeper.Write(at, changed);
            commands.clear();
            copyByShader(commands, input.At(), output.At(), GroupBytes);
            submit(commands, 0u, [] {});
            AgcDriver::Unified::RouteMemory::AdvanceFrame();
        }
        const auto& pages = AgcDriver::Unified::MemoryCore::Get().Pages();
        for (std::uint32_t at = 0; at < SleeperBytes; at += PageBytes) Require(pages.SleepingIn(sleeper.At(at), PageBytes), "memory copy: a page that is written every frame and never read does not sleep");
        auto written = pattern(round + 1000u, SleeperBytes);
        sleeper.Write(0, written);
        return written;
    }

    static std::vector<std::uint32_t> pattern(std::uint32_t seed, std::uint32_t bytes) {
        std::vector<std::uint32_t> words(bytes / 4u);
        for (std::uint32_t word = 0; word < words.size(); ++word) words[word] = (seed + 1u) * 0x9e3779b1u ^ word * 0x85ebca77u;
        return words;
    }

    static std::string hex(std::uint32_t value) {
        char text[16];
        std::snprintf(text, sizeof(text), "0x%08x", value);
        return text;
    }

    static std::string compare(const char* where, const std::vector<std::uint32_t>& found, const std::vector<std::uint32_t>& expected) {
        if (found == expected) return {};
        if (found.size() != expected.size()) return std::string(where) + ": wrong size\n";
        std::size_t wrong = 0;
        std::size_t first = found.size();
        for (std::size_t word = 0; word < found.size(); ++word) {
            if (found[word] == expected[word]) continue;
            first = std::min(first, word);
            ++wrong;
        }
        return std::string(where) + ": word " + std::to_string(first) + " holds " + hex(found[first]) + " and not " + hex(expected[first]) + ", " + std::to_string(wrong) + " of " + std::to_string(found.size()) + " are wrong\n";
    }

    void dispatch(std::vector<std::uint32_t>& commands, const GuestBlock& code, const UserData& user, std::uint32_t threads, std::uint32_t groups, bool groupIndex) {
        ++dispatches;
        const auto address = code.At();
        Append(commands, 0x76, {0x20c, static_cast<std::uint32_t>(address >> 8u)});
        Append(commands, 0x76, {0x20d, static_cast<std::uint32_t>(address >> 40u) & 0xffu});
        Append(commands, 0x76, {0x207, threads});
        Append(commands, 0x76, {0x208, 1u});
        Append(commands, 0x76, {0x209, 1u});
        Append(commands, 0x76, {0x213, (static_cast<std::uint32_t>(user.size()) << 1u) | (groupIndex ? 1u << 7u : 0u)});
        for (std::uint32_t word = 0; word < user.size(); ++word) Append(commands, 0x76, {0x240 + word, user[word]});
        Append(commands, 0x15, {groups, 1u, 1u, 0x41u});
    }

    void copyByShader(std::vector<std::uint32_t>& commands, std::uint64_t from, std::uint64_t to, std::uint32_t bytes) {
        UserData user{};
        const auto read = BufferDescriptor(from, bytes);
        const auto written = BufferDescriptor(to, bytes);
        std::ranges::copy(read, user.begin());
        std::ranges::copy(written, user.begin() + 4);
        dispatch(commands, copyCode, user, Threads, (bytes + GroupBytes - 1u) / GroupBytes, true);
    }

    void storeImage(std::vector<std::uint32_t>& commands, std::uint64_t image, std::uint32_t value) {
        UserData user{};
        user[4] = value;
        std::ranges::copy(TextureDescriptor(image), user.begin() + 8);
        dispatch(commands, storeCode, user, Width, Height, true);
    }

    void loadImage(std::vector<std::uint32_t>& commands, std::uint64_t image) {
        UserData user{};
        std::ranges::copy(BufferDescriptor(coordinates.At(), Threads * 16u), user.begin());
        std::ranges::copy(BufferDescriptor(output.At(), Threads * 16u), user.begin() + 4);
        std::ranges::copy(TextureDescriptor(image), user.begin() + 8);
        dispatch(commands, loadCode, user, Threads, 1u, false);
    }

    std::string seen(std::vector<std::uint32_t>& commands, const GuestBlock& destination, const std::vector<std::uint32_t>& expected) {
        const auto bytes = static_cast<std::uint32_t>(expected.size() * 4u);
        copyByShader(commands, destination.At(), output.At(), bytes);
        std::vector<std::uint32_t> landed;
        std::vector<std::uint32_t> read;
        submit(commands, 1u, [&] {
            landed = destination.Read(bytes);
            read = output.Read(bytes);
        });
        return compare("read by the CPU", landed, expected) + compare("read by a shader", read, expected);
    }

    static void copyByPacket(std::vector<std::uint32_t>& commands, std::uint64_t from, std::uint64_t to, std::uint32_t bytes) {
        Append(commands, 0x50, {0u, Low(from), High(from), Low(to), High(to), bytes});
    }

    void submit(std::vector<std::uint32_t>& commands, std::uint32_t copies, const std::function<void()>& atLabel) {
        ++released;
        const auto label = labels.At();
        Append(commands, 0x49, {0x06200504u, 0x20000000u, Low(label), High(label), released, 0u, 0u});
        const auto before = Loop::Counts();
        auto& driver = AgcDriver::DriverDetail::Driver::Get();
        const auto serial = driver.SerialProgress().first;
        const Packet packet{commands.data(), static_cast<std::uint32_t>(commands.size()), 0, {}};
        Require(sceAgcDriverSubmitDcb(&packet) == 0, "memory copy: the submission failed");
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(20);
        while (labels.Landed(4u).front() != released && std::chrono::steady_clock::now() < deadline) std::this_thread::sleep_for(std::chrono::microseconds(200));
        Require(labels.Landed(4u).front() == released, "memory copy: the label behind the copy did not land");
        atLabel();
        AgcDriverWaitIdle_nid_postfix();
        Require(Loop::WaitCaughtUp(std::chrono::seconds(20)), "memory copy: the recorder did not catch up");
        const auto [accepted, completed] = driver.SerialProgress();
        Require(accepted == serial + 1u && completed == accepted, "memory copy: the submission did not complete");
        const auto after = Loop::Counts();
        Require(after.refused == before.refused && after.copies == before.copies + copies, "memory copy: the copy was not taken by the record loop");
        Require(after.dispatches == before.dispatches + dispatches, "memory copy: a dispatch was not recorded");
        dispatches = 0;
        CopiesOnGpu += copies - static_cast<std::uint32_t>(after.copiesOnCpu - before.copiesOnCpu);
    }

public:
    std::uint32_t CopiesOnGpu = 0;

private:
    GuestBlock copyCode{TileBytes};
    GuestBlock storeCode{TileBytes};
    GuestBlock loadCode{TileBytes};
    GuestBlock coordinates{TileBytes};
    GuestBlock output{2u * TileBytes};
    GuestBlock input{PlaneBytes};
    GuestBlock kept{2u * TileBytes};
    GuestBlock keptCopy{2u * TileBytes};
    GuestBlock stamped{2u * TileBytes};
    GuestBlock labels{TileBytes};
    std::array<Texel, Threads> texels{};
    std::uint32_t released = 0;
    std::uint32_t dispatches = 0;
};

struct Case {
    const char* name;
    std::function<std::string(Scene&, std::uint32_t)> run;
    bool onGpu;
};

}

int main() {
    try {
        Scene scene;
        const bool copiesOnGpu = std::getenv("APS5_RECODE_NO_COPIES_IN_MIRROR") == nullptr;
        const std::vector<Case> cases{
            {"a buffer the GPU wrote", [](Scene& held, std::uint32_t round) { return held.Whole(round); }, true},
            {"a buffer the GPU and the CPU wrote", [](Scene& held, std::uint32_t round) { return held.PartlyFromCpu(round); }, true},
            {"an image the GPU stored to", [](Scene& held, std::uint32_t round) { return held.FromImage(round); }, true},
            {"GPU bytes over an image the GPU stored to", [](Scene& held, std::uint32_t round) { return held.OverImage(round, PlaneBytes, false); }, true},
            {"GPU bytes over half an image the GPU stored to", [](Scene& held, std::uint32_t round) { return held.OverImage(round, TileBytes, false); }, true},
            {"CPU bytes over an image the GPU stored to", [](Scene& held, std::uint32_t round) { return held.OverImage(round, PlaneBytes, true); }, true},
            {"CPU bytes over half an image the GPU stored to", [](Scene& held, std::uint32_t round) { return held.OverImage(round, TileBytes, true); }, true},
            {"CPU bytes into a former image beside new CPU bytes", [](Scene& held, std::uint32_t round) { return held.IntoFormerImage(round); }, true},
            {"new CPU bytes in a former image", [](Scene& held, std::uint32_t round) { return held.OutOfFormerImage(round); }, true},
            {"memory that sleeps", [](Scene& held, std::uint32_t round) { return held.OutOfSleepingMemory(round); }, false},
            {"new bytes into memory that sleeps", [](Scene& held, std::uint32_t round) { return held.IntoSleepingMemory(round); }, false},
            {"a buffer with a label in flight", [](Scene& held, std::uint32_t round) { return held.BesideLabel(round); }, false},
            {"a buffer with a landed label", [](Scene& held, std::uint32_t round) { return held.BesideLandedLabel(round); }, false},
            {"a buffer behind a wait on a word a shader wrote", [](Scene& held, std::uint32_t round) { return held.AfterWaitOnStore(round); }, false},
        };
        std::uint32_t failed = 0;
        for (const auto& test : cases) {
            scene.CopiesOnGpu = 0;
            for (std::uint32_t round = 0; round < Rounds; ++round) {
                const auto failure = test.run(scene, round);
                std::printf("copy of %s, round %u: %s\n%s", test.name, round, failure.empty() ? "passed" : "FAILED", failure.c_str());
                std::fflush(stdout);
                failed += failure.empty() ? 0u : 1u;
            }
            std::printf("  %u of %u copies in the mirror\n", scene.CopiesOnGpu, Rounds);
            if (scene.CopiesOnGpu != (test.onGpu && copiesOnGpu ? Rounds : 0u)) {
                std::puts("  FAILED: the copies were not made where they should be");
                ++failed;
            }
        }
        AgcDriverShutdown_nid_postfix();
        if (failed != 0u) return 1;
        std::puts("unified memory copy tests passed");
        return 0;
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        AgcDriverShutdown_nid_postfix();
        return 1;
    }
}

#else
int main() {
    std::puts("skipped, the unified backend is not built");
    return VulkanTestSkipped;
}
#endif
