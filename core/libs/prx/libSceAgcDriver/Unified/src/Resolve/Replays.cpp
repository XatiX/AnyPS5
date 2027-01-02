#include "prx/libSceAgcDriver/Unified/src/Resolve/Resolver.hpp"

namespace AgcDriver::Unified::Resolve {

namespace {

inline Resolver::PlanAttempt Resolver::attemptReplay(const Operation& operation, const ResolveInput& state, bool dispatch, bool repeated, const Pm4::DrawParameters* packs) {
    PlanAttempt attempt;
    const auto started = std::chrono::steady_clock::now();
    const auto frame = Plans::Frame();
    const auto patch = state.Patch();
    auto miss = Plans::Miss::NoPlan;
    std::shared_ptr<const Plans::Plan> used;
    if (const auto gate = Plans::Gate(operation, patch.size()); gate != Plans::Miss::None) {
        miss = gate;
    } else {
        const auto found = Plans::Lookup(operation.structure.key, frame);
        if (found.Refusal() != nullptr) {
            miss = Plans::Miss::Unplanned;
        } else {
            attempt.learn = true;
            if (found.held != nullptr && memo != nullptr) {
                struct SharedInputs {
                    Plans::DrawInputs inputs;
                    ReadLists::WordMemo words;
                    Plans::Candidates candidates;
                };
                static FastTls<SharedInputs> sharedInputs;
                auto& shared = sharedInputs.Get();
                shared.inputs.Begin(&operation.draw);
                shared.words.Begin();
                ReadLists::GuestPageCache cache;
                cache.memo = &shared.words;
                Plans::Live live;
                live.inputs = &shared.inputs;
                live.operation = &operation;
                live.patch = patch;
                live.shader = dispatch || Plans::ReadsRegisters(found) ? &state.Shader() : nullptr;
                live.registry = state.CurrentSubmission()->shaders.get();
                live.lookup = &Resolver::lookupProgram;
                live.bufferUses = &Resolver::bufferUses;
                live.imageSpan = &Resolver::decodedSpanCached;
                live.pickedTable = &Resolver::pickedTable;
                live.tables = this;
                live.reader = ReadLists::GuestReader(&cache);
                live.cache = &cache;
                live.allocationsGeneration = GuestAllocations::GuestAllocationsGeneration_nid_postfix();
                live.storageWrittenVersion = storageWrittenVersion.load(std::memory_order_relaxed);
                live.now = memo->Now();
                Plans::Select(found, live, shared.candidates);
                const auto record = shared.candidates.empty() ? nullptr : TakeRecord();
                for (std::size_t index = 0; index < shared.candidates.size(); ++index) {
                    const auto& plan = *shared.candidates[index].plan;
                    auto& out = *record;
                    auto failed = Plans::Check::Count;
                    const auto result = Plans::Replay(*plan, live, out, failed);
                    if (result == Plans::Miss::None) {
                        if (dispatch && !operation.dispatch.indirect && live.shader != nullptr) {
                            out.hasOverwriteDispatch = true;
                            out.overwriteDispatch.groups = {operation.dispatch.groupsX, operation.dispatch.groupsY, operation.dispatch.groupsZ};
                            out.overwriteDispatch.partialThreads = plan->partialThreads;
                            out.overwriteDispatch.userCount = 16u;
                            const auto present = live.shader->PresentIn(0x240u, 16u);
                            const auto* const words = present != 0u ? live.shader->ValuesAt(0x240u) : nullptr;
                            for (std::uint32_t i = 0; i < 16u; ++i) out.overwriteDispatch.userData[i] = ((present >> i) & 1u) != 0u ? words[i] : 0u;
                        }
                        if (RecordPlans::Enabled()) {
                            out.lanePlan = plan;
                            out.sleepersAsked = &plan->sleepersAsked;
                        }
                        if (!dispatch || DrawPacks::TakesDispatch(out)) DrawChain::CollectReadPages(out);
                        if (packs != nullptr) attempt.packed = DrawPacks::Add(out, *packs);
                        else if (dispatch) attempt.packed = DrawPacks::AddDispatch(out);
                        if (Touches::Enabled()) {
                            if (attempt.packed) DrawPacks::CollectTouches(attempt.packed, out);
                            else Touches::Collect(out);
                        }
                        attempt.resolved = record;
                        used = plan;
                        miss = Plans::Miss::None;
                        break;
                    }
                    if (index == 0u) miss = result;
                }
            }
        }
    }
    if (attempt.resolved != nullptr) {
        attempt.learn = false;
        Plans::Touch(*used, frame);
        if (Downgrades::Active()) {
            for (const auto& stage : used->stages) {
                if (stage.learn.samplerDowngrades.empty()) continue;
                const Downgrades::ProgramScope programScope(stage.program.codeAddress);
                for (const auto& [code, message] : stage.learn.samplerDowngrades) Downgrades::NoteCurrent(Downgrades::Kind::SamplerMode, code, message);
            }
        }
    } else if (miss == Plans::Miss::GpuOwned) {
        attempt.learn = false;
    }
    if (attempt.learn && state.job == nullptr) attempt.patch.assign(patch.begin(), patch.end());
    if (repeated && miss == Plans::Miss::None) return attempt;
    StageCosts::Note(StageCosts::Stage::Replay, elapsed(started), miss == Plans::Miss::None ? 1u : 0u);
    return attempt;
}

inline void Resolver::takeAttempt(BuiltDrawJob& job, PlanAttempt attempt) {
    job.learn = attempt.learn;
    if (!attempt.patch.empty()) job.patch = std::move(attempt.patch);
}

inline void Resolver::finishReplayed(const Operation& operation, const ResolvedDraw& draw, bool dispatch) {
    if (!dispatch) noteTargetWrites(std::span<const GuestUse>(draw.uses).subspan(draw.targetBegin, draw.targetEnd - draw.targetBegin));
    if (draw.writtenMoved) noteTargetWrites(std::span<const GuestUse>(draw.uses).subspan(draw.imageBegin));
    noteWriters(operation, &draw);
    if (!dispatch) {
        if (draw.aheadPipeline.Get() != nullptr) return;
        const auto* bound = context.get();
        if (bound == nullptr || attachedDevice.load(std::memory_order_acquire) == nullptr) return;
        static_cast<void>(Record::RecordDrawPipelinePending(*bound, draw, false));
        return;
    }
    const auto device = attachedShared.load(std::memory_order_acquire);
    const auto* bound = context.get();
    if (device == nullptr || bound == nullptr) return;
    Record::PrebuildDispatch(*bound, *device, draw);
}

inline void Resolver::pushReplayed(const Operation& operation, const ResolveInput& state, std::shared_ptr<const ResolvedDraw> resolved, bool dispatch, std::shared_ptr<EarlyDispatch> early, DrawPacks::Reference packed) {
    const auto queue = operation.queue;
    auto item = loopItem(operation, resolved, state);
    item->early = std::move(early);
    item->pack = std::move(packed.pack);
    item->packDraw = packed.index;
    if (queue < FastQueueCounts && inFlightQueueCounts[queue].load(std::memory_order_acquire) == 0u) {
        finishReplayed(operation, *resolved, dispatch);
        Loop::QueueFor(queue).Push(std::move(item));
        notePushed(operation);
        return;
    }
    struct Pending {
        Resolver* resolver;
        std::uint32_t queue;
    } pending{this, queue};
    const auto builds = [](void* raw) {
        auto& self = *static_cast<Pending*>(raw);
        if (self.queue < FastQueueCounts) return self.resolver->pendingQueueCounts[self.queue].load(std::memory_order_acquire) != 0u;
        std::lock_guard pendingLock(self.resolver->pendingMutex);
        const auto found = self.resolver->pendingBuilds.find(self.queue);
        return found != self.resolver->pendingBuilds.end() && !found->second.empty();
    };
    Plans::PushInOrder(commitMutexFor(queue), +builds, &pending, [&] {
        auto job = newJob(queue);
        job->passthrough = true;
        job->replayed = true;
        job->dispatch = dispatch;
        job->held = std::move(item);
        job->done.store(true, std::memory_order_release);
        {
            std::lock_guard pendingLock(pendingMutex);
            pushPendingLocked(queue, std::move(job));
        }
        askCommit(queue);
    }, [&] {
        finishReplayed(operation, *resolved, dispatch);
        Loop::QueueFor(queue).Push(std::move(item));
        notePushed(operation);
    });
}

inline void Resolver::learnPlan(BuiltDrawJob& job, const ResolvedDraw& draw) {
    const auto frame = Plans::Frame();
    const auto key = job.Op().structure.key;
    const auto refuse = [&](const char* reason) {
        auto marker = std::make_shared<Plans::Plan>();
        marker->key = key;
        marker->dispatch = job.dispatch;
        marker->refusal = reason;
        marker->until = frame + Plans::RefusalFrames;
        marker->bytes = sizeof(Plans::Plan);
        Plans::Store(std::move(marker), frame);
    };
    if (!draw.complete) return refuse("incomplete");
    if (job.learned.size() != draw.stages.size() || draw.stages.empty()) return refuse("stages not learned");
    if (job.patch.size() != job.Op().structure.patchCount) return refuse("patch truncated");
    auto plan = std::make_shared<Plans::Plan>();
    plan->key = key;
    plan->dispatch = job.dispatch;
    plan->patchCount = static_cast<std::uint32_t>(job.patch.size());
    Plans::LearnPatch(*plan, job.patch);
    std::vector<Plans::StageSource> sources;
    if (job.dispatch) {
        if (draw.stages.size() != 1u || job.Programs().computeSnapshot == nullptr || !job.Programs().compute.has_value()) return refuse("dispatch without its program");
        plan->compute = job.Programs().compute;
        auto applied = *job.Programs().compute;
        ApplyPartialThreads(applied, job.Op().dispatch, job.Shader());
        plan->partialThreads = applied.partialThreads;
        Plans::StageSource source;
        source.snapshot = job.Programs().computeSnapshot;
        source.address = draw.stages.front().program.codeAddress;
        source.type = 0u;
        source.resourceRegister = 0x213u;
        source.userDataBase = 0x240u;
        source.compute = true;
        sources.push_back(std::move(source));
    } else {
        const auto& decode = job.Programs().decode;
        const auto& stages = decode.state.stages;
        if (stages.tessellationGeometry) return refuse("tessellation with geometry");
        if (decode.programs.size() != draw.stages.size()) return refuse("program count");
        for (const auto& program : decode.programs) {
            if (program.snapshot == nullptr) return refuse("program without a snapshot");
            if (program.merged && !stages.tessellation && !stages.mesh) return refuse("merged program");
            if (program.tailContinuation != nullptr) return refuse("user data tail continuation");
            const auto stage = program.binary.stage;
            const bool tessellates = stages.tessellation && (stage == ShaderRecompiler::ShaderStage::Local || stage == ShaderRecompiler::ShaderStage::TessellationControl || stage == ShaderRecompiler::ShaderStage::TessellationEvaluation);
            const bool meshes = stages.mesh && stage == ShaderRecompiler::ShaderStage::Mesh;
            if (!tessellates && !meshes && stage != ShaderRecompiler::ShaderStage::Vertex && stage != ShaderRecompiler::ShaderStage::Fragment) return refuse("stage kind");
            Plans::StageSource source;
            source.snapshot = program.snapshot;
            source.address = program.binary.codeAddress;
            source.type = tessellates || meshes ? program.snapshot->type : stage == ShaderRecompiler::ShaderStage::Fragment ? 1u : 2u;
            source.resourceRegister = program.resourceRegister;
            source.userDataBase = program.userDataBase;
            source.hiddenUserWords = 8u - std::min(program.firstUserSgpr, 8u);
            source.nullPixel = program.nullPixel;
            source.mergedPointer = program.merged ? program.mergedPointer : 0u;
            source.mergedPointerRequired = program.merged && program.mergedPointerRequired;
            source.readsIndices = meshes;
            source.decodesVertex = stage != ShaderRecompiler::ShaderStage::Fragment;
            if (job.submission == nullptr || job.submission->shaders == nullptr || lookupProgram(job.submission->shaders.get(), source.address, source.type) != program.snapshot) return refuse("program snapshot not stable");
            if (!program.nullPixel) Plans::LearnUserWords(source, job.patch, static_cast<std::uint32_t>(program.userData.size()) - (program.merged ? program.hiddenUserWords : 0u));
            sources.push_back(std::move(source));
        }
        if (draw.state == nullptr) return refuse("no state");
        plan->targetUses.assign(draw.uses.begin() + static_cast<std::ptrdiff_t>(draw.targetBegin), draw.uses.begin() + static_cast<std::ptrdiff_t>(draw.targetEnd));
        plan->state = draw.state;
        plan->instancePatches = Plans::InstancePatches(*draw.state, job.Op().draw);
        Plans::OverlapPattern(draw, plan->overlaps);
    }
    for (std::size_t index = 0; index < draw.stages.size(); ++index) {
        const auto& resolved = draw.stages[index];
        const auto& learned = job.learned[index];
        if (!learned.plannable) return refuse(learned.refusal != nullptr ? learned.refusal : "stage not plannable");
        if (resolved.program.readList == nullptr) return refuse("stage without a read list");
        const bool servedTable = resolved.tableMap != nullptr && resolved.tableMap == servedTableMap();
        const bool picksEntries = !resolved.program.readList->picked.empty();
        if (resolved.tableMap != nullptr && !servedTable && !picksEntries) return refuse("image tables");
        if (picksEntries && (resolved.tableMap == nullptr || std::ranges::any_of(learned.tableUses, &Heap::ImageUse::write))) return refuse("written table entries");
        if (!resolved.program.targetMerges.empty()) return refuse("target merges");
        if (resolved.program.capture == nullptr || resolved.program.variant == nullptr || resolved.program.result == nullptr) return refuse("stage without its program");
        if (resolved.program.stage != (job.dispatch ? ShaderRecompiler::ShaderStage::Compute : job.Programs().decode.programs[index].binary.stage) || resolved.program.codeAddress != sources[index].address) return refuse("stage order");
        std::optional<Plans::ImagePlaces> places;
        if (learned.owners.empty() && !resolved.deferredImages.empty()) places = Plans::PlaceImages(resolved.deferredImages, learned.imageUses, resolved.program.capture->snapshot.images.size(), surfaces != nullptr);
        const bool allDirectImagesDeferred = places.has_value();
        if (!places) places.emplace();
        plan->stages.push_back({std::move(sources[index]), resolved.program, resolved.slots, resolved.deferredImages, learned, servedTable ? resolved.tableMap : nullptr, allDirectImagesDeferred, std::move(places->images), std::move(places->uses)});
        if (picksEntries) plan->stages.back().learn.tableUses.clear();
    }
    plan->layout = draw.layout;
    Plans::Choose(*plan);
    plan->bytes = Plans::EstimateBytes(*plan);
    Plans::Store(std::move(plan), frame);
}

inline bool Resolver::deferBehindBuilds(const Operation& operation, const ResolveInput& state) {
    if (operation.queue < FastQueueCounts) {
        if (inFlightQueueCounts[operation.queue].load(std::memory_order_acquire) == 0u) return false;
    } else {
        std::lock_guard pendingLock(pendingMutex);
        auto found = pendingBuilds.find(operation.queue);
        if (found == pendingBuilds.end() || found->second.empty()) return false;
    }
    auto job = newJob(operation.queue);
    job->passthrough = true;
    job->done.store(true, std::memory_order_release);
    job->held = loopItem(operation, nullptr, state);
    {
        std::lock_guard pendingLock(pendingMutex);
        pushPendingLocked(operation.queue, std::move(job));
    }
    askCommit(operation.queue);
    return true;
}

}

}
