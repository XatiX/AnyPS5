#include "prx/libSceAgcDriver/Unified/src/DrawRecorder/Recorder.hpp"

namespace AgcDriver::Unified::Record {

namespace {

constexpr std::uint64_t UnsavedBuildNanoseconds = 1'000'000'000u;

inline std::vector<std::uint64_t> DrawRecorder::pipelineKey(const Context& context, const Resolve::ResolvedDraw& dispatch) {
    const auto hash = dispatch.stages.front().program.result->spirv.ContentHash();
    std::vector<std::uint64_t> key{hash.low, hash.high};
    const auto layoutKey = layoutKeyFor(dispatch, 0, usesComputePushDescriptors(context, dispatch, 0));
    key.insert(key.end(), layoutKey.begin(), layoutKey.end());
    return key;
}

inline std::filesystem::path DrawRecorder::computeCachePath(const PipelineJob& job) {
    const auto directory = job.owner != nullptr ? job.owner->ComputePipelineCacheDirectory() : std::filesystem::path{};
    if (directory.empty()) return {};
    std::uint64_t variantHash = 14695981039346656037ULL;
    const auto mix = [&](std::uint64_t value) {
        variantHash ^= value;
        variantHash *= 1099511628211ULL;
    };
    for (const auto word : job.key) mix(word);
    mix(job.flags);
    mix(job.stageFlags);
    mix(job.subgroupSize);
    if ((job.heapSampledSlots != 0u && job.heapSampledSlots != Heap::SampledSlots) ||
        (job.heapSamplerSlots != 0u && job.heapSamplerSlots != Heap::SamplerSlots) ||
        (job.heapStorageSlots != 0u && job.heapStorageSlots != Heap::StorageSlots)) {
        mix(job.heapSampledSlots);
        mix(job.heapSamplerSlots);
        mix(job.heapStorageSlots);
    }
    for (const auto& constant : job.result->specialization) {
        mix(constant.id);
        mix(constant.value);
    }
    char fileName[64];
    const auto low = static_cast<unsigned long long>(job.result->spirv.ContentHash().low);
    if (job.merged) std::snprintf(fileName, sizeof(fileName), "%016llx-%016llx-merged%u.bin", low, static_cast<unsigned long long>(variantHash), HelperMerges::RuleRevision);
    else std::snprintf(fileName, sizeof(fileName), "%016llx-%016llx.bin", low, static_cast<unsigned long long>(variantHash));
    return directory / fileName;
}

inline bool DrawRecorder::mergedAtOnce(const PipelineJob& job) {
    if (job.spirvBytes <= HelperMerges::AtOnceBytes) return true;
    auto merged = job;
    merged.merged = true;
    std::error_code error;
    const auto bytes = std::filesystem::file_size(computeCachePath(merged), error);
    return !error && bytes != 0u;
}

inline void DrawRecorder::mergeHelpersOf(PipelineJob job, const std::shared_ptr<ComputePipeline>& target) {
    job.merged = true;
    const auto cost = job.spirvBytes;
    const auto threads = HelperMerges::Threads(job.owner->VendorId(), job.owner->DriverVersion());
    helperMerges.Push(cost, threads, [this, job = std::move(job), weak = std::weak_ptr<ComputePipeline>(target)] {
        const auto live = weak.lock();
        if (live == nullptr) return;
        const auto freeBytes = BuildBudget::Host().freeMemoryBytes;
        if (freeBytes != 0u && BuildBudget::MemoryBytes(job.spirvBytes * 2u) > freeBytes / 2u) {
            helperMergesSkipped.fetch_add(1, std::memory_order_relaxed);
            return;
        }
        try {
            live->PublishMerged(buildComputePipeline(job));
            helperMergesBuilt.fetch_add(1, std::memory_order_relaxed);
        } catch (const MergeRefused& refused) {
            noteMergeRefused(refused);
        } catch (const std::exception& error) {
            if (helperMergesSkipped.fetch_add(1, std::memory_order_relaxed) == 0u) std::fprintf(stderr, "[recode-record] first helper merge failure: %s\n", error.what());
        }
    });
}

inline void DrawRecorder::noteMergeRefused(const MergeRefused& refused) {
    constexpr std::uint64_t MostLines = 32;
    if (helperMergesRefused.fetch_add(1, std::memory_order_relaxed) < MostLines) std::fprintf(stderr, "[recode-record] helper merge refused: %s\n", refused.what());
}

inline std::string DrawRecorder::mergeFault(const PipelineJob& job, std::span<const std::byte> cache) {
    const auto finding = SpillCheck::CheckPipelineCache(cache);
    if (finding.verdict == SpillCheck::Verdict::Clean) return {};
    char text[160];
    const auto module = static_cast<unsigned long long>(job.result->spirv.ContentHash().low);
    if (finding.verdict == SpillCheck::Verdict::Unreadable) std::snprintf(text, sizeof(text), "module %016llx: its compiled code cannot be checked", module);
    else std::snprintf(text, sizeof(text), "module %016llx: instruction %u reads %s spill slot 0x%x before it is written", module, finding.instruction, finding.shared ? "shared" : "local", finding.offset);
    return text;
}

inline std::shared_ptr<ComputePipeline> DrawRecorder::buildComputePipeline(const PipelineJob& job) {
    const auto& context = job.context;
    const auto& result = *job.result;
    const BuildNote note(result.spirv.ContentHash().low, job.merged);
    auto made = std::make_shared<ComputePipeline>();
    made->device = context.device;
    made->destroyPipeline = context.Function<PFN_vkDestroyPipeline>("vkDestroyPipeline");
    made->destroyLayout = context.Function<PFN_vkDestroyPipelineLayout>("vkDestroyPipelineLayout");
    const std::array<VkDescriptorSetLayout, ShaderRecompiler::RuntimeAbi::DirectHeapSet + 1u> setLayouts{job.main, job.workgroup != VK_NULL_HANDLE ? job.workgroup : job.empty, job.empty, job.empty, job.heap};
    const VkPushConstantRange push{VK_SHADER_STAGE_COMPUTE_BIT, 0, Graphics::ComputePushConstantBytes};
    VkPipelineLayoutCreateInfo layoutInfo{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
    layoutInfo.setLayoutCount = static_cast<std::uint32_t>(setLayouts.size());
    layoutInfo.pSetLayouts = setLayouts.data();
    layoutInfo.pushConstantRangeCount = 1;
    layoutInfo.pPushConstantRanges = &push;
    Graphics::Check(context.Function<PFN_vkCreatePipelineLayout>("vkCreatePipelineLayout")(context.device, &layoutInfo, nullptr, &made->layout), "vkCreatePipelineLayout recode dispatch");
    const Graphics::PipelineSpecialization specialization(result, context.atomicLockTable);
    const auto mergedWords = job.merged ? HelperMerges::Merged(result.spirv.Words()) : std::vector<std::uint32_t>{};
    const auto leased = job.merged ? ShaderRecompiler::SharedSpirv::Lease{} : result.spirv.Words();
    const auto words = job.merged ? std::span<const std::uint32_t>(mergedWords) : std::span<const std::uint32_t>(leased);
    const auto module = Graphics::CreateShaderModule(context, words.data(), words.size_bytes(), "vkCreateShaderModule recode dispatch");
    VkComputePipelineCreateInfo info{VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
    info.flags = job.flags;
    info.stage.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    info.stage.flags = job.stageFlags;
    info.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
    info.stage.module = module;
    info.stage.pName = "main";
    info.stage.pSpecializationInfo = specialization.Info();
    VkPipelineShaderStageRequiredSubgroupSizeCreateInfoEXT subgroup{VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_REQUIRED_SUBGROUP_SIZE_CREATE_INFO_EXT};
    subgroup.requiredSubgroupSize = job.subgroupSize;
    if (job.subgroupSize != 0u) info.stage.pNext = &subgroup;
    info.layout = made->layout;
    VkPipelineCreationFeedback whole{};
    VkPipelineCreationFeedback stage{};
    VkPipelineCreationFeedbackCreateInfo feedback{VK_STRUCTURE_TYPE_PIPELINE_CREATION_FEEDBACK_CREATE_INFO};
    feedback.pPipelineCreationFeedback = &whole;
    feedback.pipelineStageCreationFeedbackCount = 1;
    feedback.pPipelineStageCreationFeedbacks = &stage;
    const bool useFeedback = context.pipelineCreationFeedback || Downgrades::Active();
    if (useFeedback) info.pNext = &feedback;
    VkResult created = VK_SUCCESS;
    std::string refused;
    const auto lockStarted = TickClock::now();
    const auto filePath = computeCachePath(job);
    if (!filePath.empty()) {
        std::vector<std::byte> diskBytes;
        const bool hadDisk = ShaderRecompiler::ReadWholeFile(filePath, diskBytes) && !diskBytes.empty();
        if (hadDisk && Graphics::StripNvidiaPipelineCacheDict(diskBytes)) {
            ShaderRecompiler::WriteFileAtomically(filePath, diskBytes);
        }
        const bool useDisk = hadDisk;
        if (job.merged && useDisk) refused = mergeFault(job, diskBytes);
        if (!refused.empty()) {
            context.Function<PFN_vkDestroyShaderModule>("vkDestroyShaderModule")(context.device, module, nullptr);
            throw MergeRefused(refused);
        }
        const auto createCache = context.Function<PFN_vkCreatePipelineCache>("vkCreatePipelineCache");
        const auto destroyCache = context.Function<PFN_vkDestroyPipelineCache>("vkDestroyPipelineCache");
        VkPipelineCache localCache = VK_NULL_HANDLE;
        VkPipelineCacheCreateInfo cacheInfo{VK_STRUCTURE_TYPE_PIPELINE_CACHE_CREATE_INFO};
        cacheInfo.initialDataSize = useDisk ? diskBytes.size() : 0;
        cacheInfo.pInitialData = useDisk ? diskBytes.data() : nullptr;
        VkResult cacheResult = createCache(context.device, &cacheInfo, nullptr, &localCache);
        bool loadedFromDisk = useDisk && cacheResult == VK_SUCCESS;
        if (cacheResult != VK_SUCCESS) {
            cacheInfo.initialDataSize = 0;
            cacheInfo.pInitialData = nullptr;
            cacheResult = createCache(context.device, &cacheInfo, nullptr, &localCache);
        }
        Graphics::Check(cacheResult, "vkCreatePipelineCache recode compute");
        made->lockNanoseconds = elapsed(lockStarted);
        created = context.Function<PFN_vkCreateComputePipelines>("vkCreateComputePipelines")(context.device, localCache, 1, &info, nullptr, &made->pipeline);
        made->feedback = whole.flags;
        if (created == VK_SUCCESS && (!loadedFromDisk || (useFeedback && (whole.flags & VK_PIPELINE_CREATION_FEEDBACK_VALID_BIT) != 0u && (whole.flags & VK_PIPELINE_CREATION_FEEDBACK_APPLICATION_PIPELINE_CACHE_HIT_BIT) == 0u))) {
            const auto getData = context.Function<PFN_vkGetPipelineCacheData>("vkGetPipelineCacheData");
            std::size_t outBytes = 0;
            if (job.merged) refused = "its compiled code cannot be read back";
            if (getData(context.device, localCache, &outBytes, nullptr) == VK_SUCCESS && outBytes > 0) {
                std::vector<std::byte> out(outBytes);
                const auto readRes = getData(context.device, localCache, &outBytes, out.data());
                if ((readRes == VK_SUCCESS || readRes == VK_INCOMPLETE) && outBytes > 0) {
                    out.resize(outBytes);
                    static_cast<void>(Graphics::StripNvidiaPipelineCacheDict(out));
                    if (job.merged) refused = mergeFault(job, out);
                    std::error_code ec;
                    std::filesystem::create_directories(filePath.parent_path(), ec);
                    ShaderRecompiler::WriteFileAtomically(filePath, out);
                }
            }
        }
        destroyCache(context.device, localCache, nullptr);
    } else {
        const auto cacheLock = context.LockPipelineCacheForUse();
        made->lockNanoseconds = elapsed(lockStarted);
        created = context.Function<PFN_vkCreateComputePipelines>("vkCreateComputePipelines")(context.device, context.pipelineCache, 1, &info, nullptr, &made->pipeline);
        made->feedback = whole.flags;
    }
    context.Function<PFN_vkDestroyShaderModule>("vkDestroyShaderModule")(context.device, module, nullptr);
    Graphics::Check(created, "vkCreateComputePipelines recode dispatch");
    if (!refused.empty()) throw MergeRefused(refused);
    return made;
}

inline void DrawRecorder::Prebuild(const Context& context, VulkanDevice& owner, const Resolve::ResolvedDraw& dispatch) {
    std::string reason;
    if (detaching.load(std::memory_order_acquire) || attachedDevice.load(std::memory_order_acquire) != context.device || dispatch.stages.size() != 1u || dispatch.stages.front().program.result == nullptr || !dispatchPrecheck(dispatch, reason)) return;
    attachedOwner.store(&owner, std::memory_order_release);
    const auto key = pipelineKey(context, dispatch);
    std::lock_guard pipelineLock(pipelineMutex);
    if (detaching.load(std::memory_order_acquire) || attachedDevice.load(std::memory_order_acquire) != context.device) return;
    if (computePipelines.contains(key) || buildingPipelines.contains(key) || failedPipelines.contains(key)) return;
    if (queuePipeline(context, owner, dispatch, key, reason)) pipelinesPrebuilt.fetch_add(1, std::memory_order_relaxed);
}

inline bool DrawRecorder::pipelineReady(const Context& context, VulkanDevice& owner, const Resolve::ResolvedDraw& dispatch, std::unique_lock<SrwMutex>& lock, std::string& reason) {
    const auto key = pipelineKey(context, dispatch);
    std::unique_lock pipelineLock(pipelineMutex);
    if (computePipelines.contains(key)) return true;
    if (!queuePipeline(context, owner, dispatch, key, reason)) return false;
    const auto queued = std::ranges::find_if(pipelineJobs, [&](const PipelineJob& job) { return job.key == key; });
    if (queued != pipelineJobs.end() && queued != pipelineJobs.begin()) {
        const auto ahead = std::distance(pipelineJobs.begin(), queued);
        std::rotate(pipelineJobs.begin(), queued, std::next(queued));
        if (Downgrades::Active()) std::fprintf(stderr, "[recode-pipeline-priority] requested compute pipeline moved ahead of %lld queued builds\n", static_cast<long long>(ahead));
    }
    const auto started = TickClock::now();
    lock.unlock();
    ++framesWaiting;
    jobsReady.notify_all();
    pipelinesDone.wait(pipelineLock, [&] { return !buildingPipelines.contains(key); });
    --framesWaiting;
    pipelineLock.unlock();
    lock.lock();
    pipelineLock.lock();
    totals.pipelineWaits++;
    const auto waited = elapsed(started);
    totals.pipelineWaitNanoseconds += waited;
    if (Downgrades::Active() && !dispatch.stages.empty()) Downgrades::NoteCompile(dispatch.stages.front().program.codeAddress, waited);
    if (computePipelines.contains(key)) return true;
    if (const auto failed = failedPipelines.find(key); failed != failedPipelines.end()) reason = "compute pipeline failed: " + failed->second;
    return false;
}

inline DrawRecorder::PipelineCounts DrawRecorder::takePipelineCounts() {
    std::lock_guard pipelineLock(pipelineMutex);
    PipelineCounts counts{computePipelines.size(), buildingPipelines.size(), failedPipelines.size(), builtPipelines, buildNanoseconds, static_cast<std::uint32_t>(builders.size()), mostBuildsAtOnce};
    builtPipelines = 0;
    buildNanoseconds = 0;
    mostBuildsAtOnce = runningBuilds.builds;
    return counts;
}

inline std::shared_ptr<ComputePipeline> DrawRecorder::builtPipeline(const std::vector<std::uint64_t>& key) {
    std::lock_guard pipelineLock(pipelineMutex);
    const auto found = computePipelines.find(key);
    return found != computePipelines.end() ? found->second : nullptr;
}

inline bool DrawRecorder::queuePipeline(const Context& context, VulkanDevice& owner, const Resolve::ResolvedDraw& dispatch, std::vector<std::uint64_t> key, std::string& reason) {
    const auto attached = attachedDevice.load(std::memory_order_acquire);
    if (detaching.load(std::memory_order_acquire) || (attached != VK_NULL_HANDLE && attached != context.device)) {
        reason = "device detached";
        return false;
    }
    if (const auto failed = failedPipelines.find(key); failed != failedPipelines.end()) {
        reason = "compute pipeline failed: " + failed->second;
        return false;
    }
    reason = "compute pipeline building";
    if (buildingPipelines.contains(key)) return true;
    const auto* heap = Resolve::HeapDevice();
    if (heap == nullptr) {
        reason = "no heap";
        return false;
    }
    const auto& result = dispatch.stages.front().program.result;
    const auto workgroup = result->workgroupMemoryDwords != 0u ? workgroupSetLayout(context) : VK_NULL_HANDLE;
    PipelineJob job{key, context, result, setLayout(context, dispatch, 0), heap->Layout(), emptySetLayout(context), workgroup, owner.computePipelineFlags(), 0u, owner.computeSubgroupSize(*result), &owner, dispatch.stages.front().program.codeAddress};
    try {
        job.stageFlags = owner.computeStageFlags(*result);
    } catch (const std::exception& error) {
        failedPipelines.emplace(std::move(key), error.what());
        reason = std::string("compute pipeline failed: ") + error.what();
        return false;
    }
    job.spirvBytes = result->spirv.size() * sizeof(std::uint32_t);
    job.heapSampledSlots = heap->SampledSlotCount();
    job.heapSamplerSlots = heap->SamplerSlotCount();
    job.heapStorageSlots = heap->StorageSlotCount();
    buildingPipelines.insert(key);
    pipelineJobs.push_back(std::move(job));
    pipelinesQueued.fetch_add(1, std::memory_order_relaxed);
    const std::size_t wanted = std::min<std::size_t>(BuildBudget::Threads(BuildBudget::Host()), pipelineJobs.size() + runningBuilds.builds);
    while (builders.size() < wanted) builders.emplace_back([this] { buildPipelines(); });
    jobsReady.notify_all();
    return true;
}

inline void DrawRecorder::buildPipelines() {
    CpuCacheProfile::PinPipelineBuilder("rc cs builds");
    for (;;) {
        std::optional<PipelineJob> job;
        {
            std::unique_lock lock(pipelineMutex);
            jobsReady.wait(lock, [&] { return !pipelineJobs.empty() && BuildBudget::Admits(BuildBudget::Host(), framesWaiting != 0u, runningBuilds, pipelineJobs.front().spirvBytes); });
            job.emplace(std::move(pipelineJobs.front()));
            pipelineJobs.pop_front();
            runningBuilds.builds++;
            runningBuilds.memoryBytes += BuildBudget::MemoryBytes(job->spirvBytes);
            mostBuildsAtOnce = std::max(mostBuildsAtOnce, runningBuilds.builds);
        }
        const auto started = TickClock::now();
        std::shared_ptr<ComputePipeline> made;
        std::string failure;
        const bool merges = mergesHelpers(*job);
        job->merged = merges && mergedAtOnce(*job);
        bool mergeFailed = false;
        if (job->merged) {
            try {
                made = buildComputePipeline(*job);
            } catch (const MergeRefused& error) {
                noteMergeRefused(error);
                job->merged = false;
                mergeFailed = true;
            } catch (const std::exception& error) {
                if (helperMergesSkipped.fetch_add(1, std::memory_order_relaxed) == 0u) std::fprintf(stderr, "[recode-record] first helper merge failure: %s\n", error.what());
                job->merged = false;
                mergeFailed = true;
            }
        }
        try {
            if (made == nullptr) made = buildComputePipeline(*job);
        } catch (const std::exception& error) {
            failure = error.what();
        }
        if (job->merged && made != nullptr) helperMergesAtOnce.fetch_add(1, std::memory_order_relaxed);
        if (merges && !job->merged && !mergeFailed && made != nullptr) mergeHelpersOf(*job, made);
        const auto built = elapsed(started);
        StoryPipelineCompiled_nid_no_patch(static_cast<double>(built) / 1e6);
        if (made != nullptr && Downgrades::Active() && job->result != nullptr) std::fprintf(stderr, "[recode-build] %016llx module %016llx %s %.0f ms (cache lock %.0f ms)\n", static_cast<unsigned long long>(Downgrades::ProgramHash(job->codeAddress)), static_cast<unsigned long long>(job->result->spirv.ContentHash().low), (made->feedback & VK_PIPELINE_CREATION_FEEDBACK_VALID_BIT) == 0u ? "no-feedback" : (made->feedback & VK_PIPELINE_CREATION_FEEDBACK_APPLICATION_PIPELINE_CACHE_HIT_BIT) != 0u ? "cache-hit" : "cache-miss", static_cast<double>(built) / 1e6, static_cast<double>(made->lockNanoseconds) / 1e6);
        if (job->result != nullptr && Downgrades::DumpsModule(job->codeAddress)) Downgrades::DumpModule(job->codeAddress, job->result->spirv.ContentHash().low, job->result->spirv.Words());
        Downgrades::NoteBuild(job->codeAddress, built, job->result != nullptr ? job->result->spirv.size() * sizeof(std::uint32_t) : 0u, job->result != nullptr ? job->result->spirv.ContentHash().low : 0u, job->key.size() > 2u ? Downgrades::HashCode(std::as_bytes(std::span(job->key).subspan(2))) : 0u);
        {
            std::lock_guard lock(pipelineMutex);
            runningBuilds.builds--;
            runningBuilds.memoryBytes -= BuildBudget::MemoryBytes(job->spirvBytes);
            buildingPipelines.erase(job->key);
            buildNanoseconds += built;
            unsavedBuildNanoseconds += made != nullptr ? built : 0u;
            if (unsavedBuildNanoseconds >= UnsavedBuildNanoseconds && job->owner != nullptr) {
                job->owner->RequestPipelineCacheSave();
                unsavedBuildNanoseconds = 0;
            }
            if (made != nullptr) {
                computePipelines.emplace(std::move(job->key), std::move(made));
                builtPipelines++;
            } else {
                if (pipelineFailuresSeen.insert(failure.substr(0, 50)).second) std::fprintf(stderr, "[recode-record] first compute pipeline failure: %s\n", failure.c_str());
                failedPipelines.emplace(std::move(job->key), std::move(failure));
            }
            pipelinesDone.notify_all();
            jobsReady.notify_all();
        }
        if (Waits::Enabled()) Loop::Wake();
    }
}

inline VkDescriptorSetLayout DrawRecorder::setLayoutFast(const Context& context, const Resolve::ResolvedDraw& draw, std::uint32_t set) {
    const auto key = layoutKeyFor(draw, set, usesComputePushDescriptors(context, draw, set));
    std::size_t hash = key.size();
    for (const auto word : key) hash = hash * 1315423911u + word;
    auto& entry = layoutFastCache[hash & (layoutFastCache.size() - 1u)];
    if (entry.valid && entry.key == key) return entry.layout;
    const auto layout = setLayout(context, draw, set);
    entry.key = key;
    entry.layout = layout;
    entry.valid = true;
    return layout;
}

inline std::shared_ptr<ComputePipeline> DrawRecorder::builtPipelineFast(const Context& context, const Resolve::ResolvedDraw& dispatch) {
    const auto key = pipelineKey(context, dispatch);
    std::size_t hash = key.size();
    for (const auto w : key) hash = hash * 1315423911u + w;
    auto& entry = computePipelineFastCache[hash & (computePipelineFastCache.size() - 1u)];
    if (entry.pipeline != nullptr && entry.key == key) return entry.pipeline;
    auto found = builtPipeline(key);
    if (found != nullptr) {
        entry.key = key;
        entry.pipeline = found;
    }
    return found;
}

}

}
