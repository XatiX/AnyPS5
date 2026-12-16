#pragma once

#include "StoryFrame.hpp"

#include <cstddef>
#include <cstdint>

// The guest "waiting on" sampler of the story (APS5_STORY=1): what each guest thread is in, its last
// marked calls, file traffic and errors. Hooks only count and record; the state line's composer asks
// for the lines and prints them. See BLACKSCREEN-TOOLING.md.

struct WaitStory {
    struct Thread {
        char name[32];
        const char* fn;
        char object[32];
        double seconds;
        std::uint32_t cpuPercent;
        bool main;
    } threads[4];
    std::uint32_t threadCount;
    std::uint64_t opens, readBytes, errors;
    const char* topErrorFn;
    std::int32_t topErrorCode;
};

extern "C" double StoryEvery_nid_no_patch() noexcept;
extern "C" double StorySeconds_nid_no_patch() noexcept;

// Every name passed as `fn` must be a string literal: only the pointer is kept.
extern "C" void StoryThread_nid_no_patch(const char* name, bool main) noexcept;
extern "C" void StoryThreadExit_nid_no_patch() noexcept;
// Renames another thread by its host thread id.
extern "C" void StoryThreadNamed_nid_no_patch(std::uint64_t tid, const char* name) noexcept;
extern "C" int StoryWaitEnter_nid_no_patch(const char* fn, const void* object, const char* objectName) noexcept;
extern "C" void StoryWaitLeave_nid_no_patch(int token) noexcept;
extern "C" void StoryCall_nid_no_patch(const char* fn) noexcept;
extern "C" void StoryFileOpen_nid_no_patch(const char* fn, const char* path, bool failed) noexcept;
extern "C" void StoryFileRead_nid_no_patch(const char* fn, std::uint64_t bytes) noexcept;
extern "C" void StoryError_nid_no_patch(const char* fn, std::int32_t code) noexcept;

// Writes this period's wait, call, file and error lines into `out`, fills `snapshot` and starts the
// next period. Returns the length written (always terminated when capacity is not zero).
extern "C" std::size_t StoryWaitReport_nid_no_patch(char* out, std::size_t capacity, WaitStory* snapshot) noexcept;

inline bool StoryOn() noexcept {
    static const bool on = StoryEnabled_nid_no_patch();
    return on;
}

class StoryWaitScope {
public:
    explicit StoryWaitScope(const char* fn, const void* object = nullptr, const char* objectName = nullptr)
        : token(StoryOn() ? StoryWaitEnter_nid_no_patch(fn, object, objectName) : -1) {}
    ~StoryWaitScope() {
        if (token >= 0) StoryWaitLeave_nid_no_patch(token);
    }
    StoryWaitScope(const StoryWaitScope&) = delete;
    StoryWaitScope& operator=(const StoryWaitScope&) = delete;

private:
    int token;
};

// Records what a read returned: bytes moved, or the error code.
inline std::int64_t StoryReadResult(const char* fn, std::int64_t result) noexcept {
    if (!StoryOn()) return result;
    if (result < 0) StoryError_nid_no_patch(fn, static_cast<std::int32_t>(result));
    else StoryFileRead_nid_no_patch(fn, static_cast<std::uint64_t>(result));
    return result;
}
