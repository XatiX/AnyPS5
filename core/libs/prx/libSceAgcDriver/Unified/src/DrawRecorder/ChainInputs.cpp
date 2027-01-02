#include "prx/libSceAgcDriver/Unified/src/DrawRecorder/Recorder.hpp"

namespace AgcDriver::Unified::Record {

namespace {

inline void DrawRecorder::clearChainRanges(Hand& hand) {
    hand.chainRanges.Clear();
    hand.seenBlocks.clear();
    hand.chainVertices.clear();
    hand.chainOwed.clear();
    ++hand.chainRangesEpoch;
}

inline void DrawRecorder::openChainRanges(Hand& hand, const Resolve::ResolvedDraw& draw, const Graphics::Recorder& recorder) {
    const ChainScope scope{hand.chain->recorder, hand.chain->generation, hand.chain->serial, draw.operation.submission, hand.chain->breaks, hand.chain->creations, hand.chain->retirements, hand.chain->depthGeneration, hand.chain->removals, hand.chain->detaches, GuestAllocations::GuestAllocationsGeneration_nid_postfix(), passTargets.size(), draw.operation.queue, recorder.PassHoldsWrites() ? passStepOf(draw) : 0u};
    hand.chainWrites.clear();
    hand.chainAsks.clear();
    hand.chainWanted.clear();
    hand.chainWantedPages.Clear();
    hand.chainPairs.clear();
    hand.chainKnown.clear();
    hand.chainReusesCopies = hand.chain->writes.empty() && !recorder.PassHoldsWrites();
    if (scope == hand.chainScope) return;
    hand.chainScope = scope;
    clearChainRanges(hand);
    hand.chainCopies.Clear();
    ++chainCounts.cleared;
}

inline bool DrawRecorder::findVertices(const Hand& hand, std::uint64_t address, std::uint64_t bytes, DrawChain::Served& at) {
    const auto found = std::ranges::find_if(hand.chainVertices, [&](const VertexRange& held) { return held.address <= address && address + bytes <= held.address + held.bytes; });
    if (found == hand.chainVertices.end()) return false;
    const auto into = address - found->address;
    at = {found->at.device + into, found->at.handle, found->at.offset + into};
    return true;
}

inline bool DrawRecorder::findServed(const Hand& hand, const ChainAsk& ask, DrawChain::Served& at) {
    return hand.chainRanges.Find(ask.address, ask.bytes, at) || (ask.vertex && findVertices(hand, ask.address, ask.bytes, at));
}

inline std::uint32_t DrawRecorder::askChain(Hand& hand, std::uint64_t address, std::uint64_t bytes, DrawChain::Level level, bool input, bool decode, bool vertex) {
    using DrawChain::Level;
    const auto index = static_cast<std::uint32_t>(hand.chainAsks.size());
    auto& ask = hand.chainAsks.emplace_back();
    ask.address = address;
    ask.bytes = bytes;
    ask.level = level;
    ask.vertex = vertex;
    ask.held = level == Level::Served ? findServed(hand, ask, ask.at) : hand.chainRanges.Holds(address, bytes, level);
    if (ask.held) return index;
    auto [first, size] = hand.chainRanges.Unchecked(address, bytes, level);
    if (size == 0u) {
        if (level != Level::Served) {
            ask.held = true;
            return index;
        }
        first = address & ~(DrawChain::CheckedRanges::Page - 1u);
        size = ((address + bytes + DrawChain::CheckedRanges::Page - 1u) & ~(DrawChain::CheckedRanges::Page - 1u)) - first;
    }
    constexpr auto Page = DrawChain::CheckedRanges::Page;
    constexpr auto SmallBytes = DrawChain::CheckedRanges::SmallPages * Page;
    const auto covers = [&](ChainWanted& wanted) {
        if (wanted.level < level || wanted.vertex != vertex || first < wanted.first || first + size > wanted.first + wanted.bytes) return false;
        wanted.input |= input;
        wanted.decode |= decode;
        return true;
    };
    for (std::size_t at = 0; at < std::min(hand.chainWanted.size(), ChainWantedScan); ++at) {
        if (covers(hand.chainWanted[at])) return index;
    }
    if (const auto at = hand.chainWantedPages.Find(first); at < hand.chainWanted.size() && covers(hand.chainWanted[at])) return index;
    if (decode && !hand.chainWanted.empty() && size <= Page) {
        if (auto& last = hand.chainWanted.back(); last.decode && !last.input && last.level == level && last.first + last.bytes == first && last.bytes + size <= SmallBytes) {
            last.bytes += size;
            hand.chainWantedPages.Add(first, static_cast<std::uint32_t>(hand.chainWanted.size() - 1u));
            return index;
        }
    }
    for (std::uint64_t page = first; size <= SmallBytes && page < first + size; page += Page) hand.chainWantedPages.Add(page, static_cast<std::uint32_t>(hand.chainWanted.size()));
    auto& wanted = hand.chainWanted.emplace_back();
    wanted.first = first;
    wanted.bytes = size;
    wanted.level = level;
    wanted.input = input;
    wanted.small = input && bytes <= DrawInputs::InputCopyLimitBytes;
    wanted.decode = decode;
    wanted.vertex = vertex;
    return index;
}

inline bool DrawRecorder::chainClean(std::uint64_t address, std::uint64_t bytes, bool reads) {
    auto& core = MemoryCore::Get();
    const auto& pages = core.Pages();
    if (pages.QuietIn(address, bytes)) return true;
    const auto floor = core.BusyCheckFloor();
    const std::array<std::pair<std::uint64_t, std::uint64_t>, 1> span{{{address, bytes}}};
    return floor != 0u && pages.AlreadyCheckedIn(span, floor, CleanConsumePageLimit, true, reads) && core.BusyCheckFloor() == floor;
}

inline DrawChain::Miss DrawRecorder::findArguments(Hand& hand, const Resolve::ResolvedDraw& draw, const Pm4::DrawParameters& parameters) {
    using DrawChain::Miss;
    auto& next = hand.chain->Next();
    next.arguments = VK_NULL_HANDLE;
    next.argumentOffset = 0;
    next.argumentCopy = 0;
    if (!parameters.indirect.has_value()) return Miss::None;
    const auto& args = *parameters.indirect;
    const auto bytes = args.RangeBytes();
    if (args.drawIndexEnabled || args.drawIndexSgpr >= 0 || args.countIndirect || bytes == 0u) return Miss::Indirect;
    const auto found = prepatchedArguments.find({draw.operation.queue, draw.operation.submission, draw.operation.packetOffset});
    const bool prepatched = found != prepatchedArguments.end() && found->second.serial == hand.chain->serial && found->second.bytes == bytes;
    next.arguments = ring->Handle();
    if (prepatched) next.argumentOffset = found->second.ringOffset;
    else next.argumentCopy = bytes;
    return Miss::None;
}

inline DrawChain::Miss DrawRecorder::placeArguments(Hand& hand, const Context& context, const Pm4::DrawParameters& parameters, std::uint64_t completed) {
    using DrawChain::Miss;
    auto& next = hand.chain->Next();
    if (next.argumentCopy == 0u) return Miss::None;
    if (!argumentsReadable(*context.recorder, *parameters.indirect, next.argumentCopy)) {
        using Rule = Pm4::DrawParameters::IndirectDraw::Rule;
        const auto& args = *parameters.indirect;
        if (args.vertexRule == Rule::Constant || args.instanceRule == Rule::Constant || !mirrorPart("args")) return Miss::Indirect;
        const auto input = mirrorInput(args.arguments, next.argumentCopy);
        if (!input) return Miss::Indirect;
        context.recorder->NotePendingRead(args.arguments, next.argumentCopy, Graphics::Recorder::ReadKind::Indirect);
        next.arguments = input->buffer;
        next.argumentOffset = input->offset;
        next.argumentCopy = 0;
        return Miss::None;
    }
    const auto copied = snapshotArguments(*parameters.indirect, next.argumentCopy, hand.chain->serial, completed);
    if (!copied.has_value()) return Miss::RingFull;
    next.argumentOffset = *copied;
    return Miss::None;
}

inline bool DrawRecorder::copiesChangedInput(const Hand& hand, const Graphics::Recorder& recorder, std::uint64_t address, std::uint64_t bytes) {
    if (bytes > DrawInputs::InputCopyLimitBytes) return false;
    DrawChain::Served served;
    if (hand.chainRanges.Find(address, bytes, served) || constantClean(address, bytes)) return false;
    const auto& pages = MemoryCore::Get().Pages();
    return pages.NoGpuOwnedOrWrittenIn(address, bytes) && !gpuPending(address, bytes) && !recorder.PendingWriteOverlaps(address, static_cast<std::size_t>(bytes)) && rangeReadableCached(address, bytes);
}

inline std::optional<DrawChain::Served> DrawRecorder::copyChangedInput(Hand& hand, std::uint64_t address, std::uint64_t bytes, std::uint64_t completed) {
    auto device = hand.chainReusesCopies ? hand.chainCopies.Find(address, bytes) : 0u;
    if (device == 0u) {
        const auto offset = ringWrite(std::span(reinterpret_cast<const std::byte*>(address), static_cast<std::size_t>(bytes)), hand.chain->serial, completed);
        if (!offset.has_value()) return std::nullopt;
        device = ringAddress + *offset;
        if (hand.chainReusesCopies) hand.chainCopies.Add(address, bytes, device);
        totals.inputsCopied++;
    }
    return DrawChain::Served{device, handleBits(ring->Handle()), device - ringAddress};
}

inline void DrawRecorder::askInput(Hand& hand, const Graphics::Recorder& recorder, std::uint64_t address, std::uint64_t bytes, bool vertex) {
    using DrawChain::Level;
    const bool copies = copiesChangedInput(hand, recorder, address, bytes);
    if (copies) hand.chainInputCopies.emplace_back(static_cast<std::uint32_t>(hand.chainAsks.size()), 0u);
    static_cast<void>(askChain(hand, address, bytes, copies ? Level::Ordered : Level::Served, !copies, false, vertex));
}

inline DrawChain::Miss DrawRecorder::copyChangedInputs(Hand& hand, std::uint64_t completed) {
    using DrawChain::Miss;
    for (auto& [at, copied] : hand.chainInputCopies) {
        if (copied != 0u) continue;
        auto first = hand.chainAsks[at].address;
        auto last = first + hand.chainAsks[at].bytes;
        for (bool grew = true; grew;) {
            grew = false;
            for (const auto& other : hand.chainInputCopies) {
                const auto& ask = hand.chainAsks[other.first];
                if (ask.address >= last || ask.address + ask.bytes <= first || (ask.address >= first && ask.address + ask.bytes <= last)) continue;
                first = std::min(first, ask.address);
                last = std::max(last, ask.address + ask.bytes);
                grew = true;
            }
        }
        const auto copy = copyChangedInput(hand, first, last - first, completed);
        if (!copy.has_value()) return Miss::RingFull;
        for (auto& other : hand.chainInputCopies) {
            auto& ask = hand.chainAsks[other.first];
            if (ask.address < first || ask.address + ask.bytes > last) continue;
            ask.at = {copy->device + (ask.address - first), copy->handle, copy->offset + (ask.address - first)};
            other.second = 1u;
        }
    }
    return Miss::None;
}

inline DrawChain::Miss DrawRecorder::askChainInputs(Hand& hand, const Graphics::Recorder& recorder, const Resolve::ResolvedDraw& draw, const Pm4::DrawParameters& parameters) {
    using DrawChain::Level;
    using DrawChain::Miss;
    hand.chainInputCopies.clear();
    for (const auto& attribute : draw.stages.front().program.vertexAttributes) {
        if (Graphics::NullVertexDescriptor(attribute) || Graphics::VertexFetchOutOfRange(attribute) || Graphics::VertexFetchUsesZeroBuffer(attribute) || attribute.fetchIndex > 1u) return Miss::Input;
        const auto address = DrawInputs::VertexAddress(attribute);
        const auto extent = Graphics::VertexBufferExtent(attribute);
        if (address == 0u || extent == 0u) return Miss::Input;
        askInput(hand, recorder, address, DrawInputs::UnclampedEnd(attribute, address, address + extent) - address, true);
    }
    if (parameters.indexed) {
        const auto bytes = static_cast<std::uint64_t>(parameters.indexCount) * parameters.indexSize;
        if ((parameters.indexSize != 2u && parameters.indexSize != 4u) || parameters.indexAddress == 0u || bytes == 0u) return Miss::Index;
        if (draw.state->stages.mesh.has_value()) static_cast<void>(askChain(hand, parameters.indexAddress, bytes, Level::Ordered));
        else askInput(hand, recorder, parameters.indexAddress, bytes, false);
    }
    if (const auto miss = findArguments(hand, draw, parameters); miss != Miss::None) return miss;
    if (parameters.indirect.has_value()) static_cast<void>(askChain(hand, parameters.indirect->arguments, parameters.indirect->RangeBytes(), Level::Ordered));
    const auto& read = draw.readPages;
    const std::size_t looked = read.prepared && !read.writes ? 0u : std::min(draw.imageBegin, draw.uses.size());
    chainCounts.readsNamed += draw.imageBegin + draw.decodeReads.size();
    for (std::size_t index = 0; index < looked; ++index) {
        const auto& use = draw.uses[index];
        if (use.size == 0u || (index >= draw.targetBegin && index < draw.targetEnd) || (read.prepared && !use.write)) continue;
        if (use.write) {
            const std::pair range{use.address, use.address + use.size};
            if (std::ranges::find(hand.chain->writes, range) == hand.chain->writes.end() || hand.chain->writeAllocations != GuestAllocations::GuestAllocationsGeneration_nid_postfix()) return Miss::Written;
            hand.chainWrites.push_back(range);
        }
        static_cast<void>(askChain(hand, use.address, use.size, Level::Ordered));
    }
    if (read.prepared) {
        chainCounts.readsAsked += read.others.size() + read.decode.size();
        const bool decodes = hand.chain->pageTable != VK_NULL_HANDLE;
        const auto level = decodes ? Level::Current : Level::Ordered;
        for (const auto& [address, bytes] : read.others) {
            if (!hand.chainRanges.Holds(address, bytes, Level::Ordered)) static_cast<void>(askChain(hand, address, bytes, Level::Ordered));
        }
        for (const auto& [address, bytes] : read.decode) {
            if (!hand.chainRanges.Holds(address, bytes, level)) static_cast<void>(askChain(hand, address, bytes, level, false, decodes));
        }
        return Miss::None;
    }
    chainCounts.readsAsked += draw.imageBegin + draw.decodeReads.size();
    if (hand.chain->pageTable == VK_NULL_HANDLE) return Miss::None;
    for (const auto& [address, bytes] : draw.decodeReads) {
        if (address != 0u && bytes != 0u) static_cast<void>(askChain(hand, address, bytes, Level::Current, false, true));
    }
    return Miss::None;
}

inline DrawChain::Miss DrawRecorder::askChainKnown(Hand& hand, const Resolve::ResolvedDraw& draw) {
    using DrawChain::Level;
    using DrawChain::Miss;
    for (std::uint32_t at = 0; at < draw.stages.size(); ++at) {
        const auto& stage = draw.stages[at];
        if (stage.program.variant == nullptr) continue;
        const auto count = stage.program.variant->info.bindings.knownBufferCount;
        if (count == 0u) continue;
        if (stage.knownBuffers.size() != count) return Miss::Known;
        const auto& infos = stage.program.variant->info.info.knownBuffers;
        const bool prefersOwned = shaderHasBdaPagetable(stage.program.result);
        for (std::uint32_t index = 0; index < count; ++index) {
            const auto& span = stage.knownBuffers[index];
            if (span.written && (hand.chain->writes.empty() || span.address == 0u || span.bytes == 0u)) return Miss::Written;
            ChainKnown known{at, index, ChainNoAsk, false, false, span.address, span.bytes, 0u};
            if (span.address == 0u || span.bytes == 0u) {
                if (!span.empty) return Miss::Known;
                known.bytes = 0u;
                known.device = ringAddress + RingBytes;
            } else if (span.written) {
                const bool noted = std::ranges::any_of(hand.chainWrites, [&](const auto& range) { return range.first >= span.address && range.second <= span.address + span.bytes; });
                known.device = noted ? mirroredWrite(span.address, span.bytes, hand.chain->removals) : 0u;
                if (known.device == 0u) return Miss::Written;
                countSkippedWrite(span.bytes);
            } else if (span.bytes > DrawInputs::KnownBufferLimitBytes || KnownReads::EndsInsideFixedReads(span.bytes, KnownReads::FixedBytes(infos, index))) {
                return Miss::Known;
            } else if (const auto copied = hand.chainReusesCopies && span.bytes <= DrawInputs::KnownCopyLimitBytes ? hand.chainCopies.Find(span.address, span.bytes) : 0u; copied != 0u) {
                known.device = copied;
                ++chainCounts.knownRepeated;
            } else {
                const bool owned = prefersOwned && !span.pointer;
                DrawChain::Served served;
                if (span.bytes > DrawInputs::KnownCopyLimitBytes || (owned && (hand.chainRanges.Find(span.address, span.bytes, served) || constantClean(span.address, span.bytes)))) {
                    known.ask = askChain(hand, span.address, span.bytes, Level::Served);
                } else {
                    known.copies = true;
                    known.changed = owned;
                    static_cast<void>(askChain(hand, span.address, span.bytes, Level::Ordered));
                }
            }
            hand.chainKnown.push_back(known);
        }
    }
    return Miss::None;
}

inline DrawChain::Miss DrawRecorder::consumeChain(Hand& hand, Graphics::Recorder& recorder) {
    using DrawChain::Miss;
    auto& core = MemoryCore::Get();
    const auto& pages = core.Pages();
    auto& spans = hand.chainSpans;
    spans.clear();
    for (const auto& wanted : hand.chainWanted) {
        if (wanted.decode) spans.emplace_back(wanted.first, wanted.bytes);
    }
    if (!spans.empty()) {
        if (const auto unmapped = ResidencyService::Get().UnmappedPagesIn(spans); !unmapped.empty()) RouteMemory::ServeFaultPages(unmapped);
    }
    spans.clear();
    for (const auto& wanted : hand.chainWanted) {
        if (wanted.level >= DrawChain::Level::Current) spans.emplace_back(wanted.first, wanted.bytes);
    }
    if (spans.empty()) return Miss::None;
    auto& dirty = dirtyDecodeReadsScratch;
    const auto floor = core.BusyCheckFloor();
    bool skippedBusy = false;
    pages.DirtyRangesIn(spans, true, dirty, totals.quietDecodeReads, totals.lockedDecodeReads, floor, &skippedBusy);
    if (skippedBusy && core.BusyCheckFloor() != floor) pages.DirtyRangesIn(spans, true, dirty, totals.quietDecodeReads, totals.lockedDecodeReads, 0u, nullptr);
    if (dirty.empty()) {
        return Miss::None;
    }
    bool hasLiveGpuInput = false;
    for (const auto& wanted : hand.chainWanted) {
        if (!wanted.input || std::ranges::none_of(dirty, [&](const auto& range) { return range.first < wanted.first + wanted.bytes && wanted.first < range.first + range.second; })) continue;
        if (!pages.NoGpuOwnedIn(wanted.first, wanted.bytes) || gpuPending(wanted.first, wanted.bytes) || recorder.PendingWriteOverlaps(wanted.first, static_cast<std::size_t>(wanted.bytes))) {
            if (!wanted.vertex) return Miss::LiveInput;
            hasLiveGpuInput = true;
        }
    }
    if (hasLiveGpuInput) {
        std::erase_if(dirty, [&](const std::pair<std::uint64_t, std::uint64_t>& range) {
            const auto rBegin = range.first;
            const auto rEnd = range.first + range.second;
            bool coveredByLiveVertex = false;
            for (const auto& wanted : hand.chainWanted) {
                if (rBegin >= wanted.first + wanted.bytes || wanted.first >= rEnd) continue;
                if (!wanted.input || !wanted.vertex) return false;
                if (!pages.NoGpuOwnedIn(wanted.first, wanted.bytes) || gpuPending(wanted.first, wanted.bytes) || recorder.PendingWriteOverlaps(wanted.first, static_cast<std::size_t>(wanted.bytes))) {
                    coveredByLiveVertex = true;
                } else {
                    return false;
                }
            }
            return coveredByLiveVertex;
        });
        if (dirty.empty()) return Miss::None;
    }
    chainCounts.consumed += dirty.size();
    static_cast<void>(RouteMemory::ConsumeIn(dirty, nullptr, core.BusyCheckFloor()));
    return Miss::None;
}

inline bool DrawRecorder::readsUnsaved(std::span<const std::pair<std::uint64_t, std::uint64_t>> spans) {
    const auto& table = *Resolve::Surfaces();
    if (table.OccupiedIn(spans) && table.HasStaleOverlapping(spans)) return true;
    return std::ranges::any_of(Images::Depths().OverlappingIn(spans), [](const auto& record) {
        return record->PendingClear() || (record->Initialized() && record->Drawn() && record->UnsavedIn(record->Aspects()) != 0u);
    });
}

inline void DrawRecorder::collectExactReads(Hand& hand) const {
    hand.chainExact.clear();
    for (std::size_t index = 0; index < std::min(hand.chainReader->imageBegin, hand.chainReader->uses.size()); ++index) {
        const auto& use = hand.chainReader->uses[index];
        if (use.size != 0u && !use.write && (index < hand.chainReader->targetBegin || index >= hand.chainReader->targetEnd)) hand.chainExact.emplace_back(use.address, use.size);
    }
}

inline bool DrawRecorder::readsBesideUnsaved(Hand& hand) {
    if (hand.chainReader == nullptr) return false;
    collectExactReads(hand);
    return !readsUnsaved(hand.chainExact);
}

inline bool DrawRecorder::readsBesideGhosts(Hand& hand) const {
    if (hand.chainReader == nullptr) return false;
    collectExactReads(hand);
    hand.chainExact.insert(hand.chainExact.end(), hand.chainReader->decodeReads.begin(), hand.chainReader->decodeReads.end());
    return !pendingGhostsOverlap(hand.chainExact);
}

inline bool DrawRecorder::readsBesideFeedback(Hand& hand) const {
    if (hand.chainReader == nullptr) return false;
    collectExactReads(hand);
    hand.chainExact.insert(hand.chainExact.end(), hand.chainReader->decodeReads.begin(), hand.chainReader->decodeReads.end());
    for (auto& [address, bytes] : hand.chainExact) bytes += address;
    return !RecordPlans::PassFeedback(true, hand.chainExact, passTargets);
}

inline DrawChain::Miss DrawRecorder::verifyChain(Hand& hand, const Context& context, Graphics::Recorder& recorder) {
    using DrawChain::Level;
    using DrawChain::Miss;
    if (hand.chainWanted.empty()) return Miss::None;
    auto& spans = hand.chainSpans;
    auto& reads = hand.chainReads;
    spans.clear();
    reads.clear();
    for (const auto& wanted : hand.chainWanted) {
        spans.emplace_back(wanted.first, wanted.bytes);
        if (!wanted.vertex) reads.emplace_back(wanted.first, wanted.bytes);
        hand.chainPairs.emplace_back(wanted.first, wanted.first + wanted.bytes);
    }
    const bool isFeedback = !hand.computes && RecordPlans::PassFeedback(true, hand.chainPairs, passTargets);
    if (isFeedback && !readsBesideFeedback(hand)) return Miss::Feedback;
    const bool isGhostly = pendingGhostsOverlap(spans);
    if (isGhostly && !readsBesideGhosts(hand)) return Miss::Ghosts;
    bool isBeside = false;
    refreshTapeDepth();
    const bool isUnsaved = !reads.empty() && !RecordPlans::PreClear(*Resolve::Surfaces(), tapeRun.depth, reads, {}) && readsUnsaved(reads);
    isBeside = isUnsaved && readsBesideUnsaved(hand);
    if (isUnsaved && !isBeside) return Miss::Records;
    for (auto& wanted : hand.chainWanted) {
        if (wanted.input && DirectMemoryAliased_nid_postfix(static_cast<std::uintptr_t>(wanted.first), static_cast<std::size_t>(wanted.bytes))) return Miss::Unmapped;
        if (wanted.small && !chainClean(wanted.first, wanted.bytes)) return Miss::SmallInput;
        if (wanted.level != Level::Served) continue;
        RouteMemory::OwnedSpan span;
        if (!RouteMemory::ServeOwned(context, wanted.first, wanted.bytes, &span) || span.handle == 0u || span.address == 0u) return Miss::Unmapped;
        wanted.at = {span.address, span.handle, wanted.first - span.origin};
    }
    if (const auto miss = consumeChain(hand, recorder); miss != Miss::None) return miss;
    if (RouteMemory::PublishesInFlight()) RouteMemory::AwaitPublishesOver(hand.chainPairs);
    if (RouteMemory::UploadsPendingNowOverlappingRanges(hand.chainPairs)) return Miss::Uploads;
    if (queuedStoresTouch(recorder, hand.chainPairs)) return Miss::Stores;
    for (const auto& wanted : hand.chainWanted) {
        const std::array<std::pair<std::uint64_t, std::uint64_t>, 1> span{{{wanted.first, wanted.bytes}}};
        const std::array<std::pair<std::uint64_t, std::uint64_t>, 1> spanPair{{{wanted.first, wanted.first + wanted.bytes}}};
        const bool ordered = (!isGhostly || !pendingGhostsOverlap(span)) && (!isFeedback || !RecordPlans::PassFeedback(true, spanPair, passTargets));
        const bool holdsImages = ordered && (isBeside || wanted.vertex) && readsUnsaved(span);
        hand.chainRanges.See(wanted.first, wanted.bytes);
        if (ordered && !holdsImages) hand.chainRanges.Add(wanted.first, wanted.bytes, wanted.level, wanted.at);
        else if (ordered && wanted.vertex) hand.chainVertices.push_back({wanted.first, wanted.bytes, wanted.at});
        if (wanted.input) recorder.NotePendingRead(wanted.first, static_cast<std::size_t>(wanted.bytes), Graphics::Recorder::ReadKind::DrawInput);
    }
    ++chainCounts.checkedDraws;
    chainCounts.checkedRanges += hand.chainWanted.size();
    for (auto& ask : hand.chainAsks) {
        if (ask.held || ask.level != Level::Served || findServed(hand, ask, ask.at)) continue;
        RouteMemory::OwnedSpan span;
        if (!RouteMemory::ServeOwned(context, ask.address, ask.bytes, &span) || span.handle == 0u || span.address == 0u) return Miss::Unmapped;
        ask.at = {span.address, span.handle, ask.address - span.origin};
    }
    return Miss::None;
}

inline void DrawRecorder::putChainKnown(const Hand& hand, const Resolve::ResolvedDraw& draw, std::uint32_t stage, std::span<std::byte> bytes) const {
    const auto first = draw.stages[stage].program.variant->info.bindings.KnownBufferDword();
    for (const auto& known : hand.chainKnown) {
        if (known.stage != stage) continue;
        const std::array<std::uint32_t, 3> words{static_cast<std::uint32_t>(known.device), static_cast<std::uint32_t>(known.device >> 32u), static_cast<std::uint32_t>(std::min<std::uint64_t>(known.bytes, 0xffffffffu))};
        const auto offset = (static_cast<std::size_t>(first) + known.index * ShaderRecompiler::KnownBufferDwords) * sizeof(std::uint32_t);
        for (std::size_t word = 0; word < words.size(); ++word) {
            const auto at = offset + word * sizeof(std::uint32_t);
            if (at + sizeof(std::uint32_t) <= bytes.size()) std::memcpy(bytes.data() + at, &words[word], sizeof(std::uint32_t));
        }
    }
}

inline std::uint64_t DrawRecorder::copyChainKnown(Hand& hand, const Context& context, const ChainKnown& known, std::uint64_t completed) {
    const bool reuses = hand.chainReusesCopies && !runNotes.Pending();
    if (reuses && hand.chainCopies.Plain(known.address, known.bytes)) {
        const auto offset = ringWrite(std::span(reinterpret_cast<const std::byte*>(known.address), static_cast<std::size_t>(known.bytes)), hand.chain->serial, completed);
        if (!offset.has_value()) return 0u;
        ++chainCounts.knownPlain;
        hand.chainCopies.Add(known.address, known.bytes, ringAddress + *offset);
        return ringAddress + *offset;
    }
    const auto device = copyKnownBuffer(context, known.address, known.bytes, hand.chain->serial, completed, known.changed ? 0 : -1);
    if (device == 0u || !reuses) return device;
    hand.chainCopies.Add(known.address, known.bytes, device);
    const auto first = known.address & ~(DrawChain::CopiedRanges::Page - 1u);
    const auto bytes = ((known.address + known.bytes + DrawChain::CopiedRanges::Page - 1u) & ~(DrawChain::CopiedRanges::Page - 1u)) - first;
    const auto& pages = MemoryCore::Get().Pages();
    if (!gpuPending(first, bytes) && !context.recorder->PendingWriteOverlaps(first, static_cast<std::size_t>(bytes)) && rangeReadableCached(first, bytes) && pages.NoGpuOwnedIn(first, bytes) && !pages.GpuWrittenIn(first, bytes)) hand.chainCopies.AddPlain(first, bytes);
    return device;
}

inline DrawChain::Miss DrawRecorder::mapChainKnown(Hand& hand, const Graphics::Recorder& recorder, ChainKnown& known) {
    using DrawChain::Miss;
    const auto& pages = MemoryCore::Get().Pages();
    if (!pages.GpuWrittenIn(known.address, known.bytes)) return Miss::KnownCopy;
    auto& entry = mappedKnownCache[static_cast<std::size_t>(((known.address * 11400714819323198485ull) ^ (known.bytes * 14029467366897019727ull)) >> 51u) & (mappedKnownCache.size() - 1u)];
    auto mapped = entry.mapped != 0u && entry.address == known.address && entry.bytes == known.bytes && entry.removals == hand.chain->removals ? entry.mapped : 0u;
    if (mapped == 0u) {
        mapped = ResidencyService::Get().TranslateMapped(known.address, known.bytes);
        if (mapped == 0u) return Miss::KnownCopy;
        entry = {known.address, known.bytes, hand.chain->removals, mapped, true};
    }
    const std::array<std::pair<std::uint64_t, std::uint64_t>, 1> span{{{known.address, known.bytes}}};
    if (!chainClean(known.address, known.bytes) && !pages.NoDirtyIn(span, KnownMergePageLimit) && pages.NoGpuOwnedIn(known.address, known.bytes) && !gpuPending(known.address, known.bytes) && !recorder.PendingWriteOverlaps(known.address, static_cast<std::size_t>(known.bytes))) {
        static_cast<void>(RouteMemory::ConsumeIn(span, nullptr, MemoryCore::Get().BusyCheckFloor()));
        const std::array<std::pair<std::uint64_t, std::uint64_t>, 1> range{{{known.address, known.address + known.bytes}}};
        if (RouteMemory::UploadsPendingNowOverlappingRanges(range)) return Miss::Uploads;
    }
    if (pages.SleepingIn(known.address, known.bytes)) return Miss::KnownCopy;
    known.device = mapped;
    ++chainCounts.knownMapped;
    return Miss::None;
}

inline DrawRecorder::WordBlock DrawRecorder::wordBlockOf(const Hand& hand, const Resolve::ResolvedDraw& draw, const Bindings::Binding& binding) const {
    const auto& program = draw.stages[binding.stage].program;
    const bool data = DrawInputs::ShaderDataBinding(draw.stages[binding.stage], binding.index);
    const auto& slots = hand.chain->slots[binding.stage];
    WordBlock block{DrawInputs::WordsOf(program.words, program, binding.index), static_cast<std::size_t>(program.result->directSlotDword) * sizeof(std::uint32_t)};
    block.slotEnd = data && !slots.empty() ? block.slotOffset + slots.size() * sizeof(std::uint32_t) : 0u;
    block.known = data && program.variant != nullptr;
    const auto dataBytes = block.known ? static_cast<std::size_t>(program.variant->info.bindings.ShaderDataDwords()) * sizeof(std::uint32_t) : 0u;
    block.bytes = std::max<std::size_t>({block.words.size_bytes(), block.slotEnd, dataBytes, 16u});
    return block;
}

inline bool DrawRecorder::placeTessellationLevels(const Graphics::State& state, std::span<const Resolve::ResolvedStage> stages, std::span<std::byte> block) {
    if (!state.stages.tessellation.has_value()) return true;
    const auto overlaps = [](const Resolve::ResolvedStage& stage) {
        const auto bytes = stage.program.result->pushConstants.size();
        return bytes != 0u && stage.program.pushOffset < Graphics::PipelinePushSlotBytes && stage.program.pushOffset + bytes > ShaderRecompiler::TessellationLevelPushOffsetBytes;
    };
    if (std::ranges::any_of(stages, overlaps)) return false;
    const std::array<float, ShaderRecompiler::TessellationLevelPushBytes / sizeof(float)> levels{state.stages.minTessellationLevel, state.stages.maxTessellationLevel};
    std::memcpy(block.data() + ShaderRecompiler::TessellationLevelPushOffsetBytes, levels.data(), sizeof(levels));
    totals.tessellationDraws++;
    return true;
}

inline bool DrawRecorder::placeChainMesh(Hand& hand, const Context& context, const Resolve::ResolvedDraw& draw, const Pm4::DrawParameters& parameters) {
    auto& next = hand.chain->Next();
    next.mesh.reset();
    const auto& mesh = draw.state->stages.mesh;
    if (!mesh.has_value()) return true;
    next.mesh = meshGridOf(context, *mesh, parameters);
    if (!next.mesh.has_value() || !meshWordsFit(draw.stages)) return false;
    std::optional<VkDeviceAddress> restarts = VkDeviceAddress{0};
    if (DrawChain::MeshRestarts(*draw.state, parameters)) restarts = placeRestarts(*context.recorder, parameters, draw.state->topology == VK_PRIMITIVE_TOPOLOGY_LINE_STRIP ? 2u : 3u, hand.chain->serial);
    if (!restarts.has_value()) return false;
    placeMeshWords(parameters, next.mesh->layerStride, *restarts != 0u, *restarts, next.block);
    totals.meshDraws++;
    return true;
}

inline DrawChain::Miss DrawRecorder::buildChain(Hand& hand, const Context& context, const Resolve::ResolvedDraw& draw, const Pm4::DrawParameters& parameters, std::uint64_t completed) {
    using DrawChain::Miss;
    auto& next = hand.chain->Next();
    const auto inputOf = [&](std::size_t ask) {
        const auto& at = hand.chainAsks[ask].at;
        return DrawInput{reinterpret_cast<VkBuffer>(static_cast<std::uintptr_t>(at.handle)), static_cast<VkDeviceSize>(at.offset)};
    };
    if (const auto miss = copyChangedInputs(hand, completed); miss != Miss::None) return miss;
    next.vertexCount = static_cast<std::uint32_t>(draw.stages.front().program.vertexAttributes.size());
    for (std::uint32_t index = 0; index < next.vertexCount; ++index) {
        const auto input = inputOf(index);
        next.vertexBuffers[index] = input.buffer;
        next.vertexOffsets[index] = input.offset;
    }
    const bool bindsIndices = parameters.indexed && !draw.state->stages.mesh.has_value();
    next.index = bindsIndices ? inputOf(next.vertexCount) : DrawInput{};
    next.indexType = !bindsIndices ? VK_INDEX_TYPE_MAX_ENUM : parameters.indexSize == 2u ? VK_INDEX_TYPE_UINT16 : VK_INDEX_TYPE_UINT32;
    for (auto& known : hand.chainKnown) {
        if (known.ask != ChainNoAsk) {
            known.device = hand.chainAsks[known.ask].at.device;
            ++chainCounts.knownServed;
        } else if (known.copies) {
            known.device = copyChainKnown(hand, context, known, completed);
            if (known.device != 0u) {
                ++chainCounts.knownCopied;
            } else if (const auto miss = mapChainKnown(hand, *context.recorder, known); miss != Miss::None) {
                return miss;
            }
        }
    }
    if (const auto miss = placeArguments(hand, context, parameters, completed); miss != Miss::None) return miss;
    next.block.fill(std::byte{0});
    for (std::uint32_t index = 0; index < draw.stages.size(); ++index) {
        const auto& program = draw.stages[index].program;
        const auto& push = program.words.pushConstants;
        if (push.empty()) continue;
        if (program.pushOffset + push.size() > next.block.size()) return Miss::Layout;
        const auto block = std::span(next.block).subspan(program.pushOffset);
        std::memcpy(block.data(), push.data(), push.size());
        if (const auto& slots = hand.chain->slots[index]; !slots.empty() && !DrawInputs::HasShaderData(*program.result)) {
            const auto offset = static_cast<std::size_t>(program.result->directSlotDword) * sizeof(std::uint32_t);
            if (offset + slots.size() * sizeof(std::uint32_t) > push.size()) return Miss::Layout;
            std::memcpy(block.data() + offset, slots.data(), slots.size() * sizeof(std::uint32_t));
        }
        if (program.variant != nullptr && program.variant->info.bindings.UsesPushData()) putChainKnown(hand, draw, index, block);
    }
    for (std::uint32_t set = 0; set < (hand.chain->split ? 2u : 1u); ++set) {
        for (std::uint32_t index = 0; index < hand.chain->wordCounts[set]; ++index) {
            const auto& binding = *hand.chain->words[set][index];
            const auto [words, slotOffset, slotEnd, blockBytes, known] = wordBlockOf(hand, draw, binding);
            auto& bytes = writeSetBytes;
            bytes.resize(blockBytes);
            if (!words.empty()) std::memcpy(bytes.data(), words.data(), words.size_bytes());
            if (bytes.size() > words.size_bytes()) std::memset(bytes.data() + words.size_bytes(), 0, bytes.size() - words.size_bytes());
            if (slotEnd != 0u) std::memcpy(bytes.data() + slotOffset, hand.chain->slots[binding.stage].data(), slotEnd - slotOffset);
            if (known) putChainKnown(hand, draw, binding.stage, bytes);
            const auto placed = placeWords(bytes, hand.chain->serial, completed);
            if (!placed.has_value()) return Miss::RingFull;
            next.offsets[set][index] = *placed;
        }
    }
    return Miss::None;
}

}

}
