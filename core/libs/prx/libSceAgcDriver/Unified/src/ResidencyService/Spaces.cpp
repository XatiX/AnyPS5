#include "prx/libSceAgcDriver/Unified/src/ResidencyService/Shared.hpp"

namespace AgcDriver::Unified {

void ResidencyService::AdvanceFrame() {
    frame.fetch_add(1, std::memory_order_relaxed);
    if (!Attached()) return;
    BindLock lock(*this, BindLock::Work::Submit);
    if (!Attached()) return;
    if (bindBlocked.load(std::memory_order_acquire)) return;
    ledger->SetBudget(device->BudgetBytes());
    uploads->PromoteDeferred();
    refreshPendingLocked();
}

std::optional<DeviceSpan> ResidencyService::MirrorSpan(std::uint64_t address, std::uint64_t size) {
    if (!Attached() || size == 0) return std::nullopt;
    if (auto span = Translate(address, size)) return span;
    const auto committed = GuestMemory::CommittedRanges(address, static_cast<std::size_t>(size));
    if (!Serve(address, size, committed)) return std::nullopt;
    return Translate(address, size);
}

bool ResidencyService::claim(std::uint64_t address, std::uint64_t size, const char* user) {
    if (ledger->Owns(address, size) || !ledger->Covering(address, size).empty()) return true;
    ledger->RemoveUnboundInside(address, size);
    if (ledger->Add(address, size)) return true;
    std::vector<GuestSpan> gaps;
    if (!ledger->Cover(address, size, &gaps)) return false;
    if (++coveredSpans <= 16) {
        std::string line = "[recode-residency] span covered across ranges (" + std::string(user) + "): ";
        char text[64];
        std::snprintf(text, sizeof(text), "0x%llx+0x%llx; gaps", static_cast<unsigned long long>(address), static_cast<unsigned long long>(size));
        line += text;
        for (const auto& gap : gaps) {
            std::snprintf(text, sizeof(text), " 0x%llx+0x%llx", static_cast<unsigned long long>(gap.address), static_cast<unsigned long long>(gap.size));
            line += text;
        }
        std::fprintf(stderr, "%s\n", line.c_str());
    }
    return true;
}

void ResidencyService::noteRefusal(const char* why, std::uint64_t address, std::uint64_t size) {
    if (refusalLines >= 8) return;
    ++refusalLines;
    std::fprintf(stderr, "[recode-residency] serve refused, %s: 0x%llx+0x%llx\n", why, static_cast<unsigned long long>(address), static_cast<unsigned long long>(size));
}

void ResidencyService::serveSpaces(std::span<const SpaceCommit> commits) {
    const auto now = frame.load(std::memory_order_relaxed);
    for (const auto& commit : commits) {
        const auto size = commit.size;
        if (!claim(commit.address, size, "space")) {
            ++spacesRefused;
            noteRefusal("the ledger takes no range for a space there", commit.address, size);
            continue;
        }
        bool served = true;
        for (const auto& [from, to] : commit.committed) {
            if (to <= from || uploads->Prepare(from, to - from, now, true)) continue;
            served = false;
            noteRefusal("a committed part of a space could not be made resident", from, to - from);
        }
        if (served) {
            ++spacesServed;
            spaceBytes += size;
        } else {
            ++spacesRefused;
        }
    }
    refreshPendingLocked();
}

void ResidencyService::SetKeep(Residency::Keep next) {
    std::lock_guard lock(mutex);
    keep = next;
    if (ledger) ledger->SetKeep(next);
}

std::uint64_t ResidencyService::Removals() const {
    return (detaches.load(std::memory_order_relaxed) << 40u) + Residency::Unbinds() + mappingInvalidations.load(std::memory_order_acquire);
}

std::vector<std::pair<std::uint64_t, std::uint64_t>> ResidencyService::NoteMappingChanged(std::span<const std::pair<std::uint64_t, std::uint64_t>> spans) {
    std::vector<std::pair<std::uint64_t, std::uint64_t>> resident;
    if (!Attached() || spans.empty()) return resident;
    BindLock lock(*this, BindLock::Work::Prepare);
    if (!Attached()) return resident;
    for (const auto& [first, last] : spans) {
        if (last <= first) continue;
        uploads->Discard(first, last - first);
        for (const auto& piece : ledger->ResidentPieces(first, last - first)) {
            if (piece.device.bytes == 0u) continue;
            const auto pEnd = piece.guest + piece.device.bytes;
            if (!resident.empty() && piece.guest <= resident.back().second) resident.back().second = std::max(resident.back().second, pEnd);
            else resident.emplace_back(piece.guest, pEnd);
        }
    }
    if (!resident.empty()) mappingInvalidations.fetch_add(1, std::memory_order_release);
    refreshPendingLocked();
    return resident;
}

std::uint64_t ResidencyService::ReadBackBytes() const {
    std::shared_lock lock(mutex);
    return readBackBytes;
}

std::uint64_t ResidencyService::BoundBytes() const {
    if (!Attached()) return 0;
    std::shared_lock lock(mutex);
    return ledger != nullptr ? ledger->Counts().boundBytes : 0u;
}

std::uint64_t ResidencyService::IdleBytes(std::uint64_t since) const {
    if (!Attached()) return 0;
    std::lock_guard lock(mutex);
    if (ledger == nullptr) return 0;
    ledger->TouchAll(served, frame.load(std::memory_order_relaxed));
    return ledger->IdleBytes(since);
}

std::uint64_t ResidencyService::ReleaseUnderImages(std::vector<GuestSpan> quiet, std::vector<GuestSpan> excluded) {
    if (!Attached() || quiet.empty()) return 0;
    const auto hull = [](GuestSpan span) {
        const auto first = span.address & ~(ChunkBytes - 1);
        return GuestSpan{first, ((span.address + span.size + ChunkBytes - 1) & ~(ChunkBytes - 1)) - first};
    };
    const auto merge = [](std::vector<GuestSpan>& spans) {
        std::sort(spans.begin(), spans.end(), [](const GuestSpan& left, const GuestSpan& right) { return left.address < right.address; });
        std::vector<GuestSpan> merged;
        for (const auto& span : spans) {
            if (!merged.empty() && span.address <= merged.back().address + merged.back().size) merged.back().size = std::max(merged.back().size, span.address + span.size - merged.back().address);
            else merged.push_back(span);
        }
        spans = std::move(merged);
    };
    const auto within = [](const std::vector<GuestSpan>& merged, std::uint64_t address, std::uint64_t end) {
        const auto after = std::upper_bound(merged.begin(), merged.end(), address, [](std::uint64_t value, const GuestSpan& span) { return value < span.address; });
        return after != merged.begin() && end - std::prev(after)->address <= std::prev(after)->size;
    };
    merge(quiet);
    std::vector<GuestSpan> hulls;
    hulls.reserve(quiet.size());
    for (const auto& span : quiet) hulls.push_back(hull(span));
    merge(hulls);
    BindLock lock(*this, BindLock::Work::Submit);
    if (!Attached()) return 0;
    if (bindBlocked.load(std::memory_order_acquire)) return 0;
    const auto forImages = [&](std::uint64_t address, std::uint64_t end) {
        const auto found = imageServed.find(address);
        return found != imageServed.end() && end <= found->second;
    };
    for (const auto& [address, end] : served) {
        if (!forImages(address, end)) excluded.push_back({address, end - address});
    }
    merge(excluded);
    const auto released = uploads->Release(quiet, excluded);
    if (released.empty()) {
        refreshPendingLocked();
        return 0;
    }
    std::erase_if(served, [&](const auto& entry) { return forImages(entry.first, entry.second) && within(hulls, entry.first, entry.second); });
    std::erase_if(imageServed, [&](const auto& entry) { return !served.contains(entry.first); });
    std::uint64_t bytes = 0;
    for (const auto& span : released) bytes += span.size;
    ++imageReleases;
    imageReleasedBytes += bytes;
    refreshPendingLocked();
    return bytes;
}

std::uint64_t ResidencyService::BoundWithin(std::vector<GuestSpan> spans) const {
    if (!Attached() || spans.empty()) return 0;
    std::sort(spans.begin(), spans.end(), [](const GuestSpan& left, const GuestSpan& right) { return left.address < right.address; });
    std::vector<GuestSpan> merged;
    for (const auto& span : spans) {
        if (!merged.empty() && span.address <= merged.back().address + merged.back().size) merged.back().size = std::max(merged.back().size, span.address + span.size - merged.back().address);
        else merged.push_back(span);
    }
    std::lock_guard lock(mutex);
    return ledger->BoundWithin(merged);
}

std::string ResidencyService::Line() const {
    if (!Attached()) return {};
    std::lock_guard lock(mutex);
    const auto ledgerCounts = ledger->Counts();
    const auto uploadCounts = uploads->Counts();
    std::uint64_t stagingHeld = 0;
    for (const auto& buffer : stagingPool) stagingHeld += buffer->Bytes().size();
    char line[768];
    std::snprintf(line, sizeof(line), "[recode-residency] ranges %llu, pools %llu, bound %llu MiB of %llu MiB budget, chunks bound %llu, evicted %llu, refused %llu; uploads dirty %llu (%llu MiB) full %llu (%llu MiB) not resident %llu MiB; recorded %llu (%llu MiB), of them without a copy %llu (%llu MiB); staging %llu created, %llu reused, %llu held (%llu MiB); served %llu, serves refused %llu, allocation ranges %llu, spans covered across ranges %llu (%llu gap ranges), ranges removed %llu\n",
        static_cast<unsigned long long>(ledgerCounts.ranges), static_cast<unsigned long long>(ledgerCounts.pools), static_cast<unsigned long long>(ledgerCounts.boundBytes >> 20), static_cast<unsigned long long>(ledgerCounts.budget >> 20),
        static_cast<unsigned long long>(ledgerCounts.bound), static_cast<unsigned long long>(ledgerCounts.evicted), static_cast<unsigned long long>(ledgerCounts.refused),
        static_cast<unsigned long long>(uploadCounts.dirtyUploads), static_cast<unsigned long long>(uploadCounts.dirtyBytes >> 20), static_cast<unsigned long long>(uploadCounts.fullUploads), static_cast<unsigned long long>(uploadCounts.fullBytes >> 20), static_cast<unsigned long long>(uploadCounts.skippedBytes >> 20),
        static_cast<unsigned long long>(recordedUploads), static_cast<unsigned long long>(recordedBytes >> 20), static_cast<unsigned long long>(roomUploads), static_cast<unsigned long long>(roomBytes >> 20), static_cast<unsigned long long>(stagingCreated), static_cast<unsigned long long>(stagingReused), static_cast<unsigned long long>(stagingPool.size()), static_cast<unsigned long long>(stagingHeld >> 20), static_cast<unsigned long long>(served.size()), static_cast<unsigned long long>(serveRefusals), static_cast<unsigned long long>(ownerRanges), static_cast<unsigned long long>(coveredSpans), static_cast<unsigned long long>(ledgerCounts.gapRanges), static_cast<unsigned long long>(ledgerCounts.removals));
    if (!mirrorTable) return line;
    char table[512];
    std::snprintf(table, sizeof(table), "[recode-mirror] window 0x%llx bytes, import spaces %llu; fault pages served %llu, already bound %llu, refused %llu; read backs %llu (%llu KiB), not resident %llu KiB\n", static_cast<unsigned long long>(MirrorWindow()),
        static_cast<unsigned long long>(importMaps), static_cast<unsigned long long>(faultPagesServed), static_cast<unsigned long long>(faultPagesMapped), static_cast<unsigned long long>(faultPagesRefused), static_cast<unsigned long long>(readBacks), static_cast<unsigned long long>(readBackBytes >> 10), static_cast<unsigned long long>(readBackMissedBytes >> 10));
    std::string spaces;
    const auto binds = device->TakeCounts();
    if (binds.calls != 0 || binds.queued != 0) {
        char text[224];
        std::snprintf(text, sizeof(text), "[recode-binds] %s: %llu vkQueueBindSparse calls (%llu waited on a fence), %llu chunks, %llu queued, %.1f ms in the calls\n", batchedBinds ? "batched" : "one call per bind", static_cast<unsigned long long>(binds.calls), static_cast<unsigned long long>(binds.syncCalls), static_cast<unsigned long long>(binds.chunks), static_cast<unsigned long long>(binds.queued), static_cast<double>(binds.nanoseconds) / 1e6);
        spaces += text;
    }
    if (settleReadBacks != 0 || readBackFailures != 0) {
        char text[160];
        std::snprintf(text, sizeof(text), "[recode-readback] %llu read-backs on the settle queue, %llu failed\n", static_cast<unsigned long long>(settleReadBacks), static_cast<unsigned long long>(readBackFailures));
        spaces += text;
    }
    if (scatterJobs != 0 || scatterOverlaps != 0) {
        char text[192];
        std::snprintf(text, sizeof(text), "[recode-upload-scatter] %llu jobs spread %llu blocks, %llu pages went with a mask of their changed words, %llu lists named memory twice\n", static_cast<unsigned long long>(scatterJobs), static_cast<unsigned long long>(scatterBlocks), static_cast<unsigned long long>(scatterMasks), static_cast<unsigned long long>(scatterOverlaps));
        spaces += text;
    }
    {
        char text[192];
        std::snprintf(text, sizeof(text), "[recode-mirror-spaces] served %llu, refused %llu, %llu MiB\n", static_cast<unsigned long long>(spacesServed), static_cast<unsigned long long>(spacesRefused), static_cast<unsigned long long>(spaceBytes >> 20));
        spaces += text;
    }
    if (ledger != nullptr) {
        const auto use = ledger->Pools();
        char text[320];
        std::snprintf(text, sizeof(text), "[recode-mirror-pools] image pools %llu with %llu MiB free (by quarter filled %llu %llu %llu %llu), other pools %llu with %llu MiB free (%llu %llu %llu %llu)\n", static_cast<unsigned long long>(use.pools[1]), static_cast<unsigned long long>(use.freeChunks[1] * ChunkBytes >> 20), static_cast<unsigned long long>(use.byFill[1][0]), static_cast<unsigned long long>(use.byFill[1][1]), static_cast<unsigned long long>(use.byFill[1][2]), static_cast<unsigned long long>(use.byFill[1][3]), static_cast<unsigned long long>(use.pools[0]), static_cast<unsigned long long>(use.freeChunks[0] * ChunkBytes >> 20), static_cast<unsigned long long>(use.byFill[0][0]), static_cast<unsigned long long>(use.byFill[0][1]), static_cast<unsigned long long>(use.byFill[0][2]), static_cast<unsigned long long>(use.byFill[0][3]));
        spaces += text;
    }
    if (idleReleases != 0) {
        char text[160];
        std::snprintf(text, sizeof(text), "[recode-mirror-idle] %llu MiB released in pieces not used for the idle span, %llu sweeps\n", static_cast<unsigned long long>(idleReleasedBytes >> 20), static_cast<unsigned long long>(idleReleases));
        spaces += text;
    }
    if (imageReleases != 0) {
        char text[160];
        std::snprintf(text, sizeof(text), "[recode-mirror-release] %llu MiB released under decoded image records in %llu sweeps\n", static_cast<unsigned long long>(imageReleasedBytes >> 20), static_cast<unsigned long long>(imageReleases));
        spaces += text;
    }
    return std::string(line) + table + spaces;
}

}
