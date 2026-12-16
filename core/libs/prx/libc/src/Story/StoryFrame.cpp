#include "prx/libc/include/StoryFrame.hpp"
#include "prx/libc/include/StoryState.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <mutex>

namespace {

constexpr float BlackLuma = 2.0f / 255.0f;
constexpr std::uint32_t LumaSamples = 4;

struct Target {
    std::uint64_t address, writes, window;
};

struct State {
    std::mutex mutex;
    std::chrono::steady_clock::time_point start = std::chrono::steady_clock::now();
    StoryFrameSnapshot frame{};
    double firstPictureT = -1.0;
    std::uint64_t window = 1;
    std::array<Target, 64> targets{};
    std::uint32_t nextTarget = 0, lumaAsked = 0;
    std::array<std::chrono::steady_clock::time_point, 3> parkedSince{};
    std::array<bool, 3> parked{};
    std::array<std::uint32_t, 3> parkedQueue{};

    double Now() const { return std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count(); }
};

State& Get() {
    static State state;
    return state;
}

bool Overlaps(std::uint64_t a, std::uint64_t aBytes, std::uint64_t b, std::uint64_t bBytes) {
    return a < b + bBytes && b < a + aBytes;
}

std::uint64_t TargetWrites(const State& state, std::uint64_t address) {
    for (const auto& target : state.targets) {
        if (target.address == address && target.window == state.window) return target.writes;
    }
    return 0;
}

void NoteTarget(State& state, std::uint64_t address) {
    for (auto& target : state.targets) {
        if (target.address != address) continue;
        if (target.window != state.window) target = {address, 0, state.window};
        ++target.writes;
        return;
    }
    state.targets[state.nextTarget++ % state.targets.size()] = {address, 1, state.window};
}

}

extern "C" bool StoryEnabled_nid_no_patch() noexcept {
    static const bool enabled = [] {
        const char* text = std::getenv("APS5_STORY");
        const bool on = text != nullptr && text[0] != '\0' && std::strcmp(text, "0") != 0;
        if (on) StoryPrinterStart_nid_no_patch();
        return on;
    }();
    return enabled;
}

extern "C" void StoryDisplayRegister_nid_no_patch(std::uint64_t address, std::uint64_t bytes, std::uint32_t width, std::uint32_t height, std::uint32_t format) noexcept {
    if (!StoryEnabled_nid_no_patch() || address == 0) return;
    auto& state = Get();
    std::lock_guard lock(state.mutex);
    auto& frame = state.frame;
    std::uint32_t index = 0;
    while (index < frame.displayCount && frame.displays[index].address != address) ++index;
    if (index == std::size(frame.displays)) return;
    if (index < frame.displayCount && frame.displays[index].bytes == bytes) return; // known: keep its counts
    auto& display = frame.displays[index];
    if (index == frame.displayCount) ++frame.displayCount;
    display = StoryDisplayBuffer{};
    display.address = address;
    display.bytes = bytes;
    display.width = width;
    display.height = height;
    display.format = format;
}

extern "C" void StoryWrite_nid_no_patch(StoryWriter kind, std::uint64_t address, std::uint64_t bytes, std::uint64_t program, const std::uint64_t* sources, std::uint32_t sourceCount, bool counts) noexcept {
    if (!StoryEnabled_nid_no_patch() || kind == StoryWriter::None || kind >= StoryWriter::Count) return;
    auto& state = Get();
    std::lock_guard lock(state.mutex);
    auto& window = state.frame.window;
    if (!counts) {
    } else if (kind == StoryWriter::Draw) ++window.draws;
    else if (kind == StoryWriter::Dispatch) ++window.dispatches;
    else if (kind == StoryWriter::Clear) ++window.clears;
    else ++window.copies;
    if (address == 0 || bytes == 0) return;
    NoteTarget(state, address);
    for (std::uint32_t index = 0; index < state.frame.displayCount; ++index) {
        auto& display = state.frame.displays[index];
        if (!Overlaps(address, bytes, display.address, display.bytes)) continue;
        ++display.writes;
        ++display.byKind[static_cast<std::size_t>(kind)];
        display.lastKind = kind;
        display.lastProgram = program;
        display.sources = std::min<std::uint32_t>(sources != nullptr ? sourceCount : 0, std::size(display.source));
        for (std::uint32_t source = 0; source < display.sources; ++source) display.source[source] = sources[source];
    }
}

extern "C" void StorySkipped_nid_no_patch(const char* reason, bool refused) noexcept {
    if (!StoryEnabled_nid_no_patch() || reason == nullptr) return;
    auto& state = Get();
    std::lock_guard lock(state.mutex);
    auto& frame = state.frame;
    ++(refused ? frame.window.refused : frame.window.skipped);
    std::uint32_t index = 0;
    while (index < frame.skipCount && std::strcmp(frame.skips[index].reason, reason) != 0) ++index;
    if (index == std::size(frame.skips)) return;
    if (index == frame.skipCount) frame.skips[frame.skipCount++] = {reason, 0};
    ++frame.skips[index].count;
}

extern "C" void StoryZeroArea_nid_no_patch() noexcept {
    if (!StoryEnabled_nid_no_patch()) return;
    auto& state = Get();
    std::lock_guard lock(state.mutex);
    ++state.frame.window.zeroArea;
}

extern "C" void StoryPresented_nid_no_patch(std::uint64_t address, const char* source) noexcept {
    if (!StoryEnabled_nid_no_patch()) return;
    auto& state = Get();
    std::lock_guard lock(state.mutex);
    ++state.frame.window.presents;
    state.frame.shownAddress = address;
    state.frame.shownSource = source;
}

extern "C" bool StoryWantsLuma_nid_no_patch() noexcept {
    if (!StoryEnabled_nid_no_patch()) return false;
    auto& state = Get();
    std::lock_guard lock(state.mutex);
    // Spread the samples over the window: one in every 64 presents, at most four.
    if (state.lumaAsked >= LumaSamples || state.frame.window.presents < 64u * state.lumaAsked) return false;
    ++state.lumaAsked;
    return true;
}

extern "C" void StoryLuma_nid_no_patch(float mean, float max) noexcept {
    if (!StoryEnabled_nid_no_patch()) return;
    auto& state = Get();
    std::lock_guard lock(state.mutex);
    auto& window = state.frame.window;
    ++window.sampled;
    window.meanLuma = mean;
    window.maxLuma = max;
    if (max <= BlackLuma) ++window.black;
    else if (state.firstPictureT < 0.0) state.firstPictureT = state.Now();
}

extern "C" void StoryPipelineCompiled_nid_no_patch(double milliseconds) noexcept {
    if (!StoryEnabled_nid_no_patch()) return;
    auto& state = Get();
    std::lock_guard lock(state.mutex);
    auto& pipelines = state.frame.pipelines;
    ++pipelines.compiles;
    pipelines.totalMs += milliseconds;
    pipelines.longestMs = std::max(pipelines.longestMs, milliseconds);
}

extern "C" void StoryQueueParked_nid_no_patch(std::uint32_t queue, bool parked) noexcept {
    if (!StoryEnabled_nid_no_patch()) return;
    auto& state = Get();
    std::lock_guard lock(state.mutex);
    for (std::size_t slot = 0; slot < state.parked.size(); ++slot) {
        if (!state.parked[slot] || state.parkedQueue[slot] != queue) continue;
        state.parked[slot] = parked;
        return;
    }
    if (!parked) return;
    for (std::size_t slot = 0; slot < state.parked.size(); ++slot) {
        if (state.parked[slot]) continue;
        state.parked[slot] = true;
        state.parkedQueue[slot] = queue;
        state.parkedSince[slot] = std::chrono::steady_clock::now();
        return;
    }
}

extern "C" void StoryFrameTake_nid_no_patch(StoryFrameSnapshot* out) noexcept {
    if (out == nullptr) return;
    auto& state = Get();
    std::lock_guard lock(state.mutex);
    auto& frame = state.frame;
    *out = frame;
    out->window.firstPictureT = state.firstPictureT;
    for (std::uint32_t index = 0; index < out->displayCount; ++index) {
        auto& display = out->displays[index];
        for (std::uint32_t source = 0; source < display.sources; ++source) display.sourceWrites[source] = TargetWrites(state, display.source[source]);
    }
    out->pipelines.parkedCount = 0;
    for (std::size_t slot = 0; slot < state.parked.size(); ++slot) {
        if (!state.parked[slot]) continue;
        auto& entry = out->pipelines.parked[out->pipelines.parkedCount++];
        entry.queue = state.parkedQueue[slot];
        entry.seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - state.parkedSince[slot]).count();
    }
    frame.window = StoryFrameWindow{};
    frame.pipelines = StoryPipelineWindow{};
    frame.skipCount = 0;
    for (std::uint32_t index = 0; index < frame.displayCount; ++index) {
        auto& display = frame.displays[index];
        display.writes = 0;
        for (auto& count : display.byKind) count = 0;
    }
    state.lumaAsked = 0;
    ++state.window;
}
