#include "prx/libSceAgcDriver/Unified/include/GpuImages.hpp"
#include "prx/libSceAgcDriver/Graphics/include/Context.hpp"
#include "prx/libSceAgcDriver/Graphics/include/Recorder.hpp"
#include "prx/libSceAgcDriver/Graphics/include/Resources.hpp"
#include "prx/libSceAgcDriver/Unified/include/Downgrades.hpp"
#include "prx/libSceAgcDriver/Unified/include/Heap.hpp"
#include "prx/libSceAgcDriver/Unified/include/ResidencyService.hpp"
#include "IntermediateRepresentation/IrProgram.hpp"
#include "Optimization/ResourceMaterializer.hpp"
#include <algorithm>
#include <bit>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string_view>
#include <utility>

namespace AgcDriver::Unified::GpuImages {

namespace {

namespace Abi = ShaderRecompiler::DeviceImageTableAbi;
namespace Bindless = ShaderRecompiler::BindlessImageAbi;
using Materializer = ShaderRecompiler::ResourceMaterializer;

constexpr VkBufferUsageFlags DeviceUsage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT;
constexpr std::size_t UpdateBufferBytes = 65536u;
constexpr std::uint32_t MinSeenSlots = 4096u;

std::size_t ringWords(std::uint32_t capacity) {
    return Abi::RingRecordsWord + static_cast<std::size_t>(capacity) * Abi::RecordWords;
}

std::atomic<DeviceTable*>& installed() {
    static std::atomic<DeviceTable*> table{nullptr};
    return table;
}

}

struct DeviceTable::Rings {
    std::mutex mutex;
    std::uint32_t capacity = 0;
    std::vector<std::shared_ptr<Graphics::Buffer>> free;
    std::vector<Graphics::DeviceImageMiss> misses;
    std::uint64_t drained = 0;
    std::uint64_t written = 0;
    std::uint64_t dropped = 0;
    bool clearSeen = false;
    std::vector<std::uint32_t> used;
    std::uint64_t usedLayout = 0;
    bool usedReady = false;
};

Settings ParseSettings(const char* enabled, const char* stages, const char* programs) {
    Settings settings;
    settings.enabled = enabled != nullptr && std::string_view(enabled) == "1";
    settings.graphics = stages != nullptr && std::string_view(stages) == "all";
    if (programs != nullptr) settings.programs = programs;
    return settings;
}

const Settings& Current() {
    static const Settings settings = ParseSettings(std::getenv("APS5_RECODE_GPU_IMAGE_TABLE"), std::getenv("APS5_RECODE_GPU_IMAGE_TABLE_STAGES"), std::getenv("APS5_RECODE_GPU_IMAGE_TABLE_PROGRAMS"));
    return settings;
}

bool Lowers(const Settings& settings, ShaderRecompiler::ShaderStage stage, std::uint64_t programHash) {
    if (!settings.enabled) return false;
    if (stage != ShaderRecompiler::ShaderStage::Compute && !settings.graphics) return false;
    if (stage == ShaderRecompiler::ShaderStage::Mesh) return false;
    return settings.programs.empty() || Downgrades::ListedHash(settings.programs, programHash);
}

void Apply(ShaderRecompiler::RecompileRequest& request, std::uint64_t codeAddress) {
    const auto& settings = Current();
    if (!settings.enabled || !request.target.directResources || Installed() == nullptr) return;
    if (Lowers(settings, request.shader.stage, Downgrades::ProgramHash(codeAddress))) request.target.bindlessImages = true;
}

bool Served(const ShaderRecompiler::RecompileResult* result, const ShaderRecompiler::CompiledShaderInfo& compiled) {
    return result != nullptr && result->bindlessHeap && Materializer::BindlessServesTables(compiled.info, compiled.stage);
}

bool RequestsFor(const Key& key, KeyRequests& out, std::string& refusal) {
    out = {};
    const auto id = static_cast<std::uint64_t>(key[Abi::InterfaceWord]) | (static_cast<std::uint64_t>(key[Abi::InterfaceWord + 1u]) << 32u);
    const auto found = Materializer::FindBindlessInterface(id);
    if (found == nullptr) {
        refusal = "no registered image interface";
        return false;
    }
    ShaderRecompiler::DescriptorValue descriptor;
    descriptor.dwordCount = Abi::DescriptorWords;
    std::copy_n(key.begin(), Abi::DescriptorWords, descriptor.dwords.begin());
    const auto match = Materializer::TryRuntimeImageMode(found->image, descriptor, found->modes);
    if (!match.mode.has_value() || *match.mode >= found->modes.size()) {
        refusal = "no runtime mode";
        return false;
    }
    const auto& mode = found->modes[*match.mode];
    out.mode = *match.mode;
    if (mode.constantSwizzle) {
        out.settled = true;
        return true;
    }
    if (found->image.resourceClass != ShaderRecompiler::ImageResourceClass::Sampled) {
        refusal = "storage image";
        return false;
    }
    if (mode.dimension == ShaderRecompiler::RdnaImageDimension::Dim2DMsaa || mode.dimension == ShaderRecompiler::RdnaImageDimension::Dim2DMsaaArray) {
        refusal = "multisampled image";
        return false;
    }
    if ((mode.emulatedCompare & ShaderRecompiler::EmulatedCompare::Enabled) != 0u) {
        refusal = "emulated compare";
        return false;
    }
    const auto kind = static_cast<std::uint32_t>(ShaderRecompiler::DescriptorBindingForImage(mode));
    if (kind < Heap::FirstImageKind || kind > Heap::LastSampledKind) {
        refusal = "not a sampled kind";
        return false;
    }
    out.image.kind = kind;
    std::copy_n(key.begin(), Abi::DescriptorWords, out.image.words.begin());
    if (mode.conversionFormat != ShaderRecompiler::IrBufferFormat::Invalid || mode.depthBits) out.image.words[3] = (out.image.words[3] & ~0xfffu) | ShaderRecompiler::ShaderImageIdentitySwizzle;
    if (Heap::NullImageWords(out.image.words)) out.image.flags = Heap::RequestFlag::Inactive;
    const auto samplerClass = key[Abi::SamplerClassWord];
    if (samplerClass == Bindless::NoSamplerClass) return true;
    if (samplerClass != Bindless::TableSamplerClass && samplerClass != Bindless::DirectSamplerClass) {
        refusal = "unknown sampler class";
        return false;
    }
    out.sampled = true;
    out.sampler.kind = Heap::SamplerKind;
    out.sampler.flags = Heap::RequestFlag::Sampler;
    std::copy_n(key.begin() + Abi::SamplerWord, Abi::SamplerWords, out.sampler.words.begin());
    if (samplerClass == Bindless::TableSamplerClass) {
        if ((out.sampler.words[0] & (1u << 15u)) != 0u) {
            refusal = "unnormalized table sampler";
            return false;
        }
        if (const auto reduction = (out.sampler.words[0] >> 29u) & 3u; reduction == 1u || reduction == 2u) {
            refusal = "reducing table sampler";
            return false;
        }
    }
    if (mode.depthCompare) out.sampler.flags |= Heap::RequestFlag::Compare;
    if (Materializer::RequiresPointSampler(mode)) {
        out.sampler.words[2] = Heap::PointFilterWord(out.sampler.words[2]);
        out.sampler.flags |= Heap::RequestFlag::Point;
    }
    return true;
}

std::vector<Use> UsesOf(const ShaderRecompiler::CompiledShaderInfo& compiled, const ShaderRecompiler::ResourceSnapshot& snapshot) {
    std::vector<Use> uses;
    const auto& info = compiled.info;
    for (std::uint32_t resource = 0; resource < info.images.size(); ++resource) {
        if (!Materializer::BindlessImage(info, compiled.stage, resource)) continue;
        const auto id = Materializer::BindlessInterfaceId(info.images[resource], info.runtimeImageModes[resource]);
        for (const auto& pair : info.sampledPairs) {
            if (pair.image != resource || pair.sampler >= info.samplers.size() || info.samplers[pair.sampler].table != ShaderRecompiler::NoTable) continue;
            Use use{id, Bindless::DirectSamplerClass, {}};
            if (pair.sampler < snapshot.samplers.size()) std::copy_n(snapshot.samplers[pair.sampler].dwords.begin(), use.sampler.size(), use.sampler.begin());
            uses.push_back(use);
        }
        if (!info.images[resource].sampledOnly) uses.push_back({id, Bindless::NoSamplerClass, {}});
    }
    std::ranges::sort(uses);
    uses.erase(std::unique(uses.begin(), uses.end()), uses.end());
    return uses;
}

std::size_t Primer::WordsHash::operator()(const std::array<std::uint32_t, 8>& words) const {
    std::uint64_t hash = 0xcbf29ce484222325ull;
    for (const auto word : words) hash = (hash ^ word) * 0x100000001b3ull;
    return static_cast<std::size_t>(hash);
}

void Primer::Note(const std::array<std::uint32_t, 8>& words) {
    if (Heap::NullImageWords(words)) return;
    std::array<std::uint32_t, 8> masked{};
    for (std::uint32_t word = 0; word < masked.size(); ++word) masked[word] = Bindless::MaskedDescriptorWord(word, words[word]);
    std::lock_guard lock(mutex);
    if (!seen.insert(masked).second) return;
    log.push_back(masked);
    while (log.size() > bound) {
        seen.erase(log.front());
        log.pop_front();
        ++first;
    }
}

std::uint64_t Primer::End() const {
    std::lock_guard lock(mutex);
    return first + log.size();
}

std::uint64_t Primer::Begin() const {
    std::lock_guard lock(mutex);
    return first;
}

std::vector<std::array<std::uint32_t, 8>> Primer::Since(std::uint64_t from, std::size_t limit, std::uint64_t& next) const {
    std::lock_guard lock(mutex);
    std::vector<std::array<std::uint32_t, 8>> out;
    auto at = std::max(from, first);
    const auto end = first + log.size();
    while (at < end && out.size() < limit) out.push_back(log[static_cast<std::size_t>(at++ - first)]);
    next = at;
    return out;
}

Primer& SharedPrimer() {
    static Primer primer;
    return primer;
}

void NoteDescriptor(const std::array<std::uint32_t, 8>& words) {
    if (!Current().enabled) return;
    SharedPrimer().Note(words);
}

std::size_t Directory::KeyHash::operator()(const Key& key) const {
    return Abi::Hash(key);
}

Directory::Directory(std::uint32_t buckets, std::uint32_t maxBuckets) : keys(buckets, maxBuckets) {}

void Directory::Advance(std::uint64_t frame, std::uint64_t serial) {
    now = frame;
    openSerial = serial;
}

std::optional<std::uint64_t> Directory::LastUsed(const Key& key) const {
    const auto found = entries.find(key);
    if (found == entries.end()) return std::nullopt;
    return found->second.lastUsed;
}

void Directory::Want(const Key& key, bool missed) {
    if (entries.contains(key)) return;
    const auto [found, inserted] = queued.try_emplace(key, missed);
    if (!inserted) {
        found->second = found->second || missed;
        return;
    }
    wanted.push_back(key);
}

void Directory::Register(std::span<const Use> registered) {
    for (const auto& use : registered) {
        if (std::ranges::any_of(uses, [&](const Registered& known) { return known.use == use; })) continue;
        uses.push_back({use, 0u});
    }
}

std::size_t Directory::Prime(const Primer& primer, std::size_t budget) {
    if (primeFrame != now) {
        primeFrame = now;
        primedThisFrame = 0;
    }
    const auto end = primer.End();
    if (end == primedEnd && uses.size() == primedUses) return 0u;
    const auto ceiling = Capacity() / 2u;
    const auto occupied = entries.size() + wanted.size();
    if (occupied >= ceiling || primedThisFrame >= budget) return 0u;
    budget = std::min(budget - primedThisFrame, ceiling - occupied);
    const auto granted = budget;
    std::size_t primed = 0;
    bool caughtUp = true;
    for (auto& registered : uses) {
        if (registered.cursor >= end) continue;
        if (budget == 0u) {
            caughtUp = false;
            break;
        }
        std::uint64_t next = registered.cursor;
        const auto words = primer.Since(registered.cursor, budget, next);
        registered.cursor = next;
        if (next < end) caughtUp = false;
        budget -= std::min(budget, words.size());
        for (const auto& descriptor : words) {
            const auto key = Bindless::MakeKey(std::span<const std::uint32_t, Abi::DescriptorWords>(descriptor.data(), Abi::DescriptorWords), registered.use.interfaceId, registered.use.samplerClass, std::span<const std::uint32_t, Abi::SamplerWords>(registered.use.sampler.data(), Abi::SamplerWords));
            if (entries.contains(key) || queued.contains(key)) continue;
            KeyRequests requests;
            std::string refusal;
            if (!RequestsFor(key, requests, refusal)) continue;
            Want(key);
            ++primed;
        }
    }
    if (caughtUp) {
        primedEnd = end;
        primedUses = uses.size();
    }
    primedThisFrame += granted - budget;
    counts.primed += primed;
    return primed;
}

std::size_t Directory::Bind(const Binder& binder, std::size_t budget) {
    std::size_t bound = 0;
    std::vector<Key> later;
    while (!wanted.empty() && budget != 0u) {
        const auto key = wanted.front();
        wanted.pop_front();
        bool missed = false;
        if (const auto found = queued.find(key); found != queued.end()) {
            missed = found->second;
            queued.erase(found);
        }
        --budget;
        if (entries.contains(key)) continue;
        if (!missed && entries.size() >= Capacity() / 2u) {
            ++counts.primeSkips;
            continue;
        }
        if (missed && entries.size() >= Capacity()) static_cast<void>(evictOldest(Capacity() / 2u));
        if (entries.size() >= Capacity()) {
            ++counts.full;
            clearSeen = true;
            continue;
        }
        KeyRequests requests;
        std::string refusal;
        Bound result;
        Graphics::DeviceImageValue value;
        bool refused = false;
        if (!RequestsFor(key, requests, refusal)) {
            refused = true;
        } else {
            requests.creates = missed;
            const bool ready = requests.settled || binder(requests, result, refusal);
            requests.creates = false;
            if (!ready) {
                if (missed) {
                    ++counts.unbound;
                    later.push_back(key);
                } else {
                    ++counts.unheld;
                }
                continue;
            }
        }
        value.mode = requests.mode;
        if (refused) {
            value.fault = RefusedFault;
            value.samplerSlot = 0u;
            ++counts.refusals;
        } else {
            value.slot = result.slot;
            value.samplerSlot = result.samplerSlot;
        }
        auto insertion = keys.Insert(key, value);
        if (insertion == Graphics::DeviceImageKeys::Insertion::Full && purge() != 0u) insertion = keys.Insert(key, value);
        if (insertion == Graphics::DeviceImageKeys::Insertion::Full) {
            ++counts.full;
            clearSeen = true;
            continue;
        }
        if (dead.erase(key) != 0u) ++counts.revived;
        else if (insertion == Graphics::DeviceImageKeys::Insertion::Updated) ++counts.updates;
        else ++counts.inserts;
        if (const auto previous = retired.find(key); previous != retired.end()) {
            ++counts.reinserts;
            retired.erase(previous);
        }
        indexSource(key, result.source);
        entries[key] = {std::move(result), requests, now};
        ++bound;
    }
    if (!later.empty()) clearSeen = true;
    return bound;
}

void Directory::indexSource(const Key& key, const void* source) {
    if (source != nullptr) bySource[source].push_back(key);
}

void Directory::unindexSource(const Key& key, const void* source) {
    if (source == nullptr) return;
    const auto found = bySource.find(source);
    if (found == bySource.end()) return;
    auto& bound = found->second;
    bound.erase(std::remove(bound.begin(), bound.end(), key), bound.end());
    if (bound.empty()) bySource.erase(found);
}

std::size_t Directory::retireKeys(std::span<const Key> dropped, std::uint64_t serial) {
    Graphics::DeviceImageValue gone;
    gone.samplerSlot = DeadSamplerSlot;
    std::size_t count = 0;
    for (const auto& key : dropped) {
        auto found = entries.find(key);
        if (found == entries.end()) continue;
        static_cast<void>(keys.Insert(key, gone));
        dead.insert(key);
        unindexSource(key, found->second.bound.source);
        held.push_back({serial, std::move(found->second.bound)});
        entries.erase(found);
        ++count;
    }
    if (count != 0u) clearSeen = true;
    return count;
}

std::size_t Directory::retire(const std::function<bool(const Key&)>& drop, std::uint64_t serial) {
    std::vector<Key> dropped;
    for (const auto& [key, entry] : entries) {
        if (drop(key)) dropped.push_back(key);
    }
    return retireKeys(dropped, serial);
}

std::size_t Directory::Retire(const std::function<bool(const Key&)>& drop, std::uint64_t serial) {
    std::vector<Key> dropped;
    for (const auto& [key, entry] : entries) {
        if (drop(key)) dropped.push_back(key);
    }
    const auto count = retireKeys(dropped, serial);
    for (const auto& key : dropped) ++retired[key];
    counts.retires += count;
    return count;
}

std::size_t Directory::purge() {
    if (dead.empty()) return 0u;
    const auto dropped = keys.Retain([&](const Key& key) { return !dead.contains(key); });
    dead.clear();
    compactedFrame = now;
    ++counts.compactions;
    return dropped;
}

std::size_t Directory::Compact() {
    if (dead.empty() || now < compactedFrame + UnusedFrames || dead.size() * 4u < keys.Entries()) return 0u;
    return purge();
}

std::size_t Directory::evictOldest(std::size_t target) {
    if (entries.size() <= target) return 0u;
    std::vector<std::pair<std::uint64_t, const Key*>> ages;
    ages.reserve(entries.size());
    for (const auto& [key, entry] : entries) ages.emplace_back(entry.lastUsed, &key);
    const auto count = entries.size() - target;
    std::nth_element(ages.begin(), ages.begin() + static_cast<std::ptrdiff_t>(count), ages.end());
    std::unordered_set<Key, KeyHash> oldest;
    for (std::size_t at = 0; at < count; ++at) oldest.insert(*ages[at].second);
    const auto evicted = retire([&](const Key& key) { return oldest.contains(key); }, openSerial);
    counts.evictedPressure += evicted;
    return evicted;
}

std::size_t Directory::Evict() {
    const auto cap = Capacity();
    if (entries.size() * 4u <= cap * 3u) return 0u;
    return evictOldest(cap / 2u);
}

std::size_t Directory::NoteUsed(std::span<const std::uint32_t> used, std::uint64_t layout) {
    if (layout != keys.Layout() || used.size() != keys.Buckets()) {
        ++counts.staleReads;
        return 0u;
    }
    ++counts.usedReads;
    std::size_t read = 0;
    for (auto& [key, entry] : entries) {
        const auto bucket = keys.BucketOf(key);
        if (!bucket.has_value() || used[*bucket] == 0u) continue;
        entry.lastUsed = std::max(entry.lastUsed, Abi::StampedFrame(used[*bucket], now));
        ++read;
    }
    counts.stampsRead += read;
    const auto evicted = retire([&](const Key& key) { return now >= entries.at(key).lastUsed + UnusedFrames; }, openSerial);
    counts.evictedUnused += evicted;
    return read;
}

bool Directory::checkEntry(const Key& key, Entry& entry, std::uint64_t serial, const Binder& binder) {
    if (!entry.bound.current || entry.bound.current()) return true;
    if (!binder) return false;
    Bound fresh;
    std::string refusal;
    if (!binder(entry.requests, fresh, refusal)) return false;
    const auto oldSource = entry.bound.source;
    if (fresh.slot == entry.bound.slot && fresh.samplerSlot == entry.bound.samplerSlot) {
        if (fresh.owner != entry.bound.owner || fresh.samplerOwner != entry.bound.samplerOwner) held.push_back({serial, std::move(entry.bound)});
        entry.bound = std::move(fresh);
        ++counts.refreshes;
    } else {
        Graphics::DeviceImageValue value;
        value.slot = fresh.slot;
        value.mode = entry.requests.mode;
        value.samplerSlot = fresh.samplerSlot;
        if (keys.Insert(key, value) == Graphics::DeviceImageKeys::Insertion::Full) return false;
        held.push_back({serial, std::move(entry.bound)});
        entry.bound = std::move(fresh);
        ++counts.updates;
    }
    if (entry.bound.source != oldSource) {
        unindexSource(key, oldSource);
        indexSource(key, entry.bound.source);
    }
    return true;
}

std::size_t Directory::retireStale(const std::vector<Key>& stale, std::uint64_t serial, const Binder& binder) {
    if (stale.empty()) return 0u;
    const auto dropped = retireKeys(stale, serial);
    for (const auto& key : stale) ++retired[key];
    counts.retires += dropped;
    if (!binder) {
        for (const auto& key : stale) Want(key);
    }
    return dropped;
}

std::size_t Directory::Check(std::uint64_t serial, const Binder& binder) {
    std::vector<Key> stale;
    for (auto& [key, entry] : entries) {
        if (!checkEntry(key, entry, serial, binder)) stale.push_back(key);
    }
    return retireStale(stale, serial, binder);
}

std::size_t Directory::CheckChanged(std::span<const void* const> sources, std::uint64_t serial, const Binder& binder) {
    std::vector<const void*> changed(sources.begin(), sources.end());
    std::ranges::sort(changed);
    changed.erase(std::unique(changed.begin(), changed.end()), changed.end());
    std::vector<Key> candidates;
    for (const auto* source : changed) {
        const auto found = bySource.find(source);
        if (found != bySource.end()) candidates.insert(candidates.end(), found->second.begin(), found->second.end());
    }
    std::vector<Key> stale;
    for (const auto& key : candidates) {
        const auto found = entries.find(key);
        if (found == entries.end()) continue;
        ++counts.rechecked;
        if (!checkEntry(key, found->second, serial, binder)) stale.push_back(key);
    }
    return retireStale(stale, serial, binder);
}

std::size_t Directory::Release(std::uint64_t completedThrough) {
    std::size_t released = 0;
    while (!held.empty() && held.front().serial <= completedThrough) {
        held.pop_front();
        ++released;
    }
    counts.released += released;
    return released;
}

std::size_t Directory::Pending() const {
    return held.size();
}

void Directory::NoteMisses(std::span<const Graphics::DeviceImageMiss> misses) {
    counts.misses += misses.size();
    for (const auto& miss : misses) {
        if (const auto found = entries.find(miss.key); found != entries.end()) {
            found->second.lastUsed = now;
            ++counts.missesLive;
            continue;
        }
        if (retired.contains(miss.key)) ++counts.missesChanged;
        else ++counts.missesOther;
        Want(miss.key, true);
    }
}

DeviceTable::DeviceTable(const Graphics::Context& context, std::uint32_t ringCapacity) : context(context), ringCapacity(ringCapacity), rings(std::make_shared<Rings>()) {
    if (!context.bufferDeviceAddress) throw std::runtime_error("the device image table needs buffer device addresses");
    if (ringCapacity == 0u || ringCapacity > (1u << 20u)) throw std::runtime_error("the device image miss ring capacity must be 1 to 1048576 records");
    seenSlots = std::max<std::uint32_t>(MinSeenSlots, std::bit_ceil(ringCapacity * 4u));
    rings->capacity = ringCapacity;
    header = std::make_shared<Graphics::Buffer>(context, Abi::HeaderWords * sizeof(std::uint32_t), DeviceUsage, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    seen = std::make_shared<Graphics::Buffer>(context, static_cast<std::size_t>(seenSlots) * sizeof(std::uint32_t), DeviceUsage, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
}

DeviceTable::~DeviceTable() {
    if (installed().load(std::memory_order_acquire) == this) installed().store(nullptr, std::memory_order_release);
}

std::uint64_t DeviceTable::HeaderBuffer() const {
    return reinterpret_cast<std::uint64_t>(header->Handle());
}

std::uint64_t DeviceTable::HeaderBytes() const {
    return Abi::HeaderWords * sizeof(std::uint32_t);
}

void DeviceTable::Register(std::span<const Use> uses) {
    std::lock_guard lock(mutex);
    directory.Register(uses);
}

void DeviceTable::Served() {
    served.fetch_add(1u, std::memory_order_relaxed);
}

void DeviceTable::NoteEligible(bool readList, bool plan) {
    if (readList) readLists.fetch_add(1u, std::memory_order_relaxed);
    if (plan) plans.fetch_add(1u, std::memory_order_relaxed);
}

bool DeviceTable::Prepare(Graphics::Recorder& recorder, const Directory::Binder& binder, std::span<const void* const> changed, bool changedOverflowed, PrepareNotes& notes, std::string& reason) {
    std::unique_lock lock(mutex);
    try {
        const auto open = recorder.OpenSerial();
        const auto frame = ResidencyService::Get().Frame();
        directory.Advance(frame, open);
        directory.Release(recorder.CompletedThrough());
        std::vector<Graphics::DeviceImageMiss> misses;
        std::vector<std::uint32_t> usedStamps;
        std::uint64_t usedLayout = 0;
        bool usedReady = false;
        {
            std::lock_guard ringLock(rings->mutex);
            misses = Graphics::DistinctDeviceImageMisses(std::exchange(rings->misses, {}));
            usedReady = std::exchange(rings->usedReady, false);
            if (usedReady) {
                usedStamps = std::exchange(rings->used, {});
                usedLayout = rings->usedLayout;
            }
        }
        if (usedReady) static_cast<void>(directory.NoteUsed(usedStamps, usedLayout));
        if (!misses.empty()) {
            missesSeen.fetch_add(misses.size(), std::memory_order_relaxed);
            directory.NoteMisses(misses);
        }
        static_cast<void>(directory.Prime(SharedPrimer(), PrimeBudget));
        if (frame != checkedStamp || changedOverflowed) {
            checkedStamp = frame;
            static_cast<void>(directory.Check(open, binder));
        } else if (!changed.empty()) {
            static_cast<void>(directory.CheckChanged(changed, open, binder));
        }
        static_cast<void>(directory.Evict());
        static_cast<void>(directory.Compact());
        const auto before = directory.Totals();
        static_cast<void>(directory.Bind(binder, BindBudget));
        const auto& after = directory.Totals();
        notes.refused = after.refusals - before.refusals;
        notes.unbound = after.unbound - before.unbound;
        notes.full = after.full - before.full;
        if (!publish(recorder, notes.published)) {
            reason = "device image table publish failed";
            return false;
        }
    } catch (const std::exception& error) {
        reason = std::string("device image table: ") + error.what();
        return false;
    }
    lock.unlock();
    MaybeReport();
    return true;
}

bool DeviceTable::publish(Graphics::Recorder& recorder, bool& published) {
    published = false;
    auto& keys = directory.Keys();
    const auto batch = recorder.OpenSerial();
    const bool discarded = std::exchange(republish, false);
    const bool assign = discarded || ring == nullptr || ringBatch != batch;
    const bool grown = table == nullptr || keys.Buckets() != tableBuckets;
    const bool rebuilt = grown || discarded || keys.Rebuilt();
    const auto changed = keys.TakeChanged();
    bool clear = directory.TakeClearSeen();
    {
        std::lock_guard ringLock(rings->mutex);
        clear = std::exchange(rings->clearSeen, false) || clear;
    }
    auto& counts = directory.Mutable();
    ++counts.publications;
    if (!assign && !rebuilt && changed.empty() && !clear) return true;
    published = true;
    if (recorder.RenderPassOpen()) ++counts.passBreaks;
    VkCommandBuffer commands = recorder.Commands();
    if (discardBatch != batch) {
        recorder.OnDiscard([this] {
            std::lock_guard discardLock(mutex);
            republish = true;
        });
        discardBatch = batch;
    }
    Graphics::RecordMemoryBarrier(context, commands, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT);
    const auto frame = directory.Now();
    if (assign && !rebuilt && used != nullptr && frame >= usedCopyFrame + UsedReadFrames) {
        auto readback = std::make_shared<Graphics::Buffer>(context, used->Size(), VK_BUFFER_USAGE_TRANSFER_DST_BIT);
        const VkBufferCopy region{0, 0, used->Size()};
        context.Resolved(&Graphics::DeviceFunctions::cmdCopyBuffer, "vkCmdCopyBuffer")(commands, used->Handle(), readback->Handle(), 1, &region);
        recorder.OnComplete([shared = rings, readback, layout = keys.Layout()] { readUsed(shared, readback, layout); });
        recorder.OweHostRead();
        usedCopyFrame = frame;
    }
    if (clear || discarded || ring == nullptr) {
        context.Resolved(&Graphics::DeviceFunctions::cmdFillBuffer, "vkCmdFillBuffer")(commands, seen->Handle(), 0, VK_WHOLE_SIZE, 0u);
        ++counts.seenClears;
    }
    const auto words = keys.Words();
    const auto bytes = words.size() * sizeof(std::uint32_t);
    if (grown) {
        if (table != nullptr) recorder.Keep(table);
        table = std::make_shared<Graphics::Buffer>(context, bytes, DeviceUsage, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
        tableBuckets = keys.Buckets();
        if (used != nullptr) recorder.Keep(used);
        used = std::make_shared<Graphics::Buffer>(context, static_cast<std::size_t>(keys.Buckets()) * sizeof(std::uint32_t), DeviceUsage | VK_BUFFER_USAGE_TRANSFER_SRC_BIT, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    }
    if (rebuilt) {
        context.Resolved(&Graphics::DeviceFunctions::cmdFillBuffer, "vkCmdFillBuffer")(commands, used->Handle(), 0, VK_WHOLE_SIZE, 0u);
        auto staging = std::make_shared<Graphics::Buffer>(context, bytes, VK_BUFFER_USAGE_TRANSFER_SRC_BIT);
        std::memcpy(staging->Bytes().data(), words.data(), bytes);
        const VkBufferCopy region{0, 0, bytes};
        context.Resolved(&Graphics::DeviceFunctions::cmdCopyBuffer, "vkCmdCopyBuffer")(commands, staging->Handle(), table->Handle(), 1, &region);
        recorder.Keep(std::move(staging));
        ++counts.uploads;
    } else {
        for (std::size_t first = 0; first < changed.size();) {
            auto last = first;
            while (last + 1u < changed.size() && changed[last + 1u] == changed[last] + 1u && (last + 2u - first) * Abi::BucketBytes <= UpdateBufferBytes) ++last;
            const auto offset = static_cast<VkDeviceSize>(changed[first]) * Abi::BucketBytes;
            context.Resolved(&Graphics::DeviceFunctions::cmdUpdateBuffer, "vkCmdUpdateBuffer")(commands, table->Handle(), offset, static_cast<VkDeviceSize>(last + 1u - first) * Abi::BucketBytes, words.data() + static_cast<std::size_t>(changed[first]) * Abi::BucketWords);
            counts.bucketUpdates += last + 1u - first;
            first = last + 1u;
        }
    }
    if (assign || grown) {
        if (assign) {
            {
                std::lock_guard ringLock(rings->mutex);
                if (!rings->free.empty()) {
                    ring = std::move(rings->free.back());
                    rings->free.pop_back();
                } else {
                    ring = std::make_shared<Graphics::Buffer>(context, ringWords(ringCapacity) * sizeof(std::uint32_t), VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT);
                }
            }
            std::memset(ring->Bytes().data(), 0, Abi::RingRecordsWord * sizeof(std::uint32_t));
            ringBatch = batch;
            recorder.OnComplete([shared = rings, held = ring] { drain(shared, held); });
            recorder.OweHostRead();
        }
        std::array<std::uint32_t, Abi::HeaderWords> fields{};
        const auto tableAddress = table->DeviceAddress();
        const auto ringAddress = ring->DeviceAddress();
        const auto seenAddress = seen->DeviceAddress();
        const auto usedAddress = used->DeviceAddress();
        fields[Abi::HeaderVersion] = Abi::Version;
        fields[Abi::HeaderTableLow] = static_cast<std::uint32_t>(tableAddress);
        fields[Abi::HeaderTableHigh] = static_cast<std::uint32_t>(tableAddress >> 32u);
        fields[Abi::HeaderMask] = keys.Buckets() - 1u;
        fields[Abi::HeaderRingLow] = static_cast<std::uint32_t>(ringAddress);
        fields[Abi::HeaderRingHigh] = static_cast<std::uint32_t>(ringAddress >> 32u);
        fields[Abi::HeaderRingCapacity] = ringCapacity;
        fields[Abi::HeaderSeenLow] = static_cast<std::uint32_t>(seenAddress);
        fields[Abi::HeaderSeenHigh] = static_cast<std::uint32_t>(seenAddress >> 32u);
        fields[Abi::HeaderSeenSlots] = seenSlots;
        fields[Abi::HeaderUsedLow] = static_cast<std::uint32_t>(usedAddress);
        fields[Abi::HeaderUsedHigh] = static_cast<std::uint32_t>(usedAddress >> 32u);
        fields[Abi::HeaderFrameStamp] = Abi::FrameStamp(frame);
        context.Resolved(&Graphics::DeviceFunctions::cmdUpdateBuffer, "vkCmdUpdateBuffer")(commands, header->Handle(), 0, sizeof(fields), fields.data());
    }
    recorder.Keep(table);
    recorder.Keep(ring);
    recorder.Keep(used);
    Graphics::RecordMemoryBarrier(context, commands, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT);
    return true;
}

void DeviceTable::drain(const std::shared_ptr<Rings>& rings, const std::shared_ptr<Graphics::Buffer>& drained) {
    drained->Invalidate();
    const auto bytes = drained->Bytes();
    const auto decoded = Graphics::DecodeDeviceImageRing(std::span<const std::uint32_t>(reinterpret_cast<const std::uint32_t*>(bytes.data()), ringWords(rings->capacity)), rings->capacity);
    std::lock_guard lock(rings->mutex);
    ++rings->drained;
    if (decoded.dropped != 0u) rings->clearSeen = true;
    rings->written += decoded.written;
    rings->dropped += decoded.dropped;
    rings->misses.insert(rings->misses.end(), decoded.misses.begin(), decoded.misses.end());
    rings->free.push_back(drained);
}

void DeviceTable::readUsed(const std::shared_ptr<Rings>& rings, const std::shared_ptr<Graphics::Buffer>& readback, std::uint64_t layout) {
    readback->Invalidate();
    const auto bytes = readback->Bytes();
    std::vector<std::uint32_t> stamps(bytes.size() / sizeof(std::uint32_t));
    std::memcpy(stamps.data(), bytes.data(), stamps.size() * sizeof(std::uint32_t));
    std::lock_guard lock(rings->mutex);
    rings->used = std::move(stamps);
    rings->usedLayout = layout;
    rings->usedReady = true;
}

Counts DeviceTable::Totals() const {
    std::lock_guard lock(mutex);
    auto counts = directory.Totals();
    {
        std::lock_guard ringLock(rings->mutex);
        counts.drains = rings->drained;
        counts.dropped = rings->dropped;
    }
    counts.misses = missesSeen.load(std::memory_order_relaxed);
    counts.served = served.load(std::memory_order_relaxed);
    counts.readLists = readLists.load(std::memory_order_relaxed);
    counts.plans = plans.load(std::memory_order_relaxed);
    counts.primerWords = SharedPrimer().End();
    counts.live = directory.Live();
    counts.dead = directory.Dead();
    counts.pending = directory.Pending();
    return counts;
}

void Install(DeviceTable* table) {
    installed().store(table, std::memory_order_release);
}

DeviceTable* Installed() {
    return installed().load(std::memory_order_acquire);
}

std::string CensusLine(std::uint64_t frame) {
    const auto* table = Installed();
    if (table == nullptr) return {};
    static std::mutex mutex;
    static Counts last;
    static std::uint64_t lastFrame = 0;
    std::lock_guard lock(mutex);
    const auto now = table->Totals();
    const auto frames = frame > lastFrame ? frame - lastFrame : 1u;
    const auto delta = [](std::uint64_t value, std::uint64_t before) { return static_cast<unsigned long long>(value >= before ? value - before : value); };
    char text[1536];
    std::snprintf(text, sizeof(text), "[recode-gpu-images] frame %llu: %llu stages served, %llu inserts, %llu updates, %llu refreshed in place, %llu retires (%llu re-inserted), %llu refused, %llu unbound, %llu without a record, %llu full, %llu evicted (unused %llu, pressure %llu), %llu dead in place (%llu revived, %llu compactions), %llu rechecked after record changes, used stamps read %llu (%llu readbacks, %llu stale), %llu slots live, %llu held to completion, %.1f misses a frame (%llu dropped; %llu bound by then, %llu after record changes, %llu new or evicted), %llu ring drains, %llu primed of %llu T#s (%llu skipped above half the cap), %llu publications (%llu uploads, %llu buckets, %llu seen clears, %llu pass breaks), eligible for read lists %llu, plans %llu",
        static_cast<unsigned long long>(frame), delta(now.served, last.served), delta(now.inserts, last.inserts), delta(now.updates, last.updates), delta(now.refreshes, last.refreshes), delta(now.retires, last.retires), delta(now.reinserts, last.reinserts), delta(now.refusals, last.refusals), delta(now.unbound, last.unbound), delta(now.unheld, last.unheld), delta(now.full, last.full), delta(now.evictedUnused + now.evictedPressure, last.evictedUnused + last.evictedPressure), delta(now.evictedUnused, last.evictedUnused), delta(now.evictedPressure, last.evictedPressure), static_cast<unsigned long long>(now.dead), delta(now.revived, last.revived), delta(now.compactions, last.compactions), delta(now.rechecked, last.rechecked), delta(now.stampsRead, last.stampsRead), delta(now.usedReads, last.usedReads), delta(now.staleReads, last.staleReads), static_cast<unsigned long long>(now.live), static_cast<unsigned long long>(now.pending), static_cast<double>(delta(now.misses, last.misses)) / static_cast<double>(frames), delta(now.dropped, last.dropped), delta(now.missesLive, last.missesLive), delta(now.missesChanged, last.missesChanged), delta(now.missesOther, last.missesOther), delta(now.drains, last.drains), delta(now.primed, last.primed), static_cast<unsigned long long>(now.primerWords), delta(now.primeSkips, last.primeSkips), delta(now.publications, last.publications), delta(now.uploads, last.uploads), delta(now.bucketUpdates, last.bucketUpdates), delta(now.seenClears, last.seenClears), delta(now.passBreaks, last.passBreaks), delta(now.readLists, last.readLists), delta(now.plans, last.plans));
    last = now;
    lastFrame = frame;
    return text;
}

void MaybeReport() {
    using Clock = std::chrono::steady_clock;
    static std::atomic<std::int64_t> next{0};
    const auto now = std::chrono::duration_cast<std::chrono::seconds>(Clock::now().time_since_epoch()).count();
    auto due = next.load(std::memory_order_relaxed);
    if (due == 0) {
        next.compare_exchange_strong(due, now + 10);
        return;
    }
    if (now < due || !next.compare_exchange_strong(due, now + 10)) return;
    const auto line = CensusLine(ResidencyService::Get().Frame());
    if (!line.empty()) std::fprintf(stderr, "%s\n", line.c_str());
}

}
