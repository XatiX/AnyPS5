#pragma once

#include <array>
#include <cstdint>

namespace AgcDriver::Unified::Images {

struct DepthSpan {
    std::uint64_t address;
    std::uint64_t bytes;

    bool Overlaps(const DepthSpan& other) const {
        if (!address || !bytes || !other.address || !other.bytes) return false;
        return address <= other.address ? other.address - address < bytes : address - other.address < other.bytes;
    }
};

using DepthBacking = std::array<DepthSpan, 3>;

inline bool AliasesDepth(const DepthBacking& source, const DepthBacking& owner) {
    for (const auto& read : source) {
        for (const auto& held : owner) {
            if (read.Overlaps(held)) return true;
        }
    }
    return false;
}

template<class Record, class Seed>
bool SeedForExpand(Record& record, Seed seed) {
    if (!record.CanExpand()) return false;
    const auto pending = record.TakePlaneWrites();
    const auto mask = record.Initialized() ? pending : record.Aspects();
    if (mask != 0u && !seed(mask)) {
        record.NotePlaneWrites(mask);
        return false;
    }
    return record.Initialized() && !record.HasPendingUpdates() && record.CanExpand();
}

}
