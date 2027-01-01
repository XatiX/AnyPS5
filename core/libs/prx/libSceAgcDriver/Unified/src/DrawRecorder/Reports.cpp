#include "prx/libSceAgcDriver/Unified/src/DrawRecorder/Recorder.hpp"

namespace AgcDriver::Unified::Record {

namespace {

void printExistingPackets() {
    std::lock_guard lock(existingPacketMutex);
    if (existingPackets.empty()) return;
    std::string line = "[recode-packets] packets through the existing packet loop since the last line:";
    for (const auto& [key, count] : existingPackets) {
        char text[64];
        std::snprintf(text, sizeof(text), " q%llx:0x%02llx %llu", static_cast<unsigned long long>(key >> 32u), static_cast<unsigned long long>((key >> 8u) & 0xffu), static_cast<unsigned long long>(count));
        line += text;
    }
    char totals[320];
    std::snprintf(totals, sizeof(totals), "; recode stores into the mirror %llu, outside it %llu, at once (nothing in flight) %llu; copies in the mirror %llu, outside it %llu; occlusion dumps %llu (whole run)", static_cast<unsigned long long>(storesToMirror.load()), static_cast<unsigned long long>(storesBesideMirror.load()), static_cast<unsigned long long>(storesAtOnce.load()), static_cast<unsigned long long>(copiesInMirror.load()), static_cast<unsigned long long>(copiesBesideMirror.load()), static_cast<unsigned long long>(sampleDumpsLanded.load()));
    line += totals;
    line += "; " + LabelImports::Line() + " (" + std::to_string(storesThroughImports.load()) + " stores through them, " + std::to_string(storesRewrittenByCpu.load()) + " rewritten by the CPU before their batch landed)";
    const auto landed = storeLandings.exchange(0);
    const auto landedNanoseconds = storeLandingNanoseconds.exchange(0);
    const auto landedMax = storeLandingMaxNanoseconds.exchange(0);
    if (landed != 0u) {
        char delay[160];
        std::snprintf(delay, sizeof(delay), "; store landings since the last line %llu, %.1f us average and %.1f ms longest from recording to landing", static_cast<unsigned long long>(landed), static_cast<double>(landedNanoseconds) / static_cast<double>(landed) / 1e3, static_cast<double>(landedMax) / 1e6);
        line += delay;
    }
    std::fprintf(stderr, "%s\n", line.c_str());
    existingPackets.clear();
}

constexpr std::size_t ExtentsShown = 3;

inline DrawRecorder::CensusWatched& DrawRecorder::censusWatched() {
    static CensusWatched watched;
    return watched;
}

inline void DrawRecorder::watchCensusRange(std::uint64_t address, std::uint64_t bytes) {
    auto& watched = censusWatched();
    std::lock_guard lock(watched.mutex);
    if (watched.ranges.size() >= 8u || std::ranges::any_of(watched.ranges, [&](const auto& range) { return range.first == address; })) return;
    watched.ranges.emplace_back(address, bytes);
    watched.any.store(true, std::memory_order_release);
    std::fprintf(stderr, "[recode-writer] watching writers of bad census input 0x%llx+0x%llx\n", static_cast<unsigned long long>(address), static_cast<unsigned long long>(bytes));
}

inline void DrawRecorder::watchRecordEvent(const char* event, const Images::Surface& record, std::uint64_t program, const std::string& detail) {
    auto& watched = censusWatched();
    if (!watched.any.load(std::memory_order_acquire)) return;
    {
        std::lock_guard lock(watched.mutex);
        if (std::ranges::none_of(watched.ranges, [&](const auto& range) { return range.first < record.key.address + record.key.bytes && record.key.address < range.first + range.second; })) return;
    }
    static std::atomic<std::uint32_t> lines{0};
    if (lines.fetch_add(1, std::memory_order_relaxed) >= 400u) return;
    const auto& key = record.key;
    std::fprintf(stderr, "[recode-watch-record] %s record %p 0x%llx+0x%llx %ux%ux%u mips %u format %u tile %u dimension %u pitch %u xor %u gpu-newer %u mirror-stale %u by %016llx%s%s\n", event, static_cast<const void*>(&record), static_cast<unsigned long long>(key.address), static_cast<unsigned long long>(key.bytes), key.width, key.height, key.depth, key.mips, key.format, key.tileMode, key.dimension, key.pitch, key.pipeBankXor, record.gpuNewer ? 1u : 0u, record.mirrorStale ? 1u : 0u, static_cast<unsigned long long>(program), detail.empty() ? "" : ": ", detail.c_str());
}

inline void DrawRecorder::traceWriters(const Resolve::ResolvedDraw& work, const char* what) {
    auto& found = censusWatched();
    if (!found.any.load(std::memory_order_acquire) || work.stages.empty()) return;
    std::vector<std::pair<std::uint64_t, std::uint64_t>> ranges;
    {
        std::lock_guard lock(found.mutex);
        ranges = found.ranges;
    }
    const auto program = Downgrades::ProgramHash(work.stages.back().program.codeAddress);
    for (std::size_t index = 0; index < work.uses.size(); ++index) {
        const auto& use = work.uses[index];
        if (!use.write) continue;
        for (const auto& [address, bytes] : ranges) {
            if (use.address >= address + bytes || address >= use.address + use.size) continue;
            if (!writersSeen.insert({program, use.address}).second) continue;
            const char* kind = index >= work.imageBegin ? "image" : index >= work.targetBegin && index < work.targetEnd ? "target" : "memory";
            std::fprintf(stderr, "[recode-writer] %016llx %s writes %s 0x%llx+0x%llx over 0x%llx\n", static_cast<unsigned long long>(program), what, kind, static_cast<unsigned long long>(use.address), static_cast<unsigned long long>(use.size), static_cast<unsigned long long>(address));
        }
    }
}

inline void DrawRecorder::noteUses(const Resolve::ResolvedDraw& work, const char* what) {
    traceWriters(work, what);
    if (!Downgrades::Active() || work.stages.empty()) return;
    const auto code = work.stages.back().program.codeAddress;
    if (!usesNoted.insert(code).second) return;
    std::string line = "[recode-uses] ";
    char text[96];
    std::snprintf(text, sizeof(text), "%016llx %s:", static_cast<unsigned long long>(Downgrades::ProgramHash(code)), what);
    line += text;
    constexpr std::size_t Shown = 28;
    std::size_t memoryShown = 0;
    std::size_t memoryHidden = 0;
    for (const bool memoryPass : {false, true}) {
        for (std::size_t index = 0; index < work.uses.size(); ++index) {
            const auto& use = work.uses[index];
            const bool memory = index < work.imageBegin && !(index >= work.targetBegin && index < work.targetEnd);
            if (memory != memoryPass) continue;
            if (memory && memoryShown++ >= Shown) {
                ++memoryHidden;
                continue;
            }
            const char* kind = !memory && index >= work.imageBegin ? "image" : memory ? "memory" : "target";
            std::snprintf(text, sizeof(text), " %s %s 0x%llx+0x%llx", use.write ? "WRITE" : "read", kind, static_cast<unsigned long long>(use.address), static_cast<unsigned long long>(use.size));
            line += text;
        }
    }
    if (memoryHidden != 0u) line += " ... " + std::to_string(memoryHidden) + " more memory ranges";
    for (const auto& stage : work.stages) {
        if (stage.program.variant == nullptr) continue;
        const auto& infos = stage.program.variant->info.info.knownBuffers;
        const auto written = static_cast<std::size_t>(std::ranges::count_if(infos, [](const ShaderRecompiler::KnownBuffer& known) { return known.written; }));
        line += "; known buffers " + std::to_string(infos.size()) + " (" + std::to_string(written) + " written), stores through addresses " + (stage.program.result != nullptr && Graphics::ShaderStoresThroughAddresses(stage.program.result->spirv) ? "yes" : "no");
    }
    std::fprintf(stderr, "%s\n", line.c_str());
}

inline std::string DrawRecorder::Line() {
    std::lock_guard lock(mutex);
    printExistingPackets();
    std::fprintf(stderr, "%s\n", StageCosts::Line(ResidencyService::Get().Frame()).c_str());
    if (const auto lists = ReadLists::CensusLine(ResidencyService::Get().Frame()); !lists.empty()) std::fputs(lists.c_str(), stderr);
    if (const auto planned = RecordPlans::CensusLine(); !planned.empty()) std::fputs(planned.c_str(), stderr);
    if (DrawChain::Chosen() != DrawChain::Mode::Off) {
        std::fprintf(stderr, "%s\n", DrawChain::Line(chainCounts, chainCountsBefore).c_str());
        chainCountsBefore = chainCounts;
    }
    if (DrawPacks::Chosen() != DrawChain::Mode::Off) {
        std::fprintf(stderr, "%s\n%s\n", DrawPacks::Line(packCounts, packCountsBefore).c_str(), DrawPacks::WriterLine().c_str());
        if (const auto encoded = EncodedDraws::Line(); !encoded.empty()) std::fprintf(stderr, "%s\n", encoded.c_str());
        packCountsBefore = packCounts;
    }
    if (shortDispatchAllowed()) std::fprintf(stderr, "%s\n", computeLine().c_str());
    if (const auto writes = HostWrites::CensusLine(); !writes.empty()) std::fputs(writes.c_str(), stderr);
    if (!totals.sampledCreations.empty()) {
        std::vector<std::pair<std::uint64_t, std::string>> top;
        for (const auto& [shape, count] : totals.sampledCreations) top.emplace_back(count, shape);
        std::ranges::sort(top, std::greater<>());
        std::string line = "[recode-sampled-creations] records made from memory for a sampled read, most repeated:";
        for (std::size_t index = 0; index < top.size() && index < 12u; ++index) line += " [" + std::to_string(top[index].first) + "x " + top[index].second + "]";
        std::fprintf(stderr, "%s; %zu shapes\n", line.c_str(), top.size());
        totals.sampledCreations.clear();
    }
    if (!totals.shapeHandOvers.empty()) {
        std::vector<std::pair<std::uint64_t, const ShapeHandOverKey*>> top;
        top.reserve(totals.shapeHandOvers.size());
        for (const auto& [key, count] : totals.shapeHandOvers) top.emplace_back(count, &key);
        std::ranges::sort(top, [](const auto& a, const auto& b) { return a.first > b.first; });
        std::string line = "[recode-shape-handovers] records retired for another shape, most repeated:";
        if (totals.pendingGhostsDeferred != 0u || !pendingGhosts.empty()) {
            const auto mib = [](std::uint64_t bytes) { return static_cast<double>(bytes) / 1048576.0; };
            std::fprintf(stderr, "[recode-ghosts] deferred %llu, dropped %llu (%.1f MiB saved), flushed %llu (%.1f MiB: unattributed %llu/%.1f, reader %llu/%.1f, writer %llu/%.1f, seed %llu/%.1f, cap %llu/%.1f, age %llu/%.1f, other %llu/%.1f), rest kept %llu (%.1f MiB), held %zu (%.1f MiB)",
                         static_cast<unsigned long long>(totals.pendingGhostsDeferred), static_cast<unsigned long long>(totals.pendingGhostsDropped), mib(totals.pendingGhostsSavedBytes),
                         static_cast<unsigned long long>(totals.pendingGhostsFlushed), mib(totals.pendingGhostsFlushedBytes),
                         static_cast<unsigned long long>(totals.pendingGhostsFlushCount[0]), mib(totals.pendingGhostsFlushBytes[0]),
                         static_cast<unsigned long long>(totals.pendingGhostsFlushCount[1]), mib(totals.pendingGhostsFlushBytes[1]),
                         static_cast<unsigned long long>(totals.pendingGhostsFlushCount[2]), mib(totals.pendingGhostsFlushBytes[2]),
                         static_cast<unsigned long long>(totals.pendingGhostsFlushCount[3]), mib(totals.pendingGhostsFlushBytes[3]),
                         static_cast<unsigned long long>(totals.pendingGhostsFlushCount[4]), mib(totals.pendingGhostsFlushBytes[4]),
                         static_cast<unsigned long long>(totals.pendingGhostsFlushCount[5]), mib(totals.pendingGhostsFlushBytes[5]),
                         static_cast<unsigned long long>(totals.pendingGhostsFlushCount[6]), mib(totals.pendingGhostsFlushBytes[6]),
                         static_cast<unsigned long long>(totals.pendingGhostsKept), mib(totals.pendingGhostsKeptBytes),
                         pendingGhosts.size(), mib(pendingGhostBytes));
            if (!totals.pendingGhostsUnattributedPrograms.empty()) {
                std::vector<std::pair<std::uint64_t, std::pair<std::uint64_t, std::uint64_t>>> culprits(totals.pendingGhostsUnattributedPrograms.begin(), totals.pendingGhostsUnattributedPrograms.end());
                std::ranges::sort(culprits, [](const auto& a, const auto& b) { return a.second.second != b.second.second ? a.second.second > b.second.second : a.second.first > b.second.first; });
                std::fprintf(stderr, "; top unattributed:");
                for (std::size_t idx = 0; idx < culprits.size() && idx < 6u; ++idx) {
                    std::fprintf(stderr, " [%016llx %llux %.1f MiB]", static_cast<unsigned long long>(culprits[idx].first), static_cast<unsigned long long>(culprits[idx].second.first), mib(culprits[idx].second.second));
                }
            }
            std::fputc(10, stderr);
        }
        for (std::size_t index = 0; index < top.size() && index < 8u; ++index) {
            const auto& key = *top[index].second;
            char pair[320];
            if (key.bufferWrite) {
                std::snprintf(pair, sizeof(pair), "buffer write 0x%llx+0x%llx by %016llx retired %ux%ux%u mips %u format %u at +0x%llx", static_cast<unsigned long long>(key.address), static_cast<unsigned long long>(key.bytes), static_cast<unsigned long long>(key.programHash), key.heldWidth, key.heldHeight, key.heldDepth, key.heldMips, key.heldFormat, 0ull);
            } else {
                const int written = std::snprintf(pair, sizeof(pair), "%s %ux%ux%u mips %u format %u dim %u by %016llx retired %ux%ux%u mips %u format %u dim %u", key.origin != nullptr ? key.origin : "", key.width, key.height, key.depth, key.mips, key.format, key.dimension, static_cast<unsigned long long>(key.programHash), key.heldWidth, key.heldHeight, key.heldDepth, key.heldMips, key.heldFormat, key.heldDimension);
                if (written > 0 && static_cast<std::size_t>(written) < sizeof(pair) && key.sameShape) {
                    std::snprintf(pair + written, sizeof(pair) - static_cast<std::size_t>(written), " (address %+lld, bytes %llu/%llu, tile %u/%u, pitch %u/%u, xor %u/%u)", static_cast<long long>(key.delta), static_cast<unsigned long long>(key.bytes), static_cast<unsigned long long>(key.heldBytes), key.tileMode, key.heldTileMode, key.pitch, key.heldPitch, key.pipeBankXor, key.heldPipeBankXor);
                }
            }
            line += " [" + std::to_string(top[index].first) + "x asked " + pair + "]";
        }
        std::fprintf(stderr, "%s\n", line.c_str());
        totals.shapeHandOvers.clear();
    }
    std::fprintf(stderr, "[recode-record-split] ms: write-backs for readers %.1f, hand-overs for writers %.1f, deferred images %.1f; inputs %.1f, targets and pipeline %.1f, open batch %.1f, input copies and sets %.1f, push and draw inputs %.1f, uploads and stores %.1f, pass access %.1f, start pass %.1f, binds and draw %.1f\n", totals.preSplit[0] / 1e6, totals.preSplit[1] / 1e6, totals.preSplit[2] / 1e6, totals.recordSplit[0] / 1e6, totals.recordSplit[1] / 1e6, totals.recordSplit[2] / 1e6, totals.recordSplit[3] / 1e6, totals.recordSplit[4] / 1e6, totals.recordSplit[5] / 1e6, totals.recordSplit[6] / 1e6, totals.recordSplit[7] / 1e6, totals.recordSplit[8] / 1e6);
    std::fprintf(stderr, "[recode-dispatch-split] ms: pre %.1f, deferred %.1f, sets and known %.1f, decode and uploads %.1f, dispatch %.1f, post %.1f\n", totals.dispatchSplit[0] / 1e6, totals.dispatchSplit[1] / 1e6, totals.dispatchSplit[2] / 1e6, totals.dispatchSplit[3] / 1e6, totals.dispatchSplit[4] / 1e6, totals.dispatchSplit[5] / 1e6);
    std::fprintf(stderr, "[recode-hot-split] ms: unmapped %.1f, dirtyCheck %.1f, consumeIn %.1f, uploads %.1f; dispCopy %.1f, dispTable %.1f, storage %.1f, sampled %.1f\n", totals.hotSplit[0] / 1e6, totals.hotSplit[1] / 1e6, totals.hotSplit[2] / 1e6, totals.hotSplit[3] / 1e6, totals.hotSplit[4] / 1e6, totals.hotSplit[5] / 1e6, totals.hotSplit[6] / 1e6, totals.hotSplit[7] / 1e6);
    std::fprintf(stderr, "[recode-detail-split] ms: table(retire %.1f, changed %.1f, rebind %.1f, build %.1f); known(sets %.1f, serve %.1f, copy %.1f, args %.1f)\n", totals.tableSplit[0] / 1e6, totals.tableSplit[1] / 1e6, totals.tableSplit[2] / 1e6, totals.tableSplit[3] / 1e6, totals.knownSplit[0] / 1e6, totals.knownSplit[1] / 1e6, totals.knownSplit[2] / 1e6, totals.knownSplit[3] / 1e6);
    std::fprintf(stderr, "[recode-sub-split] ms: serve(write %.1f, pages %.1f, owned %.1f, mapped %.1f); rebind(setup %.1f, hit %.1f, miss %.1f, storage %.1f); dpre(guard %.1f, tape %.1f, wb %.1f, ho %.1f)\n", totals.serveSub[0] / 1e6, totals.serveSub[1] / 1e6, totals.serveSub[2] / 1e6, totals.serveSub[3] / 1e6, totals.rebindSub[0] / 1e6, totals.rebindSub[1] / 1e6, totals.rebindSub[2] / 1e6, totals.rebindSub[3] / 1e6, totals.dispatchPreSplit[0] / 1e6, totals.dispatchPreSplit[1] / 1e6, totals.dispatchPreSplit[2] / 1e6, totals.dispatchPreSplit[3] / 1e6);
    if (surfaceDetiler != nullptr) {
        const auto detile = surfaceDetiler->TakeCounts();
        std::fprintf(stderr, "[recode-drain-split] calls %llu, surfaces %llu (%.1f MiB), disp %llu; ms: serve %.1f, upload %.1f, direct %.1f, throughBuf %.1f; scratch %llu hits / %llu misses; partial write-backs in place %llu, through a copy %llu\n", static_cast<unsigned long long>(detile.recordCalls), static_cast<unsigned long long>(detile.surfaces), static_cast<double>(detile.bytes) / 1048576.0, static_cast<unsigned long long>(detile.dispatches), static_cast<double>(detile.serveNs) / 1e6, static_cast<double>(detile.uploadNs) / 1e6, static_cast<double>(detile.directNs) / 1e6, static_cast<double>(detile.throughBufNs) / 1e6, static_cast<unsigned long long>(detile.scratchHits), static_cast<unsigned long long>(detile.scratchMisses), static_cast<unsigned long long>(detile.writeBacksInPlace), static_cast<unsigned long long>(detile.writeBacksStaged));
    }
    const auto pipelineCounts = takePipelineCounts();
    char text[768];
    const auto draws = totals.recorded + totals.refused;
    const auto ring = space.has_value() ? space->TakeCounts() : RingCounts{};
    std::snprintf(text, sizeof(text), "[recode-record] %llu recorded, %llu dropped, %llu to the existing path, %.1f us per draw; %llu indirect (%llu argument snapshots); ring %llu allocations, %.1f MiB, %llu wraps, %llu full; %llu descriptor pools", static_cast<unsigned long long>(totals.recorded), static_cast<unsigned long long>(totals.refused), static_cast<unsigned long long>(totals.existing), draws == 0 ? 0.0 : static_cast<double>(totals.nanoseconds) / 1000.0 / static_cast<double>(draws), static_cast<unsigned long long>(totals.indirect), static_cast<unsigned long long>(totals.snapshotArguments), static_cast<unsigned long long>(ring.allocations), static_cast<double>(ring.bytes) / 1048576.0, static_cast<unsigned long long>(ring.wraps), static_cast<unsigned long long>(ring.full), static_cast<unsigned long long>(totals.pools));
    std::string line = text;
    line += "; linear target stores " + std::to_string(totals.linearStores);
    line += "; batch moved before the pass " + std::to_string(totals.batchMoves);
    line += "; passes " + std::to_string(totals.passesBegun) + " begun, " + std::to_string(totals.passesContinued) + " draws continued, " + std::to_string(totals.passFeedback) + " broken by a target read";
    line += " (begun after:";
    for (std::size_t index = 1; index < Graphics::PassBreakCount; ++index) {
        if (totals.passBreaks[index] != 0u) line += std::string(" ") + Graphics::PassBreakNames[index] + " " + std::to_string(totals.passBreaks[index]);
    }
    if (!totals.forcedWhy.empty()) {
        constexpr std::array<const char*, 8> Whys{"incomplete", "reads its target", "stores images", "patched arguments", "a clear waits", "color layout", "depth to sample", "color to sample"};
        constexpr std::array<const char*, 8> Depths{"", "depth layout: sampled", "depth layout: sampled and written", "depth layout: sampled and only stencil written", "depth layout: sampled beside a clear", "depth layout: written", "depth layout: only stencil written", "depth layout: other"};
        std::vector<std::pair<std::uint64_t, std::uint32_t>> whys;
        for (const auto& [why, count] : totals.forcedWhy) whys.emplace_back(count, why);
        std::ranges::sort(whys, std::greater<>());
        line += "; passes begun because";
        for (const auto& [count, why] : whys | std::views::take(16)) {
            line += " [";
            for (std::size_t bit = 0; bit < Whys.size(); ++bit) {
                if ((why >> bit & 1u) != 0u) line += std::string(Whys[bit]) + ", ";
            }
            line += std::string(Depths[why >> 8u & 7u]) + ((why & 4096u) != 0u ? "depth read and written across a wait" : "") + ((why & 2048u) != 0u ? ", no wait since the last draw] " : "] ") + std::to_string(count);
        }
    }
    line += "; forced by incomplete " + std::to_string(totals.forcedIncomplete) + ", image stores " + std::to_string(totals.forcedStores) + ", indirect in place " + std::to_string(totals.forcedIndirect) + ", indirect count " + std::to_string(totals.forcedCount) + ")";
    line += "; passes begun on their own " + std::to_string(totals.passesStarted);
    constexpr std::array<const char*, static_cast<std::size_t>(PassStartMiss::Count)> StartNames{"", "pipeline", "kind of draw", "buffer writes", "stores through addresses", "not wanted", "memory", "clears", "images", "targets", "depth updates", "queued stores", "same pass", "continued", "targets not kept"};
    const char* startSeparator = " (not because of ";
    for (std::size_t index = 0; index < StartNames.size(); ++index) {
        if (totals.passStartMisses[index] == 0u) continue;
        line += startSeparator + std::string(StartNames[index]) + " " + std::to_string(totals.passStartMisses[index]);
        startSeparator = ", ";
    }
    if (*startSeparator == ',') line += ")";
    constexpr std::array<const char*, static_cast<std::size_t>(RunEnd::Count)> EndNames{"nothing left", "step", "pipeline", "comparison", "stages", "depth aspects", "images picked on the card", "setup not prepared", "depth read and written in turn", "sleeping pages", "pack", "writes", "images", "reads through addresses", "data", "pass", "failure"};
    line += "; rows of draws " + std::to_string(totals.runs) + " (ended by";
    const char* endSeparator = " ";
    for (std::size_t index = 0; index < EndNames.size(); ++index) {
        if (totals.runEnds[index] == 0u) continue;
        line += endSeparator + std::string(EndNames[index]) + " " + std::to_string(totals.runEnds[index]);
        endSeparator = ", ";
    }
    for (std::size_t index = 0; index < totals.runMisses.size(); ++index) {
        if (totals.runMisses[index] == 0u) continue;
        line += endSeparator + std::string(DrawChain::MissName(static_cast<DrawChain::Miss>(index))) + " " + std::to_string(totals.runMisses[index]);
        endSeparator = ", ";
    }
    line += ")";
    line += "; strips with restarts read by the processor " + std::to_string(totals.meshRestartsRead) + ", converted by the card " + std::to_string(totals.meshRestartsConverted) + ", unchanged since " + std::to_string(totals.meshRestartsKept);
    line += "; image tables asked for again with nothing noted since " + std::to_string(totals.tableImageRepeats);
    line += "; open passes taken up again " + std::to_string(totals.passBasesOpened) + ", draws that missed all the same " + std::to_string(totals.passStartsInVain);
    line += "; mesh arguments converted ahead " + std::to_string(totals.convertedMeshArguments);
    line += "; storage images written by draws " + std::to_string(totals.drawStorageWrites);
    line += "; small known writes stored straight through their import " + std::to_string(totals.directWrites) + " (" + std::to_string(smallWrites.size()) + " addresses seen)";
    line += "; target memo " + std::to_string(totals.targetMemoHits) + " hits, " + std::to_string(totals.targetMemoMisses) + " misses (not remembered " + std::to_string(totals.targetMemoRefusals[0]) + ", another pass " + std::to_string(totals.targetMemoRefusals[1]) + ", diagnostics " + std::to_string(totals.targetMemoRefusals[2]) + ", metadata clears pending " + std::to_string(totals.targetMemoRefusals[3]) + ", a surface retired " + std::to_string(totals.targetMemoRefusals[4]) + ", other colours " + std::to_string(totals.targetMemoRefusals[5]) + ", other depth " + std::to_string(totals.targetMemoRefusals[6]) + ", record retired " + std::to_string(totals.targetMemoRefusals[7]) + "); " + std::to_string(totals.deferredReads) + " draws with reads bound at record";
    line += "; decode reads " + std::to_string(totals.quietDecodeReads) + " clean without the page table's lock, " + std::to_string(totals.lockedDecodeReads) + " checked under it";
    line += "; draw store flushes " + std::to_string(totals.storeFlushNanoseconds / 1000000u) + " ms, decode reads and uploads " + std::to_string(totals.decodeReadNanoseconds / 1000000u) + " ms, compare flushes " + std::to_string(totals.compareFlushNanoseconds / 1000000u) + " ms";
    line += "; residency updates landed " + std::to_string(totals.residencyLands) +"; known-write landings joined to their batch's " + std::to_string(totals.landingsJoined);
    line += "; known buffers " + std::to_string(totals.knownServed) + " served, " + std::to_string(totals.knownMapped) + " mapped (" + std::to_string(totals.knownPaged) + " paged in), " + std::to_string(totals.knownCopied) + " copied (" + std::to_string(totals.knownPendingOverlays) + " over unlanded GPU writes with " + std::to_string(totals.knownPendingPieces) + " pieces from the mirror, " + std::to_string(totals.knownGpuWritten) + " GPU-written ranges not copied, " + std::to_string(totals.knownDirtyCopies) + " CPU-dirty ranges a compute program would have read from its owned region), " + std::to_string(totals.knownRefused) + " unresolved, " + std::to_string(totals.knownPrefixes) + " bound to their mapped prefix, " + std::to_string(totals.knownPadded) + " shorter than the reads at fixed positions and copied with zeros behind them, " + std::to_string(totals.knownTails) + " of those not copied, " + std::to_string(totals.knownSkipped) + " skipped (" + std::to_string(totals.knownPointers) + " of them pointers); known writes " + std::to_string(totals.knownWritten) + " direct (" + std::to_string(totals.knownWriteBytes >> 10u) + " KiB landed), " + std::to_string(totals.knownWriteLookups) + " through the page table, " + std::to_string(totals.knownWriteNotesSkipped) + " repeat notes skipped";
    line += "; draw inputs " + std::to_string(totals.inputsWritten) + " after CPU writes (" + std::to_string(totals.inputsCopied) + " copied into the ring), " + std::to_string(totals.inputsMirrored) + " read from the mirror, " + std::to_string(totals.inputsAliased) + " aliased, " + std::to_string(totals.inputsMerged) + " served with an overlapping input";
    std::snprintf(text, sizeof(text), "; draw phases surfaces %.1f ms, targets %.1f ms (colour %.1f, depth %.1f, drain %.1f), pipelines %.1f ms, owned uploads %.1f ms", static_cast<double>(totals.surfaceNanoseconds) / 1e6, static_cast<double>(totals.targetNanoseconds) / 1e6, static_cast<double>(totals.targetColorNanoseconds) / 1e6, static_cast<double>(totals.targetDepthNanoseconds) / 1e6, static_cast<double>(totals.targetDrainNanoseconds) / 1e6,static_cast<double>(totals.graphicsPipelineNanoseconds) / 1e6, static_cast<double>(totals.uploadNanoseconds) / 1e6);
    line += text;
    std::snprintf(text, sizeof(text), "; dispatches %llu recorded (%llu indirect, %llu storage images written, %llu overlapped with the one before, %llu after other commands, %llu in conflict with the run), %llu to the existing path, %.1f us per dispatch; compute pipelines %zu held, %llu queued (%llu ahead of recording), %llu built in %.1f ms, %zu building, %zu failed", static_cast<unsigned long long>(totals.dispatches), static_cast<unsigned long long>(totals.indirectDispatches), static_cast<unsigned long long>(totals.storageWrites), static_cast<unsigned long long>(totals.dispatchesOverlapped), static_cast<unsigned long long>(totals.dispatchesAfterOther), static_cast<unsigned long long>(totals.dispatchesInConflict), static_cast<unsigned long long>(totals.dispatchExisting), totals.dispatches == 0 ? 0.0 : static_cast<double>(totals.dispatchNanoseconds) / 1000.0 / static_cast<double>(totals.dispatches), pipelineCounts.held, static_cast<unsigned long long>(pipelinesQueued.load(std::memory_order_relaxed)), static_cast<unsigned long long>(pipelinesPrebuilt.load(std::memory_order_relaxed)), static_cast<unsigned long long>(pipelineCounts.built), static_cast<double>(pipelineCounts.nanoseconds) / 1e6, pipelineCounts.building, pipelineCounts.failed);
    line += text;
    if (overlapsWithinEpoch()) {
        std::snprintf(text, sizeof(text), "; overlap within a barrier epoch: %llu clash with an image or an argument, %llu kept apart (%llu for reads and %llu for writes at unknown addresses), %llu argument checks recorded ahead, %llu used", static_cast<unsigned long long>(totals.dispatchesClashing), static_cast<unsigned long long>(totals.dispatchesApart), static_cast<unsigned long long>(totals.dispatchesApartReads), static_cast<unsigned long long>(totals.dispatchesApartStores), static_cast<unsigned long long>(totals.argumentChecksAhead), static_cast<unsigned long long>(totals.argumentChecksReused));
        line += text;
    }
    line += "; pipeline builders " + std::to_string(pipelineCounts.builders) + " threads, at most " + std::to_string(pipelineCounts.mostAtOnce) + " builds at once, helper merges " + std::to_string(helperMergesAtOnce.load(std::memory_order_relaxed)) + " at once, " + std::to_string(helperMergesBuilt.load(std::memory_order_relaxed)) + " built behind, " + std::to_string(helperMergesSkipped.load(std::memory_order_relaxed)) + " skipped, " + std::to_string(helperMergesRefused.load(std::memory_order_relaxed)) + " refused, " + std::to_string(helperMerges.Waiting()) + " waiting";
    std::snprintf(text, sizeof(text), "; table maps %llu hits, %llu uploads (%.1f MiB), %llu retired, %zu held (%.1f MiB); table images %llu reused, %llu bound (%llu whole), %llu elements bound, %llu checked for a refresh, %llu depth kept, %llu retired, %zu held, %llu rebased (%llu elements kept, %llu changed), elements stale %llu touched and %llu unbound; compressed records beside another format %llu; consumes for CPU-written mirror inputs %llu",static_cast<unsigned long long>(totals.mapHits), static_cast<unsigned long long>(totals.mapUploads), static_cast<double>(totals.mapUploadBytes) / 1048576.0, static_cast<unsigned long long>(totals.mapRetired), maps.size(), static_cast<double>(mapBytes) / 1048576.0, static_cast<unsigned long long>(totals.tableImageHits), static_cast<unsigned long long>(totals.tableImageBuilds), static_cast<unsigned long long>(totals.tableImageWhole), static_cast<unsigned long long>(totals.tableImageBinds), static_cast<unsigned long long>(totals.tableImageRefreshes), static_cast<unsigned long long>(totals.tableImageDepthKept), static_cast<unsigned long long>(totals.tableImageRetired), tableImages.size(), static_cast<unsigned long long>(totals.tableImageRebased), static_cast<unsigned long long>(totals.tableImageRebasedKept), static_cast<unsigned long long>(totals.tableImageRebasedChanged), static_cast<unsigned long long>(totals.tableImageStaleTouched), static_cast<unsigned long long>(totals.tableImageStaleUnbound), static_cast<unsigned long long>(totals.compressedAliases), static_cast<unsigned long long>(inputConsumes().load(std::memory_order_relaxed)));
    line += text;
    line += "; table maps written ahead " + std::to_string(totals.mapsPrepared) + " (large ones copied when recorded " + std::to_string(totals.mapsCopiedLarge) + "), tables given up unused while slots or video memory are short " + std::to_string(totals.tablesDroppedUnused) + ", taken over while still referenced " + std::to_string(totals.tablesTakenOver) + ", changed back to an older version " + std::to_string(totals.tablesReturned) + ", followed the version they were built from " + std::to_string(totals.tablesFromPrevious) + ", changes listed by the mirror " + std::to_string(totals.tableChangesListed) + ", chains opened from another " + std::to_string(totals.tableLineagesOpened) + ", moved whole " + std::to_string(totals.tableFullRebases) + ", owner runs built " + std::to_string(totals.tableOwnerRunsBuilt) + " of " + std::to_string(totals.tableOwnerRunsHeld);
    line += "; table retirement full sweeps " + std::to_string(totals.tableRetirementFullSweeps) + ", records indexed to tables " + std::to_string(recordTables.size()) + "; tessellated draws " + std::to_string(totals.tessellationDraws) + "; whole table builds new " + std::to_string(totals.tableWholeNew) + ", for a depth change " + std::to_string(totals.tableWholeDepth) + "; depth-only refreshes " + std::to_string(totals.tableDepthRefreshes) + " rebinding " + std::to_string(totals.tableDepthRebinds) + " positions";
    line += "; table image entries dropped for retired records " + std::to_string(totals.tableImageEntriesDropped);
    line += "; memory changes read for tables " + std::to_string(tableChanges.Counts().notes) + ", over a table's image " + std::to_string(tableChanges.Counts().kept) + " in " + std::to_string(tableChanges.Ranges()) + " places (" + std::to_string(tableChanges.Counts().evicted) + " places dropped, " + std::to_string(tableChanges.Counts().lost) + " changes lost), whole tables checked " + std::to_string(totals.tableChangesWhole) + ", images asked for a refresh " + std::to_string(totals.tableImageRefreshesAsked) + ", compared " + std::to_string(totals.tableChangesCompared) + " (" + std::to_string(totals.tableChangesMissed) + " missed, " + std::to_string(totals.tableChangesTooFar) + " too far back to compare); map tails patched " + std::to_string(totals.tableTailsPatched) + " (" + std::to_string(totals.tableTailsDiffering) + " differing)";
    line += "; surfaces promoted to storage/mutable " + std::to_string(totals.surfacesPromoted) + " (metadata " + std::to_string(totals.surfacesPromotedBy[0]) + ", feedback " + std::to_string(totals.surfacesPromotedBy[1]) + ", target format " + std::to_string(totals.surfacesPromotedBy[2]) + ", storage " + std::to_string(totals.surfacesPromotedBy[3]) + ", sampled format " + std::to_string(totals.surfacesPromotedBy[4]) + ", display " + std::to_string(totals.surfacesPromotedBy[5]) + "); records made for a sampled shape after a hand-over " + std::to_string(totals.sampledRecordsCreated) + " (table images kept as placeholders after a write of another shape " + std::to_string(totals.tableOverwrittenKept) + ", bound again to a record of their shape " + std::to_string(totals.tableOverwrittenRevived) + ", memory changes skipped for them " + std::to_string(totals.tableOverwrittenSkipped) + ", woken by a record made at their address " + std::to_string(totals.tableOverwrittenWoken) + ", kept across tables " + std::to_string(totals.overwrittenShapesKept) + ", dropped from that memory " + std::to_string(totals.overwrittenShapesDropped) + ")" + " (direct " + std::to_string(totals.sampledCreatedBy[0]) + ", direct over GPU-written memory " + std::to_string(totals.sampledCreatedBy[1]) + ", table " + std::to_string(totals.sampledCreatedBy[2]) + ", table over GPU-written memory " + std::to_string(totals.sampledCreatedBy[3]) + ")" + ", new storage records started from their memory " + std::to_string(totals.storageRecordsSeeded) + "; new chains zeroed " + std::to_string(totals.zeroedChains);
    if (metadataClears != nullptr) {
        const auto metadata = metadataClears->TakeCounts();
        line += "; metadata clears: DCC writes " + std::to_string(metadata.pendingDcc) + ", CMASK writes " + std::to_string(metadata.pendingCmask) + ", left to the next target " + std::to_string(totals.staleMetadataClears) + ", older than the content " + std::to_string(totals.outdatedMetadataClears) + ", applied to records " + std::to_string(totals.metadataClears) + " (DCC " + std::to_string(metadata.dccApplied) + " optimal " + std::to_string(metadata.dccOptimalApplied) + ", CMASK " + std::to_string(metadata.cmaskApplied) + " optimal " + std::to_string(metadata.cmaskOptimalApplied) + "), refused " + std::to_string(metadata.refused) + ", DCC checks that found keys that disagree (not applied) " + std::to_string(metadata.dccMixed) + ", metadata set to expanded after a check " + std::to_string(metadata.expanded) + ", pending from writes before the target was seen " + std::to_string(metadata.earlyWrites) + ", metadata moved by a shader's descriptor " + std::to_string(metadata.movedPlaces) + " (clears found there " + std::to_string(metadata.movedPlaceClears) + ", on pictures never drawn to " + std::to_string(metadata.foundPlaces) + ")";
    }
    if (htileClears != nullptr) {
        const auto outcomes = htileClears->TakeOutcomes();
        line += "; HTILE checks finished: every tile cleared " + std::to_string(outcomes.cleared) + ", no tile cleared " + std::to_string(outcomes.untouched) + ", tiles disagree (not applied) " + std::to_string(outcomes.mixed);
    }
    line += "; records written back for buffer readers " + std::to_string(totals.readerWriteBacks) + " (" + std::to_string(totals.readerWriteBackBytes >> 20u) + " MiB, " + std::to_string(totals.readerWriteBackRefusals) + " refused, " + std::to_string(totals.readerStale) + " skipped: memory changed since their GPU write), handed over before a buffer writer " + std::to_string(totals.writerHandOvers);
    line += "; GPU-written records replaced by another shape without a write-back " + std::to_string(totals.shapesReplaced) + ", records started cleared over them " + std::to_string(totals.recordsStartedCleared) + "; hand-overs kept through memory: " + std::to_string(totals.shapesKeptForLayers) + " over a layer run, " + std::to_string(totals.shapesKeptCpuContent) + " over CPU content, " + std::to_string(totals.shapesKeptChanged) + " over memory changed by no record since the GPU write, " + std::to_string(totals.shapesKeptPartial) + " not covered by the new shape, " + std::to_string(totals.writtenBackUnderLive) + " changed only by live records and written back anyway, " + std::to_string(totals.ownRecordsRestamped) + " records re-stamped after their own writer's range note, " + std::to_string(totals.writeBackSelfRestamps) + " after their own write-back, " + std::to_string(totals.writeBackNewerRestamps) + " newer records after an older write-back over them, " + std::to_string(totals.olderWrittenBackFirst) + " older overlapping records written back before a newer one, " + std::to_string(totals.targetsKeptForReads) + " live targets of the draw kept through a read of another shape over them, " + std::to_string(totals.colourKeptOverDepth) + " GPU-written colour records kept through a depth write-back over them, " + std::to_string(totals.shapesReadFirst) + " lookups for a sampled or read-only shape";
    if (!totals.dropSources.empty()) {
        line += "; dropped hand-overs by ownerless change source:";
        for (const auto& [source, count] : totals.dropSources) line += " " + source + " " + std::to_string(count) + ",";
        line.pop_back();
    }
    if (!totals.overwrittenDropSources.empty()) {
        line += "; overwritten table shapes forgotten by:";
        for (const auto& [source, count] : totals.overwrittenDropSources) line += " " + source + " " + std::to_string(count) + ",";
        line.pop_back();
    }
    if (!totals.foreignOverlaps.empty()) {
        line += "; dispatch writes over live GPU-written records of other work by use kind:";
        for (const auto& [kind, count] : totals.foreignOverlaps) line += " " + kind + " " + std::to_string(count) + ",";
        line.pop_back();
    }
    line += "; read shapes kept beside another shape " + std::to_string(totals.readShapesKept) + " (" + std::to_string(totals.readShapesRetiredOnWrite) + " retired at another shape's first GPU write, " + std::to_string(totals.readSizesKeptOverWrites) + " GPU-written records kept beside a read of another size, " + std::to_string(totals.blockTexelViews) + " handed over between block-compressed and texel views, " + std::to_string(totals.readOffsetsKeptOverWrites) + " beside a read at another base address)";
    line += "; records handed to another shape " + std::to_string(totals.shapesHandedOver) + " (" + std::to_string(totals.writeBacks) + " written back into the mirror, " + std::to_string(totals.writeBackBytes >> 20u) + " MiB, " + writeBacksByAskText() + ", " + std::to_string(totals.staleShapes) + " not written back: memory changed since their GPU write, " + std::to_string(totals.writeBacksUnserved) + " retired unwritten: the write-back was refused); draws with a recode depth record " + std::to_string(totals.depthRecordDraws) + " (" + std::to_string(Images::Depths().Size()) + " records, " + std::to_string(Images::Depths().Counts().cleared) + " started from their clear value, " + std::to_string(Images::Depths().Counts().refused) + " refused, " + std::to_string(Images::Depths().Counts().superseded) + " superseded by a record over their memory, " + std::to_string(Images::Depths().Counts().retired) + " retired by colour or storage writes, " + std::to_string(Images::Depths().Counts().stencilMoves) + " storage writes of only their stencil, " + std::to_string(Images::ReusedDepthImages()) + " built on a reused image, " + std::to_string(Images::Depths().Counts().htileWrites) + " driver writes over HTILE, " + std::to_string(totals.depthRecordsSampled) + " sampled reads of them (" + std::to_string(totals.depthArraysSampled) + " as layer arrays, " + std::to_string(totals.depthArrayGathers) + " array gathers, " + std::to_string(Images::DepthArraysMade()) + " arrays made, " + std::to_string(Images::ReusedDepthArrays()) + " of them on a reused image, " + std::to_string(totals.depthLayersSampled) + " of a later layer), " + std::to_string(totals.depthBufferReads) + " buffer reads of their memory, " + std::to_string(totals.depthWriteBacks) + " depth write-backs into the mirror for them, " + std::to_string(totals.depthWriteBackRefusals) + " refused, " + std::to_string(totals.depthPlanesReplaced) + " drawn planes not saved over newer memory; " + std::to_string(totals.depthSeeds) + " started from memory (" + std::to_string(totals.depthSeedRefusals) + " refused), HTILE writes re-cleared " + std::to_string(totals.depthHtileClears) + ", HTILE writes without a clear " + std::to_string(totals.depthHtileOther) + "; CPU writes over their planes " + std::to_string(Images::Depths().Counts().cpuPlaneWrites) + ", seeded again from memory " + std::to_string(totals.depthReseeds) + ", seeded from a superseded record " + std::to_string(totals.depthSupersedeSeeds) + "; GPU writes over HTILE " + std::to_string(Images::Depths().Counts().gpuHtileWrites) +", checked for a clear on the GPU " + std::to_string(totals.depthGpuHtileClears) + " (" + std::to_string(totals.depthGpuHtileRefusals) + " refused), HTILE set to expanded after a clear " + std::to_string(totals.depthHtileExpanded) + " (" + std::to_string(totals.depthHtileExpandRefusals) + " refused)); targets and sampled views served as layers of a containing record " + std::to_string(totals.layerTargets) + ", records copied in as layers of a new record " + std::to_string(totals.layersAbsorbed) + " (" + std::to_string(totals.layersAbsorbedOverChanges) + " over a change note); CPU-content records detiled again after their memory changed " + std::to_string(totals.recordsRefreshed);
    line += "; CPU writes over drawn linear targets taken " + std::to_string(totals.targetWritesTaken) + " times (" + std::to_string(totals.targetWriteBytes >> 20u) + " MiB, " + std::to_string(totals.targetWritesRefused) + " refused)";
    line += "; flips from a GPU-written record " + std::to_string(flipsFromNewRecords.load(std::memory_order_relaxed)) + ", over a record not GPU-written " + std::to_string(flipsFromOldRecords.load(std::memory_order_relaxed)) + ", with no record " + std::to_string(flipsWithoutRecords.load(std::memory_order_relaxed)) + ", presented straight from the record " + std::to_string(flipsPresentedFromRecords.load(std::memory_order_relaxed));
    {
        auto& landings = batchLandings();
        line += "; landings after their batch " + std::to_string(landings.scheduled.load(std::memory_order_relaxed)) + " scheduled, " + std::to_string(landings.ran.load(std::memory_order_relaxed)) + " ran (" + std::to_string(landings.landedBytes.load(std::memory_order_relaxed) >> 10u) + " KiB), " + std::to_string(landings.pending.load(std::memory_order_relaxed)) + " pending, " + std::to_string(landings.retried.load(std::memory_order_relaxed)) + " retried later";
    }
    line += "; storage writes to recode surfaces " + std::to_string(totals.recordWrites) + "; draws into recode surface targets " + std::to_string(totals.recordTargetDraws) + " (" + std::to_string(totals.recordTargetRefusals) + " targets refused";
    for (const auto& [why, count] : recordTargetReasons) line += " [" + why + " " + std::to_string(count) + "]";
    line += ")";
    if (auto* ownerTable = Resolve::Surfaces()) line += "; " + ownerTable->OwnersLine() + "; sampled reads served by recode records " + std::to_string(totals.recordSampled) + " (" + std::to_string(totals.sampledMemoHits) + " from the sampled memo), storage binds from the storage memo " + std::to_string(totals.storageMemoHits) + " (misses: no entry " + std::to_string(totals.storageMemoMisses[0]) + ", record gone " + std::to_string(totals.storageMemoMisses[1]) + ", retired " + std::to_string(totals.storageMemoMisses[2]) + ", unseeded " + std::to_string(totals.storageMemoMisses[3]) + ", no device " + std::to_string(totals.storageMemoMisses[4]) + ", retired after a metadata clear " + std::to_string(totals.storageMemoMisses[5]) + ", slot refused " + std::to_string(totals.storageMemoMisses[6]) + "; not stored " + std::to_string(totals.storageMemoMisses[7]) + ", memo cleared when full " + std::to_string(totals.storageMemoMisses[8]) + ")" + " (miss path ms: key " + std::to_string(totals.storageSplit[0] / 1000000u) + ", owned record " + std::to_string(totals.storageSplit[1] / 1000000u) + ", create and seed " + std::to_string(totals.storageSplit[2] / 1000000u) + ", slot " + std::to_string(totals.storageSplit[3] / 1000000u) + ", memo " + std::to_string(totals.storageSplit[4] / 1000000u) + "; owned record ms/calls: overlap lookup " + std::to_string(totals.ownedSplit[0] / 1000000u) + " for " + std::to_string(totals.ownedCounts[0]) + " overlaps, same record " + std::to_string(totals.ownedSplit[1] / 1000000u) + "/" + std::to_string(totals.ownedCounts[1]) + ", layer " + std::to_string(totals.ownedSplit[2] / 1000000u) + "/" + std::to_string(totals.ownedCounts[2]) + ", replaced " + std::to_string(totals.ownedSplit[3] / 1000000u) + "/" + std::to_string(totals.ownedCounts[3]) + ", hand-over refused " + std::to_string(totals.ownedSplit[4] / 1000000u) + "/" + std::to_string(totals.ownedCounts[4]) + ", none or handed over " + std::to_string(totals.ownedSplit[5] / 1000000u) + "/" + std::to_string(totals.ownedCounts[5]) + ")";
    line += "; GDS bound " + std::to_string(totals.gdsBindings) + " times;dispatches waited for their pipeline " + std::to_string(totals.pipelineWaits) + " times (" + std::to_string(totals.pipelineWaitNanoseconds / 1000000u) + " ms), parked on the shared record thread until built " + std::to_string(totals.pipelinesParked) + " times, draw pipeline checks that found a build pending " + std::to_string(drawPipelinesParked.load(std::memory_order_relaxed)) + "; indirect index ranges clamped to committed memory " + std::to_string(totals.indexRangesClamped);
    std::snprintf(text, sizeof(text), "; fault buffers %zu in flight, %llu read: %llu faults (%llu unmapped), %llu fault pages served, %llu written ranges (%llu pieces landed late), %llu written overflows", faults.size(), static_cast<unsigned long long>(totals.faultReads), static_cast<unsigned long long>(totals.faults), static_cast<unsigned long long>(totals.unmappedFaults), static_cast<unsigned long long>(totals.faultPages), static_cast<unsigned long long>(totals.writtenRanges), static_cast<unsigned long long>(totals.writtenLate), static_cast<unsigned long long>(totals.writtenOverflows));
    line += text;
    std::snprintf(text, sizeof(text), "; mirror writes %.1f MiB, pages left GPU-owned %.1f MiB, edges landed whole %.1f MiB, edges snapshot %.1f MiB and landed by diff %.1f MiB, indirect arguments from the mirror %llu", static_cast<double>(totals.mirrorWriteBytes) / 1048576.0, static_cast<double>(totals.ownedBytes) / 1048576.0, static_cast<double>(totals.openLandedBytes) / 1048576.0, static_cast<double>(totals.edgeSnapshotBytes) / 1048576.0, static_cast<double>(totals.edgeDiffBytes) / 1048576.0, static_cast<unsigned long long>(totals.mirrorArguments));
    line += text;
    std::snprintf(text, sizeof(text), "; indirect draw arguments copied on the GPU for a constant rule or a count check %llu (%llu with the check); mesh draws %llu (%llu empty); depth records written back before a buffer writer %llu; draw record split: lock wait %.1f ms, body %.1f ms, landings %.1f ms", static_cast<unsigned long long>(totals.patchedArguments), static_cast<unsigned long long>(totals.checkedArguments), static_cast<unsigned long long>(totals.meshDraws), static_cast<unsigned long long>(totals.meshEmpty), static_cast<unsigned long long>(totals.depthWriterHandOvers), static_cast<double>(totals.drawLockNanoseconds) / 1e6, static_cast<double>(totals.drawBodyNanoseconds) / 1e6, static_cast<double>(totals.drawLandingNanoseconds) / 1e6);
    line += text;
    for (const auto& [reasonCode, count] : faultReasons) line += "; fault reason " + std::to_string(reasonCode) + " " + std::to_string(count);
    faultReasons.clear();
    for (const auto& [why, count] : totals.reasons) line += "; " + why + " " + std::to_string(count);
    line += "\n" + extentLine();
    if (Releases::FlipsFollowWork() || landsInCompletions()) line += "\n" + Releases::Line();
    const auto pools = totals.pools;
    totals = {};
    totals.pools = pools;
    return line;
}

inline void DrawRecorder::noteExtent(const Resolve::ResolvedDraw& draw, std::uint64_t times) {
    if (draw.state == nullptr) return;
    const auto width = static_cast<std::uint32_t>(std::lround(std::fabs(draw.state->viewport.width)));
    const auto height = static_cast<std::uint32_t>(std::lround(std::fabs(draw.state->viewport.height)));
    extents[{width, height}] += times;
}

inline std::string DrawRecorder::extentLine() {
    std::vector<std::pair<std::uint64_t, std::pair<std::uint32_t, std::uint32_t>>> ranked;
    std::uint64_t total = 0;
    std::uint64_t draws = 0;
    for (const auto& [size, count] : extents) {
        const auto pixels = count * size.first * size.second;
        ranked.emplace_back(pixels, size);
        total += pixels;
        draws += count;
    }
    extents.clear();
    if (total == 0u) return "[recode-extent] none";
    std::ranges::sort(ranked, std::greater{});
    std::string line = "[recode-extent]";
    std::uint64_t shown = 0;
    char part[64];
    for (std::size_t index = 0; index < ranked.size() && index < ExtentsShown; ++index) {
        const auto& [count, size] = ranked[index];
        std::snprintf(part, sizeof(part), " %ux%u %llu%%", size.first, size.second, static_cast<unsigned long long>(count * 100u / total));
        line += part;
        shown += count;
    }
    if (shown < total) {
        std::snprintf(part, sizeof(part), " other %llu%%", static_cast<unsigned long long>((total - shown) * 100u / total));
        line += part;
    }
    std::snprintf(part, sizeof(part), " of the pixels drawn; %llu draws", static_cast<unsigned long long>(draws));
    return line + part;
}

inline void DrawRecorder::refuse(const std::string& reason) {
    totals.refused++;
    auto key = "dropped: " + reason.substr(0, 50);
    if (seen.insert(key).second) std::fprintf(stderr, "[recode-record] first drop: %s\n", reason.c_str());
    if (totals.reasons.size() < 24u || totals.reasons.contains(key)) totals.reasons[key]++;
}

inline DrawRecorder::GpuWatch& DrawRecorder::gpuWatch() {
    static GpuWatch watch;
    return watch;
}

inline std::pair<std::uint64_t, std::uint64_t>& DrawRecorder::gpuWatchRange() {
    static std::pair<std::uint64_t, std::uint64_t> range = [] {
        return std::pair<std::uint64_t, std::uint64_t>{0u, 0u};
    }();
    return range;
}

inline void DrawRecorder::watchOnGpu(const Context& context, Graphics::Recorder& recorder, VkCommandBuffer commands, std::uint64_t program, std::uint32_t queue, std::uint64_t submission, bool reader) {
    const auto range = gpuWatchRange();
    constexpr std::uint32_t Slots = 4096;
    if (range.second == 0u || elapsed(processStart()) < 0ull) return;
    const auto span = ResidencyService::Get().Translate(range.first, range.second);
    if (!span || span->handle == 0u) return;
    if (gpuWatchBuffer == nullptr) gpuWatchBuffer = std::make_shared<Graphics::Buffer>(context, Slots * range.second, VK_BUFFER_USAGE_TRANSFER_DST_BIT);
    const auto slot = nextGpuWatch++ % Slots;
    Graphics::RecordMemoryBarrier(context, commands, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT);
    const VkBufferCopy region{span->offset, slot * range.second, range.second};
    context.Function<PFN_vkCmdCopyBuffer>("vkCmdCopyBuffer")(commands, reinterpret_cast<VkBuffer>(static_cast<std::uintptr_t>(span->handle)), gpuWatchBuffer->Handle(), 1, &region);
    Graphics::RecordMemoryBarrier(context, commands, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT | VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_HOST_READ_BIT);
    recorder.Keep(gpuWatchBuffer);
    recorder.OnComplete([buffer = gpuWatchBuffer, slot, bytes = range.second, base = range.first, program, queue, submission, reader] {
        const auto* now = buffer->Bytes().data() + slot * bytes;
        auto& watch = gpuWatch();
        std::lock_guard lock(watch.mutex);
        if (watch.last.size() != bytes || elapsed(processStart()) < 0ull) {
            watch.last.assign(now, now + bytes);
            return;
        }
        if (reader) {
            if (watch.readSinceChange || watch.lines >= 400u) return;
            watch.readSinceChange = true;
            ++watch.lines;
            std::array<std::uint32_t, 4> words{};
            std::memcpy(words.data(), now, std::min<std::size_t>(sizeof(words), static_cast<std::size_t>(bytes)));
            std::fprintf(stderr, "[recode-gpu-watch] queue 0x%x submission %llu draw of %016llx reads %08x %08x %08x %08x (first read since the last change)\n", queue, static_cast<unsigned long long>(submission), static_cast<unsigned long long>(program), words[0], words[1], words[2], words[3]);
            return;
        }
        std::uint64_t first = bytes;
        std::uint64_t lastChanged = 0;
        std::uint64_t changed = 0;
        for (std::uint64_t index = 0; index < bytes; ++index) {
            if (now[index] == watch.last[index]) continue;
            if (first == bytes) first = index;
            lastChanged = index;
            ++changed;
        }
        if (changed != 0u) watch.readSinceChange = false;
        if (changed != 0u && watch.lines < 400u) {
            ++watch.lines;
            const auto at = first & ~std::uint64_t{3};
            std::uint32_t before = 0;
            std::uint32_t after = 0;
            std::memcpy(&before, watch.last.data() + at, 4u);
            std::memcpy(&after, now + at, 4u);
            std::fprintf(stderr, "[recode-gpu-watch] queue 0x%x submission %llu program %016llx changed %llu bytes, first at 0x%llx: %08x -> %08x, last at 0x%llx\n", queue, static_cast<unsigned long long>(submission), static_cast<unsigned long long>(program), static_cast<unsigned long long>(changed), static_cast<unsigned long long>(base + first), before, after, static_cast<unsigned long long>(base + lastChanged));
        }
        watch.last.assign(now, now + bytes);
    });
}

inline DrawRecorder::InputCompareTotals& DrawRecorder::inputCompareTotals() {
    static InputCompareTotals totals;
    return totals;
}

inline void DrawRecorder::flushCompares(const Context& context, Graphics::Recorder& recorder) {
    constexpr std::uint32_t Slots = 512;
    constexpr VkDeviceSize SlotBytes = 65536;
    if (pendingCompares.empty()) return;
    if (inputCompares == nullptr) inputCompares = std::make_shared<Graphics::Buffer>(context, Slots * SlotBytes, VK_BUFFER_USAGE_TRANSFER_DST_BIT);
    const auto commands = recorder.Commands();
    Graphics::RecordMemoryBarrier(context, commands, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT);
    for (auto& pending : pendingCompares) {
        const auto slot = nextInputCompare++ % Slots;
        const VkBufferCopy region{pending.input.offset, slot * SlotBytes, pending.bytes};
        context.Function<PFN_vkCmdCopyBuffer>("vkCmdCopyBuffer")(commands, pending.input.buffer, inputCompares->Handle(), 1, &region);
        recordCompare(recorder, slot, std::move(pending));
    }
    pendingCompares.clear();
    Graphics::RecordMemoryBarrier(context, commands, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT | VK_PIPELINE_STAGE_VERTEX_INPUT_BIT, VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_HOST_READ_BIT);
    recorder.Keep(inputCompares);
}

inline void DrawRecorder::recordCompare(Graphics::Recorder& recorder, std::uint32_t slot, PendingCompare&& pending) {
    constexpr VkDeviceSize SlotBytes = 65536;
    recorder.OnComplete([buffer = inputCompares, slot, address = pending.address, bytes = pending.bytes, state = pending.state, kind = pending.kind, codeAddress = pending.codeAddress, before = std::move(pending.before)] {
        const auto* mirrored = buffer->Bytes().data() + slot * SlotBytes;
        std::uint64_t differing = 0;
        std::uint64_t first = 0;
        for (std::uint64_t index = 0; index < bytes; ++index) {
            if (mirrored[index] == before[index]) continue;
            if (differing++ == 0u) first = index & ~std::uint64_t{3};
        }
        auto& totals = inputCompareTotals();
        std::lock_guard lock(totals.mutex);
        auto& entry = totals.counts[{address >> 28u, kind * 8 + state}];
        ++entry.first;
        if (differing != 0u) ++entry.second;
        static const char* const states[] = {"clean", "gpu-written", "gpu-owned", "gpu-pending", "cpu-dirty"};
        static const char* const kinds[] = {"vertex", "index", "known"};
        if (differing != 0u && state == 0 && totals.lines < 60u) {
            ++totals.lines;
            std::uint32_t mirrorWord = 0;
            std::uint32_t guestWord = 0;
            const auto wordBytes = std::min<std::size_t>(4u, static_cast<std::size_t>(bytes - first));
            std::memcpy(&mirrorWord, mirrored + first, wordBytes);
            std::memcpy(&guestWord, before.data() + first, wordBytes);
            std::fprintf(stderr, "[recode-input-compare] %s 0x%llx+0x%llx %s of %016llx: %llu bytes differ, first at +0x%llx (mirror %08x, guest at record %08x)\n", kinds[kind], static_cast<unsigned long long>(address), static_cast<unsigned long long>(bytes), states[state], static_cast<unsigned long long>(Downgrades::ProgramHash(codeAddress)), static_cast<unsigned long long>(differing), static_cast<unsigned long long>(first), mirrorWord, guestWord);
        }
        if (++totals.compared % 5000u == 0u) {
            std::string line;
            for (const auto& [key, value] : totals.counts) {
                char region[32];
                std::snprintf(region, sizeof(region), " 0x%llx", static_cast<unsigned long long>(key.first << 28u));
                line += region + std::string("/") + kinds[key.second / 8] + "/" + states[key.second % 8] + " " + std::to_string(value.second) + "/" + std::to_string(value.first);
            }
            std::fprintf(stderr, "[recode-input-compare] %llu compared; differing/compared by 256 MiB region and page state:%s\n", static_cast<unsigned long long>(totals.compared), line.c_str());
        }
    });
}

inline void DrawRecorder::noteImage(const Resolve::ResolvedStage& stage, Downgrades::Kind kind, std::uint32_t index, const Heap::SlotRequest& request, const char* what) {
    if (!Downgrades::Active()) return;
    char text[256];
    try {
        const auto resource = Graphics::DecodeTextureResource(request.words);
        std::snprintf(text, sizeof(text), "%s 0x%llx %ux%u fmt %u mips %u", what, static_cast<unsigned long long>(resource.baseAddress), resource.width, resource.height, resource.format, resource.mipCount);
    } catch (const std::exception&) {
        std::snprintf(text, sizeof(text), "%s (undecodable)", what);
    }
    Downgrades::Note(stage.program.codeAddress, kind, index, text);
}

inline void DrawRecorder::noteKnown(const Resolve::ResolvedStage& stage, Downgrades::Kind kind, std::uint32_t index, std::uint64_t address, std::uint64_t bytes, std::uint64_t served) {
    if (!Downgrades::Active()) return;
    char text[96];
    std::snprintf(text, sizeof(text), "0x%llx+0x%llx served 0x%llx", static_cast<unsigned long long>(address), static_cast<unsigned long long>(bytes), static_cast<unsigned long long>(served));
    if (kind == Downgrades::Kind::KnownPrefix && served * 2u < bytes) kind = Downgrades::Kind::KnownShort;
    Downgrades::Note(stage.program.codeAddress, kind, index, text);
}

}

}
