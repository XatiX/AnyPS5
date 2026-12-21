#ifndef CORE_LIBS_PRX_LIBSCEAGCDRIVER_UNIFIED_INCLUDE_LABELTABLE_HPP
#define CORE_LIBS_PRX_LIBSCEAGCDRIVER_UNIFIED_INCLUDE_LABELTABLE_HPP

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <mutex>
#include <optional>
#include <span>
#include <unordered_map>
#include <vector>

namespace AgcDriver::Unified::Labels {

inline constexpr std::size_t History = 4;

struct Entry {
    std::uint64_t stamp = 0;
    std::uint32_t value = 0;
    std::uint32_t queue = ~0u;
    bool pending = false;
};

struct Issued {
    std::uint64_t stamp = 0;
    std::uint32_t queue = 0;
    std::uint64_t value = 0;
};

class LabelTable {
public:
    std::uint64_t Note(std::uint64_t address, std::span<const std::byte> bytes, std::uint32_t queue);
    std::uint64_t ReserveTimestamp(std::uint64_t address, std::size_t bytes, std::uint32_t queue);
    void FinishTimestamp(std::uint64_t address, std::size_t bytes, std::uint64_t stamp, std::optional<std::uint64_t> value);
    [[nodiscard]] std::optional<Issued> IssuedAfter(std::uint64_t address, std::size_t bytes, std::uint64_t after, const std::function<bool(std::uint64_t value)>& compares) const;
    [[nodiscard]] std::optional<Issued> Latest(std::uint64_t address, std::size_t bytes) const;
    [[nodiscard]] std::uint64_t Serial() const { return serial.load(std::memory_order_acquire); }
    void Clear();

    static constexpr std::size_t BlockFromBytes = 64;

private:
    struct Block {
        std::uint64_t stamp = 0;
        std::uint32_t queue = ~0u;
        std::vector<std::byte> bytes;
    };

    std::vector<Entry> storesOf(std::uint64_t address) const;
    Entry latestOf(std::uint64_t address) const;

    mutable std::mutex mutex;
    std::unordered_map<std::uint64_t, std::array<Entry, History>> words;
    std::map<std::uint64_t, Block> blocks;
    std::uint64_t widest = 0;
    std::atomic<std::uint64_t> serial{0};
};

LabelTable& Table();

}

#endif
