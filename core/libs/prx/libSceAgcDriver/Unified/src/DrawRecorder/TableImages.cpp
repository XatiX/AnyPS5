#include "prx/libSceAgcDriver/Unified/src/DrawRecorder/Recorder.hpp"

namespace AgcDriver::Unified::Record {

namespace {

constexpr std::size_t TableImagesBound = 4096;

constexpr std::uint64_t TableImagesIdleUses = 16384;
constexpr std::chrono::seconds TableImagesIdleTime{30};
constexpr std::chrono::seconds CrowdedTablesInterval{1};
constexpr std::chrono::milliseconds TableRetirementSweepInterval{16};

std::uint64_t tableImagesBudgetBytes() {
    static const std::uint64_t bytes = []() -> std::uint64_t {
        const auto total = BuildBudget::TotalMemoryBytes();
        if (total == 0u) return std::uint64_t{1024} << 20u;
        return std::clamp<std::uint64_t>(total / 8u, std::uint64_t{512} << 20u, std::uint64_t{6144} << 20u);
    }();
    return bytes;
}

TableCheck tableChangesFollowed() {
    static const auto chosen = tableCheckOf("APS5_RECODE_TABLE_CHANGES");
    return chosen;
}

constexpr std::uint64_t EveryNote = ~std::uint64_t{0};

constexpr std::size_t FewElements = 16;

std::size_t tableImagesBytes(const TableImages& entry) {
    return sizeof(TableImages) +
        entry.elements.Bytes() +
        entry.index.Bytes() +
        entry.rows.Bytes() +
        entry.owners.Bytes() +
        entry.ownerRuns.Bytes() +
        entry.records.Bytes() +
        (entry.tail != nullptr ? entry.tail->capacity() * sizeof(std::uint32_t) : 0u) +
        entry.storagePositions.capacity() * sizeof(std::size_t) +
        entry.depthPositions.capacity() * sizeof(std::size_t) +
        entry.retiredPositions.capacity() * sizeof(std::size_t) +
        entry.unbound.capacity() * sizeof(std::uint32_t);
}

inline bool DrawRecorder::bindDeferredImages(const Context& context, const Resolve::ResolvedStage& stage, StageOverride& out, std::vector<std::shared_ptr<Graphics::StorageTexture>>& written, std::string& reason, std::uint64_t feedbackDepthAddress, std::uint64_t feedbackStencilAddress, const Resolve::ResolvedDraw* overwriteDispatch) {
    out.slots.assign(stage.slots.begin(), stage.slots.end());
    copyTemplateWordsReuse(out.words, stage.program.words);
    written.reserve(written.size() + stage.deferredImages.size());
    auto& sampled = sampledDeferredScratch;
    sampled.clear();
    SampledHoist hoist;
    const bool hasHoist = !stage.deferredImages.empty();
    if (hasHoist) {
        hoist.table = Resolve::Surfaces();
        hoist.memoizes = !Downgrades::Watching();
        hoist.refreshes = true;
        hoist.hasSampledHooks = nanCensus().draws != 0u || frameCapture().ops != 0u;
        hoist.anyMetadataClears = metadataClears != nullptr && metadataClears->AnyPending();
        hoist.depthGeneration = Images::Depths().Generation();
        hoist.currentFrame = ResidencyService::Get().Frame();
        hoist.latestShared = Events::Shared().Serial();
        hoist.currentShared = Events::Shared().SettledSerial();
        hoist.currentHeap = Resolve::HeapDevice();
        hoist.batchSerial = context.recorder != nullptr ? context.recorder->OpenBatchSerial() : 0u;
        hoist.colorOptimalLayout = true;
    }
    const bool splitTimers = splitTimersEnabled();
    auto hMark = splitTimers ? TickClock::now() : TickClock::time_point{};
    for (const auto& deferred : stage.deferredImages) {
        std::uint32_t slot = 0;
        if ((deferred.request.flags & Heap::RequestFlag::Storage) == 0u) {
            sampled.push_back(&deferred);
            continue;
        }
        VkImage storageImage = VK_NULL_HANDLE;
        bool storageKept = false;
        if ((deferred.request.flags & Heap::RequestFlag::Atomic64) != 0u) {
            const auto& program = stage.program;
            if (!program.result || !program.result->directHeap ||
                (program.stage != ShaderRecompiler::ShaderStage::Compute && program.stage != ShaderRecompiler::ShaderStage::Fragment)) {
                reason = "64-bit image atomic without direct storage";
                return false;
            }
            if (!context.imageInt64Atomics) {
                const auto locks = std::ranges::count_if(program.result->specialization, [](const auto& constant) {
                    return ShaderRecompiler::PipelineSpecialization::IsAtomicLockTable(constant.id);
                });
                if (locks != ShaderRecompiler::PipelineSpecialization::AtomicLockTableWords) {
                    reason = "64-bit image atomic without lock specialization";
                    return false;
                }
            }
        }
        auto record = ownedStorage(context, deferred.request, slot, stage.program.codeAddress, &storageImage, &storageKept, hasHoist ? &hoist : nullptr, false, nullptr, nullptr, overwriteDispatch);
        if (record == nullptr && Downgrades::Active() && Resolve::StorageRecordShape(deferred.request)) Downgrades::Note(stage.program.codeAddress, Downgrades::Kind::StorageRecordMissing, deferred.index, "bound from the existing cache");
        const bool storageWritten = (deferred.request.flags & Heap::RequestFlag::Written) != 0u;
        if (record != nullptr) {
            out.slots[deferred.index] = slot;
            if (context.recorder != nullptr && !storageKept && record->device != nullptr) {
                context.recorder->Keep(record->device);
                if (auto slotOwner = record->StorageSlotOwner()) context.recorder->Keep(std::move(slotOwner));
            }
            if (context.recorder != nullptr && nanCensus().draws != 0u && censusReadsOf(Downgrades::ProgramHash(stage.program.codeAddress))) censusRecord(context, *context.recorder, record, Downgrades::ProgramHash(stage.program.codeAddress), true);
            if (context.recorder != nullptr && frameCapture().ops != 0u) captureRecord(context, *context.recorder, record, Downgrades::ProgramHash(stage.program.codeAddress), true);
            if (storageImage != VK_NULL_HANDLE) stageStorageImages.emplace_back(storageImage, storageWritten);
            else if (record->device != nullptr) {
                if (const auto handle = record->device->NativeImageHandle(); handle != 0u) stageStorageImages.emplace_back(reinterpret_cast<VkImage>(handle), storageWritten);
            }
            if (storageWritten) writtenRecords.push_back(std::move(record));
            continue;
        }
        noteImage(stage, Downgrades::Kind::UpstreamStorage, deferred.index, deferred.request, storageWritten ? "written storage image without a record" : "storage image without a record");
        reason = "storage image without a record";
        return false;
    }
    if (splitTimers) {
        totals.hotSplit[6] += elapsed(hMark);
        hMark = TickClock::now();
    }
    const Downgrades::ProgramScope programScope(stage.program.codeAddress);
    auto& refusedImage = lastRefusedImage();
    for (const auto* deferred : sampled) {
        if (!refusedImage.empty()) refusedImage.clear();
        if (bindOwnedSampled(context, stage, out.slots, *deferred, hasHoist ? &hoist : nullptr, feedbackDepthAddress, feedbackStencilAddress)) continue;
        if (Downgrades::Active()) noteStaleRecordRead(stage, *deferred);
        const auto why = "sampled image without a record (" + (refusedImage.empty() ? std::string(Resolve::Surfaces() == nullptr ? "no surface table" : "not held") : refusedImage) + ")";
        noteImage(stage, Downgrades::Kind::UpstreamSampled, deferred->index, deferred->request, why.c_str());
        reason = "sampled image without a record";
        return false;
    }
    if (splitTimers) totals.hotSplit[7] += elapsed(hMark);
    if (!Resolve::PatchSlots(*stage.program.result, out.slots, out.words, reason)) return false;
    out.hasWords = true;
    return true;
}

inline void DrawRecorder::forgetWaitingElements() {
    overwrittenWaiting.clear();
    for (auto& [key, held] : tableImages) {
        if (!held.anyOverwritten) continue;
        held.retiredScanAll = true;
        held.retiredPositions.clear();
    }
}

inline bool DrawRecorder::tablesCrowded() {
    if (const auto frame = ResidencyService::Get().Frame(); frame != tableFrame) {
        tableFrame = frame;
        tableNow = std::chrono::steady_clock::now();
    }
    if (tableNow - crowdedTablesAt < CrowdedTablesInterval) return false;
    if (!Resolve::SampledHeapPressure() && Images::CurrentVideoPressure() == Images::VideoPressure::None) return false;
    crowdedTablesAt = tableNow;
    return true;
}

inline bool DrawRecorder::tableBaseUnreferenced(const TableImages& entry) noexcept {
    const long selfRefs = (entry.bound != nullptr && entry.bound->source.get() == entry.basePtr) ? 1l : 0l;
    return entry.base.use_count() <= selfRefs;
}

inline bool DrawRecorder::tableUnchanged(const TableImages& entry, const Tables::Mirror& base, const TableMoment& now) const {
    const bool sameFeedback = entry.depthPositions.empty() || (entry.feedbackDepth == now.feedbackDepth && entry.feedbackStencil == now.feedbackStencil);
    return entry.bound != nullptr && entry.basePtr == &base && entry.baseId == base.id && base.id != 0u && entry.sharedStamp == now.shared && entry.imagesStamp == now.images && entry.depths == now.depths && entry.retirements == now.retirements &&
        now.retirements == retiredCursor && sameFeedback && !entry.retiredScanAll && entry.retiredPositions.empty() && (overwrittenWaiting.empty() || now.creations == createdCursor);
}

inline bool DrawRecorder::bindTableImages(const Context& context, const Resolve::ResolvedStage& stage, std::shared_ptr<const Tables::Mirror>& outTableMap, std::string& reason, std::uint64_t feedbackDepthAddress, std::uint64_t feedbackStencilAddress) {
    const auto base = stage.tableMap;
    if (base == nullptr || base->deferred.empty()) return true;
    const bool splitTimers = splitTimersEnabled();
    auto tMark = splitTimers ? TickClock::now() : TickClock::time_point{};
    const auto sharedStamp = Events::Shared().SettledSerial();
    const auto imagesStamp = Events::Images().SettledSerial();
    if (const auto* const surfaceTable = Resolve::Surfaces(); surfaceTable != nullptr && !splitTimers) {
        const TableMoment moment{sharedStamp, imagesStamp, Images::Depths().Generation(), surfaceTable->Retirements(), surfaceTable->Creations(), feedbackDepthAddress, feedbackStencilAddress};
        auto* known = base->id == lastTableLineage ? lastTableEntry : nullptr;
        if (known == nullptr) {
            const auto held = tableImages.find(base->id);
            if (held != tableImages.end()) known = &held->second;
        }
        if (known != nullptr && tableUnchanged(*known, *base, moment)) {
            lastTableLineage = base->id;
            lastTableEntry = known;
            known->lastUse = ++tableImagesClock;
            known->usedAt = tableNow;
            totals.tableImageHits++;
            totals.tableImageRepeats++;
            outTableMap = known->bound;
            const auto batchSerial = context.recorder != nullptr ? context.recorder->OpenBatchSerial() : 0u;
            noteTableStorage(context, *known, batchSerial != 0u && std::exchange(known->lastBatchSerial, batchSerial) == batchSerial);
            return true;
        }
    }
    const auto sharedNoted = tableChanges.Pull();
    const auto imagesNoted = tableImageChanges.Pull();
    const auto comparedStamp = tableChangesFollowed() == TableCheck::Compare ? Events::Shared().SettledSerial() : sharedStamp;
    const auto depthGeneration = Images::Depths().Generation();
    const bool crowded = tablesCrowded();
    if (tableImages.size() >= tableImagesSweepAt || crowded) {
        TableReaper::RetiredBatch batch;
        for (auto it = tableImages.begin(); it != tableImages.end();) {
            const auto family = it->second.lineage != 0u ? tableFamilies.find(it->second.lineage) : tableFamilies.end();
            const bool isLatestLineage = family != tableFamilies.end() && family->second.last == it->first;
            const bool expired = tableBaseUnreferenced(it->second);
            const bool idle = tableImagesClock > it->second.lastUse && (tableImagesClock - it->second.lastUse) >= TableImagesIdleUses;
            const bool unused = crowded && tableNow - it->second.usedAt >= TableImagesIdleTime;
            if (unused) totals.tablesDroppedUnused++;
            if (unused || (expired && (!isLatestLineage || idle))) {
                if (it->second.bound != nullptr) retireMapId(it->second.bound->id);
                leaveFamily(tableGroupKey(it->second.lineage, it->first), it->first);
                batch.tables.push_back(std::move(it->second));
                it = tableImages.erase(it);
            } else {
                ++it;
            }
        }
        auto effectiveBudget = tableImagesBudgetBytes();
        std::size_t totalBytes = 0u;
        if (effectiveBudget != 0u) {
            const auto freeNow = BuildBudget::Host().freeMemoryBytes;
            if (freeNow != 0u && freeNow < (std::uint64_t{2048} << 20u)) effectiveBudget = std::min<std::uint64_t>(effectiveBudget, std::uint64_t{512} << 20u);
            for (const auto& [k, v] : tableImages) totalBytes += tableImagesBytes(v);
        }
        if (tableImages.size() >= TableImagesBound || (effectiveBudget != 0u && totalBytes > effectiveBudget)) {
            struct EvictCandidate {
                bool live = false;
                std::uint64_t lastUse = 0;
                std::uint64_t key = 0;
                std::size_t bytes = 0;
            };
            std::vector<EvictCandidate> candidates;
            candidates.reserve(tableImages.size());
            for (const auto& [k, v] : tableImages) {
                candidates.push_back({!tableBaseUnreferenced(v), v.lastUse, k, effectiveBudget != 0u ? tableImagesBytes(v) : 0u});
            }
            std::sort(candidates.begin(), candidates.end(), [](const EvictCandidate& left, const EvictCandidate& right) {
                if (left.live != right.live) return !left.live;
                return left.lastUse < right.lastUse;
            });
            const std::size_t countTarget = (TableImagesBound * 3u) / 4u;
            const std::uint64_t byteTarget = effectiveBudget != 0u ? effectiveBudget - effectiveBudget / 4u : 0u;
            for (const auto& candidate : candidates) {
                if (tableImages.size() <= countTarget && (effectiveBudget == 0u || totalBytes <= byteTarget)) break;
                if (const auto it = tableImages.find(candidate.key); it != tableImages.end()) {
                    if (it->second.bound != nullptr) retireMapId(it->second.bound->id);
                    leaveFamily(tableGroupKey(it->second.lineage, it->first), it->first);
                    batch.tables.push_back(std::move(it->second));
                    tableImages.erase(it);
                    totalBytes -= std::min(totalBytes, candidate.bytes);
                }
            }
        }
        if (!batch.tables.empty()) {
            lastTableLineage = 0;
            lastTableEntry = nullptr;
            retireTableBatch(context.recorder, std::move(batch));
        }
        tableImagesSweepAt = std::max<std::size_t>(TableImagesExpiredSweepMin, tableImages.size() + 64u);
    }
    giveUpBuried();
    const auto* surfaces = Resolve::Surfaces();
    const auto retirements = surfaces != nullptr ? surfaces->Retirements() : std::uint64_t{0};
    TableReaper::RetiredBatch retiredBatch;
    const auto releaseRetired = [&](TableImages& held) {
        held.retirements = retirements;
        bool released = false;
        for (std::size_t position = 0; position < held.records.size(); ++position) {
            if (held.records[position] == nullptr || !held.records[position]->retired) continue;
            if (held.records[position]->handedToWrite) markOverwritten(held, position, held.records[position]->handedToWriteSerial);
            retiredBatch.records.push_back(held.records.Take(position));
            if (position < held.owners.size() && held.owners[position] != nullptr) retiredBatch.owners.push_back(held.owners.Take(position));
            if (auto block = held.ownerRuns.Take(position)) retiredBatch.owners.push_back(std::move(block));
            held.SetIndexed(position, nullptr);
            released = true;
        }
        if (!released) return;
        held.retiredPositions.clear();
        held.retiredScanAll = true;
        if (held.bound != nullptr) {
            retireMapId(held.bound->id);
            retiredBatch.bounds.push_back(std::move(held.bound));
        }
        totals.tableImageEntriesDropped++;
    };
    const auto releaseRetiredMatching = [&](TableImages& held, std::span<const Images::Surface* const> targets) {
        if (held.records.empty()) return;
        if (targets.size() > 64u) {
            releaseRetired(held);
            return;
        }
        for (const auto* target : targets) {
            if (target == nullptr || target->key.address == 0u || target->key.bytes == 0u) {
                releaseRetired(held);
                return;
            }
        }
        held.retirements = retirements;
        bool released = false;
        for (const auto* target : targets) {
            retirePosScratch.clear();
            held.index.AtAddress(target->key.address, retirePosScratch);
            for (const auto position : retirePosScratch) {
                if (position >= held.records.size() || held.records[position].get() != target) continue;
                if (target->handedToWrite) markOverwritten(held, position, target->handedToWriteSerial);
                retiredBatch.records.push_back(held.records.Take(position));
                if (position < held.owners.size() && held.owners[position] != nullptr) retiredBatch.owners.push_back(held.owners.Take(position));
                if (auto block = held.ownerRuns.Take(position)) retiredBatch.owners.push_back(std::move(block));
                held.SetIndexed(position, nullptr);
                if (!held.retiredScanAll) held.retiredPositions.push_back(position);
                released = true;
            }
        }
        if (!released) return;
        if (held.bound != nullptr) {
            retireMapId(held.bound->id);
            retiredBatch.bounds.push_back(std::move(held.bound));
        }
        totals.tableImageEntriesDropped++;
    };
    if (surfaces != nullptr) {
        if (retirements != retiredCursor) {
            retiredScratch.clear();
            if (!surfaces->RetiredSince(retiredCursor, retiredScratch)) {
                for (auto& [lineage, held] : tableImages) releaseRetired(held);
                totals.tableRetirementFullSweeps++;
            } else {
                dirtyGroupsScratch.clear();
                matchedRetiredScratch.clear();
                for (const auto* surface : retiredScratch) {
                    const auto found = recordTables.find(surface);
                    if (found == recordTables.end()) continue;
                    matchedRetiredScratch.push_back(surface);
                    for (const auto group : found->second) dirtyGroupsScratch.push_back(group);
                    recordTables.erase(found);
                }
                if (!dirtyGroupsScratch.empty()) {
                    std::sort(dirtyGroupsScratch.begin(), dirtyGroupsScratch.end());
                    dirtyGroupsScratch.erase(std::unique(dirtyGroupsScratch.begin(), dirtyGroupsScratch.end()), dirtyGroupsScratch.end());
                    for (const auto group : dirtyGroupsScratch) {
                        if (const auto family = tableFamilies.find(group); family != tableFamilies.end()) {
                            for (const auto& member : family->second.members) releaseRetiredMatching(*member.table, matchedRetiredScratch);
                        }
                    }
                }
            }
        }
    } else if (const auto now = TickClock::now(); retirements != tableRetirements && now - tableRetirementSweep >= TableRetirementSweepInterval) {
        tableRetirements = retirements;
        tableRetirementSweep = now;
        for (auto& [lineage, held] : tableImages) {
            if (held.retirements != retirements) releaseRetired(held);
        }
    }
    if (surfaces != nullptr && !overwrittenWaiting.empty() && surfaces->Creations() != createdCursor) wakeWaiting(*surfaces);
    const std::uint64_t tableKey = base->id != 0u ? base->id : base->lineage;
    TableImages* entryPtr = (tableKey != 0u && tableKey == lastTableLineage) ? lastTableEntry : nullptr;
    bool opened = false;
    if (entryPtr == nullptr) {
        auto found = tableImages.find(tableKey);
        auto& family = tableFamilies[tableGroupKey(base->lineage, tableKey)];
        if (found != tableImages.end() && family.last != 0u && family.last != tableKey) family.keeps = TableVersionKeeps;
        if (found == tableImages.end() && base->lineage != 0u) {
            const auto stealEntry = [&](std::unordered_map<std::uint64_t, TableImages>::iterator victimIt, std::uint64_t victimKey) {
                if (victimKey == lastTableLineage) {
                    lastTableLineage = 0;
                    lastTableEntry = nullptr;
                }
                TableImages stolen = std::move(victimIt->second);
                if (stolen.bound != nullptr) {
                    retireMapId(stolen.bound->id);
                    retiredBatch.bounds.push_back(std::move(stolen.bound));
                }
                family.Leave(victimKey);
                stolen.taken = true;
                tableImages.erase(victimIt);
                return tableImages.emplace(tableKey, std::move(stolen)).first;
            };
            const auto lastKey = family.last;
            if (const auto built = tableImages.find(base->previous); lastKey == 0u && built != tableImages.end() && !built->second.elements.empty()) {
                auto& pred = built->second;
                if (pred.retirements != retirements) releaseRetired(pred);
                found = tableImages.emplace(tableKey, TableImages{}).first;
                auto& held = found->second;
                followTable(held, pred, retiredBatch);
                held.holder = ++nextTableHolder;
                held.ClearOverwritten();
                held.retiredPositions.clear();
                held.retiredScanAll = true;
                for (std::size_t position = 0; position < held.rows.size(); ++position) held.SetIndexed(position, nullptr);
                opened = true;
                totals.tableLineagesOpened++;
            } else if (lastKey != 0u && lastKey != tableKey) {
                auto predKey = lastKey;
                if (base->previous != 0u && base->previous != lastKey) {
                    if (const auto built = tableImages.find(base->previous); built != tableImages.end() && built->second.lineage == base->lineage && !built->second.elements.empty()) {
                        predKey = base->previous;
                        totals.tablesFromPrevious++;
                    }
                }
                if (const auto predIt = tableImages.find(predKey); predIt != tableImages.end() && !predIt->second.elements.empty()) {
                    const bool unreferenced = tableBaseUnreferenced(predIt->second);
                    if (family.bound.Holds(tableKey)) {
                        totals.tablesReturned++;
                        family.keeps = TableVersionKeeps;
                    }
                    const bool keepsVersions = family.keeps != 0u && Tables::CopiesVersions(base->deferred.size());
                    if (keepsVersions) --family.keeps;
                    if (unreferenced || (!keepsVersions && !boundByThisOperation(predIt->second))) {
                        if (!unreferenced) totals.tablesTakenOver++;
                        found = stealEntry(predIt, predKey);
                    } else {
                        auto victimIt = tableImages.end();
                        std::uint64_t victimKey = 0u;
                        std::uint64_t victimUse = ~std::uint64_t{0};
                        if (family.members.size() >= Tables::VersionsKept(base->deferred.size())) {
                            for (const auto& member : family.members) {
                                if (member.key == predKey || member.table->elements.empty() || member.table->lastUse >= victimUse) continue;
                                victimUse = member.table->lastUse;
                                victimKey = member.key;
                            }
                            if (victimKey != 0u) victimIt = tableImages.find(victimKey);
                        }
                        auto& pred = predIt->second;
                        if (pred.retirements != retirements) releaseRetired(pred);
                        if (victimIt != tableImages.end()) {
                            followTable(victimIt->second, pred, retiredBatch);
                            found = stealEntry(victimIt, victimKey);
                        } else {
                            found = tableImages.emplace(tableKey, TableImages{}).first;
                            followTable(found->second, pred, retiredBatch);
                            found->second.taken = true;
                        }
                    }
                }
            }
        }
        if (found == tableImages.end()) {
            found = tableImages.emplace(tableKey, TableImages{}).first;
            found->second.holder = ++nextTableHolder;
        }
        entryPtr = &found->second;
        entryPtr->lineage = base->lineage;
        family.Join(tableKey, *entryPtr);
        if (base->lineage != 0u) family.last = tableKey;
        family.bound.Note(tableKey);
        lastTableLineage = tableKey;
        lastTableEntry = entryPtr;
    }
    auto& entry = *entryPtr;
    const std::uint64_t groupKey = tableGroupKey(entry.lineage, tableKey);
    for (std::size_t position = 0; opened && position < entry.records.size(); ++position) {
        const auto* surface = entry.records[position].get();
        if (surface == nullptr) continue;
        entry.SetIndexed(position, surface);
        auto& list = recordTables[surface];
        if (list.empty() || list.back() != groupKey) list.push_back(groupKey);
    }
    const auto& prev = entry;
    entry.lastUse = ++tableImagesClock;
    entry.usedAt = tableNow;
    if (surfaces != nullptr) entry.retirements = retirements;
    else if (entry.retirements != retirements) releaseRetired(entry);
    if (!retiredBatch.records.empty() || !retiredBatch.owners.empty() || !retiredBatch.bounds.empty() || !retiredBatch.tables.empty()) {
        retireTableBatch(context.recorder, std::move(retiredBatch));
    }
    if (splitTimers) {
        totals.tableSplit[0] += elapsed(tMark);
        tMark = TickClock::now();
    }
    const bool emptyEntry = entry.bound == nullptr && prev.elements.empty();
    const bool depthsMoved = entry.depths != depthGeneration;
    const bool fresh = emptyEntry;
    if (fresh && emptyEntry) totals.tableWholeNew++;
    else if (fresh) totals.tableWholeDepth++;
    const bool rebased = !fresh && (entry.basePtr != base.get() || (entry.base.expired() ? entry.base.lock() != base : false));
    auto& stale = staleScratch;
    auto& stalePositions = stalePositionsScratch;
    stalePositions.clear();
    bool staleInit = false;
    bool anyStale = false;
    const auto markStale = [&](std::size_t position) {
        if (!staleInit) {
            stale.assign(prev.elements.size(), false);
            staleInit = true;
        }
        if (!stale[position]) {
            stale[position] = true;
            stalePositions.push_back(position);
        }
        anyStale = true;
    };
    if (!fresh && depthsMoved) {
        totals.tableDepthRefreshes++;
        ensureDepthSnapshot(depthGeneration);
        const auto count = std::min({prev.elements.size(), prev.index.Size(), prev.owners.size(), prev.records.size()});
        for (const auto position : prev.depthPositions) {
            if (position >= count) continue;
            const auto& span = prev.index.Memory(position);
            if (span.bytes == 0u) continue;
            const Images::DepthRecord* depth = nullptr;
            for (const auto& candidate : depthSnapshotScratch) {
                if (candidate.address == span.address || (candidate.stencilAddress != 0u && candidate.stencilAddress == span.address)) {
                    depth = candidate.record;
                    break;
                }
            }
            const bool wasDepth = prev.records[position] == nullptr && prev.owners[position] != nullptr;
            if ((depth != nullptr) == wasDepth && (depth == nullptr || prev.owners[position].get() == depth)) continue;
            markStale(position);
            totals.tableDepthRebinds++;
        }
        for (const auto& candidate : depthSnapshotScratch) {
            depthQueryScratch.clear();
            prev.index.AtAddress(candidate.address, depthQueryScratch);
            if (candidate.stencilAddress != 0u && candidate.stencilAddress != candidate.address) prev.index.AtAddress(candidate.stencilAddress, depthQueryScratch);
            for (const auto position : depthQueryScratch) {
                if (position >= count) continue;
                if (staleInit && stale[position]) continue;
                const bool wasDepth = prev.records[position] == nullptr && prev.owners[position] != nullptr;
                if (wasDepth && prev.owners[position].get() == candidate.record) continue;
                markStale(position);
                totals.tableDepthRebinds++;
            }
        }
        if (!anyStale) entry.depths = depthGeneration;
    }
    if (!fresh && !prev.depthPositions.empty() && (entry.feedbackDepth != feedbackDepthAddress || entry.feedbackStencil != feedbackStencilAddress)) {
        const auto count = std::min({prev.elements.size(), prev.index.Size(), prev.owners.size(), prev.records.size()});
        for (const auto position : prev.depthPositions) {
            if (position >= count) continue;
            const auto addr = prev.index.Memory(position).address;
            if (addr == 0u) continue;
            const bool wasFeedback = (entry.feedbackDepth != 0u && addr == entry.feedbackDepth) || (entry.feedbackStencil != 0u && addr == entry.feedbackStencil);
            const bool nowFeedback = (feedbackDepthAddress != 0u && addr == feedbackDepthAddress) || (feedbackStencilAddress != 0u && addr == feedbackStencilAddress);
            if (wasFeedback != nowFeedback) markStale(position);
        }
        if (!anyStale) {
            entry.feedbackDepth = feedbackDepthAddress;
            entry.feedbackStencil = feedbackStencilAddress;
        }
    }
    if (!fresh && (entry.bound == nullptr || entry.retiredScanAll || !entry.retiredPositions.empty())) {
        const auto count = std::min({prev.elements.size(), prev.records.size(), prev.owners.size()});
        const bool taken = entry.taken && !entry.retiredScanAll;
        const auto markUnbound = [&](std::size_t position) {
            if (position >= count || prev.records[position] != nullptr || prev.owners[position] != nullptr) return;
            markStale(position);
            totals.tableImageStaleUnbound++;
        };
        if (!entry.retiredScanAll && !entry.taken && !entry.retiredPositions.empty()) {
            for (const auto position : entry.retiredPositions) markUnbound(position);
        } else if (entry.unboundKnown && !entry.retiredScanAll) {
            std::erase_if(entry.unbound, [&](std::uint32_t position) {
                if (position >= count || prev.records[position] != nullptr || prev.owners[position] != nullptr) return true;
                if (taken && entry.Overwritten(position) != 0u) return false;
                markUnbound(position);
                return true;
            });
            if (taken) {
                for (const auto position : entry.retiredPositions) markUnbound(position);
            }
        } else {
            entry.unbound.clear();
            for (std::size_t position = 0; position < count; ++position) {
                if (entry.records[position] == nullptr && entry.owners[position] == nullptr) entry.unbound.push_back(static_cast<std::uint32_t>(position));
            }
            entry.unboundKnown = true;
            for (std::size_t position = 0; position < count; ++position) {
                if (taken && entry.Overwritten(position) != 0u) continue;
                markUnbound(position);
            }
            if (taken) {
                for (const auto position : entry.retiredPositions) markUnbound(position);
            }
        }
        entry.retiredPositions.clear();
        entry.retiredScanAll = false;
        entry.taken = false;
        if (entry.bound == nullptr) anyStale = true;
    }
    auto& touched = touchedScratch;
    touched.clear();
    if (!fresh) {
        followChanges(prev, tableChanges, Events::Shared(), entry.sharedNoted, entry.sharedStamp, true);
        if (tableChangesFollowed() == TableCheck::Compare) compareTouched(prev, touched, entry.sharedNoted, entry.comparedStamp, sharedNoted);
        if (entry.hasUnowned) followChanges(prev, tableImageChanges, Events::Images(), entry.imagesNoted, entry.imagesStamp, false);
    }
    if (!touched.empty()) {
        auto* table = Resolve::Surfaces();
        bool refreshed = false;
        for (const auto& [position, notedAt] : touched) {
            if (staleInit && stale[position]) continue;
            const auto& record = prev.records[position];
            if (record == nullptr && prev.owners[position] != nullptr) {
                totals.tableImageDepthKept++;
                continue;
            }
            if (const auto overwritten = record == nullptr ? entry.Overwritten(position) : 0u; overwritten != 0u) {
                const auto& mem = prev.index.Memory(position);
                if (mem.bytes != 0u && memoryRevives(mem.address, mem.bytes, overwritten)) {
                    entry.SetOverwritten(position, 0u);
                    markStale(position);
                    totals.tableOverwrittenRevived++;
                    continue;
                }
                totals.tableOverwrittenSkipped++;
                continue;
            }
            if (record != nullptr && !record->retired && table != nullptr) {
                totals.tableImageRefreshes++;
                if (record->gpuNewer || record->mirrorStale || notedAt < record->checkedNotes) continue;
                if (record->state == Images::State::Ready) record->checkedNotes = sharedNoted;
                totals.tableImageRefreshesAsked++;
                if (table->RefreshIfChanged(record)) {
                    totals.recordsRefreshed++;
                    refreshed = true;
                }
                continue;
            }
            if (record != nullptr) totals.tableImageRetired++;
            markStale(position);
            totals.tableImageStaleTouched++;
        }
        if (refreshed && context.recorder != nullptr) drainSurfaces(context, *context.recorder);
    }
    entry.sharedStamp = sharedStamp;
    entry.imagesStamp = imagesStamp;
    entry.sharedNoted = sharedNoted;
    entry.imagesNoted = imagesNoted;
    entry.comparedStamp = comparedStamp;
    if (!fresh && !rebased && !anyStale) {
        if (splitTimers) totals.tableSplit[1] += elapsed(tMark);
        totals.tableImageHits++;
        outTableMap = entry.bound;
        const auto batchSerial = context.recorder != nullptr ? context.recorder->OpenBatchSerial() : 0u;
        noteTableStorage(context, entry, batchSerial != 0u && entry.lastBatchSerial == batchSerial);
        entry.lastBatchSerial = batchSerial;
        return true;
    }
    if (splitTimers) {
        totals.tableSplit[1] += elapsed(tMark);
        tMark = TickClock::now();
    }
    auto& rebind = rebindScratch;
    rebind.clear();
    auto& claiming = claimingScratch;
    claiming.clear();
    const auto priorId = prev.baseId;
    const bool takesClaims = rebased && base->lineage != 0u && priorId != 0u && base->id > priorId;
    const auto wordsHash = [](const Heap::SlotRequest& request) {
        std::uint64_t hash = 0xcbf29ce484222325ull;
        for (std::size_t index = 0; index < request.words.size(); index += 2u) {
            hash = (hash ^ (static_cast<std::uint64_t>(request.words[index]) | (static_cast<std::uint64_t>(request.words[index + 1u]) << 32u))) * 0x9e3779b97f4a7c15ull;
            hash ^= hash >> 29u;
        }
        return hash;
    };
    const auto keepNewWords = [&](const auto& before) {
        std::ranges::sort(claiming);
        if (claiming.size() > std::max<std::size_t>(64u, base->deferred.size() / 16u)) claiming.clear();
        auto& moved = movedRequestsScratch;
        moved.clear();
        for (const auto position : claiming) moved.push_back(wordsHash(before[position].request));
        std::ranges::sort(moved);
        std::erase_if(claiming, [&](std::size_t position) { return std::ranges::binary_search(moved, wordsHash(base->deferred[position].request)); });
    };
    bool inPlaceRebase = false;
    auto& previousPositions = previousPositionsScratch;
    previousPositions.clear();
    constexpr auto NoPosition = ~std::uint32_t{0};
    TableReaper::RetiredBatch ownerBlockRetired;
    const auto retireOwnerBlockAt = [&](std::size_t position) {
        if (auto block = entry.ownerRuns.Take(position)) ownerBlockRetired.owners.push_back(std::move(block));
    };
    if (rebased && base->samePositions && base->previous != 0u && base->previous == entry.baseId) {
        totals.tableChangesListed++;
        inPlaceRebase = base->changed.size() <= 64u || base->changed.size() * 4u <= base->deferred.size();
        if (inPlaceRebase) changedElementsScratch.assign(base->changed.begin(), base->changed.end());
    } else if (rebased) {
        const auto common = std::min(entry.elements.size(), base->deferred.size());
        inPlaceRebase = true;
        changedElementsScratch.clear();
        for (std::size_t position = entry.elements.SharesWith(base->deferred) ? common : 0u; position < common; ++position) {
            if (!sameRequest(entry.elements[position].request, base->deferred[position].request)) {
                changedElementsScratch.push_back(position);
                if (changedElementsScratch.size() > 64u && changedElementsScratch.size() * 4u > common) {
                    inPlaceRebase = false;
                    break;
                }
            }
        }
    }
    if (inPlaceRebase) {
        totals.tableImageRebased++;
        const auto oldCount = entry.elements.size();
        const auto count = base->deferred.size();
        const auto common = std::min(oldCount, count);
        if (count < oldCount) {
            for (std::size_t position = count; position < oldCount; ++position) {
                if (position < entry.owners.size() && entry.owners[position] != nullptr) ownerBlockRetired.owners.push_back(entry.owners.Extract(position));
                if (position < entry.records.size() && entry.records[position] != nullptr) ownerBlockRetired.records.push_back(entry.records.Extract(position));
                retireOwnerBlockAt(position);
            }
            std::erase_if(entry.depthPositions, [&](std::size_t pos) { return pos >= count; });
        }
        if (count != oldCount) {
            entry.rows.Resize(count);
            entry.index.Resize(count);
            entry.owners.Resize(count);
            entry.records.Resize(count);
        }
        const auto isStorage = [](const Heap::DeferredImage& element) { return (element.request.flags & Heap::RequestFlag::Storage) != 0u; };
        const bool storageMoved = count != oldCount || std::ranges::any_of(changedElementsScratch, [&](std::size_t position) { return isStorage(entry.elements[position]) || isStorage(base->deferred[position]); });
        if (storageMoved) {
            entry.storagePositions.clear();
            for (std::size_t position = 0; position < count; ++position) {
                if (isStorage(base->deferred[position])) entry.storagePositions.push_back(position);
            }
        }
        auto& dropped = droppedElementsScratch;
        if (takesClaims) {
            claiming.assign(changedElementsScratch.begin(), changedElementsScratch.end());
            keepNewWords(entry.elements);
        }
        dropped.assign(changedElementsScratch.begin(), changedElementsScratch.end());
        std::ranges::copy_if(stalePositions, std::back_inserter(dropped), [&](std::size_t position) { return position < common; });
        std::ranges::sort(dropped);
        dropped.erase(std::unique(dropped.begin(), dropped.end()), dropped.end());
        totals.tableImageRebasedKept += common - dropped.size();
        for (const auto position : dropped) {
            if (entry.owners[position] != nullptr) ownerBlockRetired.owners.push_back(entry.owners.Take(position));
            if (entry.records[position] != nullptr) ownerBlockRetired.records.push_back(entry.records.Take(position));
            retireOwnerBlockAt(position);
            entry.SetIndexed(position, nullptr);
            entry.SetOverwritten(position, 0u);
            totals.tableImageRebasedChanged++;
            rebind.push_back(position);
        }
        for (std::size_t position = common; position < count; ++position) {
            totals.tableImageRebasedChanged++;
            rebind.push_back(position);
        }
        entry.elements = base->deferred;
        entry.base = base;
        entry.basePtr = base.get();
        entry.baseId = base->id;
        entry.retiredPositions.clear();
        entry.retiredScanAll = false;
    } else if (fresh || rebased) {
        if (rebased) totals.tableImageRebased++;
        if (rebased) totals.tableFullRebases++;
        std::size_t reqMask = 0u;
        bool reqMapBuilt = false;
        const auto hashRequest = [](const Heap::SlotRequest& req) noexcept -> std::size_t {
            std::uint64_t hash = 0xcbf29ce484222325ull ^ req.kind ^ (static_cast<std::uint64_t>(req.flags) << 32u);
            for (std::size_t i = 0; i < 8u; i += 2u) {
                const std::uint64_t pair = static_cast<std::uint64_t>(req.words[i]) | (static_cast<std::uint64_t>(req.words[i + 1u]) << 32u);
                hash = (hash ^ pair) * 0x9e3779b97f4a7c15ull;
            }
            return static_cast<std::size_t>(hash ^ (hash >> 29u));
        };
        const auto ensureReqMap = [&] {
            if (reqMapBuilt) return;
            reqMapBuilt = true;
            std::size_t cap = 16u;
            const auto minCap = std::max<std::size_t>(16u, prev.elements.size() * 2u);
            while (cap < minCap) cap <<= 1u;
            rebaseReqScratch.assign(cap, ~std::uint32_t{0});
            reqMask = cap - 1u;
            for (std::size_t position = 0; position < prev.elements.size(); ++position) {
                if (staleInit && stale[position]) continue;
                const auto& req = prev.elements[position].request;
                auto rslot = hashRequest(req) & reqMask;
                while (rebaseReqScratch[rslot] != ~std::uint32_t{0}) {
                    if (sameRequest(prev.elements[rebaseReqScratch[rslot]].request, req)) break;
                    rslot = (rslot + 1u) & reqMask;
                }
                if (rebaseReqScratch[rslot] == ~std::uint32_t{0}) rebaseReqScratch[rslot] = static_cast<std::uint32_t>(position);
            }
        };
        const auto findPreviousByRequest = [&](const Heap::SlotRequest& req) -> std::size_t {
            if (!rebased) return ~std::size_t{0};
            ensureReqMap();
            auto rslot = hashRequest(req) & reqMask;
            while (rebaseReqScratch[rslot] != ~std::uint32_t{0}) {
                const auto prevIdx = rebaseReqScratch[rslot];
                if (sameRequest(prev.elements[prevIdx].request, req)) return prevIdx;
                rslot = (rslot + 1u) & reqMask;
            }
            return ~std::size_t{0};
        };
        const auto placeholderAt = [&](std::size_t position) { return entry.Overwritten(position) != 0u; };
        const auto count = base->deferred.size();
        std::size_t positionalMisses = 0;
        const bool follows = rebased;
        const auto usable = [&](std::size_t at, const Heap::SlotRequest& request) { return at < prev.elements.size() && (!staleInit || !stale[at]) && !placeholderAt(at) && sameRequest(prev.elements[at].request, request); };
        auto& landed = landedPositionsScratch;
        if (follows) previousPositions.assign(count, NoPosition);
        if (follows) landed.assign(prev.elements.size(), NoPosition);
        std::vector<Heap::Span> memory(count);
        Tables::SharedColumn<TableElement> rows;
        Tables::SharedColumn<std::shared_ptr<const void>> owners;
        Tables::SharedColumn<std::shared_ptr<Images::Surface>> records;
        rows.Resize(count);
        owners.Resize(count);
        records.Resize(count);
        entry.storagePositions.clear();
        for (std::size_t position = 0; position < count; ++position) {
            const auto& element = base->deferred[position];
            if ((element.request.flags & Heap::RequestFlag::Storage) != 0u) entry.storagePositions.push_back(position);
            std::size_t prevPos = ~std::size_t{0};
            bool matchedPrev = false;
            if (rebased && usable(position, element.request)) {
                prevPos = position;
                matchedPrev = true;
            } else if (rebased && (follows || ++positionalMisses > 64u)) {
                prevPos = findPreviousByRequest(element.request);
                matchedPrev = prevPos != ~std::size_t{0} && usable(prevPos, element.request);
            }
            if (matchedPrev) {
                const auto held = prev.rows[prevPos];
                auto& row = rows.At(position);
                row.slot = held.slot;
                memory[position] = prev.index.Memory(prevPos);
                if (follows) previousPositions[position] = static_cast<std::uint32_t>(prevPos);
                const bool again = follows && landed[prevPos] != NoPosition;
                auto owner = again ? owners[landed[prevPos]] : follows ? entry.owners.Extract(prevPos) : prev.owners[prevPos];
                auto record = again ? records[landed[prevPos]] : follows ? entry.records.Extract(prevPos) : prev.records[prevPos];
                if (follows && !again) landed[prevPos] = static_cast<std::uint32_t>(position);
                const auto* surface = record.get();
                if (owner != nullptr) owners.At(position) = std::move(owner);
                if (record != nullptr) records.At(position) = std::move(record);
                if (surface != nullptr) {
                    row.indexed = surface;
                    if (held.indexed != surface) {
                        auto& list = recordTables[surface];
                        if (list.empty() || list.back() != groupKey) list.push_back(groupKey);
                    }
                }
                totals.tableImageRebasedKept++;
                continue;
            }
            if (rebased) totals.tableImageRebasedChanged++;
            if (takesClaims && position < prev.elements.size() && !sameRequest(prev.elements[position].request, element.request)) claiming.push_back(position);
            rebind.push_back(position);
        }
        if (takesClaims) keepNewWords(prev.elements);
        entry.elements = base->deferred;
        entry.anyOverwritten = false;
        entry.tail.reset();
        if (!entry.owners.empty() || !entry.records.empty() || !entry.ownerRuns.Empty() || (follows && !prev.ownerRuns.Empty())) {
            TableReaper::RetiredBatch batch;
            entry.rows.Retire(batch.owners);
            entry.owners.Retire(batch.owners);
            entry.records.Retire(batch.owners);
            if (follows) {
                Tables::OwnerRuns moved;
                moved.Move(prev.ownerRuns, previousPositions, runScratch);
                entry.ownerRuns.Retire(batch.owners);
                entry.ownerRuns = std::move(moved);
            } else {
                entry.ownerRuns.Retire(batch.owners);
            }
            retireTableBatch(context.recorder, std::move(batch));
        }
        entry.rows = std::move(rows);
        entry.owners = std::move(owners);
        entry.records = std::move(records);
        entry.index.Build(memory);
        entry.base = base;
        entry.basePtr = base.get();
        entry.baseId = base->id;
        entry.retiredPositions.clear();
        entry.retiredScanAll = false;
        if (fresh) totals.tableImageWhole++;
    } else if (staleInit) {
        std::ranges::sort(stalePositions);
        rebind.insert(rebind.end(), stalePositions.begin(), stalePositions.end());
    }
    if (splitTimers) totals.rebindSub[0] += elapsed(tMark);
    SampledHoist hoist;
    if (!rebind.empty()) {
        if (planned.tape && runNotes.Pending()) flushRunNotes(RecordPlans::Flush::Images);
        hoist.table = Resolve::Surfaces();
        hoist.memoizes = !Downgrades::Watching();
        hoist.refreshes = true;
        hoist.hasSampledHooks = nanCensus().draws != 0u || frameCapture().ops != 0u;
        hoist.anyMetadataClears = metadataClears != nullptr && metadataClears->AnyPending();
        hoist.depthGeneration = depthGeneration;
        hoist.currentFrame = ResidencyService::Get().Frame();
        hoist.latestShared = Events::Shared().Serial();
        hoist.currentShared = sharedStamp;
        hoist.currentHeap = Resolve::HeapDevice();
        hoist.batchSerial = context.recorder != nullptr ? context.recorder->OpenBatchSerial() : 0u;
        hoist.deferDrain = true;
        hoist.colorOptimalLayout = true;
    }
    auto& refusedImage = lastRefusedImage();
    bool anyOverrideChanged = fresh || rebased || entry.bound == nullptr;
    bool anyOwnerChanged = fresh || rebased || entry.bound == nullptr;
    const bool prevReportsStores = entry.reportsStores;
    auto promotionsBefore = totals.surfacesPromoted;
    const auto absorbPromotedPositions = [&](std::size_t currentPosition) {
        if (totals.surfacesPromoted == promotionsBefore) return;
        promotionsBefore = totals.surfacesPromoted;
        anyOverrideChanged = true;
        anyOwnerChanged = true;
        if (!entry.retiredPositions.empty()) {
            for (const auto pos : entry.retiredPositions) {
                if (pos < entry.elements.size() && pos != currentPosition && entry.records[pos] == nullptr && entry.owners[pos] == nullptr) {
                    rebind.push_back(pos);
                }
            }
            entry.retiredPositions.clear();
        }
    };
    const auto indexRecordPos = [&](std::size_t position) {
        if (position >= entry.records.size()) return;
        const auto* surface = entry.records[position].get();
        if (entry.rows[position].indexed == surface) return;
        entry.SetIndexed(position, surface);
        if (surface == nullptr) return;
        auto& list = recordTables[surface];
        if (list.empty() || list.back() != groupKey) list.push_back(groupKey);
    };
    const auto place = [&](std::size_t position, const Heap::Span& memory) {
        const auto& held = entry.index.Memory(position);
        if (held.address == memory.address && held.bytes == memory.bytes) return;
        entry.index.Move(position, memory);
        tableChanges.Watch(memory.address, memory.bytes);
        tableImageChanges.Watch(memory.address, memory.bytes);
    };
    const bool bindlessStorage = isBindlessStorageTable(entry);
    const bool speculativeStorage = bindlessStorage && tableStoresReported(*base);
    bool reclaimedStorageForTable = false;
    const bool unboundListed = entry.unboundKnown;
    entry.unboundKnown = false;
    for (std::size_t rebindIndex = 0; rebindIndex < rebind.size(); ++rebindIndex) {
        const auto position = rebind[rebindIndex];
        const auto& deferred = entry.elements[position];
        if (!refusedImage.empty()) refusedImage.clear();
        const auto prevSlot = entry.rows[position].slot;
        auto slot = prevSlot;
        const auto* prevOwner = entry.owners[position].get();
        const auto* prevRecord = entry.records[position].get();
        const bool prevRecordNull = prevRecord == nullptr;
        if ((deferred.request.flags & Heap::RequestFlag::Storage) != 0u) {
            if (context.recorder != nullptr && hoist.table != nullptr && hoist.table->HasWork()) drainSurfaces(context, *context.recorder);
            const auto storageMark = splitTimers ? TickClock::now() : TickClock::time_point{};
            auto record = ownedStorage(context, deferred.request, slot, stage.program.codeAddress, nullptr, nullptr, &hoist, speculativeStorage, &entry, &reclaimedStorageForTable);
            if (splitTimers) totals.rebindSub[3] += elapsed(storageMark);
            if (record == nullptr && tableStoresReported(*base)) {
                const auto why = "table storage element without a record (" + (refusedImage.empty() ? std::string("not held") : refusedImage) + "): a store to it faults";
                noteImage(stage, Downgrades::Kind::TableStorageRejected, deferred.index, deferred.request, why.c_str());
                entry.SetSlot(position, 0u);
                place(position, {});
                retireOwnerBlockAt(position);
                entry.owners.Clear(position);
                entry.records.Clear(position);
                indexRecordPos(position);
                if (prevSlot != 0u || !prevRecordNull) anyOverrideChanged = true;
                if (prevOwner != nullptr) anyOwnerChanged = true;
                absorbPromotedPositions(position);
                continue;
            }
            if (record == nullptr) {
                if (entry.bound != nullptr) retireMapId(entry.bound->id);
                entry.bound.reset();
                entry.tail.reset();
                const auto why = "table storage image without a record (" + (refusedImage.empty() ? std::string("not held") : refusedImage) + ")";
                noteImage(stage, Downgrades::Kind::UpstreamStorage, deferred.index, deferred.request, why.c_str());
                reason = why;
                return false;
            }
            entry.SetSlot(position, slot);
            place(position, {record->key.address, record->key.bytes});
            if (slot != prevSlot || prevRecordNull) anyOverrideChanged = true;
            if (record->device.get() != prevOwner || record.get() != prevRecord || slot != prevSlot) {
                retireOwnerBlockAt(position);
                anyOwnerChanged = true;
            }
            if (context.recorder != nullptr) {
                if (auto slotOwner = record->StorageSlotOwner()) context.recorder->Keep(std::move(slotOwner));
            }
            entry.owners.At(position) = record->device;
            entry.records.At(position) = std::move(record);
            indexRecordPos(position);
            absorbPromotedPositions(position);
            continue;
        }
        const auto slotMark = splitTimers ? TickClock::now() : TickClock::time_point{};
        const auto hitsBefore = totals.sampledMemoHits;
        Images::SurfaceKey keptShape;
        std::uint64_t keptSerial = 0;
        const bool isNew = !claiming.empty() && std::ranges::binary_search(claiming, position);
        auto overwritten = entry.Overwritten(position);
        bool kept = overwritten != 0u && !(isNew && (overwritten & BuriedMark) != 0u) && keepsOverwritten(deferred.request, hoist.table, overwritten, keptShape);
        if (!kept && isNew) overwritten = 0u;
        entry.SetOverwritten(position, overwritten);
        const bool memoHit = !kept && trySampledMemoHit(context, stage.program, deferred, slot, &entry.owners.At(position), &entry.records.At(position), &hoist, nullptr, feedbackDepthAddress, feedbackStencilAddress);
        bool slotOk = memoHit;
        std::optional<Images::ImageKey> decodedKey;
        if (!memoHit) {
            const Images::ImageKey* decodedPtr = nullptr;
            if (!kept && !overwrittenShapes.empty()) {
                std::string keyWhy;
                decodedKey = Images::KeyOf(deferred.request.words, keyWhy);
                if (decodedKey.has_value()) {
                    decodedPtr = &*decodedKey;
                    if (overwrittenShapeKept(deferred.request, hoist.table, keptShape, keptSerial, decodedPtr, isNew)) {
                        kept = true;
                        entry.SetOverwritten(position, keptSerial);
                    }
                }
            }
            if (kept) {
                waitForShape({groupKey, entry.holder, static_cast<std::uint32_t>(position), shapeHash(keptShape), keptShape});
                slot = 0u;
                if (entry.owners[position] != nullptr) ownerBlockRetired.owners.push_back(entry.owners.Take(position));
                if (entry.records[position] != nullptr) ownerBlockRetired.records.push_back(entry.records.Take(position));
                indexRecordPos(position);
                totals.tableOverwrittenKept++;
            }
            slotOk = kept || ownedSampledSlot(context, stage.program, deferred, slot, &entry.owners.At(position), &entry.records.At(position), &hoist, true, false, decodedPtr, nullptr, feedbackDepthAddress, feedbackStencilAddress);
        }
        if (splitTimers) totals.rebindSub[totals.sampledMemoHits != hitsBefore ? 1 : 2] += elapsed(slotMark);
        if (!slotOk) {
            if (entry.bound != nullptr) retireMapId(entry.bound->id);
            entry.bound.reset();
            entry.tail.reset();
            const auto why = "table image without a record (" + (refusedImage.empty() ? std::string(Resolve::Surfaces() == nullptr ? "no surface table" : "not held") : refusedImage) + ")";
            noteImage(stage, Downgrades::Kind::UpstreamSampled, deferred.index, deferred.request, why.c_str());
            reason = why;
            return false;
        }
        entry.SetSlot(position, slot);
        if (const auto& record = entry.records[position]; record != nullptr && hoist.table != nullptr) {
            if (isNew) hoist.table->NoteRegistered(record, priorId, base->id, std::chrono::steady_clock::now());
            else if (!record->registered.Known() && base->id != 0u) hoist.table->NoteSeen(record, base->id, std::chrono::steady_clock::now());
        }
        if (slot != prevSlot) anyOverrideChanged = true;
        if (entry.owners[position].get() != prevOwner || entry.records[position].get() != prevRecord || slot != prevSlot) {
            retireOwnerBlockAt(position);
            anyOwnerChanged = true;
        }
        Heap::Span memory{};
        if (entry.records[position] != nullptr) {
            memory = {entry.records[position]->key.address, entry.records[position]->key.bytes};
        } else if (decodedKey.has_value()) {
            memory = {decodedKey->surface.address, decodedKey->surface.bytes};
        } else {
            try {
                const auto resource = Graphics::DecodeTextureResource(deferred.request.words);
                memory = {resource.baseAddress, Graphics::SurfaceGuestBytes(resource)};
            } catch (const std::exception&) {
                memory = {};
            }
        }
        place(position, memory);
        indexRecordPos(position);
        absorbPromotedPositions(position);
    }
    if (context.recorder != nullptr && hoist.table != nullptr && hoist.table->HasWork()) drainSurfaces(context, *context.recorder);
    if (splitTimers) {
        totals.tableSplit[2] += elapsed(tMark);
        tMark = TickClock::now();
    }
    const auto unboundAt = [&](std::size_t position) { return position < entry.records.size() && position < entry.owners.size() && entry.records[position] == nullptr && entry.owners[position] == nullptr; };
    if (fresh || (rebased && !inPlaceRebase)) {
        entry.depthPositions.clear();
        entry.unbound.clear();
        const auto depthCount = std::min(entry.records.size(), entry.owners.size());
        for (std::size_t position = 0; position < depthCount; ++position) {
            if (entry.records[position] != nullptr) continue;
            if (entry.owners[position] != nullptr) entry.depthPositions.push_back(position);
            else entry.unbound.push_back(static_cast<std::uint32_t>(position));
        }
        entry.unboundKnown = true;
    } else {
        entry.unboundKnown = unboundListed;
        for (const auto position : rebind) {
            if (unboundAt(position)) entry.unbound.push_back(static_cast<std::uint32_t>(position));
            const bool isDepth = position < entry.records.size() && position < entry.owners.size() && entry.records[position] == nullptr && entry.owners[position] != nullptr;
            const auto found = std::ranges::find(entry.depthPositions, position);
            if (isDepth) {
                if (found == entry.depthPositions.end()) entry.depthPositions.push_back(position);
            } else if (found != entry.depthPositions.end()) {
                entry.depthPositions.erase(found);
            }
        }
        if (entry.unbound.size() > entry.elements.size()) {
            std::ranges::sort(entry.unbound);
            entry.unbound.erase(std::unique(entry.unbound.begin(), entry.unbound.end()), entry.unbound.end());
            std::erase_if(entry.unbound, [&](std::uint32_t position) { return !unboundAt(position); });
        }
    }
    const bool anyRejectedStorage = std::ranges::any_of(entry.storagePositions, [&](std::size_t position) { return position < entry.records.size() && entry.records[position] == nullptr; });
    entry.reportsStores = tableStoresReported(*base) && (bindlessStorage || anyRejectedStorage);
    if (entry.reportsStores != prevReportsStores) anyOverrideChanged = true;
    entry.index.Settle();
    const auto ownCount = std::min({entry.index.Size(), entry.records.size(), entry.owners.size()});
    if (entry.unboundKnown) {
        entry.hasUnowned = std::ranges::any_of(entry.unbound, [&](std::uint32_t position) { return position < ownCount && entry.index.Memory(position).bytes != 0u && unboundAt(position); });
    } else if (!fresh && !rebased && !entry.hasUnowned) {
        for (const auto position : rebind) {
            if (position < ownCount && entry.index.Memory(position).bytes != 0u && entry.records[position] == nullptr && entry.owners[position] == nullptr) {
                entry.hasUnowned = true;
                break;
            }
        }
    } else {
        entry.hasUnowned = false;
        for (std::size_t position = 0; position < ownCount; ++position) {
            if (entry.index.Memory(position).bytes != 0u && entry.records[position] == nullptr && entry.owners[position] == nullptr) {
                entry.hasUnowned = true;
                break;
            }
        }
    }
    entry.depths = Images::Depths().Generation();
    entry.feedbackDepth = feedbackDepthAddress;
    entry.feedbackStencil = feedbackStencilAddress;
    if (!anyOverrideChanged && !anyOwnerChanged && entry.bound != nullptr) {
        if (!ownerBlockRetired.owners.empty() || !ownerBlockRetired.records.empty() || ownerBlockRetired.bound != nullptr) {
            retireTableBatch(context.recorder, std::move(ownerBlockRetired));
        }
        outTableMap = entry.bound;
        totals.tableImageBinds += rebind.size();
        noteTableStorage(context, entry);
        entry.lastBatchSerial = context.recorder != nullptr ? context.recorder->OpenBatchSerial() : 0u;
        if (splitTimers) totals.tableSplit[3] += elapsed(tMark);
        return true;
    }
    auto bound = std::make_shared<Tables::Mirror>();
    bound->id = (!anyOverrideChanged && entry.bound != nullptr) ? entry.bound->id : nextTableImagesId++;
    bound->lineage = base->lineage;
    bound->slotBase = base->slotBase;
    bound->source = base->source != nullptr ? base->source : base;
    if (base->source != nullptr) {
        bound->overrides = base->overrides;
        bound->owners = base->owners;
    }
    const auto& words = bound->source->map;
    if (base->source != nullptr || base->slotBase > words.size()) {
        entry.tail.reset();
        bound->overrides.reserve(bound->overrides.size() + entry.elements.size());
        for (std::size_t position = 0; position < entry.elements.size(); ++position) bound->overrides.emplace_back(base->slotBase + entry.elements[position].index, entry.rows[position].slot);
    } else {
        bound->tail = tableTail(*base, entry, rebind);
    }
    for (const auto position : entry.storagePositions) {
        if (position < entry.records.size() && entry.records[position] == nullptr) bound->overrides.emplace_back(bound->source->map[ShaderRecompiler::ImageTableAbi::HeaderElementFaults] + entry.elements[position].index, rejectedStorageElement());
    }
    if (entry.reportsStores) bound->overrides.emplace_back(ShaderRecompiler::ImageTableAbi::HeaderVersion, bound->source->map[ShaderRecompiler::ImageTableAbi::HeaderVersion] | ShaderRecompiler::ImageTableAbi::StoreNoteFlag);
    entry.ownerRuns.Fill(entry.owners.size(), ownerBlockRetired.owners, [&](std::size_t beginPos, std::size_t endPos) {
        Tables::OwnerRuns::Block blockOwners;
        blockOwners.reserve((endPos - beginPos) * 2u);
        for (std::size_t p = beginPos; p < endPos; ++p) {
            if (entry.owners[p] != nullptr) blockOwners.push_back(entry.owners[p]);
            if (p < entry.records.size() && entry.records[p] != nullptr) {
                const bool isStorage = p < entry.elements.size() && (entry.elements[p].request.flags & Heap::RequestFlag::Storage) != 0u;
                if (auto slotOwner = isStorage ? entry.records[p]->StorageSlotOwner() : entry.records[p]->SlotOwner()) blockOwners.push_back(std::move(slotOwner));
            }
        }
        totals.tableOwnerRunsBuilt++;
        return std::make_shared<const Tables::OwnerRuns::Block>(std::move(blockOwners));
    });
    const auto ownerRuns = entry.ownerRuns.Runs();
    bound->owners.reserve(bound->owners.size() + ownerRuns.size());
    for (const auto& run : ownerRuns) {
        if (!run.block->empty()) bound->owners.push_back(run.block);
    }
    totals.tableOwnerRunsHeld += ownerRuns.size();
    if (entry.bound != nullptr) {
        if (entry.bound->id != bound->id) retireMapId(entry.bound->id);
        ownerBlockRetired.bound = std::move(entry.bound);
    }
    if (!ownerBlockRetired.owners.empty() || !ownerBlockRetired.records.empty() || ownerBlockRetired.bound != nullptr) {
        retireTableBatch(context.recorder, std::move(ownerBlockRetired));
    }
    entry.bound = bound;
    outTableMap = std::move(bound);
    totals.tableImageBuilds++;
    totals.tableImageBinds += rebind.size();
    noteTableStorage(context, entry);
    entry.lastBatchSerial = context.recorder != nullptr ? context.recorder->OpenBatchSerial() : 0u;
    if (splitTimers) totals.tableSplit[3] += elapsed(tMark);
    return true;
}

inline std::shared_ptr<const std::vector<std::uint32_t>> DrawRecorder::tableTail(const Tables::Mirror& base, TableImages& entry, std::span<const std::size_t> rebound) {
    const auto slots = std::span<const std::uint32_t>(base.map).subspan(base.slotBase);
    const auto place = [&](std::vector<std::uint32_t>& tail, std::size_t position) {
        if (const auto index = entry.elements[position].index; index < tail.size()) tail[index] = entry.rows[position].slot;
    };
    const auto whole = [&] {
        auto tail = std::make_shared<std::vector<std::uint32_t>>(slots.begin(), slots.end());
        for (std::size_t position = 0; position < entry.elements.size(); ++position) place(*tail, position);
        return tail;
    };
    const auto check = tableTailsPatched();
    const bool sameWords = entry.tailBase == base.id || (base.keepsTail && base.previous != 0u && entry.tailBase == base.previous);
    std::shared_ptr<std::vector<std::uint32_t>> tail;
    if (check != TableCheck::Off && sameWords && entry.tail != nullptr && entry.tail->size() == slots.size()) {
        tail = std::make_shared<std::vector<std::uint32_t>>(*entry.tail);
        for (const auto position : rebound) place(*tail, position);
        totals.tableTailsPatched++;
        if (check == TableCheck::Compare) {
            if (const auto wanted = whole(); *wanted != *tail) {
                const auto at = std::ranges::mismatch(*wanted, *tail).in1 - wanted->begin();
                if (totals.tableTailsDiffering++ < 32u) std::fprintf(stderr, "[recode-table-tail-differs] table %llu lineage %llu: word %lld of %zu holds %u and not %u\n", static_cast<unsigned long long>(base.id), static_cast<unsigned long long>(base.lineage), static_cast<long long>(at), wanted->size(), (*tail)[static_cast<std::size_t>(at)], (*wanted)[static_cast<std::size_t>(at)]);
                tail = wanted;
            }
        }
    } else {
        tail = whole();
    }
    entry.tail = tail;
    entry.tailBase = base.id;
    return tail;
}

inline bool DrawRecorder::takenBefore(const Heap::Span& memory, std::uint64_t noted, std::uint64_t pulled) {
    constexpr std::uint64_t LookedBack = 4096u;
    const auto listed = [&](std::uint64_t from, std::uint64_t to) {
        Events::ChangeLog::Noted note;
        for (auto at = from; at < to; ++at) {
            if (Events::Shared().NoteAt(at, note) == Events::ChangeLog::NoteRead::Read && note.begin < memory.address + memory.bytes && memory.address < note.end) return true;
        }
        return false;
    };
    return !listed(noted, pulled) && listed(noted > LookedBack ? noted - LookedBack : 0u, noted);
}

inline void DrawRecorder::compareTouched(const TableImages& held, std::span<const TouchedElement> touched, std::uint64_t noted, std::uint64_t stamp, std::uint64_t pulled) {
    static const auto every = DrawChain::CompareEveryOf(std::getenv("APS5_RECODE_TABLE_CHANGES"));
    if (tableCompareTurn++ % every != 0u || stamp == 0u || !tableChanges.Knows(noted) || Events::Shared().NotesTaken() != pulled) return;
    if (pulled - noted > Events::ChangeLog::NotesKept / 2u) {
        totals.tableChangesTooFar++;
        return;
    }
    std::vector<std::uint32_t> wanted;
    held.index.Changed(Events::Shared(), stamp, wanted);
    std::erase_if(wanted, [&](std::uint32_t position) {
        const auto& memory = held.index.Memory(position);
        return !Events::Shared().ChangedSincePrecise(memory.address, memory.bytes, stamp, 0u) || std::ranges::any_of(touched, [&](const TouchedElement& element) { return element.position == position; });
    });
    if (Events::Shared().NotesTaken() != pulled) return;
    totals.tableChangesCompared++;
    std::erase_if(wanted, [&](std::uint32_t position) { return takenBefore(held.index.Memory(position), noted, pulled); });
    if (wanted.empty()) return;
    const auto& memory = held.index.Memory(wanted.front());
    if (totals.tableChangesMissed++ < 32u) std::fprintf(stderr, "[recode-table-change-missed] %llu notes after the last bind %zu changed elements were not found, the first is %u at 0x%llx+0x%llx (lineage %llu)\n", static_cast<unsigned long long>(pulled - noted), wanted.size(), wanted.front(), static_cast<unsigned long long>(memory.address), static_cast<unsigned long long>(memory.bytes), static_cast<unsigned long long>(held.lineage));
}

inline void DrawRecorder::noteTableStorage(const Context& context, const TableImages& entry, bool alreadyKeptInBatch) {
    const bool reported = entry.reportsStores;
    for (const auto position : entry.storagePositions) {
        if (position >= entry.elements.size() || position >= entry.records.size()) continue;
        const auto& request = entry.elements[position].request;
        const auto& record = entry.records[position];
        if (record == nullptr) continue;
        const bool written = (request.flags & Heap::RequestFlag::Written) != 0u;
        if (!alreadyKeptInBatch && context.recorder != nullptr) {
            context.recorder->Keep(record);
            if (auto slotOwner = record->StorageSlotOwner()) context.recorder->Keep(std::move(slotOwner));
        }
        if (record->device != nullptr) {
            if (const auto handle = record->device->NativeImageHandle(); handle != 0u) stageStorageImages.emplace_back(reinterpret_cast<VkImage>(handle), written);
        }
        if (written && !reported) writtenRecords.push_back(record);
    }
}

inline void DrawRecorder::leaveFamily(std::uint64_t groupKey, std::uint64_t key) {
    const auto family = tableFamilies.find(groupKey);
    if (family == tableFamilies.end()) return;
    family->second.Leave(key);
    if (family->second.members.empty()) tableFamilies.erase(family);
}

inline void DrawRecorder::followChanges(const TableImages& held, const Tables::ChangeFeed& feed, const Events::ChangeLog& log, std::uint64_t noted, std::uint64_t stamp, bool counted) {
    auto& touched = touchedScratch;
    const bool known = tableChangesFollowed() != TableCheck::Off && feed.Knows(noted);
    if (!known || held.index.Size() <= FewElements) {
        elementCandidatesScratch.clear();
        held.index.Changed(log, stamp, elementCandidatesScratch);
        for (const auto position : elementCandidatesScratch) touched.push_back({position, EveryNote});
        if (!known) totals.tableChangesWhole++;
        return;
    }
    auto& places = changedPlacesScratch;
    feed.JoinedSince(noted, places);
    if (places.empty()) return;
    auto& marks = touchedMarksScratch;
    if (marks.size() < held.index.Size()) marks.resize(held.index.Size(), 0u);
    const std::size_t base = touched.size();
    for (const auto& place : places) {
        const auto at = counted ? place.position : EveryNote;
        held.index.In(place.begin, place.end, [&](std::uint32_t position) {
            if (marks[position] != 0u) {
                auto& seen = touched[marks[position] - 1u];
                seen.notedAt = std::max(seen.notedAt, at);
                return;
            }
            touched.push_back({position, at});
            marks[position] = static_cast<std::uint32_t>(touched.size());
        });
    }
    for (std::size_t index = base; index < touched.size(); ++index) marks[touched[index].position] = 0u;
}

}

}
