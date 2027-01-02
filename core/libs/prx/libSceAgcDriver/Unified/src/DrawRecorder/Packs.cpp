#include "prx/libSceAgcDriver/Unified/src/DrawRecorder/Recorder.hpp"

namespace AgcDriver::Unified::Record {

namespace {

inline bool DrawRecorder::takePackBit(std::span<std::uint64_t> bits, std::uint32_t index) {
    auto& word = bits[index / 64u];
    const auto bit = std::uint64_t{1} << (index % 64u);
    return (std::exchange(word, word | bit) & bit) == 0u;
}

inline void DrawRecorder::renewPack(Hand& hand, const DrawPacks::Pack& pack, std::uint32_t end, std::uint64_t renewFloor, bool eventsChanged) {
    auto& use = *hand.packUse;
    if (use.renewed >= end) return;
    const auto held = ring->Bytes();
    const auto& corePages = MemoryCore::Get().Pages();
    auto& events = Events::Shared();
    const auto isQuiet = [&](std::uint8_t page) {
        return (use.quietRenewPages[page / 64u] >> (page % 64u) & 1u) != 0u;
    };
    const auto isDirty = [&](std::uint8_t page) {
        return (use.dirtyRenewPages[page / 64u] >> (page % 64u) & 1u) != 0u;
    };
    bool wrote = false;
    for (; use.renewed < end; ++use.renewed) {
        const auto& constant = pack.constants[use.renewed];
        if (constant.device == 0u) continue;
        if (!packCopyHolds(hand, pack, constant)) {
            use.renewedWhole = false;
            continue;
        }
        bool allQuiet = constant.pageRefsCount != 0u;
        bool anyDirty = false;
        for (std::uint8_t i = 0; i < constant.pageRefsCount; ++i) {
            const auto page = pack.constantPages[constant.pageRefsBegin + i];
            if (!isQuiet(page)) allQuiet = false;
            if (isDirty(page)) {
                anyDirty = true;
                allQuiet = false;
                break;
            }
        }
        if (allQuiet) continue;
        if (!anyDirty) {
            const std::array<std::pair<std::uint64_t, std::uint64_t>, 1> constSpan{{{constant.address, constant.bytes}}};
            const bool copiedQuiet = (pack.unquietConstants[use.renewed / 64u].load(std::memory_order_acquire) >> (use.renewed % 64u) & 1u) == 0u;
            const bool checked = renewFloor != 0u && corePages.AlreadyCheckedIn(constSpan, renewFloor, 32u, copiedQuiet);
            const bool constQuiet = checked || (copiedQuiet && corePages.QuietIn(constant.address, constant.bytes));
            if (constQuiet && (!eventsChanged || !events.ChangedSincePrecise(constant.address, constant.bytes, pack.stamp, 0u))) continue;
        }
        std::memcpy(held.data() + (constant.device - ringAddress), reinterpret_cast<const void*>(static_cast<std::uintptr_t>(constant.address)), constant.bytes);
        ++packCounts.renewed;
        wrote = true;
    }
    if (wrote) std::atomic_thread_fence(std::memory_order_release);
}

inline bool DrawRecorder::packPageCurrent(const Graphics::Recorder& recorder, const DrawPacks::Span& page, std::uint64_t stamp, bool checkPendingWrites, bool checkEvents) {
    const auto& pages = MemoryCore::Get().Pages();
    return pages.NoGpuOwnedOrWrittenIn(page.address, page.bytes) && !gpuPending(page.address, page.bytes) && (!checkPendingWrites || !recorder.PendingWriteOverlaps(page.address, static_cast<std::size_t>(page.bytes))) &&
        (!checkEvents || !Events::Shared().StoredSince(page.address, page.bytes, stamp));
}

inline bool DrawRecorder::packCopyHolds(const Hand& hand, const DrawPacks::Pack& pack, const DrawPacks::Constant& constant) const {
    if (constant.device == 0u) return false;
    const auto changed = [&](std::uint8_t page) { return (hand.packUse->changedPages[page / 64u] >> (page % 64u) & 1u) != 0u; };
    for (std::uint8_t i = 0; i < constant.pageRefsCount; ++i) {
        if (changed(pack.constantPages[constant.pageRefsBegin + i])) return false;
    }
    return true;
}

inline void DrawRecorder::askPackConstant(Hand& hand, const DrawPacks::Constant& constant, PackPlace& place) {
    using DrawChain::Level;
    place = {};
    DrawChain::Served served;
    if (constant.bytes > DrawInputs::KnownCopyLimitBytes || (constant.owned && (hand.chainRanges.Find(constant.address, constant.bytes, served) || constantClean(constant.address, constant.bytes)))) place.ask = askChain(hand, constant.address, constant.bytes, Level::Served);
    else if (!hand.chainRanges.Holds(constant.address, constant.bytes, Level::Ordered)) static_cast<void>(askChain(hand, constant.address, constant.bytes, Level::Ordered));
}

inline void DrawRecorder::verifyPackPart(Hand& hand, const Context& context, Graphics::Recorder& recorder, std::size_t begin, std::size_t end) {
    if (end - begin < 2u) return;
    const auto middle = begin + (end - begin) / 2u;
    for (const auto& [from, to] : {std::pair{begin, middle}, std::pair{middle, end}}) {
        hand.chainWanted.assign(hand.packWanted.begin() + static_cast<std::ptrdiff_t>(from), hand.packWanted.begin() + static_cast<std::ptrdiff_t>(to));
        hand.chainPairs.clear();
        if (verifyChain(hand, context, recorder) == DrawChain::Miss::None) hand.chainOwed.insert(hand.chainOwed.end(), hand.chainPairs.begin(), hand.chainPairs.end());
        else verifyPackPart(hand, context, recorder, from, to);
    }
}

inline bool DrawRecorder::collectBlockExactReads(Hand& hand, const DrawPacks::Pack& pack, std::uint32_t fromDraw, std::uint32_t sourceIndex, std::uint32_t last, bool includeDecodeReads) const {
    hand.chainExact.clear();
    const auto addDraw = [&](const Resolve::ResolvedDraw& draw) {
        const auto limit = std::min(draw.imageBegin, draw.uses.size());
        for (std::size_t index = 0; index < limit; ++index) {
            const auto& use = draw.uses[index];
            if (use.size != 0u && !use.write && (index < draw.targetBegin || index >= draw.targetEnd)) hand.chainExact.emplace_back(use.address, use.size);
        }
        if (includeDecodeReads) hand.chainExact.insert(hand.chainExact.end(), draw.decodeReads.begin(), draw.decodeReads.end());
    };
    if (fromDraw == sourceIndex && last == sourceIndex) {
        if (hand.packReader == nullptr) return false;
        addDraw(*hand.packReader);
        return true;
    }
    if (fromDraw != sourceIndex || hand.packRun.size() <= last - fromDraw) return false;
    for (std::uint32_t offset = 0u; offset <= last - fromDraw; ++offset) {
        const auto& item = hand.packRun[offset];
        if (item.pack != &pack || item.packDraw != fromDraw + offset || item.draw == nullptr || *item.draw == nullptr) return false;
    }
    for (std::uint32_t offset = 0u; offset <= last - fromDraw; ++offset) addDraw(**hand.packRun[offset].draw);
    return true;
}

inline std::optional<DrawPacks::BlockStop> DrawRecorder::holdBlock(Hand& hand, const Graphics::Recorder& recorder, const DrawPacks::Pack& pack, std::uint32_t fromDraw, std::uint32_t sourceIndex, std::uint32_t last, std::span<const DrawPacks::GuestRange> ranges, std::span<const DrawPacks::GuestRange> reads, bool commit) {
    using DrawPacks::BlockStop;
    auto& use = *hand.packUse;
    if (ranges.empty() && !use.besideGhosts && !use.besideUnsaved && !use.besideFeedback) return std::nullopt;
    bool nextBesideFeedback = use.besideFeedback;
    if (!hand.computes && (use.besideFeedback || (!ranges.empty() && RecordPlans::PassFeedback(true, ranges, passTargets)))) {
        if (!collectBlockExactReads(hand, pack, fromDraw, sourceIndex, last, true)) return BlockStop::Feedback;
        for (auto& [address, bytes] : hand.chainExact) bytes += address;
        if (RecordPlans::PassFeedback(true, hand.chainExact, passTargets)) return BlockStop::Feedback;
        nextBesideFeedback = true;
    }
    bool nextBesideGhosts = use.besideGhosts;
    bool nextBesideUnsaved = use.besideUnsaved;
    if (!pendingGhosts.empty()) {
        bool hitsGhost = use.besideGhosts;
        if (!hitsGhost && !ranges.empty()) {
            hand.chainSpans.clear();
            for (const auto& [begin, end] : ranges) hand.chainSpans.emplace_back(begin, end - begin);
            hitsGhost = pendingGhostsOverlap(hand.chainSpans);
        }
        if (hitsGhost) {
            if (!collectBlockExactReads(hand, pack, fromDraw, sourceIndex, last, true) || pendingGhostsOverlap(hand.chainExact)) return BlockStop::Ghosts;
            nextBesideGhosts = true;
        }
    }
    if (!reads.empty() || use.besideUnsaved) {
        bool hitsRecord = use.besideUnsaved;
        if (!hitsRecord) {
            refreshTapeDepth();
            hitsRecord = !RecordPlans::PreClear(*Resolve::Surfaces(), tapeRun.depth, reads, {}) && readsUnsaved(reads);
        }
        if (hitsRecord) {
            if (!collectBlockExactReads(hand, pack, fromDraw, sourceIndex, last, false) || readsUnsaved(hand.chainExact)) return BlockStop::Records;
            nextBesideUnsaved = true;
        }
    }
    if (!ranges.empty()) {
        if (RouteMemory::PublishesInFlight()) RouteMemory::AwaitPublishesOver(ranges);
        if (RouteMemory::UploadsPendingNowOverlappingRanges(ranges)) return BlockStop::Uploads;
        if (queuedStoresTouch(recorder, ranges)) return BlockStop::Stores;
    }
    if (commit) {
        use.besideFeedback = nextBesideFeedback;
        use.besideGhosts = nextBesideGhosts;
        use.besideUnsaved = nextBesideUnsaved;
    }
    return std::nullopt;
}

inline void DrawRecorder::setPackBits(std::span<std::uint64_t> bits, std::uint32_t first, std::uint32_t end) {
    for (auto at = first; at < end;) {
        const auto count = std::min(end - at, 64u - at % 64u);
        bits[at / 64u] |= (count == 64u ? ~std::uint64_t{0} : (std::uint64_t{1} << count) - 1u) << (at % 64u);
        at += count;
    }
}

inline std::optional<DrawRecorder::AnsweredRange> DrawRecorder::answeredThrough(const Hand& hand, const DrawPacks::Pack& pack, std::uint32_t index, std::uint32_t last) {
    const auto& use = *hand.packUse;
    if (use.mixed || use.failed || (use.older && !use.renews) || use.runDraws > index || !DrawPacks::AnswersBlocks()) return std::nullopt;
    const auto answered = pack.answered.load(std::memory_order_acquire);
    const auto floor = MemoryCore::Get().BusyCheckFloor();
    if ((answered >> index & 1u) == 0u) {
        ++packCounts.unanswered;
        return std::nullopt;
    }
    if (pack.removals != hand.chainScope.removals) {
        ++packCounts.answersOutdated;
        return std::nullopt;
    }
    bool staleSettled = false;
    for (auto draw = use.runDraws; draw <= last; ++draw) {
        if ((answered >> draw & 1u) == 0u) {
            if (draw > index) return AnsweredRange{draw - 1u, staleSettled};
            ++packCounts.unanswered;
            return std::nullopt;
        }
        if (pack.answers[draw].settled < floor) staleSettled = true;
    }
    return AnsweredRange{last, staleSettled};
}

inline void DrawRecorder::seeBlock(Hand& hand, const PackedDraw& source, const SeenBlock& block) {
    if (hand.computes) return;
    hand.seenBlocks.push_back(block);
    if (source.owner != nullptr) hand.seenBlocks.back().pack = *source.owner;
    else hand.seenBlocks.back().pack = std::shared_ptr<const DrawPacks::Pack>(std::shared_ptr<const void>(), source.pack);
    if (source.owner == nullptr) settleSeen(hand);
}

inline void DrawRecorder::settleSeen(Hand& hand) {
    for (const auto& block : hand.seenBlocks) {
        for (auto at = block.runsFrom; at < block.runsTo; ++at) hand.chainRanges.See(block.pack->ranges[at].first, block.pack->ranges[at].second - block.pack->ranges[at].first);
        for (auto at = block.pagesFrom; at < block.pagesTo; ++at) hand.chainRanges.See(block.pack->pages[at].address, block.pack->pages[at].bytes);
    }
    hand.seenBlocks.clear();
}

inline bool DrawRecorder::askAnswered(Hand& hand, const Context& context, Graphics::Recorder& recorder, const PackedDraw& source, std::uint32_t& last, std::uint32_t pagesFrom, bool staleSettled) {
    constexpr auto Page = DrawPacks::Page;
    static constexpr DrawPacks::Draw None{};
    const auto& pack = *source.pack;
    auto& use = *hand.packUse;
    const auto& from = use.runDraws != 0u ? pack.draws[use.runDraws - 1u] : None;
    const BlockSeen before{use.answeredSpans, use.answeredConstants};
    const auto holdAt = [&](std::uint32_t endDraw, bool commit) {
        const auto& endEntry = pack.draws[endDraw];
        const auto endRanges = std::span(pack.ranges).subspan(from.runsEnd, endEntry.runsEnd - from.runsEnd);
        const auto endReads = std::span(pack.readRuns).subspan(from.readRunsEnd, endEntry.readRunsEnd - from.readRunsEnd);
        return holdBlock(hand, recorder, pack, use.runDraws, source.index, endDraw, endRanges, endReads, commit);
    };
    std::optional<BlockSeen> seen;
    const auto tryEnd = [&](std::uint32_t endDraw, bool& stoppedAtHold) -> std::optional<DrawPacks::BlockStop> {
        stoppedAtHold = false;
        const auto& endEntry = pack.draws[endDraw];
        hand.packSpans.clear();
        hand.packCopies.clear();
        hand.packConstants.clear();
        bool mayTouchSeen = staleSettled || use.changed;
        if (!mayTouchSeen) {
            for (auto draw = source.index; draw <= endDraw; ++draw) {
                if (pack.answers[draw].leavesInputs || pack.answers[draw].leavesConstants) {
                    mayTouchSeen = true;
                    break;
                }
            }
        }
        seen.reset();
        if (mayTouchSeen) seen.emplace(BlockSeen{use.askedSpans, use.askedConstants});
        setPackBits(use.answeredSpans, from.spansEnd, endEntry.spansEnd);
        setPackBits(use.answeredConstants, from.constantsEnd, endEntry.constantsEnd);
        auto stop = askOpen(hand, context, recorder, source, endDraw, seen ? &*seen : nullptr, staleSettled);
        if (!stop) {
            stop = holdAt(endDraw, true);
            if (stop) stoppedAtHold = true;
        }
        if (!stop && !hand.blockDecodes.empty() && !ResidencyService::Get().UnmappedPagesIn(hand.blockDecodes).empty()) stop = DrawPacks::BlockStop::Unmapped;
        return stop;
    };
    bool stoppedAtHold = false;
    auto stop = tryEnd(last, stoppedAtHold);
    if (stop && stoppedAtHold && last > source.index && use.runDraws == source.index) {
        const auto passesPrefix = [&](std::uint32_t endDraw) {
            const auto& endEntry = pack.draws[endDraw];
            const auto endRanges = std::span(pack.ranges).subspan(from.runsEnd, endEntry.runsEnd - from.runsEnd);
            if (*stop == DrawPacks::BlockStop::Uploads) return !RouteMemory::UploadsPendingNowOverlappingRanges(endRanges);
            if (*stop == DrawPacks::BlockStop::Stores) return !queuedStoresTouch(recorder, endRanges);
            return !holdAt(endDraw, false).has_value();
        };
        if (passesPrefix(source.index)) {
            std::uint32_t lo = source.index;
            std::uint32_t hi = last - 1u;
            while (lo < hi) {
                const auto mid = lo + (hi - lo + 1u) / 2u;
                if (passesPrefix(mid)) lo = mid;
                else hi = mid - 1u;
            }
            use.answeredSpans = before.spans;
            use.answeredConstants = before.constants;
            last = lo;
            stop = tryEnd(last, stoppedAtHold);
        }
    }
    if (stop) {
        ++packCounts.stops[static_cast<std::size_t>(*stop)];
        use.answeredSpans = before.spans;
        use.answeredConstants = before.constants;
        return false;
    }
    const auto& to = pack.draws[last];
    const auto ranges = std::span(pack.ranges).subspan(from.runsEnd, to.runsEnd - from.runsEnd);
    if (seen) {
        use.askedSpans = seen->spans;
        use.askedConstants = seen->constants;
    }
    hand.chainSpans.clear();
    noteInputCopies(hand, pack, recorder, false);
    for (auto at = from.spansEnd; at < to.spansEnd; ++at) {
        if (!answersSpan(use, pack, at)) continue;
        const auto& span = pack.spans[at];
        const auto first = span.address & ~(Page - 1u);
        const auto end = (span.address + span.bytes + Page - 1u) & ~(Page - 1u);
        hand.chainSpans.emplace_back(first, end);
    }
    if (!hand.chainSpans.empty()) recorder.NotePendingReads(hand.chainSpans, Graphics::Recorder::ReadKind::DrawInput);
    seeBlock(hand, source, {nullptr, from.runsEnd, to.runsEnd, pagesFrom, use.pages});
    hand.chainOwed.insert(hand.chainOwed.end(), ranges.begin(), ranges.end());
    use.runs = to.runsEnd;
    use.runDraws = last + 1u;
    use.NoteAsked(source.index, last);
    ++packCounts.answered;
    if (!hand.packConstants.empty()) ++packCounts.answeredConstants;
    return true;
}

inline bool DrawRecorder::holdsGpuResults(const Graphics::Recorder& recorder, std::uint64_t address, std::uint64_t bytes) const {
    const auto& pages = MemoryCore::Get().Pages();
    return !pages.NoGpuOwnedOrWrittenIn(address, bytes) || gpuPending(address, bytes) || recorder.PendingWriteOverlaps(address, static_cast<std::size_t>(bytes));
}

inline std::optional<DrawPacks::BlockStop> DrawRecorder::askRun(Hand& hand, const Graphics::Recorder& recorder, const DrawPacks::Run& run) {
    const auto bytes = run.end - run.begin;
    if (run.settles && !chainClean(run.begin, bytes, true)) {
        if (holdsGpuResults(recorder, run.begin, bytes)) {
            if (run.reads) return DrawPacks::BlockStop::Changed;
            const auto& pages = MemoryCore::Get().Pages();
            const bool liveGpu = !pages.NoGpuOwnedIn(run.begin, bytes) || gpuPending(run.begin, bytes) || recorder.PendingWriteOverlaps(run.begin, static_cast<std::size_t>(bytes));
            if (!liveGpu) {
                const std::array<std::pair<std::uint64_t, std::uint64_t>, 1> span{{{run.begin, bytes}}};
                if (!pages.NoDirtyIn(span, CleanConsumePageLimit)) hand.blockChanged.emplace_back(run.begin, bytes);
            }
        } else {
            hand.blockChanged.emplace_back(run.begin, bytes);
        }
    }
    if (run.decodes) hand.blockDecodes.emplace_back(run.begin, bytes);
    return std::nullopt;
}

inline void DrawRecorder::takeChangedRuns(Hand& hand) {
    if (hand.blockChanged.empty()) return;
    packCounts.taken += hand.blockChanged.size();
    static_cast<void>(RouteMemory::ConsumeIn(hand.blockChanged, nullptr, MemoryCore::Get().BusyCheckFloor()));
}

inline std::optional<DrawPacks::BlockStop> DrawRecorder::listBlock(Hand& hand, const Graphics::Recorder& recorder, std::span<const DrawPacks::Run> runs) {
    hand.chainPairs.clear();
    hand.chainReads.clear();
    hand.blockDecodes.clear();
    hand.blockChanged.clear();
    for (const auto& run : runs) {
        if (const auto stop = askRun(hand, recorder, run)) return stop;
        hand.chainPairs.emplace_back(run.begin, run.end);
        if (run.reads) hand.chainReads.emplace_back(run.begin, run.end - run.begin);
    }
    takeChangedRuns(hand);
    return std::nullopt;
}

inline DrawChain::Served DrawRecorder::mirrorPlaceOf(const Context& context, std::uint64_t address, std::uint64_t bytes) {
    constexpr auto Page = DrawPacks::Page;
    const auto first = address & ~(Page - 1u);
    const auto end = (address + bytes + Page - 1u) & ~(Page - 1u);
    RouteMemory::OwnedSpan span;
    if (!RouteMemory::ServeOwned(context, first, end - first, &span) || span.address == 0u) return {};
    return {span.address + (address - first), span.handle, address - span.origin};
}

inline bool DrawRecorder::placeConstants(Hand& hand, const Context& context, const DrawPacks::Pack& pack, const DrawPacks::Draw& entry, std::span<std::uint64_t> asked) {
    auto& use = *hand.packUse;
    for (auto at = entry.knownBegin; at < packKnownEnd(hand, entry); ++at) {
        const auto place = pack.known[at].constant;
        const auto& constant = pack.constants[place];
        if (packCopyHolds(hand, pack, constant) || answersConstant(use, pack, place) || !takePackBit(asked, place)) continue;
        use.places[place] = {};
        if (constant.bytes > DrawInputs::KnownCopyLimitBytes || (constant.owned && constantClean(constant.address, constant.bytes))) {
            const auto found = mirrorPlaceOf(context, constant.address, constant.bytes);
            if (found.handle == 0u) return false;
            use.places[place].device = found.device;
            ++chainCounts.knownServed;
        }
        hand.packConstants.push_back(place);
    }
    return true;
}

inline std::optional<DrawPacks::BlockStop> DrawRecorder::placeInputs(Hand& hand, const Context& context, const Graphics::Recorder& recorder, const DrawPacks::Pack& pack, std::uint32_t first, std::uint32_t end, std::span<std::uint64_t> asked) {
    using DrawPacks::BlockStop;
    auto& use = *hand.packUse;
    for (auto at = first; at < end; ++at) {
        const auto place = pack.inputs[at].span;
        if (answersSpan(use, pack, place) || !takePackBit(asked, place)) continue;
        const auto& span = pack.spans[place];
        if (span.aliased) return BlockStop::Aliased;
        if (span.bytes <= DrawInputs::InputCopyLimitBytes && !chainClean(span.address, span.bytes, true)) {
            if (!holdsGpuResults(recorder, span.address, span.bytes)) {
                if (!rangeReadableCached(span.address, span.bytes)) return BlockStop::Input;
                hand.packCopies.push_back(place);
                continue;
            }
            const auto& pages = MemoryCore::Get().Pages();
            const bool liveGpu = !pages.NoGpuOwnedIn(span.address, span.bytes) || gpuPending(span.address, span.bytes) || recorder.PendingWriteOverlaps(span.address, static_cast<std::size_t>(span.bytes));
            if (!liveGpu) {
                const std::array<std::pair<std::uint64_t, std::uint64_t>, 1> checkSpan{{{span.address, span.bytes}}};
                if (!pages.NoDirtyIn(checkSpan, CleanConsumePageLimit)) static_cast<void>(RouteMemory::ConsumeIn(checkSpan, nullptr, MemoryCore::Get().BusyCheckFloor()));
            }
        }
        use.served[place] = mirrorPlaceOf(context, span.address, span.bytes);
        if (use.served[place].handle == 0u) return BlockStop::Place;
        hand.packSpans.push_back(place);
    }
    return std::nullopt;
}

inline std::optional<DrawPacks::BlockStop> DrawRecorder::placeBlockMemory(Hand& hand, const Context& context, const Graphics::Recorder& recorder, const DrawPacks::Pack& pack, std::uint32_t index, std::uint32_t last, BlockSeen& seen) {
    const auto& to = pack.draws[last];
    if (const auto stop = placeInputs(hand, context, recorder, pack, pack.draws[index].inputsBegin, to.inputsBegin + to.vertexCount + (to.indexed ? 1u : 0u), seen.spans)) return stop;
    for (auto draw = index; draw <= last; ++draw) {
        if (!placeConstants(hand, context, pack, pack.draws[draw], seen.constants)) return DrawPacks::BlockStop::Place;
    }
    return std::nullopt;
}

inline std::optional<DrawPacks::BlockStop> DrawRecorder::askOpen(Hand& hand, const Context& context, const Graphics::Recorder& recorder, const PackedDraw& source, std::uint32_t last, BlockSeen* seen, bool staleSettled) {
    static constexpr DrawPacks::Draw None{};
    const auto& pack = *source.pack;
    auto& use = *hand.packUse;
    hand.blockDecodes.clear();
    hand.blockChanged.clear();
    const auto openFrom = use.runDraws != 0u ? pack.answers[use.runDraws - 1u].openRunsEnd : 0u;
    const auto openEnd = pack.answers[last].openRunsEnd;
    if (staleSettled) {
        const auto& from = use.runDraws != 0u ? pack.draws[use.runDraws - 1u] : None;
        const auto& to = pack.draws[last];
        auto& core = MemoryCore::Get();
        const auto& pages = core.Pages();
        const auto floor = core.BusyCheckFloor();
        bool batchSettled = false;
        if (floor != 0u) {
            hand.chainSpans.clear();
            for (auto at = from.runsEnd; at < to.runsEnd; ++at) {
                const auto& run = pack.runs[at];
                if (run.settles) hand.chainSpans.emplace_back(run.begin, run.end - run.begin);
            }
            batchSettled = hand.chainSpans.empty() || (pages.AlreadyCheckedIn(hand.chainSpans, floor, CleanConsumePageLimit, true, true) && core.BusyCheckFloor() == floor);
        }
        if (!batchSettled) {
            for (auto at = from.runsEnd; at < to.runsEnd; ++at) {
                const auto& run = pack.runs[at];
                if (!run.settles) continue;
                const auto bytes = run.end - run.begin;
                const std::array<std::pair<std::uint64_t, std::uint64_t>, 1> runSpan{{{run.begin, bytes}}};
                if (floor != 0u && pages.AlreadyCheckedIn(runSpan, floor, CleanConsumePageLimit, true, true) && core.BusyCheckFloor() == floor) continue;
                if (pages.QuietIn(run.begin, bytes)) continue;
                if (holdsGpuResults(recorder, run.begin, bytes)) {
                    if (run.reads) return DrawPacks::BlockStop::Changed;
                    const bool liveGpu = !pages.NoGpuOwnedIn(run.begin, bytes) || gpuPending(run.begin, bytes) || recorder.PendingWriteOverlaps(run.begin, static_cast<std::size_t>(bytes));
                    if (!liveGpu) {
                        if (!pages.NoDirtyIn(runSpan, CleanConsumePageLimit)) hand.blockChanged.emplace_back(run.begin, bytes);
                    }
                } else {
                    hand.blockChanged.emplace_back(run.begin, bytes);
                }
            }
        }
        for (auto at = openFrom; at < openEnd; ++at) {
            const auto& run = pack.runs[pack.openRuns[at]];
            if (run.decodes) hand.blockDecodes.emplace_back(run.begin, run.end - run.begin);
        }
        takeChangedRuns(hand);
        packCounts.openRuns += to.runsEnd - from.runsEnd;
    } else {
        for (auto at = openFrom; at < openEnd; ++at) {
            if (const auto stop = askRun(hand, recorder, pack.runs[pack.openRuns[at]])) return stop;
        }
        takeChangedRuns(hand);
        packCounts.openRuns += openEnd - openFrom;
    }
    if (seen == nullptr) return std::nullopt;
    std::array<std::uint64_t, (DrawPacks::Pack::Spans + 63u) / 64u> checkedSpans{};
    std::array<std::uint64_t, (DrawPacks::Pack::Constants + 63u) / 64u> checkedConstants{};
    for (auto draw = source.index; draw <= last; ++draw) {
        const auto& entry = pack.draws[draw];
        const auto& answer = pack.answers[draw];
        if (staleSettled && answer.hasSmallPlacedInputs) {
            for (auto at = entry.inputsBegin; at < entry.inputsBegin + entry.vertexCount + (entry.indexed ? 1u : 0u); ++at) {
                const auto place = pack.inputs[at].span;
                if (!answersSpan(use, pack, place) || !takePackBit(checkedSpans, place)) continue;
                const auto& span = pack.spans[place];
                if (span.bytes <= DrawInputs::InputCopyLimitBytes && !chainClean(span.address, span.bytes, true)) {
                    if (holdsGpuResults(recorder, span.address, span.bytes)) {
                        const auto& pages = MemoryCore::Get().Pages();
                        const bool liveGpu = !pages.NoGpuOwnedIn(span.address, span.bytes) || gpuPending(span.address, span.bytes) || recorder.PendingWriteOverlaps(span.address, static_cast<std::size_t>(span.bytes));
                        if (!liveGpu) {
                            const std::array<std::pair<std::uint64_t, std::uint64_t>, 1> checkSpan{{{span.address, span.bytes}}};
                            if (!pages.NoDirtyIn(checkSpan, CleanConsumePageLimit)) static_cast<void>(RouteMemory::ConsumeIn(checkSpan, nullptr, MemoryCore::Get().BusyCheckFloor()));
                        }
                    } else {
                        use.answeredSpans[place / 64u] &= ~(std::uint64_t{1} << (place % 64u));
                    }
                }
            }
        }
        if (answer.leavesInputs || (staleSettled && answer.hasSmallPlacedInputs)) {
            if (const auto stop = placeInputs(hand, context, recorder, pack, entry.inputsBegin, entry.inputsBegin + entry.vertexCount + (entry.indexed ? 1u : 0u), seen->spans)) return stop;
        }
        if (staleSettled && answer.hasSmallPlacedConstants) {
            for (auto at = entry.knownBegin; at < entry.copiedBegin; ++at) {
                const auto place = pack.known[at].constant;
                if (!answersConstant(use, pack, place) || !takePackBit(checkedConstants, place)) continue;
                const auto& constant = pack.constants[place];
                if (constant.bytes <= DrawInputs::KnownCopyLimitBytes && !constantClean(constant.address, constant.bytes)) {
                    use.answeredConstants[place / 64u] &= ~(std::uint64_t{1} << (place % 64u));
                }
            }
        }
        if ((use.changed || answer.leavesConstants || (staleSettled && answer.hasSmallPlacedConstants)) && !placeConstants(hand, context, pack, entry, seen->constants)) return DrawPacks::BlockStop::Place;
    }
    return std::nullopt;
}

inline void DrawRecorder::noteInputCopies(Hand& hand, const DrawPacks::Pack& pack, Graphics::Recorder& recorder, bool flushReads) {
    constexpr auto Page = DrawPacks::Page;
    auto& use = *hand.packUse;
    if (flushReads) hand.chainSpans.clear();
    for (const auto place : hand.packSpans) {
        const auto& span = pack.spans[place];
        const auto first = span.address & ~(Page - 1u);
        const auto end = (span.address + span.bytes + Page - 1u) & ~(Page - 1u);
        hand.chainSpans.emplace_back(first, end);
    }
    if (flushReads && !hand.chainSpans.empty()) recorder.NotePendingReads(hand.chainSpans, Graphics::Recorder::ReadKind::DrawInput);
    for (const auto place : hand.packCopies) {
        const auto copy = copyChangedInput(hand, pack.spans[place].address, pack.spans[place].bytes, recorder.CompletedThrough());
        use.served[place] = copy.value_or(DrawChain::Served{});
        use.failed = use.failed || !copy.has_value();
    }
}

inline bool DrawRecorder::askBlock(Hand& hand, const Context& context, Graphics::Recorder& recorder, const DrawPacks::Pack& pack, std::uint32_t index, std::uint32_t last) {
    auto& use = *hand.packUse;
    const auto runsEnd = std::max(use.runs, pack.draws[last].runsEnd);
    const auto runs = std::span(pack.runs).subspan(use.runs, runsEnd - use.runs);
    BlockSeen seen{use.askedSpans, use.askedConstants};
    hand.packSpans.clear();
    hand.packCopies.clear();
    hand.packConstants.clear();
    auto stop = listBlock(hand, recorder, runs);
    if (!stop) stop = placeBlockMemory(hand, context, recorder, pack, index, last, seen);
    if (!stop) stop = holdBlock(hand, recorder, pack, use.runDraws, index, last, hand.chainPairs, hand.chainReads);
    if (!stop && !hand.blockDecodes.empty() && !ResidencyService::Get().UnmappedPagesIn(hand.blockDecodes).empty()) stop = DrawPacks::BlockStop::Unmapped;
    if (stop) {
        ++packCounts.stops[static_cast<std::size_t>(*stop)];
        hand.chainPairs.clear();
        return false;
    }
    use.askedSpans = seen.spans;
    use.askedConstants = seen.constants;
    use.runs = runsEnd;
    use.runDraws = std::max(use.runDraws, last + 1u);
    noteInputCopies(hand, pack, recorder);
    for (const auto& run : runs) hand.chainRanges.See(run.begin, run.end - run.begin);
    hand.chainOwed.insert(hand.chainOwed.end(), hand.chainPairs.begin(), hand.chainPairs.end());
    use.NoteAsked(index, last);
    ++packCounts.whole;
    packCounts.wholeRanges += runs.size();
    return true;
}

inline void DrawRecorder::askPack(Hand& hand, const Context& context, Graphics::Recorder& recorder, const PackedDraw& source) {
    using DrawChain::Level;
    using DrawChain::Miss;
    const auto& pack = *source.pack;
    const auto index = source.index;
    auto& use = *hand.packUse;
    const auto ready = pack.ready.load(std::memory_order_acquire);
    const bool steps = hand.computes || recorder.PassHoldsWrites();
    auto last = index;
    while (!use.alone && last + 1u < ready && !use.Asked(last + 1u) && (!steps || pack.draws[last + 1u].step == pack.draws[index].step)) ++last;
    ++packCounts.checks;
    const auto answered = answeredThrough(hand, pack, index, last);
    if (answered) last = answered->last;
    const auto& to = pack.draws[last];
    const auto pagesFrom = use.pages;
    const auto& corePages = MemoryCore::Get().Pages();
    const auto renewFloor = use.renews ? MemoryCore::RecordingEpoch() : 0u;
    const bool eventsChanged = use.renews && Events::Shared().Serial() > pack.stamp;
    const bool checkPendingWrites = use.pages < to.pagesEnd && (!use.older || use.renews) && recorder.HasPendingWrites();
    const bool checkEvents = use.pages < to.pagesEnd && (!use.older || use.renews) && Events::Shared().StoredSerial() > pack.stamp;
    for (auto at = use.pages; at < to.pagesEnd; ++at) {
        if ((!use.older || use.renews) && packPageCurrent(recorder, pack.pages[at], pack.stamp, checkPendingWrites, checkEvents)) {
            if (use.renews) {
                const std::array<std::pair<std::uint64_t, std::uint64_t>, 1> pageSpan{{{pack.pages[at].address, pack.pages[at].bytes}}};
                const bool copiedQuiet = (pack.copiedUnquiet[at / 64u].load(std::memory_order_acquire) >> (at % 64u) & 1u) == 0u;
                const bool checked = renewFloor != 0u && corePages.AlreadyCheckedIn(pageSpan, renewFloor, 256u, copiedQuiet);
                const bool quiet = checked || (copiedQuiet && corePages.QuietIn(pack.pages[at].address, pack.pages[at].bytes));
                if (quiet) {
                    if (!eventsChanged || !Events::Shared().ChangedSincePrecise(pack.pages[at].address, pack.pages[at].bytes, pack.stamp, 0u)) {
                        use.quietRenewPages[at / 64u] |= std::uint64_t{1} << (at % 64u);
                    }
                } else if (pack.pages[at].bytes == DrawPacks::Page) {
                    use.dirtyRenewPages[at / 64u] |= std::uint64_t{1} << (at % 64u);
                }
            }
            continue;
        }
        use.changedPages[at / 64u] |= std::uint64_t{1} << (at % 64u);
        use.changed = true;
        ++packCounts.changed;
    }
    use.pages = std::max(use.pages, to.pagesEnd);
    if (use.renews) renewPack(hand, pack, to.constantsEnd, renewFloor, eventsChanged);
    if (answered && askAnswered(hand, context, recorder, source, last, pagesFrom, answered->staleSettled)) {
        if (!hand.computes) sendPlaces(hand, context, source, last);
        return;
    }
    use.mixed = true;
    for (auto at = pagesFrom; at < use.pages; ++at) hand.chainRanges.See(pack.pages[at].address, pack.pages[at].bytes);
    if (!answered && DrawPacks::ChecksBlocks() && !use.failed && askBlock(hand, context, recorder, pack, index, last)) {
        if (!hand.computes) sendPlaces(hand, context, source, last);
        hand.chainPairs.clear();
        return;
    }
    hand.packSpans.clear();
    hand.packCopies.clear();
    hand.packConstants.clear();
    for (auto at = pack.draws[index].inputsBegin; at < to.inputsBegin + to.vertexCount + (to.indexed ? 1u : 0u); ++at) {
        const auto span = pack.inputs[at].span;
        if (answersSpan(use, pack, span) || !takePackBit(use.askedSpans, span)) continue;
        if (copiesChangedInput(hand, recorder, pack.spans[span].address, pack.spans[span].bytes)) {
            hand.packCopies.push_back(span);
            continue;
        }
        static_cast<void>(askChain(hand, pack.spans[span].address, pack.spans[span].bytes, Level::Served, true, false, pack.spans[span].vertex));
        hand.packSpans.push_back(span);
    }
    for (const auto span : hand.packCopies) static_cast<void>(askChain(hand, pack.spans[span].address, pack.spans[span].bytes, Level::Ordered));
    DrawPacks::Pack::ReadBits reads{};
    const auto readWords = (std::size_t{to.readsEnd} + 63u) / 64u;
    for (auto draw = index; draw <= last; ++draw) {
        for (std::size_t word = 0; word < readWords; ++word) reads[word] |= pack.readBits[draw][word];
    }
    for (std::size_t word = 0; word < readWords; ++word) {
        reads[word] &= ~use.askedReads[word];
        use.askedReads[word] |= reads[word];
        for (auto bits = reads[word]; bits != 0u; bits &= bits - 1u) {
            const auto& read = pack.reads[word * 64u + static_cast<std::size_t>(std::countr_zero(bits))];
            if (!hand.chainRanges.Holds(read.address, read.bytes, read.level)) static_cast<void>(askChain(hand, read.address, read.bytes, read.level, false, read.decode));
        }
    }
    for (auto draw = index; draw <= last; ++draw) {
        const auto& entry = pack.draws[draw];
        for (auto at = entry.knownBegin; at < packKnownEnd(hand, entry); ++at) {
            const auto constant = pack.known[at].constant;
            if (packCopyHolds(hand, pack, pack.constants[constant]) || answersConstant(use, pack, constant) || !takePackBit(use.askedConstants, constant)) continue;
            askPackConstant(hand, pack.constants[constant], use.places[constant]);
            hand.packConstants.push_back(constant);
        }
    }
    use.NoteAsked(index, last);
    hand.chainReader = last == index ? hand.packReader : nullptr;
    const auto miss = verifyChain(hand, context, recorder);
    hand.chainReader = nullptr;
    const bool whole = miss == Miss::None;
    if (last != index && (miss == Miss::Ghosts || miss == Miss::Records)) use.alone = true;
    if (whole) {
        hand.chainOwed.insert(hand.chainOwed.end(), hand.chainPairs.begin(), hand.chainPairs.end());
    } else {
        ++packCounts.misses[static_cast<std::size_t>(miss)];
        ++packCounts.split;
        use.failed = true;
        hand.packAsks.swap(hand.chainAsks);
        hand.packWanted.swap(hand.chainWanted);
        hand.chainAsks.clear();
        verifyPackPart(hand, context, recorder, 0, hand.packWanted.size());
        hand.packAsks.swap(hand.chainAsks);
    }
    const auto served = [&](ChainAsk& ask) { return whole || ask.held || findServed(hand, ask, ask.at); };
    for (std::size_t at = 0; at < hand.packSpans.size(); ++at) use.served[hand.packSpans[at]] = served(hand.chainAsks[at]) ? hand.chainAsks[at].at : DrawChain::Served{};
    for (const auto span : hand.packCopies) {
        const auto& input = pack.spans[span];
        const bool ordered = whole || hand.chainRanges.Holds(input.address, input.bytes, Level::Ordered);
        const auto copy = ordered ? copyChangedInput(hand, input.address, input.bytes, recorder.CompletedThrough()) : std::nullopt;
        use.served[span] = copy.value_or(DrawChain::Served{});
        use.failed = use.failed || !copy.has_value();
    }
    for (const auto constant : hand.packConstants) {
        auto& place = use.places[constant];
        if (place.ask == ChainNoAsk) {
            place.failed = !whole && !hand.chainRanges.Holds(pack.constants[constant].address, pack.constants[constant].bytes, Level::Ordered);
        } else if (served(hand.chainAsks[place.ask])) {
            place.device = hand.chainAsks[place.ask].at.device;
            ++chainCounts.knownServed;
        } else {
            place.failed = true;
        }
    }
    for (std::size_t word = 0; word < readWords && !whole; ++word) {
        for (auto bits = reads[word]; bits != 0u; bits &= bits - 1u) {
            const auto& read = pack.reads[word * 64u + static_cast<std::size_t>(std::countr_zero(bits))];
            if (!hand.chainRanges.Holds(read.address, read.bytes, read.level)) use.failedReads[word] |= bits & (~bits + 1u);
        }
    }
    if (!hand.computes) sendPlaces(hand, context, source, last);
    hand.chainAsks.clear();
    hand.chainWanted.clear();
    hand.chainWantedPages.Clear();
    hand.chainPairs.clear();
}

inline bool DrawRecorder::packFails(Hand& hand, const DrawPacks::Pack& pack, std::uint32_t index) {
    auto& use = *hand.packUse;
    if (!use.failed) return false;
    const auto& entry = pack.draws[index];
    for (std::size_t word = 0; word < use.failedReads.size(); ++word) {
        for (auto bits = use.failedReads[word] & pack.readBits[index][word]; bits != 0u; bits &= bits - 1u) {
            const auto& read = pack.reads[word * 64u + static_cast<std::size_t>(std::countr_zero(bits))];
            if (!hand.chainRanges.Holds(read.address, read.bytes, read.level)) return true;
            use.failedReads[word] &= ~(bits & (~bits + 1u));
        }
    }
    for (std::uint32_t input = 0; input < entry.vertexCount + (entry.indexed ? 1u : 0u); ++input) {
        const auto span = pack.inputs[entry.inputsBegin + input].span;
        const auto& held = pack.spans[span];
        if (packSpanAt(use, pack, span).handle == 0u && !hand.chainRanges.Find(held.address, held.bytes, use.served[span]) && !(held.vertex && findVertices(hand, held.address, held.bytes, use.served[span]))) return true;
    }
    for (auto at = entry.knownBegin; at < packKnownEnd(hand, entry); ++at) {
        const auto& constant = pack.constants[pack.known[at].constant];
        auto& place = use.places[pack.known[at].constant];
        if (packCopyHolds(hand, pack, constant) || !place.failed) continue;
        DrawChain::Served served;
        if (place.ask == ChainNoAsk ? !hand.chainRanges.Holds(constant.address, constant.bytes, DrawChain::Level::Ordered) : !hand.chainRanges.Find(constant.address, constant.bytes, served)) return true;
        place.device = served.device;
        place.failed = false;
    }
    return false;
}

inline bool DrawRecorder::packStillMapped(const DrawPacks::Pack& pack, PackUse& use, std::uint32_t index, std::uint64_t allocations) {
    if (use.id == pack.id && use.mapped == allocations && index < use.mappedDraws) return true;
    if (mapChanges.from != pack.allocations || mapChanges.to != allocations) {
        mapChanges.spans.clear();
        std::uint64_t observed = 0;
        const bool known = GuestAllocations::GuestAllocationsChangesSince_nid_no_patch(pack.allocations, mapChanges.spans, observed) && observed == allocations;
        mapChanges.from = known ? pack.allocations : 0u;
        mapChanges.to = known ? allocations : 0u;
        if (!known) return false;
    }
    const auto draws = pack.ready.load(std::memory_order_acquire);
    if (DrawPacks::TouchedBy(pack, draws, mapChanges.spans)) return false;
    const auto isAliased = [](const DrawPacks::InputSpan& span) {
        const auto first = span.address & ~(DrawPacks::Page - 1u);
        const auto end = (span.address + span.bytes + DrawPacks::Page - 1u) & ~(DrawPacks::Page - 1u);
        return DirectMemoryAliased_nid_postfix(static_cast<std::uintptr_t>(first), static_cast<std::size_t>(end - first));
    };
    if (std::any_of(pack.spans.begin(), pack.spans.begin() + pack.draws[draws - 1u].spansEnd, isAliased)) return false;
    use.mapped = allocations;
    use.mappedDraws = draws;
    ++packCounts.keptMapped;
    return true;
}

inline const DrawPacks::Draw* DrawRecorder::packedDraw(Hand& hand, const Context& context, Graphics::Recorder& recorder, const PackedDraw& source) {
    if (source.pack == nullptr) return nullptr;
    const auto& pack = *source.pack;
    const auto& entry = pack.draws[source.index];
    if (!hand.chain->packs || pack.arena != packArena || entry.decodes != (hand.chain->pageTable != VK_NULL_HANDLE) || entry.layout != hand.chain->packed.key) {
        ++packCounts.unusable;
        return nullptr;
    }
    if (hand.packUse->id != pack.id) {
        const auto held = std::ranges::find(hand.packUses, pack.id, &PackUse::id);
        hand.packUse = held != hand.packUses.end() ? &*held : &hand.packUses[hand.packUseNext++ % hand.packUses.size()];
    }
    auto& use = *hand.packUse;
    if (pack.allocations != hand.chainScope.allocations && !packStillMapped(pack, use, source.index, hand.chainScope.allocations)) {
        ++packCounts.remapped;
        return nullptr;
    }
    if (use.id != pack.id || use.epoch != hand.chainRangesEpoch) {
        const auto floor = MemoryCore::RecordingEpoch();
        const bool wasRenews = use.renews;
        const bool wasChanged = use.changed;
        const bool wasMixed = use.mixed;
        const bool wasFailed = use.failed;
        use.older = pack.epoch < floor;
        const bool renewed = use.id == pack.id && wasRenews && use.renewedWhole && use.renewedEpoch >= floor;
        use.renews = use.older && (renewed || source.index == 0u);
        if (use.renews && !renewed) {
            use.renewed = 0;
            use.renewedWhole = true;
            use.renewedEpoch = MemoryCore::Get().BusyCheckEpoch();
        }
        use.alone = use.alone && use.id == pack.id;
        use.id = pack.id;
        use.epoch = hand.chainRangesEpoch;
        use.asked = 0;
        use.pages = 0;
        use.chunks = 0;
        use.runs = 0;
        use.runDraws = 0;
        use.failed = false;
        use.mixed = false;
        use.sent = false;
        use.unsendable = false;
        use.besideUnsaved = false;
        use.besideGhosts = false;
        use.besideFeedback = false;
        use.sentWritten = {};
        use.changed = false;
        if (wasChanged) use.changedPages = {};
        if (wasRenews) {
            use.quietRenewPages = {};
            use.dirtyRenewPages = {};
        }
        if (wasMixed) use.askedReads = {};
        if (wasFailed) use.failedReads = {};
        use.askedSpans = {};
        use.askedConstants = {};
        use.answeredSpans = {};
        use.answeredConstants = {};
        if (use.older) ++packCounts.older;
    }
    if (!use.Asked(source.index)) askPack(hand, context, recorder, source);
    if (!packFails(hand, pack, source.index)) return &entry;
    ++packCounts.left;
    return nullptr;
}

inline std::uint64_t DrawRecorder::placePackConstant(Hand& hand, const Context& context, const DrawPacks::Constant& constant, PackPlace& place, std::uint64_t completed) {
    if (place.device != 0u) {
        ++packCounts.repeated;
        return place.device;
    }
    ChainKnown known{0u, 0u, ChainNoAsk, true, constant.owned, constant.address, constant.bytes, hand.chainReusesCopies ? hand.chainCopies.Find(constant.address, constant.bytes) : 0u};
    if (known.device == 0u) known.device = copyChainKnown(hand, context, known, completed);
    if (known.device == 0u && mapChainKnown(hand, *context.recorder, known) != DrawChain::Miss::None) return 0u;
    ++packCounts.placed;
    if (hand.chainReusesCopies) place.device = known.device;
    return known.device;
}

inline bool DrawRecorder::notePackWrites(Hand& hand, const DrawPacks::Pack& pack, const DrawPacks::Draw& entry) {
    if (entry.writesBegin == entry.writesEnd) return true;
    if (hand.chain->writeAllocations != GuestAllocations::GuestAllocationsGeneration_nid_postfix()) return false;
    for (std::size_t at = entry.writesBegin; at < entry.writesEnd; ++at) {
        const std::pair range{pack.writes[at].address, pack.writes[at].address + pack.writes[at].bytes};
        if (std::ranges::find(hand.chain->writes, range) == hand.chain->writes.end()) return false;
        hand.chainWrites.push_back(range);
    }
    return true;
}

inline DrawChain::Miss DrawRecorder::buildPacked(Hand& hand, const Context& context, const DrawPacks::Pack& pack, const DrawPacks::Draw& entry, const Pm4::DrawParameters& parameters, ChainDraw& next, std::uint64_t completed) {
    using DrawChain::Miss;
    auto& use = *hand.packUse;
    const auto inputOf = [&](std::uint32_t index) {
        const auto& input = pack.inputs[entry.inputsBegin + index];
        const auto at = packSpanAt(use, pack, input.span);
        return DrawInput{reinterpret_cast<VkBuffer>(static_cast<std::uintptr_t>(at.handle)), static_cast<VkDeviceSize>(at.offset + input.offset)};
    };
    next.vertexCount = entry.vertexCount;
    for (std::uint32_t index = 0; index < next.vertexCount; ++index) {
        const auto input = inputOf(index);
        if (input.buffer == VK_NULL_HANDLE) return Miss::Input;
        next.vertexBuffers[index] = input.buffer;
        next.vertexOffsets[index] = input.offset;
    }
    next.index = entry.indexed ? inputOf(next.vertexCount) : DrawInput{};
    if (entry.indexed && next.index.buffer == VK_NULL_HANDLE) return Miss::Index;
    next.indexType = !entry.indexed ? VK_INDEX_TYPE_MAX_ENUM : parameters.indexSize == 2u ? VK_INDEX_TYPE_UINT16 : VK_INDEX_TYPE_UINT32;
    const auto& layout = hand.chain->packed;
    alignas(64) std::array<std::byte, DrawPacks::DrawDataBytes> bytes;
    std::memcpy(bytes.data(), pack.data.data() + entry.dataBegin, layout.Bytes());
    for (std::size_t stage = 0; stage < hand.chain->slots.size(); ++stage) {
        const auto& slots = hand.chain->slots[stage];
        if (!slots.empty()) std::memcpy(bytes.data() + layout.stages[stage].slots, slots.data(), slots.size() * sizeof(std::uint32_t));
    }
    for (auto at = entry.knownBegin; at < packKnownEnd(hand, entry); ++at) {
        const auto& word = pack.known[at];
        const auto& constant = pack.constants[word.constant];
        if (packCopyHolds(hand, pack, constant)) continue;
        const bool answered = answersConstant(use, pack, word.constant);
        if (!answered && takePackBit(use.askedConstants, word.constant)) use.places[word.constant] = {};
        const auto known = answered ? pack.places[word.constant] : placePackConstant(hand, context, constant, use.places[word.constant], completed);
        if (known == 0u) return Miss::KnownCopy;
        std::memcpy(bytes.data() + word.at, &known, sizeof(known));
    }
    for (std::size_t at = entry.writtenBegin; at < entry.writtenEnd; ++at) {
        const auto& target = pack.written[at];
        const auto device = hand.computes ? mirrorKnownWrite(target.address, target.bytes, hand.chain->serial, target.noted.address, target.noted.bytes) : mirroredWrite(target.address, target.bytes, hand.chain->removals);
        if (device == 0u) return Miss::Written;
        if (hand.computes) totals.knownWritten++;
        else countSkippedWrite(target.bytes);
        for (const auto place : target.at) {
            if (place != DrawPacks::NoPlace) std::memcpy(bytes.data() + place, &device, sizeof(device));
        }
    }
    std::memcpy(next.block.data(), bytes.data(), layout.pushBytes);
    std::memset(next.block.data() + layout.pushBytes, 0, next.block.size() - layout.pushBytes);
    if (layout.wordBytes != 0u) {
        const auto placed = ringWrite(std::span<const std::byte>(bytes).subspan(layout.wordsBegin, layout.wordBytes), hand.chain->serial, completed);
        if (!placed.has_value()) return Miss::RingFull;
        for (std::uint32_t index = 0; index < layout.blockCount; ++index) {
            const auto& block = layout.blocks[index];
            next.offsets[block.set][block.slot] = static_cast<std::uint32_t>(*placed + (block.at - layout.wordsBegin));
        }
    }
    for (; use.chunks < entry.chunksEnd; ++use.chunks) context.recorder->Keep(std::const_pointer_cast<DrawPacks::Chunk>(pack.chunks[use.chunks]));
    ++packCounts.packed;
    return Miss::None;
}

inline std::string DrawRecorder::packUncovered(const Hand& hand, const DrawPacks::Pack& pack, std::uint32_t index) const {
    using DrawChain::Level;
    const auto& entry = pack.draws[index];
    const auto holds = [](std::uint64_t address, std::uint64_t bytes, std::uint64_t page) { return page + DrawPacks::Page > address && page < address + bytes; };
    const auto covered = [&](std::uint64_t page, Level level) {
        for (std::uint32_t input = 0; input < entry.vertexCount + (entry.indexed ? 1u : 0u); ++input) {
            const auto& span = pack.spans[pack.inputs[entry.inputsBegin + input].span];
            if (holds(span.address, span.bytes, page)) return true;
        }
        for (std::size_t at = 0; at < entry.readsEnd; ++at) {
            const auto& read = pack.reads[at];
            if ((pack.readBits[index][at / 64u] >> (at % 64u) & 1u) != 0u && read.level >= level && holds(read.address, read.bytes, page)) return true;
        }
        return std::any_of(pack.known.begin() + entry.knownBegin, pack.known.begin() + entry.knownEnd, [&](const auto& word) { return holds(pack.constants[word.constant].address, pack.constants[word.constant].bytes, page); });
    };
    for (const auto& wanted : hand.chainWanted) {
        for (auto page = wanted.first; page < wanted.first + wanted.bytes; page += DrawPacks::Page) {
            if (covered(page, wanted.level)) continue;
            char text[96];
            std::snprintf(text, sizeof(text), "page 0x%llx at level %u isn't in the pack", static_cast<unsigned long long>(page), static_cast<unsigned>(wanted.level));
            return text;
        }
    }
    return {};
}

inline std::string DrawRecorder::packDifference(Hand& hand, const Resolve::ResolvedDraw& draw, const Pm4::DrawParameters& parameters, const DrawPacks::Pack& pack, const DrawPacks::Draw& entry, const ChainDraw& mine, const ChainDraw& usual) {
    const auto held = ring->Bytes();
    const auto sameInput = [&](std::uint32_t index, const DrawInput& left, const DrawInput& right, std::uint64_t address, std::uint64_t bytes) {
        if (left.buffer == right.buffer && left.offset == right.offset) return true;
        if (left.buffer != ring->Handle() && right.buffer != ring->Handle()) return false;
        ++chainCounts.compareCopies;
        if (left.buffer != right.buffer || std::memcmp(held.data() + left.offset, held.data() + right.offset, static_cast<std::size_t>(bytes)) == 0) return true;
        const auto& input = pack.inputs[entry.inputsBegin + index];
        const bool samePlace = pack.spans[input.span].address + input.offset == address;
        if (samePlace && packMoments++ < 16u) std::fprintf(stderr, "[recode-draw-pack-moment] input %u of %016llx at 0x%llx+0x%llx was written between the two copies\n", index, static_cast<unsigned long long>(Downgrades::ProgramHash(draw.stages.back().program.codeAddress)), static_cast<unsigned long long>(address), static_cast<unsigned long long>(bytes));
        return samePlace;
    };
    if (mine.vertexCount != usual.vertexCount) return "vertex buffer count";
    for (std::uint32_t index = 0; index < mine.vertexCount; ++index) {
        const auto& attribute = draw.stages.front().program.vertexAttributes[index];
        const auto address = DrawInputs::VertexAddress(attribute);
        const auto end = address + Graphics::VertexBufferExtent(attribute);
        const auto bytes = DrawInputs::UnclampedEnd(attribute, address, end) - address;
        if (!sameInput(index, {mine.vertexBuffers[index], mine.vertexOffsets[index]}, {usual.vertexBuffers[index], usual.vertexOffsets[index]}, address, bytes)) return "vertex buffer " + std::to_string(index);
    }
    if (mine.indexType != usual.indexType || !sameInput(mine.vertexCount, mine.index, usual.index, parameters.indexAddress, static_cast<std::uint64_t>(parameters.indexCount) * parameters.indexSize)) return "index buffer";
    std::array<std::vector<std::byte>, 2> copies;
    const auto copyOf = [&](std::size_t which, std::uint32_t at, std::size_t bytes) {
        const auto from = held.subspan(at, bytes);
        copies[which].assign(from.begin(), from.end());
        return std::span<const std::byte>(copies[which]);
    };
    for (std::uint32_t set = 0; set < (hand.chain->split ? 2u : 1u); ++set) {
        for (std::uint32_t index = 0; index < hand.chain->wordCounts[set]; ++index) {
            const auto& binding = *hand.chain->words[set][index];
            const auto block = wordBlockOf(hand, draw, binding);
            if (!chainBlockSame(draw, binding.stage, block.known, copyOf(0, mine.offsets[set][index], block.bytes), copyOf(1, usual.offsets[set][index], block.bytes))) return "words of binding " + std::to_string(binding.binding) + " in set " + std::to_string(set);
        }
    }
    for (std::uint32_t stage = 0; stage < draw.stages.size(); ++stage) {
        const auto& program = draw.stages[stage].program;
        const bool known = program.variant != nullptr && program.variant->info.bindings.UsesPushData();
        const auto knownBytes = known ? (std::size_t{program.variant->info.bindings.KnownBufferDword()} + std::size_t{program.variant->info.bindings.knownBufferCount} * ShaderRecompiler::KnownBufferDwords) * sizeof(std::uint32_t) : 0u;
        const auto size = std::min(std::max(program.words.pushConstants.size(), knownBytes), mine.block.size() - program.pushOffset);
        if (size != 0u && !chainBlockSame(draw, stage, known, std::span<const std::byte>(mine.block).subspan(program.pushOffset, size), std::span<const std::byte>(usual.block).subspan(program.pushOffset, size))) return "push data of stage " + std::to_string(stage);
    }
    for (auto at = entry.copiedBegin; at < entry.knownEnd; ++at) {
        const auto& constant = pack.constants[pack.known[at].constant];
        if (!packCopyHolds(hand, pack, constant) || std::memcmp(held.data() + (constant.device - ringAddress), reinterpret_cast<const void*>(static_cast<std::uintptr_t>(constant.address)), constant.bytes) == 0) continue;
        char text[96];
        std::snprintf(text, sizeof(text), "constants 0x%llx+0x%x changed after their copy", static_cast<unsigned long long>(constant.address), constant.bytes);
        return text;
    }
    return {};
}

inline void DrawRecorder::comparePacked(Hand& hand, const Resolve::ResolvedDraw& draw, const Pm4::DrawParameters& parameters, const PackedDraw& source, std::string difference) {
    const auto& entry = source.pack->draws[source.index];
    if (difference.empty()) difference = packDifference(hand, draw, parameters, *source.pack, entry, hand.packNext, hand.chain->Next());
    ++packCounts.compared;
    if (difference.empty()) return;
    ++packCounts.differed;
    if (packDifferences++ >= 64u) return;
    std::fprintf(stderr, "[recode-draw-pack-differs] program %016llx, draw %u of pack %llu: %s\n", static_cast<unsigned long long>(Downgrades::ProgramHash(draw.stages.back().program.codeAddress)), source.index, static_cast<unsigned long long>(source.pack->id), difference.c_str());
}

inline void DrawRecorder::bindChainSet(Hand& hand, PFN_vkCmdBindDescriptorSets bind, VkCommandBuffer commands, std::uint32_t first, VkDescriptorSet set, std::span<const std::uint32_t> offsets) {
    std::array<std::uint64_t, 13> values{static_cast<std::uint64_t>(VK_PIPELINE_BIND_POINT_GRAPHICS), handleBits(hand.chain->pipeline->Layout()), first, handleBits(set), offsets.size()};
    std::ranges::copy(offsets, values.begin() + 5);
    if (!bindSets(bind, commands, hand.chain->serial, true, std::span<const std::uint64_t>(values.data(), 5u + offsets.size()))) throw std::runtime_error("a chained draw's descriptor set was refused");
}

inline void DrawRecorder::emitChain(Hand& hand, const Context& context, Graphics::Recorder& recorder, VkCommandBuffer commands, const Resolve::ResolvedDraw& draw, const Pm4::DrawParameters& parameters) {
    auto& next = hand.chain->Next();
    const auto& last = hand.chain->Last();
    const bool bound = hand.chain->bound && hand.chain->commands == commands;
    hand.chain->bound = false;
    hand.chain->pipeline->Continue(recorder.GraphicsState(), *draw.state, hand.chain->masked.has_value() ? &*hand.chain->masked : nullptr, draw.state);
    const auto bind = context.Resolved(&Graphics::DeviceFunctions::cmdBindDescriptorSets, "vkCmdBindDescriptorSets");
    for (std::uint32_t set = 0; set < (hand.chain->split ? 2u : 1u); ++set) {
        const auto offsets = std::span<const std::uint32_t>(next.offsets[set].data(), hand.chain->wordCounts[set]);
        if (bound && std::equal(offsets.begin(), offsets.end(), last.offsets[set].begin())) continue;
        bindChainSet(hand, bind, commands, set == 0u ? ShaderRecompiler::RuntimeAbi::DescriptorSet : ShaderRecompiler::RuntimeAbi::FragmentDescriptorSet, hand.chain->sets[set], offsets);
    }
    bindChainSet(hand, bind, commands, ShaderRecompiler::RuntimeAbi::DirectHeapSet, hand.chain->heap->Set(), {});
    if (hand.chain->meshWindow && !bound) Graphics::BindMeshWindow(context, commands, hand.chain->pipeline->Layout());
    if (!bound || next.block != last.block) hand.chain->pipeline->PushConstants(commands, hand.chain->pushStages, next.block);
    if (next.vertexCount != 0u && !(bound && std::equal(next.vertexBuffers.begin(), next.vertexBuffers.begin() + next.vertexCount, last.vertexBuffers.begin()) && std::equal(next.vertexOffsets.begin(), next.vertexOffsets.begin() + next.vertexCount, last.vertexOffsets.begin()))) {
        context.Resolved(&Graphics::DeviceFunctions::cmdBindVertexBuffers, "vkCmdBindVertexBuffers")(commands, 0, next.vertexCount, next.vertexBuffers.data(), next.vertexOffsets.data());
    }
    const bool bindsIndices = next.indexType != VK_INDEX_TYPE_MAX_ENUM;
    if (bindsIndices && !(bound && next.indexType == last.indexType && next.index.buffer == last.index.buffer && next.index.offset == last.index.offset)) {
        context.Resolved(&Graphics::DeviceFunctions::cmdBindIndexBuffer, "vkCmdBindIndexBuffer")(commands, next.index.buffer, next.index.offset, next.indexType);
    }
    if (!bindsIndices && bound) {
        next.index = last.index;
        next.indexType = last.indexType;
    }
    noteFaultToken(context, recorder, commands, draw.stages, FaultStage::graphics, parameters.indirect ? "indirect" : (parameters.indexed ? "indexed" : "draw"), parameters.indexCount, parameters.instanceCount);
    recorder.NoteSampledDraw(commands);
    const auto timing = recorder.BeginInPassGpuTiming(DrawTimingKey | (std::uint64_t{0x7ec} << 48u) | (hand.chain->timedProgram & 0xffffffffffffull));
    if (next.mesh.has_value()) {
        context.Function<PFN_vkCmdDrawMeshTasksEXT>("vkCmdDrawMeshTasksEXT")(commands, next.mesh->groups, parameters.instanceCount, next.mesh->layers);
    } else if (parameters.indirect.has_value()) {
        const auto& args = *parameters.indirect;
        if (parameters.indexed) context.Resolved(&Graphics::DeviceFunctions::cmdDrawIndexedIndirect, "vkCmdDrawIndexedIndirect")(commands, next.arguments, next.argumentOffset, args.count, args.stride);
        else context.Resolved(&Graphics::DeviceFunctions::cmdDrawIndirect, "vkCmdDrawIndirect")(commands, next.arguments, next.argumentOffset, args.count, args.stride);
    } else if (parameters.indexed) {
        context.Resolved(&Graphics::DeviceFunctions::cmdDrawIndexed, "vkCmdDrawIndexed")(commands, parameters.indexCount, parameters.instanceCount, 0, static_cast<std::int32_t>(parameters.firstVertex), parameters.firstInstance);
    } else {
        context.Resolved(&Graphics::DeviceFunctions::cmdDraw, "vkCmdDraw")(commands, parameters.indexCount, parameters.instanceCount, parameters.firstVertex, parameters.firstInstance);
    }
    recorder.EndGpuTiming(timing);
    hand.chain->current ^= 1u;
    hand.chain->commands = commands;
    hand.chain->bound = true;
}

}

}
