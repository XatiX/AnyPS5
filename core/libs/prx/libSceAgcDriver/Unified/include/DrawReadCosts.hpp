#pragma once

#include "prx/libSceAgcDriver/Unified/include/PageTable.hpp"
#include <algorithm>
#include <array>
#include <cstdint>
#include <span>
#include <utility>
#include <vector>

namespace AgcDriver::Unified {

struct DrawReadCosts {
    using Range = std::pair<std::uint64_t, std::uint64_t>;
    struct Source {
        std::uint64_t ranges = 0, bytes = 0, retained = 0;
    };
    Source decode, known;
    std::uint64_t draws = 0, chunks = 0, missing = 0, maxMissing = 0, uniqueRanges = 0;
    std::uint64_t filteredRanges = 0, filteredBytes = 0, consumes = 0, changedRanges = 0;
    std::uint64_t pending = 0, overlaps = 0, probes = 0, hits = 0;
    std::uint64_t unmappedNs = 0, serveNs = 0, collectNs = 0, filterNs = 0, consumeNs = 0, pendingNs = 0, overlapNs = 0, accountingNs = 0;
    std::uint64_t lockNs = 0, tableNs = 0, prepareNs = 0, batchQueries = 0, hashNs = 0, openNs = 0;
    std::uint64_t pidCalls = 0, probeWalks = 0, hashDigest = 0;
    std::uint64_t probeNs = 0, digestNs = 0;
    std::uint64_t probeCalls = 0, digestCalls = 0, postNs = 0, postHashes = 0, postFailed = 0;
    std::uint64_t equal = 0, changed = 0, proven = 0, unreadable = 0, openHashes = 0, openFailed = 0, repeats = 0;
    std::array<std::uint64_t, 1024> lastPage{};

    void hashed(std::uint64_t page) {
        auto& tag = lastPage[page % lastPage.size()];
        if (tag == page && page != 0) ++repeats;
        tag = page;
    }

    void measure(std::span<const Range> reads, std::span<const Range> large, std::span<const Range> filtered) {
        std::vector<Range> spans;
        for (const auto& [address, size] : filtered) {
            if (size && size <= UINT64_MAX - address) spans.emplace_back(address, address + size);
        }
        std::sort(spans.begin(), spans.end());
        std::size_t used = 0;
        for (const auto& span : spans) {
            if (used && spans[used - 1].second >= span.first) {
                spans[used - 1].second = std::max(spans[used - 1].second, span.second);
            } else {
                spans[used++] = span;
            }
        }
        spans.resize(used);
        filteredRanges += filtered.size();
        for (const auto& [begin, end] : spans) filteredBytes += end - begin;
        const auto count = [&](Source& source, std::span<const Range> input) {
            source.ranges += input.size();
            for (const auto& [address, size] : input) {
                if (!address || !size || size > UINT64_MAX - address) continue;
                source.bytes += size;
                const auto end = address + size;
                auto it = std::partition_point(spans.begin(), spans.end(), [address](const Range& span) { return span.second <= address; });
                for (; it != spans.end() && it->first < end; ++it) {
                    source.retained += std::min(end, it->second) - std::max(address, it->first);
                }
            }
        };
        count(decode, reads);
        count(known, large);
    }
};

class DrawReadScope {
public:
    explicit DrawReadScope(DrawReadCosts& costs);
    ~DrawReadScope();
    DrawReadScope(const DrawReadScope&) = delete;
    DrawReadScope& operator=(const DrawReadScope&) = delete;
private:
    DrawReadCosts* previous;
};

}
