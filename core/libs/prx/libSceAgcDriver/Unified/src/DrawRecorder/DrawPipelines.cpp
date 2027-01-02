#include "prx/libSceAgcDriver/Unified/src/DrawRecorder/Recorder.hpp"

namespace AgcDriver::Unified::Record {

namespace {

void reportLongDrawBuild(const DrawPipelineJob& job, std::uint64_t nanoseconds) {
    std::string modules;
    for (const auto& result : job.results) {
        char text[48];
        std::snprintf(text, sizeof(text), " %016llx (%zu bytes)", static_cast<unsigned long long>(result->spirv.ContentHash().low), result->spirv.Words().size_bytes());
        modules += text;
    }
    std::fprintf(stderr, "[recode-build] draw %016llx modules%s %.0f ms\n", static_cast<unsigned long long>(job.hash), modules.c_str(), static_cast<double>(nanoseconds) / 1e6);
}

void runDrawPipelineBuilds() {
    AgcDriver::DriverDetail::NameDriverThread("rc draw builds");
    CpuCacheProfile::PinPipelineBuilder("rc draw builds");
    auto& builds = drawPipelineBuilds();
    constexpr std::uint64_t DrawSaveThresholdNanoseconds = 500'000'000u;
    constexpr std::uint64_t ColdDrawBuildFloorNanoseconds = 5'000'000u;
    constexpr std::uint64_t LongDrawBuildNanoseconds = 1'000'000'000u;
    for (;;) {
        std::unique_ptr<DrawPipelineJob> job;
        {
            std::unique_lock lock(builds.mutex);
            builds.wake.wait(lock, [&] { return !builds.queue.empty(); });
            job = std::move(builds.queue.front());
            builds.queue.pop_front();
            builds.activeWorkers++;
        }
        const auto started = TickClock::now();
        try {
            std::deque<BuildNote> notes;
            for (const auto& result : job->results) notes.emplace_back(result->spirv.ContentHash().low, false);
            const Graphics::PipelineSetLayouts layouts{job->main, job->fragment, job->split, job->mainKey, job->fragmentKey, job->heap};
            static_cast<void>(Graphics::CachedPipeline(job->context, *job->state, job->vertexInput, layouts, job->shaders, VK_IMAGE_LAYOUT_GENERAL));
        } catch (const std::exception&) {
        }
        const auto built = elapsed(started);
        StoryPipelineCompiled_nid_no_patch(static_cast<double>(built) / 1e6);
        if (built >= LongDrawBuildNanoseconds) reportLongDrawBuild(*job, built);
        VulkanDevice* saveOwner = nullptr;
        {
            std::unique_lock lock(builds.mutex);
            builds.pending.erase(job->hash);
            builds.built.insert(job->hash);
            if (built >= ColdDrawBuildFloorNanoseconds) builds.unsavedNanoseconds += built;
            const bool thresholdMet = builds.unsavedNanoseconds >= DrawSaveThresholdNanoseconds;
            const bool burstDone = builds.queue.empty() && builds.activeWorkers == 1u && builds.unsavedNanoseconds != 0u;
            if ((thresholdMet || burstDone) && job->owner != nullptr) {
                builds.unsavedNanoseconds = 0;
                saveOwner = job->owner;
            }
        }
        if (saveOwner != nullptr) saveOwner->RequestPipelineCacheSave();
        {
            std::unique_lock lock(builds.mutex);
            builds.activeWorkers--;
            if (builds.activeWorkers == 0u) builds.drain.notify_all();
        }
        if (Waits::Enabled()) Loop::Wake();
    }
}

bool queueDrawPipelineBuild(const Graphics::Context& context, const std::atomic<VkDevice>& attachedDevice, const std::atomic<bool>& detaching, VulkanDevice* owner, const Resolve::ResolvedDraw& draw, const Graphics::VertexInputLayout& vertexInput, const Graphics::PipelineSetLayouts& sets, std::span<const Graphics::CompiledShader> shaders, bool prioritize = false) {
    static FastTls<std::vector<std::byte>> keyTls;
    auto& key = keyTls.Get();
    Graphics::BuildPipelineStoreKey(key, context, *draw.state, vertexInput, sets, shaders, VK_IMAGE_LAYOUT_GENERAL);
    if (key.empty()) return false;
    std::uint64_t hash = 0xcbf29ce484222325ull;
    std::size_t at = 0;
    for (; at + 8u <= key.size(); at += 8u) {
        std::uint64_t word = 0;
        std::memcpy(&word, key.data() + at, sizeof(word));
        hash ^= word;
        hash *= 0x100000001b3ull;
    }
    for (; at < key.size(); ++at) {
        hash ^= static_cast<std::uint8_t>(key[at]);
        hash *= 0x100000001b3ull;
    }
    auto& builds = drawPipelineBuilds();
    std::lock_guard lock(builds.mutex);
    const auto attached = attachedDevice.load(std::memory_order_acquire);
    if (detaching.load(std::memory_order_acquire) || (attached != VK_NULL_HANDLE && attached != context.device)) return false;
    if (builds.built.contains(hash)) return false;
    if (builds.pending.contains(hash)) {
        if (prioritize) {
            for (auto it = builds.queue.begin(); it != builds.queue.end(); ++it) {
                if ((*it)->hash == hash) {
                    if (it != builds.queue.begin()) {
                        auto moved = std::move(*it);
                        builds.queue.erase(it);
                        builds.queue.push_front(std::move(moved));
                    }
                    break;
                }
            }
        }
        return true;
    }
    auto job = std::make_unique<DrawPipelineJob>();
    job->hash = hash;
    job->context = context;
    job->owner = owner;
    job->state = draw.state;
    job->vertexInput = vertexInput;
    job->main = sets.main;
    job->fragment = sets.fragment;
    job->heap = sets.heap;
    job->split = sets.split;
    job->mainKey.assign(sets.mainKey.begin(), sets.mainKey.end());
    job->fragmentKey.assign(sets.fragmentKey.begin(), sets.fragmentKey.end());
    for (std::size_t index = 0; index < draw.stages.size() && index < shaders.size(); ++index) {
        job->results.push_back(draw.stages[index].program.result);
        auto shader = shaders[index];
        shader.program = job->results.back().get();
        job->shaders.push_back(shader);
    }
    builds.pending.insert(hash);
    if (prioritize) {
        builds.queue.push_front(std::move(job));
    } else {
        builds.queue.push_back(std::move(job));
    }
    if (!builds.started) {
        builds.started = true;
        const auto workers = std::clamp(std::thread::hardware_concurrency() / 2u, 2u, 8u);
        for (unsigned worker = 0; worker < workers; ++worker) std::thread(runDrawPipelineBuilds).detach();
    }
    builds.wake.notify_one();
    return true;
}

inline bool DrawRecorder::DrawPipelinePending(const Context& context, const Resolve::ResolvedDraw& draw, bool prioritize) {
    const auto* heap = Resolve::HeapDevice();
    if (heap == nullptr) return false;
    if (draw.lanePlan != nullptr) {
        struct PlanBuiltEntry {
            VkDevice device = VK_NULL_HANDLE;
            VkDescriptorSetLayout heap = VK_NULL_HANDLE;
            const void* raw = nullptr;
            std::weak_ptr<const void> plan;
            std::uint64_t detachments = 0;
        };
        const auto detachments = RecordAhead::Detachments().load(std::memory_order_acquire);
        static FastTls<std::array<PlanBuiltEntry, 2048>> builtCacheTls;
        auto& builtCache = builtCacheTls.Get();
        const auto* raw = draw.lanePlan.get();
        const auto slot = static_cast<std::size_t>((reinterpret_cast<std::uintptr_t>(raw) >> 6u) ^ (reinterpret_cast<std::uintptr_t>(raw) >> 17u)) & (builtCache.size() - 1u);
        const auto& entry = builtCache[slot];
        if (entry.device == context.device && entry.heap == heap->Layout() && entry.raw == raw && entry.detachments == detachments && !entry.plan.expired() && !entry.plan.owner_before(draw.lanePlan) && !draw.lanePlan.owner_before(entry.plan)) return false;
        const bool pending = drawPipeline(context, draw, true, prioritize);
        if (!pending) builtCache[slot] = {context.device, heap->Layout(), raw, draw.lanePlan, detachments};
        return pending;
    }
    if (draw.state != nullptr && !draw.stages.empty() && draw.stages.size() <= 4u) {
        struct DrawBuiltEntry {
            VkDevice device = VK_NULL_HANDLE;
            VkDescriptorSetLayout heap = VK_NULL_HANDLE;
            const Graphics::State* stateRaw = nullptr;
            std::weak_ptr<const Graphics::State> state;
            std::uint32_t stageCount = 0;
            bool split = false;
            std::array<const ShaderRecompiler::RecompileResult*, 4> resultRaws{};
            std::array<std::weak_ptr<const ShaderRecompiler::RecompileResult>, 4> results{};
            std::array<std::uint32_t, 4> stages{};
            std::array<std::uint32_t, 4> pushOffsets{};
            std::uint64_t vertexHash = 0;
            std::uint64_t layoutHash = 0;
            std::uint64_t detachments = 0;
        };
        const auto detachments = RecordAhead::Detachments().load(std::memory_order_acquire);
        static FastTls<std::array<DrawBuiltEntry, 2048>> drawBuiltCacheTls;
        auto& drawBuiltCache = drawBuiltCacheTls.Get();
        bool valid = true;
        std::uint64_t hash = static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(draw.state.get())) ^ (static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(heap->Layout())) << 7u);
        for (const auto& stage : draw.stages) {
            if (stage.program.result == nullptr) {
                valid = false;
                break;
            }
            hash = (hash ^ static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(stage.program.result.get())) ^ (static_cast<std::uint64_t>(stage.program.pushOffset) << 3u) ^ static_cast<std::uint64_t>(stage.program.stage)) * 0x100000001b3ull;
        }
        if (valid) {
            std::uint64_t vHash = 0xcbf29ce484222325ull;
            for (const auto& attr : draw.stages.front().program.vertexAttributes) {
                const bool zero = Graphics::VertexFetchUsesZeroBuffer(attr);
                const bool nullDesc = Graphics::NullVertexDescriptor(attr);
                vHash = (vHash ^ attr.location ^ (static_cast<std::uint64_t>(attr.fetchIndex) << 8u) ^ (static_cast<std::uint64_t>(attr.components) << 16u) ^ (static_cast<std::uint64_t>(attr.formatComponents) << 24u) ^ (zero ? (1ull << 32u) : 0ull) ^ (nullDesc ? (1ull << 33u) : 0ull)) * 0x100000001b3ull;
                vHash = (vHash ^ (static_cast<std::uint64_t>(attr.resource.fields[1] & 0xffff0000u) << 32u) ^ attr.resource.fields[3]) * 0x100000001b3ull;
            }
            std::uint64_t lHash = draw.layout.split ? 1ull : 0ull;
            for (const auto word : draw.layout.keys[0]) lHash = (lHash ^ word) * 0x100000001b3ull;
            for (const auto word : draw.layout.keys[1]) lHash = (lHash ^ word) * 0x100000001b3ull;
            hash ^= vHash ^ (lHash * 0x9e3779b97f4a7c15ull);
            const auto slot = static_cast<std::size_t>(hash ^ (hash >> 17u)) & (drawBuiltCache.size() - 1u);
            const auto& entry = drawBuiltCache[slot];
            if (entry.device == context.device && entry.heap == heap->Layout() && entry.detachments == detachments && entry.stateRaw == draw.state.get() && entry.stageCount == draw.stages.size() && entry.split == draw.layout.split && entry.vertexHash == vHash && entry.layoutHash == lHash && !entry.state.expired() && !entry.state.owner_before(draw.state) && !draw.state.owner_before(entry.state)) {
                bool stagesMatch = true;
                for (std::size_t i = 0; i < draw.stages.size(); ++i) {
                    const auto& st = draw.stages[i].program;
                    if (entry.resultRaws[i] != st.result.get() || entry.stages[i] != static_cast<std::uint32_t>(st.stage) || entry.pushOffsets[i] != st.pushOffset || entry.results[i].expired() || entry.results[i].owner_before(st.result) || st.result.owner_before(entry.results[i])) {
                        stagesMatch = false;
                        break;
                    }
                }
                if (stagesMatch) return false;
            }
            const bool pending = drawPipeline(context, draw, true, prioritize);
            if (!pending) {
                auto& dst = drawBuiltCache[slot];
                dst.device = context.device;
                dst.heap = heap->Layout();
                dst.stateRaw = draw.state.get();
                dst.state = draw.state;
                dst.stageCount = static_cast<std::uint32_t>(draw.stages.size());
                dst.split = draw.layout.split;
                dst.vertexHash = vHash;
                dst.layoutHash = lHash;
                dst.detachments = detachments;
                for (std::size_t i = 0; i < draw.stages.size(); ++i) {
                    const auto& st = draw.stages[i].program;
                    dst.resultRaws[i] = st.result.get();
                    dst.results[i] = st.result;
                    dst.stages[i] = static_cast<std::uint32_t>(st.stage);
                    dst.pushOffsets[i] = st.pushOffset;
                }
            }
            return pending;
        }
    }
    return drawPipeline(context, draw, true, prioritize);
}

inline bool DrawRecorder::drawPipeline(const Context& context, const Resolve::ResolvedDraw& draw, bool deferred, bool prioritize) {
    const auto* heap = Resolve::HeapDevice();
    if (heap == nullptr || draw.state == nullptr || draw.stages.empty()) return false;
    std::array<Graphics::CompiledShader, 6> shadersStorage{};
    if (draw.stages.size() > shadersStorage.size()) return false;
    std::size_t shaderCount = 0;
    for (const auto& stage : draw.stages) {
        if (stage.program.result == nullptr) return false;
        shadersStorage[shaderCount++] = {stage.program.stage, stage.program.result.get(), stage.program.pushOffset};
    }
    const std::span<const Graphics::CompiledShader> shaders(shadersStorage.data(), shaderCount);
    Graphics::VertexInputLayout vertexInput;
    const auto& attributes = draw.stages.front().program.vertexAttributes;
    if (!attributes.empty()) {
        vertexInput = Graphics::BuildVertexInputLayout(context, attributes);
        for (std::size_t index = 0; index < attributes.size(); ++index) {
            if (vertexInput.attributes[index].format != Graphics::DecodeVertexFormat(attributes[index]).format) return false;
        }
    }
    Graphics::PipelineSetLayouts sets;
    sets.main = setLayout(context, draw, 0);
    sets.split = draw.layout.split;
    if (sets.split) sets.fragment = setLayout(context, draw, 1);
    const auto mainKey = layoutKeyFor(draw, 0);
    const auto fragmentKey = layoutKeyFor(draw, 1);
    sets.mainKey = mainKey;
    sets.fragmentKey = fragmentKey;
    sets.heap = heap->Layout();
    if (deferred) {
        const bool pending = queueDrawPipelineBuild(context, attachedDevice, detaching, attachedOwner.load(std::memory_order_acquire), draw, vertexInput, sets, shaders, prioritize);
        if (pending && prioritize) drawPipelinesParked.fetch_add(1, std::memory_order_relaxed);
        return pending;
    }
    static_cast<void>(Graphics::CachedPipeline(context, *draw.state, vertexInput, sets, shaders, VK_IMAGE_LAYOUT_GENERAL));
    return false;
}

inline bool DrawRecorder::FindPipelineAhead(const Context& context, const Resolve::ResolvedDraw& draw) {
    if (draw.aheadPipeline.Get() != nullptr) return true;
    std::shared_lock aheadLock(aheadShardForThread());
    return findPipeline(context, draw);
}

inline bool DrawRecorder::findPipeline(const Context& context, const Resolve::ResolvedDraw& draw) {
    if (attachedDevice.load(std::memory_order_acquire) != context.device) return false;
    const auto* heap = Resolve::HeapDevice();
    if (heap == nullptr || draw.state == nullptr || draw.stages.empty() || draw.stages.size() > 4u) return false;
    const auto* const plan = static_cast<const Resolve::Plans::Plan*>(draw.lanePlan.get());
    const auto publish = [&](std::uint64_t main, std::uint64_t fragment, std::uint64_t hash, const std::weak_ptr<void>& pipeline) {
        const auto detachments = RecordAhead::Detachments().load(std::memory_order_acquire);
        const auto deviceBits = handleBits(context.device);
        const auto heapBits = handleBits(heap->Layout());
        if (plan != nullptr && plan->pipeline.Get() == nullptr) plan->pipeline.Emplace(detachments, deviceBits, heapBits, main, fragment, hash, pipeline, std::uint64_t{0}, false);
        draw.aheadPipeline.Emplace(detachments, deviceBits, heapBits, main, fragment, hash, pipeline, DrawChain::ShapeOf(draw), DrawChain::NamesBuffers(draw));
        return true;
    };
    if (const auto* known = plan != nullptr ? plan->pipeline.Get() : nullptr; known != nullptr && known->device == handleBits(context.device) && known->heap == handleBits(heap->Layout()) && !known->pipeline.expired()) {
        return publish(known->mainLayout, known->fragmentLayout, known->hash, known->pipeline);
    }
    if (DrawPipelinePending(context, draw)) return false;
    const auto& attributes = draw.stages.front().program.vertexAttributes;
    Graphics::VertexInputLayout vertexInput;
    if (!attributes.empty()) {
        vertexInput = Graphics::BuildVertexInputLayout(context, attributes);
        for (std::size_t index = 0; index < attributes.size(); ++index) {
            if (vertexInput.attributes[index].format != Graphics::DecodeVertexFormat(attributes[index]).format) return false;
        }
    }
    static FastTls<DrawPipelineFastCache> cacheTls;
    auto& cache = cacheTls.Get();
    const auto place = DrawPipelineFastCache::PlaceOf(draw, draw.stages, vertexInput, heap->Layout());
    if (const auto* found = cache.Find(place, context, draw, draw.stages, vertexInput, heap->Layout()); found != nullptr) {
        if (!found->pipeline.expired()) return publish(handleBits(found->mainLayout), handleBits(found->fragmentLayout), found->pipelineHash, found->pipeline);
    }
    Graphics::PipelineSetLayouts sets;
    sets.split = draw.layout.split;
    sets.heap = heap->Layout();
    sets.main = setLayout(context, draw, 0);
    if (sets.split) sets.fragment = setLayout(context, draw, 1);
    const auto mainKey = layoutKeyFor(draw, 0);
    const auto fragmentKey = layoutKeyFor(draw, 1);
    sets.mainKey = mainKey;
    sets.fragmentKey = fragmentKey;
    std::vector<Graphics::CompiledShader> shaders;
    for (const auto& stage : draw.stages) shaders.push_back({stage.program.stage, stage.program.result.get(), stage.program.pushOffset});
    std::uint64_t hash = 0;
    const auto pipeline = Graphics::CachedPipeline(context, *draw.state, vertexInput, sets, shaders, VK_IMAGE_LAYOUT_GENERAL, nullptr, &hash);
    if (pipeline == nullptr || hash == 0u) return false;
    cache.Store(place, context, draw, draw.stages, vertexInput, sets, hash, pipeline);
    return publish(handleBits(sets.main), handleBits(sets.fragment), hash, pipeline);
}

inline bool DrawRecorder::DispatchPipelinePending(const Context& context, VulkanDevice& owner, const Resolve::ResolvedDraw& dispatch) {
    if (attachedDevice.load(std::memory_order_acquire) == context.device) attachedOwner.store(&owner, std::memory_order_release);
    std::unique_lock lock(mutex);
    std::string reason;
    if (excludedStages(dispatch, reason) || !dispatchPrecheck(dispatch, reason)) return false;
    const auto key = pipelineKey(context, dispatch);
    std::lock_guard pipelineLock(pipelineMutex);
    if (computePipelines.contains(key) || failedPipelines.contains(key)) return false;
    if (!queuePipeline(context, owner, dispatch, key, reason)) return false;
    const auto queued = std::ranges::find_if(pipelineJobs, [&](const PipelineJob& job) { return job.key == key; });
    if (queued != pipelineJobs.end() && queued != pipelineJobs.begin()) {
        std::rotate(pipelineJobs.begin(), queued, std::next(queued));
        jobsReady.notify_all();
    }
    totals.pipelinesParked++;
    return true;
}

inline void DrawRecorder::BeginDispatchPipelineWait() {
    std::lock_guard pipelineLock(pipelineMutex);
    ++framesWaiting;
    const std::size_t wanted = std::min<std::size_t>(BuildBudget::Threads(BuildBudget::Host()), pipelineJobs.size() + runningBuilds.builds);
    while (builders.size() < wanted) builders.emplace_back([this] { buildPipelines(); });
    jobsReady.notify_all();
}

inline void DrawRecorder::EndDispatchPipelineWait() {
    std::lock_guard pipelineLock(pipelineMutex);
    if (framesWaiting != 0u) --framesWaiting;
}

}

}
