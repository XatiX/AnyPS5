#ifndef CORE_LIBS_PRX_LIBSCEAGCDRIVER_UNIFIED_INCLUDE_TABLECHANGES_HPP
#define CORE_LIBS_PRX_LIBSCEAGCDRIVER_UNIFIED_INCLUDE_TABLECHANGES_HPP

#include "prx/libSceAgcDriver/Unified/include/Events.hpp"
#include <cstddef>
#include <cstdint>
#include <vector>

namespace AgcDriver::Unified::Tables {

struct ChangeFeedCounts {
    std::uint64_t notes = 0;
    std::uint64_t kept = 0;
    std::uint64_t evicted = 0;
    std::uint64_t lost = 0;
};

class ChangeFeed {
public:
    static constexpr std::uint64_t BlockBytes = 0x10000;
    static constexpr std::size_t Blocks = std::size_t{1} << 22u;
    static constexpr std::size_t Capacity = 4096;

    explicit ChangeFeed(const Events::ChangeLog& log);

    void Watch(std::uint64_t address, std::uint64_t bytes);
    std::uint64_t Pull();
    [[nodiscard]] bool Knows(std::uint64_t since) const { return follows && since >= forgotten; }
    [[nodiscard]] const ChangeFeedCounts& Counts() const { return counts; }
    [[nodiscard]] std::size_t Ranges() const { return entries.size(); }

    template <typename Visit>
    void Since(std::uint64_t since, Visit&& visit) const {
        for (auto at = newest; at != None && entries[at].position >= since; at = entries[at].older) visit(entries[at].begin, entries[at].end, entries[at].position);
    }

private:
    static constexpr std::uint32_t None = ~0u;
    static constexpr std::size_t Buckets = Capacity * 2u;

    struct Entry {
        std::uint64_t begin = 0;
        std::uint64_t end = 0;
        std::uint64_t position = 0;
        std::uint32_t newer = None;
        std::uint32_t older = None;
        std::uint32_t chained = None;
    };

    [[nodiscard]] static std::size_t bucketOf(std::uint64_t begin, std::uint64_t end);
    [[nodiscard]] bool watches(std::uint64_t begin, std::uint64_t end) const;
    void add(std::uint64_t begin, std::uint64_t end, std::uint64_t position);
    void unlink(std::uint32_t at);
    void unchain(std::uint32_t at);
    void lead(std::uint32_t at);
    void clear();

    const Events::ChangeLog& log;
    bool follows = false;
    bool watching = false;
    std::uint64_t next = 0;
    std::uint64_t forgotten = 0;
    std::uint32_t newest = None;
    std::uint32_t oldest = None;
    std::vector<std::uint64_t> watched;
    std::vector<std::uint32_t> buckets;
    std::vector<Entry> entries;
    ChangeFeedCounts counts;
};

}

#endif
