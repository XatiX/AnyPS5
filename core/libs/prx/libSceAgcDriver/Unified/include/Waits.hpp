#ifndef CORE_LIBS_PRX_LIBSCEAGCDRIVER_UNIFIED_INCLUDE_WAITS_HPP
#define CORE_LIBS_PRX_LIBSCEAGCDRIVER_UNIFIED_INCLUDE_WAITS_HPP

#include <atomic>
#include <cstdint>
#include <string>

namespace AgcDriver::Unified::Waits {

enum class Kind : std::uint32_t { Encoder, EncoderRoom, Record, Lane, LaneRoom, Count };

enum class Timed : std::uint32_t { GuestLabel, ParkedSubmit, LockBusy, NoTimeline, Safety, Count };

struct Counts {
    std::uint64_t sleeps = 0;
    std::uint64_t wakes = 0;
    std::uint64_t spinHits = 0;
    std::uint64_t timeouts = 0;
    std::uint64_t samples = 0;
    std::uint64_t latencyNanoseconds = 0;
    std::uint64_t asleepNanoseconds = 0;
};

constexpr std::int64_t SpinNanoseconds = 15000;

[[nodiscard]] bool Enabled();
void SetEnabled(bool enabled);
[[nodiscard]] bool FutexEnabled();
void AtomicWait(const std::atomic<std::uint64_t>& value, std::uint64_t expected);
void AtomicWait(const std::atomic<std::uint32_t>& value, std::uint32_t expected);
void AtomicWakeOne(std::atomic<std::uint64_t>& value);
void AtomicWakeOne(std::atomic<std::uint32_t>& value);
void AtomicWakeAll(std::atomic<std::uint64_t>& value);
void AtomicWakeAll(std::atomic<std::uint32_t>& value);
[[nodiscard]] std::int64_t Now();
void Pause();
void NoteSpinHit(Kind kind);
void NoteWake(Kind kind);
void NoteSleep(Kind kind, std::int64_t sleptAt, bool timedOut = false);
void NoteTimed(Timed reason);
[[nodiscard]] Counts Total(Kind kind);
[[nodiscard]] std::uint64_t TimedTotal(Timed reason);
[[nodiscard]] std::string CensusLine();

template <typename TReady>
bool Spin(Kind kind, TReady&& ready) {
    const auto until = Now() + SpinNanoseconds;
    for (;;) {
        for (int round = 0; round < 32; ++round) {
            if (ready()) {
                NoteSpinHit(kind);
                return true;
            }
            Pause();
        }
        if (Now() >= until) return false;
    }
}

}

#endif
