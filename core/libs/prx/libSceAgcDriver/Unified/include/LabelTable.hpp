#ifndef CORE_LIBS_PRX_LIBSCEAGCDRIVER_UNIFIED_INCLUDE_LABELTABLE_HPP
#define CORE_LIBS_PRX_LIBSCEAGCDRIVER_UNIFIED_INCLUDE_LABELTABLE_HPP

#include "prx/libSceAgcDriver/Unified/include/FastLock.hpp"
#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <map>
#include <mutex>
#include <optional>
#include <span>
#include <unordered_map>
#include <vector>

namespace AgcDriver::Unified::Labels {

inline constexpr std::size_t History = 4;

struct Issued {
    std::uint64_t stamp = 0;
    std::uint64_t value = 0;
    std::uint64_t floor = 0;
};

struct SmallLabel {
    std::uint64_t address = 0;
    std::uint64_t value = 0;
    std::uint32_t size = 0;
};

class LabelTable {
public:
    std::uint64_t Note(std::uint64_t address, std::span<const std::byte> bytes, std::uint64_t floor = 0);
    void NoteSmallBatch(std::span<const SmallLabel> labels, std::uint64_t floor = 0);
    std::uint64_t ReserveTimestamp(std::uint64_t address, std::size_t bytes, std::uint64_t floor = 0);
    void FinishTimestamp(std::uint64_t address, std::size_t bytes, std::uint64_t stamp, std::optional<std::uint64_t> value);
    [[nodiscard]] std::optional<Issued> Latest(std::uint64_t address, std::size_t bytes) const;
    [[nodiscard]] std::uint64_t Serial() const { return serial.load(std::memory_order_acquire); }
    void NoteSubmitted(std::uint64_t submission);
    [[nodiscard]] bool StoredSinceSubmitted(std::uint64_t submission, std::uint64_t stamp) const;
    void Clear();

    static constexpr std::size_t BlockFromBytes = 64;

private:
    struct Block {
        std::uint64_t stamp = 0;
        std::uint64_t floor = 0;
        std::vector<std::byte> bytes;
    };
    struct Entry {
        std::uint64_t stamp = 0;
        std::uint64_t floor = 0;
        std::uint32_t value = 0;
        bool pending = false;
    };
    struct alignas(64) Word {
        std::uint64_t key = 0;
        std::array<std::uint64_t, History> marks{};
        std::array<std::uint32_t, History> values{};
        std::uint64_t floor = 0;

        void Push(std::uint64_t mark, std::uint32_t value, std::uint64_t writerFloor);
        void Drop(std::size_t at);
    };
    static_assert(sizeof(Word) == 64u);
    struct Submitted {
        std::atomic<std::uint64_t> submission{0};
        std::atomic<std::uint64_t> stamp{0};
    };
    static constexpr std::size_t SubmittedSlots = 4096;

    [[nodiscard]] std::size_t placeOf(std::uint64_t address) const;
    [[nodiscard]] const Word* find(std::uint64_t address) const;
    Word& wordAt(std::uint64_t address);
    Entry latestOf(std::uint64_t address) const;

    mutable SrwMutex mutex;
    std::vector<Word> words;
    std::size_t used = 0;
    std::map<std::uint64_t, Block> blocks;
    std::uint64_t widest = 0;
    std::atomic<std::uint64_t> serial{0};
    std::array<Submitted, SubmittedSlots> submitted{};
};

class WaitSources {
public:
    [[nodiscard]] bool OwnStore(std::uint64_t address, std::uint64_t guest, const std::optional<Issued>& latest);
    void Blocked(std::uint64_t address, std::uint64_t guest, const std::optional<Issued>& latest);

    static constexpr std::size_t MostAddresses = 4096;

private:
    struct Source {
        std::uint64_t used = 0;
        bool processor = false;
    };

    Source* sourceOf(std::uint64_t address);

    std::unordered_map<std::uint64_t, Source> sources;
};

LabelTable& Table();

}

#endif
