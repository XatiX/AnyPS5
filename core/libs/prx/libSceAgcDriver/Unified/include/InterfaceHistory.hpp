#ifndef CORE_LIBS_PRX_LIBSCEAGCDRIVER_UNIFIED_INCLUDE_INTERFACEHISTORY_HPP
#define CORE_LIBS_PRX_LIBSCEAGCDRIVER_UNIFIED_INCLUDE_INTERFACEHISTORY_HPP

#include "Recompiler.hpp"
#include <array>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace AgcDriver {
class VulkanDevice;
}

namespace AgcDriver::DriverDetail {
struct ShaderSnapshot;
}

namespace AgcDriver::Unified::InterfaceHistory {

inline constexpr std::size_t MinimumCodeWords = 2048;
inline constexpr std::size_t RecordLimit = 65536;
inline constexpr std::uint64_t UnusedWordLimit = 6u << 20u;
inline constexpr std::size_t PixelPrefixBytes = offsetof(ShaderRecompiler::ShaderPixelStageInfo, targetMerges);

struct Record {
    std::uint64_t code;
    std::uint64_t context;
    std::uint32_t codeWords;
    std::uint32_t codeOffset;
    std::uint32_t waveSize;
    std::uint32_t userDataBase;
    std::uint32_t userDataCount;
    std::uint32_t hasFloatMode;
    std::uint32_t floatMode;
    std::uint32_t floatFlags;
    std::uint32_t sampleFlags;
    std::uint32_t reserved;
    std::array<std::uint32_t, 4> layout;
    std::array<std::uint32_t, 4> sampleOrder;
    std::array<std::byte, PixelPrefixBytes> pixel;
    std::uint64_t check;
};

[[nodiscard]] std::uint64_t CodeHash(std::span<const std::uint32_t> code);
[[nodiscard]] std::optional<Record> Describe(const ShaderRecompiler::RecompileRequest& request, std::uint64_t code, std::size_t codeWords, std::size_t codeOffset);
[[nodiscard]] std::optional<ShaderRecompiler::RecompileRequest> Rebuild(const Record& record, const ShaderRecompiler::ShaderBinary& shader, std::span<const std::uint32_t> userData, const ShaderRecompiler::SpirvTarget& target);
[[nodiscard]] std::uint64_t Identity(const Record& record);

class History {
public:
    explicit History(std::filesystem::path file);

    [[nodiscard]] std::vector<Record> Find(std::uint64_t code, std::size_t codeWords) const;
    bool Add(const Record& record);
    [[nodiscard]] std::size_t Size() const;

private:
    void load();
    bool insert(const Record& record);

    const std::filesystem::path file;
    mutable std::mutex mutex;
    std::unordered_map<std::uint64_t, std::vector<Record>> records;
    std::unordered_set<std::uint64_t> known;
};

void Registered(const std::shared_ptr<const DriverDetail::ShaderSnapshot>& snapshot, const std::shared_ptr<VulkanDevice>& device);
void NoteUse(const DriverDetail::ShaderSnapshot& snapshot, std::size_t codeOffset, const ShaderRecompiler::RecompileRequest& request);
[[nodiscard]] std::string Line();

}

#endif
