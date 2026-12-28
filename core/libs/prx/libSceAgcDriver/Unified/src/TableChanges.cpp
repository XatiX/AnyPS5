#include "prx/libSceAgcDriver/Unified/include/TableChanges.hpp"
#include <algorithm>

namespace AgcDriver::Unified::Tables {

namespace {

constexpr std::uint32_t BusySpins = 256;
constexpr std::uint64_t WideNoteBlocks = 4096;

}

ChangeFeed::ChangeFeed(const Events::ChangeLog& log) : log(log), follows(log.KeepsNotes()), next(log.NotesTaken()), forgotten(next), watched(Blocks / 64u, 0u), buckets(Buckets, None) {
    entries.reserve(Capacity);
}

std::size_t ChangeFeed::bucketOf(std::uint64_t begin, std::uint64_t end) {
    const auto hash = (begin / BlockBytes * 0x9e3779b97f4a7c15ull) ^ (end * 0xbf58476d1ce4e5b9ull);
    return static_cast<std::size_t>(hash >> 32u) % Buckets;
}

bool ChangeFeed::watches(std::uint64_t begin, std::uint64_t end) const {
    const auto first = begin / BlockBytes;
    const auto last = (end - 1u) / BlockBytes;
    if (last - first >= WideNoteBlocks) return true;
    for (auto block = first; block <= last; ++block) {
        const auto bit = block & (Blocks - 1u);
        if ((watched[bit / 64u] >> (bit % 64u) & 1u) != 0u) return true;
    }
    return false;
}

void ChangeFeed::Watch(std::uint64_t address, std::uint64_t bytes) {
    if (bytes == 0u) return;
    if (!watching) {
        if (follows) {
            next = log.NotesTaken();
            forgotten = next;
        }
        watching = true;
    }
    log.Watch(address, bytes);
    const auto first = address / BlockBytes;
    const auto count = std::min<std::uint64_t>((address + bytes - 1u) / BlockBytes - first + 1u, Blocks);
    for (std::uint64_t step = 0; step < count; ++step) {
        const auto bit = (first + step) & (Blocks - 1u);
        watched[bit / 64u] |= std::uint64_t{1} << (bit % 64u);
    }
}

void ChangeFeed::unlink(std::uint32_t at) {
    const auto& entry = entries[at];
    (entry.newer != None ? entries[entry.newer].older : newest) = entry.older;
    (entry.older != None ? entries[entry.older].newer : oldest) = entry.newer;
}

void ChangeFeed::lead(std::uint32_t at) {
    entries[at].newer = None;
    entries[at].older = newest;
    (newest != None ? entries[newest].newer : oldest) = at;
    newest = at;
}

void ChangeFeed::unchain(std::uint32_t at) {
    auto* link = &buckets[bucketOf(entries[at].begin, entries[at].end)];
    while (*link != at) link = &entries[*link].chained;
    *link = entries[at].chained;
}

void ChangeFeed::clear() {
    std::ranges::fill(buckets, None);
    entries.clear();
    newest = None;
    oldest = None;
}

void ChangeFeed::add(std::uint64_t begin, std::uint64_t end, std::uint64_t position) {
    if (!watches(begin, end)) return;
    counts.kept++;
    if (end - begin < BlockBytes) {
        begin &= ~(BlockBytes - 1u);
        end = (end + BlockBytes - 1u) & ~(BlockBytes - 1u);
    }
    auto& bucket = buckets[bucketOf(begin, end)];
    for (auto at = bucket; at != None; at = entries[at].chained) {
        if (entries[at].begin != begin || entries[at].end != end) continue;
        entries[at].position = position;
        if (at != newest) {
            unlink(at);
            lead(at);
        }
        return;
    }
    auto at = static_cast<std::uint32_t>(entries.size());
    if (entries.size() < Capacity) {
        entries.emplace_back();
    } else {
        at = oldest;
        forgotten = std::max(forgotten, entries[at].position + 1u);
        unlink(at);
        unchain(at);
        counts.evicted++;
    }
    entries[at] = {begin, end, position, None, None, bucket};
    bucket = at;
    lead(at);
}

std::uint64_t ChangeFeed::Pull() {
    if (!follows) return 0u;
    const auto end = log.NotesTaken();
    if (!watching) {
        next = end;
        forgotten = end;
        return next;
    }
    if (end - next > Events::ChangeLog::NotesKept / 2u) {
        counts.lost += end - next;
        clear();
        next = end;
        forgotten = end;
        return next;
    }
    Events::ChangeLog::Noted note;
    while (next != end) {
        auto read = log.NoteAt(next, note);
        for (std::uint32_t spin = 0; read == Events::ChangeLog::NoteRead::Busy && spin < BusySpins; ++spin) {
            __builtin_ia32_pause();
            read = log.NoteAt(next, note);
        }
        if (read == Events::ChangeLog::NoteRead::Busy) break;
        if (read == Events::ChangeLog::NoteRead::Lost) {
            forgotten = next + 1u;
            counts.lost++;
        } else if (note.end > note.begin) {
            add(note.begin, note.end, next);
        }
        ++next;
        counts.notes++;
    }
    return next;
}

}
