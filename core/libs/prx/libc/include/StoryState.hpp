#pragma once

#include "StoryFrame.hpp"

// The one printer of the story: every APS5_STORY_EVERY seconds (default 10) it takes the snapshots and writes the
// `[story]` lines to stderr. It has its own thread, so a title that stops presenting still gets a line.

// What the title is waiting on in the same window.
struct StoryWait {
    std::uint64_t readBytes, errors;
    const char* mainFunction; // null when the main thread is in no call
    const char* mainObject;
    double mainSeconds;
};

// Writes the lines for one window into out, always terminated. wait may be null.
extern "C" void StoryStateFormat_nid_no_patch(const StoryFrameSnapshot* frame, const StoryWait* wait, double time, double period, char* out, std::size_t size) noexcept;
extern "C" void StoryPrinterStart_nid_no_patch() noexcept;
// The printer's last lines, for the overlay page; empty before its first window.
extern "C" void StoryStateLatest_nid_no_patch(char* out, std::size_t size) noexcept;
