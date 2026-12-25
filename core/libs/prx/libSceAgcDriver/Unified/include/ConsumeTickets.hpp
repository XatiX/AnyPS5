#ifndef CORE_LIBS_PRX_LIBSCEAGCDRIVER_UNIFIED_INCLUDE_CONSUMETICKETS_HPP
#define CORE_LIBS_PRX_LIBSCEAGCDRIVER_UNIFIED_INCLUDE_CONSUMETICKETS_HPP

#include "prx/libSceAgcDriver/Unified/include/FastLock.hpp"
#include <atomic>
#include <cstdint>
#include <mutex>
#include <utility>

namespace AgcDriver::Unified {

class ConsumeTickets {
public:
    [[nodiscard]] std::uint64_t Take() noexcept { return taken.fetch_add(1u, std::memory_order_acq_rel) + 1u; }

    template <typename TConsume>
    bool Cover(std::uint64_t ticket, TConsume&& consume) {
        if (covered.load(std::memory_order_acquire) >= ticket) return false;
        std::lock_guard lock(mutex);
        if (covered.load(std::memory_order_relaxed) >= ticket) return false;
        const auto through = taken.load(std::memory_order_acquire);
        std::forward<TConsume>(consume)();
        covered.store(through, std::memory_order_release);
        return true;
    }

private:
    std::atomic<std::uint64_t> taken{0};
    std::atomic<std::uint64_t> covered{0};
    SrwMutex mutex;
};

}

#endif
