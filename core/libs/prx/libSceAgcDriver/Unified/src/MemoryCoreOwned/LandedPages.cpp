#include "prx/libSceAgcDriver/Unified/src/MemoryCoreOwned/Shared.hpp"

namespace AgcDriver::Unified {

namespace {

bool dwordMasksOverlap(const DwordMask& left, const DwordMask& right) {
    std::uint64_t any = 0;
    for (std::size_t index = 0; index < left.size(); ++index) any |= left[index] & right[index];
    return any != 0u;
}

void setValidRange(std::array<std::uint64_t, PageBytes / 64u>& valid, std::uint16_t begin, std::uint16_t end) {
    auto at = static_cast<std::size_t>(begin);
    const auto limit = static_cast<std::size_t>(end);
    while (at < limit) {
        const auto span = std::min<std::size_t>(limit - at, 64u - at % 64u);
        const auto mask = (span == 64u ? ~std::uint64_t{0} : (std::uint64_t{1} << span) - 1u) << (at % 64u);
        valid[at / 64u] |= mask;
        at += span;
    }
}

void clearValidRange(std::array<std::uint64_t, PageBytes / 64u>& valid, std::uint16_t begin, std::uint16_t end) {
    auto at = static_cast<std::size_t>(begin);
    const auto limit = static_cast<std::size_t>(end);
    while (at < limit) {
        const auto span = std::min<std::size_t>(limit - at, 64u - at % 64u);
        const auto mask = (span == 64u ? ~std::uint64_t{0} : (std::uint64_t{1} << span) - 1u) << (at % 64u);
        valid[at / 64u] &= ~mask;
        at += span;
    }
}

}

void MemoryCore::LandDiff(std::uint64_t address, std::span<const std::byte> before, std::span<const std::byte> after, std::uint64_t serial, bool pipelined) {
    const auto bytes = std::min(before.size(), after.size());
    if (bytes == 0) return;
    auto* current = host.load(std::memory_order_acquire);
    if (current == nullptr) return;
    const auto generation = GuestAllocations::GuestAllocationsGeneration_nid_postfix();
    const auto mappingBefore = current->CurrentMapping();
    if (auto* view = current->PatientView(address, bytes); view != nullptr) {
        landDiffThrough(view, generation, mappingBefore, address, before.first(bytes), after.first(bytes), serial, *current, pipelined);
        return;
    }
    for (const auto& piece : current->ViewedPieces(address, bytes)) {
        const auto pieceMapping = current->CurrentMapping();
        auto* view = current->PatientView(piece.address, static_cast<std::size_t>(piece.size));
        if (view == nullptr) continue;
        const auto offset = static_cast<std::size_t>(piece.address - address);
        landDiffThrough(view, generation, pieceMapping, piece.address, before.subspan(offset, static_cast<std::size_t>(piece.size)), after.subspan(offset, static_cast<std::size_t>(piece.size)), serial, *current, pipelined);
    }
}

std::uint64_t MemoryCore::LandedPage::serialAt(std::uint16_t offset) const {
    for (const auto& span : serials) {
        if (offset < span.begin) return 0u;
        if (offset < span.end) return span.serial;
    }
    return 0u;
}

bool MemoryCore::LandedPage::hasSerialAbove(std::uint16_t begin, std::uint16_t end, std::uint64_t serial) const {
    for (const auto& span : serials) {
        if (span.end <= begin) continue;
        if (span.begin >= end) break;
        if (span.serial > serial) return true;
    }
    return false;
}

void MemoryCore::LandedPage::recordSerial(std::uint16_t begin, std::uint16_t end, std::uint64_t serial) {
    if (begin >= end || serial == 0u) return;
    auto append = [](std::vector<LandedSerialSpan>& out, std::uint16_t b, std::uint16_t e, std::uint64_t s) {
        if (b >= e) return;
        if (!out.empty() && out.back().end == b && out.back().serial == s) {
            out.back().end = e;
            return;
        }
        out.push_back({b, e, s});
    };
    std::vector<LandedSerialSpan> next;
    next.reserve(serials.size() + 2u);
    std::uint16_t cursor = begin;
    for (const auto& span : serials) {
        if (span.end <= begin) {
            append(next, span.begin, span.end, span.serial);
            continue;
        }
        if (span.begin >= end) {
            if (cursor < end) {
                append(next, cursor, end, serial);
                cursor = end;
            }
            append(next, span.begin, span.end, span.serial);
            continue;
        }
        if (span.begin < cursor) append(next, span.begin, cursor, span.serial);
        if (cursor < span.begin) append(next, cursor, span.begin, serial);
        const auto overlapBegin = std::max(cursor, span.begin);
        const auto overlapEnd = std::min(end, span.end);
        if (overlapBegin < overlapEnd) {
            append(next, overlapBegin, overlapEnd, std::max(span.serial, serial));
            cursor = overlapEnd;
        }
        if (span.end > end) append(next, end, span.end, span.serial);
    }
    if (cursor < end) append(next, cursor, end, serial);
    serials = std::move(next);
}

void MemoryCore::LandedPage::clearSerial(std::uint16_t begin, std::uint16_t end) {
    if (begin >= end || serials.empty()) return;
    std::vector<LandedSerialSpan> next;
    next.reserve(serials.size() + 1u);
    for (const auto& span : serials) {
        if (span.end <= begin || span.begin >= end) {
            next.push_back(span);
            continue;
        }
        if (span.begin < begin) next.push_back({span.begin, begin, span.serial});
        if (span.end > end) next.push_back({end, span.end, span.serial});
    }
    serials = std::move(next);
}

void MemoryCore::evictLandedPagesIfNeeded() {
    if (landedPages.size() <= LandedPageLimit) return;
    std::vector<std::pair<std::uint64_t, std::uint64_t>> order;
    order.reserve(landedPages.size());
    for (const auto& [page, entry] : landedPages) order.emplace_back(entry.useOrder, page);
    const auto dropCount = landedPages.size() - LandedPageLimit / 2u;
    std::nth_element(order.begin(), order.begin() + static_cast<std::ptrdiff_t>(dropCount), order.end());
    for (std::size_t index = 0; index < dropCount; ++index) landedPages.erase(order[index].second);
}

void MemoryCore::recordLandedPage(std::uint64_t page, const std::byte* view, const std::byte* data, std::uint64_t serial, std::uint64_t generation) {
    if (view == nullptr || data == nullptr) return;
    const auto identity = reinterpret_cast<std::uintptr_t>(view);
    if (serial != 0u) {
        const auto existing = landedPages.find(page);
        if (existing != landedPages.end() && existing->second.view == identity && existing->second.hasSerialAbove(0u, static_cast<std::uint16_t>(PageBytes), serial)) {
            recordLandedRange(page, view, {data, PageBytes}, serial, generation);
            return;
        }
    }
    auto& entry = landedPages[page];
    if (entry.view != identity) {
        entry.serials.clear();
        entry.view = identity;
    }
    std::memcpy(entry.bytes.data(), data, PageBytes);
    entry.valid.fill(~std::uint64_t{0});
    entry.recordSerial(0u, static_cast<std::uint16_t>(PageBytes), serial);
    entry.generation = generation;
    entry.useOrder = ++landedPageClock;
    evictLandedPagesIfNeeded();
}

void MemoryCore::landWholePageThrough(std::uint64_t page, std::byte* view, const std::byte* data, std::uint64_t serial, std::uint64_t generation) {
    if (view == nullptr || data == nullptr) return;
    const SideGate::Leading results(imageGate);
    const ViewWriteGuard viewGuard(viewWriteSeq, viewWriteActive);
    const auto prevIt = serial != 0u ? landedPages.find(page) : landedPages.end();
    if (prevIt != landedPages.end() && prevIt->second.view == reinterpret_cast<std::uintptr_t>(view) && prevIt->second.hasSerialAbove(0u, static_cast<std::uint16_t>(PageBytes), serial)) {
        landGpuWriteThrough(page, view, {data, PageBytes}, serial, generation);
        return;
    }
    if (!tryStoreGuest(reinterpret_cast<std::uintptr_t>(view), data, PageBytes)) return;
    recordLandedPage(page, view, data, serial, generation);
}

void MemoryCore::recordLandedRange(std::uint64_t address, const std::byte* view, std::span<const std::byte> data, std::uint64_t serial, std::uint64_t generation) {
    if (data.empty() || view == nullptr) return;
    std::size_t offset = 0;
    while (offset < data.size()) {
        const auto cur = address + offset;
        const auto pg = pageOf(cur);
        const auto pgOff = static_cast<std::uint16_t>(cur - pg);
        const auto chunk = static_cast<std::size_t>(std::min<std::uint64_t>(data.size() - offset, PageBytes - pgOff));
        const auto pgEnd = static_cast<std::uint16_t>(pgOff + chunk);
        const auto pageView = reinterpret_cast<std::uintptr_t>(view + offset) - pgOff;
        auto& entry = landedPages[pg];
        if (entry.view != pageView) {
            entry.valid.fill(0u);
            entry.serials.clear();
            entry.view = pageView;
            entry.generation = generation;
        } else if (entry.generation < generation) {
            std::vector<std::pair<std::uint64_t, std::uint64_t>> changes;
            std::uint64_t observed = 0;
            if (GuestAllocations::GuestAllocationsChangesSince_nid_no_patch(entry.generation, changes, observed)) {
                for (const auto& [from, to] : changes) {
                    if (to <= pg || from >= pg + PageBytes) continue;
                    const auto cBegin = static_cast<std::uint16_t>(std::max(from, pg) - pg);
                    const auto cEnd = static_cast<std::uint16_t>(std::min(to, pg + PageBytes) - pg);
                    clearValidRange(entry.valid, cBegin, cEnd);
                    entry.clearSerial(cBegin, cEnd);
                }
            } else {
                entry.valid.fill(0u);
                entry.serials.clear();
            }
            entry.generation = generation;
        }
        if (serial == 0u || !entry.hasSerialAbove(pgOff, pgEnd, serial)) {
            std::memcpy(entry.bytes.data() + pgOff, data.data() + offset, chunk);
            setValidRange(entry.valid, pgOff, pgEnd);
            entry.recordSerial(pgOff, pgEnd, serial);
        } else {
            std::size_t spanIdx = 0;
            while (spanIdx < entry.serials.size() && entry.serials[spanIdx].end <= pgOff) ++spanIdx;
            std::uint16_t cursor = pgOff;
            while (cursor < pgEnd) {
                while (spanIdx < entry.serials.size() && entry.serials[spanIdx].end <= cursor) ++spanIdx;
                if (spanIdx < entry.serials.size() && entry.serials[spanIdx].begin <= cursor && entry.serials[spanIdx].serial > serial) {
                    cursor = std::min(pgEnd, entry.serials[spanIdx].end);
                    continue;
                }
                std::uint16_t runEnd = pgEnd;
                if (spanIdx < entry.serials.size()) {
                    if (entry.serials[spanIdx].begin > cursor) runEnd = std::min(pgEnd, entry.serials[spanIdx].begin);
                    else runEnd = std::min(pgEnd, entry.serials[spanIdx].end);
                }
                const auto runLen = static_cast<std::size_t>(runEnd - cursor);
                std::memcpy(entry.bytes.data() + cursor, data.data() + offset + (cursor - pgOff), runLen);
                setValidRange(entry.valid, cursor, runEnd);
                entry.recordSerial(cursor, runEnd, serial);
                cursor = runEnd;
                spanIdx = 0;
                while (spanIdx < entry.serials.size() && entry.serials[spanIdx].end <= cursor) ++spanIdx;
            }
        }
        entry.useOrder = ++landedPageClock;
        offset += chunk;
    }
    evictLandedPagesIfNeeded();
}

void MemoryCore::landGpuWriteThrough(std::uint64_t address, std::byte* view, std::span<const std::byte> bytes, std::uint64_t serial, std::uint64_t generation) {
    if (bytes.empty() || view == nullptr) return;
    const ViewWriteGuard viewGuard(viewWriteSeq, viewWriteActive);
    std::optional<SideGate::Leading> results(std::in_place, imageGate);
    const auto currentGeneration = GuestAllocations::GuestAllocationsGeneration_nid_postfix();
    std::uint64_t cachedChangesGen = 0;
    bool cachedChangesReady = false;
    bool cachedChangesOk = false;
    std::vector<std::pair<std::uint64_t, std::uint64_t>> cachedChanges;
    std::size_t offset = 0;
    while (offset < bytes.size()) {
        const auto cur = address + offset;
        const auto pg = pageOf(cur);
        const auto pgOff = static_cast<std::uint16_t>(cur - pg);
        const auto chunk = static_cast<std::size_t>(std::min<std::uint64_t>(bytes.size() - offset, PageBytes - pgOff));
        const auto pgEnd = static_cast<std::uint16_t>(pgOff + chunk);
        const auto pageView = reinterpret_cast<std::uintptr_t>(view + offset) - pgOff;
        const auto prevIt = serial != 0u ? landedPages.find(pg) : landedPages.end();
        const LandedPage* prev = (prevIt != landedPages.end() && prevIt->second.view == pageView) ? &prevIt->second : nullptr;
        const std::vector<std::pair<std::uint64_t, std::uint64_t>>* pageChanges = nullptr;
        if (prev != nullptr && prev->generation != currentGeneration) {
            if (!cachedChangesReady || cachedChangesGen != prev->generation) {
                cachedChanges.clear();
                std::uint64_t observed = 0;
                cachedChangesGen = prev->generation;
                cachedChangesOk = GuestAllocations::GuestAllocationsChangesSince_nid_no_patch(prev->generation, cachedChanges, observed);
                if (cachedChangesOk) {
                    std::erase_if(cachedChanges, [&](const auto& span) {
                        return span.second <= address || (span.first >= address && span.first - address >= bytes.size());
                    });
                    std::sort(cachedChanges.begin(), cachedChanges.end());
                }
                cachedChangesReady = true;
            }
            if (!cachedChangesOk) prev = nullptr;
            else if (!cachedChanges.empty()) pageChanges = &cachedChanges;
        }
        const auto preIt = preImages.find(pg);
        auto* preBytes = preIt != preImages.end() ? preIt->second.data() : nullptr;
        auto& images = sharedImages();
        const auto sharedIt = images.find(pg);
        auto* sharedBytes = sharedIt != images.end() ? sharedIt->second.data() : nullptr;
        if (prev == nullptr || !prev->hasSerialAbove(pgOff, pgEnd, serial)) {
            if (!tryStoreGuest(reinterpret_cast<std::uintptr_t>(view + offset), bytes.data() + offset, chunk)) {
                offset += chunk;
                continue;
            }
            if (preBytes != nullptr) std::memcpy(preBytes + pgOff, bytes.data() + offset, chunk);
            if (sharedBytes != nullptr) std::memcpy(sharedBytes + pgOff, bytes.data() + offset, chunk);
        } else {
            std::array<std::byte, PageBytes> pageBuf{};
            if (!tryCopyGuest(reinterpret_cast<std::uintptr_t>(view + offset), pageBuf.data(), chunk)) {
                offset += chunk;
                continue;
            }
            bool anyWritten = false;
            std::size_t changeIdx = 0;
            if (pageChanges != nullptr) {
                while (changeIdx < pageChanges->size() && (*pageChanges)[changeIdx].second <= cur) ++changeIdx;
            }
            std::size_t serialIdx = 0;
            while (serialIdx < prev->serials.size() && prev->serials[serialIdx].end <= pgOff) ++serialIdx;
            for (std::size_t i = 0; i < chunk; ++i) {
                const auto off = static_cast<std::uint16_t>(pgOff + i);
                const auto guestAddr = cur + i;
                bool prevValidAt = true;
                if (pageChanges != nullptr) {
                    while (changeIdx < pageChanges->size() && (*pageChanges)[changeIdx].second <= guestAddr) ++changeIdx;
                    if (changeIdx < pageChanges->size() && (*pageChanges)[changeIdx].first <= guestAddr) prevValidAt = false;
                }
                if (prevValidAt) {
                    while (serialIdx < prev->serials.size() && prev->serials[serialIdx].end <= off) ++serialIdx;
                    if (serialIdx < prev->serials.size() && prev->serials[serialIdx].begin <= off && prev->serials[serialIdx].serial > serial) continue;
                }
                const auto b = bytes[offset + i];
                pageBuf[i] = b;
                anyWritten = true;
                if (preBytes != nullptr) preBytes[off] = b;
                if (sharedBytes != nullptr) sharedBytes[off] = b;
            }
            if (anyWritten) static_cast<void>(tryStoreGuest(reinterpret_cast<std::uintptr_t>(view + offset), pageBuf.data(), chunk));
        }
        offset += chunk;
    }
    results.reset();
    recordLandedRange(address, view, bytes, serial, generation);
}

void MemoryCore::landDiffThrough(std::byte* view, std::uint64_t generation, MemoryHost::Mapping mappingBefore, std::uint64_t address, std::span<const std::byte> before, std::span<const std::byte> after, std::uint64_t serial, MemoryHost& current, bool pipelined) {
    const auto bytes = before.size();
    const bool allEqual = std::memcmp(before.data(), after.data(), bytes) == 0;
    MemoryCoreTimedMutex timedMutex(mutex);
    std::unique_lock lock(timedMutex);
    if (current.CurrentMapping() != mappingBefore) return;
    const ViewWriteGuard viewGuard(viewWriteSeq, viewWriteActive);
    Downgrades::WatchTouch("a diff landing", address, bytes);
    Downgrades::WatchWords("a diff landing, before", address, before);
    Downgrades::WatchWords("a diff landing, after", address, after);
    const auto currentGeneration = GuestAllocations::GuestAllocationsGeneration_nid_postfix();
    const bool subpage = !watchedUnchangedDwords.empty();
    std::vector<std::pair<std::uint64_t, DwordMask>> changedPageMasks;
    const auto noteChangedRun = [&](std::size_t startOff, std::size_t endOff) {
        if (!subpage || startOff >= endOff) return;
        std::uint64_t cur = address + startOff;
        const std::uint64_t limit = address + endOff;
        while (cur < limit) {
            const std::uint64_t pg = pageOf(cur);
            const std::uint64_t pgEnd = std::min(limit, pg + PageBytes);
            const std::uint32_t firstDword = static_cast<std::uint32_t>((cur - pg) >> 2u);
            const std::uint32_t lastDword = static_cast<std::uint32_t>((pgEnd - 1u - pg) >> 2u);
            if (!changedPageMasks.empty() && changedPageMasks.back().first == pg) {
                setDwordRange(changedPageMasks.back().second, firstDword, lastDword);
            } else {
                DwordMask mask{};
                setDwordRange(mask, firstDword, lastDword);
                changedPageMasks.emplace_back(pg, mask);
            }
            cur = pgEnd;
        }
    };
    std::uint64_t changed = 0;
    std::uint64_t chained = 0;
    std::uint64_t foreign = 0;
    std::vector<DirtyRange> foreignRanges;
    const auto appendForeign = [&](std::uint64_t at) {
        if (!foreignRanges.empty() && foreignRanges.back().address + foreignRanges.back().size == at) {
            ++foreignRanges.back().size;
        } else {
            foreignRanges.push_back({at, 1u});
        }
    };
    std::uint64_t cachedChangesGen = 0;
    bool cachedChangesReady = false;
    bool cachedChangesOk = false;
    std::vector<std::pair<std::uint64_t, std::uint64_t>> cachedChanges;
    std::optional<SideGate::Leading> results(std::in_place, imageGate);
    for (std::size_t atBase = 0; atBase < bytes;) {
        const auto curAddr = address + atBase;
        const auto pg = pageOf(curAddr);
        const auto pgOff = static_cast<std::uint16_t>(curAddr - pg);
        const auto chunk = static_cast<std::size_t>(std::min<std::uint64_t>(bytes - atBase, PageBytes - pgOff));
        const auto pageView = reinterpret_cast<std::uintptr_t>(view + atBase) - pgOff;
        const auto prevIt = landedPages.find(pg);
        const LandedPage* prev = (prevIt != landedPages.end() && prevIt->second.view == pageView) ? &prevIt->second : nullptr;
        const std::vector<std::pair<std::uint64_t, std::uint64_t>>* pageChanges = nullptr;
        if (prev != nullptr && prev->generation != currentGeneration) {
            if (!cachedChangesReady || cachedChangesGen != prev->generation) {
                cachedChanges.clear();
                std::uint64_t observed = 0;
                cachedChangesGen = prev->generation;
                cachedChangesOk = GuestAllocations::GuestAllocationsChangesSince_nid_no_patch(prev->generation, cachedChanges, observed);
                if (cachedChangesOk) {
                    std::erase_if(cachedChanges, [&](const auto& span) {
                        return span.second <= address || (span.first >= address && span.first - address >= bytes);
                    });
                    std::sort(cachedChanges.begin(), cachedChanges.end());
                }
                cachedChangesReady = true;
            }
            if (!cachedChangesOk) prev = nullptr;
            else if (!cachedChanges.empty()) pageChanges = &cachedChanges;
        }
        std::array<std::byte, PageBytes> viewBuf{};
        if (!tryCopyGuest(reinterpret_cast<std::uintptr_t>(view + atBase), viewBuf.data(), chunk)) {
            atBase += chunk;
            continue;
        }
        const bool hasNewerSerial = prev != nullptr && prev->hasSerialAbove(pgOff, static_cast<std::uint16_t>(pgOff + chunk), serial);
        const bool sliceUnchanged = !hasNewerSerial && (allEqual || std::memcmp(before.data() + atBase, after.data() + atBase, chunk) == 0);
        if (sliceUnchanged && std::memcmp(viewBuf.data(), after.data() + atBase, chunk) == 0) {
            atBase += chunk;
            continue;
        }
        const auto preIt = preImages.find(pg);
        auto* preBytes = preIt != preImages.end() ? preIt->second.data() : nullptr;
        auto& images = sharedImages();
        const auto sharedIt = images.find(pg);
        auto* sharedBytes = sharedIt != images.end() ? sharedIt->second.data() : nullptr;
        std::size_t changeIdx = 0;
        if (pageChanges != nullptr) {
            while (changeIdx < pageChanges->size() && (*pageChanges)[changeIdx].second <= curAddr) ++changeIdx;
        }
        std::size_t serialIdx = 0;
        if (prev != nullptr) {
            while (serialIdx < prev->serials.size() && prev->serials[serialIdx].end <= pgOff) ++serialIdx;
        }
        std::size_t changedRunStart = std::numeric_limits<std::size_t>::max();
        const auto flushChangedRun = [&](std::size_t endAt) {
            if (changedRunStart != std::numeric_limits<std::size_t>::max()) {
                noteChangedRun(changedRunStart, endAt);
                changedRunStart = std::numeric_limits<std::size_t>::max();
            }
        };
        bool chunkModified = false;
        for (std::size_t i = 0; i < chunk; ++i) {
            const auto off = static_cast<std::uint16_t>(pgOff + i);
            const auto at = atBase + i;
            const auto guestAddr = curAddr + i;
            bool prevValidAt = prev != nullptr;
            if (prevValidAt && pageChanges != nullptr) {
                while (changeIdx < pageChanges->size() && (*pageChanges)[changeIdx].second <= guestAddr) ++changeIdx;
                if (changeIdx < pageChanges->size() && (*pageChanges)[changeIdx].first <= guestAddr) prevValidAt = false;
            }
            if (prevValidAt) {
                while (serialIdx < prev->serials.size() && prev->serials[serialIdx].end <= off) ++serialIdx;
                if (serialIdx < prev->serials.size() && prev->serials[serialIdx].begin <= off && prev->serials[serialIdx].serial > serial) {
                    flushChangedRun(at);
                    continue;
                }
            }
            if (before[at] != after[at]) {
                if (pipelined && prevValidAt && testValid(prev->valid, off) && after[at] == prev->bytes[off] && before[at] != prev->bytes[off]) {
                    flushChangedRun(at);
                    if (viewBuf[i] != after[at]) {
                        ++foreign;
                        appendForeign(guestAddr);
                    }
                    continue;
                }
                viewBuf[i] = after[at];
                chunkModified = true;
                if (preBytes != nullptr) preBytes[off] = after[at];
                if (sharedBytes != nullptr) sharedBytes[off] = after[at];
                ++changed;
                if (changedRunStart == std::numeric_limits<std::size_t>::max()) changedRunStart = at;
                continue;
            }
            if (viewBuf[i] == after[at]) {
                flushChangedRun(at);
                continue;
            }
            if (prevValidAt && testValid(prev->valid, off) && viewBuf[i] == prev->bytes[off] && before[at] != prev->bytes[off]) {
                ++chained;
                viewBuf[i] = after[at];
                chunkModified = true;
                if (preBytes != nullptr) preBytes[off] = after[at];
                if (sharedBytes != nullptr) sharedBytes[off] = after[at];
                if (changedRunStart == std::numeric_limits<std::size_t>::max()) changedRunStart = at;
                continue;
            }
            flushChangedRun(at);
            ++foreign;
            appendForeign(guestAddr);
        }
        if (chunkModified) static_cast<void>(tryStoreGuest(reinterpret_cast<std::uintptr_t>(view + atBase), viewBuf.data(), chunk));
        flushChangedRun(atBase + chunk);
        atBase += chunk;
    }
    results.reset();
    recordLandedRange(address, view, after, serial, generation);
    if ((chained != 0 || foreign != 0) && diffReports.fetch_add(1, std::memory_order_relaxed) < DiffReports) {
        std::fprintf(stderr, "[recode-gpu-owned] diff landing 0x%llx+0x%llx (batch %llu): %llu bytes behind an older landing%s, %llu bytes left unlike the mirror\n", static_cast<unsigned long long>(address), static_cast<unsigned long long>(bytes), static_cast<unsigned long long>(serial), static_cast<unsigned long long>(chained), " brought up", static_cast<unsigned long long>(foreign));
    }
    diffChainedBytes.fetch_add(chained, std::memory_order_relaxed);
    diffForeignBytes.fetch_add(foreign, std::memory_order_relaxed);
    changed += chained;
    takeOpenPieces(address, bytes, serial);
    diffLandedBytes.fetch_add(changed, std::memory_order_relaxed);
    diffUnchangedBytes.fetch_add(bytes - changed, std::memory_order_relaxed);
    if (changed != 0) {
        Events::Shared().NoteCpu(address, bytes, "landed diffs");
        if (subpage) {
            for (const auto& [pg, mask] : changedPageMasks) {
                const auto watched = watchedUnchangedDwords.find(pg);
                if (watched != watchedUnchangedDwords.end() && !dwordMasksOverlap(watched->second, mask)) continue;
                if (pages.ClearUnchangedOpen(pg, PageBytes)) {
                    unchangedOpenRevocations.fetch_add(1, std::memory_order_relaxed);
                    watchedUnchangedDwords.erase(pg);
                }
            }
        } else if (pages.ClearUnchangedOpen(address, bytes)) {
            unchangedOpenRevocations.fetch_add(1, std::memory_order_relaxed);
        }
    }
    const auto uploads = !foreignRanges.empty() ? withoutUnlandedWrites(std::move(foreignRanges)) : std::vector<DirtyRange>{};
    lock.unlock();
    for (const auto& upload : uploads) current.Upload(upload.address, upload.size);
}

}
