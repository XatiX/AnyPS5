#include "prx/libSceAgcDriver/Unified/src/Resolve/Resolver.hpp"

namespace AgcDriver::Unified::Resolve {

namespace {

class KnownBufferAnalyzer {
public:
    static KnownBufferAnalyzer& Get() {
        static auto* analyzer = new KnownBufferAnalyzer;
        return *analyzer;
    }

    void Submit(const ShaderRecompiler::SharedSpirv& spirv, std::uint32_t knownDword, std::uint32_t knownCount, std::vector<Unified::KnownBufferGuestBase> guestBases) {
        std::lock_guard lock(mutex);
        if (!started) {
            std::thread([this] {
                AgcDriver::DriverDetail::NameDriverThread("rc analysis");
                run();
            }).detach();
            started = true;
        }
        queue.push_back({spirv, knownDword, knownCount, std::move(guestBases)});
        cv.notify_one();
    }

private:
    struct Job {
        ShaderRecompiler::SharedSpirv spirv;
        std::uint32_t knownDword = 0;
        std::uint32_t knownCount = 0;
        std::vector<Unified::KnownBufferGuestBase> guestBases;
    };

    void run() {
        for (;;) {
            std::optional<Job> job;
            {
                std::unique_lock lock(mutex);
                cv.wait(lock, [&] { return !queue.empty(); });
                job.emplace(std::move(queue.front()));
                queue.pop_front();
            }
            try {
                static_cast<void>(Unified::ShaderAnalyzeKnownBuffers(job->spirv, job->knownDword, job->knownCount, job->guestBases));
            } catch (const std::exception& error) {
                std::fprintf(stderr, "[recode-resolve] shader analysis ahead failed: %s\n", error.what());
            }
        }
    }

    SrwMutex mutex;
    SrwCondVar cv;
    std::deque<Job> queue;
    bool started = false;
};

inline Heap::Stamps Resolver::stampsNow() {
    return {Events::Shared().SettledSerial(), Events::Images().SettledSerial()};
}

inline void Resolver::prepareAnalysis(const StageProgram& stage) {
    if (stage.result == nullptr || stage.variant == nullptr) return;
    struct Prepared {
        const void* result = nullptr;
        const void* variant = nullptr;
        const void* plan = nullptr;
    };
    static FastTls<std::array<Prepared, 1024>> preparedTls;
    const auto* plan = stage.capture != nullptr ? stage.capture->plan.get() : nullptr;
    const auto mixed = (static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(stage.result.get())) * 0x9e3779b97f4a7c15ull) ^ (static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(stage.variant.get())) * 0xbf58476d1ce4e5b9ull) ^ (static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(plan)) * 0x94d049bb133111ebull);
    auto& entry = preparedTls.Get()[static_cast<std::size_t>(mixed >> 54u)];
    if (entry.result == stage.result.get() && entry.variant == stage.variant.get() && entry.plan == plan) return;
    const auto& bindings = stage.variant->info.bindings;
    KnownBufferAnalyzer::Get().Submit(stage.result->spirv, bindings.KnownBufferDword(), bindings.knownBufferCount, Unified::CollectKnownBufferGuestBases(stage.variant->info, plan));
    entry = {stage.result.get(), stage.variant.get(), plan};
}

inline bool Resolver::readsTableMap(const StageProgram& stage) {
    return std::ranges::any_of(stage.result->bindings, [](const ShaderRecompiler::DescriptorBinding& binding) { return binding.role == ShaderRecompiler::DescriptorRole::ImageTableMap; });
}

inline void Resolver::prepareTables(ProgramSet& programs) {
    for (const auto& stage : programs.stages) prepareAnalysis(stage);
    for (auto& stage : programs.stages) {
        if (stage.capture == nullptr || stage.variant == nullptr || stage.result == nullptr || !stage.result->directHeap) continue;
        const auto memoKey = stage.variant->artifact.variantId;
        const auto& snapshot = stage.capture->snapshot;
        if (memoKey == 0u || snapshot.tables.tables.empty() || !readsTableMap(stage)) continue;
        try {
            const auto& info = stage.variant->info.info;
            auto found = resolutions.FindPrepared(info, snapshot, memoKey, [&] { return ShaderRecompiler::ResourceMaterializer::ResolveImageTablesShared(info, snapshot, memoKey); }, Tables::PrepareTables);
            stage.tables = std::move(found.tables);
            stage.preparedTables = std::move(found.prepared);
        } catch (const std::exception&) {
            stage.tables = nullptr;
            stage.preparedTables = nullptr;
        }
    }
}

inline Tables::PickedTable Resolver::pickedTable(void* resolver, const StageProgram& program, const ReadLists::ReadList& list, std::span<const ReadLists::PickedEntry> entries) {
    auto& self = *static_cast<Resolver*>(resolver);
    const auto variant = program.variant->artifact.variantId;
    if (variant == 0u) return {};
    const auto shader = (list.pickKey ^ variant) * 0x9e3779b97f4a7c15ull;
    const auto frame = Plans::Frame();
    if (auto known = self.pickedTables.Find(shader, entries, frame); known.map != nullptr) return known;
    const auto& info = program.variant->info.info;
    const auto& snapshot = program.capture->snapshot;
    const auto found = self.resolutions.FindPrepared(info, snapshot, variant, [&] { return ShaderRecompiler::ResourceMaterializer::ResolveImageTablesShared(info, snapshot, variant); }, Tables::PrepareTables);
    if (found.tables == nullptr) return {};
    std::string reason;
    std::vector<Heap::ImageUse> uses;
    std::lock_guard lock(self.mutex);
    if (self.mirror == nullptr) return {};
    const auto placeholders = self.refill->Counts().placeholders;
    Tables::PickedTable made{self.mirror->Build(found.tables, reason, &uses, found.prepared.get()), nullptr};
    if (made.map == nullptr || self.refill->Counts().placeholders != placeholders || !made.map->owners.empty() || !self.mirror->Stays(*found.tables)) return {};
    made.uses = std::make_shared<const std::vector<Heap::ImageUse>>(std::move(uses));
    self.pickedTables.Keep(shader, entries, made, frame);
    return made;
}

inline bool Resolver::stageRequests(const StageProgram& stage, const ProgramSet& programs, std::vector<Heap::SlotRequest>& requests, std::string& reason) {
    requests.clear();
    if (stage.result->directHeap) {
        Heap::SlotStatistics statistics;
        const ShaderRecompiler::ResourceSnapshot* snapshot = &stage.capture->snapshot;
        ShaderRecompiler::ResourceSnapshot merged;
        if (!stage.targetMerges.empty() && snapshot->images.size() + stage.targetMerges.size() == stage.variant->info.info.images.size()) {
            merged = *snapshot;
            for (const auto& words : stage.targetMerges) {
                ShaderRecompiler::DescriptorValue descriptor;
                std::ranges::copy(words, descriptor.dwords.begin());
                descriptor.dwordCount = 8u;
                descriptor.availableDwordMask = 0xffu;
                merged.images.push_back(descriptor);
            }
            snapshot = &merged;
        }
        if (!Heap::BuildSlotRequests(stage.variant->info, *snapshot, requests, statistics, reason, true)) return false;
    }
    if (programs.borderColors.empty()) return true;
    for (auto& request : requests) {
        if (!(request.flags & Heap::RequestFlag::Sampler)) continue;
        const auto index = Graphics::BorderColorTableIndex(std::span(request.words).first(4));
        if (!index) continue;
        const auto found = std::ranges::find_if(programs.borderColors, [&](const auto& entry) { return entry.first == *index; });
        if (found == programs.borderColors.end()) {
            reason = "missing captured border color";
            return false;
        }
        request.flags |= Heap::RequestFlag::TableColor;
        std::ranges::copy(found->second, request.words.begin() + 4);
    }
    return true;
}

inline std::vector<std::pair<std::uint32_t, const char*>> Resolver::noteSamplers(const StageProgram& stage, std::span<const Heap::SlotRequest> requests) {
    std::vector<std::pair<std::uint32_t, const char*>> noted;
    if (!Downgrades::Active()) return noted;
    const auto note = [&](std::size_t code, const char* message) {
        Downgrades::NoteCurrent(Downgrades::Kind::SamplerMode, static_cast<std::uint32_t>(code), message);
        noted.emplace_back(static_cast<std::uint32_t>(code), message);
    };
    for (std::size_t index = 0; index < requests.size(); ++index) {
        const auto& request = requests[index];
        if ((request.flags & Heap::RequestFlag::Sampler) == 0u) continue;
        if (((request.words[0] >> 20u) & 1u) != 0u) note(index, "sampler forces sRGB decoding; its texture is bound without an sRGB view");
        if (((request.words[0] >> 15u) & 1u) != 0u && (request.flags & (Heap::RequestFlag::Unnormalized | Heap::RequestFlag::Scaled)) == 0u) note(index, "sampler uses unnormalized coordinates; bound as normalized");
    }
    std::size_t bindingIndex = 0;
    for (const auto& binding : stage.result->bindings) {
        bool acrossLevels = false;
        for (std::size_t element = 0; element < binding.imageUnnormalized.size(); ++element) {
            if (binding.imageUnnormalized[element] && (element >= binding.imageUnnormalizedBaseLevel.size() || !binding.imageUnnormalizedBaseLevel[element])) acrossLevels = true;
        }
        bool integerBorder = false;
        for (std::size_t element = 0; element < binding.samplerIntegerBorder.size(); ++element) integerBorder = integerBorder || binding.samplerIntegerBorder[element];
        if (acrossLevels) note(0x100u + bindingIndex, "image fetched with unnormalized coordinates beyond its base level; bound with all its levels");
        if (integerBorder) note(0x300u + bindingIndex, "sampler with an integer border colour; bound with a float border");
        ++bindingIndex;
    }
    return noted;
}

inline bool Resolver::fillSlots(Finishing& work, ResolvedStage& resolved, std::uint64_t& placeholders, std::string& reason) {
    std::lock_guard lock(mutex);
    if (refill == nullptr) {
        reason = "no device";
        return false;
    }
    const auto before = refill->Counts().placeholders;
    const bool filled = refill->Fill(work.requests, resolved.slots, reason, &work.imageUses, &resolved.owners, &resolved.deferredImages);
    placeholders = refill->Counts().placeholders - before;
    return filled;
}

inline std::shared_ptr<const Tables::Mirror> Resolver::buildTableMap(Totals& counts, const std::shared_ptr<const ShaderRecompiler::ResolvedImageTables>& tables, Tables::PreparedTables* prepared, std::vector<Heap::ImageUse>& uses, std::uint64_t& placeholders, std::string& reason) {
    const auto started = std::chrono::steady_clock::now();
    std::lock_guard lock(mutex);
    if (mirror == nullptr) {
        reason = "no device";
        return nullptr;
    }
    const auto placeholdersBefore = refill->Counts().placeholders;
    const auto before = mirror->Counts();
    auto map = mirror->Build(tables, reason, &uses, prepared);
    const auto after = mirror->Counts();
    const auto spent = elapsed(started);
    counts.mirrorNanoseconds += spent;
    if (after.unchanged != before.unchanged) counts.mirrorUnchangedNanoseconds += spent;
    else if (after.inPlace != before.inPlace) counts.mirrorInPlaceNanoseconds += spent;
    placeholders = refill->Counts().placeholders - placeholdersBefore;
    return map;
}

inline bool Resolver::stageTables(Finishing& work, ResolvedStage& resolved, TableParts parts, StageOutcome& outcome, std::string& reason) {
    auto& counts = *work.counts;
    const auto& program = resolved.program;
    if (program.capture != nullptr && program.variant != nullptr && program.capture->snapshot.tables.tables.empty() && GpuImages::Served(program.result.get(), program.variant->info)) {
        outcome.gpuServed = true;
        if (outcome.hasTableMap) resolved.tableMap = servedTableMap();
        counts.tableStages++;
        if (auto* table = GpuImages::Installed(); table != nullptr) table->Register(GpuImages::UsesOf(program.variant->info, program.capture->snapshot));
        return true;
    }
    if (!outcome.hasTableMap) return true;
    if (!program.result->directHeap) {
        reason = "image tables outside heap mode";
        return false;
    }
    const auto started = std::chrono::steady_clock::now();
    auto tables = std::move(parts.tables);
    const bool prepared = tables != nullptr;
    if (!prepared) {
        try {
            const auto& info = program.variant->info.info;
            const auto& snapshot = program.capture->snapshot;
            const auto memoKey = program.variant->artifact.variantId;
            const auto resolveShared = [&] { return ShaderRecompiler::ResourceMaterializer::ResolveImageTablesShared(info, snapshot, memoKey); };
            tables = memoKey != 0u && !snapshot.tables.tables.empty() ? resolutions.Find(info, snapshot, memoKey, resolveShared) : resolveShared();
        } catch (const std::exception& error) {
            reason = std::string("image tables: ") + error.what();
        }
    }
    counts.tableNanoseconds += elapsed(started);
    if (tables != nullptr) resolved.tableMap = buildTableMap(counts, tables, prepared ? parts.prepared.get() : nullptr, work.tableUses, outcome.tablePlaceholders, reason);
    if (resolved.tableMap == nullptr) return false;
    counts.tableStages++;
    return true;
}

inline Plans::StageLearn Resolver::learnStage(const Finishing& work, const ResolvedStage& resolved, StageOutcome outcome) {
    Plans::StageLearn learn;
    const bool badTable = outcome.hasTableMap && !outcome.gpuServed && (outcome.tablePlaceholders != 0u || resolved.tableMap == nullptr || !resolved.tableMap->owners.empty());
    learn.refusal = !outcome.memoizable ? "stage not memoizable" : badTable ? "image table owners" : outcome.placeholders + outcome.tablePlaceholders != 0u ? "placeholders" : nullptr;
    learn.plannable = learn.refusal == nullptr;
    if (outcome.gpuServed && learn.plannable) {
        if (auto* table = GpuImages::Installed(); table != nullptr) table->NoteEligible(false, true);
    }
    learn.stamps = outcome.stamps;
    learn.storageWrittenVersion = outcome.storageWrittenVersion;
    for (const auto& owner : resolved.owners) learn.owners.push_back(owner);
    learn.imageUses.assign(work.imageUses.begin() + static_cast<std::ptrdiff_t>(outcome.imageUsesBegin), work.imageUses.end());
    if (outcome.hasTableMap && !outcome.gpuServed) learn.tableUses.assign(work.tableUses.begin() + static_cast<std::ptrdiff_t>(outcome.tableUsesBegin), work.tableUses.end());
    if (!resolved.owners.empty()) {
        for (const auto& use : learn.imageUses) {
            if (use.memory.bytes != 0u) learn.imageSpans.push_back(use.memory);
        }
    }
    learn.samplerDowngrades = std::move(outcome.samplerDowngrades);
    return learn;
}

inline bool Resolver::finishStage(Finishing& work, ResolvedDraw& draw, const ProgramSet& programs, StageProgram& stage, std::string& reason) {
    auto& counts = *work.counts;
    const Downgrades::ProgramScope programScope(stage.codeAddress);
    TableParts parts{std::exchange(stage.tables, nullptr), std::exchange(stage.preparedTables, nullptr)};
    StageOutcome outcome;
    outcome.memoizable = programs.borderColors.empty() && stage.targetMerges.empty() && stage.capture != nullptr && stage.variant != nullptr && stage.result != nullptr;
    outcome.hasTableMap = readsTableMap(stage);
    outcome.imageUsesBegin = work.imageUses.size();
    outcome.tableUsesBegin = work.tableUses.size();
    outcome.stamps = stampsNow();
    outcome.storageWrittenVersion = storageWrittenVersion.load(std::memory_order_relaxed);
    auto started = std::chrono::steady_clock::now();
    std::vector<KnownBufferMemo> knownMemo;
    bufferUses(stage.variant, stage.capture->plan, stage.capture->snapshot, draw.uses, &knownMemo);
    counts.bufferNanoseconds += elapsed(started);
    started = std::chrono::steady_clock::now();
    if (!stageRequests(stage, programs, work.requests, reason)) return false;
    counts.requestNanoseconds += elapsed(started);
    outcome.samplerDowngrades = noteSamplers(stage, work.requests);
    started = std::chrono::steady_clock::now();
    ResolvedStage resolved{std::move(stage), {}};
    resolved.knownBuffers = std::move(knownMemo);
    if (!fillSlots(work, resolved, outcome.placeholders, reason) || !PatchSlots(*resolved.program.result, resolved.slots, resolved.program.words, reason)) return false;
    counts.fillNanoseconds += elapsed(started);
    counts.slots += resolved.slots.size();
    if (!stageTables(work, resolved, std::move(parts), outcome, reason)) return false;
    work.placeholders += outcome.placeholders;
    counts.tablePlaceholders += outcome.tablePlaceholders;
    if (work.learned != nullptr) work.learned->push_back(learnStage(work, resolved, std::move(outcome)));
    draw.stages.push_back(std::move(resolved));
    return true;
}

inline void Resolver::addTableUses(Finishing& work, ResolvedDraw& draw, std::size_t targetsBegin, std::size_t targetsEnd) {
    auto& counts = *work.counts;
    auto& held = work.held;
    held.clear();
    for (auto index = targetsBegin; index < targetsEnd; ++index) held.emplace_back(draw.uses[index].address, draw.uses[index].address + draw.uses[index].size);
    for (const auto& use : work.tableUses) {
        const auto begin = use.memory.address;
        const auto end = begin + use.memory.bytes;
        if (std::ranges::none_of(held, [&](const auto& target) { return begin < target.second && target.first < end; })) {
            draw.uses.push_back({begin, use.memory.bytes, use.write});
            counts.tableUses++;
            continue;
        }
        const auto pieces = Tables::Outside({begin, end}, held);
        if (pieces.size() != 1u || pieces.front().second - pieces.front().first != use.memory.bytes) counts.tableTargetHolds++;
        for (const auto& [first, last] : pieces) {
            draw.uses.push_back({first, last - first, use.write});
            counts.tableUses++;
        }
    }
}

inline bool Resolver::describeLayout(LayoutMemo& layouts, ResolvedDraw& draw, std::string& reason) {
    std::vector<Bindings::StageInput> inputs;
    inputs.reserve(draw.stages.size());
    for (const auto& stage : draw.stages) inputs.push_back({stage.program.stage, stage.program.result.get()});
    if (inputs.size() > LayoutMemo::MostStages) return Bindings::Describe(inputs, draw.layout, reason);
    std::size_t hash = inputs.size();
    for (const auto& input : inputs) hash = hash * 1315423911u ^ static_cast<std::size_t>(input.stage) ^ (reinterpret_cast<std::uintptr_t>(input.result) >> 5u);
    auto& entry = layouts.entries[hash & (layouts.entries.size() - 1u)];
    bool known = entry.count == inputs.size();
    for (std::size_t index = 0; known && index < inputs.size(); ++index) known = entry.stages[index] == inputs[index].stage && entry.results[index] == inputs[index].result && !entry.owners[index].expired();
    if (known) {
        draw.layout = entry.layout;
        return true;
    }
    if (!Bindings::Describe(inputs, draw.layout, reason)) return false;
    entry.count = static_cast<std::uint32_t>(inputs.size());
    for (std::size_t index = 0; index < inputs.size(); ++index) {
        entry.stages[index] = inputs[index].stage;
        entry.results[index] = inputs[index].result;
        entry.owners[index] = draw.stages[index].program.result;
    }
    entry.layout = draw.layout;
    return true;
}

inline std::shared_ptr<const ResolvedDraw> Resolver::resolveStages(Finishing& work, ResolvedDraw draw, BuiltDrawJob& job, std::size_t beforeTargets) {
    const auto started = std::chrono::steady_clock::now();
    auto& counts = *work.counts;
    std::string reason;
    const auto refused = [&]() -> std::shared_ptr<const ResolvedDraw> {
        refuse(work, reason);
        noteSlots(counts, started);
        return nullptr;
    };
    auto& programs = job.Programs();
    const auto beforeBuffers = draw.uses.size();
    for (auto& stage : programs.stages) {
        if (!finishStage(work, draw, programs, stage, reason)) return refused();
    }
    const auto layoutStarted = std::chrono::steady_clock::now();
    draw.imageBegin = draw.uses.size();
    draw.uses.reserve(draw.uses.size() + work.tableUses.size() + work.imageUses.size());
    addTableUses(work, draw, beforeTargets, beforeBuffers);
    if (draw.state != nullptr && draw.state->rectList) {
        try {
            std::lock_guard lock(mutex);
            rectangles.Expand(draw, job.Whole(), target);
        } catch (const std::exception& error) {
            reason = error.what();
            return refused();
        }
    }
    if (BarycentricStages::Needed(draw)) {
        try {
            std::lock_guard lock(mutex);
            if (attached == nullptr) throw std::runtime_error("emulated barycentrics without a device");
            barycentrics.Expand(draw, target, attached->GeometryLimits(), attached->ProvokingVertexLast());
        } catch (const std::exception& error) {
            reason = error.what();
            return refused();
        }
    }
    if (!describeLayout(work.layouts, draw, reason)) return refused();
    Bindings::CountSources(draw.layout, counts.sources);
    counts.bufferUses += draw.uses.size() - beforeBuffers;
    counts.imageUses += work.imageUses.size();
    for (const auto& use : work.imageUses) draw.uses.push_back({use.memory.address, use.memory.bytes, use.write});
    if (work.placeholders != 0u) {
        draw.complete = false;
        counts.placeholderDraws++;
    }
    counts.layoutNanoseconds += elapsed(layoutStarted);
    noteSlots(counts, started);
    counts.stages += draw.stages.size();
    counts.uses += draw.uses.size();
    if (!draw.complete) counts.incomplete++;
    counts.resolved++;
    if (draw.state != nullptr || DrawPacks::TakesDispatch(draw)) DrawChain::CollectReadPages(draw);
    if (Touches::Enabled()) Touches::Collect(draw);
    return std::make_shared<const ResolvedDraw>(std::move(draw));
}

}

}
