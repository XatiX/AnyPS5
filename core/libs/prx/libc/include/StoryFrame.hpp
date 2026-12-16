#pragma once

#include <cstddef>
#include <cstdint>

// The frame story: what wrote the presented image, what was skipped, and whether the image is black.
// APS5_STORY=1 turns it on; otherwise every call returns after one cached test. Hooks only count;
// the Story printer reads the snapshots. See BLACKSCREEN-TOOLING.md.

enum class StoryWriter : std::uint8_t { None, Draw, Dispatch, Clear, Copy, Count };

struct StoryFrameWindow {
    std::uint64_t presents, sampled, black, draws, dispatches, clears, copies, skipped, refused, zeroArea;
    double firstPictureT; // seconds since start; negative: never
    float meanLuma, maxLuma; // of the last sampled present
};

struct StoryDisplayBuffer {
    std::uint64_t address, bytes;
    std::uint32_t width, height, format;
    std::uint64_t writes, byKind[static_cast<std::size_t>(StoryWriter::Count)];
    std::uint64_t lastProgram;
    StoryWriter lastKind;
    std::uint64_t source[4], sourceWrites[4]; // images the last writer sampled, and writes to each this window
    std::uint32_t sources;
};

struct StorySkip {
    const char* reason;
    std::uint64_t count;
};

struct StoryPipelineWindow {
    std::uint32_t compiles;
    double totalMs, longestMs;
    struct {
        std::uint32_t queue;
        double seconds;
    } parked[3];
    std::uint32_t parkedCount;
};

struct StoryFrameSnapshot {
    StoryFrameWindow window;
    StoryDisplayBuffer displays[16];
    std::uint32_t displayCount;
    std::uint64_t shownAddress;
    const char* shownSource;
    StorySkip skips[8];
    std::uint32_t skipCount;
    StoryPipelineWindow pipelines;
};

extern "C" bool StoryEnabled_nid_no_patch() noexcept;
extern "C" void StoryDisplayRegister_nid_no_patch(std::uint64_t address, std::uint64_t bytes, std::uint32_t width, std::uint32_t height, std::uint32_t format) noexcept;
// One draw, dispatch, clear or copy that wrote [address, address + bytes). sources: images it sampled.
// counts is false for the second and later ranges of one piece of work.
extern "C" void StoryWrite_nid_no_patch(StoryWriter kind, std::uint64_t address, std::uint64_t bytes, std::uint64_t program, const std::uint64_t* sources, std::uint32_t sourceCount, bool counts) noexcept;
// reason must be a string literal.
extern "C" void StorySkipped_nid_no_patch(const char* reason, bool refused) noexcept;
extern "C" void StoryZeroArea_nid_no_patch() noexcept;
// source must be a string literal ("gpu-image", "linear-cpu", "dcc-clear", "guest-memory", "black").
extern "C" void StoryPresented_nid_no_patch(std::uint64_t address, const char* source) noexcept;
// True at most four times a window: read back the image being presented and report it with StoryLuma.
extern "C" bool StoryWantsLuma_nid_no_patch() noexcept;
extern "C" void StoryLuma_nid_no_patch(float mean, float max) noexcept;
extern "C" void StoryPipelineCompiled_nid_no_patch(double milliseconds) noexcept;
extern "C" void StoryQueueParked_nid_no_patch(std::uint32_t queue, bool parked) noexcept;
// Copies the window and starts the next one.
extern "C" void StoryFrameTake_nid_no_patch(StoryFrameSnapshot* out) noexcept;
