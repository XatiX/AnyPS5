#include "prx/libSceAgcDriver/Unified/src/DrawRecorder/Recorder.hpp"

namespace AgcDriver::Unified::Record {

namespace {

std::uint64_t crossPassTargetFingerprint(const Graphics::State& state) {
    std::uint64_t hash = state.colors.size() * 11400714819323198485ull;
    if (!state.colors.empty()) hash ^= state.colors[0].address * 14029467366897019727ull;
    if (state.depth) {
        hash ^= state.depth->address * 1609587929392839161ull;
        hash ^= state.depth->htileAddress * 9650029242287828579ull;
    }
    return hash;
}

inline bool DrawRecorder::refusesTargetMemo(std::size_t why) {
    totals.targetMemoRefusals[why]++;
    return false;
}

inline bool DrawRecorder::recordTargetsFromMemo(Graphics::Recorder& recorder, const Graphics::State& state, std::vector<VkImageView>& views, std::vector<std::shared_ptr<void>>& owners, std::vector<std::shared_ptr<Images::Surface>>& targetRecords, std::shared_ptr<Images::DepthRecord>& depthRecord) {
    const auto& memo = recordTargetMemo;
    if (recorder.Id() != memo.recorder || !recorder.RenderPassOpen() || recorder.RenderPassGeneration() != memo.generation) return refusesTargetMemo(1);
    if (frameCapture().ops != 0u || dumpsRecords()) return refusesTargetMemo(2);
    if (metadataClears != nullptr && metadataClears->AnyPending()) {
        for (const auto& record : memo.targetRecords) {
            if (record != nullptr && metadataClears->Pending(record->key.address, record->key.bytes)) return refusesTargetMemo(3);
        }
    }
    auto* table = Resolve::Surfaces();
    if (table == nullptr || table->Retirements() != memo.surfaceRetirements) return refusesTargetMemo(4);
    if (state.colors.size() != memo.colors.size() || !std::equal(state.colors.begin(), state.colors.end(), memo.colors.begin())) return refusesTargetMemo(5);
    if (state.depth.has_value() != memo.depth.has_value()) return refusesTargetMemo(6);
    if (state.depth && (!(*state.depth == *memo.depth) || state.depthWrite != memo.depthWrite || state.stencilTest != memo.stencilTest || writesStencil(state) != memo.stencilWritten || memo.depthRecord == nullptr || Images::Depths().Generation() != memo.depthGeneration || memo.depthRecord->HasPendingUpdates())) return refusesTargetMemo(6);
    for (const auto& record : memo.targetRecords) {
        if (record == nullptr || record->retired || record->device == nullptr) return refusesTargetMemo(7);
    }
    views = memo.views;
    targetRecords = memo.targetRecords;
    owners.clear();
    owners.reserve(targetRecords.size());
    for (const auto& record : targetRecords) owners.push_back(record->device);
    if (state.depth) {
        depthRecord = memo.depthRecord;
        depthRecord->MarkDrawn();
        views.push_back(memo.depthView);
    } else {
        depthRecord.reset();
    }
    return true;
}

inline void DrawRecorder::rememberRecordTargets(const Graphics::Recorder& recorder, const Graphics::State& state, std::span<const VkImageView> views, const std::vector<std::shared_ptr<Images::Surface>>& targetRecords, const std::shared_ptr<Images::DepthRecord>& depthRecord) {
    auto* table = Resolve::Surfaces();
    if (table == nullptr || !recorder.RenderPassOpen() || views.size() != targetRecords.size() + (state.depth ? 1u : 0u)) return;
    auto& memo = recordTargetMemo;
    ++recordTargetMemoEpoch;
    memo.valid = true;
    memo.recorder = recorder.Id();
    memo.generation = recorder.RenderPassGeneration();
    memo.surfaceRetirements = table->Retirements();
    memo.depthGeneration = Images::Depths().Generation();
    memo.colors.assign(state.colors.begin(), state.colors.end());
    memo.targetRecords = targetRecords;
    memo.views.assign(views.begin(), views.begin() + static_cast<std::ptrdiff_t>(targetRecords.size()));
    memo.depth = state.depth;
    memo.depthWrite = state.depthWrite;
    memo.stencilTest = state.stencilTest;
    memo.stencilWritten = state.depth ? writesStencil(state) : false;
    memo.depthRecord = depthRecord;
    memo.depthView = state.depth ? views.back() : VK_NULL_HANDLE;
    if (frameCapture().ops == 0u && !dumpsRecords()) {
        const auto fp = crossPassTargetFingerprint(state);
        const auto frame = ResidencyService::Get().Frame();
        bool hasMeta = false;
        for (const auto& color : state.colors) {
            if (color.dccAddress != 0u || (color.cmaskAddress != 0u && color.cmaskFastClear)) {
                hasMeta = true;
                break;
            }
        }
        CrossPassTargetMemo* slot = nullptr;
        const auto held = targetsUnder(fp);
        for (auto& entry : held) {
            if (entry.valid && entry.fingerprint == fp && entry.colors.size() == state.colors.size() && entry.depth.has_value() == state.depth.has_value() && std::equal(state.colors.begin(), state.colors.end(), entry.colors.begin()) && (!state.depth || *state.depth == *entry.depth)) {
                slot = &entry;
                break;
            }
        }
        const VkImageView depthView = state.depth ? views.back() : VK_NULL_HANDLE;
        const auto colorViewCount = targetRecords.size();
        const bool sameBacking = slot != nullptr && slot->targetRecords == targetRecords && slot->views.size() == colorViewCount && std::equal(slot->views.begin(), slot->views.end(), views.begin()) && slot->depthRecord == depthRecord && slot->depthView == depthView;
        if (slot == nullptr) {
            const auto free = std::ranges::find_if(held, [](const auto& entry) { return !entry.valid; });
            slot = free != held.end() ? &*free : &held[crossPassTargetNext++ % held.size()];
        }
        slot->valid = true;
        slot->hasMetadata = hasMeta;
        slot->fingerprint = fp;
        slot->surfaceRetirements = memo.surfaceRetirements;
        slot->depthGeneration = memo.depthGeneration;
        slot->frame = frame;
        if (!sameBacking) {
            slot->colors.assign(state.colors.begin(), state.colors.end());
            slot->targetRecords = targetRecords;
            slot->views.assign(views.begin(), views.begin() + static_cast<std::ptrdiff_t>(colorViewCount));
            slot->depth = state.depth;
            slot->depthRecord = depthRecord;
            slot->depthView = depthView;
        }
    }
}

inline std::span<CrossPassTargetMemo> DrawRecorder::targetsUnder(std::uint64_t fingerprint) {
    return std::span(crossPassTargets).subspan(static_cast<std::size_t>((fingerprint * 0x9e3779b97f4a7c15ull) >> 58u) * TargetWays, TargetWays);
}

inline void DrawRecorder::dropRetiredTargets() {
    for (auto& entry : crossPassTargets) {
        if (!entry.valid) continue;
        const bool gone = (entry.depthRecord != nullptr && entry.depthRecord->Retired()) || std::ranges::any_of(entry.targetRecords, [](const auto& record) { return record == nullptr || record->retired || !record->seeded; });
        if (gone) entry = {};
    }
}

inline bool DrawRecorder::promotedAlready(std::span<const Graphics::ColorTarget> colors, std::uint64_t creations, std::uint64_t clears) const {
    if (colors.size() != colorPromoteCount || creations != colorPromoteCreations || clears != colorPromoteMetaGen) return false;
    return std::equal(colors.begin(), colors.end(), colorPromoteKeys.begin(), [](const auto& color, const auto& known) { return known.address == color.address && known.bytes == color.bytes && known.format == color.format; });
}

inline bool DrawRecorder::targetsSettled(const Graphics::State& state) const {
    const auto* const table = Resolve::Surfaces();
    if (state.colors.empty() || metadataClears == nullptr || !metadataClears->AnyPending()) return true;
    if (table == nullptr || !promotedAlready(state.colors, table->Creations(), metadataClears->PendingGeneration())) return false;
    return std::ranges::none_of(recordTargetMemo.targetRecords, [&](const auto& record) { return record != nullptr && metadataClears->Pending(record->key.address, record->key.bytes); });
}

inline void DrawRecorder::promoteTargets(const Context& context, const Resolve::ResolvedDraw& draw) {
    auto* const surfaceTable = Resolve::Surfaces();
    if (draw.state == nullptr || draw.state->colors.empty() || surfaceTable == nullptr) return;
    const bool anyMetaPending = metadataClears != nullptr && metadataClears->AnyPending();
    const auto metaGen = metadataClears != nullptr ? metadataClears->PendingGeneration() : std::uint64_t{0};
    bool anyColorRead = false;
    for (const auto& color : draw.state->colors) {
        if (color.address == 0u || color.bytes == 0u) continue;
        const auto colorEnd = color.address + color.bytes;
        for (std::size_t idx = 0; idx < draw.uses.size(); ++idx) {
            if (idx >= draw.targetBegin && idx < draw.targetEnd) continue;
            const auto& use = draw.uses[idx];
            if (!use.write && use.size != 0u && use.address < colorEnd && color.address < use.address + use.size) {
                anyColorRead = true;
                break;
            }
        }
        if (anyColorRead) break;
    }
    const auto creations = surfaceTable->Creations();
    bool skipPromoteCheck = !anyMetaPending && !anyColorRead;
    if (!skipPromoteCheck && !anyColorRead && anyMetaPending) skipPromoteCheck = promotedAlready(draw.state->colors, creations, metaGen);
    if (!skipPromoteCheck) {
        for (const auto& color : draw.state->colors) {
            if (color.address == 0u || color.bytes == 0u) continue;
            const auto colorEnd = color.address + color.bytes;
            bool colorRead = false;
            for (std::size_t idx = 0; idx < draw.uses.size(); ++idx) {
                if (idx >= draw.targetBegin && idx < draw.targetEnd) continue;
                const auto& use = draw.uses[idx];
                if (!use.write && use.size != 0u && use.address < colorEnd && color.address < use.address + use.size) {
                    colorRead = true;
                    break;
                }
            }
            if (!colorRead && !anyMetaPending) continue;
            std::string unknown;
            const auto own = Images::KeyOf(targetSurfaceResource(color), unknown);
            surfaceTable->OverlappingInto(color.address, color.bytes, colorOverlapScratch);
            for (const auto& overlap : colorOverlapScratch) {
                if (overlap == nullptr || overlap->retired || overlap->device == nullptr) continue;
                auto* vulkan = dynamic_cast<Images::VulkanSurface*>(overlap->device.get());
                if (vulkan == nullptr || (vulkan->SupportsStorage() && vulkan->AllowsAllFormats())) continue;
                const bool needsFormatPromote = own.has_value() && Images::HoldsImage(overlap->key, own->surface) && !vulkan->AllowsFormat(color.format);
                const bool needsMetaPromote = anyMetaPending && metadataClears->Pending(overlap->key.address, overlap->key.bytes) && !metadataClears->CanApplyOptimal(overlap->key.address, *vulkan);
                if (colorRead || needsFormatPromote || needsMetaPromote) {
                    promoteSurfaceToStorage(context, overlap, colorRead ? 1u : needsFormatPromote ? 2u : 0u);
                    noteChainStep(context.recorder, colorRead ? "making an image over a target it reads readable" : needsFormatPromote ? "giving its target another format" : "readying an image over a target for its clear");
                }
            }
        }
        if (!anyColorRead && draw.state->colors.size() <= colorPromoteKeys.size()) {
            colorPromoteCreations = creations;
            colorPromoteMetaGen = metaGen;
            colorPromoteCount = static_cast<std::uint8_t>(draw.state->colors.size());
            for (std::size_t ci = 0; ci < draw.state->colors.size(); ++ci) {
                const auto& c = draw.state->colors[ci];
                colorPromoteKeys[ci] = {c.address, c.bytes, c.format};
            }
        }
    }
}

inline bool DrawRecorder::findTargets(const Context& context, Graphics::Recorder& recorder, const Resolve::ResolvedDraw& draw, std::vector<VkImageView>& views, std::vector<std::shared_ptr<void>>& owners, std::vector<std::shared_ptr<Images::Surface>>& targetRecords, std::shared_ptr<Images::DepthRecord>& depthRecord, std::string& reason) {
    const auto& state = *draw.state;
    const bool splitTimers = splitTimersEnabled();
    const auto phase = splitTimers ? TickClock::now() : TickClock::time_point{};
    views.clear();
    owners.clear();
    targetRecords.clear();
    depthRecord.reset();
    if (!state.colors.empty()) {
        std::vector<VkImageView> recordViews;
        for (const auto& color : state.colors) {
            if (metadataClears == nullptr) metadataClears = std::make_unique<Images::MetadataClears>(context);
            metadataClears->NoteTarget(color);
            VkImageView view = VK_NULL_HANDLE;
            auto record = targetRecord(context, color, view);
            if (StoryEnabled_nid_no_patch()) storyWrite(StoryWriter::Draw, draw, record != nullptr ? record->key.address : color.address, record != nullptr ? record->key.bytes : color.bytes, &color == state.colors.data());
            if (record == nullptr) break;
            recordViews.push_back(view);
            targetRecords.push_back(std::move(record));
        }
        if (targetRecords.size() == state.colors.size()) {
            views = std::move(recordViews);
            for (const auto& record : targetRecords) owners.push_back(record->device);
            totals.recordTargetDraws++;
        } else {
            targetRecords.clear();
        }
    }
    for (const auto& color : state.colors) {
        if (!targetRecords.empty()) break;
        if (Graphics::AttachmentProxyFormat(context, color.format) != VK_FORMAT_UNDEFINED) {
            reason = "proxied color format";
            return false;
        }
        noteRefusedImage(lastTargetRefusal.empty() ? std::string("colour target: not offered to records") : "colour target: " + lastTargetRefusal);
        reason = "colour target without a record: " + (lastTargetRefusal.empty() ? std::string("not offered to records") : lastTargetRefusal);
        return false;
    }
    if (splitTimers) totals.targetColorNanoseconds += elapsed(phase);
    const auto depthStarted = splitTimers ? TickClock::now() : TickClock::time_point{};
    if (state.depth) {
        std::string why;
        depthRecord = Images::Depths().Find(context, *state.depth, why);
        if (depthRecord == nullptr && seen.insert("depth: " + why).second) std::fprintf(stderr, "[recode-depth] first refusal: %s (0x%llx %ux%u format %d samples %u slices %u-%u)", why.c_str(), static_cast<unsigned long long>(state.depth->address), state.depth->extent.width, state.depth->extent.height, static_cast<int>(state.depth->format), state.depth->samples, state.depth->firstSlice, state.depth->lastSlice), std::fputc(10, stderr);
        if (depthRecord != nullptr) prepareDepth(context, recorder, depthRecord, *state.depth, recordingProgram);
        if (depthRecord != nullptr) maybeDumpDepth(context, recorder, depthRecord, Downgrades::ProgramHash(recordingProgram));
        if (frameCapture().ops != 0u) captureDrawDepth = depthRecord;
    }
    if (depthRecord != nullptr) {
        depthRecord->MarkDrawn();
        views.push_back(depthRecord->View());
        recorder.Keep(depthRecord);
        totals.depthRecordDraws++;
    } else if (state.depth) {
        reason = "depth target without a record";
        return false;
    }
    if (splitTimers) totals.targetDepthNanoseconds += elapsed(depthStarted);
    return true;
}

inline bool DrawRecorder::crossPassTargetsFromCache(const Context& context, Graphics::Recorder& recorder, const Graphics::State& state, std::vector<VkImageView>& views, std::vector<std::shared_ptr<void>>& owners, std::vector<std::shared_ptr<Images::Surface>>& targetRecords, std::shared_ptr<Images::DepthRecord>& depthRecord) {
    if (frameCapture().ops != 0u || dumpsRecords()) return false;
    auto* table = Resolve::Surfaces();
    if (table == nullptr) return false;
    const auto fp = crossPassTargetFingerprint(state);
    for (auto& entry : targetsUnder(fp)) {
        if (!entry.valid) continue;
        if (entry.depthRecord != nullptr && entry.depthRecord->Retired()) {
            entry = {};
            continue;
        }
        bool anyRetired = false;
        for (const auto& record : entry.targetRecords) {
            if (record == nullptr || record->retired || !record->seeded) {
                anyRetired = true;
                break;
            }
        }
        if (anyRetired) {
            entry = {};
            continue;
        }
        if (entry.fingerprint != fp || entry.colors.size() != state.colors.size() || entry.depth.has_value() != state.depth.has_value()) continue;
        if (!std::equal(state.colors.begin(), state.colors.end(), entry.colors.begin())) continue;
        if (state.depth && (!(*state.depth == *entry.depth) || entry.depthRecord == nullptr)) continue;
        if (entry.hasMetadata) {
            if (metadataClears == nullptr) metadataClears = std::make_unique<Images::MetadataClears>(context);
            for (const auto& color : state.colors) metadataClears->NoteTarget(color);
        }
        const auto frame = ResidencyService::Get().Frame();
        for (std::size_t idx = 0; idx < entry.targetRecords.size(); ++idx) {
            auto record = entry.targetRecords[idx];
            if (record == nullptr || record->retired || record->device == nullptr) {
                entry = {};
                return false;
            }
            if (entry.frame != frame) table->Touch(*record);
            if (!record->gpuNewer && !record->mirrorStale && table->RefreshIfChanged(record)) {
                totals.recordsRefreshed++;
                drainSurfaces(context, recorder);
            } else {
                takeTargetWrites(context, recorder, *table, record);
            }
            const auto genBefore = record->generation;
            if (metadataClears != nullptr && metadataClears->AnyPending()) applyMetadataClear(context, record, recordingProgram, Images::MetadataAccess::Target);
            if (record->retired || record->generation != genBefore || !entry.valid) {
                entry = {};
                return false;
            }
        }
        entry.frame = frame;
        views = entry.views;
        targetRecords = entry.targetRecords;
        owners.clear();
        owners.reserve(targetRecords.size());
        for (const auto& r : targetRecords) owners.push_back(r->device);
        if (!targetRecords.empty()) totals.recordTargetDraws++;
        if (state.depth) {
            depthRecord = entry.depthRecord;
            prepareDepth(context, recorder, depthRecord, *state.depth, recordingProgram);
            maybeDumpDepth(context, recorder, depthRecord, Downgrades::ProgramHash(recordingProgram));
            depthRecord->MarkDrawn();
            views.push_back(entry.depthView);
            recorder.Keep(depthRecord);
            totals.depthRecordDraws++;
        } else {
            depthRecord.reset();
        }
        return true;
    }
    return false;
}

}

}
