#ifndef CORE_LIBS_PRX_LIBSCEAGCDRIVER_UNIFIED_INCLUDE_FRAMETIMELINE_HPP
#define CORE_LIBS_PRX_LIBSCEAGCDRIVER_UNIFIED_INCLUDE_FRAMETIMELINE_HPP

#include <cstdint>

namespace AgcDriver::Unified::FrameTimeline {

enum class Point : std::uint32_t { GameFirst, GameFlip, LaneFlip, RecordFlip, Released, Count };

[[nodiscard]] bool Active();
void Note(Point point);
void NoteSubmission(bool flips);
[[nodiscard]] std::int64_t Now();
void NoteConsume(std::int64_t started);
void NoteSubmitted(std::uint64_t serial);
[[nodiscard]] std::int64_t SubmittedAt(std::uint64_t serial);
[[nodiscard]] std::int64_t SteadyNow();

class SubmitCost {
public:
    SubmitCost();
    ~SubmitCost();
    SubmitCost(const SubmitCost&) = delete;
    SubmitCost& operator=(const SubmitCost&) = delete;

private:
    std::int64_t started = 0;
};

}

#endif
