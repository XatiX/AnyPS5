#include "prx/libc/include/GuestAllocations.hpp"
#include "prx/libSceAgcDriver/Unified/include/MemoryCore.hpp"
#include "prx/libSceAgcDriver/Execution/include/Driver/Queues/WorkerAffinity.hpp"
#include "prx/libSceAgcDriver/Unified/include/Downgrades.hpp"
#include "prx/libSceAgcDriver/Unified/include/Events.hpp"
#include "prx/libSceAgcDriver/Unified/include/FaultSites.hpp"
#include "prx/libSceAgcDriver/Unified/include/ReadbackAhead.hpp"
#include <algorithm>
#include <atomic>
#include <bit>
#include <chrono>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <map>
#include <mutex>
#include <set>
#include <shared_mutex>
#include <string_view>
#include <utility>
#include <string>
#include <vector>
#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <unistd.h>
#endif

namespace AgcDriver::Unified {

void WriteFaultMessage(const char* format, ...) {
    char line[512];
    va_list args;
    va_start(args, format);
    const auto n = std::vsnprintf(line, sizeof(line), format, args);
    va_end(args);
    if (n <= 0) return;
    const auto bytes = std::min(static_cast<std::size_t>(n), sizeof(line) - 1);
#ifdef _WIN32
    const auto handle = GetStdHandle(STD_ERROR_HANDLE);
    DWORD written = 0;
    if (handle != nullptr && handle != INVALID_HANDLE_VALUE) WriteFile(handle, line, static_cast<DWORD>(bytes), &written, nullptr);
#else
    const auto written = ::write(STDERR_FILENO, line, bytes);
    static_cast<void>(written);
#endif
}

namespace {

struct ViewWriteGuard {
    std::atomic<std::uint64_t>& seq;
    std::atomic<std::uint32_t>& active;
    ViewWriteGuard(std::atomic<std::uint64_t>& s, std::atomic<std::uint32_t>& a) : seq(s), active(a) {
        active.fetch_add(1u, std::memory_order_acq_rel);
        seq.fetch_add(1u, std::memory_order_release);
    }
    ~ViewWriteGuard() {
        seq.fetch_add(1u, std::memory_order_release);
        active.fetch_sub(1u, std::memory_order_acq_rel);
    }
    ViewWriteGuard(const ViewWriteGuard&) = delete;
    ViewWriteGuard& operator=(const ViewWriteGuard&) = delete;
};

constexpr std::uint64_t pageOf(std::uint64_t address) {
    return address & ~(PageBytes - 1);
}

using DwordMask = std::array<std::uint64_t, 16>;

void setDwordBit(DwordMask& mask, std::uint32_t dword) {
    mask[(dword >> 6u) & 15u] |= std::uint64_t{1} << (dword & 63u);
}

void setDwordRange(DwordMask& mask, std::uint32_t firstDword, std::uint32_t lastDword) {
    for (std::uint32_t dword = firstDword; dword <= lastDword; ++dword) setDwordBit(mask, dword);
}

void orDwordMask(DwordMask& dst, const DwordMask& src) {
    for (std::size_t index = 0; index < dst.size(); ++index) dst[index] |= src[index];
}

bool dwordMasksOverlap(const DwordMask& left, const DwordMask& right) {
    std::uint64_t any = 0;
    for (std::size_t index = 0; index < left.size(); ++index) any |= left[index] & right[index];
    return any != 0u;
}

bool watchedDwordsChanged(const std::byte* view, const std::byte* latest, const DwordMask& watched) {
    for (std::size_t wordIndex = 0; wordIndex < watched.size(); ++wordIndex) {
        std::uint64_t bits = watched[wordIndex];
        while (bits != 0u) {
            const auto bit = static_cast<std::size_t>(std::countr_zero(bits));
            bits &= bits - 1u;
            const auto byteOffset = (wordIndex * 64u + bit) * 4u;
            if (std::memcmp(view + byteOffset, latest + byteOffset, 4u) != 0) return true;
        }
    }
    return false;
}

bool collectUnchangedFaultDwords(const std::byte* view, const std::byte* latest, std::span<const std::uint16_t> offsets, DwordMask& outMask) {
    outMask.fill(0u);
    bool anyUnchanged = false;
    for (const auto rawOffset : offsets) {
        const auto lineOffset = static_cast<std::uint32_t>(rawOffset & ~std::uint16_t{7});
        if (std::memcmp(view + lineOffset, latest + lineOffset, 8u) != 0) continue;
        anyUnchanged = true;
        setDwordRange(outMask, lineOffset >> 2u, (lineOffset >> 2u) + 1u);
    }
    return anyUnchanged;
}

bool timesHolds() {
    static const bool on = std::getenv("APS5_RECODE_TRACE_LANE_WAITS") != nullptr;
    return on;
}

std::int64_t holdNow() {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

struct HoldSite {
    std::atomic<std::uint64_t> holds{0};
    std::atomic<std::uint64_t> nanoseconds{0};
    std::atomic<std::uint64_t> longest{0};
    std::atomic<std::uint32_t> file{0};
};

std::array<HoldSite, 8192>& holdSites() {
    static auto& sites = *new std::array<HoldSite, 8192>();
    return sites;
}

bool timedReadMirror(MemoryHost& current, std::uint64_t address, std::span<std::byte> out) {
    const auto started = std::chrono::steady_clock::now();
    const bool read = current.ReadMirror(address, out);
    MemoryCore::ThreadReadBackNanoseconds() += static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - started).count());
    return read;
}

bool timedReadMirrorRanges(MemoryHost& current, std::span<const DirtyRange> ranges, std::span<std::byte> out) {
    const auto started = std::chrono::steady_clock::now();
    const bool read = current.ReadMirrorRanges(ranges, out);
    MemoryCore::ThreadReadBackNanoseconds() += static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - started).count());
    return read;
}

void noteOwnedSite(std::uintptr_t site, std::uint64_t nanoseconds, bool pending) {
    static const bool on = std::getenv("APS5_RECODE_OWNED_SITES") != nullptr;
    if (!on) return;
    struct Tally {
        std::uint64_t faults = 0;
        std::uint64_t nanoseconds = 0;
        std::uint64_t pending = 0;
        std::string name;
    };
    static std::mutex tallyMutex;
    static std::map<std::pair<std::uintptr_t, std::uint64_t>, Tally> tallies;
    static auto since = std::chrono::steady_clock::now();
    std::lock_guard lock(tallyMutex);
#ifdef _WIN32
    const std::uint64_t thread = GetCurrentThreadId();
#else
    const std::uint64_t thread = 0;
#endif
    auto& tally = tallies[{site, thread}];
    ++tally.faults;
    tally.nanoseconds += nanoseconds;
    if (pending) ++tally.pending;
#ifdef _WIN32
    if (tally.name.empty()) {
        PWSTR description = nullptr;
        if (SUCCEEDED(GetThreadDescription(GetCurrentThread(), &description)) && description != nullptr) {
            for (const wchar_t* c = description; *c != 0 && tally.name.size() < 40u; ++c) tally.name.push_back(*c < 128 ? static_cast<char>(*c) : '?');
            LocalFree(description);
        }
        if (tally.name.empty()) tally.name = "-";
    }
#endif
    const auto now = std::chrono::steady_clock::now();
    if (now - since < std::chrono::seconds(10)) return;
    since = now;
    std::vector<std::pair<std::pair<std::uintptr_t, std::uint64_t>, Tally>> sorted(tallies.begin(), tallies.end());
    std::ranges::sort(sorted, [](const auto& a, const auto& b) { return a.second.nanoseconds > b.second.nanoseconds; });
    std::string line = "[recode-owned-sites] 10 s:";
    for (std::size_t index = 0; index < sorted.size() && index < 8u; ++index) {
        char text[160];
        std::snprintf(text, sizeof(text), " thread %llu %s %llu faults (%llu pending at park) %.1f ms;", static_cast<unsigned long long>(sorted[index].first.second), sorted[index].second.name.c_str(), static_cast<unsigned long long>(sorted[index].second.faults), static_cast<unsigned long long>(sorted[index].second.pending), static_cast<double>(sorted[index].second.nanoseconds) / 1e6);
        line += " " + FaultSites::Describe(sorted[index].first.first) + text;
    }
    std::fprintf(stderr, "%s\n", line.c_str());
    tallies.clear();
}

bool chainsLandings() {
    static const bool chains = [] {
        const char* value = std::getenv("APS5_RECODE_CHAINED_LANDINGS");
        return value == nullptr || std::string_view(value) != "0";
    }();
    return chains;
}

bool subpageUnchangedOpen() {
    static const bool on = [] {
        const char* value = std::getenv("APS5_RECODE_SUBPAGE_UNCHANGED_OPEN");
        return value == nullptr || std::string_view(value) != "0";
    }();
    return on;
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

bool testValid(const std::array<std::uint64_t, PageBytes / 64u>& valid, std::size_t off) {
    return (valid[off / 64u] & (std::uint64_t{1} << (off % 64u))) != 0u;
}

thread_local volatile bool opensOwnedReads = false;

}

MemoryCore::OpensOwnedReads::OpensOwnedReads() : previous(opensOwnedReads) {
    opensOwnedReads = true;
}

MemoryCore::OpensOwnedReads::~OpensOwnedReads() {
    opensOwnedReads = previous;
}

MemoryCore::~MemoryCore() {
    {
        std::lock_guard lock(parkMutex);
        resolverStop = true;
    }
    parkSignal.notify_all();
    if (resolver.joinable()) resolver.join();
}

void MemoryCore::SetHost(MemoryHost* next) {
    host.store(next, std::memory_order_release);
    if (next == nullptr) return;
    std::lock_guard lock(parkMutex);
    if (resolverStarted) return;
    resolverStarted = true;
    resolver = std::thread([this] { resolverLoop(); });
    resolverThread = resolver.get_id();
}

bool MemoryCore::BumpWrittenSerial(std::uint64_t address, std::uint64_t size, std::uint64_t serial) {
    if (size == 0) return true;
    for (auto prev = lastGpuWriteSerial.load(std::memory_order_relaxed); serial > prev && !lastGpuWriteSerial.compare_exchange_weak(prev, serial, std::memory_order_release, std::memory_order_relaxed);) {
    }
    if (!pages.GpuOwnedQuiet(address, size)) return false;
    written.Note(address, size, serial);
    if (ReadbackAhead::Enabled()) std::atomic_thread_fence(std::memory_order_seq_cst);
    if (!pages.GpuOwnedQuiet(address, size)) return false;
    quietOwnedTakes.fetch_add(1, std::memory_order_relaxed);
    return true;
}

bool MemoryCore::TryNotePlaneWrites(std::span<const DirtyRange> planes, std::uint64_t serial) {
    auto* current = host.load(std::memory_order_acquire);
    if (serial == 0u || current == nullptr || planes.empty()) return false;
    for (const auto& [address, size] : planes) {
        if (size == 0u || address + size < address || !current->PatientView(address, static_cast<std::size_t>(size))) return false;
    }
    MemoryCoreHold lock(mutex);
    if (!pages.TryOwnPlanes(planes, [this](std::span<const ProtectionChange> prior) {
            return protector.ArmPlanes(prior);
        })) return false;
    for (auto prev = lastGpuWriteSerial.load(std::memory_order_relaxed); serial > prev && !lastGpuWriteSerial.compare_exchange_weak(prev, serial, std::memory_order_release, std::memory_order_relaxed);) {
    }
    for (const auto& [address, size] : planes) {
        if (!writeBacks.empty() || !preImages.empty()) {
            for (auto page = address; page < address + size; page += PageBytes) {
                preImages.erase(page);
                if (const auto back = writeBacks.find(page); back != writeBacks.end()) back->second.serial = 0;
            }
            activePreImages.store(preImages.size(), std::memory_order_release);
        }
        written.Note(address, size, serial, WritePolicy::SettleBeforeHostWrite);
        ownedPages.fetch_add(size / PageBytes, std::memory_order_relaxed);
    }
    readableGen.fetch_add(1, std::memory_order_release);
    return true;
}

GpuWriteMark MemoryCore::NoteGpuWrite(std::uint64_t address, std::uint64_t size, std::uint64_t serial, bool takeDirty) {
    GpuWriteMark mark;
    if (size == 0) return mark;
    for (auto prev = lastGpuWriteSerial.load(std::memory_order_relaxed); serial > prev && !lastGpuWriteSerial.compare_exchange_weak(prev, serial, std::memory_order_release, std::memory_order_relaxed);) {
    }
    if (pages.StreamIn(address, size)) {
        pages.DemoteStream(address, size, StreamReason::GpuWrite);
        BumpConsumeEpoch();
    }
    auto* current = host.load(std::memory_order_acquire);
    const bool hasPatientView = current != nullptr && current->PatientView(address, static_cast<std::size_t>(size)) != nullptr;
    static const bool alwaysLocked = std::getenv("APS5_RECODE_OWNED_TAKE_LOCKED") != nullptr;
    if (!alwaysLocked && current != nullptr && pages.GpuOwnedQuiet(address, size)) {
        const bool fullyViewed = hasPatientView || current->FullyViewed(address, size);
        if (fullyViewed) {
            mark.sequence = written.Note(address, size, serial, WritePolicy::Normal, &mark.hadEarlierWrite);
            if (ReadbackAhead::Enabled()) std::atomic_thread_fence(std::memory_order_seq_cst);
            if (!pages.GpuOwnedQuiet(address, size)) {
                quietRetakes.fetch_add(1, std::memory_order_relaxed);
                if (hasPatientView) {
                    takeViewed(mark, address, size, takeDirty);
                } else {
                    for (const auto& piece : current->ViewedPieces(address, size)) takeViewed(mark, piece.address, piece.size, takeDirty);
                    pieceWrites.fetch_add(1, std::memory_order_relaxed);
                }
                return mark;
            }
            const auto end = address + size;
            const auto firstWhole = (address + PageBytes - 1) & ~(PageBytes - 1);
            const auto lastWhole = end & ~(PageBytes - 1);
            if (firstWhole >= lastWhole) {
                mark.open.push_back({address, size});
                openBytes.fetch_add(size, std::memory_order_relaxed);
            } else {
                if (address < firstWhole) mark.open.push_back({address, firstWhole - address});
                mark.owned.push_back({firstWhole, lastWhole - firstWhole});
                if (lastWhole < end) mark.open.push_back({lastWhole, end - lastWhole});
                openBytes.fetch_add((firstWhole - address) + (end - lastWhole), std::memory_order_relaxed);
                ownedPages.fetch_add((lastWhole - firstWhole) / PageBytes, std::memory_order_relaxed);
            }
            quietOwnedTakes.fetch_add(1, std::memory_order_relaxed);
            if (!hasPatientView) pieceWrites.fetch_add(1, std::memory_order_relaxed);
            return mark;
        }
    }
    static const bool keepsEarlierWrites = std::getenv("APS5_RECODE_UPLOAD_OVER_GPU_WRITES") == nullptr;
    const auto earlier = keepsEarlierWrites ? written.In(address, size) : std::vector<WrittenRange>{};
    mark.sequence = written.Note(address, size, serial, WritePolicy::Normal, &mark.hadEarlierWrite);
    if (hasPatientView) {
        takeViewed(mark, address, size, takeDirty);
        dropEarlierWrites(mark, earlier);
        return mark;
    }
    const auto viewed = current != nullptr ? current->ViewedPieces(address, size) : std::vector<DirtyRange>{};
    auto cursor = address;
    for (const auto& piece : viewed) {
        if (piece.address > cursor) leaveUnviewed(mark, cursor, piece.address - cursor, current);
        takeViewed(mark, piece.address, piece.size, takeDirty);
        cursor = piece.address + piece.size;
    }
    if (cursor < address + size) leaveUnviewed(mark, cursor, address + size - cursor, current);
    if (!viewed.empty()) pieceWrites.fetch_add(1, std::memory_order_relaxed);
    dropEarlierWrites(mark, earlier);
    return mark;
}

void MemoryCore::dropEarlierWrites(GpuWriteMark& mark, const std::vector<WrittenRange>& earlier) {
    if (earlier.empty() || mark.upload.empty()) return;
    auto sorted = earlier;
    std::ranges::sort(sorted, {}, &WrittenRange::begin);
    std::vector<DirtyRange> kept;
    kept.reserve(mark.upload.size());
    const auto keep = [&](std::uint64_t begin, std::uint64_t stop) {
        if (stop <= begin) return;
        if (!kept.empty() && kept.back().address + kept.back().size == begin) kept.back().size += stop - begin;
        else kept.push_back({begin, stop - begin});
    };
    for (const auto& range : mark.upload) {
        auto cursor = range.address;
        const auto end = range.address + range.size;
        std::size_t pieceIndex = 0;
        while (cursor < end) {
            const auto next = std::min(end, pageOf(cursor) + PageBytes);
            while (pieceIndex < sorted.size() && sorted[pieceIndex].end <= cursor) ++pieceIndex;
            if (pieceIndex >= sorted.size() || sorted[pieceIndex].begin >= next) {
                keep(cursor, next);
            } else {
                keptGpuPages.fetch_add(1, std::memory_order_relaxed);
                auto at = cursor;
                for (std::size_t k = pieceIndex; k < sorted.size() && sorted[k].begin < next; ++k) {
                    const auto pieceBegin = std::max(sorted[k].begin, cursor);
                    const auto pieceEnd = std::min(sorted[k].end, next);
                    if (pieceBegin > at) {
                        keep(at, pieceBegin);
                        uploadedBesideGpuBytes.fetch_add(pieceBegin - at, std::memory_order_relaxed);
                    }
                    at = std::max(at, pieceEnd);
                }
                if (at < next) {
                    keep(at, next);
                    uploadedBesideGpuBytes.fetch_add(next - at, std::memory_order_relaxed);
                }
            }
            cursor = next;
        }
    }
    mark.upload = std::move(kept);
}

void MemoryCore::takeViewed(GpuWriteMark& mark, std::uint64_t address, std::uint64_t size, bool takeDirty) {
    static const bool alwaysLocked = std::getenv("APS5_RECODE_OWNED_TAKE_LOCKED") != nullptr;
    if (ReadbackAhead::Enabled()) std::atomic_thread_fence(std::memory_order_seq_cst);
    if (!alwaysLocked && pages.GpuOwnedQuiet(address, size)) {
        const auto end = address + size;
        const auto firstWhole = (address + PageBytes - 1) & ~(PageBytes - 1);
        const auto lastWhole = end & ~(PageBytes - 1);
        if (firstWhole >= lastWhole) {
            mark.open.push_back({address, size});
            openBytes.fetch_add(size, std::memory_order_relaxed);
        } else {
            if (address < firstWhole) mark.open.push_back({address, firstWhole - address});
            mark.owned.push_back({firstWhole, lastWhole - firstWhole});
            if (lastWhole < end) mark.open.push_back({lastWhole, end - lastWhole});
            openBytes.fetch_add((firstWhole - address) + (end - lastWhole), std::memory_order_relaxed);
            ownedPages.fetch_add((lastWhole - firstWhole) / PageBytes, std::memory_order_relaxed);
        }
        quietOwnedTakes.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    MemoryCoreHold lock(mutex);
    std::vector<DirtyRange> watchedRuns;
    if (pages.HasWatchedIn(address, size)) {
        const std::array<std::pair<std::uint64_t, std::uint64_t>, 1> span{{{address, size}}};
        watchedRuns = pages.WatchedRunsIn(span);
    }
    auto take = pages.TakeForGpu(address, size, takeDirty);
    if (!take.changes.empty()) readableGen.fetch_add(1, std::memory_order_release);
    protector.Apply(take.changes);
    protector.Apply(pages.Register(address, size));
    std::vector<DirtyRange> watchedRanges;
    if (!watchedRuns.empty()) {
        std::vector<ProtectionChange> fallbackRearm;
        pollWatchedRuns(watchedRuns, watchedRanges, fallbackRearm);
        if (!fallbackRearm.empty()) {
            std::vector<ProtectionChange> rearm;
            for (const auto& change : fallbackRearm) {
                const auto stop = change.address + change.size;
                for (auto page = change.address & ~(PageBytes - 1u); page < stop; page += PageBytes) {
                    if (pages.StateOf(page) == PageState::CpuClean) rearm.push_back({page, PageBytes, change.protection});
                }
            }
            if (!rearm.empty()) protector.Apply(rearm);
        }
        if (takeDirty) {
            for (const auto& range : watchedRanges) Events::Shared().NoteCpu(range.address, range.size, "CPU dirty ranges");
        } else if (!watchedRanges.empty()) {
            std::vector<ProtectionChange> dirtyChanges;
            std::vector<std::uint64_t> releasedPages;
            for (const auto& range : watchedRanges) {
                const auto stop = range.address + range.size;
                for (auto page = range.address & ~(PageBytes - 1u); page < stop; page += PageBytes) {
                    const auto state = pages.StateOf(page);
                    if (state == PageState::GpuOwned) {
                        const auto reclaimed = pages.Reclaim(page, PageBytes, true);
                        dirtyChanges.insert(dirtyChanges.end(), reclaimed.begin(), reclaimed.end());
                        releasedPages.push_back(page);
                    } else if (state == PageState::CpuClean) {
                        static_cast<void>(pages.HandleWrite(page, dirtyChanges));
                    }
                }
            }
            if (!dirtyChanges.empty()) protector.Apply(dirtyChanges);
            if (!releasedPages.empty()) {
                std::ranges::sort(releasedPages);
                releasedPages.erase(std::unique(releasedPages.begin(), releasedPages.end()), releasedPages.end());
                std::vector<DirtyRange> keptOwned;
                for (const auto& ownedRange : take.owned) {
                    auto cursor = ownedRange.address;
                    const auto ownedEnd = ownedRange.address + ownedRange.size;
                    for (const auto page : releasedPages) {
                        if (page + PageBytes <= cursor) continue;
                        if (page >= ownedEnd) break;
                        if (page > cursor) keptOwned.push_back({cursor, page - cursor});
                        take.open.push_back({page, PageBytes});
                        cursor = std::min(ownedEnd, page + PageBytes);
                    }
                    if (cursor < ownedEnd) keptOwned.push_back({cursor, ownedEnd - cursor});
                }
                take.owned = std::move(keptOwned);
            }
        }
    }
    if (!take.dirty.empty() && (!sharedPages.empty() || !sharedPreImages.empty())) take.dirty = narrowShared(std::move(take.dirty), true);
    std::uint64_t owned = 0;
    for (const auto& range : take.owned) owned += range.size / PageBytes;
    std::uint64_t open = 0;
    for (const auto& range : take.open) open += range.size;
    ownedPages.fetch_add(owned, std::memory_order_relaxed);
    openBytes.fetch_add(open, std::memory_order_relaxed);
    mark.owned.insert(mark.owned.end(), take.owned.begin(), take.owned.end());
    mark.open.insert(mark.open.end(), take.open.begin(), take.open.end());
    mark.upload.insert(mark.upload.end(), take.dirty.begin(), take.dirty.end());
    if (takeDirty && !watchedRanges.empty()) mark.upload.insert(mark.upload.end(), watchedRanges.begin(), watchedRanges.end());
}

void MemoryCore::leaveUnviewed(GpuWriteMark& mark, std::uint64_t address, std::uint64_t size, MemoryHost* current) {
    if (current != nullptr && unviewedReports.fetch_add(1, std::memory_order_relaxed) < UnviewedReports) {
        const auto firstPage = pageOf(address);
        const auto lastPage = pageOf(address + size - 1);
        std::fprintf(stderr, "[recode-gpu-owned] write outside the second view: 0x%llx+0x%llx, %s memory; first page %s, last page %s\n", static_cast<unsigned long long>(address), static_cast<unsigned long long>(size), Protector::RegionKind(address), current->View(firstPage, PageBytes) != nullptr ? "viewed" : "not viewed", current->View(lastPage, PageBytes) != nullptr ? "viewed" : "not viewed");
    }
    const auto drop = [&](std::uint64_t begin, std::uint64_t stop) {
        MemoryCoreHold lock(mutex);
        static const bool perPage = std::getenv("APS5_RECODE_DISCARD_PER_PAGE") != nullptr;
        if (!perPage && stop > begin && pages.NoGpuOwnedIn(begin, stop - begin)) {
            written.Discard(begin, stop - begin);
            gpuOnlyBytes.fetch_add(stop - begin, std::memory_order_relaxed);
            return;
        }
        std::uint64_t run = 0;
        std::uint64_t runEnd = 0;
        const auto flush = [&] {
            if (runEnd > run) written.Discard(run, runEnd - run);
            run = runEnd = 0;
        };
        for (auto at = begin; at < stop;) {
            const auto next = std::min(stop, pageOf(at) + PageBytes);
            if (pages.StateOf(pageOf(at)) == PageState::GpuOwned) {
                ownedUnviewedBytes.fetch_add(next - at, std::memory_order_relaxed);
                flush();
            } else {
                if (perPage) {
                    written.Discard(at, next - at);
                } else if (runEnd == at && runEnd > run) {
                    runEnd = next;
                } else {
                    flush();
                    run = at;
                    runEnd = next;
                }
                gpuOnlyBytes.fetch_add(next - at, std::memory_order_relaxed);
            }
            at = next;
        }
        flush();
    };
    auto cursor = address;
    for (const auto& range : Protector::ReadableRanges(address, size)) {
        if (range.address > cursor) drop(cursor, range.address);
        mark.open.push_back(range);
        unviewedBytes.fetch_add(range.size, std::memory_order_relaxed);
        cursor = range.address + range.size;
    }
    if (cursor < address + size) drop(cursor, address + size);
}

void MemoryCore::NoteLandedGpuWrite(std::uint64_t address, std::uint64_t size, std::uint64_t serial) {
    if (size == 0) return;
    written.Take(address, size, serial);
}

std::uint64_t MemoryCore::NoteWrittenBytes(std::uint64_t address, std::uint64_t size, std::uint64_t serial) {
    return written.Note(address, size, serial);
}

std::uint64_t MemoryCore::NoteStoredBytes(std::uint64_t address, std::span<const std::byte> before, std::uint64_t serial) {
    const auto sequence = written.Note(address, before.size(), serial);
    std::lock_guard lock(storedMutex);
    storedBefore[address] = StoredBefore{std::vector<std::byte>(before.begin(), before.end()), sequence};
    return sequence;
}

void MemoryCore::ReleaseStoredBytes(std::uint64_t address, std::uint64_t size, std::uint64_t sequence) {
    written.TakeNoted(address, size, sequence);
    std::lock_guard lock(storedMutex);
    const auto found = storedBefore.find(address);
    if (found != storedBefore.end() && found->second.sequence == sequence) storedBefore.erase(found);
}

void MemoryCore::ReleaseLandedWrite(std::uint64_t address, std::uint64_t size, std::uint64_t sequence) {
    static_cast<void>(written.TakeNoted(address, size, sequence));
}

void MemoryCore::LandDiff(std::uint64_t address, std::span<const std::byte> before, std::span<const std::byte> after, std::uint64_t serial, bool pipelined) {
    const auto bytes = std::min(before.size(), after.size());
    if (bytes == 0) return;
    auto* current = host.load(std::memory_order_acquire);
    if (current == nullptr) return;
    const auto generation = GuestAllocations::GuestAllocationsGeneration_nid_postfix();
    if (auto* view = current->PatientView(address, bytes); view != nullptr) {
        landDiffThrough(view, generation, address, before.first(bytes), after.first(bytes), serial, *current, pipelined);
        return;
    }
    for (const auto& piece : current->ViewedPieces(address, bytes)) {
        auto* view = current->PatientView(piece.address, static_cast<std::size_t>(piece.size));
        if (view == nullptr) continue;
        const auto offset = static_cast<std::size_t>(piece.address - address);
        landDiffThrough(view, generation, piece.address, before.subspan(offset, static_cast<std::size_t>(piece.size)), after.subspan(offset, static_cast<std::size_t>(piece.size)), serial, *current, pipelined);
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
    const ViewWriteGuard viewGuard(viewWriteSeq, viewWriteActive);
    const auto prevIt = serial != 0u ? landedPages.find(page) : landedPages.end();
    if (prevIt != landedPages.end() && prevIt->second.view == reinterpret_cast<std::uintptr_t>(view) && prevIt->second.hasSerialAbove(0u, static_cast<std::uint16_t>(PageBytes), serial)) {
        landGpuWriteThrough(page, view, {data, PageBytes}, serial, generation);
        return;
    }
    std::memcpy(view, data, PageBytes);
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
        const auto sharedIt = sharedPreImages.find(pg);
        auto* sharedBytes = sharedIt != sharedPreImages.end() ? sharedIt->second.data() : nullptr;
        if (prev == nullptr || !prev->hasSerialAbove(pgOff, pgEnd, serial)) {
            std::memcpy(view + offset, bytes.data() + offset, chunk);
            if (preBytes != nullptr) std::memcpy(preBytes + pgOff, bytes.data() + offset, chunk);
            if (sharedBytes != nullptr) std::memcpy(sharedBytes + pgOff, bytes.data() + offset, chunk);
        } else {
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
                view[offset + i] = b;
                if (preBytes != nullptr) preBytes[off] = b;
                if (sharedBytes != nullptr) sharedBytes[off] = b;
            }
        }
        offset += chunk;
    }
    recordLandedRange(address, view, bytes, serial, generation);
}

void MemoryCore::landDiffThrough(std::byte* view, std::uint64_t generation, std::uint64_t address, std::span<const std::byte> before, std::span<const std::byte> after, std::uint64_t serial, MemoryHost& current, bool pipelined) {
    const auto bytes = before.size();
    const bool allEqual = std::memcmp(before.data(), after.data(), bytes) == 0;
    MemoryCoreTimedMutex timedMutex(mutex);
    std::unique_lock lock(timedMutex);
    const ViewWriteGuard viewGuard(viewWriteSeq, viewWriteActive);
    Downgrades::WatchTouch("a diff landing", address, bytes);
    Downgrades::WatchWords("a diff landing, before", address, before);
    Downgrades::WatchWords("a diff landing, after", address, after);
    const auto currentGeneration = GuestAllocations::GuestAllocationsGeneration_nid_postfix();
    const bool subpage = subpageUnchangedOpen() && !watchedUnchangedDwords.empty();
    const bool chains = chainsLandings();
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
        const bool hasNewerSerial = prev != nullptr && prev->hasSerialAbove(pgOff, static_cast<std::uint16_t>(pgOff + chunk), serial);
        const bool sliceUnchanged = !hasNewerSerial && (allEqual || std::memcmp(before.data() + atBase, after.data() + atBase, chunk) == 0);
        if (sliceUnchanged && std::memcmp(view + atBase, after.data() + atBase, chunk) == 0) {
            atBase += chunk;
            continue;
        }
        const auto preIt = preImages.find(pg);
        auto* preBytes = preIt != preImages.end() ? preIt->second.data() : nullptr;
        const auto sharedIt = sharedPreImages.find(pg);
        auto* sharedBytes = sharedIt != sharedPreImages.end() ? sharedIt->second.data() : nullptr;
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
                    if (view[at] != after[at]) {
                        ++foreign;
                        appendForeign(guestAddr);
                    }
                    continue;
                }
                view[at] = after[at];
                if (preBytes != nullptr) preBytes[off] = after[at];
                if (sharedBytes != nullptr) sharedBytes[off] = after[at];
                ++changed;
                if (changedRunStart == std::numeric_limits<std::size_t>::max()) changedRunStart = at;
                continue;
            }
            if (view[at] == after[at]) {
                flushChangedRun(at);
                continue;
            }
            if (prevValidAt && testValid(prev->valid, off) && view[at] == prev->bytes[off] && before[at] != prev->bytes[off]) {
                ++chained;
                if (chains) {
                    view[at] = after[at];
                    if (preBytes != nullptr) preBytes[off] = after[at];
                    if (sharedBytes != nullptr) sharedBytes[off] = after[at];
                    if (changedRunStart == std::numeric_limits<std::size_t>::max()) changedRunStart = at;
                } else {
                    flushChangedRun(at);
                    appendForeign(guestAddr);
                }
                continue;
            }
            flushChangedRun(at);
            ++foreign;
            appendForeign(guestAddr);
        }
        flushChangedRun(atBase + chunk);
        atBase += chunk;
    }
    recordLandedRange(address, view, after, serial, generation);
    if ((chained != 0 || foreign != 0) && diffReports.fetch_add(1, std::memory_order_relaxed) < DiffReports) {
        std::fprintf(stderr, "[recode-gpu-owned] diff landing 0x%llx+0x%llx (batch %llu): %llu bytes behind an older landing%s, %llu bytes left unlike the mirror\n", static_cast<unsigned long long>(address), static_cast<unsigned long long>(bytes), static_cast<unsigned long long>(serial), static_cast<unsigned long long>(chained), chains ? " brought up" : " left", static_cast<unsigned long long>(foreign));
    }
    diffChainedBytes.fetch_add(chained, std::memory_order_relaxed);
    diffForeignBytes.fetch_add(foreign, std::memory_order_relaxed);
    if (chains) changed += chained;
    written.Take(address, bytes, serial);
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

void MemoryCore::openWithPreImage(std::uint64_t page, std::byte* preResolvedView) {
    auto* current = host.load(std::memory_order_acquire);
    auto* view = preResolvedView != nullptr ? preResolvedView : (current != nullptr ? current->View(page, PageBytes) : nullptr);
    if (view != nullptr) {
        std::vector<std::byte> image(PageBytes);
        if (tryCopyGuest(reinterpret_cast<std::uintptr_t>(view), image.data(), PageBytes)) {
            if (sharedPages.contains(page)) sharedPreImages[page] = image;
            preImages[page] = std::move(image);
            activePreImages.store(preImages.size(), std::memory_order_release);
            preImageCount.fetch_add(1, std::memory_order_relaxed);
        } else {
            written.Discard(page, PageBytes);
        }
    } else {
        written.Discard(page, PageBytes);
    }
    consumeEpoch.fetch_add(1, std::memory_order_release);
    writeFaultEpoch.fetch_add(1, std::memory_order_release);
    protector.Apply(pages.Reclaim(page, PageBytes, true));
    consumeEpoch.fetch_add(1, std::memory_order_release);
    writeFaultEpoch.fetch_add(1, std::memory_order_release);
    Events::Shared().Note(page, PageBytes, 0, "pre-image opens");
}

std::uint64_t MemoryCore::applyLandOpenPieces(MemoryHost& current, std::uint64_t page, std::uint64_t begin, std::uint64_t end, std::span<const std::byte> mirror, GpuWritten::Snapshot snapshot, MemoryHost::Mapping mapping, bool staged, std::uint64_t landedSerial) {
    const auto span = end - begin;
    const auto generation = GuestAllocations::GuestAllocationsGeneration_nid_postfix();
    auto* preView = current.PatientView(begin, static_cast<std::size_t>(span));
    MemoryCoreTimedMutex timedMutex(mutex);
    std::unique_lock lock(timedMutex);
    const auto found = preImages.find(page);
    auto* view = preView != nullptr ? preView : current.View(begin, static_cast<std::size_t>(span));
    const auto nowMapping = current.CurrentMapping();
    const bool mappingValid = &current == host.load(std::memory_order_acquire) &&
        (nowMapping == mapping || (nowMapping.second == mapping.second && GuestAllocations::GuestAllocationsMappingUnchanged_nid_no_patch(begin, span, mapping.first, nowMapping.first)));
    if (found == preImages.end() || view == nullptr || !mappingValid) return 0;
    const ViewWriteGuard viewGuard(viewWriteSeq, viewWriteActive);
    std::vector<WrittenRange> pieces;
    auto retirement = written.TakeOpen(begin, span, snapshot, pieces);
    auto& before = found->second;
    const auto sharedIt = sharedPreImages.find(page);
    auto* sharedBefore = sharedIt != sharedPreImages.end() ? sharedIt->second.data() : nullptr;
    const auto currentGeneration = GuestAllocations::GuestAllocationsGeneration_nid_postfix();
    const auto pageView = reinterpret_cast<std::uintptr_t>(view) - static_cast<std::size_t>(begin - page);
    const auto prevIt = landedPages.find(page);
    const LandedPage* prev = (prevIt != landedPages.end() && prevIt->second.view == pageView) ? &prevIt->second : nullptr;
    std::vector<std::pair<std::uint64_t, std::uint64_t>> changes;
    if (prev != nullptr && prev->generation != currentGeneration) {
        std::uint64_t observed = 0;
        if (GuestAllocations::GuestAllocationsChangesSince_nid_no_patch(prev->generation, changes, observed)) {
            std::erase_if(changes, [&](const auto& c) { return c.second <= begin || c.first >= end; });
            std::sort(changes.begin(), changes.end());
        } else {
            prev = nullptr;
        }
    }
    const bool chains = chainsLandings();
    const auto pieceSerial = staged ? landedSerial : snapshot.completed;
    std::uint64_t changed = 0;
    for (const auto& piece : pieces) {
        if (piece.serial > snapshot.completed) continue;
        for (auto at = piece.begin; at < piece.end; ++at) {
            const auto off = static_cast<std::uint16_t>(at - page);
            const auto vOff = static_cast<std::size_t>(at - begin);
            const auto byte = mirror[vOff];
            bool prevValidAt = prev != nullptr;
            if (prevValidAt && !changes.empty()) {
                for (const auto& c : changes) {
                    if (at >= c.first && at < c.second) {
                        prevValidAt = false;
                        break;
                    }
                }
            }
            if (prevValidAt && prev->serialAt(off) > pieceSerial) continue;
            if (byte != before[off]) {
                view[vOff] = byte;
                before[off] = byte;
                if (sharedBefore != nullptr) sharedBefore[off] = byte;
                ++changed;
            } else if (view[vOff] != byte && prevValidAt && testValid(prev->valid, off) && view[vOff] == prev->bytes[off] && before[off] != prev->bytes[off]) {
                if (chains) {
                    view[vOff] = byte;
                    before[off] = byte;
                    if (sharedBefore != nullptr) sharedBefore[off] = byte;
                    ++changed;
                }
            }
        }
    }
    std::vector<DirtyRange> diffUploads;
    for (std::size_t i = 0; i < static_cast<std::size_t>(span); ++i) {
        if (view[i] == mirror[i]) continue;
        const auto guestAddr = begin + i;
        const auto off = static_cast<std::uint16_t>(guestAddr - page);
        bool prevValidAt = prev != nullptr;
        if (prevValidAt && !changes.empty()) {
            for (const auto& c : changes) {
                if (guestAddr >= c.first && guestAddr < c.second) {
                    prevValidAt = false;
                    break;
                }
            }
        }
        if (prevValidAt && prev->serialAt(off) > pieceSerial) continue;
        if (!diffUploads.empty() && diffUploads.back().address + diffUploads.back().size == guestAddr) {
            ++diffUploads.back().size;
        } else {
            diffUploads.push_back({guestAddr, 1u});
        }
    }
    for (const auto& piece : pieces) {
        if (piece.serial > snapshot.completed) continue;
        recordLandedRange(piece.begin, view + (piece.begin - begin), std::span<const std::byte>(mirror.data() + (piece.begin - begin), static_cast<std::size_t>(piece.end - piece.begin)), pieceSerial, generation);
    }
    retirement.unlock();
    if (changed != 0) Downgrades::WatchTouch("an opened page landing", begin, span);
    if (!written.Any(page, PageBytes)) {
        preImages.erase(found);
        activePreImages.store(preImages.size(), std::memory_order_release);
    }
    diffLandedBytes.fetch_add(changed, std::memory_order_relaxed);
    if (span < PageBytes) {
        smallReads.fetch_add(1, std::memory_order_relaxed);
        smallReadBytes.fetch_add(span, std::memory_order_relaxed);
    }
    if (changed != 0) Events::Shared().NoteCpu(begin, span, "landed pieces");
    const auto uploads = !diffUploads.empty() ? withoutUnlandedWrites(std::move(diffUploads)) : std::vector<DirtyRange>{};
    lock.unlock();
    for (const auto& upload : uploads) current.Upload(upload.address, upload.size);
    return changed;
}

std::uint64_t MemoryCore::landOpenPieces(std::uint64_t page, std::uint64_t completed, std::uint64_t begin, std::uint64_t end, bool notesWriteBack) {
    auto* current = host.load(std::memory_order_acquire);
    if (current == nullptr) return 0;
    begin = std::max(begin, page);
    end = std::min(end, page + PageBytes);
    if (begin >= end) return 0;
    const auto span = end - begin;
    std::vector<std::byte> mirror(static_cast<std::size_t>(span));
    auto mapping = current->CurrentMapping();
    auto snapshot = written.Capture(completed);
    bool staged = false;
    std::uint64_t landedSerial = completed;
    {
        MemoryCoreHold lock(mutex);
        const auto found = preImages.find(page);
        if (found == preImages.end()) return 0;
        if (!written.Any(page, PageBytes)) {
            preImages.erase(found);
            activePreImages.store(preImages.size(), std::memory_order_release);
            return 0;
        }
        const auto pieces = written.In(begin, span);
        if (std::ranges::none_of(pieces, [&](const WrittenRange& piece) { return piece.serial <= completed; })) return 0;
        if (const auto* bytes = stagedPage(page, completed); bytes != nullptr) {
            auto& back = writeBacks.at(page);
            snapshot = back.snapshot;
            mapping = back.mapping;
            landedSerial = back.serial;
            back.serial = 0;
            std::memcpy(mirror.data(), bytes + (begin - page), mirror.size());
            staged = true;
            writeBackLanded.fetch_add(1, std::memory_order_relaxed);
        } else if (notesWriteBack) {
            noteWriteBack(page);
        }
    }
    if (!staged && !timedReadMirror(*current, begin, mirror)) return 0;
    return applyLandOpenPieces(*current, page, begin, end, mirror, snapshot, mapping, staged, landedSerial);
}

std::uint64_t MemoryCore::landOpenBatch(MemoryHost& current, std::span<const OpenCandidate> candidates, std::uint64_t completed, bool notesWriteBack, std::uint64_t& pendingBytes) {
    if (candidates.empty()) return 0;
    if (candidates.size() == 1u) {
        const auto& c = candidates.front();
        const auto landed = landOpenPieces(c.page, completed, c.begin, c.end, notesWriteBack);
        if (landed == 0 && written.Pending(c.begin, c.end - c.begin) > completed) pendingBytes += c.end - c.begin;
        return landed;
    }
    struct PreparedOpen {
        std::uint64_t page = 0;
        std::uint64_t begin = 0;
        std::uint64_t end = 0;
        std::vector<std::byte> mirror;
        GpuWritten::Snapshot snapshot{};
        MemoryHost::Mapping mapping{};
        std::uint64_t landedSerial = 0;
        std::size_t readOffset = 0;
        bool staged = false;
        bool needsRead = false;
        bool ready = false;
    };
    const auto baseMapping = current.CurrentMapping();
    const auto baseSnapshot = written.Capture(completed);
    std::vector<PreparedOpen> prepared;
    prepared.reserve(candidates.size());
    {
        MemoryCoreHold lock(mutex);
        for (const auto& raw : candidates) {
            const auto begin = std::max(raw.begin, raw.page);
            const auto end = std::min(raw.end, raw.page + PageBytes);
            if (begin >= end) continue;
            const auto found = preImages.find(raw.page);
            if (found == preImages.end()) continue;
            if (!written.Any(raw.page, PageBytes)) {
                preImages.erase(found);
                activePreImages.store(preImages.size(), std::memory_order_release);
                continue;
            }
            const auto span = end - begin;
            const auto pieces = written.In(begin, span);
            if (std::ranges::none_of(pieces, [&](const WrittenRange& piece) { return piece.serial <= completed; })) {
                if (written.Pending(begin, span) > completed) pendingBytes += span;
                continue;
            }
            PreparedOpen item;
            item.page = raw.page;
            item.begin = begin;
            item.end = end;
            if (const auto* bytes = stagedPage(raw.page, completed); bytes != nullptr) {
                auto& back = writeBacks.at(raw.page);
                item.snapshot = back.snapshot;
                item.mapping = back.mapping;
                item.landedSerial = back.serial;
                back.serial = 0;
                item.mirror.assign(bytes + (begin - raw.page), bytes + (end - raw.page));
                item.staged = true;
                item.ready = true;
                writeBackLanded.fetch_add(1, std::memory_order_relaxed);
            } else {
                if (notesWriteBack) noteWriteBack(raw.page);
                item.snapshot = baseSnapshot;
                item.mapping = baseMapping;
                item.landedSerial = completed;
                item.needsRead = true;
            }
            prepared.push_back(std::move(item));
        }
    }
    if (prepared.empty()) return 0;
    std::vector<DirtyRange> readRanges;
    std::size_t totalRead = 0;
    for (auto& item : prepared) {
        if (!item.needsRead) continue;
        item.readOffset = totalRead;
        const auto span = item.end - item.begin;
        if (!readRanges.empty() && readRanges.back().address + readRanges.back().size == item.begin) {
            readRanges.back().size += span;
        } else {
            readRanges.push_back({item.begin, span});
        }
        totalRead += static_cast<std::size_t>(span);
    }
    std::vector<std::byte> readBuf;
    if (!readRanges.empty()) {
        readBuf.resize(totalRead);
        if (timedReadMirrorRanges(current, readRanges, readBuf)) {
            for (auto& item : prepared) {
                if (item.needsRead) item.ready = true;
            }
        } else {
            for (auto& item : prepared) {
                if (!item.needsRead) continue;
                item.mirror.resize(static_cast<std::size_t>(item.end - item.begin));
                if (timedReadMirror(current, item.begin, item.mirror)) {
                    item.needsRead = false;
                    item.ready = true;
                }
            }
        }
    }
    std::uint64_t totalChanged = 0;
    for (const auto& item : prepared) {
        if (!item.ready) continue;
        const auto span = static_cast<std::size_t>(item.end - item.begin);
        const auto mirrorSpan = item.needsRead
            ? std::span<const std::byte>(readBuf.data() + item.readOffset, span)
            : std::span<const std::byte>(item.mirror.data(), item.mirror.size());
        const auto landed = applyLandOpenPieces(current, item.page, item.begin, item.end, mirrorSpan, item.snapshot, item.mapping, item.staged, item.landedSerial);
        if (landed == 0 && written.Pending(item.begin, item.end - item.begin) > completed) pendingBytes += item.end - item.begin;
        totalChanged += landed;
    }
    return totalChanged;
}

void MemoryCore::noteHot(std::uint64_t page) {
    for (auto& entry : hot) {
        if (entry.page != page) continue;
        entry.life = HotLifetime;
        return;
    }
    if (hot.size() < HotPages) {
        hot.push_back({page, HotLifetime});
        hotCount.store(hot.size(), std::memory_order_release);
        return;
    }
    *std::ranges::min_element(hot, {}, &Hot::life) = {page, HotLifetime};
}

namespace {

#ifdef _WIN32
std::atomic<DWORD> coreMutexTlsSlot{TLS_OUT_OF_INDEXES};

DWORD ensureCoreMutexTlsSlot() noexcept {
    const DWORD existing = coreMutexTlsSlot.load(std::memory_order_acquire);
    if (existing != TLS_OUT_OF_INDEXES) return existing;
    const DWORD allocated = TlsAlloc();
    if (allocated == TLS_OUT_OF_INDEXES) return TLS_OUT_OF_INDEXES;
    DWORD expected = TLS_OUT_OF_INDEXES;
    if (coreMutexTlsSlot.compare_exchange_strong(expected, allocated, std::memory_order_acq_rel, std::memory_order_acquire)) return allocated;
    TlsFree(allocated);
    return expected;
}

std::uint32_t coreMutexDepthGet() noexcept {
    const DWORD slot = coreMutexTlsSlot.load(std::memory_order_acquire);
    if (slot == TLS_OUT_OF_INDEXES) return 0u;
    const DWORD lastError = GetLastError();
    const auto depth = static_cast<std::uint32_t>(reinterpret_cast<std::uintptr_t>(TlsGetValue(slot)));
    SetLastError(lastError);
    return depth;
}

void coreMutexDepthSet(std::uint32_t depth) noexcept {
    const DWORD slot = ensureCoreMutexTlsSlot();
    if (slot == TLS_OUT_OF_INDEXES) return;
    const DWORD lastError = GetLastError();
    TlsSetValue(slot, reinterpret_cast<LPVOID>(static_cast<std::uintptr_t>(depth)));
    SetLastError(lastError);
}
#else
thread_local std::uint32_t coreMutexDepth = 0;
#endif

}

void CoreMutex::lock() {
#ifdef _WIN32
    static_assert(sizeof(SRWLOCK) == sizeof(void*));
    AcquireSRWLockExclusive(reinterpret_cast<PSRWLOCK>(&native));
    std::atomic_signal_fence(std::memory_order_seq_cst);
    coreMutexDepthSet(coreMutexDepthGet() + 1u);
    std::atomic_signal_fence(std::memory_order_seq_cst);
#else
    native.lock();
    std::atomic_signal_fence(std::memory_order_seq_cst);
    ++coreMutexDepth;
    std::atomic_signal_fence(std::memory_order_seq_cst);
#endif
}

bool CoreMutex::try_lock() {
#ifdef _WIN32
    const bool acquired = TryAcquireSRWLockExclusive(reinterpret_cast<PSRWLOCK>(&native)) != 0;
    if (acquired) {
        std::atomic_signal_fence(std::memory_order_seq_cst);
        coreMutexDepthSet(coreMutexDepthGet() + 1u);
        std::atomic_signal_fence(std::memory_order_seq_cst);
    }
    return acquired;
#else
    const bool acquired = native.try_lock();
    if (acquired) {
        std::atomic_signal_fence(std::memory_order_seq_cst);
        ++coreMutexDepth;
        std::atomic_signal_fence(std::memory_order_seq_cst);
    }
    return acquired;
#endif
}

void CoreMutex::unlock() {
#ifdef _WIN32
    std::atomic_signal_fence(std::memory_order_seq_cst);
    if (const auto depth = coreMutexDepthGet(); depth != 0u) coreMutexDepthSet(depth - 1u);
    std::atomic_signal_fence(std::memory_order_seq_cst);
    ReleaseSRWLockExclusive(reinterpret_cast<PSRWLOCK>(&native));
#else
    std::atomic_signal_fence(std::memory_order_seq_cst);
    if (coreMutexDepth != 0u) --coreMutexDepth;
    std::atomic_signal_fence(std::memory_order_seq_cst);
    native.unlock();
#endif
}

bool CoreMutex::HeldByThisThread() noexcept {
#ifdef _WIN32
    return coreMutexDepthGet() != 0u;
#else
    return coreMutexDepth != 0u;
#endif
}

MemoryCoreHold::MemoryCoreHold(CoreMutex& held, std::source_location site) : mutex(held), line(site.line() % 4096u + (std::string_view(site.file_name()).find("Owned") != std::string_view::npos ? 4096u : 0u)) {
    mutex.lock();
    if (timesHolds()) started = holdNow();
}

MemoryCoreHold::~MemoryCoreHold() {
    if (started != 0) {
        const auto held = static_cast<std::uint64_t>(holdNow() - started);
        auto& site = holdSites()[line];
        site.holds.fetch_add(1, std::memory_order_relaxed);
        site.nanoseconds.fetch_add(held, std::memory_order_relaxed);
        auto longest = site.longest.load(std::memory_order_relaxed);
        while (held > longest && !site.longest.compare_exchange_weak(longest, held, std::memory_order_relaxed)) {
        }
    }
    mutex.unlock();
}

MemoryCoreTimedMutex::MemoryCoreTimedMutex(CoreMutex& held, std::source_location site) : mutex(held), line(site.line() % 4096u + (std::string_view(site.file_name()).find("Owned") != std::string_view::npos ? 4096u : 0u)) {
}

void MemoryCoreTimedMutex::lock() {
    mutex.lock();
    started = timesHolds() ? holdNow() : 0;
}

bool MemoryCoreTimedMutex::try_lock() {
    if (!mutex.try_lock()) return false;
    started = timesHolds() ? holdNow() : 0;
    return true;
}

void MemoryCoreTimedMutex::unlock() {
    if (started != 0) {
        const auto held = static_cast<std::uint64_t>(holdNow() - started);
        auto& site = holdSites()[line];
        site.holds.fetch_add(1, std::memory_order_relaxed);
        site.nanoseconds.fetch_add(held, std::memory_order_relaxed);
        auto longest = site.longest.load(std::memory_order_relaxed);
        while (held > longest && !site.longest.compare_exchange_weak(longest, held, std::memory_order_relaxed)) {
        }
        started = 0;
    }
    mutex.unlock();
}

std::string MemoryCoreHold::Report() {
    auto& sites = holdSites();
    std::vector<std::pair<std::uint64_t, std::uint32_t>> order;
    for (std::uint32_t index = 0; index < sites.size(); ++index) {
        const auto total = sites[index].nanoseconds.exchange(0, std::memory_order_relaxed);
        if (total != 0) order.push_back({total, index});
    }
    std::ranges::sort(order, std::greater{});
    std::string text;
    for (std::size_t index = 0; index < std::min<std::size_t>(order.size(), 8u); ++index) {
        auto& site = sites[order[index].second];
        char part[160];
        std::snprintf(part, sizeof(part), "; %s:%u held %.1f ms over %llu holds, longest %.0f us", order[index].second >= 4096u ? "Owned" : "Core", order[index].second % 4096u, static_cast<double>(order[index].first) / 1e6, static_cast<unsigned long long>(site.holds.exchange(0, std::memory_order_relaxed)), static_cast<double>(site.longest.exchange(0, std::memory_order_relaxed)) / 1e3);
        text += part;
    }
    return text;
}

void MemoryCore::unlinkWriteBackLru(std::uint32_t slot) noexcept {
    auto& node = writeBackLru[slot];
    if (node.prev != NoWriteBackSlot) writeBackLru[node.prev].next = node.next;
    else if (writeBackHead == slot) writeBackHead = node.next;
    if (node.next != NoWriteBackSlot) writeBackLru[node.next].prev = node.prev;
    else if (writeBackTail == slot) writeBackTail = node.prev;
    node.prev = NoWriteBackSlot;
    node.next = NoWriteBackSlot;
    node.page = 0u;
}

void MemoryCore::pushFrontWriteBackLru(std::uint32_t slot, std::uint64_t page) noexcept {
    auto& node = writeBackLru[slot];
    node.page = page;
    node.prev = NoWriteBackSlot;
    node.next = writeBackHead;
    if (writeBackHead != NoWriteBackSlot) writeBackLru[writeBackHead].prev = slot;
    else writeBackTail = slot;
    writeBackHead = slot;
}

void MemoryCore::touchWriteBackLru(std::uint32_t slot) noexcept {
    if (writeBackHead == slot) return;
    const auto page = writeBackLru[slot].page;
    unlinkWriteBackLru(slot);
    pushFrontWriteBackLru(slot, page);
}

void MemoryCore::SetWriteBackStaging(const std::byte* bytes, std::function<void()> invalidate) {
    MemoryCoreHold lock(mutex);
    writeBackBytes = bytes;
    writeBackInvalidate = std::move(invalidate);
    writeBacks.clear();
    writeBackLru.fill({});
    writeBackHead = NoWriteBackSlot;
    writeBackTail = NoWriteBackSlot;
    writeBackCount.store(0u, std::memory_order_release);
    freeWriteBackSlots.clear();
    freeWriteBackSlots.reserve(WriteBackSlots);
    for (std::uint32_t slot = WriteBackSlots; slot != 0; --slot) freeWriteBackSlots.push_back(slot - 1);
}

void MemoryCore::noteWriteBack(std::uint64_t page) {
    if (writeBackBytes == nullptr) return;
    if (const auto found = writeBacks.find(page); found != writeBacks.end()) {
        found->second.life = WriteBackLifetime;
        touchWriteBackLru(found->second.slot);
        return;
    }
    std::uint32_t slot = NoWriteBackSlot;
    if (!freeWriteBackSlots.empty()) {
        slot = freeWriteBackSlots.back();
        freeWriteBackSlots.pop_back();
    } else {
        auto* currentHost = host.load(std::memory_order_acquire);
        const auto completedSerial = currentHost != nullptr ? currentHost->Completed() : ~std::uint64_t{0};
        std::uint32_t cursor = writeBackTail;
        for (std::uint32_t steps = 0; cursor != NoWriteBackSlot && steps < 64u; ++steps) {
            const auto prevSlot = writeBackLru[cursor].prev;
            const auto victimPage = writeBackLru[cursor].page;
            const auto victim = writeBacks.find(victimPage);
            if (victim != writeBacks.end() && (victim->second.serial == 0u || victim->second.serial <= completedSerial)) {
                slot = cursor;
                unlinkWriteBackLru(cursor);
                writeBacks.erase(victim);
                break;
            }
            cursor = prevSlot;
        }
        if (slot == NoWriteBackSlot) return;
    }
    writeBacks.emplace(page, WriteBack{slot, WriteBackLifetime, 0});
    pushFrontWriteBackLru(slot, page);
    writeBackCount.store(writeBacks.size(), std::memory_order_release);
}

std::vector<MemoryCore::WriteBackCopy> MemoryCore::TakeWriteBacks(std::uint64_t serial) {
    std::vector<WriteBackCopy> copies;
    if (writeBackCount.load(std::memory_order_acquire) == 0u || lastGpuWriteSerial.load(std::memory_order_acquire) < serial) return copies;
    MemoryCoreHold lock(mutex);
    auto* currentHost = host.load(std::memory_order_acquire);
    const auto completedSerial = currentHost != nullptr ? currentHost->Completed() : ~std::uint64_t{0};
    const auto currentMapping = currentHost != nullptr ? currentHost->CurrentMapping() : MemoryHost::Mapping{};
    for (auto entry = writeBacks.begin(); entry != writeBacks.end();) {
        auto& back = entry->second;
        if (back.life == 0) {
            if (back.serial != 0u && back.serial > completedSerial) {
                ++entry;
                continue;
            }
            unlinkWriteBackLru(back.slot);
            freeWriteBackSlots.push_back(back.slot);
            entry = writeBacks.erase(entry);
            continue;
        }
        --back.life;
        if (written.Any(entry->first, PageBytes) && written.Pending(entry->first, PageBytes) == serial) {
            if (currentHost == nullptr) {
                back.serial = 0;
                ++entry;
                continue;
            }
            const bool sameMapping = back.source == currentHost && back.mapping == currentMapping && back.view != nullptr;
            if (!sameMapping) {
                back.source = currentHost;
                back.mapping = currentMapping;
                back.view = currentHost->View(entry->first, PageBytes);
            }
            if (back.view == nullptr) {
                back.serial = 0;
                ++entry;
                continue;
            }
            back.serial = serial;
            back.snapshot = written.Capture(serial);
            copies.push_back({entry->first, back.slot});
        }
        ++entry;
    }
    writeBackCount.store(writeBacks.size(), std::memory_order_release);
    writeBackCopies.fetch_add(copies.size(), std::memory_order_relaxed);
    return copies;
}

MemoryCore::WriteBackTally MemoryCore::WriteBackCounts() {
    WriteBackTally tally;
    tally.copied = writeBackCopies.load(std::memory_order_relaxed);
    tally.landed = writeBackLanded.load(std::memory_order_relaxed);
    for (std::size_t index = 0; index < tally.missed.size(); ++index) tally.missed[index] = writeBackMisses[index].load(std::memory_order_relaxed);
    MemoryCoreHold lock(mutex);
    tally.slotsUsed = writeBacks.size();
    return tally;
}

void MemoryCore::DropWriteBack(std::uint64_t page, std::uint64_t serial) {
    MemoryCoreHold lock(mutex);
    if (const auto found = writeBacks.find(page); found != writeBacks.end() && found->second.serial == serial) found->second.serial = 0;
}

void MemoryCore::LandStagedPages(std::span<const std::uint64_t> stagedPages, std::uint64_t serial) {
    if (stagedPages.empty()) return;
    auto* current = host.load(std::memory_order_acquire);
    if (current == nullptr) return;
    const auto completed = current->Completed();
    if (completed < serial) return;
    std::vector<std::byte*> views(stagedPages.size(), nullptr);
    for (std::size_t index = 0; index < stagedPages.size(); ++index) {
        if (pages.StateOf(stagedPages[index]) == PageState::GpuOwned) views[index] = current->PatientView(stagedPages[index], PageBytes);
    }
    std::vector<ProtectionChange> stagedChanges;
    MemoryCoreHold lock(mutex);
    for (std::size_t index = 0; index < stagedPages.size(); ++index) {
        const auto page = stagedPages[index];
        if (pages.StateOf(page) != PageState::GpuOwned) continue;
        static_cast<void>(landStaged(page, completed, *current, false, false, {}, views[index], &stagedChanges));
    }
    applyStagedReclaimChanges(stagedChanges);
}

const std::byte* MemoryCore::stagedPage(std::uint64_t page, std::uint64_t completed) {
    const auto found = writeBacks.find(page);
    if (found == writeBacks.end()) {
        if (writeBackBytes != nullptr) writeBackMisses[0].fetch_add(1, std::memory_order_relaxed);
        return nullptr;
    }
    auto& back = found->second;
    if (back.source == nullptr || back.source != host.load(std::memory_order_acquire) || back.source->CurrentMapping() != back.mapping) return nullptr;
    const auto landsNewer = [&] {
        if (written.Pending(page, PageBytes) <= back.serial) return false;
        const auto pieces = written.In(page, PageBytes);
        return std::ranges::any_of(pieces, [&](const WrittenRange& piece) { return piece.serial > back.serial && piece.serial <= completed; });
    };
    const auto missed = back.serial == 0 ? 1 : back.serial > completed ? 2 : landsNewer() ? 3 : 0;
    if (missed != 0) {
        writeBackMisses[missed].fetch_add(1, std::memory_order_relaxed);
        return nullptr;
    }
    back.life = WriteBackLifetime;
    touchWriteBackLru(back.slot);
    if (writeBackInvalidate) writeBackInvalidate();
    if (back.source != host.load(std::memory_order_acquire) || back.source->View(page, PageBytes) != back.view || back.source->CurrentMapping() != back.mapping) {
        back.serial = 0;
        return nullptr;
    }
    return writeBackBytes + static_cast<std::size_t>(back.slot) * PageBytes;
}

void MemoryCore::applyStagedReclaimChanges(std::vector<ProtectionChange>& changes) {
    if (changes.empty()) return;
    std::erase_if(changes, [&](const ProtectionChange& change) {
        return change.protection == Protection::ReadOnly && change.size == PageBytes && pages.StateOf(change.address) != PageState::CpuClean;
    });
    if (changes.empty()) return;
    const auto protectStarted = timesHolds() ? holdNow() : 0;
    tryPromoteToWatch(changes);
    protector.Apply(changes);
    reopenRacedDirty(changes);
    if (protectStarted != 0) ThreadFlushCosts().protect += static_cast<std::uint64_t>(holdNow() - protectStarted);
}

bool MemoryCore::landStaged(std::uint64_t page, std::uint64_t completed, MemoryHost& current, bool write, bool fromFault, std::span<const std::uint16_t> faultOffsets, std::byte* preResolvedView, std::vector<ProtectionChange>* deferredChanges) {
    if (written.Pending(page, PageBytes) > completed) return false;
    const auto* staged = stagedPage(page, completed);
    if (staged == nullptr) return false;
    auto& back = writeBacks.at(page);
    if (back.source != &current || (preResolvedView != nullptr && preResolvedView != back.view)) {
        back.serial = 0;
        return false;
    }
    auto* view = back.view;
    const auto stagedSerial = back.serial;
    const auto generation = GuestAllocations::GuestAllocationsGeneration_nid_postfix();
    Downgrades::WatchTouch("a GPU-owned page landing from its write-back", page, PageBytes);
    auto retirement = written.TakeForRead(page, PageBytes, back.snapshot);
    if (!retirement) return false;
    static const bool unchangedOpenOn = std::getenv("APS5_RECODE_NO_UNCHANGED_OPEN") == nullptr;
    const bool unchanged = std::memcmp(view, staged, PageBytes) == 0;
    if (!unchanged) {
        DwordMask faultMask{};
        const bool dwordsUnchanged = fromFault && !write && unchangedOpenOn && subpageUnchangedOpen() && collectUnchangedFaultDwords(view, staged, faultOffsets, faultMask);
        if (!fromFault && subpageUnchangedOpen()) {
            if (const auto watched = watchedUnchangedDwords.find(page); watched != watchedUnchangedDwords.end() && watchedDwordsChanged(view, staged, watched->second)) {
                if (pages.ClearUnchangedOpen(page, PageBytes)) unchangedOpenRevocations.fetch_add(1, std::memory_order_relaxed);
                watchedUnchangedDwords.erase(watched);
            }
        }
        landWholePageThrough(page, view, staged, stagedSerial, generation);
        if (dwordsUnchanged) {
            unchangedFaults.fetch_add(1, std::memory_order_relaxed);
            auto& streak = unchangedFaultStreak[page];
            ++streak;
            if (streak >= 2u) {
                pages.MarkUnchangedOpen(page);
                orDwordMask(watchedUnchangedDwords[page], faultMask);
                unchangedFaultStreak.erase(page);
                unchangedOpenPromotions.fetch_add(1, std::memory_order_relaxed);
            }
        } else if (fromFault) {
            unchangedFaultStreak.erase(page);
            watchedUnchangedDwords.erase(page);
        }
    } else {
        recordLandedPage(page, view, staged, stagedSerial, generation);
        if (fromFault) {
            unchangedFaults.fetch_add(1, std::memory_order_relaxed);
            if (!write && unchangedOpenOn) {
                auto& streak = unchangedFaultStreak[page];
                ++streak;
                if (streak >= 2u) {
                    pages.MarkUnchangedOpen(page);
                    if (subpageUnchangedOpen()) {
                        DwordMask faultMask{};
                        if (collectUnchangedFaultDwords(view, staged, faultOffsets, faultMask)) orDwordMask(watchedUnchangedDwords[page], faultMask);
                    }
                    unchangedFaultStreak.erase(page);
                    unchangedOpenPromotions.fetch_add(1, std::memory_order_relaxed);
                }
            }
        }
    }
    if (write) {
        if (sharedPages.contains(page)) sharedPreImages[page].assign(view, view + PageBytes);
    } else {
        sharedPreImages.erase(page);
    }
    const auto protectStarted = timesHolds() ? holdNow() : 0;
    if (write) {
        consumeEpoch.fetch_add(1, std::memory_order_release);
        writeFaultEpoch.fetch_add(1, std::memory_order_release);
    }
    auto changes = pages.Reclaim(page, PageBytes, write);
    retirement.unlock();
    if (!write && deferredChanges != nullptr) {
        deferredChanges->insert(deferredChanges->end(), changes.begin(), changes.end());
    } else {
        if (!write) tryPromoteToWatch(changes);
        protector.Apply(changes);
        if (!write) reopenRacedDirty(changes);
    }
    if (write) {
        consumeEpoch.fetch_add(1, std::memory_order_release);
        writeFaultEpoch.fetch_add(1, std::memory_order_release);
    }
    if (protectStarted != 0) ThreadFlushCosts().protect += static_cast<std::uint64_t>(holdNow() - protectStarted);
    ownedLandedBytes.fetch_add(PageBytes, std::memory_order_relaxed);
    writeBackLanded.fetch_add(1, std::memory_order_relaxed);
    return true;
}

namespace {

std::uint64_t ownedReadAround() {
    static const std::uint64_t pages = std::getenv("APS5_RECODE_NO_OWNED_READ_AROUND") != nullptr ? MemoryCore::ReadAheadPages : MemoryCore::ReadAroundPages;
    return pages;
}

}

bool MemoryCore::resolvePage(std::uint64_t page, bool write, std::span<const std::uint16_t> faultOffsets) {
    const auto handedBack = [](PageState state) { return state == PageState::CpuClean || state == PageState::CpuDirty; };
    const char* why = "writer changed";
    for (int attempt = 0; attempt < ResolveAttempts; ++attempt) {
        auto* current = host.load(std::memory_order_acquire);
        if (current == nullptr) {
            why = "mirror host unavailable";
            break;
        }
        auto mapping = current->CurrentMapping();
        const auto initialGeneration = mapping.first;
        const auto mapped = [&] {
            if (current != host.load(std::memory_order_acquire)) return false;
            const auto now = current->CurrentMapping();
            if (now == mapping) return true;
            if (attempt == 0 || now.second != mapping.second) return false;
            if (!GuestAllocations::GuestAllocationsMappingUnchanged_nid_no_patch(page, PageBytes, mapping.first, now.first)) return false;
            mapping = now;
            return current == host.load(std::memory_order_acquire) && current->CurrentMapping() == mapping;
        };
        auto* pageView = current->FaultView(page, PageBytes);
        std::uint64_t count = 1;
        std::uint64_t first = page;
        std::uint64_t serial;
        {
            MemoryCoreHold lock(mutex);
            const auto state = pages.StateOf(page);
            if (state != PageState::GpuOwned) return handedBack(state);
            if (!mapped() || pageView == nullptr) {
                why = pageView == nullptr ? "view unavailable" : "mapping changed";
                continue;
            }
            if (landStaged(page, current->Completed(), *current, write, true, faultOffsets, pageView)) {
                noteHot(page);
                return true;
            }
            noteWriteBack(page);
            const auto limit = attempt == 0 ? ownedReadAround() : 1u;
            while (count < limit && pages.StateOf(page + count * PageBytes) == PageState::GpuOwned) ++count;
            while (limit > ReadAheadPages && count < limit && first >= PageBytes && pages.StateOf(first - PageBytes) == PageState::GpuOwned) {
                first -= PageBytes;
                ++count;
            }
            serial = written.Pending(page, PageBytes);
        }
        if (serial > current->Completed()) {
            if (current->Bypass()) {
                why = "writer pending under driver lock";
                break;
            }
            const auto waitStarted = std::chrono::steady_clock::now();
            const bool waited = current->WaitFor(serial);
            resolveWaits.fetch_add(1, std::memory_order_relaxed);
            resolveWaitNanoseconds.fetch_add(static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - waitStarted).count()), std::memory_order_relaxed);
            if (!waited && current->Completed() < serial) {
                why = "writer wait failed";
                break;
            }
            if (!mapped() || current->FaultView(page, PageBytes) != pageView) {
                why = "mapping changed during wait";
                continue;
            }
            MemoryCoreHold lock(mutex);
            const auto state = pages.StateOf(page);
            if (state != PageState::GpuOwned) return handedBack(state);
            if (!mapped()) {
                why = "mapping changed after wait";
                continue;
            }
            if (landStaged(page, current->Completed(), *current, write, true, faultOffsets, pageView)) {
                noteHot(page);
                return true;
            }
        }
        const auto snapshot = written.Capture(current->Completed());
        if (written.Pending(page, PageBytes) > snapshot.completed) {
            why = "new writer pending";
            continue;
        }
        std::vector<std::byte> mirror(static_cast<std::size_t>(count * PageBytes));
        const auto readStarted = std::chrono::steady_clock::now();
        const bool read = current->ReadFaultMirror(first, mirror);
        const auto elapsed = static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - readStarted).count());
        ThreadReadBackNanoseconds() += elapsed;
        resolveReadNanoseconds.fetch_add(elapsed, std::memory_order_relaxed);
        resolveReadPages.fetch_add(count, std::memory_order_relaxed);
        if (!read) {
            why = "mirror read failed";
            continue;
        }
        std::vector<std::byte*> views(static_cast<std::size_t>(count), nullptr);
        for (std::uint64_t index = 0; index < count && mapped(); ++index) {
            const auto at = first + index * PageBytes;
            views[static_cast<std::size_t>(index)] = at == page ? current->FaultView(at, PageBytes) : current->View(at, PageBytes);
        }
        MemoryCoreHold lock(mutex);
        const auto state = pages.StateOf(page);
        if (state != PageState::GpuOwned) return handedBack(state);
        if (!mapped() || views[static_cast<std::size_t>((page - first) / PageBytes)] != pageView) {
            why = "view or mapping changed during copy";
            continue;
        }
        std::vector<ProtectionChange> changes;
        bool reclaimedWrite = false;
        const auto generation = GuestAllocations::GuestAllocationsGeneration_nid_postfix();
        for (std::uint64_t index = 0; index < count; ++index) {
            const auto at = first + index * PageBytes;
            auto* view = views[static_cast<std::size_t>(index)];
            if (!view || pages.StateOf(at) != PageState::GpuOwned || !mapped()) continue;
            Downgrades::WatchTouch("a GPU-owned page landing on a fault", at, PageBytes);
            auto retirement = written.TakeForRead(at, PageBytes, snapshot);
            if (!retirement) continue;
            static const bool unchangedOpenOn = std::getenv("APS5_RECODE_NO_UNCHANGED_OPEN") == nullptr;
            const auto* mirrorPage = mirror.data() + index * PageBytes;
            const bool unchanged = std::memcmp(view, mirrorPage, PageBytes) == 0;
            if (!unchanged) {
                DwordMask faultMask{};
                const bool dwordsUnchanged = at == page && !write && unchangedOpenOn && subpageUnchangedOpen() && collectUnchangedFaultDwords(view, mirrorPage, faultOffsets, faultMask);
                landWholePageThrough(at, view, mirrorPage, snapshot.completed, generation);
                if (dwordsUnchanged) {
                    unchangedFaults.fetch_add(1, std::memory_order_relaxed);
                    auto& streak = unchangedFaultStreak[at];
                    ++streak;
                    if (streak >= 2u) {
                        pages.MarkUnchangedOpen(at);
                        orDwordMask(watchedUnchangedDwords[at], faultMask);
                        unchangedFaultStreak.erase(at);
                        unchangedOpenPromotions.fetch_add(1, std::memory_order_relaxed);
                    }
                } else if (at == page) {
                    unchangedFaultStreak.erase(at);
                    watchedUnchangedDwords.erase(at);
                }
            } else {
                recordLandedPage(at, view, mirrorPage, snapshot.completed, generation);
                unchangedFaults.fetch_add(1, std::memory_order_relaxed);
                if (at == page && !write && unchangedOpenOn) {
                    auto& streak = unchangedFaultStreak[at];
                    ++streak;
                    if (streak >= 2u) {
                        pages.MarkUnchangedOpen(at);
                        if (subpageUnchangedOpen()) {
                            DwordMask faultMask{};
                            if (collectUnchangedFaultDwords(view, mirrorPage, faultOffsets, faultMask)) orDwordMask(watchedUnchangedDwords[at], faultMask);
                        }
                        unchangedFaultStreak.erase(at);
                        unchangedOpenPromotions.fetch_add(1, std::memory_order_relaxed);
                    }
                }
            }
            if (at == page && write) {
                if (sharedPages.contains(at)) sharedPreImages[at].assign(view, view + PageBytes);
                reclaimedWrite = true;
                consumeEpoch.fetch_add(1, std::memory_order_release);
                writeFaultEpoch.fetch_add(1, std::memory_order_release);
            } else {
                sharedPreImages.erase(at);
            }
            const auto reclaimed = pages.Reclaim(at, PageBytes, at == page && write);
            retirement.unlock();
            changes.insert(changes.end(), reclaimed.begin(), reclaimed.end());
            ownedLandedBytes.fetch_add(PageBytes, std::memory_order_relaxed);
            if (at != page) readAheadPages.fetch_add(1, std::memory_order_relaxed);
        }
        tryPromoteToWatch(changes);
        protector.Apply(changes);
        if (reclaimedWrite) {
            consumeEpoch.fetch_add(1, std::memory_order_release);
            writeFaultEpoch.fetch_add(1, std::memory_order_release);
        }
        if (pages.StateOf(page) != PageState::GpuOwned) {
            if (mapping.first != initialGeneration) {
                static std::atomic<unsigned> reported{0};
                if (reported.fetch_add(1, std::memory_order_relaxed) < 4u) {
                    WriteFaultMessage("[recode-owned-fault] resolved %s after verifying %llu unrelated mapping changes\n",
                                      write ? "write" : "read", static_cast<unsigned long long>(mapping.first - initialGeneration));
                }
            }
            noteHot(page);
            return true;
        }
        why = "writer or mapping changed";
    }
    std::uint64_t pending;
    {
        MemoryCoreHold lock(mutex);
        const auto state = pages.StateOf(page);
        if (state != PageState::GpuOwned) return handedBack(state);
        pending = written.Pending(page, PageBytes);
    }
    WriteFaultMessage("[recode-owned-fault] declined %s at 0x%llx after %s, retained writer %llu\n",
                      write ? "write" : "read", static_cast<unsigned long long>(page), why, static_cast<unsigned long long>(pending));
    return false;
}

bool MemoryCore::resolveOwnedFault(std::uint64_t address, bool write, bool trackSubpage) {
    const auto page = pageOf(address);
    const auto faultOffset = static_cast<std::uint16_t>(address & (PageBytes - 1u));
    auto* current = host.load(std::memory_order_acquire);
    if (current == nullptr) return false;
    if (static const bool traced = std::getenv("APS5_RECODE_TRACE_OWNED_FAULTS") != nullptr; traced) {
        static std::mutex traceMutex;
        static std::set<std::pair<std::uintptr_t, std::uint64_t>> seenSites;
        const auto site = FaultSites::PendingSite();
        std::lock_guard traceLock(traceMutex);
        if (seenSites.size() < 400u && seenSites.emplace(site, page).second) WriteFaultMessage("[recode-owned-fault] %s at 0x%llx from %s\n", write ? "write" : "read", static_cast<unsigned long long>(address), FaultSites::Describe(site).c_str());
    }
    if (current->ImagePage(page)) (write ? imageWriteFaults : imageFaults).fetch_add(1, std::memory_order_relaxed);
    const std::array<std::uint16_t, 1> singleOffset{faultOffset};
    const auto directOffsets = trackSubpage ? std::span<const std::uint16_t>(singleOffset) : std::span<const std::uint16_t>{};
    const bool opens = opensOwnedReads;
    if (opens || current->Bypass() || std::this_thread::get_id() == resolverThread) {
        if (!opens && std::this_thread::get_id() != resolverThread && written.Pending(page, PageBytes) <= current->Completed()) {
            bypassLanded.fetch_add(1, std::memory_order_relaxed);
            return resolvePage(page, write, directOffsets);
        }
        auto* bypassView = current->PatientView(page, PageBytes);
        MemoryCoreHold lock(mutex);
        if (pages.StateOf(page) == PageState::GpuOwned) openWithPreImage(page, bypassView);
        faultsBypassed.fetch_add(1, std::memory_order_relaxed);
        return true;
    }
    const bool pendingAtPark = written.Pending(page, PageBytes) > current->Completed();
    static const int direct = [] {
        const char* mode = std::getenv("APS5_RECODE_FAULT_RESOLVE");
        if (mode == nullptr || std::strcmp(mode, "landed") == 0) return 1;
        return std::strcmp(mode, "all") == 0 ? 2 : 0;
    }();
    if (direct == 2 || (direct == 1 && !pendingAtPark)) {
        const auto site = FaultSites::PendingSite();
        const auto started = std::chrono::steady_clock::now();
        const bool opened = resolvePage(page, write, directOffsets);
        if (opened) faultsResolved.fetch_add(1, std::memory_order_relaxed);
        const auto spent = static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - started).count());
        parkNanoseconds.fetch_add(spent, std::memory_order_relaxed);
        ThreadParkedNanoseconds() += spent;
        noteOwnedSite(site, spent, pendingAtPark);
        return opened;
    }
    Parked request{page, write, false, false, faultOffset, trackSubpage};
    std::unique_lock lock(parkMutex);
    if (!resolverStarted || resolverStop) {
        lock.unlock();
        return resolvePage(page, write, directOffsets);
    }
    parked.push_back(&request);
    faultsParked.fetch_add(1, std::memory_order_relaxed);
    parkSignal.notify_all();
    const auto site = FaultSites::PendingSite();
    const auto parkStarted = std::chrono::steady_clock::now();
    for (int waited = 0; !parkSignal.wait_for(lock, std::chrono::seconds(2), [&] { return request.done; }); waited += 2) {
        if (waited == 0) WriteFaultMessage("[recode-park] %s fault on page 0x%llx from %s has waited 2 s for the fault resolver; %zu faults parked\n", write ? "write" : "read", static_cast<unsigned long long>(page), FaultSites::Describe(site).c_str(), parked.size());
    }
    const auto parked = static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - parkStarted).count());
    parkNanoseconds.fetch_add(parked, std::memory_order_relaxed);
    ThreadParkedNanoseconds() += parked;
    noteOwnedSite(site, parked, pendingAtPark);
    return request.opened;
}

void MemoryCore::resolverLoop() {
    AgcDriver::DriverDetail::NameDriverThread("rc owned faults");
    std::unique_lock lock(parkMutex);
    std::vector<Parked*> coalesced;
    for (;;) {
        parkSignal.wait(lock, [&] { return resolverStop || !parked.empty(); });
        if (resolverStop) {
            for (auto* request : parked) {
                request->opened = false;
                request->done = true;
            }
            parked.clear();
            parkSignal.notify_all();
            return;
        }
        std::size_t pick = 0;
        if (parked.size() > 1u) {
            if (auto* current = host.load(std::memory_order_acquire); current != nullptr) {
                const auto completed = current->Completed();
                if (written.Pending(parked[0]->page, PageBytes) > completed) {
                    for (std::size_t i = 1u; i < parked.size(); ++i) {
                        if (written.Pending(parked[i]->page, PageBytes) <= completed) {
                            pick = i;
                            break;
                        }
                    }
                }
            }
        }
        auto* request = parked[pick];
        parked.erase(parked.begin() + static_cast<std::ptrdiff_t>(pick));
        coalesced.clear();
        coalesced.push_back(request);
        std::array<std::uint16_t, 16> offsets{};
        std::size_t offsetCount = 0u;
        bool allTrackSubpage = request->trackSubpage;
        if (request->trackSubpage) offsets[offsetCount++] = request->faultOffset;
        bool anyWrite = request->write;
        for (auto it = parked.begin(); it != parked.end();) {
            if ((*it)->page == request->page) {
                anyWrite = anyWrite || (*it)->write;
                allTrackSubpage = allTrackSubpage && (*it)->trackSubpage;
                if (allTrackSubpage) {
                    const auto off = (*it)->faultOffset;
                    bool seen = false;
                    for (std::size_t k = 0; k < offsetCount; ++k) {
                        if ((offsets[k] & ~std::uint16_t{3}) == (off & ~std::uint16_t{3})) {
                            seen = true;
                            break;
                        }
                    }
                    if (!seen && offsetCount < offsets.size()) offsets[offsetCount++] = off;
                }
                coalesced.push_back(*it);
                it = parked.erase(it);
            } else {
                ++it;
            }
        }
        lock.unlock();
        const bool opened = resolvePage(request->page, anyWrite, allTrackSubpage ? std::span<const std::uint16_t>(offsets.data(), offsetCount) : std::span<const std::uint16_t>{});
        if (opened) faultsResolved.fetch_add(coalesced.size(), std::memory_order_relaxed);
        lock.lock();
        for (auto* item : coalesced) {
            item->opened = opened;
            item->done = true;
        }
        parkSignal.notify_all();
    }
}

bool MemoryCore::GpuWritesPending(std::uint64_t address, std::uint64_t size) const {
    if (size == 0 || !written.Any(address, size)) return false;
    auto* current = host.load(std::memory_order_acquire);
    if (current == nullptr) return false;
    return written.Pending(address, size) > current->Completed();
}

bool MemoryCore::SettleGpuWrites(std::uint64_t address, std::uint64_t size) {
    if (size == 0 || !written.Any(address, size)) return true;
    auto* current = host.load(std::memory_order_acquire);
    if (current == nullptr) return false;
    const auto serial = written.Pending(address, size);
    if (current->Completed() < serial && !current->WaitFor(serial)) {
        settleWaitsFailed.fetch_add(1, std::memory_order_relaxed);
        return false;
    }
    FlushGpuWrites(address, size);
    if (written.Any(address, size)) {
        const auto end = size > std::numeric_limits<std::uint64_t>::max() - address ? std::numeric_limits<std::uint64_t>::max() : address + size;
        const auto firstPage = pageOf(address);
        const auto lastPage = pageOf(end - 1u);
        const auto span = (lastPage - firstPage) <= std::numeric_limits<std::uint64_t>::max() - PageBytes ? (lastPage - firstPage) + PageBytes : std::numeric_limits<std::uint64_t>::max() - firstPage;
        bool cleared = false;
        {
            MemoryCoreHold lock(mutex);
            if (pages.ClearUnchangedOpen(firstPage, span)) {
                cleared = true;
                unchangedOpenRevocations.fetch_add(1, std::memory_order_relaxed);
                for (auto page = firstPage; page <= lastPage; page += PageBytes) {
                    watchedUnchangedDwords.erase(page);
                    if (page > std::numeric_limits<std::uint64_t>::max() - PageBytes) break;
                }
            }
        }
        if (cleared) {
            FlushGpuWrites(address, size);
            if (written.Any(address, size)) {
                const auto snapshot = written.Capture(current->Completed());
                if (written.Pending(address, size) <= snapshot.completed) {
                    std::vector<std::byte> mirror(static_cast<std::size_t>(size));
                    if (timedReadMirror(*current, address, mirror)) {
                        const auto generation = GuestAllocations::GuestAllocationsGeneration_nid_postfix();
                        auto* view = current->PatientView(address, static_cast<std::size_t>(size));
                        MemoryCoreHold lock(mutex);
                        if (view != nullptr) {
                            if (auto retirement = written.TakeForRead(address, size, snapshot)) {
                                landGpuWriteThrough(address, view, mirror, snapshot.completed, generation);
                            }
                        }
                    }
                }
            }
        }
    }
    if (written.Any(address, size)) {
        settleStillPending.fetch_add(1, std::memory_order_relaxed);
        return false;
    }
    return true;
}

bool MemoryCore::TryReadUnwrittenOwned(std::uint64_t address, void* destination, std::size_t size) const {
    if (size == 0u || destination == nullptr || address + size < address) return false;
    auto* current = host.load(std::memory_order_acquire);
    if (current == nullptr) return false;
    if (written.Any(address, size)) return false;
    const auto mappingBefore = current->CurrentMapping();
    const auto landSeqBefore = viewWriteSeq.load(std::memory_order_acquire);
    if (viewWriteActive.load(std::memory_order_acquire) != 0u) return false;
    const auto wfBefore = writeFaultEpoch.load(std::memory_order_acquire);
    const auto end = address + size;
    for (auto page = pageOf(address); page < end; page += PageBytes) {
        const auto state = pages.StateOf(page);
        if (state != PageState::GpuOwned && state != PageState::CpuClean && state != PageState::CpuDirty) return false;
    }
    auto* view = current->View(address, size);
    if (view == nullptr) return false;
    if (!tryCopyGuest(reinterpret_cast<std::uintptr_t>(view), destination, size)) return false;
    std::atomic_thread_fence(std::memory_order_acquire);
    if (host.load(std::memory_order_acquire) != current) return false;
    if (current->CurrentMapping() != mappingBefore) return false;
    if (viewWriteActive.load(std::memory_order_acquire) != 0u || viewWriteSeq.load(std::memory_order_acquire) != landSeqBefore) return false;
    if (writeFaultEpoch.load(std::memory_order_acquire) != wfBefore) return false;
    if (written.Any(address, size)) return false;
    for (auto page = pageOf(address); page < end; page += PageBytes) {
        const auto state = pages.StateOf(page);
        if (state != PageState::GpuOwned && state != PageState::CpuClean && state != PageState::CpuDirty) return false;
    }
    unwrittenOwnedReads.fetch_add(1u, std::memory_order_relaxed);
    return true;
}

bool MemoryCore::PrepareHostRead(std::uint64_t address, std::uint64_t size) {
    if (size == 0 || pages.NoGpuOwnedIn(address, size)) return true;
    if (address + size < address) return false;
    FlushGpuWrites(address, size);
    const auto end = address + size;
    static const bool traceOwned = std::getenv("APS5_RECODE_TRACE_OWNED_FAULTS") != nullptr;
    static std::atomic<std::uint32_t> traceBudget{64u};
    // Not under the core mutex: HandleFault takes it itself and may wait for the writer.
    for (auto page = pageOf(address); page < end; page += PageBytes) {
        if (pages.StateOf(page) == PageState::GpuOwned) {
            const auto faultAddr = std::max(page, address);
            if (traceOwned && traceBudget.load(std::memory_order_relaxed) != 0u) {
                const auto remaining = traceBudget.fetch_sub(1u, std::memory_order_relaxed);
                if (remaining != 0u && remaining <= 64u) {
                    auto* current = host.load(std::memory_order_acquire);
                    const bool img = current != nullptr && current->ImagePage(page);
                    const auto subEnd = std::min(end, page + PageBytes);
                    const bool subWritten = written.Any(faultAddr, subEnd - faultAddr);
                    const bool pageWritten = written.Any(page, PageBytes);
                    WriteFaultMessage("[recode-prepare-read] addr=0x%llx size=%llu page=0x%llx subWritten=%d pageWritten=%d imagePage=%d\n",
                                      static_cast<unsigned long long>(faultAddr), static_cast<unsigned long long>(subEnd - faultAddr),
                                      static_cast<unsigned long long>(page), subWritten ? 1 : 0, pageWritten ? 1 : 0, img ? 1 : 0);
                }
            }
            if (!handleFault(page, false, false)) return false;
        }
    }
    return true;
}

void MemoryCore::FlushGpuWrites(std::uint64_t address, std::uint64_t size) {
    if (size == 0 || !written.Any(address, size) || pages.UnchangedOpenIn(address, size)) return;
    auto* current = host.load(std::memory_order_acquire);
    if (current == nullptr) return;
    flushes.fetch_add(1, std::memory_order_relaxed);
    constexpr std::size_t FlushRunPages = 256;
    static const bool coalesceFlushes = std::getenv("APS5_RECODE_NO_FLUSH_COALESCE") == nullptr;
    const auto end = size > std::numeric_limits<std::uint64_t>::max() - address ? std::numeric_limits<std::uint64_t>::max() : address + size;
    const auto firstPage = pageOf(address);
    const auto lastPage = pageOf(end - 1u);
    const auto span = (lastPage - firstPage) <= std::numeric_limits<std::uint64_t>::max() - PageBytes ? (lastPage - firstPage) + PageBytes : std::numeric_limits<std::uint64_t>::max() - firstPage;
    const auto pieces = written.In(firstPage, span);
    if (pieces.empty()) return;
    const auto completed = current->Completed();
    const bool notesWriteBack = size <= WriteBackNoteBytes;
    const auto landFallbackOpen = [&](std::span<const std::uint64_t> fallbackPages) {
        if (fallbackPages.empty()) return;
        std::vector<OpenCandidate> batch;
        batch.reserve(fallbackPages.size());
        const bool small = size <= SmallReadBytes;
        for (const auto page : fallbackPages) {
            if (page < firstPage || page > lastPage) continue;
            if (pages.UnchangedOpenIn(page, PageBytes) || !written.Any(page, PageBytes)) continue;
            const auto pageEnd = page <= std::numeric_limits<std::uint64_t>::max() - PageBytes ? page + PageBytes : std::numeric_limits<std::uint64_t>::max();
            batch.push_back({page, small ? std::max(address, page) : page, small ? std::min(end, pageEnd) : pageEnd});
        }
        if (batch.empty()) return;
        std::uint64_t fallbackPending = 0;
        const auto nowCompleted = current->Completed();
        static_cast<void>(landOpenBatch(*current, batch, nowCompleted, notesWriteBack || batch.size() <= WriteBackNotePages, fallbackPending));
        if (fallbackPending != 0u) flushPendingBytes.fetch_add(fallbackPending, std::memory_order_relaxed);
    };
    std::vector<std::uint64_t> candidateOwned;
    std::vector<OpenCandidate> openCandidates;
    std::uint64_t pendingBytes = 0;
    std::size_t pieceIndex = 0;
    for (auto page = firstPage; pieceIndex < pieces.size() && page <= lastPage;) {
        if (pieces[pieceIndex].end <= page) {
            ++pieceIndex;
            continue;
        }
        const auto piecePage = pageOf(pieces[pieceIndex].begin);
        if (piecePage > page) page = piecePage;
        if (page > lastPage) break;
        const auto pageEnd = page <= std::numeric_limits<std::uint64_t>::max() - PageBytes ? page + PageBytes : std::numeric_limits<std::uint64_t>::max();
        std::uint64_t pageMaxSerial = 0;
        std::size_t scan = pieceIndex;
        while (scan < pieces.size() && pieces[scan].begin < pageEnd) {
            pageMaxSerial = std::max(pageMaxSerial, pieces[scan].serial);
            ++scan;
        }
        if (!pages.UnchangedOpenIn(page, PageBytes)) {
            if (pages.StateOf(page) == PageState::GpuOwned) {
                if (pageMaxSerial > completed) {
                    pendingBytes += PageBytes;
                } else {
                    candidateOwned.push_back(page);
                }
            } else {
                const bool small = size <= SmallReadBytes;
                const auto begin = small ? std::max(address, page) : page;
                const auto stop = small ? std::min(end, pageEnd) : pageEnd;
                bool subHasCompleted = false;
                std::uint64_t subMaxSerial = 0;
                for (std::size_t j = pieceIndex; j < scan; ++j) {
                    if (pieces[j].end <= begin || pieces[j].begin >= stop) continue;
                    subMaxSerial = std::max(subMaxSerial, pieces[j].serial);
                    if (pieces[j].serial <= completed) subHasCompleted = true;
                }
                if (subHasCompleted) {
                    openCandidates.push_back({page, begin, stop});
                } else if (subMaxSerial > completed) {
                    pendingBytes += stop - begin;
                }
            }
        }
        if (page == lastPage) break;
        page += PageBytes;
    }
    if (!openCandidates.empty()) {
        static_cast<void>(landOpenBatch(*current, openCandidates, completed, notesWriteBack || openCandidates.size() <= WriteBackNotePages, pendingBytes));
    }
    if (pendingBytes != 0u) flushPendingBytes.fetch_add(pendingBytes, std::memory_order_relaxed);
    if (candidateOwned.empty()) return;
    if (coalesceFlushes && inFlightFlushCount.load(std::memory_order_acquire) != 0u) {
        std::unique_lock waitLock(flushWaitMutex);
        const auto overlapsCandidate = [&] {
            for (const auto& active : inFlightFlushes) {
                for (const auto page : candidateOwned) {
                    if (page >= active.begin && page < active.end) return true;
                }
            }
            return false;
        };
        if (overlapsCandidate()) {
            flushWaitCv.wait(waitLock, [&] { return !overlapsCandidate(); });
            waitLock.unlock();
            std::vector<std::uint64_t> remaining;
            std::vector<std::uint64_t> transitioned;
            remaining.reserve(candidateOwned.size());
            for (const auto page : candidateOwned) {
                if (pages.StateOf(page) == PageState::GpuOwned) remaining.push_back(page);
                else transitioned.push_back(page);
            }
            candidateOwned = std::move(remaining);
            landFallbackOpen(transitioned);
            if (candidateOwned.empty()) {
                coalescedFlushes.fetch_add(1, std::memory_order_relaxed);
                return;
            }
        }
    }
    const bool hasWriteBacks = writeBackCount.load(std::memory_order_acquire) != 0u;
    std::vector<std::byte*> stagedViews;
    if (hasWriteBacks && candidateOwned.size() <= 16u) {
        stagedViews.resize(candidateOwned.size(), nullptr);
        for (std::size_t index = 0; index < candidateOwned.size(); ++index) stagedViews[index] = current->PatientView(candidateOwned[index], PageBytes);
    }
    const bool noteOwnedWriteBack = notesWriteBack || candidateOwned.size() <= WriteBackNotePages;
    std::vector<std::uint64_t> landable;
    landable.reserve(candidateOwned.size());
    std::vector<std::uint64_t> lockTransitioned;
    std::uint64_t lockedPending = 0;
    {
        const bool timed = timesHolds();
        const auto lockStarted = timed ? holdNow() : 0;
        MemoryCoreHold lock(mutex);
        const auto locked = timed ? holdNow() : 0;
        if (timed) ThreadFlushCosts().lockWait += static_cast<std::uint64_t>(locked - lockStarted);
        const auto lockedCompleted = current->Completed();
        const bool tryStaged = writeBackCount.load(std::memory_order_relaxed) != 0u;
        std::vector<ProtectionChange> stagedChanges;
        for (std::size_t index = 0; index < candidateOwned.size(); ++index) {
            const auto page = candidateOwned[index];
            if (pages.StateOf(page) != PageState::GpuOwned) {
                lockTransitioned.push_back(page);
                continue;
            }
            if (written.Pending(page, PageBytes) > lockedCompleted) {
                lockedPending += PageBytes;
                continue;
            }
            auto* preView = index < stagedViews.size() ? stagedViews[index] : nullptr;
            const bool landed = tryStaged && landStaged(page, lockedCompleted, *current, false, false, {}, preView, &stagedChanges);
            if (landed) continue;
            if (noteOwnedWriteBack) noteWriteBack(page);
            landable.push_back(page);
        }
        applyStagedReclaimChanges(stagedChanges);
        if (timed) ThreadFlushCosts().staged += static_cast<std::uint64_t>(holdNow() - locked);
        if (!landable.empty() && landable.size() < ownedReadAround() && ownedReadAround() > ReadAheadPages) {
            const auto lands = [&](std::uint64_t p) { return pages.StateOf(p) == PageState::GpuOwned && written.Any(p, PageBytes) && written.Pending(p, PageBytes) <= lockedCompleted; };
            while (landable.size() < ownedReadAround() && lands(landable.back() + PageBytes)) landable.push_back(landable.back() + PageBytes);
            std::vector<std::uint64_t> before;
            for (auto p = landable.front(); landable.size() + before.size() < ownedReadAround() && p >= PageBytes && lands(p - PageBytes); p -= PageBytes) before.push_back(p - PageBytes);
            landable.insert(landable.begin(), before.rbegin(), before.rend());
        }
    }
    if (lockedPending != 0u) flushPendingBytes.fetch_add(lockedPending, std::memory_order_relaxed);
    landFallbackOpen(lockTransitioned);
    if (landable.empty()) return;
    struct InFlightGuard {
        MemoryCore* owner = nullptr;
        std::uint64_t token = 0;
        InFlightGuard() = default;
        InFlightGuard(const InFlightGuard&) = delete;
        InFlightGuard& operator=(const InFlightGuard&) = delete;
        ~InFlightGuard() {
            if (owner == nullptr || token == 0u) return;
            {
                std::lock_guard lock(owner->flushWaitMutex);
                std::erase_if(owner->inFlightFlushes, [&](const InFlightFlush& active) { return active.token == token; });
                owner->inFlightFlushCount.store(owner->inFlightFlushes.size(), std::memory_order_release);
            }
            owner->flushWaitCv.notify_all();
        }
    };
    std::vector<std::byte> mirror;
    for (std::size_t first = 0; first < landable.size();) {
        const auto chunkLimit = std::min(landable.size(), first + FlushRunPages);
        std::vector<std::pair<std::uint64_t, std::uint64_t>> chunkRuns;
        while (first < chunkLimit) {
            auto last = first + 1;
            while (last < chunkLimit && landable[last] == landable[last - 1] + PageBytes) ++last;
            chunkRuns.emplace_back(landable[first], landable[first] + (last - first) * PageBytes);
            first = last;
        }
        std::vector<std::uint64_t> postTransitioned;
        {
            InFlightGuard guard;
            if (coalesceFlushes) {
                std::unique_lock waitLock(flushWaitMutex);
                const auto overlapsChunk = [&] {
                    for (const auto& [runBegin, runEnd] : chunkRuns) {
                        for (const auto& active : inFlightFlushes) {
                            if (active.begin < runEnd && runBegin < active.end) return true;
                        }
                    }
                    return false;
                };
                if (overlapsChunk()) flushWaitCv.wait(waitLock, [&] { return !overlapsChunk(); });
                std::vector<std::pair<std::uint64_t, std::uint64_t>> activeRuns;
                activeRuns.reserve(chunkRuns.size());
                for (auto [run, runEnd] : chunkRuns) {
                    while (run < runEnd && pages.StateOf(run) != PageState::GpuOwned) {
                        postTransitioned.push_back(run);
                        run += PageBytes;
                    }
                    while (runEnd > run && pages.StateOf(runEnd - PageBytes) != PageState::GpuOwned) {
                        runEnd -= PageBytes;
                        postTransitioned.push_back(runEnd);
                    }
                    if (run < runEnd) activeRuns.emplace_back(run, runEnd);
                }
                chunkRuns = std::move(activeRuns);
                if (chunkRuns.empty()) {
                    waitLock.unlock();
                    landFallbackOpen(postTransitioned);
                    coalescedFlushes.fetch_add(1, std::memory_order_relaxed);
                    continue;
                }
                const auto token = nextFlushToken.fetch_add(1, std::memory_order_relaxed);
                for (const auto& [runBegin, runEnd] : chunkRuns) inFlightFlushes.push_back({runBegin, runEnd, token});
                inFlightFlushCount.store(inFlightFlushes.size(), std::memory_order_release);
                guard.owner = this;
                guard.token = token;
            }
            std::vector<DirtyRange> readRanges;
            readRanges.reserve(chunkRuns.size());
            std::size_t totalPages = 0;
            for (const auto& [runBegin, runEnd] : chunkRuns) {
                readRanges.push_back({runBegin, runEnd - runBegin});
                totalPages += static_cast<std::size_t>((runEnd - runBegin) / PageBytes);
            }
            mirror.resize(totalPages * PageBytes);
            const auto mapping = current->CurrentMapping();
            const auto snapshot = written.Capture(current->Completed());
            bool readOk = false;
            if (readRanges.size() == 1u) {
                readOk = timedReadMirror(*current, readRanges.front().address, mirror);
            } else {
                readOk = timedReadMirrorRanges(*current, readRanges, mirror);
            }
            if (readOk) {
                std::vector<std::byte*> views(totalPages, nullptr);
                std::size_t viewIdx = 0;
                for (const auto& [runBegin, runEnd] : chunkRuns) {
                    for (auto page = runBegin; page < runEnd; page += PageBytes) {
                        views[viewIdx++] = current->PatientView(page, PageBytes);
                    }
                }
                {
                    MemoryCoreHold lock(mutex);
                    if (current == host.load(std::memory_order_acquire)) {
                        const auto generation = GuestAllocations::GuestAllocationsGeneration_nid_postfix();
                        const auto nowMapping = current->CurrentMapping();
                        std::vector<ProtectionChange> changes;
                        std::size_t pageIdx = 0;
                        for (const auto& [runBegin, runEnd] : chunkRuns) {
                            for (auto page = runBegin; page < runEnd; page += PageBytes, ++pageIdx) {
                                if (pages.StateOf(page) != PageState::GpuOwned) {
                                    postTransitioned.push_back(page);
                                    continue;
                                }
                                const bool mappingValid = nowMapping == mapping || (nowMapping.second == mapping.second && GuestAllocations::GuestAllocationsMappingUnchanged_nid_no_patch(page, PageBytes, mapping.first, nowMapping.first));
                                if (!mappingValid) continue;
                                auto* view = views[pageIdx] != nullptr ? views[pageIdx] : current->View(page, PageBytes);
                                if (view == nullptr) continue;
                                Downgrades::WatchTouch("a GPU-owned page landing on a flush", page, PageBytes);
                                auto retirement = written.TakeForRead(page, PageBytes, snapshot);
                                if (!retirement) continue;
                                const auto* mirrorPage = mirror.data() + pageIdx * PageBytes;
                                landWholePageThrough(page, view, mirrorPage, snapshot.completed, generation);
                                sharedPreImages.erase(page);
                                const auto reclaimed = pages.Reclaim(page, PageBytes, false);
                                retirement.unlock();
                                changes.insert(changes.end(), reclaimed.begin(), reclaimed.end());
                                ownedLandedBytes.fetch_add(PageBytes, std::memory_order_relaxed);
                            }
                        }
                        tryPromoteToWatch(changes);
                        protector.Apply(changes);
                    }
                }
            } else if (readRanges.size() > 1u) {
                for (const auto& [runBegin, runEnd] : chunkRuns) {
                    const auto count = static_cast<std::size_t>((runEnd - runBegin) / PageBytes);
                    mirror.resize(count * PageBytes);
                    const auto subMapping = current->CurrentMapping();
                    const auto subSnapshot = written.Capture(current->Completed());
                    if (!timedReadMirror(*current, runBegin, mirror)) continue;
                    std::vector<std::byte*> views(count, nullptr);
                    for (std::size_t index = 0; index < count; ++index) views[index] = current->PatientView(runBegin + index * PageBytes, PageBytes);
                    MemoryCoreHold lock(mutex);
                    if (current != host.load(std::memory_order_acquire)) break;
                    const auto generation = GuestAllocations::GuestAllocationsGeneration_nid_postfix();
                    const auto nowMapping = current->CurrentMapping();
                    std::vector<ProtectionChange> changes;
                    for (std::size_t index = 0; index < count; ++index) {
                        const auto page = runBegin + index * PageBytes;
                        if (pages.StateOf(page) != PageState::GpuOwned) {
                            postTransitioned.push_back(page);
                            continue;
                        }
                        const bool mappingValid = nowMapping == subMapping || (nowMapping.second == subMapping.second && GuestAllocations::GuestAllocationsMappingUnchanged_nid_no_patch(page, PageBytes, subMapping.first, nowMapping.first));
                        if (!mappingValid) continue;
                        auto* view = views[index] != nullptr ? views[index] : current->View(page, PageBytes);
                        if (view == nullptr) continue;
                        Downgrades::WatchTouch("a GPU-owned page landing on a flush", page, PageBytes);
                        auto retirement = written.TakeForRead(page, PageBytes, subSnapshot);
                        if (!retirement) continue;
                        const auto* mirrorPage = mirror.data() + index * PageBytes;
                        landWholePageThrough(page, view, mirrorPage, subSnapshot.completed, generation);
                        sharedPreImages.erase(page);
                        const auto reclaimed = pages.Reclaim(page, PageBytes, false);
                        retirement.unlock();
                        changes.insert(changes.end(), reclaimed.begin(), reclaimed.end());
                        ownedLandedBytes.fetch_add(PageBytes, std::memory_order_relaxed);
                    }
                    tryPromoteToWatch(changes);
                    protector.Apply(changes);
                }
            }
        }
        landFallbackOpen(postTransitioned);
    }
}

MemoryCore::AheadPages MemoryCore::TakeLandAheadPages() {
    auto* current = host.load(std::memory_order_acquire);
    if (current == nullptr || hotCount.load(std::memory_order_acquire) == 0u || written.Empty()) return {};
    const auto completed = current->Completed();
    std::vector<std::uint64_t> due;
    {
        MemoryCoreHold lock(mutex);
        std::erase_if(hot, [](const Hot& entry) { return entry.life == 0; });
        hotCount.store(hot.size(), std::memory_order_release);
        for (auto& entry : hot) {
            --entry.life;
            if (pages.StateOf(entry.page) == PageState::GpuOwned && written.Any(entry.page, PageBytes) && written.Pending(entry.page, PageBytes) <= completed) due.push_back(entry.page);
        }
    }
    const auto mapping = current->CurrentMapping();
    std::sort(due.begin(), due.end());
    due.erase(std::unique(due.begin(), due.end()), due.end());
    return {std::move(due), written.Capture(completed), mapping};
}

bool MemoryCore::HasHotPages() const noexcept {
    return hotCount.load(std::memory_order_acquire) != 0u || (ReadbackAhead::Enabled() && ReadbackAhead::HasLearnedBlocks());
}

MemoryCore::AheadPages MemoryCore::TakeHotPagesForBatch(std::uint64_t batchSerial) {
    auto* current = host.load(std::memory_order_acquire);
    if (current == nullptr || !HasHotPages() || written.Empty()) return {};
    const auto limit = batchSerial;
    std::vector<ReadbackAhead::LearnedBlock> aheadBlocks;
    if (ReadbackAhead::Enabled() && ReadbackAhead::HasLearnedBlocks()) ReadbackAhead::CopyLearnedBlocks(aheadBlocks);
    std::vector<std::uint64_t> due;
    constexpr std::size_t MaxBatchHotPages = 1024u;
    {
        MemoryCoreHold lock(mutex);
        std::erase_if(hot, [](const Hot& entry) { return entry.life == 0; });
        hotCount.store(hot.size(), std::memory_order_release);
        for (auto& entry : hot) {
            --entry.life;
            if (due.size() < MaxBatchHotPages && pages.StateOf(entry.page) == PageState::GpuOwned && written.Any(entry.page, PageBytes) && written.Pending(entry.page, PageBytes) <= limit) due.push_back(entry.page);
        }
        for (const auto& block : aheadBlocks) {
            if (due.size() >= MaxBatchHotPages) break;
            const auto first = pageOf(block.block);
            std::uint16_t mask = block.pageMask;
            while (mask != 0u && due.size() < MaxBatchHotPages) {
                const auto bit = static_cast<std::uint64_t>(std::countr_zero(mask));
                mask = static_cast<std::uint16_t>(mask & (mask - 1u));
                const auto page = first + bit * PageBytes;
                if (pages.StateOf(page) != PageState::GpuOwned || !written.Any(page, PageBytes) || written.Pending(page, PageBytes) > limit) continue;
                due.push_back(page);
            }
        }
    }
    const auto mapping = current->CurrentMapping();
    std::sort(due.begin(), due.end());
    due.erase(std::unique(due.begin(), due.end()), due.end());
    return {std::move(due), written.Capture(limit), mapping};
}

void MemoryCore::ApplyLandAhead(const AheadPages& due, std::span<const MirrorPiece> pieces) {
    applyLandAhead(due.pages, pieces, due.snapshot, due.mapping);
}

void MemoryCore::applyLandAhead(std::span<const std::uint64_t> due, std::span<const MirrorPiece> pieces, GpuWritten::Snapshot snapshot, std::pair<std::uint64_t, std::uint64_t> mapping) {
    if (due.empty() || pieces.empty()) return;
    auto* current = host.load(std::memory_order_acquire);
    if (current == nullptr) return;
    if (mapping.first == 0u && mapping.second == 0u) mapping = current->CurrentMapping();
    std::vector<std::byte*> views(due.size(), nullptr);
    for (std::size_t index = 0; index < due.size(); ++index) {
        if (pages.StateOf(due[index]) == PageState::GpuOwned) views[index] = current->PatientView(due[index], PageBytes);
    }
    std::vector<std::uint64_t> landedBlocks;
    std::uint64_t landedBytes = 0;
    {
        MemoryCoreHold lock(mutex);
        if (current != host.load(std::memory_order_acquire)) return;
        const auto generation = GuestAllocations::GuestAllocationsGeneration_nid_postfix();
        const auto nowMapping = current->CurrentMapping();
        snapshot.completed = std::min(snapshot.completed, current->Completed());
        std::vector<ProtectionChange> changes;
        for (std::size_t index = 0; index < due.size(); ++index) {
            const auto page = due[index];
            if (pages.StateOf(page) != PageState::GpuOwned) continue;
            const bool mappingValid = nowMapping == mapping || (nowMapping.second == mapping.second && GuestAllocations::GuestAllocationsMappingUnchanged_nid_no_patch(page, PageBytes, mapping.first, nowMapping.first));
            if (!mappingValid) continue;
            const MirrorPiece* found = nullptr;
            for (const auto& piece : pieces) {
                if (piece.address <= page && piece.address + piece.bytes.size() >= page + PageBytes) {
                    found = &piece;
                    break;
                }
            }
            if (found == nullptr) continue;
            auto* view = views[index] != nullptr ? views[index] : current->View(page, PageBytes);
            if (view == nullptr) continue;
            Downgrades::WatchTouch("a GPU-owned page landing ahead", page, PageBytes);
            auto retirement = written.TakeForRead(page, PageBytes, snapshot);
            if (!retirement) continue;
            const auto* src = found->bytes.data() + (page - found->address);
            if (subpageUnchangedOpen()) {
                if (const auto watched = watchedUnchangedDwords.find(page); watched != watchedUnchangedDwords.end() && watchedDwordsChanged(view, src, watched->second)) {
                    if (pages.ClearUnchangedOpen(page, PageBytes)) unchangedOpenRevocations.fetch_add(1, std::memory_order_relaxed);
                    watchedUnchangedDwords.erase(watched);
                }
            }
            landWholePageThrough(page, view, src, snapshot.completed, generation);
            sharedPreImages.erase(page);
            const auto reclaimed = pages.Reclaim(page, PageBytes, false);
            retirement.unlock();
            changes.insert(changes.end(), reclaimed.begin(), reclaimed.end());
            if (!reclaimed.empty()) {
                landedBlocks.push_back(ReadbackAhead::BlockOf(page));
                landedBytes += PageBytes;
            }
            ownedLandedBytes.fetch_add(PageBytes, std::memory_order_relaxed);
            hotLandedPages.fetch_add(1, std::memory_order_relaxed);
        }
        tryPromoteToWatch(changes);
        protector.Apply(changes);
    }
    if (!landedBlocks.empty() && ReadbackAhead::Enabled()) {
        std::sort(landedBlocks.begin(), landedBlocks.end());
        landedBlocks.erase(std::unique(landedBlocks.begin(), landedBlocks.end()), landedBlocks.end());
        ReadbackAhead::NoteInlineLanded(landedBlocks, landedBytes);
    }
}

MemoryCore::BlockLanding MemoryCore::LandAheadBlocks(std::span<const std::uint64_t> blocks, std::uint64_t blockBytes, std::uint64_t budgetBytes) {
    BlockLanding landing;
    auto* current = host.load(std::memory_order_acquire);
    if (current == nullptr || blocks.empty() || blockBytes < PageBytes) return landing;
    const auto completed = current->Completed();
    std::vector<std::uint64_t> due;
    {
        MemoryCoreHold lock(mutex);
        for (const auto block : blocks) {
            if ((due.size() + 1u) * PageBytes > budgetBytes) {
                ++landing.overBudget;
                continue;
            }
            const auto first = pageOf(block);
            for (auto page = first; page < first + blockBytes && (due.size() + 1u) * PageBytes <= budgetBytes; page += PageBytes) {
                if (pages.StateOf(page) != PageState::GpuOwned || !written.Any(page, PageBytes) || written.Pending(page, PageBytes) > completed) continue;
                due.push_back(page);
            }
        }
    }
    if (due.empty()) return landing;
    std::ranges::sort(due);
    due.erase(std::unique(due.begin(), due.end()), due.end());
    constexpr std::uint64_t RunPages = 256;
    std::vector<DirtyRange> ranges;
    for (const auto page : due) {
        if (!ranges.empty() && ranges.back().address + ranges.back().size == page && ranges.back().size < RunPages * PageBytes) ranges.back().size += PageBytes;
        else ranges.push_back({page, PageBytes});
    }
    std::vector<std::byte> mirror(due.size() * PageBytes);
    const auto mapping = current->CurrentMapping();
    const auto readStarted = std::chrono::steady_clock::now();
    const auto snapshot = written.Capture(completed);
    const bool read = current->ReadMirrorRanges(ranges, mirror);
    ThreadReadBackNanoseconds() += static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - readStarted).count());
    if (!read) return landing;
    std::vector<std::byte*> views(due.size(), nullptr);
    std::size_t viewIndex = 0;
    for (const auto& range : ranges) {
        for (auto page = range.address; page < range.address + range.size; page += PageBytes, ++viewIndex) {
            if (pages.StateOf(page) == PageState::GpuOwned) views[viewIndex] = current->PatientView(page, PageBytes);
        }
    }
    MemoryCoreHold lock(mutex);
    if (current != host.load(std::memory_order_acquire)) return landing;
    const auto generation = GuestAllocations::GuestAllocationsGeneration_nid_postfix();
    const auto nowMapping = current->CurrentMapping();
    struct ReclaimedPage {
        std::uint64_t page = 0;
        std::vector<ProtectionChange> changes;
    };
    std::vector<ReclaimedPage> landed;
    std::size_t offset = 0;
    viewIndex = 0;
    for (const auto& range : ranges) {
        for (auto page = range.address; page < range.address + range.size; page += PageBytes, offset += PageBytes, ++viewIndex) {
            if (pages.StateOf(page) != PageState::GpuOwned) continue;
            const bool mappingValid = nowMapping == mapping || (nowMapping.second == mapping.second && GuestAllocations::GuestAllocationsMappingUnchanged_nid_no_patch(page, PageBytes, mapping.first, nowMapping.first));
            if (!mappingValid) continue;
            auto* view = views[viewIndex] != nullptr ? views[viewIndex] : current->View(page, PageBytes);
            if (view == nullptr) continue;
            Downgrades::WatchTouch("a GPU-owned page landing ahead of its fence", page, PageBytes);
            auto retirement = written.TakeForRead(page, PageBytes, snapshot);
            if (!retirement) continue;
            const auto* mirrorPage = mirror.data() + offset;
            landWholePageThrough(page, view, mirrorPage, snapshot.completed, generation);
            sharedPreImages.erase(page);
            auto reclaimed = pages.Reclaim(page, PageBytes, false);
            retirement.unlock();
            landed.push_back({page, std::move(reclaimed)});
        }
    }
    std::atomic_thread_fence(std::memory_order_seq_cst);
    std::vector<ProtectionChange> changes;
    for (auto& entry : landed) {
        if (written.Pending(entry.page, PageBytes) <= completed) {
            const auto block = entry.page & ~(blockBytes - 1u);
            if (landing.blocks.empty() || landing.blocks.back() != block) landing.blocks.push_back(block);
            landing.bytes += PageBytes;
            changes.insert(changes.end(), entry.changes.begin(), entry.changes.end());
            continue;
        }
        if (pages.UnchangedOpenIn(entry.page, PageBytes)) {
            changes.insert(changes.end(), entry.changes.begin(), entry.changes.end());
            continue;
        }
        static_cast<void>(pages.MarkGpuOwned(entry.page, PageBytes));
        ++landing.reowned;
    }
    if (!changes.empty()) {
        tryPromoteToWatch(changes);
        protector.Apply(changes);
    }
    ownedLandedBytes.fetch_add(landing.bytes, std::memory_order_relaxed);
    aheadLandedPages.fetch_add(landing.bytes / PageBytes, std::memory_order_relaxed);
    aheadReowned.fetch_add(landing.reowned, std::memory_order_relaxed);
    return landing;
}

void MemoryCore::LandAhead() {
    auto* current = host.load(std::memory_order_acquire);
    if (current == nullptr) return;
    const auto ahead = TakeLandAheadPages();
    if (ahead.pages.empty()) return;
    std::vector<std::uint64_t> due;
    std::vector<std::uint64_t> stagedBlocks;
    std::uint64_t stagedBytes = 0;
    if (writeBackCount.load(std::memory_order_acquire) != 0u) {
        due.reserve(ahead.pages.size());
        const auto completed = current->Completed();
        std::vector<ProtectionChange> stagedChanges;
        MemoryCoreHold lock(mutex);
        for (const auto page : ahead.pages) {
            if (pages.StateOf(page) != PageState::GpuOwned) continue;
            if (landStaged(page, completed, *current, false, false, {}, nullptr, &stagedChanges)) {
                hotLandedPages.fetch_add(1, std::memory_order_relaxed);
                stagedBlocks.push_back(ReadbackAhead::BlockOf(page));
                stagedBytes += PageBytes;
                continue;
            }
            due.push_back(page);
        }
        applyStagedReclaimChanges(stagedChanges);
    } else {
        due = ahead.pages;
    }
    if (!stagedBlocks.empty() && ReadbackAhead::Enabled()) {
        std::sort(stagedBlocks.begin(), stagedBlocks.end());
        stagedBlocks.erase(std::unique(stagedBlocks.begin(), stagedBlocks.end()), stagedBlocks.end());
        ReadbackAhead::NoteInlineLanded(stagedBlocks, stagedBytes);
    }
    if (due.empty()) return;
    constexpr std::size_t FlushRunPages = 256;
    std::vector<std::byte> mirror;
    for (std::size_t first = 0; first < due.size();) {
        const auto chunkLimit = std::min(due.size(), first + FlushRunPages);
        std::vector<DirtyRange> ranges;
        const auto chunkStart = first;
        while (first < chunkLimit) {
            auto last = first + 1;
            while (last < chunkLimit && due[last] == due[last - 1] + PageBytes) ++last;
            ranges.push_back({due[first], (last - first) * PageBytes});
            first = last;
        }
        const auto chunkCount = first - chunkStart;
        mirror.resize(chunkCount * PageBytes);
        if (ranges.size() == 1u) {
            if (current->ReadMirror(ranges.front().address, mirror)) {
                const std::array piece{MirrorPiece{ranges.front().address, mirror}};
                applyLandAhead(std::span<const std::uint64_t>(due.data() + chunkStart, chunkCount), piece, ahead.snapshot, ahead.mapping);
            }
        } else if (current->ReadMirrorRanges(ranges, mirror)) {
            std::vector<MirrorPiece> pieces;
            pieces.reserve(ranges.size());
            std::size_t offset = 0;
            for (const auto& range : ranges) {
                pieces.push_back({range.address, std::span<const std::byte>(mirror.data() + offset, static_cast<std::size_t>(range.size))});
                offset += static_cast<std::size_t>(range.size);
            }
            applyLandAhead(std::span<const std::uint64_t>(due.data() + chunkStart, chunkCount), pieces, ahead.snapshot, ahead.mapping);
        } else {
            for (const auto& range : ranges) {
                mirror.resize(static_cast<std::size_t>(range.size));
                if (!current->ReadMirror(range.address, mirror)) continue;
                std::vector<std::uint64_t> subDue;
                for (auto p = range.address; p < range.address + range.size; p += PageBytes) subDue.push_back(p);
                const std::array piece{MirrorPiece{range.address, mirror}};
                applyLandAhead(subDue, piece, ahead.snapshot, ahead.mapping);
            }
        }
    }
}

void MemoryCore::LandOpened() {
    auto* current = host.load(std::memory_order_acquire);
    if (current == nullptr || activePreImages.load(std::memory_order_acquire) == 0u || written.Empty()) return;
    const auto completed = current->Completed();
    std::vector<OpenCandidate> due;
    {
        MemoryCoreHold lock(mutex);
        for (auto it = preImages.begin(); it != preImages.end();) {
            const auto page = it->first;
            if (!written.Any(page, PageBytes)) {
                it = preImages.erase(it);
                continue;
            }
            const auto pieces = written.In(page, PageBytes);
            if (std::ranges::any_of(pieces, [&](const WrittenRange& piece) { return piece.serial <= completed; })) {
                due.push_back({page, page, page + PageBytes});
            }
            ++it;
        }
        activePreImages.store(preImages.size(), std::memory_order_release);
    }
    if (due.empty()) return;
    std::ranges::sort(due, {}, &OpenCandidate::page);
    std::uint64_t ignoredPending = 0;
    static_cast<void>(landOpenBatch(*current, due, completed, due.size() <= WriteBackNotePages, ignoredPending));
}

std::vector<DirtyRange> MemoryCore::WithoutGpuWritten(std::span<const DirtyRange> ranges) const {
    std::vector<DirtyRange> kept;
    kept.reserve(ranges.size());
    std::size_t single = 0;
    for (std::size_t index = 0; index < ranges.size(); ++index) {
        if (index >= single) {
            const auto runs = ranges.subspan(index, SamePageRuns(ranges.subspan(index)));
            const auto first = runs.front().address;
            const auto last = runs.back().address + runs.back().size;
            const auto anyStored = [&] {
                std::shared_lock lock(storedMutex);
                const auto it = storedBefore.lower_bound(first >= 64u ? first - 64u : 0u);
                return it != storedBefore.end() && it->first < last;
            };
            if (runs.size() > 1u && written.In(first, last - first).empty() && !anyStored()) {
                kept.insert(kept.end(), runs.begin(), runs.end());
                index += runs.size() - 1u;
                continue;
            }
            single = index + runs.size();
        }
        const auto& range = ranges[index];
        auto cursor = range.address;
        const auto end = range.address + range.size;
        for (const auto& piece : written.In(range.address, range.size)) {
            if (piece.begin > cursor) kept.push_back({cursor, piece.begin - cursor});
            cursor = std::max(cursor, piece.end);
        }
        if (cursor < end) kept.push_back({cursor, end - cursor});
        std::shared_lock lock(storedMutex);
        if (storedBefore.empty()) continue;
        auto it = storedBefore.lower_bound(range.address >= 64u ? range.address - 64u : 0u);
        std::vector<std::byte> current;
        for (; it != storedBefore.end() && it->first < end; ++it) {
            const auto from = it->first;
            const auto to = from + it->second.bytes.size();
            if (to <= range.address || !Protector::Readable(from) || !Protector::Readable(to - 1u)) continue;
            current.resize(it->second.bytes.size());
            if (!tryCopyGuest(from, current.data(), current.size())) continue;
            if (std::memcmp(current.data(), it->second.bytes.data(), current.size()) == 0) continue;
            const auto begin = std::max(from, range.address);
            const auto stop = std::min(to, end);
            if (begin < stop) kept.push_back({begin, stop - begin});
        }
    }
    return kept;
}

}
