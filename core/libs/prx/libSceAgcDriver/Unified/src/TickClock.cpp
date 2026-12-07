#include "prx/libSceAgcDriver/Unified/include/TickClock.hpp"

namespace AgcDriver::Unified {

double TickNanoseconds() noexcept {
#if defined(__x86_64__)
    const auto wallStart = std::chrono::steady_clock::now();
    const auto tickStart = __rdtsc();
    auto wallEnd = wallStart;
    while (wallEnd - wallStart < std::chrono::milliseconds(5)) wallEnd = std::chrono::steady_clock::now();
    const auto tickEnd = __rdtsc();
    const auto nanoseconds = static_cast<double>(std::chrono::duration_cast<std::chrono::nanoseconds>(wallEnd - wallStart).count());
    return tickEnd > tickStart ? nanoseconds / static_cast<double>(tickEnd - tickStart) : 1.0;
#else
    return 1.0;
#endif
}

}
