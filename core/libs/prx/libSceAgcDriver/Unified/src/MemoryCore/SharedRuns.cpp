#include "prx/libSceAgcDriver/Unified/include/CpuCacheProfile.hpp"
#include "prx/libSceAgcDriver/Unified/include/HelperCrew.hpp"
#include "prx/libSceAgcDriver/Unified/src/MemoryCore/Shared.hpp"

namespace AgcDriver::Unified {

namespace {

bool writeWatchEnabled() {
    static const bool on = [] {
#ifdef _WIN32
        return GuestArena::GuestArenaWriteWatched_nid_postfix();
#else
        return false;
#endif
    }();
    return on;
}

}

std::vector<DirtyRange> MemoryCore::withoutUnlandedWrites(std::vector<DirtyRange> ranges) {
    if (ranges.empty() || written.Empty()) return ranges;
    std::vector<DirtyRange> kept;
    kept.reserve(ranges.size());
    const auto keep = [&](std::uint64_t begin, std::uint64_t stop) {
        if (stop <= begin) return;
        if (!kept.empty() && kept.back().address + kept.back().size == begin) kept.back().size += stop - begin;
        else kept.push_back({begin, stop - begin});
    };
    for (const auto& range : ranges) {
        auto cursor = range.address;
        const auto end = range.address + range.size;
        if (!written.Any(cursor, range.size)) {
            keep(cursor, end);
            continue;
        }
        const auto allPieces = written.In(cursor, range.size);
        std::size_t pieceIndex = 0;
        while (cursor < end) {
            const auto next = std::min<std::uint64_t>(end, (cursor & ~(PageBytes - 1)) + PageBytes);
            while (pieceIndex < allPieces.size() && allPieces[pieceIndex].end <= cursor) ++pieceIndex;
            if (pieceIndex >= allPieces.size() || allPieces[pieceIndex].begin >= next) {
                keep(cursor, next);
            } else {
                keptGpuPages.fetch_add(1, std::memory_order_relaxed);
                auto at = cursor;
                for (std::size_t k = pieceIndex; k < allPieces.size() && allPieces[k].begin < next; ++k) {
                    const auto pieceBegin = std::max(allPieces[k].begin, cursor);
                    const auto pieceEnd = std::min(allPieces[k].end, next);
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
    static std::atomic<std::int64_t> lastReport{0};
    const auto now = std::chrono::duration_cast<std::chrono::seconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
    if (auto last = lastReport.load(std::memory_order_relaxed); now - last >= 10 && lastReport.compare_exchange_strong(last, now)) {
        std::fprintf(stderr, "[recode-memory] CPU-dirty pages with unlanded GPU writes %llu, CPU bytes uploaded beside those writes %llu\n", static_cast<unsigned long long>(keptGpuPages.load(std::memory_order_relaxed)), static_cast<unsigned long long>(uploadedBesideGpuBytes.load(std::memory_order_relaxed)));
    }
    return kept;
}

bool MemoryCore::copiesWithoutProbe(std::uint64_t page) const {
    if (!probesBeforeGuardedHash()) {
        const auto state = pages.StateOf(page);
        if (state == PageState::CpuClean || state == PageState::CpuDirty) return true;
    }
    return Protector::Readable(page);
}

using StoredIn = std::vector<std::pair<std::size_t, std::size_t>>;

static void noteStoredIn(StoredIn& ranges, std::size_t first, std::size_t last) {
    if (!ranges.empty() && ranges.back().first <= first && last <= ranges.back().second) return;
    std::erase_if(ranges, [&](const auto& range) {
        if (range.second < first || last < range.first) return false;
        first = std::min(first, range.first);
        last = std::max(last, range.second);
        return true;
    });
    ranges.emplace_back(first, last);
}

static std::size_t sharedRunUnit() {
    static const std::size_t unit = sizeof(std::uint32_t);
    return unit;
}

static ComparedPages& comparedPages() {
    static FastTls<ComparedPages> pages;
    return pages.Get();
}

std::vector<DirtyRange> MemoryCore::narrowShared(std::vector<DirtyRange> ranges, bool useView) {
    auto& images = sharedPreImages;
    if (!anySharedPage() && images.empty()) return ranges;
    auto& compared = comparedPages();
    const auto viewWrites = viewWriteSeq.load(std::memory_order_seq_cst);
    const bool quiet = viewWriteActive.load(std::memory_order_seq_cst) == 0u;
    compared.Begin({compares.fetch_add(1, std::memory_order_acq_rel) + 1u, quiet ? viewWrites : ~std::uint64_t{0}, GuestAllocations::GuestAllocationsGeneration_nid_postfix()});
    auto* currentHost = useView ? host.load(std::memory_order_acquire) : nullptr;
    std::vector<DirtyRange> narrowed;
    narrowed.reserve(ranges.size());
    auto& changedOpen = changedOpenScratch;
    changedOpen.clear();
    const auto emit = [&](std::uint64_t addr, std::uint64_t len) {
        if (len == 0u) return;
        if (!narrowed.empty() && narrowed.back().address + narrowed.back().size == addr) narrowed.back().size += len;
        else narrowed.push_back({addr, len});
    };
    const bool hasLandedMap = !landedInShared.empty();
    const bool hasWritten = !written.Empty();
    const auto unit = sharedRunUnit();
    struct ParallelSharedTask {
        std::uint64_t page = 0;
        const std::byte* src = nullptr;
        std::byte* before = nullptr;
        std::array<std::uint64_t, PageBytes / sizeof(std::uint32_t) / 64u> changedWords{};
        std::uint8_t readable = 0;
        std::uint8_t differs = 0;
        std::uint8_t canUpdateBefore = 0;
        std::uint8_t stillDirty = 0;
    };
    static FastTls<std::vector<ParallelSharedTask>> parallelTasksTls;
    auto& tasks = parallelTasksTls.Get();
    tasks.clear();
    bool useParallel = false;
    if (CpuCacheProfile::Current().checkHelpers >= 1u && !images.empty()) {
        std::uint64_t totalPages = 0;
        for (const auto& range : ranges) {
            totalPages += ((range.address + range.size + PageBytes - 1u) & ~(PageBytes - 1u)) / PageBytes - (range.address / PageBytes);
            if (totalPages >= 16u) break;
        }
        if (totalPages >= 16u) {
            std::uint64_t lastPage = 0;
            bool haveLast = false;
            bool sortedUnique = true;
            for (const auto& range : ranges) {
                const auto end = range.address + range.size;
                for (auto at = range.address; at < end;) {
                    const std::uint64_t page = at & ~(PageBytes - 1u);
                    const auto stop = std::min(end, page + PageBytes);
                    if (isSharedPage(page)) {
                        if (haveLast && page <= lastPage) sortedUnique = false;
                        lastPage = page;
                        haveLast = true;
                        if (sortedUnique && at == page && stop == page + PageBytes && (!hasLandedMap || landedInShared.find(page) == landedInShared.end()) && !pages.MirrorAhead(page)) {
                            const auto found = images.find(page);
                            const auto* src = useView ? (currentHost != nullptr ? currentHost->View(page, PageBytes) : nullptr) : reinterpret_cast<const std::byte*>(page);
                            if (found != images.end() && src != nullptr && (useView || copiesWithoutProbe(page))) {
                                const bool stillDirty = pages.StateOf(page) == PageState::CpuDirty;
                                const bool noGpu = !hasWritten || !written.Any(page, PageBytes);
                                tasks.push_back({page, src, found->second.data(), {}, 0u, 0u, static_cast<std::uint8_t>(stillDirty && noGpu), static_cast<std::uint8_t>(stillDirty)});
                            }
                        }
                    }
                    at = stop;
                }
            }
            if (sortedUnique && tasks.size() >= 16u) {
                useParallel = true;
                constexpr std::size_t Part = 8u;
                const auto parts = (tasks.size() + Part - 1u) / Part;
                MemoryCoreCheckCrew().Run(parts, [&](std::size_t part) {
                    const auto first = part * Part;
                    const auto count = std::min(Part, tasks.size() - first);
                    alignas(64) std::array<std::byte, PageBytes> localCopy{};
                    const ProbeReadGuard probeGuard;
                    for (std::size_t i = 0; i < count; ++i) {
                        auto& task = tasks[first + i];
                        if (!tryCopyGuest(reinterpret_cast<std::uintptr_t>(task.src), localCopy.data(), PageBytes)) continue;
                        task.readable = 1u;
                        const bool differs = CpuCacheProfile::ChangedWords(localCopy.data(), task.before, task.changedWords);
                        task.differs = static_cast<std::uint8_t>(differs);
                        if (differs && task.canUpdateBefore != 0u) {
                            for (std::size_t w = 0; w < task.changedWords.size(); ++w) {
                                if (task.changedWords[w] != 0u) std::memcpy(task.before + w * 256u, localCopy.data() + w * 256u, 256u);
                            }
                        }
                    }
                });
            }
        }
    }
    std::size_t parallelCursor = 0;
    const ProbeReadGuard probeGuard;
    for (const auto& range : ranges) {
        const auto end = range.address + range.size;
        for (auto at = range.address; at < end;) {
            const std::uint64_t page = at & ~(PageBytes - 1u);
            const auto stop = std::min(end, page + PageBytes);
            if (!isSharedPage(page)) {
                emit(at, stop - at);
                at = stop;
                continue;
            }
            if (useParallel && parallelCursor < tasks.size() && tasks[parallelCursor].page == page) {
                const auto& task = tasks[parallelCursor++];
                const bool proven = pages.TakeWriteProof(page);
                if (task.readable == 0u) {
                    emit(at, stop - at);
                    at = stop;
                    continue;
                }
                const bool differs = task.differs != 0u;
                const bool changed = proven || differs;
                if (!changed) {
                    quietOpen.push_back({page, PageBytes});
                    if (task.stillDirty == 0u) images.erase(page);
                    at = stop;
                    continue;
                }
                changedOpen.push_back(page);
                const bool forced = pages.TakeMirrorAhead(page);
                if (forced) mirrorAheadUploads.fetch_add(1, std::memory_order_relaxed);
                if (!differs && !forced) {
                    if (task.stillDirty == 0u) images.erase(page);
                    at = stop;
                    continue;
                }
                if (task.canUpdateBefore != 0u) {
                    if (forced) {
                        emit(page, PageBytes);
                    } else {
                        for (std::size_t word = 0; word < PageBytes / unit;) {
                            const auto rest = task.changedWords[word / 64u] >> (word % 64u);
                            if (rest == 0u) {
                                word = (word / 64u + 1u) * 64u;
                                continue;
                            }
                            word += static_cast<std::size_t>(std::countr_zero(rest));
                            const auto run = std::min<std::size_t>(static_cast<std::size_t>(std::countr_one(task.changedWords[word / 64u] >> (word % 64u))), 64u - word % 64u);
                            emit(page + word * unit, run * unit);
                            word += run;
                        }
                    }
                    if (compared.HasRoom()) {
                        std::memcpy(compared.Slot().data(), task.before, PageBytes);
                        compared.Keep(page);
                    }
                    at = stop;
                    continue;
                }
                const auto found = images.find(page);
                auto& pageCopy = compared.Slot();
                const bool readable = tryCopyGuest(reinterpret_cast<std::uintptr_t>(task.src), pageCopy.data(), PageBytes);
                if (found == images.end() || !readable) {
                    emit(at, stop - at);
                    at = stop;
                    continue;
                }
                const auto* now = pageCopy.data();
                if (forced) {
                    for (std::size_t offset = 0; offset < PageBytes; ++offset) found->second[offset] = ~now[offset];
                }
                const auto& before = found->second;
                const auto gpuPieces = hasWritten && written.Any(page, PageBytes) ? written.In(page, PageBytes) : std::vector<WrittenRange>{};
                const auto holdsGpu = [&](std::size_t first, std::size_t last) {
                    return std::ranges::any_of(gpuPieces, [&](const WrittenRange& piece) { return piece.begin < page + last && page + first < piece.end; });
                };
                if (gpuPieces.empty()) {
                    if (forced) {
                        emit(page, PageBytes);
                    } else {
                        for (std::size_t word = 0; word < PageBytes / unit;) {
                            const auto rest = task.changedWords[word / 64u] >> (word % 64u);
                            if (rest == 0u) {
                                word = (word / 64u + 1u) * 64u;
                                continue;
                            }
                            word += static_cast<std::size_t>(std::countr_zero(rest));
                            const auto run = std::min<std::size_t>(static_cast<std::size_t>(std::countr_one(task.changedWords[word / 64u] >> (word % 64u))), 64u - word % 64u);
                            emit(page + word * unit, run * unit);
                            word += run;
                        }
                    }
                } else {
                    std::size_t offset = 0;
                    while (offset < PageBytes) {
                        while (offset + 8u <= PageBytes && std::memcmp(now + offset, before.data() + offset, 8u) == 0) offset += 8u;
                        while (offset < PageBytes && now[offset] == before[offset]) ++offset;
                        if (offset >= PageBytes) break;
                        const auto word = offset & ~(unit - 1u);
                        auto first = word;
                        auto last = std::min<std::size_t>(PageBytes, word + unit);
                        if (holdsGpu(first, last)) {
                            first = offset;
                            const auto wordEnd = last;
                            for (last = offset + 1u; last < wordEnd && now[last] != before[last];) ++last;
                        } else {
                            for (auto next = last; last < PageBytes; last = next) {
                                next = std::min<std::size_t>(PageBytes, last + unit);
                                if (std::memcmp(now + last, before.data() + last, next - last) == 0 || holdsGpu(last, next)) break;
                            }
                        }
                        emit(page + first, last - first);
                        offset = last;
                    }
                }
                if (task.stillDirty != 0u) std::memcpy(found->second.data(), now, PageBytes);
                else images.erase(found);
                compared.Keep(page);
                at = stop;
                continue;
            }
            const bool proven = pages.TakeWriteProof(page);
            const auto found = images.find(page);
            auto& pageCopy = compared.Slot();
            const auto* src = useView ? (currentHost != nullptr ? currentHost->View(page, PageBytes) : nullptr) : reinterpret_cast<const std::byte*>(page);
            const bool readable = src != nullptr && (useView || copiesWithoutProbe(page)) && tryCopyGuest(reinterpret_cast<std::uintptr_t>(src), pageCopy.data(), PageBytes);
            const auto landed = hasLandedMap ? landedInShared.find(page) : landedInShared.end();
            if (found == images.end() || !readable) {
                emit(at, stop - at);
                if (landed != landedInShared.end()) landedInShared.erase(landed);
                if (found == images.end() && readable) {
                    if (pages.StateOf(page) == PageState::CpuDirty) images[page].assign(pageCopy.data(), pageCopy.data() + PageBytes);
                    compared.Keep(page);
                }
                at = stop;
                continue;
            }
            const auto* now = pageCopy.data();
            const bool stillDirty = pages.StateOf(page) == PageState::CpuDirty;
            if (!proven && landed != landedInShared.end()) {
                for (const auto& [first, last] : landed->second) std::memcpy(found->second.data() + first, now + first, last - first);
            }
            std::array<std::uint64_t, PageBytes / sizeof(std::uint32_t) / 64u> changedWords{};
            bool differs = CpuCacheProfile::ChangedWords(now, found->second.data(), changedWords);
            const bool changed = proven || differs;
            if (!changed && (landed == landedInShared.end() || pages.MirrorAhead(page))) {
                quietOpen.push_back({page, PageBytes});
                if (!stillDirty) images.erase(found);
                at = stop;
                continue;
            }
            if (changed) changedOpen.push_back(page);
            const bool stored = landed != landedInShared.end();
            const bool forced = pages.TakeMirrorAhead(page);
            if (forced) {
                for (std::size_t offset = 0; offset < PageBytes; ++offset) found->second[offset] = ~now[offset];
                mirrorAheadUploads.fetch_add(1, std::memory_order_relaxed);
            }
            if (stored) {
                for (const auto& [first, last] : landed->second) {
                    for (auto offset = first; offset < last; ++offset) found->second[offset] = ~now[offset];
                }
                landedInShared.erase(landed);
            }
            if (forced || stored) differs = CpuCacheProfile::ChangedWords(now, found->second.data(), changedWords);
            const auto& before = found->second;
            const auto beginOff = static_cast<std::size_t>(at - page);
            const auto endOff = static_cast<std::size_t>(stop - page);
            const bool whole = beginOff == 0u && endOff == PageBytes;
            if (whole ? !differs : std::memcmp(now + beginOff, before.data() + beginOff, endOff - beginOff) == 0) {
                if (!stillDirty) images.erase(found);
                at = stop;
                continue;
            }
            const auto gpuPieces = hasWritten && written.Any(page, PageBytes) ? written.In(page, PageBytes) : std::vector<WrittenRange>{};
            const auto holdsGpu = [&](std::size_t first, std::size_t last) {
                return std::ranges::any_of(gpuPieces, [&](const WrittenRange& piece) { return piece.begin < page + last && page + first < piece.end; });
            };
            const bool byWords = whole && gpuPieces.empty();
            for (std::size_t word = 0; byWords && word < PageBytes / unit;) {
                const auto rest = changedWords[word / 64u] >> (word % 64u);
                if (rest == 0u) {
                    word = (word / 64u + 1u) * 64u;
                    continue;
                }
                word += static_cast<std::size_t>(std::countr_zero(rest));
                const auto run = std::min<std::size_t>(static_cast<std::size_t>(std::countr_one(changedWords[word / 64u] >> (word % 64u))), 64u - word % 64u);
                emit(page + word * unit, run * unit);
                word += run;
            }
            auto offset = byWords ? endOff : beginOff;
            while (offset < endOff) {
                while (offset + 8u <= endOff && std::memcmp(now + offset, before.data() + offset, 8u) == 0) offset += 8u;
                while (offset < endOff && now[offset] == before[offset]) ++offset;
                if (offset >= endOff) break;
                const auto word = offset & ~(unit - 1u);
                auto first = std::max(beginOff, word);
                auto last = std::min(endOff, word + unit);
                if (holdsGpu(first, last)) {
                    first = offset;
                    const auto wordEnd = last;
                    for (last = offset + 1u; last < wordEnd && now[last] != before[last];) ++last;
                } else {
                    for (auto next = last; last < endOff; last = next) {
                        next = std::min(endOff, last + unit);
                        if (std::memcmp(now + last, before.data() + last, next - last) == 0 || holdsGpu(last, next)) break;
                    }
                }
                emit(page + first, last - first);
                offset = last;
            }
            if (stillDirty) {
                if (whole) {
                    for (std::size_t w = 0; w < changedWords.size(); ++w) {
                        if (changedWords[w] != 0u) std::memcpy(found->second.data() + w * 256u, now + w * 256u, 256u);
                    }
                } else {
                    std::memcpy(found->second.data() + beginOff, now + beginOff, endOff - beginOff);
                }
            } else {
                images.erase(found);
            }
            if (whole) compared.Keep(page);
            at = stop;
        }
    }
    pages.NoteChanged(changedOpen);
    return narrowed;
}

std::vector<DirtyRange> MemoryCore::withoutQuietOpen(std::vector<DirtyRange> ranges) {
    if (quietOpen.empty()) return ranges;
    std::ranges::sort(quietOpen, {}, &DirtyRange::address);
    std::vector<DirtyRange> kept;
    kept.reserve(ranges.size() + quietOpen.size());
    for (const auto& range : ranges) {
        auto cursor = range.address;
        const auto end = range.address + range.size;
        for (auto quiet = std::ranges::lower_bound(quietOpen, cursor, {}, &DirtyRange::address); quiet != quietOpen.end() && quiet->address < end; ++quiet) {
            if (quiet->address > cursor) kept.push_back({cursor, quiet->address - cursor});
            cursor = quiet->address + quiet->size;
        }
        if (cursor < end) kept.push_back({cursor, end - cursor});
    }
    quietOpen.clear();
    return kept;
}

void MemoryCore::NoteMirrorAhead(std::uint64_t address, std::uint64_t size) {
    if (size != 0u && address + size > address) pages.NoteMirrorAhead(address, size);
}

void MemoryCore::NoteStoredBeside(std::uint64_t address, std::uint64_t size) {
    if (size == 0u || address + size < address) return;
    const std::array<std::pair<std::uint64_t, std::uint64_t>, 1> range{{{address, address + size}}};
    NoteStoredBeside(range);
}

void MemoryCore::NoteStoredBeside(std::span<const std::pair<std::uint64_t, std::uint64_t>> stored) {
    if (CoreMutex::HeldByThisThread()) return;
    const auto isTracked = [&](std::uint64_t page) {
        const auto state = pages.StateOf(page);
        return state != PageState::Untracked && state != PageState::Reserved;
    };
    std::optional<MemoryCoreHold> lock;
    std::uint64_t held = 0;
    StoredIn* ranges = nullptr;
    for (const auto& [address, end] : stored) {
        for (auto page = address & ~(PageBytes - 1u); page < end; page += PageBytes) {
            if (!isTracked(page)) continue;
            if (!lock) {
                lock.emplace(mutex);
                compares.fetch_add(1, std::memory_order_acq_rel);
                if (!isTracked(page)) continue;
            }
            if (ranges == nullptr || held != page) {
                ranges = &landedInShared[page];
                held = page;
            }
            noteStoredIn(*ranges, static_cast<std::size_t>(std::max(page, address) - page), static_cast<std::size_t>(std::min(page + PageBytes, end) - page));
        }
    }
}

std::size_t MemoryCore::StoreParts(std::span<const StorePart> parts) {
    if (parts.empty() || CoreMutex::HeldByThisThread()) return 0u;
    auto& changes = Events::Shared();
    MemoryCoreHold lock(mutex);
    BeginViewWrite();
    std::size_t done = 0;
    while (done < parts.size()) {
        const auto page = parts[done].address & ~(PageBytes - 1u);
        if (written.Any(page, PageBytes) || !pages.NoGpuOwnedIn(page, PageBytes)) break;
        auto end = done;
        auto first = page + PageBytes;
        auto last = page;
        for (; end < parts.size() && (parts[end].address & ~(PageBytes - 1u)) == page; ++end) {
            first = std::min(first, parts[end].address);
            last = std::max(last, parts[end].address + parts[end].bytes.size());
        }
        changes.Note(first, last - first, 0u, "guest store");
        const auto state = pages.StateOf(page);
        auto* const ranges = state == PageState::Untracked || state == PageState::Reserved ? nullptr : &landedInShared[page];
        for (; done < end; ++done) {
            const auto& part = parts[done];
            const auto from = static_cast<std::size_t>(part.address - page);
            if (ranges != nullptr) noteStoredIn(*ranges, from, from + part.bytes.size());
            static_cast<void>(tryStoreGuest(reinterpret_cast<std::uintptr_t>(part.view), part.bytes.data(), part.bytes.size()));
        }
        changes.Note(first, last - first, 0u, "guest store");
    }
    EndViewWrite();
    return done;
}

bool MemoryCore::HoldsStoredBeside(std::uint64_t address, std::uint64_t size) {
    if (size == 0u || address + size < address) return false;
    std::vector<DirtyRange> stored;
    {
        MemoryCoreHold lock(mutex);
        const auto end = address + size;
        const auto collect = [&](std::uint64_t page, const auto& ranges) {
            for (const auto& [first, last] : ranges) {
                const auto begin = std::max(page + first, address);
                const auto stop = std::min(page + last, end);
                if (begin < stop) stored.push_back({begin, stop - begin});
            }
        };
        const auto firstPage = address & ~(PageBytes - 1u);
        if (landedInShared.size() < (end - firstPage) / PageBytes) {
            for (const auto& [page, ranges] : landedInShared) collect(page, ranges);
        } else {
            for (auto page = firstPage; page < end; page += PageBytes) {
                if (const auto found = landedInShared.find(page); found != landedInShared.end()) collect(page, found->second);
            }
        }
    }
    return std::ranges::any_of(stored, [&](const DirtyRange& range) { return !WithoutGpuWritten({&range, 1u}).empty(); });
}

void MemoryCore::TrackGpuShared(std::uint64_t address, std::uint64_t size) {
    if (size == 0) return;
    MemoryCoreHold lock(mutex);
    const std::uint64_t startPage = address & ~(PageBytes - 1u);
    const std::uint64_t endPage = (address + size + PageBytes - 1u) & ~(PageBytes - 1u);
    if (const auto marked = pages.MarkShared(startPage, endPage - startPage); marked != 0u) sharedPageCount.fetch_add(marked, std::memory_order_acq_rel);
    if (pages.AnyWatched()) {
        const std::array<std::pair<std::uint64_t, std::uint64_t>, 1> span{{{startPage, endPage - startPage}}};
        const auto watchedRuns = pages.WatchedRunsIn(span);
        if (!watchedRuns.empty()) {
            std::vector<DirtyRange> watchedRanges;
            std::vector<ProtectionChange> fallbackRearm;
            pollWatchedRuns(watchedRuns, watchedRanges, fallbackRearm);
            std::unordered_set<std::uint64_t> dirtyPages;
            for (const auto& range : watchedRanges) {
                const auto rangeBegin = range.address & ~(PageBytes - 1u);
                const auto rangeEnd = (range.address + range.size + PageBytes - 1u) & ~(PageBytes - 1u);
                for (std::uint64_t p = rangeBegin; p < rangeEnd; p += PageBytes) dirtyPages.insert(p);
            }
            std::vector<ProtectionChange> demote;
            for (const auto& [runAddress, runBytes] : watchedRuns) {
                for (std::uint64_t page = runAddress; page < runAddress + runBytes; page += PageBytes) {
                    if (dirtyPages.contains(page)) {
                        std::vector<ProtectionChange> ignored;
                        static_cast<void>(pages.HandleWrite(page, ignored));
                    } else if (!demote.empty() && demote.back().address + demote.back().size == page) {
                        demote.back().size += PageBytes;
                    } else {
                        demote.push_back({page, PageBytes, Protection::ReadOnly});
                    }
                }
                pages.ClearWatched(runAddress, runBytes);
            }
            if (!demote.empty()) protector.Apply(demote);
            if (!dirtyPages.empty()) {
                consumeEpoch.fetch_add(1, std::memory_order_release);
                writeFaultEpoch.fetch_add(1, std::memory_order_release);
            }
        }
    }
}

MemoryCore::SharedFaultCounts MemoryCore::SharedFaults() const {
    return {sharedFaults.load(std::memory_order_relaxed), sharedPageCount.load(std::memory_order_relaxed), comparedReads.load(std::memory_order_relaxed), lockedReads.load(std::memory_order_relaxed)};
}

void MemoryCore::closePages(std::span<const ProtectionChange> changes) {
    static_cast<void>(sharedImages());
    protector.Apply(changes);
}

void MemoryCore::keepSharedPreImage(std::uint64_t page) {
    if (!isSharedPage(page)) return;
    pages.AwaitOpenings(page, PageBytes);
    auto& images = sharedImages();
    if (images.contains(page) || !Protector::Readable(page)) return;
    std::vector<std::byte> image(PageBytes);
    if (!tryCopyGuest(page, image.data(), PageBytes)) return;
    images.emplace(page, std::move(image));
}

void MemoryCore::keepOpenedImage(std::uint64_t page) {
    if (!isSharedPage(page)) return;
    auto opened = std::make_unique<OpenedImage>();
    opened->page = page;
    opened->bytes.resize(PageBytes);
    const SideGate::Yielding capture(imageGate);
    if (!tryCopyGuest(page, opened->bytes.data(), PageBytes)) return;
    auto* const image = opened.release();
    image->next = openedImages.load(std::memory_order_relaxed);
    while (!openedImages.compare_exchange_weak(image->next, image, std::memory_order_seq_cst, std::memory_order_relaxed)) {
    }
}

MemoryCore::PageImages& MemoryCore::sharedImages() {
    if (openedImages.load(std::memory_order_acquire) == nullptr) return sharedPreImages;
    OpenedImage* oldest = nullptr;
    for (auto* newest = openedImages.exchange(nullptr, std::memory_order_acq_rel); newest != nullptr;) {
        auto* const next = newest->next;
        newest->next = oldest;
        oldest = newest;
        newest = next;
    }
    while (oldest != nullptr) {
        const std::unique_ptr<OpenedImage> opened(oldest);
        oldest = opened->next;
        sharedPreImages.try_emplace(opened->page, std::move(opened->bytes));
    }
    return sharedPreImages;
}

void MemoryCore::pollWatchedRuns(std::span<const DirtyRange> runs, std::vector<DirtyRange>& dirtyRanges, std::vector<ProtectionChange>& fallbackRearm, const ConsumeHooks& hooks) {
    if (runs.empty()) return;
#ifdef _WIN32
    static FastTls<std::vector<void*>> pageBufTls;
    auto& pageBuf = pageBufTls.Get();
    const auto frame = watchFrame.load(std::memory_order_relaxed);
    for (const auto& run : runs) {
        const auto maxPages = static_cast<std::size_t>(run.size / PageBytes);
        if (maxPages == 0u) continue;
        if (pageBuf.size() < maxPages) pageBuf.resize(maxPages);
        std::size_t count = maxPages;
        if (!GuestArena::GuestArenaCoreWatchPoll_nid_no_patch(run.address, run.size, pageBuf.data(), &count, true)) {
            dirtyRanges.push_back(run);
            if (hooks.takesRanges != nullptr) hooks.takesRanges(hooks.context, std::span<const DirtyRange>(&run, 1u));
            pages.ClearWatched(run.address, run.size);
            fallbackRearm.push_back({run.address, run.size, Protection::ReadOnly});
            continue;
        }
        if (count == 0u) continue;
        std::sort(pageBuf.begin(), pageBuf.begin() + static_cast<std::ptrdiff_t>(count));
        std::uint64_t runBegin = 0;
        std::uint64_t runEnd = 0;
        for (std::size_t index = 0; index < count; ++index) {
            const auto pageAddr = reinterpret_cast<std::uintptr_t>(pageBuf[index]) & ~(PageBytes - 1u);
            pages.NoteWatchedWrite(pageAddr / PageBytes, frame);
            if (runEnd == 0u) {
                runBegin = pageAddr;
                runEnd = pageAddr + PageBytes;
            } else if (pageAddr == runEnd) {
                runEnd += PageBytes;
            } else if (pageAddr > runEnd) {
                dirtyRanges.push_back({runBegin, runEnd - runBegin});
                runBegin = pageAddr;
                runEnd = pageAddr + PageBytes;
            }
        }
        if (runEnd > runBegin) dirtyRanges.push_back({runBegin, runEnd - runBegin});
    }
#else
    static_cast<void>(runs);
    static_cast<void>(dirtyRanges);
    static_cast<void>(fallbackRearm);
    static_cast<void>(hooks);
#endif
}

void MemoryCore::tryPromoteToWatch(std::vector<ProtectionChange>& changes) {
    if (!writeWatchEnabled() || changes.empty()) return;
#ifdef _WIN32
    const auto frame = watchFrame.load(std::memory_order_relaxed);
    std::size_t kept = 0;
    bool anyWatched = false;
    for (std::size_t index = 0; index < changes.size(); ++index) {
        const auto& change = changes[index];
        bool hasShared = false;
        if (anySharedPage() && change.protection == Protection::ReadOnly && change.size != 0u) {
            const std::uint64_t startPage = change.address & ~(PageBytes - 1u);
            const std::uint64_t stopPage = (change.address + change.size + PageBytes - 1u) & ~(PageBytes - 1u);
            for (std::uint64_t page = startPage; page < stopPage; page += PageBytes) {
                if (isSharedPage(page)) {
                    hasShared = true;
                    break;
                }
            }
        }
        if (!hasShared && change.protection == Protection::ReadOnly && change.size != 0u && GuestArena::GuestArenaCoreWatchReset_nid_no_patch(change.address, change.size)) {
            pages.MarkWatched(change.address, change.size, frame);
            anyWatched = true;
            continue;
        }
        if (kept != index) changes[kept] = change;
        ++kept;
    }
    if (anyWatched) writeFaultEpoch.fetch_add(1, std::memory_order_release);
    changes.resize(kept);
#else
    static_cast<void>(changes);
#endif
}

void MemoryCore::MarkGpuOwned(std::uint64_t address, std::uint64_t size) {
    MemoryCoreHold lock(mutex);
    std::vector<DirtyRange> watchedRuns;
    if (pages.HasWatchedIn(address, size)) {
        const std::array<std::pair<std::uint64_t, std::uint64_t>, 1> span{{{address, size}}};
        watchedRuns = pages.WatchedRunsIn(span);
    }
    readableGen.fetch_add(1, std::memory_order_release);
    protector.Apply(pages.MarkGpuOwned(address, size));
    if (!watchedRuns.empty()) {
        std::vector<DirtyRange> watchedRanges;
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
    }
}

}
