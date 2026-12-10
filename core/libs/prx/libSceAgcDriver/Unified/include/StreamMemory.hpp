#ifndef CORE_LIBS_PRX_LIBSCEAGCDRIVER_UNIFIED_INCLUDE_STREAMMEMORY_HPP
#define CORE_LIBS_PRX_LIBSCEAGCDRIVER_UNIFIED_INCLUDE_STREAMMEMORY_HPP

#include "prx/libSceAgcDriver/Unified/include/PageTable.hpp"
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace AgcDriver::Unified::StreamMemory {

inline constexpr std::uint64_t CopyLimitBytes = 256ull << 10u;
inline constexpr std::uint64_t ScanLimitBytes = 64ull << 10u;

enum class Serve : std::uint8_t { Tracked, Copy, Demote };

[[nodiscard]] bool Enabled();
[[nodiscard]] bool Census();
[[nodiscard]] bool Classifying();
[[nodiscard]] bool FinalRefusalEnabled();
[[nodiscard]] bool IdleDemoteEnabled();
void NoteGatePassed();
[[nodiscard]] std::string_view ReasonName(StreamReason reason);
[[nodiscard]] Serve ServeRead(const PageTable& pages, std::uint64_t address, std::uint64_t bytes, std::uint64_t copyLimit = CopyLimitBytes);
[[nodiscard]] bool Covered(std::span<const std::pair<std::uint64_t, std::uint64_t>> spans, std::uint64_t address, std::uint64_t bytes);
void PointedRegions(const PageTable& pages, std::span<const std::uint32_t> words, std::vector<std::uint64_t>& found);
void PointedRegions(const PageTable& pages, std::span<const std::byte> bytes, std::vector<std::uint64_t>& found);
void Demote(std::uint64_t address, std::uint64_t bytes, StreamReason reason);
void ConsumeDemoted();
void NoteSubmission();
void NoteCopy(std::uint64_t address, std::uint64_t bytes, std::uint64_t nanoseconds);
[[nodiscard]] std::string CensusLine();

class ProgramScope {
public:
    explicit ProgramScope(std::uint64_t codeAddress) : previous(StreamProgram()) { StreamProgram() = codeAddress; }
    ~ProgramScope() { StreamProgram() = previous; }
    ProgramScope(const ProgramScope&) = delete;
    ProgramScope& operator=(const ProgramScope&) = delete;

private:
    std::uint64_t previous;
};

}

#endif
