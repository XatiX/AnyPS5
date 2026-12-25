#include "prx/libSceAgcDriver/Unified/include/LanePlans.hpp"
#include "prx/libSceAgcDriver/Unified/include/CpuCacheProfile.hpp"
#include "prx/libSceAgcDriver/Unified/include/Events.hpp"
#include "prx/libSceAgcDriver/Unified/include/FastLock.hpp"
#include "prx/libSceAgcDriver/Unified/include/GpuImages.hpp"
#include "prx/libSceAgcDriver/Unified/include/SlotPatch.hpp"
#include "prx/libSceAgcDriver/Unified/include/TableMirror.hpp"
#include "prx/libSceAgcDriver/Execution/include/Driver/Diagnostics.hpp"
#include "prx/libSceAgcDriver/Execution/include/Driver/Draw/DrawCache.hpp"
#include "prx/libSceAgcDriver/Execution/include/Driver/Shaders/ShaderRegistry.hpp"
#include "prx/libSceAgcDriver/Execution/include/GuestMemory.hpp"
#include "prx/libSceAgcDriver/Graphics/include/State.hpp"
#include "prx/libSceAgcDriver/Graphics/include/Texture.hpp"
#include "RdnaDecoder/RdnaInstructionDecoder.hpp"
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <functional>
#include <map>
#include <shared_mutex>
#include <unordered_map>

namespace AgcDriver::Unified::Resolve::Plans {

namespace {

constexpr std::size_t Shards = 16;
constexpr std::size_t Misses = static_cast<std::size_t>(Miss::Count);
constexpr std::size_t Checks = static_cast<std::size_t>(Check::Count);
constexpr std::size_t Counts = static_cast<std::size_t>(Count::Count);

struct Entry {
    std::vector<std::shared_ptr<const Plan>> plans;
    std::uint64_t poisonedUntil = 0;
};

struct Shard {
    SrwMutex mutex;
    std::unordered_map<std::uint64_t, Entry> entries;
};

struct Table {
    std::array<Shard, Shards> shards;
    std::atomic<std::size_t> plans{0};
    std::atomic<std::size_t> bytes{0};
    std::atomic<std::uint64_t> accessClock{1};
};

Table& table() {
    static auto& shared = *new Table();
    return shared;
}

Shard& shardOf(std::uint64_t key) {
    return table().shards[static_cast<std::size_t>(key ^ (key >> 29u)) & (Shards - 1u)];
}

struct Counters {
    std::array<std::atomic<std::uint64_t>, Misses> misses{};
    std::array<std::atomic<std::uint64_t>, Checks> checks{};
    std::array<std::atomic<std::uint64_t>, Counts> counts{};
    std::array<std::atomic<std::uint64_t>, Misses> total{};
    SrwMutex reasonMutex;
    std::map<std::string, std::uint64_t> reasons;
};

Counters& counters() {
    static auto& shared = *new Counters();
    return shared;
}

std::atomic<std::uint64_t>& frames() {
    static std::atomic<std::uint64_t> shared{1};
    return shared;
}

bool set(const char* value) {
    return value != nullptr && *value != '\0' && std::strcmp(value, "0") != 0;
}

void release(std::shared_ptr<const Plan>& plan) {
    if (plan == nullptr) return;
    auto& all = table();
    all.plans.fetch_sub(1, std::memory_order_relaxed);
    all.bytes.fetch_sub(plan->bytes, std::memory_order_relaxed);
    plan.reset();
}

bool idle(const Plan& plan, std::uint64_t frame, std::uint64_t frames) {
    if (plan.refusal != nullptr) return plan.until <= frame;
    return plan.used.load(std::memory_order_relaxed) + frames < frame;
}

std::size_t sweep(std::uint64_t frame, std::uint64_t frames) {
    std::size_t evicted = 0;
    for (auto& shard : table().shards) {
        std::lock_guard lock(shard.mutex);
        for (auto at = shard.entries.begin(); at != shard.entries.end();) {
            auto& plans = at->second.plans;
            for (std::size_t index = 0; index < plans.size();) {
                if (plans[index] != nullptr && idle(*plans[index], frame, frames)) {
                    if (plans[index]->refusal == nullptr) ++evicted;
                    release(plans[index]);
                    plans[index] = std::move(plans.back());
                    plans.pop_back();
                } else {
                    ++index;
                }
            }
            if (plans.empty() && at->second.poisonedUntil <= frame) at = shard.entries.erase(at);
            else ++at;
        }
    }
    if (evicted != 0u) Note(Count::Evicted, evicted);
    return evicted;
}

bool overCap() {
    auto& all = table();
    const std::size_t byteCap = CpuCacheProfile::CacheLocalityEnabled() ? std::max<std::size_t>(CpuCacheProfile::Current().planCacheBudgetBytes, std::size_t{32} << 20u) : ByteCap;
    return all.plans.load(std::memory_order_relaxed) >= PlanCap || all.bytes.load(std::memory_order_relaxed) >= byteCap;
}

bool sameSnapshot(const ShaderRecompiler::ResourceSnapshot& a, const ShaderRecompiler::ResourceSnapshot& b) {
    return a.buffers == b.buffers && a.knownBuffers == b.knownBuffers && a.images == b.images && a.samplers == b.samplers && a.flattenedSrt == b.flattenedSrt && a.userData == b.userData;
}

const char* stageDifference(const ResolvedStage& a, const ResolvedStage& b) {
    const auto& left = a.program;
    const auto& right = b.program;
    if (left.stage != right.stage || left.codeAddress != right.codeAddress) return "program";
    if (left.pushOffset != right.pushOffset) return "push offset";
    if (left.result != right.result && (left.result == nullptr || right.result == nullptr || !(left.result->spirv.ContentHash() == right.result->spirv.ContentHash()))) return "module";
    if (left.variant != right.variant) return "variant";
    if ((left.capture == nullptr) != (right.capture == nullptr)) return "capture presence";
    if (left.capture != nullptr && left.capture != right.capture && !sameSnapshot(left.capture->snapshot, right.capture->snapshot)) return "captured resources";
    if (left.words.pushConstants != right.words.pushConstants) return "push constants";
    if (left.words.bindings != right.words.bindings) return "binding words";
    if (left.words.poisonedSrtReads != right.words.poisonedSrtReads) return "poisoned SRT reads";
    if (left.targetMerges != right.targetMerges) return "target merges";
    if (left.vertexAttributes.size() != right.vertexAttributes.size()) return "vertex attributes";
    for (std::size_t index = 0; index < left.vertexAttributes.size(); ++index) {
        const auto& x = left.vertexAttributes[index];
        const auto& y = right.vertexAttributes[index];
        if (x.location != y.location || x.components != y.components || x.fetchIndex != y.fetchIndex || x.formatComponents != y.formatComponents || x.resource.fields != y.resource.fields) return "vertex attributes";
    }
    if (a.slots != b.slots) return "slots";
    if ((a.tableMap == nullptr) != (b.tableMap == nullptr)) return "table map";
    if (a.owners.size() != b.owners.size()) return "image owners";
    for (std::size_t index = 0; index < a.owners.size(); ++index) {
        if (a.owners[index] != b.owners[index]) return "image owners";
    }
    if (a.deferredImages.size() != b.deferredImages.size()) return "deferred images";
    for (std::size_t index = 0; index < a.deferredImages.size(); ++index) {
        const auto& x = a.deferredImages[index];
        const auto& y = b.deferredImages[index];
        if (x.index != y.index || x.request.kind != y.request.kind || x.request.flags != y.request.flags || x.request.words != y.request.words) return "deferred images";
    }
    if (a.knownBuffers.size() != b.knownBuffers.size()) return "known buffers";
    for (std::size_t index = 0; index < a.knownBuffers.size(); ++index) {
        const auto& x = a.knownBuffers[index];
        const auto& y = b.knownBuffers[index];
        if (x.address != y.address || x.bytes != y.bytes || x.written != y.written || x.pointer != y.pointer) return "known buffers";
    }
    return nullptr;
}

constexpr std::size_t ColourSlots = 8;
constexpr std::size_t CmaskBases = 8;
constexpr std::size_t FmaskBases = 16;
constexpr std::size_t DccBases = 24;
constexpr std::size_t DepthRead = 32;
constexpr std::size_t StencilRead = 33;
constexpr std::size_t DepthWrite = 34;
constexpr std::size_t StencilWrite = 35;
constexpr std::size_t HtileBase = 36;
constexpr std::uint32_t ColourStride = 0xf;
constexpr std::uint64_t KeyedAddressBytes = std::uint64_t{1} << 16u;

using Deltas = std::array<std::uint64_t, TargetBases>;

struct BaseRegister {
    std::size_t base = TargetBases;
    bool high = false;
};

BaseRegister baseRegisterOf(std::uint32_t offset) {
    switch (offset) {
        case 0x005u: return {HtileBase, false};
        case 0x012u: return {DepthRead, false};
        case 0x013u: return {StencilRead, false};
        case 0x014u: return {DepthWrite, false};
        case 0x015u: return {StencilWrite, false};
        case 0x01au: return {DepthRead, true};
        case 0x01bu: return {StencilRead, true};
        case 0x01cu: return {DepthWrite, true};
        case 0x01du: return {StencilWrite, true};
        case 0x01eu: return {HtileBase, true};
        default: break;
    }
    if (offset >= 0x318u && offset < 0x318u + ColourSlots * ColourStride) {
        const auto slot = static_cast<std::size_t>((offset - 0x318u) / ColourStride);
        switch ((offset - 0x318u) % ColourStride) {
            case 0x0u: return {slot, false};
            case 0x7u: return {CmaskBases + slot, false};
            case 0x9u: return {FmaskBases + slot, false};
            case 0xdu: return {DccBases + slot, false};
            default: return {};
        }
    }
    if (offset >= 0x390u && offset < 0x390u + 4u * ColourSlots) return {static_cast<std::size_t>(offset - 0x390u), true};
    return {};
}

std::uint64_t combined(std::span<const PatchWord> patch, const TargetBase& base) {
    const std::uint64_t low = base.low < patch.size() ? patch[base.low].value : 0u;
    const std::uint64_t high = base.high < patch.size() ? patch[base.high].value : 0u;
    return ((high & 0xffu) << 40u) | (low << 8u);
}

bool shift(std::uint64_t& field, std::uint64_t delta) {
    if (field == 0u || delta == 0u) return true;
    field += delta;
    return field != 0u;
}

bool relocate(Graphics::ColorTarget& target, const Deltas& deltas) {
    if (target.slot >= ColourSlots) return false;
    const auto slot = static_cast<std::size_t>(target.slot);
    const auto colour = deltas[slot];
    const auto dcc = deltas[DccBases + slot];
    return shift(target.address, colour) && shift(target.surfaceAddress, colour) && shift(target.arrayAddress, colour) && shift(target.cmaskAddress, deltas[CmaskBases + slot]) && shift(target.fmaskAddress, deltas[FmaskBases + slot]) && shift(target.dccAddress, dcc) && shift(target.chainDccAddress, dcc);
}

bool relocate(Graphics::State& state, const Deltas& deltas) {
    for (auto& target : state.colors) {
        if (!relocate(target, deltas)) return false;
    }
    if (!relocate(state.color, deltas)) return false;
    if (!state.depth) return true;
    auto& depth = *state.depth;
    return shift(depth.address, deltas[DepthRead]) && shift(depth.stencilAddress, deltas[StencilRead]) && shift(depth.htileAddress, deltas[HtileBase]);
}

bool reachable(const Graphics::State& state, const Deltas& deltas) {
    const bool gcn = ShaderRecompiler::GcnGuestShaders();
    for (const auto& target : state.colors) {
        const auto slot = static_cast<std::size_t>(target.slot);
        if (deltas[slot] != 0u && !GuestMemory::Accessible(reinterpret_cast<const void*>(static_cast<std::uintptr_t>(target.address)), target.bytes, true)) return false;
        if (!gcn && target.samples == 1u && target.cmaskAddress != 0u && deltas[CmaskBases + slot] != 0u && !GuestMemory::Accessible(reinterpret_cast<const void*>(static_cast<std::uintptr_t>(target.cmaskAddress)), target.cmaskBytes, true)) return false;
    }
    return true;
}

bool overlaps(const GuestUse& left, const GuestUse& right) {
    return left.size != 0u && right.size != 0u && left.address < right.address + right.size && right.address < left.address + left.size;
}

}

bool IsTargetAddress(std::uint32_t contextOffset) {
    return baseRegisterOf(contextOffset).base < TargetBases;
}

void LearnPatch(Plan& plan, std::span<const PatchWord> patch) {
    plan.compared.clear();
    plan.addresses.clear();
    plan.bases = {};
    const bool gcn = ShaderRecompiler::GcnGuestShaders();
    for (std::size_t index = 0; index < patch.size(); ++index) {
        const auto& word = patch[index];
        const auto source = word.Source();
        if (source != PatchSource::Context && source != PatchSource::UserConfig) continue;
        const auto position = static_cast<std::uint32_t>(index);
        const auto place = source == PatchSource::Context ? baseRegisterOf(word.Index()) : BaseRegister{};
        if (place.base >= TargetBases) {
            plan.compared.emplace_back(position, word);
            continue;
        }
        auto& base = plan.bases[place.base];
        (place.high ? base.high : base.low) = position;
        const auto keyMask = !place.high ? AddressKeyBits : gcn && place.base < DepthRead ? ~0u : ~AddressKeyBits;
        plan.addresses.push_back({position, keyMask, word});
    }
    for (auto& base : plan.bases) base.learned = combined(patch, base);
}

void OverlapPattern(const ResolvedDraw& draw, std::vector<std::uint32_t>& pattern) {
    pattern.clear();
    const auto& uses = draw.uses;
    const auto begin = std::min(draw.targetBegin, uses.size());
    const auto end = std::clamp(draw.targetEnd, begin, uses.size());
    for (auto target = begin; target < end; ++target) {
        for (std::size_t other = 0; other < uses.size(); ++other) {
            if (other == target || (other >= begin && other < target) || !overlaps(uses[target], uses[other])) continue;
            const auto region = other < begin ? 0u : other < end ? 1u : 2u;
            const auto index = other < begin ? other : other < end ? other - begin : other - end;
            const bool same = uses[target].address == uses[other].address && uses[target].size == uses[other].size;
            pattern.push_back((static_cast<std::uint32_t>(target - begin) << 24u) | (region << 22u) | ((static_cast<std::uint32_t>(index) & 0xfffffu) << 2u) | (same ? 1u : 2u));
        }
    }
}

bool Enabled() {
    static const bool on = [] {
        const char* recordReplay = std::getenv("APS5_RECODE_RECORD_REPLAY");
        const bool rrOn = recordReplay == nullptr || *recordReplay == '\0' || std::strcmp(recordReplay, "0") != 0;
        return rrOn || set(std::getenv("APS5_RECODE_REPLAY"));
    }();
    return on;
}

std::uint32_t VerifyEvery() {
    static const std::uint32_t every = [] {
        const char* value = std::getenv("APS5_RECODE_REPLAY_VERIFY");
        if (value == nullptr || *value == '\0') return 0u;
        return static_cast<std::uint32_t>(std::strtoul(value, nullptr, 10));
    }();
    return every;
}

bool VerifyFrame(std::uint64_t frame) {
    const auto every = VerifyEvery();
    return every != 0u && frame % every == 0u;
}

std::uint64_t Frame() {
    return frames().load(std::memory_order_relaxed);
}

void NoteFlip() {
    const auto frame = frames().fetch_add(1, std::memory_order_relaxed) + 1u;
    EndFrame(frame);
}

Found Lookup(std::uint64_t key, std::uint64_t frame) {
    Found found;
    auto& shard = shardOf(key);
    bool needsPrune = false;
    {
        std::shared_lock lock(shard.mutex);
        const auto at = shard.entries.find(key);
        if (at == shard.entries.end()) return found;
        const auto& entry = at->second;
        if (entry.poisonedUntil > frame) {
            found.poisoned = true;
            return found;
        }
        for (const auto& plan : entry.plans) {
            if (plan == nullptr || (plan->refusal != nullptr && plan->until <= frame)) {
                needsPrune = true;
                continue;
            }
            if (found.count < Ways) found.plans[found.count++] = plan;
        }
    }
    if (needsPrune) {
        found = {};
        std::lock_guard lock(shard.mutex);
        const auto at = shard.entries.find(key);
        if (at == shard.entries.end()) return found;
        auto& entry = at->second;
        if (entry.poisonedUntil > frame) {
            found.poisoned = true;
            return found;
        }
        for (std::size_t index = 0; index < entry.plans.size();) {
            auto& plan = entry.plans[index];
            if (plan == nullptr) {
                entry.plans[index] = std::move(entry.plans.back());
                entry.plans.pop_back();
                continue;
            }
            if (plan->refusal != nullptr && plan->until <= frame) {
                release(plan);
                entry.plans[index] = std::move(entry.plans.back());
                entry.plans.pop_back();
                continue;
            }
            if (found.count < Ways) found.plans[found.count++] = plan;
            ++index;
        }
    }
    if (found.count == 2u) {
        const auto a0 = found.plans[0]->lastAccess.load(std::memory_order_relaxed);
        const auto a1 = found.plans[1]->lastAccess.load(std::memory_order_relaxed);
        if (a1 > a0 || (a1 == a0 && found.plans[1]->used.load(std::memory_order_relaxed) > found.plans[0]->used.load(std::memory_order_relaxed))) {
            std::swap(found.plans[0], found.plans[1]);
        }
    } else if (found.count > 2u) {
        struct RankedPlan {
            std::uint64_t access = 0u;
            std::uint64_t used = 0u;
            std::shared_ptr<const Plan> plan;
        };
        std::array<RankedPlan, Ways> ranked{};
        for (std::size_t index = 0; index < found.count; ++index) {
            ranked[index] = {
                found.plans[index]->lastAccess.load(std::memory_order_relaxed),
                found.plans[index]->used.load(std::memory_order_relaxed),
                std::move(found.plans[index])};
        }
        std::sort(ranked.begin(), ranked.begin() + static_cast<std::ptrdiff_t>(found.count), [](const RankedPlan& left, const RankedPlan& right) {
            if (left.access != right.access) return left.access > right.access;
            return left.used > right.used;
        });
        for (std::size_t index = 0; index < found.count; ++index) {
            found.plans[index] = std::move(ranked[index].plan);
        }
    }
    return found;
}

void Touch(const Plan& plan, std::uint64_t frame) {
    plan.used.store(frame, std::memory_order_relaxed);
    plan.lastAccess.store(table().accessClock.fetch_add(1, std::memory_order_relaxed), std::memory_order_relaxed);
}

void Store(std::shared_ptr<const Plan> plan, std::uint64_t frame) {
    if (plan == nullptr || plan->key == 0u) return;
    if (plan->refusal == nullptr && overCap()) {
        sweep(frame, 1u);
        if (overCap()) {
            Note(Count::Refused);
            NoteRefusal("plan memory cap");
            return;
        }
    }
    auto& all = table();
    plan->used.store(frame, std::memory_order_relaxed);
    plan->lastAccess.store(all.accessClock.fetch_add(1, std::memory_order_relaxed), std::memory_order_relaxed);
    auto& shard = shardOf(plan->key);
    std::lock_guard lock(shard.mutex);
    auto& entry = shard.entries[plan->key];
    if (entry.poisonedUntil > frame) return;
    std::size_t way = Ways;
    if (plan->refusal != nullptr) {
        for (auto& held : entry.plans) {
            if (held != nullptr && held->refusal == nullptr) return;
        }
        for (auto& held : entry.plans) release(held);
        entry.plans.clear();
        all.plans.fetch_add(1, std::memory_order_relaxed);
        all.bytes.fetch_add(plan->bytes, std::memory_order_relaxed);
        entry.plans.push_back(std::move(plan));
        return;
    }
    for (std::size_t index = 0; index < entry.plans.size();) {
        if (entry.plans[index] == nullptr || entry.plans[index]->refusal != nullptr) {
            release(entry.plans[index]);
            entry.plans[index] = std::move(entry.plans.back());
            entry.plans.pop_back();
        } else {
            ++index;
        }
    }
    for (std::size_t index = 0; index < entry.plans.size() && way == Ways; ++index) {
        if (entry.plans[index] != nullptr && SameLists(*entry.plans[index], *plan)) {
            const auto& cur = *entry.plans[index];
            bool sameVar = cur.patchCount == plan->patchCount && cur.compared == plan->compared && cur.overlaps == plan->overlaps && cur.partialThreads == plan->partialThreads && cur.addresses.size() == plan->addresses.size();
            for (std::size_t a = 0; sameVar && a < cur.addresses.size(); ++a) {
                const auto& x = cur.addresses[a];
                const auto& y = plan->addresses[a];
                sameVar = x.position == y.position && x.keyMask == y.keyMask && x.learned.source == y.learned.source && ((x.learned.value ^ y.learned.value) & x.keyMask) == 0u;
            }
            for (std::size_t s = 0; sameVar && s < cur.stages.size(); ++s) {
                sameVar = cur.stages[s].program.vertexKey == plan->stages[s].program.vertexKey && cur.stages[s].slots == plan->stages[s].slots;
            }
            if (sameVar) way = index;
        }
    }
    if (way < entry.plans.size() && entry.plans[way] != nullptr) {
        const auto& cur = *entry.plans[way];
        bool liveSame = !cur.stages.empty() && cur.stages[0].program.result != nullptr && cur.layout.split == plan->layout.split && cur.layout.keys == plan->layout.keys && cur.targetUses.size() == plan->targetUses.size();
        for (std::size_t t = 0; liveSame && t < cur.targetUses.size(); ++t) {
            liveSame = cur.targetUses[t].write == plan->targetUses[t].write;
        }
        for (std::size_t s = 0; liveSame && s < cur.stages.size(); ++s) {
            const auto& x = cur.stages[s];
            const auto& y = plan->stages[s];
            liveSame = x.program.result == y.program.result && x.program.variant == y.program.variant && x.tableMap == y.tableMap && x.deferredImages.size() == y.deferredImages.size() && x.learn.owners.size() == y.learn.owners.size() && x.learn.storageWrittenVersion == y.learn.storageWrittenVersion && x.learn.imageSpans.size() == y.learn.imageSpans.size();
            for (std::size_t k = 0; liveSame && k < x.learn.owners.size(); ++k) {
                const auto curOwner = x.learn.owners[k].lock();
                const auto newOwner = y.learn.owners[k].lock();
                if (curOwner == nullptr || curOwner != newOwner) liveSame = false;
            }
        }
        if (liveSame) {
            for (std::size_t s = 0; s < cur.stages.size(); ++s) {
                cur.stages[s].learn.stamps.Store(plan->stages[s].learn.stamps.Load());
            }
            cur.used.store(frame, std::memory_order_relaxed);
            cur.lastAccess.store(all.accessClock.fetch_add(1, std::memory_order_relaxed), std::memory_order_relaxed);
            return;
        }
    }
    if (way < entry.plans.size()) {
        release(entry.plans[way]);
        Note(Count::Evicted);
        all.plans.fetch_add(1, std::memory_order_relaxed);
        all.bytes.fetch_add(plan->bytes, std::memory_order_relaxed);
        entry.plans[way] = std::move(plan);
        return;
    }
    if (entry.plans.size() < Ways) {
        all.plans.fetch_add(1, std::memory_order_relaxed);
        all.bytes.fetch_add(plan->bytes, std::memory_order_relaxed);
        entry.plans.push_back(std::move(plan));
        return;
    }
    way = 0;
    auto oldestFrame = entry.plans[0]->used.load(std::memory_order_relaxed);
    auto oldestAccess = entry.plans[0]->lastAccess.load(std::memory_order_relaxed);
    for (std::size_t index = 1; index < entry.plans.size(); ++index) {
        const auto curFrame = entry.plans[index]->used.load(std::memory_order_relaxed);
        const auto curAccess = entry.plans[index]->lastAccess.load(std::memory_order_relaxed);
        if (curFrame < oldestFrame || (curFrame == oldestFrame && curAccess < oldestAccess)) {
            way = index;
            oldestFrame = curFrame;
            oldestAccess = curAccess;
        }
    }
    release(entry.plans[way]);
    Note(Count::Evicted);
    all.plans.fetch_add(1, std::memory_order_relaxed);
    all.bytes.fetch_add(plan->bytes, std::memory_order_relaxed);
    entry.plans[way] = std::move(plan);
}

void Poison(std::uint64_t key, std::uint64_t frame) {
    auto& shard = shardOf(key);
    std::lock_guard lock(shard.mutex);
    auto& entry = shard.entries[key];
    for (auto& plan : entry.plans) release(plan);
    entry.plans.clear();
    entry.poisonedUntil = frame + PoisonFrames;
    Note(Count::Poisoned);
}

void EndFrame(std::uint64_t frame) {
    sweep(frame, IdleFrames);
}

void Clear() {
    for (auto& shard : table().shards) {
        std::lock_guard lock(shard.mutex);
        for (auto& [key, entry] : shard.entries) {
            for (auto& plan : entry.plans) release(plan);
        }
        shard.entries.clear();
    }
}

std::size_t PlanCount() {
    return table().plans.load(std::memory_order_relaxed);
}

std::size_t PlanBytes() {
    return table().bytes.load(std::memory_order_relaxed);
}

std::size_t EstimateBytes(const Plan& plan) {
    std::size_t bytes = sizeof(Plan) + plan.compared.size() * sizeof(std::pair<std::uint32_t, PatchWord>) + plan.addresses.size() * sizeof(AddressWord) + plan.overlaps.size() * sizeof(std::uint32_t) + plan.targetUses.size() * sizeof(GuestUse) + plan.layout.bindings.size() * sizeof(Bindings::Binding) + (plan.layout.keys[0].size() + plan.layout.keys[1].size()) * sizeof(std::uint32_t);
    for (const auto& stage : plan.stages) {
        bytes += sizeof(PlanStage) + stage.slots.size() * sizeof(std::uint32_t) + stage.deferredImages.size() * sizeof(Heap::DeferredImage);
        bytes += stage.learn.owners.size() * sizeof(std::weak_ptr<const void>) + (stage.learn.imageUses.size() + stage.learn.tableUses.size()) * sizeof(Heap::ImageUse) + stage.learn.imageSpans.size() * sizeof(Heap::Span);
        bytes += (stage.deferredImageIndex.size() + stage.deferredUseIndex.size()) * sizeof(std::uint16_t);
        bytes += stage.program.vertexAttributes.size() * sizeof(ShaderRecompiler::VertexAttribute) + stage.program.words.pushConstants.size();
        for (const auto& [position, words] : stage.program.words.bindings) bytes += sizeof(position) + words.size() * sizeof(std::uint32_t);
    }
    return bytes;
}

bool SameLists(const Plan& left, const Plan& right) {
    if (left.stages.size() != right.stages.size() || left.dispatch != right.dispatch) return false;
    for (std::size_t index = 0; index < left.stages.size(); ++index) {
        const auto& a = left.stages[index].program.readList;
        const auto& b = right.stages[index].program.readList;
        if (a == b) continue;
        if (a == nullptr || b == nullptr || a->shape == nullptr || a->shape != b->shape || a->signature != b->signature) return false;
    }
    return true;
}

Miss MissOf(ReadLists::Outcome outcome) {
    switch (outcome) {
        case ReadLists::Outcome::Hit: return Miss::None;
        case ReadLists::Outcome::KeyChanged: return Miss::KeyChanged;
        case ReadLists::Outcome::ImageMoved: return Miss::ImageMoved;
        case ReadLists::Outcome::GpuOwned: return Miss::GpuOwned;
        case ReadLists::Outcome::Unreadable: return Miss::Unreadable;
        case ReadLists::Outcome::ShortUserData: return Miss::ShortUserData;
        default: return Miss::Unsafe;
    }
}

bool IndirectEnabled() {
    static const bool on = [] {
        const char* value = std::getenv("APS5_RECODE_INDIRECT_PLANS");
        return value == nullptr || *value == '\0' || std::strcmp(value, "0") != 0;
    }();
    return on;
}

bool IsIndirectDraw(const Operation& operation) {
    return IsDraw(operation.kind) && (operation.draw.indirect || operation.kind == OpKind::DrawIndirect);
}

Miss Gate(const Operation& operation, std::size_t patchWords, bool indirectPlans) {
    if (!IsDraw(operation.kind) && !IsDispatch(operation.kind)) return Miss::Sync;
    if (!indirectPlans && IsIndirectDraw(operation)) return Miss::GpuWritten;
    if (!operation.structure.Present() || patchWords == 0u || patchWords != operation.structure.patchCount) return Miss::Unplanned;
    return Miss::None;
}

Miss Replay(const Plan& plan, const Live& live, ResolvedDraw& out, Check& check, bool* targetsMoved) try {
    const auto fail = [&](Check failed) {
        check = failed;
        return Miss::Check;
    };
    if (targetsMoved != nullptr) *targetsMoved = false;
    if (plan.refusal != nullptr || live.operation == nullptr || live.shader == nullptr || live.lookup == nullptr || live.bufferUses == nullptr) return Miss::Unplanned;
    const auto& operation = *live.operation;
    if (plan.patchCount != live.patch.size()) return fail(Check::Patch);
    for (const auto& [position, word] : plan.compared) {
        if (position >= live.patch.size() || !(live.patch[position] == word)) return fail(Check::Patch);
    }
    bool differs = false;
    for (const auto& address : plan.addresses) {
        if (address.position >= live.patch.size()) return fail(Check::Patch);
        const auto& word = live.patch[address.position];
        if (word.source != address.learned.source || ((word.value ^ address.learned.value) & address.keyMask) != 0u) return fail(Check::TargetBits);
        differs = differs || word.value != address.learned.value;
    }
    Deltas deltas{};
    bool moved = false;
    if (differs) {
        for (std::size_t index = 0; index < TargetBases; ++index) {
            const auto& base = plan.bases[index];
            if (base.low == NoWord && base.high == NoWord) continue;
            const auto now = combined(live.patch, base);
            if ((now < KeyedAddressBytes) != (base.learned < KeyedAddressBytes)) return fail(Check::TargetBits);
            deltas[index] = now - base.learned;
            moved = moved || deltas[index] != 0u;
        }
        const auto inPlace = [&](std::size_t read, std::size_t write) { return (combined(live.patch, plan.bases[read]) == combined(live.patch, plan.bases[write])) == (plan.bases[read].learned == plan.bases[write].learned); };
        if (!inPlace(DepthRead, DepthWrite) || !inPlace(StencilRead, StencilWrite)) return fail(Check::TargetBits);
    }
    std::shared_ptr<Graphics::State> movedState;
    if (moved && !plan.dispatch) {
        if (plan.state == nullptr) return Miss::Unplanned;
        movedState = std::make_shared<Graphics::State>(*plan.state);
        if (!relocate(*movedState, deltas) || !reachable(*movedState, deltas)) return fail(Check::TargetMemory);
    }
    const auto stageCount = plan.stages.size();
    struct ReplayScratch {
        std::vector<std::vector<std::uint32_t>> userData;
        std::vector<ShaderRecompiler::ShaderVertexStageInfo> vertices;
        std::vector<Graphics::DecodeRead> reads;
        ReadLists::RunState runState;
        std::vector<StageProgram> programs;
        std::array<std::vector<Heap::ImageUse>, 8> movedImageUses{};
        std::vector<std::pair<std::uint64_t, std::uint64_t>> held;
        std::vector<std::uint32_t> pattern;
    };
    static FastTls<ReplayScratch> scratchTls;
    auto& scratch = scratchTls.Get();
    auto& userData = scratch.userData;
    auto& vertices = scratch.vertices;
    auto& reads = scratch.reads;
    auto& runState = scratch.runState;
    if (userData.size() < stageCount) userData.resize(stageCount);
    if (vertices.size() < stageCount) vertices.resize(stageCount);
    out = ResolvedDraw{operation, {}, {}, true};
    const auto& shader = *live.shader;
    for (std::size_t index = 0; index < stageCount; ++index) {
        const auto& source = plan.stages[index].source;
        const auto snapshot = live.lookup(live.registry, source.address, source.type);
        if (snapshot == nullptr || snapshot != source.snapshot) return fail(Check::Program);
        if (source.compute && (DriverDetail::SkippedShader(source.address) || DriverDetail::RefusedDispatch(source.address))) return fail(Check::Program);
        auto& words = userData[index];
        words.clear();
        std::uint32_t count = 0;
        if (source.compute) {
            count = (DriverDetail::readRegister(shader, source.resourceRegister) >> 1u) & 0x1fu;
        } else if (!source.nullPixel) {
            const auto resources = DriverDetail::readUserData(shader, source.resourceRegister);
            count = ((resources >> 1u) & 0x1fu) | (((resources >> 27u) & 1u) << 5u);
        }
        if (count > 32u) return fail(Check::UserData);
        for (std::uint32_t word = 0; word < count; ++word) words.push_back(DriverDetail::readUserData(shader, source.userDataBase + word));
        if (index == 0u && !plan.dispatch && plan.stages[index].program.result != nullptr) out.offsets = OffsetsOf(*plan.stages[index].program.result, words, 8u - source.hiddenUserWords, source.userDataBase, 0u);
        if (!source.decodesVertex) continue;
        vertices[index] = DriverDetail::DecodeOrderedVertexStageInfo(snapshot->header, snapshot->headerAddress, words, reads, source.hiddenUserWords);
        for (const auto& read : reads) {
            if (read.address != 0u && read.size != 0u) out.decodeReads.emplace_back(read.address, static_cast<std::uint64_t>(read.size));
        }
        if (VertexFormatHash(vertices[index]) != plan.stages[index].program.vertexKey) return fail(Check::Vertex);
    }
    auto& programs = scratch.programs;
    programs.clear();
    programs.resize(stageCount);
    std::array<bool, 8> stageMovedImage{};
    for (std::size_t index = 0; index < stageCount; ++index) {
        const auto& stage = plan.stages[index];
        const auto& learned = stage.program;
        if (learned.readList == nullptr) return Miss::Unplanned;
        const auto& list = *learned.readList;
        if (list.registeredImages && list.allocationsGeneration != live.allocationsGeneration) return Miss::Allocations;
        if (live.cache != nullptr) *live.cache = {};
        const bool allowImageMove = stage.allDirectImagesDeferred;
        if (const auto outcome = ReadLists::Run(list, userData[index], live.reader, runState, allowImageMove); outcome != ReadLists::Outcome::Hit) return MissOf(outcome);
        auto& program = programs[index];
        TakeReadList(list, runState, program, out.decodeReads);
        if (runState.changed && learned.capture != nullptr) {
            if (program.capture->snapshot.samplers != learned.capture->snapshot.samplers) return fail(Check::Slots);
            if (!runState.imageMoved) {
                if (program.capture->snapshot.images != learned.capture->snapshot.images) return fail(Check::Slots);
            } else {
                const auto& curImages = program.capture->snapshot.images;
                const auto& oldImages = learned.capture->snapshot.images;
                if (curImages.size() != oldImages.size()) return fail(Check::Slots);
                for (std::size_t img = 0; img < curImages.size(); ++img) {
                    if (curImages[img] == oldImages[img]) continue;
                    const bool tracked = std::ranges::any_of(stage.deferredImageIndex, [&](std::uint16_t mapped) { return mapped == img; });
                    if (!tracked) return fail(Check::Slots);
                    if ((curImages[img].dwords[1] & ~0xffu) != (oldImages[img].dwords[1] & ~0xffu)) return fail(Check::Slots);
                    for (std::size_t w = 2u; w < 8u; ++w) {
                        if (curImages[img].dwords[w] != oldImages[img].dwords[w]) return fail(Check::Slots);
                    }
                    const bool curNull = curImages[img].dwords[0] == 0u && (curImages[img].dwords[1] & 0xffu) == 0u;
                    const bool oldNull = oldImages[img].dwords[0] == 0u && (oldImages[img].dwords[1] & 0xffu) == 0u;
                    if (curNull != oldNull) return fail(Check::Slots);
                }
                stageMovedImage[index] = true;
            }
        }
        program.stage = learned.stage;
        program.codeAddress = learned.codeAddress;
        program.pushOffset = learned.pushOffset;
        program.readList = learned.readList;
        program.vertexKey = learned.vertexKey;
        program.vertexAttributes = learned.vertexAttributes;
        FormGpuKeys(program, userData[index]);
        if (plan.stages[index].source.decodesVertex) {
            const auto& vertex = vertices[index];
            for (auto& attribute : program.vertexAttributes) {
                if (attribute.location >= vertex.resources.size()) return fail(Check::Vertex);
                attribute.resource = vertex.resources[attribute.location];
            }
        }
    }
    if (plan.dispatch) {
        if (!plan.compute.has_value()) return Miss::Unplanned;
        auto compute = *plan.compute;
        ApplyPartialThreads(compute, operation.dispatch, shader);
        if (compute.partialThreads != plan.partialThreads) return fail(Check::PartialThreads);
        const auto& facts = operation.dispatch;
        if (facts.indirect) {
            if (facts.indirectAddress != 0u) out.uses.push_back({facts.indirectAddress, 3u * sizeof(std::uint32_t), false});
            else out.complete = false;
        }
    } else {
        const auto& facts = operation.draw;
        if (facts.indexed && facts.indexAddress != 0u) out.uses.push_back({facts.indexAddress, static_cast<std::uint64_t>(facts.indexCount) * facts.indexSize, false});
        if (facts.indirect) {
            if (facts.indirectAddress != 0u && facts.indirectBytes != 0u) out.uses.push_back({facts.indirectAddress, facts.indirectBytes, false});
            else out.complete = false;
            if (facts.countAddress != 0u) out.uses.push_back({facts.countAddress, sizeof(std::uint32_t), false});
        }
    }
    for (const auto& [address, size] : out.decodeReads) {
        if (address != 0u && size != 0u) out.uses.push_back({address, size, false});
    }
    if (!plan.dispatch) {
        out.targetBegin = out.uses.size();
        if (movedState != nullptr) {
            TargetUses(*movedState, out.uses);
            out.state = std::move(movedState);
        } else {
            out.uses.insert(out.uses.end(), plan.targetUses.begin(), plan.targetUses.end());
            out.state = plan.state;
        }
        out.targetEnd = out.uses.size();
    }
    std::size_t imageCount = 0;
    std::size_t tableUseCount = 0;
    auto& movedImageUses = scratch.movedImageUses;
    for (std::size_t i = 0; i < movedImageUses.size(); ++i) movedImageUses[i].clear();
    out.stages.reserve(stageCount);
    for (std::size_t index = 0; index < stageCount; ++index) {
        const auto& stage = plan.stages[index];
        const auto& learn = stage.learn;
        if (!learn.imageSpans.empty()) {
            if (learn.storageWrittenVersion != live.storageWrittenVersion) return fail(Check::Images);
            const auto stamps = learn.stamps.Load();
            if (live.now.shared != stamps.shared || live.now.images != stamps.images) {
                for (const auto& span : learn.imageSpans) {
                    if (Events::Shared().ChangedSince(span.address, span.bytes, stamps.shared) || Events::Images().ChangedSince(span.address, span.bytes, stamps.images)) return fail(Check::Images);
                }
            }
        }
        std::vector<std::shared_ptr<const void>> owners;
        owners.reserve(learn.owners.size());
        for (const auto& weak : learn.owners) {
            auto owner = weak.lock();
            if (owner == nullptr) return fail(Check::Owners);
            owners.push_back(std::move(owner));
        }
        auto& program = programs[index];
        std::vector<KnownBufferMemo> knownMemo;
        live.bufferUses(program.variant, program.capture->plan, program.capture->snapshot, out.uses, &knownMemo);
        std::vector<Heap::DeferredImage> deferred = stage.deferredImages;
        if (index < stageMovedImage.size() && stageMovedImage[index]) {
            movedImageUses[index] = learn.imageUses;
            const auto& curImages = program.capture->snapshot.images;
            if (deferred.size() != stage.deferredImageIndex.size() || deferred.size() != stage.deferredUseIndex.size()) return fail(Check::Slots);
            for (std::size_t k = 0; k < deferred.size(); ++k) {
                const auto imgIdx = stage.deferredImageIndex[k];
                const auto useIdx = stage.deferredUseIndex[k];
                if (imgIdx >= curImages.size() || useIdx >= movedImageUses[index].size()) return fail(Check::Slots);
                const auto& dwords = curImages[imgIdx].dwords;
                if (deferred[k].request.words[0] == dwords[0] && (deferred[k].request.words[1] & 0xffu) == (dwords[1] & 0xffu)) continue;
                deferred[k].request.words[0] = dwords[0];
                deferred[k].request.words[1] = (deferred[k].request.words[1] & 0xffffff00u) | (dwords[1] & 0xffu);
                const auto curBase = Graphics::DecodeTextureResource(deferred[k].request.words).baseAddress;
                if (curBase == 0u) return fail(Check::Slots);
                movedImageUses[index][useIdx].memory.address = curBase;
            }
        }
        ResolvedStage resolved{std::move(program), stage.slots, stage.tableMap, std::move(owners), std::move(deferred), std::move(knownMemo)};
        if (resolved.tableMap != nullptr && !stage.cpuTableMap) {
            if (auto* table = GpuImages::Installed(); table != nullptr && resolved.program.variant != nullptr && resolved.program.capture != nullptr) {
                table->Register(GpuImages::UsesOf(resolved.program.variant->info, resolved.program.capture->snapshot));
            }
        }
        std::string reason;
        if (!PatchSlots(*resolved.program.result, resolved.slots, resolved.program.words, reason)) return fail(Check::Slots);
        imageCount += learn.imageUses.size();
        tableUseCount += learn.tableUses.size();
        out.stages.push_back(std::move(resolved));
    }
    out.imageBegin = out.uses.size();
    out.uses.reserve(out.uses.size() + tableUseCount + imageCount);
    if (tableUseCount != 0u) {
        auto& held = scratch.held;
        held.clear();
        if (!plan.dispatch) {
            for (auto idx = out.targetBegin; idx < out.targetEnd; ++idx) held.emplace_back(out.uses[idx].address, out.uses[idx].address + out.uses[idx].size);
        }
        for (const auto& stage : plan.stages) {
            for (const auto& use : stage.learn.tableUses) {
                const auto useBegin = use.memory.address;
                const auto useEnd = useBegin + use.memory.bytes;
                bool overlapsHeld = false;
                for (const auto& [hBegin, hEnd] : held) {
                    if (useBegin < hEnd && hBegin < useEnd) {
                        overlapsHeld = true;
                        break;
                    }
                }
                if (!overlapsHeld) {
                    out.uses.push_back({useBegin, use.memory.bytes, use.write});
                } else {
                    for (const auto& [begin, end] : Tables::Outside({useBegin, useEnd}, held)) out.uses.push_back({begin, end - begin, use.write});
                }
            }
        }
    }
    for (std::size_t index = 0; index < stageCount; ++index) {
        const auto& usesVec = (index < stageMovedImage.size() && stageMovedImage[index]) ? movedImageUses[index] : plan.stages[index].learn.imageUses;
        for (const auto& use : usesVec) out.uses.push_back({use.memory.address, use.memory.bytes, use.write});
    }
    if (!plan.dispatch) {
        auto& pattern = scratch.pattern;
        OverlapPattern(out, pattern);
        if (pattern != plan.overlaps) return Miss::TargetOverlap;
    }
    out.layout = plan.layout;
    if (targetsMoved != nullptr) *targetsMoved = moved && !plan.dispatch;
    return Miss::None;
} catch (const std::exception&) {
    check = Check::Threw;
    return Miss::Check;
}

bool CoversReads(std::span<const std::pair<std::uint64_t, std::uint64_t>> held, std::span<const std::pair<std::uint64_t, std::uint64_t>> wanted) {
    std::vector<std::pair<std::uint64_t, std::uint64_t>> spans;
    spans.reserve(held.size());
    for (const auto& [address, bytes] : held) {
        if (bytes != 0u) spans.emplace_back(address, address + bytes);
    }
    std::ranges::sort(spans);
    std::size_t kept = 0;
    for (const auto& span : spans) {
        if (kept != 0u && span.first <= spans[kept - 1u].second) spans[kept - 1u].second = std::max(spans[kept - 1u].second, span.second);
        else spans[kept++] = span;
    }
    spans.resize(kept);
    return std::ranges::all_of(wanted, [&](const auto& read) {
        if (read.second == 0u) return true;
        const auto after = std::ranges::upper_bound(spans, read.first, {}, &std::pair<std::uint64_t, std::uint64_t>::first);
        return after != spans.begin() && read.first + read.second <= std::prev(after)->second;
    });
}

std::string Difference(const ResolvedDraw& replayed, const ResolvedDraw& full) {
    if (replayed.stages.size() != full.stages.size()) return "stage count";
    for (std::size_t index = 0; index < replayed.stages.size(); ++index) {
        if (const auto* what = stageDifference(replayed.stages[index], full.stages[index]); what != nullptr) return "stage " + std::to_string(index) + " " + what;
    }
    if (!CoversReads(replayed.decodeReads, full.decodeReads)) return "decode reads";
    if (replayed.targetBegin != full.targetBegin || replayed.targetEnd != full.targetEnd) return "target range";
    if (replayed.imageBegin != full.imageBegin) return "image range";
    if (replayed.uses.size() != full.uses.size()) return "use count";
    for (std::size_t index = 0; index < replayed.uses.size(); ++index) {
        if (replayed.uses[index] == full.uses[index]) continue;
        const bool target = index >= full.targetBegin && index < full.targetEnd;
        return std::string(target ? "target use " : index >= full.imageBegin ? "image use " : "buffer use ") + std::to_string(index);
    }
    if (replayed.complete != full.complete) return "completeness";
    if (replayed.layout.split != full.layout.split || replayed.layout.keys != full.layout.keys || replayed.layout.bindings.size() != full.layout.bindings.size()) return "binding layout";
    if ((replayed.state == nullptr) != (full.state == nullptr)) return "state presence";
    if (replayed.state != nullptr && replayed.state != full.state) {
        const auto& left = *replayed.state;
        const auto& right = *full.state;
        if (left.colors != right.colors) return "colour targets";
        if (left.hasColorTarget != right.hasColorTarget || (left.hasColorTarget && !(left.color == right.color))) return "first colour target";
        if (left.depth != right.depth) return "depth target";
        if (left.renderExtent.width != right.renderExtent.width || left.renderExtent.height != right.renderExtent.height || left.renderLayers != right.renderLayers) return "render extent";
        if (left.samples != right.samples || left.depthTest != right.depthTest || left.depthWrite != right.depthWrite || left.stencilTest != right.stencilTest || left.blends.size() != right.blends.size()) return "target state";
        if (left.scissor.offset.x != right.scissor.offset.x || left.scissor.offset.y != right.scissor.offset.y || left.scissor.extent.width != right.scissor.extent.width || left.scissor.extent.height != right.scissor.extent.height) return "scissor";
    }
    return {};
}

void Note(Miss miss) {
    auto& all = counters();
    all.misses[static_cast<std::size_t>(miss)].fetch_add(1, std::memory_order_relaxed);
    all.total[static_cast<std::size_t>(miss)].fetch_add(1, std::memory_order_relaxed);
}

void NoteCheck(Check check) {
    counters().checks[static_cast<std::size_t>(check)].fetch_add(1, std::memory_order_relaxed);
}

void Note(Count count, std::uint64_t amount) {
    counters().counts[static_cast<std::size_t>(count)].fetch_add(amount, std::memory_order_relaxed);
}

void NoteRefusal(const char* reason) {
    auto& all = counters();
    std::lock_guard lock(all.reasonMutex);
    if (all.reasons.size() < 32u || all.reasons.contains(reason)) all.reasons[reason]++;
}

std::uint64_t Counted(Miss miss) {
    return counters().total[static_cast<std::size_t>(miss)].load(std::memory_order_relaxed);
}

std::uint64_t Counted(Count count) {
    return counters().counts[static_cast<std::size_t>(count)].load(std::memory_order_relaxed);
}

std::string CensusText() {
    if (!Enabled()) return {};
    auto& all = counters();
    std::array<std::uint64_t, Misses> misses{};
    std::array<std::uint64_t, Checks> checks{};
    std::array<std::uint64_t, Counts> counts{};
    std::uint64_t attempts = 0;
    for (std::size_t index = 0; index < Misses; ++index) {
        misses[index] = all.misses[index].exchange(0, std::memory_order_relaxed);
        if (index != static_cast<std::size_t>(Miss::Sync)) attempts += misses[index];
    }
    for (std::size_t index = 0; index < Checks; ++index) checks[index] = all.checks[index].exchange(0, std::memory_order_relaxed);
    for (std::size_t index = 0; index < Counts; ++index) counts[index] = all.counts[index].exchange(0, std::memory_order_relaxed);
    const auto at = [&](Miss miss) { return static_cast<unsigned long long>(misses[static_cast<std::size_t>(miss)]); };
    const auto checked = [&](Check value) { return static_cast<unsigned long long>(checks[static_cast<std::size_t>(value)]); };
    const auto counted = [&](Count value) { return static_cast<unsigned long long>(counts[static_cast<std::size_t>(value)]); };
    const auto hits = misses[static_cast<std::size_t>(Miss::None)];
    char text[1536];
    std::snprintf(text, sizeof(text), "; plans: %llu draws and dispatches, %llu replayed (%.1f %%, %llu with moved targets); misses: no plan %llu, read list key changed %llu, image moved %llu, GPU-owned %llu, unreadable %llu, unsafe %llu, short user data %llu, allocations %llu, failed check %llu (patch %llu, target bits %llu, target memory %llu, program %llu, user data %llu, vertex %llu, partial threads %llu, images %llu, owners %llu, slots %llu, threw %llu), target overlap %llu, GPU-written %llu, poisoned %llu, verify frame %llu, unplanned %llu; sync %llu; learned %llu, refused %llu, evicted %llu, poisoned %llu, held %zu (%.1f MiB); verify compared %llu, mismatched %llu",
        static_cast<unsigned long long>(attempts), static_cast<unsigned long long>(hits), attempts == 0u ? 0.0 : 100.0 * static_cast<double>(hits) / static_cast<double>(attempts), counted(Count::TargetsMoved), at(Miss::NoPlan), at(Miss::KeyChanged), at(Miss::ImageMoved), at(Miss::GpuOwned), at(Miss::Unreadable), at(Miss::Unsafe), at(Miss::ShortUserData), at(Miss::Allocations), at(Miss::Check),
        checked(Check::Patch), checked(Check::TargetBits), checked(Check::TargetMemory), checked(Check::Program), checked(Check::UserData), checked(Check::Vertex), checked(Check::PartialThreads), checked(Check::Images), checked(Check::Owners), checked(Check::Slots), checked(Check::Threw), at(Miss::TargetOverlap), at(Miss::GpuWritten), at(Miss::Poisoned), at(Miss::VerifyFrame), at(Miss::Unplanned), at(Miss::Sync),
        counted(Count::Learned), counted(Count::Refused), counted(Count::Evicted), counted(Count::Poisoned), PlanCount(), static_cast<double>(PlanBytes()) / 1048576.0, counted(Count::VerifyCompared), counted(Count::VerifyMismatches));
    std::string line = text;
    std::snprintf(text, sizeof(text), "; indirect draws planned %llu, replayed %llu, missed %llu", counted(Count::IndirectLearned), counted(Count::IndirectReplayed), counted(Count::IndirectMissed));
    line += text;
    std::vector<std::pair<std::uint64_t, std::string>> reasons;
    {
        std::lock_guard lock(all.reasonMutex);
        for (const auto& [reason, count] : all.reasons) reasons.emplace_back(count, reason);
        all.reasons.clear();
    }
    std::sort(reasons.begin(), reasons.end(), std::greater<>());
    for (std::size_t index = 0; index < reasons.size() && index < 4u; ++index) line += (index == 0u ? "; refusals: " : ", ") + reasons[index].second + " " + std::to_string(reasons[index].first);
    return line;
}

}
