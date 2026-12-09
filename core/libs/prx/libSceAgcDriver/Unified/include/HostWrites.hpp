#ifndef CORE_LIBS_PRX_LIBSCEAGCDRIVER_UNIFIED_INCLUDE_HOSTWRITES_HPP
#define CORE_LIBS_PRX_LIBSCEAGCDRIVER_UNIFIED_INCLUDE_HOSTWRITES_HPP

#include <array>
#include <cstdint>
#include <functional>
#include <string>

namespace AgcDriver::Unified::HostWrites {

enum class Interpolant : std::uint32_t { Hit, Miss, Uncached, Stored, Count };

void NotePreparationChange();
[[nodiscard]] std::function<void()> TrackPreparation(std::function<void()> task);
[[nodiscard]] std::uint64_t PreparationEpoch(std::uint64_t* own);
void NoteInterpolant(std::uint32_t outcome);
[[nodiscard]] std::array<std::uint64_t, static_cast<std::size_t>(Interpolant::Count)> InterpolantCounts();
[[nodiscard]] std::string CensusLine();

}

#endif
