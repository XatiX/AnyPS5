#ifndef CORE_LIBS_PRX_LIBSCEAGCDRIVER_UNIFIED_INCLUDE_CONSUMEPUBLISHES_HPP
#define CORE_LIBS_PRX_LIBSCEAGCDRIVER_UNIFIED_INCLUDE_CONSUMEPUBLISHES_HPP

#include "prx/libSceAgcDriver/Unified/include/PageTable.hpp"
#include <cstdint>
#include <span>
#include <string>
#include <utility>

namespace AgcDriver::Unified::ConsumePublishes {

using GuestRanges = std::span<const std::pair<std::uint64_t, std::uint64_t>>;

class Scope {
public:
    Scope() noexcept;
    ~Scope() noexcept;
    Scope(const Scope&) = delete;
    Scope& operator=(const Scope&) = delete;

    void AnnounceEverything();
    void AnnouncePages(std::span<const std::uint64_t> pages);
    void Announce(std::span<const DirtyRange> ranges);

private:
    std::uint32_t slot;
};

[[nodiscard]] bool ByRange();
[[nodiscard]] bool InFlight() noexcept;
void Await() noexcept;
void AwaitOver(GuestRanges ranges) noexcept;
[[nodiscard]] std::string CensusLine();

}

#endif
