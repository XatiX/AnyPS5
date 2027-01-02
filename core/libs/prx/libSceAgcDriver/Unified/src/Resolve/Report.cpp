#include "prx/libSceAgcDriver/Unified/src/Resolve/Resolver.hpp"

namespace AgcDriver::Unified::Resolve {

namespace {

inline std::string Resolver::Line() {
    Totals totals;
    Totals dispatchTotals;
    {
        std::lock_guard lock(finishersMutex);
        for (const auto& work : finishers) {
            std::lock_guard own(work->mutex);
            totals.Add(std::exchange(work->draws, {}));
            dispatchTotals.Add(std::exchange(work->dispatches, {}));
        }
    }
    std::lock_guard lock(mutex);
    char text[768];
    const auto perDraw = [&](std::uint64_t nanoseconds) { return totals.draws == 0 ? 0.0 : static_cast<double>(nanoseconds) / 1000.0 / static_cast<double>(totals.draws); };
    std::snprintf(text, sizeof(text), "[recode-resolve] %llu draws, %llu resolved, %llu refused, %llu without device; %llu stages, %llu slots; programs %.1f us, slots %.1f us per draw", static_cast<unsigned long long>(totals.draws), static_cast<unsigned long long>(totals.resolved), static_cast<unsigned long long>(totals.refused), static_cast<unsigned long long>(totals.noDevice), static_cast<unsigned long long>(totals.stages), static_cast<unsigned long long>(totals.slots), perDraw(totals.programNanoseconds), perDraw(totals.slotNanoseconds));
    std::string line = text;
    std::snprintf(text, sizeof(text), " (buffers %.1f, requests %.1f, fill %.1f, image tables %.1f, mirror %.1f [unchanged %.1f, in place %.1f], layout %.1f)", perDraw(totals.bufferNanoseconds), perDraw(totals.requestNanoseconds), perDraw(totals.fillNanoseconds), perDraw(totals.tableNanoseconds), perDraw(totals.mirrorNanoseconds), perDraw(totals.mirrorUnchangedNanoseconds), perDraw(totals.mirrorInPlaceNanoseconds), perDraw(totals.layoutNanoseconds));
    line += text;
    if (refill != nullptr) {
        const auto refills = refill->Counts();
        const auto slotCounts = table->Counts();
        std::snprintf(text, sizeof(text), "; memo %llu hits, %llu lookups, %llu placeholders, %llu deferred to record; heap %llu writes, %llu recycled, %llu for a new view under an old handle, %llu full", static_cast<unsigned long long>(refills.memoHits), static_cast<unsigned long long>(refills.lookups), static_cast<unsigned long long>(refills.placeholders), static_cast<unsigned long long>(refills.deferred), static_cast<unsigned long long>(slotCounts.writes), static_cast<unsigned long long>(slotCounts.recycled), static_cast<unsigned long long>(slotCounts.replaced), static_cast<unsigned long long>(slotCounts.full));
        line += text;
        std::snprintf(text, sizeof(text), ", %llu sweeps, fullest kind %u with %u of %u", static_cast<unsigned long long>(slotCounts.sweeps), slotCounts.fullestKind, slotCounts.fullestSlots, slotCounts.fullestCapacity);
        line += text;
        if (memo != nullptr) {
            const auto memoCounts = memo->Counts();
            line += " (descriptor memo " + std::to_string(memo->Size()) + " held, " + std::to_string(memoCounts.stale) + " stale, " + std::to_string(memoCounts.expired) + " expired, " + std::to_string(memoCounts.stores) + " stored, " + std::to_string(memoCounts.clears) + " cleared when full)";
        }
    }
    if (mirror != nullptr) {
        const auto mirrors = mirror->Counts();
        std::snprintf(text, sizeof(text), "; tables %llu stages, mirrors %llu built, %llu reused, %llu unchanged, %llu refilled in place, %llu inherited (%llu by their change list), %llu address lists built, %zu held (%zu of released tables, %zu named as predecessors), %llu dropped, %llu elements filled, %llu kept, %llu placeholders, %llu reads, %llu target holds", static_cast<unsigned long long>(totals.tableStages), static_cast<unsigned long long>(mirrors.built), static_cast<unsigned long long>(mirrors.reused), static_cast<unsigned long long>(mirrors.unchanged), static_cast<unsigned long long>(mirrors.inPlace), static_cast<unsigned long long>(mirrors.inherited), static_cast<unsigned long long>(mirrors.listed), static_cast<unsigned long long>(mirrors.indexed), mirror->Size(), mirror->Expired(), mirror->Named(), static_cast<unsigned long long>(mirrors.dropped),static_cast<unsigned long long>(mirrors.elements), static_cast<unsigned long long>(mirrors.kept), static_cast<unsigned long long>(totals.tablePlaceholders), static_cast<unsigned long long>(totals.tableUses), static_cast<unsigned long long>(totals.tableTargetHolds));
        line += text;
        if (surfaces != nullptr) {
            const auto surfaceCounts = surfaces->TakeCounts();
            line += "; surfaces retired " + std::to_string(surfaceCounts.retired) + ", revived from a parked shape " + std::to_string(surfaceCounts.revived) + " (" + std::to_string(surfaceCounts.revivedElsewhere) + " at another address), recreated at a recently retired key " + std::to_string(surfaceCounts.recreatedSameKey) + " (" + std::to_string(surfaceCounts.recreatedSameDevice) + " on the same device), parked released for memory " + std::to_string(surfaceCounts.releasedForMemory) + " (" + std::to_string(surfaceCounts.retriedAfterRelease) + " creations then succeeded)";
            std::snprintf(text, sizeof(text), "; surfaces %zu held (%llu MiB), %llu evicted (%llu GPU-written kept), %llu lookups, %llu created, %llu ready, %llu pending, %llu stale, %llu detiled, %llu GPU-written to the existing cache, %llu refused", surfaces->Size(), static_cast<unsigned long long>(surfaces->HeldBytes() >> 20u), static_cast<unsigned long long>(surfaceCounts.evicted), static_cast<unsigned long long>(surfaceCounts.evictionsKept), static_cast<unsigned long long>(surfaceCounts.lookups), static_cast<unsigned long long>(surfaceCounts.created), static_cast<unsigned long long>(surfaceCounts.ready), static_cast<unsigned long long>(surfaceCounts.pending), static_cast<unsigned long long>(surfaceCounts.stale), static_cast<unsigned long long>(surfaceCounts.detiled), static_cast<unsigned long long>(surfaceCounts.gpuWritten), static_cast<unsigned long long>(surfaceRefusals.exchange(0u, std::memory_order_relaxed)));
            line += text;
            {
                std::lock_guard rlock(recordMutex);
                for (const auto& [why, count] : surfaceReasons) line += "; surface " + why + " " + std::to_string(count);
                surfaceReasons.clear();
            }
            const auto targetCounts = Images::Targets().TakeCounts();
            std::snprintf(text, sizeof(text), "; targets %llu noted, %llu read, %llu missed, %llu mismatched, %llu CPU-written", static_cast<unsigned long long>(targetCounts.noted), static_cast<unsigned long long>(targetCounts.hits), static_cast<unsigned long long>(targetCounts.misses), static_cast<unsigned long long>(targetCounts.mismatched), static_cast<unsigned long long>(targetCounts.cpuWritten));
            line += text;
        }
        const auto reuse = ShaderRecompiler::ResourceMaterializer::TableReuse();
        std::snprintf(text, sizeof(text), " (columns %llu, reused %llu unwritten, %llu compared, %llu words read, %llu resolved, %llu shared)", static_cast<unsigned long long>(reuse.columns), static_cast<unsigned long long>(reuse.unwritten), static_cast<unsigned long long>(reuse.compared), static_cast<unsigned long long>(reuse.wordsRead), static_cast<unsigned long long>(reuse.resolutions), static_cast<unsigned long long>(reuse.resolutionsShared));
        line += text;
        const auto memoCounts = resolutions.Counts();
        std::snprintf(text, sizeof(text), "; table memo %llu hits, %llu by content, %llu new, %llu changed, %llu samplers changed, %llu evicted, %llu held (%llu MiB)", static_cast<unsigned long long>(memoCounts.hits), static_cast<unsigned long long>(memoCounts.contentHits),static_cast<unsigned long long>(memoCounts.fresh), static_cast<unsigned long long>(memoCounts.changed), static_cast<unsigned long long>(memoCounts.samplersChanged), static_cast<unsigned long long>(memoCounts.evicted), static_cast<unsigned long long>(memoCounts.held), static_cast<unsigned long long>(memoCounts.bytes >> 20u));
        line += text;
        std::snprintf(text, sizeof(text), " (changed by: table count %llu, base %llu, size %llu, keys %llu, flags %llu, pointers %llu, codes %llu, views %llu, words only %llu, identities only %llu; moved %llu only, %llu with words, %llu with more; %llu moves patched, %llu mismatched)",static_cast<unsigned long long>(memoCounts.changedTables), static_cast<unsigned long long>(memoCounts.changedBase), static_cast<unsigned long long>(memoCounts.changedSize), static_cast<unsigned long long>(memoCounts.changedKeys), static_cast<unsigned long long>(memoCounts.changedFlags), static_cast<unsigned long long>(memoCounts.changedPointers), static_cast<unsigned long long>(memoCounts.changedCodes), static_cast<unsigned long long>(memoCounts.changedViews), static_cast<unsigned long long>(memoCounts.changedWords), static_cast<unsigned long long>(memoCounts.changedIdentities), static_cast<unsigned long long>(memoCounts.movedOnly), static_cast<unsigned long long>(memoCounts.movedWords), static_cast<unsigned long long>(memoCounts.movedMore), static_cast<unsigned long long>(memoCounts.movePatched), static_cast<unsigned long long>(memoCounts.moveMismatches));
        line += text;
        std::snprintf(text, sizeof(text), "; table patches refused %llu", static_cast<unsigned long long>(memoCounts.patchRefused));
        line += text;
        for (const auto& [why, refused] : memoCounts.refusals) line += " [" + why + " " + std::to_string(refused) + "]";
    }
    std::snprintf(text, sizeof(text), "; per draw: decode %.1f, prepare %.1f, capture %.1f, materialize %.1f, variant %.1f us", perDraw(totals.phases[PhaseDecode]), perDraw(totals.phases[PhasePrepare]), perDraw(totals.phases[PhaseCapture]), perDraw(totals.phases[PhaseMaterialize]), perDraw(totals.phases[PhaseVariant]));
    line += text;
    const auto taken = [](std::array<std::atomic<std::uint64_t>, SampledClassCount>& counts) { return std::to_string(counts[SampledView].exchange(0, std::memory_order_relaxed)) + " views, " + std::to_string(counts[SampledCopy].exchange(0, std::memory_order_relaxed)) + " per-use copies, " + std::to_string(counts[SampledSnapshot].exchange(0, std::memory_order_relaxed)) + " snapshots"; };
    line += "; existing-cache sampled textures bound when resolved " + taken(sampledAhead) + "; bound when recorded " + taken(sampledAtRecord);
    line += "; their views " + std::to_string(viewChoices[ChoicePlain].exchange(0, std::memory_order_relaxed)) + " plain, " + std::to_string(viewChoices[ChoiceFirstLayer].exchange(0, std::memory_order_relaxed)) + " first layer, " + std::to_string(viewChoices[ChoiceArray].exchange(0, std::memory_order_relaxed)) + " array, " + std::to_string(viewChoices[ChoiceMismatch].exchange(0, std::memory_order_relaxed)) + " of another type than the slot";
    {
        static constexpr std::array<const char*, StaticRefusalCount> staticNames{"atomic storage", "storage shape", "storage written by another owner"};
        std::array<std::uint64_t, StaticRefusalCount> staticTotals{};
        std::uint64_t staticSum = 0;
        for (std::size_t idx = 0; idx < StaticRefusalCount; ++idx) {
            staticTotals[idx] = staticRefusalCounts[idx].load(std::memory_order_relaxed);
            staticSum += staticTotals[idx];
        }
        std::lock_guard recordLock(recordMutex);
        line += "; storage images on recode surfaces " + std::to_string(storageRecords) + ", " + std::to_string(storageRecordRefusals + staticSum) + " refused";
        for (std::size_t idx = 0; idx < StaticRefusalCount; ++idx) {
            if (staticTotals[idx] != 0u) line += " [" + std::string(staticNames[idx]) + " " + std::to_string(staticTotals[idx]) + "]";
        }
        for (const auto& [why, count] : recordRefusalReasons) line += " [" + why + " " + std::to_string(count) + "]";
    }
    const auto packets = handoff.TakeCounts();
    std::snprintf(text, sizeof(text), "; hand-off %llu offered (%llu refused), %llu found, %llu refused, %llu waited, %llu missed, %llu released, %llu dropped, %llu pending", static_cast<unsigned long long>(packets.offered), static_cast<unsigned long long>(packets.refusedOffers), static_cast<unsigned long long>(packets.found), static_cast<unsigned long long>(packets.refused), static_cast<unsigned long long>(packets.waited), static_cast<unsigned long long>(packets.missed), static_cast<unsigned long long>(packets.released), static_cast<unsigned long long>(packets.dropped), static_cast<unsigned long long>(packets.pending));
    line += text;
    std::snprintf(text, sizeof(text), "; access %.1f ranges per resolved draw, %llu incomplete (%llu indirect, %llu placeholder)", totals.resolved == 0 ? 0.0 : static_cast<double>(totals.uses) / static_cast<double>(totals.resolved), static_cast<unsigned long long>(totals.incomplete), static_cast<unsigned long long>(totals.indirect), static_cast<unsigned long long>(totals.placeholderDraws));
    line += text;
    std::snprintf(text, sizeof(text), " [targets %llu, buffers %llu, images %llu]", static_cast<unsigned long long>(totals.targetUses), static_cast<unsigned long long>(totals.bufferUses), static_cast<unsigned long long>(totals.imageUses));
    line += text;
    std::snprintf(text, sizeof(text), "; bindings words %llu, guest %llu, page table %llu, fault %llu, gds %llu, table map %llu", static_cast<unsigned long long>(totals.sources.words), static_cast<unsigned long long>(totals.sources.guest), static_cast<unsigned long long>(totals.sources.pageTable), static_cast<unsigned long long>(totals.sources.fault), static_cast<unsigned long long>(totals.sources.gds), static_cast<unsigned long long>(totals.sources.tableMap));
    line += text;
    const auto shapes = templates.TakeCounts();
    std::snprintf(text, sizeof(text), "; templates %llu hits, %llu builds (%llu stale), %llu evicted, %zu held, %.1f MiB", static_cast<unsigned long long>(shapes.hits), static_cast<unsigned long long>(shapes.builds), static_cast<unsigned long long>(shapes.rebuilds), static_cast<unsigned long long>(shapes.evictions), templates.Size(), static_cast<double>(templates.HeldBytes()) / 1048576.0);
    line += text;
    for (const auto& [reason, count] : totals.reasons) line += "; " + reason + " " + std::to_string(count);
    const auto& d = dispatchTotals;
    const auto perDispatch = [&](std::uint64_t nanoseconds) { return d.draws == 0 ? 0.0 : static_cast<double>(nanoseconds) / 1000.0 / static_cast<double>(d.draws); };
    std::snprintf(text, sizeof(text), "\n[recode-resolve] %llu dispatches, %llu resolved, %llu refused, %llu without device, %llu incomplete (%llu indirect, %llu placeholder); %llu slots, %.1f ranges per resolved dispatch [buffers %llu, images %llu]; programs %.1f us (capture %.1f, materialize %.1f), slots %.1f us per dispatch", static_cast<unsigned long long>(d.draws), static_cast<unsigned long long>(d.resolved), static_cast<unsigned long long>(d.refused), static_cast<unsigned long long>(d.noDevice), static_cast<unsigned long long>(d.incomplete), static_cast<unsigned long long>(d.indirect), static_cast<unsigned long long>(d.placeholderDraws), static_cast<unsigned long long>(d.slots), d.resolved == 0 ? 0.0 : static_cast<double>(d.uses) / static_cast<double>(d.resolved), static_cast<unsigned long long>(d.bufferUses), static_cast<unsigned long long>(d.imageUses), perDispatch(d.programNanoseconds), perDispatch(d.phases[PhaseCapture]), perDispatch(d.phases[PhaseMaterialize]), perDispatch(d.slotNanoseconds));
    line += text;
    std::snprintf(text, sizeof(text), " (buffers %.1f, requests %.1f, fill %.1f, image tables %.1f, mirror %.1f [unchanged %.1f, in place %.1f], layout %.1f)", perDispatch(d.bufferNanoseconds), perDispatch(d.requestNanoseconds), perDispatch(d.fillNanoseconds), perDispatch(d.tableNanoseconds), perDispatch(d.mirrorNanoseconds), perDispatch(d.mirrorUnchangedNanoseconds), perDispatch(d.mirrorInPlaceNanoseconds), perDispatch(d.layoutNanoseconds));
    line += text;
    const auto handed = dispatchHandoff.TakeCounts();
    std::snprintf(text, sizeof(text), "; hand-off %llu offered, %llu found, %llu waited, %llu missed, %llu released, %llu dropped, %llu pending", static_cast<unsigned long long>(handed.offered), static_cast<unsigned long long>(handed.found), static_cast<unsigned long long>(handed.waited), static_cast<unsigned long long>(handed.missed), static_cast<unsigned long long>(handed.released), static_cast<unsigned long long>(handed.dropped), static_cast<unsigned long long>(handed.pending));
    line += text;
    for (const auto& [reason, count] : d.reasons) line += "; " + reason + " " + std::to_string(count);
    return line;
}

template <typename Counts>
inline void Resolver::noteSlots(Counts& counts, std::chrono::steady_clock::time_point from) {
    const auto spent = elapsed(from);
    counts.slotNanoseconds += spent;
    StageCosts::Note(StageCosts::Stage::Resolve, spent, 0u);
}

inline void Resolver::noteRefusal(const std::string& reason) {
    std::lock_guard lock(refusalMutex);
    lastRefusal = reason;
}

inline std::string Resolver::TakeRefusal() {
    std::lock_guard lock(refusalMutex);
    return std::exchange(lastRefusal, {});
}

inline void Resolver::refuse(Finishing& work, const std::string& reason) {
    const char* const kind = work.counts == &work.dispatches ? "dispatch " : "";
    const auto key = reason.substr(0, 60);
    auto& reasons = work.counts->reasons;
    work.counts->refused++;
    if (reasons.size() < 16u || reasons.contains(key)) reasons[key]++;
    Downgrades::NoteCurrent(Downgrades::Kind::ExistingPath, 0u, "resolve: " + reason);
    std::lock_guard lock(refusalMutex);
    lastRefusal = reason;
    if (seenReasons.insert(kind + key).second) std::fprintf(stderr, "[recode-resolve] first %srefusal: %s\n", kind, reason.c_str());
}

}

}
