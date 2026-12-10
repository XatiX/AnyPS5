#ifndef CORE_LIBS_PRX_LIBSCEAGCDRIVER_UNIFIED_INCLUDE_TICKCLOCK_HPP
#define CORE_LIBS_PRX_LIBSCEAGCDRIVER_UNIFIED_INCLUDE_TICKCLOCK_HPP

#include <chrono>
#include <cstdint>
#if defined(__x86_64__)
#include <x86intrin.h>
#endif

namespace AgcDriver::Unified {

[[nodiscard]] double TickNanoseconds() noexcept;

struct TickClock {
    using rep = std::int64_t;
    using period = std::nano;
    using duration = std::chrono::nanoseconds;
    using time_point = std::chrono::time_point<TickClock>;
    static constexpr bool is_steady = true;

    static time_point now() noexcept {
#if defined(__x86_64__)
        static const double scale = TickNanoseconds();
        return time_point(duration(static_cast<rep>(static_cast<double>(__rdtsc()) * scale)));
#else
        return time_point(std::chrono::duration_cast<duration>(std::chrono::steady_clock::now().time_since_epoch()));
#endif
    }
};

}

#endif
