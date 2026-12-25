#include "prx/libSceAgcDriver/Unified/include/Images.hpp"
#include "prx/libSceAgcDriver/Unified/include/ImagePool.hpp"
#include "prx/libSceAgcDriver/Unified/include/MemoryCore.hpp"
#include "prx/libSceAgcDriver/Graphics/include/GuestTextureResource.hpp"
#include "prx/libSceAgcDriver/Graphics/include/ShaderResources.hpp"
#include "prx/libSceAgcDriver/Graphics/include/TextureFormat.hpp"
#include "prx/libSceAgcDriver/Graphics/include/TextureTiling.hpp"
#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <exception>
#include <mutex>
#include <map>
#include <shared_mutex>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

namespace AgcDriver::Unified::Images {

namespace {

constexpr std::size_t ParkedHeldRecords = 2048;
constexpr std::size_t RetiredLogEntries = 65536;

bool parksShapes() {
    static const bool parks = std::getenv("APS5_RECODE_NO_SHAPE_PARKING") == nullptr;
    return parks;
}

bool revivesFromWords() {
    static const bool revives = std::getenv("APS5_RECODE_PARKED_RESOURCES_ONLY") == nullptr;
    return revives;
}

std::atomic<MemoryReliefHook> memoryReliefHook{nullptr};

struct LifeWatch {
    std::vector<std::pair<std::uint64_t, std::uint64_t>> ranges;
    std::atomic<std::uint32_t> lines{0};
    double afterMilliseconds = 0.0;
    std::uint32_t width = 0;
    std::uint32_t format = 0;
    std::chrono::steady_clock::time_point start = std::chrono::steady_clock::now();
};

LifeWatch& lifeWatch() {
    static LifeWatch watch;
    static const bool parsed = [] {
        if (const char* after = std::getenv("APS5_RECODE_WATCH_RECORDS_AFTER"); after != nullptr) watch.afterMilliseconds = std::strtod(after, nullptr) * 1000.0;
        if (const char* width = std::getenv("APS5_RECODE_WATCH_RECORDS_WIDTH"); width != nullptr) {
            char* end = nullptr;
            watch.width = static_cast<std::uint32_t>(std::strtoul(width, &end, 10));
            if (end != nullptr && *end == ':') watch.format = static_cast<std::uint32_t>(std::strtoul(end + 1, nullptr, 10));
        }
        const char* value = std::getenv("APS5_RECODE_WATCH_RECORDS");
        for (const char* at = value; at != nullptr && *at != '\0';) {
            char* end = nullptr;
            const auto address = std::strtoull(at, &end, 16);
            std::uint64_t bytes = 1;
            if (end != nullptr && *end == '+') bytes = std::strtoull(end + 1, &end, 16);
            if (end == at) break;
            watch.ranges.emplace_back(address, bytes);
            at = end;
            while (*at == ',' || *at == ' ') ++at;
        }
        return true;
    }();
    static_cast<void>(parsed);
    return watch;
}

struct LifeEntry {
    double milliseconds = 0.0;
    const char* event = "";
    SurfaceKey key{};
    bool gpuNewer = false;
    std::uint64_t writer = 0;
    std::string detail;
};

struct LifeRing {
    std::mutex mutex;
    std::vector<LifeEntry> entries;
    std::size_t next = 0;
};

constexpr std::size_t LifeRingEntries = 262144;

bool ringsLife() {
    static const bool rings = std::getenv("APS5_RECODE_LIFE_RING") != nullptr;
    return rings;
}

LifeRing& lifeRing() {
    static LifeRing ring;
    return ring;
}

void ringLife(const char* event, const Surface& surface, const std::string& detail) {
    static const auto start = std::chrono::steady_clock::now();
    auto& ring = lifeRing();
    std::lock_guard lock(ring.mutex);
    if (ring.entries.empty()) ring.entries.resize(LifeRingEntries);
    auto& entry = ring.entries[ring.next++ % LifeRingEntries];
    entry.milliseconds = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
    entry.event = event;
    entry.key = surface.key;
    entry.gpuNewer = surface.gpuNewer;
    entry.writer = surface.lastWriter;
    entry.detail = detail.substr(0, std::min<std::size_t>(detail.size(), 200u));
}

void watchLife(const char* event, const Surface& surface, const std::string& detail = {}) {
    if (ringsLife()) ringLife(event, surface, detail);
    auto& watch = lifeWatch();
    if (watch.ranges.empty()) return;
    const auto& key = surface.key;
    if (watch.width != 0u && key.width != watch.width) return;
    if (watch.format != 0u && key.format != watch.format) return;
    if (std::ranges::none_of(watch.ranges, [&](const auto& range) { return range.first < key.address + key.bytes && key.address < range.first + range.second; })) return;
    const auto elapsed = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - watch.start).count();
    if (elapsed < watch.afterMilliseconds) return;
    if (watch.lines.fetch_add(1, std::memory_order_relaxed) >= 4000u) return;
    std::fprintf(stderr, "[recode-record-life] %.3f ms %s %p 0x%llx+0x%llx %ux%u mips %u format %u tile %u gpu-newer %u state %u writer %016llx%s%s\n", elapsed, event, static_cast<const void*>(&surface), static_cast<unsigned long long>(key.address), static_cast<unsigned long long>(key.bytes), key.width, key.height, key.mips, key.format, key.tileMode, surface.gpuNewer ? 1u : 0u, static_cast<unsigned>(surface.state), static_cast<unsigned long long>(surface.lastWriter), detail.empty() ? "" : ": ", detail.c_str());
}

bool watchesLife() {
    return ringsLife() || !lifeWatch().ranges.empty();
}

}

bool WatchesRecords() {
    return watchesLife();
}

void WatchRecord(const char* event, const Surface& surface, const std::string& detail) {
    watchLife(event, surface, detail);
}

void PrintLifeOver(std::uint64_t address, std::uint64_t bytes, std::size_t limit) {
    if (!ringsLife()) return;
    auto& ring = lifeRing();
    std::lock_guard lock(ring.mutex);
    if (ring.entries.empty()) return;
    std::vector<const LifeEntry*> found;
    const auto held = std::min(ring.next, LifeRingEntries);
    for (std::size_t back = 1; back <= held && found.size() < limit; ++back) {
        const auto& entry = ring.entries[(ring.next - back) % LifeRingEntries];
        if (entry.key.address < address + bytes && address < entry.key.address + entry.key.bytes) found.push_back(&entry);
    }
    for (auto at = found.rbegin(); at != found.rend(); ++at) {
        const auto& entry = **at;
        std::fprintf(stderr, "[recode-life-ring] over 0x%llx: %.3f ms %s 0x%llx+0x%llx %ux%u mips %u format %u tile %u gpu-newer %u writer %016llx%s%s\n", static_cast<unsigned long long>(address), entry.milliseconds, entry.event, static_cast<unsigned long long>(entry.key.address), static_cast<unsigned long long>(entry.key.bytes), entry.key.width, entry.key.height, entry.key.mips, entry.key.format, entry.key.tileMode, entry.gpuNewer ? 1u : 0u, static_cast<unsigned long long>(entry.writer), entry.detail.empty() ? "" : ": ", entry.detail.c_str());
    }
}

std::optional<ImageKey> KeyOf(std::span<const std::uint32_t, 8> words, std::string& reason) {
    Graphics::GuestTextureResource resource{};
    try {
        resource = Graphics::DecodeTextureResource(words);
    } catch (const std::exception& error) {
        reason = std::string("image decode: ") + error.what();
        return std::nullopt;
    }
    static const auto traced = [] {
        const char* value = std::getenv("APS5_RECODE_TRACE_IMAGE_WORDS");
        if (value == nullptr) return std::pair<std::uint64_t, std::uint64_t>{0u, 0u};
        const std::string text(value);
        const auto dash = text.find('-');
        if (dash == std::string::npos) return std::pair<std::uint64_t, std::uint64_t>{0u, 0u};
        return std::pair<std::uint64_t, std::uint64_t>{std::strtoull(text.substr(0, dash).c_str(), nullptr, 16), std::strtoull(text.substr(dash + 1).c_str(), nullptr, 16)};
    }();
    if (resource.baseAddress >= traced.first && resource.baseAddress < traced.second) {
        static std::mutex mutex;
        static std::vector<std::array<std::uint32_t, 8>> recent;
        static std::uint32_t lines = 0;
        std::array<std::uint32_t, 8> copy{};
        std::ranges::copy(words, copy.begin());
        std::lock_guard lock(mutex);
        if (const auto found = std::ranges::find(recent, copy); found != recent.end()) {
            std::rotate(recent.begin(), found, found + 1);
        } else if (lines < 20000u) {
            recent.insert(recent.begin(), copy);
            if (recent.size() > 64u) recent.pop_back();
            lines++;
            const auto microseconds = std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
            std::fprintf(stderr, "[recode-image-words] at %lld us 0x%llx %ux%u mips %u levels %u-%u format %u tile %u xor %u words %08x %08x %08x %08x %08x %08x %08x %08x\n", static_cast<long long>(microseconds), static_cast<unsigned long long>(resource.baseAddress), resource.width, resource.height, resource.mipCount, resource.baseLevel, resource.lastLevel, resource.format, static_cast<std::uint32_t>(resource.tileMode), resource.pipeBankXor, copy[0], copy[1], copy[2], copy[3], copy[4], copy[5], copy[6], copy[7]);
        }
    }
    return KeyOf(resource, reason);
}

std::optional<ImageKey> KeyOf(const Graphics::GuestTextureResource& resource, std::string& reason) {
    std::uint64_t bytes = 0;
    try {
        bytes = Graphics::SurfaceGuestBytes(resource);
    } catch (const std::exception& error) {
        reason = std::string("image size: ") + error.what();
        return std::nullopt;
    }
    if (resource.baseAddress == 0u || bytes == 0u) {
        reason = "image without memory";
        return std::nullopt;
    }
    const std::uint32_t samples = std::max(resource.samples, 1u);
    if (samples != 1u && samples != 2u && samples != 4u && samples != 8u) {
        reason = "multisampled image";
        return std::nullopt;
    }
    if (resource.fmaskCmaskAddress != 0u && samples == 1u) {
        reason = "multisampled image";
        return std::nullopt;
    }
    if (resource.dccAddress != 0u && !MetadataRecords()) {
        reason = "compressed image metadata";
        return std::nullopt;
    }
    ImageKey key;
    key.surface = {resource.baseAddress, bytes, resource.format, static_cast<std::uint32_t>(resource.tileMode), static_cast<std::uint32_t>(resource.dimension), resource.width, resource.height, resource.depthOrLastArray, std::max(resource.mipCount, resource.allocatedMipCount), resource.pipeBankXor, resource.gcnPitch != 0u ? resource.gcnPitch : resource.linearPitch, samples};
    const auto swizzle = static_cast<std::uint32_t>(resource.dstSelX) | static_cast<std::uint32_t>(resource.dstSelY) << 4u | static_cast<std::uint32_t>(resource.dstSelZ) << 8u | static_cast<std::uint32_t>(resource.dstSelW) << 12u | static_cast<std::uint32_t>(resource.bcSwizzle) << 16u;
    key.view = {resource.baseLevel, resource.lastLevel, resource.baseArray, resource.depthOrLastArray, swizzle, resource.format, resource.minLod};
    return key;
}

bool MetadataRecords() {
    static const bool records = [] {
        const char* value = std::getenv("APS5_RECODE_METADATA_RECORDS");
        return value == nullptr || std::string_view(value) != "0";
    }();
    return records;
}

std::size_t SurfaceTable::KeyHash::operator()(const SurfaceKey& key) const {
    std::uint64_t hash = 0xcbf29ce484222325ull;
    const auto mix = [&](std::uint64_t value) { hash = (hash ^ value) * 0x100000001b3ull; };
    mix(key.address);
    mix(key.bytes);
    mix(key.format);
    mix(key.tileMode);
    mix(key.dimension);
    mix(key.width);
    mix(key.height);
    mix(key.depth);
    mix(key.mips);
    mix(key.pipeBankXor);
    mix(key.pitch);
    if (key.samples != 1u) mix(key.samples);
    return static_cast<std::size_t>(hash);
}

SurfaceTable::ShapeKey SurfaceTable::shapeOf(const SurfaceKey& key) noexcept {
    return {key.bytes, key.format, key.tileMode, key.dimension, key.width, key.height, key.depth, key.mips, key.pitch, key.samples};
}

std::size_t SurfaceTable::ShapeKeyHash::operator()(const ShapeKey& key) const {
    std::uint64_t hash = 0xcbf29ce484222325ull;
    const auto mix = [&](std::uint64_t value) { hash = (hash ^ value) * 0x100000001b3ull; };
    mix(key.bytes);
    mix(key.format);
    mix(key.tileMode);
    mix(key.dimension);
    mix(key.width);
    mix(key.height);
    mix(key.depth);
    mix(key.mips);
    mix(key.pitch);
    if (key.samples != 1u) mix(key.samples);
    return static_cast<std::size_t>(hash);
}

bool OwnersEnabled() {
    static const bool enabled = [] {
        const char* value = std::getenv("APS5_RECODE_IMAGE_OWNERS");
        return value == nullptr || (std::string_view(value) != "0" && std::string_view(value) != "off");
    }();
    return enabled;
}

bool OwnsClass(std::string_view name) {
    if (!OwnersEnabled()) return false;
    const char* value = std::getenv("APS5_RECODE_IMAGE_OWNERS");
    if (value == nullptr) return true;
    const std::string_view text(value);
    return text == "1" || text == "all" || text.find(name) != std::string_view::npos;
}

bool SameBacking(const SurfaceKey& left, const SurfaceKey& right) {
    if (left == right) return true;
    if (left.address != right.address || left.bytes != right.bytes || left.tileMode != right.tileMode || left.width != right.width || left.height != right.height || left.mips != right.mips || left.pipeBankXor != right.pipeBankXor || left.pitch != right.pitch || left.samples != right.samples) return false;
    const auto flat = [](std::uint32_t dimension) { return dimension == static_cast<std::uint32_t>(Graphics::TextureDimension::k2D) || dimension == static_cast<std::uint32_t>(Graphics::TextureDimension::k2DArray); };
    if (left.dimension != right.dimension && !(flat(left.dimension) && flat(right.dimension) && left.depth == right.depth)) return false;
    if (CompressedSiblings(left.format, right.format)) return true;
    return Graphics::BlockWidth(left.format) == 1u && Graphics::BlockWidth(right.format) == 1u && Graphics::BytesPerElement(left.format) == Graphics::BytesPerElement(right.format);
}

std::shared_ptr<DeviceSurface> SurfaceDevice::CreateFromResource(const SurfaceKey&, const Graphics::GuestTextureResource&, std::string& reason) {
    reason = "surface device cannot create from a resource";
    return nullptr;
}

std::optional<Found> SurfaceTable::Find(const SurfaceKey& key, std::span<const std::uint32_t, 8> words, std::string& reason) {
    return findWith(key, [&](std::string& why) -> std::shared_ptr<DeviceSurface> {
        const bool needStorage = NeedsStorageShape(key);
        if (revivesFromWords()) {
            const auto decoded = Graphics::TryDecodeTextureResource(words);
            if (decoded.rejection == nullptr) {
                if (auto revived = takeParked(key, decoded.resource, needStorage)) return revived;
            }
        }
        return needStorage ? device.CreateStorage(key, words, why) : device.Create(key, words, why);
    }, reason);
}

std::optional<Found> SurfaceTable::FindFromResource(const SurfaceKey& key, const Graphics::GuestTextureResource& resource, std::string& reason) {
    return findWith(key, [&](std::string& why) -> std::shared_ptr<DeviceSurface> {
        const bool needStorage = NeedsStorageShape(key);
        if (auto revived = takeParked(key, resource, true)) return revived;
        return needStorage ? device.CreateFromResourceWithUsage(key, resource, true, why) : device.CreateFromResource(key, resource, why);
    }, reason);
}

template<typename TCreate>
std::optional<Found> SurfaceTable::findWith(const SurfaceKey& key, TCreate&& create, std::string& reason) {
    std::unique_lock lock(mutex);
    counts.lookups++;
    const auto found = surfaces.find(key);
    if (!newer.empty() && (found == surfaces.end() || !found->second->gpuNewer)) {
        if (std::erase_if(newer, [](const std::shared_ptr<Surface>& surface) { return !surface->gpuNewer || surface->retired; }) != 0u) {
            newerFlatDirty = true;
            newerFilter.InvalidateLocked();
            newerCount.store(newer.size(), std::memory_order_release);
        }
        for (auto& other : newer) {
            const auto& otherKey = other->key;
            if (otherKey == key || !SameBacking(otherKey, key)) continue;
            const auto otherOwner = OwnerOf(*other);
            if (gpuWrites.ChangedSince(key.address, key.bytes, other->imageStamp, otherOwner) || shared.ChangedSince(key.address, key.bytes, other->stamp, otherOwner)) break;
            other->used = ++clock;
            counts.aliasServed++;
            counts.ready++;
            return Found{other, true};
        }
    }
    const auto owner = found != surfaces.end() ? OwnerOf(*found->second) : std::uintptr_t{0};
    const auto since = found != surfaces.end() && found->second->gpuNewer ? found->second->imageStamp : std::uint64_t{0};
    if (gpuWrites.ChangedSince(key.address, key.bytes, since, owner)) {
        if (found != surfaces.end() && watchesLife()) watchLife("lookup finds GPU writes over it", *found->second, changeOf(*found->second));
        counts.gpuWritten++;
        return Found{nullptr, false, true};
    }
    if (found != surfaces.end()) {
        auto& surface = found->second;
        surface->used = ++clock;
        if (surface->gpuNewer) {
            if (!shared.ChangedSince(key.address, key.bytes, surface->stamp, owner)) {
                counts.ownServed++;
                counts.ready++;
                return Found{surface, true};
            }
            if (watchesLife()) watchLife("lookup finds memory changed under a GPU-newer record", *surface, changeOf(*surface));
            counts.gpuWritten++;
            return Found{nullptr, false, true};
        }
        if (!surface->mirrorStale && surface->state == State::Ready && (shared.ChangedSince(key.address, key.bytes, surface->stamp, Events::ImageSetOwner) || gpuWrites.ChangedSince(key.address, key.bytes, surface->imageStamp))) {
            if (watchesLife()) watchLife("lookup refills from memory", *surface, changeOf(*surface));
            surface->state = State::Stale;
            work.push_back(surface);
            hasWork.store(true, std::memory_order_release);
            counts.stale++;
        }
        if (surface->state == State::Ready) counts.ready++;
        else counts.pending++;
        return Found{surface, surface->state == State::Ready};
    }
    lock.unlock();
    auto created = create(reason);
    lock.lock();
    if (const auto raced = surfaces.find(key); raced != surfaces.end()) {
        raced->second->used = ++clock;
        return Found{raced->second, raced->second->state == State::Ready};
    }
    if (created == nullptr) {
        counts.refused++;
        return std::nullopt;
    }
    noteRecreated(key, created);
    auto surface = std::make_shared<Surface>();
    surface->key = key;
    surface->device = std::move(created);
    surface->used = ++clock;
    surface->generation = NextGeneration();
    surfaces.emplace(key, surface);
    indexSurface(surface);
    heldBytes += key.bytes;
    work.push_back(surface);
    hasWork.store(true, std::memory_order_release);
    watchLife("created for a lookup", *surface);
    counts.created++;
    counts.pending++;
    if (budget != 0u && heldBytes > budget && heldBytes >= evictRetryBytes) evict();
    if (const auto relief = TakePressureReliefBytes(); relief != 0u) reclaimLocked(relief);
    return Found{surface, false};
}

namespace {

struct SurfaceTableRegistry {
    std::mutex mutex;
    std::vector<SurfaceTable*> tables;
};

SurfaceTableRegistry& surfaceTableRegistry() {
    static auto* registry = new SurfaceTableRegistry;
    return *registry;
}

std::uint64_t reclaimAllSurfaceTables(std::uint64_t bytes) {
    if (bytes == 0u) return 0u;
    auto& registry = surfaceTableRegistry();
    std::unique_lock lock(registry.mutex, std::try_to_lock);
    if (!lock.owns_lock()) return 0u;
    std::uint64_t reclaimed = 0;
    for (SurfaceTable* table : registry.tables) {
        if (reclaimed >= bytes) break;
        reclaimed += table->Reclaim(bytes - reclaimed);
    }
    return reclaimed + ReleaseAllSpares();
}

}

SurfaceTable::SurfaceTable(SurfaceDevice& device, const Events::ChangeLog& shared, const Events::ChangeLog& gpuWrites, std::uint64_t budgetBytes) : device(device), shared(shared), gpuWrites(gpuWrites), budget(budgetBytes) {
    auto& registry = surfaceTableRegistry();
    std::lock_guard lock(registry.mutex);
    registry.tables.push_back(this);
    Graphics::SetExternalTextureCacheReclaimer(reclaimAllSurfaceTables);
}

SurfaceTable::~SurfaceTable() {
    auto& registry = surfaceTableRegistry();
    std::lock_guard lock(registry.mutex);
    std::erase(registry.tables, this);
}

std::uint64_t SurfaceTable::Reclaim(std::uint64_t bytes) {
    if (bytes == 0u) return 0u;
    std::unique_lock lock(mutex, std::try_to_lock);
    if (!lock.owns_lock()) return 0u;
    return reclaimLocked(bytes);
}

void SurfaceTable::evictEntryLocked(const SurfaceKey& key, const std::shared_ptr<Surface>& surface) {
    watchLife("evicted", *surface);
    surface->retired = true;
    static_cast<void>(surface->ReleaseSlotOwner());
    RaiseGeneration(*surface);
    retiredSurfaces.push_back(surface);
    const auto serial = retirements.fetch_add(1, std::memory_order_release) + 1u;
    retiredLog.emplace_back(serial, surface.get());
    if (retiredLog.size() > RetiredLogEntries) retiredLog.pop_front();
    dropStale(*surface);
    unindexSurface(*surface);
    heldBytes -= key.bytes;
    counts.evicted++;
}

void SurfaceTable::evict() {
    std::vector<std::pair<std::uint64_t, SurfaceKey>> order;
    order.reserve(surfaces.size());
    for (const auto& [key, surface] : surfaces) order.emplace_back(surface->used, key);
    std::ranges::sort(order, {}, &std::pair<std::uint64_t, SurfaceKey>::first);
    const auto target = budget - budget / 8u;
    for (const auto& [used, key] : order) {
        if (heldBytes <= target || surfaces.size() <= 1u) break;
        const auto found = surfaces.find(key);
        if (found == surfaces.end()) continue;
        if (found->second->gpuNewer || found->second->refreshing ||
            (found->second->device != nullptr && found->second->device.use_count() > 1)) {
            counts.evictionsKept++;
            continue;
        }
        evictEntryLocked(key, found->second);
        evictedHold.push_back(std::move(found->second));
        hasEvicted.store(true, std::memory_order_release);
        surfaces.erase(found);
    }
    evictRetryBytes = heldBytes > target ? std::max(budget, heldBytes) + (std::uint64_t{128} << 20u) : 0u;
}

std::vector<std::shared_ptr<Surface>> SurfaceTable::TakeEvicted() {
    std::lock_guard lock(mutex);
    std::vector<std::shared_ptr<Surface>> taken;
    taken.swap(evictedHold);
    hasEvicted.store(false, std::memory_order_release);
    return taken;
}

std::uint64_t SurfaceTable::reclaimLocked(std::uint64_t bytes) {
    std::uint64_t reclaimed = 0;
    for (auto it = parked.begin(); it != parked.end() && reclaimed < bytes;) {
        if (it->device.use_count() == 1) {
            reclaimed += it->key.bytes;
            counts.releasedForMemory++;
            it = eraseParkedLocked(it);
        } else {
            ++it;
        }
    }
    if (reclaimed < bytes && surfaces.size() > 1u) {
        std::vector<std::pair<std::uint64_t, SurfaceKey>> order;
        order.reserve(surfaces.size());
        for (const auto& [key, surface] : surfaces) {
            if (!surface->gpuNewer && !surface->refreshing && surface->state == State::Ready && surface->device != nullptr && surface->device.use_count() == 1) {
                order.emplace_back(surface->used, key);
            }
        }
        std::ranges::sort(order, {}, &std::pair<std::uint64_t, SurfaceKey>::first);
        for (const auto& [used, key] : order) {
            if (reclaimed >= bytes || surfaces.size() <= 1u) break;
            const auto found = surfaces.find(key);
            if (found == surfaces.end()) continue;
            evictEntryLocked(key, found->second);
            surfaces.erase(found);
            reclaimed += key.bytes;
        }
    }
    if (budget != 0u && heldBytes <= budget - budget / 8u) evictRetryBytes = 0u;
    return reclaimed;
}

std::vector<std::shared_ptr<Surface>> SurfaceTable::TakeWork() {
    std::lock_guard lock(mutex);
    std::vector<std::shared_ptr<Surface>> taken;
    taken.swap(work);
    hasWork.store(false, std::memory_order_release);
    std::erase_if(taken, [](const std::shared_ptr<Surface>& surface) { return surface->retired || surface->gpuNewer; });
    return taken;
}

void SurfaceTable::MarkReady(Surface& surface, std::uint64_t stamp, std::uint64_t imageStamp) {
    std::lock_guard lock(mutex);
    surface.state = State::Ready;
    surface.refreshing = false;
    surface.stamp = stamp;
    surface.imageStamp = imageStamp;
    surface.lastWriter = 0;
    surface.rawWritten = false;
    watchLife("filled from memory", surface);
    counts.detiled++;
}

namespace {

std::size_t parkedRecordLimit() {
    static const std::size_t limit = [] {
        const char* text = std::getenv("APS5_RECODE_PARKED_RECORDS");
        return text != nullptr ? static_cast<std::size_t>(std::strtoull(text, nullptr, 10)) : std::size_t{1024};
    }();
    return limit;
}

std::optional<std::uint64_t> parkedByteLimitOverride() {
    static const std::optional<std::uint64_t> limit = []() -> std::optional<std::uint64_t> {
        const char* text = std::getenv("APS5_RECODE_PARKED_MIB");
        if (text == nullptr) return std::nullopt;
        return std::strtoull(text, nullptr, 10) << 20u;
    }();
    return limit;
}

bool revivesAcrossAddresses() {
    static const bool revives = std::getenv("APS5_RECODE_PARKED_SAME_ADDRESS") == nullptr;
    return revives;
}

}

std::uint64_t SurfaceTable::parkedByteBudget() const {
    if (const auto overrideLimit = parkedByteLimitOverride(); overrideLimit.has_value()) return *overrideLimit;
    if (budget == 0u) return std::uint64_t{768} << 20u;
    return std::clamp<std::uint64_t>(budget / 8u, std::uint64_t{256} << 20u, std::uint64_t{768} << 20u);
}

SurfaceTable::ParkedList::iterator SurfaceTable::eraseParkedLocked(ParkedList::iterator it) {
    if (const auto bucket = parkedByShape.find(shapeOf(it->key)); bucket != parkedByShape.end()) {
        auto& list = bucket->second;
        for (std::size_t i = 0; i < list.size(); ++i) {
            if (list[i] != it) continue;
            list[i] = list.back();
            list.pop_back();
            break;
        }
        if (list.empty()) parkedByShape.erase(bucket);
    }
    parkedBytes -= it->key.bytes;
    return parked.erase(it);
}

void SurfaceTable::parkLocked(const SurfaceKey& key, std::shared_ptr<DeviceSurface> parkedDevice) {
    const auto it = parked.emplace(parked.end(), ParkedEntry{key, std::move(parkedDevice)});
    parkedByShape[shapeOf(key)].push_back(it);
    parkedBytes += key.bytes;
    const auto recordLimit = parkedRecordLimit();
    const auto byteLimit = parkedByteBudget();
    static const bool countsHeld = std::getenv("APS5_RECODE_PARKED_COUNT_HELD") != nullptr;
    if (countsHeld) {
        while (!parked.empty() && (parked.size() > recordLimit || parkedBytes > byteLimit)) {
            static_cast<void>(eraseParkedLocked(parked.begin()));
        }
        return;
    }
    if (parked.size() <= recordLimit && parkedBytes <= byteLimit) {
        parkedRetiresSinceTrim = 0;
        return;
    }
    if (recordLimit != 0u && parked.size() <= ParkedHeldRecords && parkedBytes <= byteLimit + (byteLimit >> 2u) && ++parkedRetiresSinceTrim < 16u) return;
    parkedRetiresSinceTrim = 0;
    std::uint64_t freeBytes = 0;
    std::size_t freeRecords = 0;
    for (const auto& entry : parked) {
        if (entry.device.use_count() != 1) continue;
        freeBytes += entry.key.bytes;
        ++freeRecords;
    }
    for (auto at = parked.begin(); at != parked.end() && (freeRecords > recordLimit || freeBytes > byteLimit || parked.size() > ParkedHeldRecords);) {
        const bool isFree = at->device.use_count() == 1;
        if (!isFree && parked.size() <= ParkedHeldRecords) {
            ++at;
            continue;
        }
        if (isFree) {
            freeBytes -= at->key.bytes;
            --freeRecords;
        }
        at = eraseParkedLocked(at);
    }
}

std::shared_ptr<DeviceSurface> SurfaceTable::takeParked(const SurfaceKey& key, const Graphics::GuestTextureResource& resource, bool requireStorage) {
    std::lock_guard lock(mutex);
    const auto bucket = parkedByShape.find(shapeOf(key));
    if (bucket == parkedByShape.end()) return nullptr;
    const auto take = [&](ParkedList::iterator it) {
        auto revived = std::move(it->device);
        static_cast<void>(eraseParkedLocked(it));
        revived->Recycle();
        counts.revived++;
        return revived;
    };
    const auto free = [&](const auto& candidate) { return candidate.use_count() == 1; };
    const bool across = revivesAcrossAddresses();
    auto sameKeyShape = parked.end();
    auto shapeMatch = parked.end();
    for (const auto it : bucket->second) {
        if (!free(it->device) || !it->device->MatchesUsage(requireStorage)) continue;
        if (it->key == key) {
            if (it->device->Matches(resource)) return take(it);
            if (sameKeyShape == parked.end() && it->device->MatchesShape(resource)) sameKeyShape = it;
        } else if (across && shapeMatch == parked.end() && it->device->MatchesShape(resource)) {
            shapeMatch = it;
        }
    }
    if (sameKeyShape != parked.end()) {
        sameKeyShape->device->Rebase(resource);
        return take(sameKeyShape);
    }
    if (shapeMatch != parked.end()) {
        shapeMatch->device->Rebase(resource);
        counts.revivedElsewhere++;
        return take(shapeMatch);
    }
    return nullptr;
}

bool SurfaceTable::talliesRecreations() {
    static const bool enabled = std::getenv("APS5_RECODE_RECREATE_REASONS") != nullptr;
    return enabled;
}

void SurfaceTable::noteRecreated(const SurfaceKey& key, const std::shared_ptr<DeviceSurface>& created) {
    const auto retiredBefore = recentlyRetired.find(key);
    if (retiredBefore == recentlyRetired.end()) return;
    counts.recreatedSameKey++;
    const bool sameDevice = [&] {
        const auto previous = retiredBefore->second.lock();
        return previous != nullptr && previous == created;
    }();
    if (sameDevice) counts.recreatedSameDevice++;
    recentlyRetired.erase(retiredBefore);
    if (!talliesRecreations()) return;
    if (const auto why = recentlyRetiredWhy.find(key); why != recentlyRetiredWhy.end()) {
        recreatedWhy[why->second + (sameDevice ? " (same device)" : "") + " " + std::to_string(key.width) + "x" + std::to_string(key.height) + " format " + std::to_string(key.format)]++;
        recentlyRetiredWhy.erase(why);
    }
    const auto now = std::chrono::steady_clock::now();
    if (now - recreatedReported < std::chrono::seconds(10)) return;
    recreatedReported = now;
    std::vector<std::pair<std::uint64_t, std::string>> top;
    for (const auto& [why, count] : recreatedWhy) top.emplace_back(count, why);
    std::ranges::sort(top, std::greater<>());
    std::string line = "[recode-recreated] records made again at a recently retired key, by why it was retired:";
    for (std::size_t index = 0; index < top.size() && index < 16u; ++index) line += " [" + std::to_string(top[index].first) + "x " + top[index].second + "]";
    std::fprintf(stderr, "%s\n", line.c_str());
    recreatedWhy.clear();
}

std::shared_ptr<Surface> SurfaceTable::Create(const SurfaceKey& key, std::span<const std::uint32_t, 8> words, std::string& reason, bool requireStorage) {
    return createWith(key, [&](std::string& why) -> std::shared_ptr<DeviceSurface> {
        const bool needStorage = requireStorage || NeedsStorageShape(key);
        if (revivesFromWords()) {
            const auto decoded = Graphics::TryDecodeTextureResource(words);
            if (decoded.rejection == nullptr) {
                if (auto revived = takeParked(key, decoded.resource, needStorage)) return revived;
            }
        }
        return needStorage ? device.CreateStorage(key, words, why) : device.Create(key, words, why);
    }, reason);
}

std::shared_ptr<Surface> SurfaceTable::CreateResource(const SurfaceKey& key, const Graphics::GuestTextureResource& resource, std::string& reason, bool requireStorage) {
    return createWith(key, [&](std::string& why) -> std::shared_ptr<DeviceSurface> {
        const bool needStorage = requireStorage || NeedsStorageShape(key);
        if (auto revived = takeParked(key, resource, needStorage)) return revived;
        return device.CreateFromResourceWithUsage(key, resource, needStorage, why);
    }, reason);
}

template<typename TCreate>
std::shared_ptr<Surface> SurfaceTable::createWith(const SurfaceKey& key, TCreate&& create, std::string& reason) {
    std::unique_lock lock(mutex);
    if (const auto found = surfaces.find(key); found != surfaces.end()) {
        found->second->used = ++clock;
        return found->second;
    }
    lock.unlock();
    auto created = create(reason);
    static const bool releasesParked = std::getenv("APS5_RECODE_NO_PARKED_RELEASE_ON_OOM") == nullptr;
    if (created == nullptr && releasesParked && reason.find("result -2") != std::string::npos) {
        if (const auto hook = memoryReliefHook.load(std::memory_order_acquire); hook != nullptr) hook();
        std::vector<std::shared_ptr<DeviceSurface>> released;
        lock.lock();
        for (auto it = parked.begin(); it != parked.end();) {
            if (it->device.use_count() != 1) {
                ++it;
                continue;
            }
            released.push_back(std::move(it->device));
            it = eraseParkedLocked(it);
        }
        counts.releasedForMemory += released.size();
        lock.unlock();
        if (!released.empty()) {
            released.clear();
            reason.clear();
            created = create(reason);
            if (created != nullptr) {
                lock.lock();
                counts.retriedAfterRelease++;
                lock.unlock();
            }
        }
    }
    lock.lock();
    if (const auto raced = surfaces.find(key); raced != surfaces.end()) {
        raced->second->used = ++clock;
        return raced->second;
    }
    if (created == nullptr) {
        counts.refused++;
        return nullptr;
    }
    noteRecreated(key, created);
    auto surface = std::make_shared<Surface>();
    surface->key = key;
    surface->device = std::move(created);
    surface->used = ++clock;
    surface->generation = NextGeneration();
    surfaces.emplace(key, surface);
    indexSurface(surface);
    heldBytes += key.bytes;
    watchLife("created", *surface);
    counts.created++;
    noteCreatedLocked(key.address);
    if (budget != 0u && heldBytes > budget && heldBytes >= evictRetryBytes) evict();
    if (const auto relief = TakePressureReliefBytes(); relief != 0u) reclaimLocked(relief);
    return surface;
}

void SurfaceTable::MarkGpuWritten(Surface& surface) {
    std::lock_guard lock(mutex);
    if (!surface.gpuNewer) {
        if (const auto found = surfaces.find(surface.key); found != surfaces.end() && found->second.get() == &surface) {
            newer.push_back(found->second);
            newerFlatDirty = true;
            newerFilter.InvalidateLocked();
            newerCount.store(newer.size(), std::memory_order_release);
        }
        watchLife("GPU write", surface);
    }
    surface.state = State::Ready;
    surface.refreshing = false;
    surface.gpuNewer = true;
    surface.speculative = false;
    surface.stamp = shared.Serial();
    surface.imageStamp = gpuWrites.Serial();
    counts.ownWrites++;
    if (surface.readyGeneration != surface.generation) {
        surface.readyGeneration = surface.generation;
        NoteReadyImage({surface.key.address, false, surface.key.format, surface.key.width, surface.key.height});
    }
    if (surface.mirrorStale) return;
    if (const auto found = surfaces.find(surface.key); found != surfaces.end() && found->second.get() == &surface) {
        surface.mirrorStale = true;
        std::lock_guard staleLock(staleMutex);
        stale[surface.key.address] = found->second;
        staleFlatDirty = true;
        staleFilter.InvalidateLocked();
        staleSpan = std::max(staleSpan, surface.key.bytes);
        staleCount.store(stale.size(), std::memory_order_release);
    }
}

void SurfaceTable::ClearGpuNewer(Surface& surface) {
    std::lock_guard lock(mutex);
    if (surface.gpuNewer) {
        watchLife("GPU-newer cleared", surface);
        newerFlatDirty = true;
        newerFilter.InvalidateLocked();
    }
    surface.gpuNewer = false;
    dropStale(surface);
}

void SurfaceTable::MarkWrittenBack(Surface& surface) {
    std::lock_guard lock(mutex);
    dropStale(surface);
}

void SurfaceTable::dropStale(Surface& surface) {
    if (!surface.mirrorStale) return;
    surface.mirrorStale = false;
    std::lock_guard staleLock(staleMutex);
    if (const auto found = stale.find(surface.key.address); found != stale.end() && found->second.get() == &surface) {
        stale.erase(found);
        staleFlatDirty = true;
        staleFilter.InvalidateLocked();
    }
    staleCount.store(stale.size(), std::memory_order_release);
}

std::vector<std::shared_ptr<Surface>> SurfaceTable::StaleOverlapping(std::uint64_t address, std::uint64_t bytes) const {
    std::vector<std::shared_ptr<Surface>> found;
    if (staleCount.load(std::memory_order_acquire) == 0u || bytes == 0u) return found;
    std::lock_guard staleLock(staleMutex);
    if (stale.empty()) return found;
    const auto end = address + bytes;
    for (auto at = stale.lower_bound(address > staleSpan ? address - staleSpan : 0u); at != stale.end() && at->first < end; ++at) {
        const auto& surface = at->second;
        if (surface->key.address + surface->key.bytes > address) found.push_back(surface);
    }
    return found;
}

void SurfaceTable::rebuildStaleFlatLocked() const {
    if (!staleFlatDirty) return;
    staleFlat.clear();
    staleFlat.reserve(stale.size());
    std::uint64_t maxEnd = 0u;
    for (const auto& [addr, surface] : stale) {
        const auto sEnd = addr <= std::numeric_limits<std::uint64_t>::max() - surface->key.bytes ? addr + surface->key.bytes : std::numeric_limits<std::uint64_t>::max();
        maxEnd = std::max(maxEnd, sEnd);
        staleFlat.push_back({addr, sEnd, maxEnd, surface});
    }
    staleFlatDirty = false;
    staleFilter.PublishLocked(staleFlat);
}

void SurfaceTable::rebuildNewerFlatLocked() const {
    if (!newerFlatDirty) return;
    newerFlat.clear();
    newerFlat.reserve(newer.size());
    for (const auto& surface : newer) {
        if (surface == nullptr || !surface->seeded || surface->retired || !surface->gpuNewer) continue;
        const auto sBegin = surface->key.address;
        const auto sEnd = sBegin <= std::numeric_limits<std::uint64_t>::max() - surface->key.bytes ? sBegin + surface->key.bytes : std::numeric_limits<std::uint64_t>::max();
        newerFlat.push_back({sBegin, sEnd, 0u, surface});
    }
    std::sort(newerFlat.begin(), newerFlat.end(), [](const StaleSpan& a, const StaleSpan& b) { return a.begin < b.begin; });
    std::uint64_t maxEnd = 0u;
    for (auto& span : newerFlat) {
        maxEnd = std::max(maxEnd, span.end);
        span.prefixMaxEnd = maxEnd;
    }
    newerFlatDirty = false;
    newerFilter.PublishLocked(newerFlat);
}

std::vector<std::shared_ptr<Surface>> SurfaceTable::StaleOverlappingIn(std::span<const std::pair<std::uint64_t, std::uint64_t>> ranges) const {
    std::vector<std::shared_ptr<Surface>> found;
    if (staleCount.load(std::memory_order_acquire) == 0u || ranges.empty()) return found;
    if (staleFilter.DefinitivelyEmptyFor(ranges)) return found;
    std::lock_guard staleLock(staleMutex);
    rebuildStaleFlatLocked();
    if (staleFlat.empty()) return found;
    const std::uint64_t staleMin = staleFlat.front().begin;
    const std::uint64_t staleMaxEnd = staleFlat.back().prefixMaxEnd;
    const bool smallFlat = staleFlat.size() <= 32u;
    for (const auto& [address, bytes] : ranges) {
        if (bytes == 0u) continue;
        const auto end = address <= std::numeric_limits<std::uint64_t>::max() - bytes ? address + bytes : std::numeric_limits<std::uint64_t>::max();
        if (end <= staleMin || address >= staleMaxEnd) continue;
        auto it = smallFlat
            ? staleFlat.begin()
            : std::upper_bound(staleFlat.begin(), staleFlat.end(), address, [](std::uint64_t value, const StaleSpan& span) { return value < span.prefixMaxEnd; });
        for (; it != staleFlat.end() && it->begin < end; ++it) {
            if (it->end > address && std::ranges::none_of(found, [&](const auto& held) { return held.get() == it->surface.get(); })) found.push_back(it->surface);
        }
    }
    return found;
}

std::vector<std::shared_ptr<Surface>> SurfaceTable::GpuNewerOverlappingIn(std::span<const std::pair<std::uint64_t, std::uint64_t>> ranges) const {
    std::vector<std::shared_ptr<Surface>> found;
    if (newerCount.load(std::memory_order_acquire) == 0u || ranges.empty()) return found;
    if (newerFilter.DefinitivelyEmptyFor(ranges)) return found;
    std::lock_guard lock(mutex);
    if (newer.empty()) return found;
    rebuildNewerFlatLocked();
    if (newerFlat.empty()) return found;
    const std::uint64_t newerMin = newerFlat.front().begin;
    const std::uint64_t newerMaxEnd = newerFlat.back().prefixMaxEnd;
    const bool smallFlat = newerFlat.size() <= 32u;
    const bool multiRange = ranges.size() > 1u;
    for (const auto& [address, bytes] : ranges) {
        if (bytes == 0u) continue;
        const auto end = address <= std::numeric_limits<std::uint64_t>::max() - bytes ? address + bytes : std::numeric_limits<std::uint64_t>::max();
        if (end <= newerMin || address >= newerMaxEnd) continue;
        auto it = smallFlat
            ? newerFlat.begin()
            : std::upper_bound(newerFlat.begin(), newerFlat.end(), address, [](std::uint64_t value, const StaleSpan& span) { return value < span.prefixMaxEnd; });
        while (it != newerFlat.end() && it->begin < end) {
            if (it->end > address && it->surface->seeded && !it->surface->retired && it->surface->gpuNewer) {
                if (!multiRange || std::ranges::find(found, it->surface) == found.end()) found.push_back(it->surface);
            }
            ++it;
        }
    }
    return found;
}

bool SurfaceTable::HasStaleOverlapping(std::span<const std::pair<std::uint64_t, std::uint64_t>> ranges) const {
    if (staleCount.load(std::memory_order_acquire) == 0u || ranges.empty()) return false;
    const auto verdict = staleFilter.Query(ranges);
    if (verdict != SpanBloomFilter::Verdict::Unknown) return verdict == SpanBloomFilter::Verdict::Hit;
    std::lock_guard staleLock(staleMutex);
    rebuildStaleFlatLocked();
    if (staleFlat.empty()) return false;
    const std::uint64_t staleMin = staleFlat.front().begin;
    const std::uint64_t staleMaxEnd = staleFlat.back().prefixMaxEnd;
    const bool smallFlat = staleFlat.size() <= 32u;
    for (const auto& [address, bytes] : ranges) {
        if (bytes == 0u) continue;
        const auto end = address <= std::numeric_limits<std::uint64_t>::max() - bytes ? address + bytes : std::numeric_limits<std::uint64_t>::max();
        if (end <= staleMin || address >= staleMaxEnd) continue;
        auto it = smallFlat
            ? staleFlat.begin()
            : std::upper_bound(staleFlat.begin(), staleFlat.end(), address, [](std::uint64_t value, const StaleSpan& span) { return value < span.prefixMaxEnd; });
        for (; it != staleFlat.end() && it->begin < end; ++it) {
            if (it->end > address) return true;
        }
    }
    return false;
}

bool SurfaceTable::HasGpuNewerOverlapping(std::span<const std::pair<std::uint64_t, std::uint64_t>> ranges) const {
    if (newerCount.load(std::memory_order_acquire) == 0u || ranges.empty()) return false;
    const auto verdict = newerFilter.Query(ranges);
    if (verdict != SpanBloomFilter::Verdict::Unknown) return verdict == SpanBloomFilter::Verdict::Hit;
    std::lock_guard lock(mutex);
    if (newer.empty()) return false;
    rebuildNewerFlatLocked();
    if (newerFlat.empty()) return false;
    const std::uint64_t newerMin = newerFlat.front().begin;
    const std::uint64_t newerMaxEnd = newerFlat.back().prefixMaxEnd;
    const bool smallFlat = newerFlat.size() <= 32u;
    for (const auto& [address, bytes] : ranges) {
        if (bytes == 0u) continue;
        const auto end = address <= std::numeric_limits<std::uint64_t>::max() - bytes ? address + bytes : std::numeric_limits<std::uint64_t>::max();
        if (end <= newerMin || address >= newerMaxEnd) continue;
        auto it = smallFlat
            ? newerFlat.begin()
            : std::upper_bound(newerFlat.begin(), newerFlat.end(), address, [](std::uint64_t value, const StaleSpan& span) { return value < span.prefixMaxEnd; });
        for (; it != newerFlat.end() && it->begin < end; ++it) {
            if (it->end > address && it->surface->seeded && !it->surface->retired && it->surface->gpuNewer) return true;
        }
    }
    return false;
}

bool SurfaceTable::ChangedSinceWrite(const Surface& surface) const {
    std::lock_guard lock(mutex);
    const auto owner = OwnerOf(surface);
    if (shared.ChangedSincePrecise(surface.key.address, surface.key.bytes, surface.stamp, owner)) return true;
    std::uintptr_t writer = 0;
    if (!gpuWrites.ChangedSincePrecise(surface.key.address, surface.key.bytes, surface.imageStamp, owner, &writer)) return false;
    return writer != Events::TargetOwner;
}

bool SurfaceTable::ChangedOnlyByLiveRecords(const Surface& surface) const {
    std::lock_guard lock(mutex);
    if (shared.ChangedWithoutOwnerSince(surface.key.address, surface.key.bytes, surface.stamp) || gpuWrites.ChangedWithoutOwnerSince(surface.key.address, surface.key.bytes, surface.imageStamp)) return false;
    const auto own = OwnerOf(surface);
    const auto live = [&](std::uintptr_t owner) {
        if (owner == 0u || owner == own) return owner == own;
        for (const auto& [key, other] : surfaces) {
            if (OwnerOf(*other) == owner) return !other->retired && other->gpuNewer;
        }
        return false;
    };
    const auto sharedOwner = shared.ChangedOwner(surface.key.address, surface.key.bytes, surface.stamp);
    const auto writeOwner = gpuWrites.ChangedOwner(surface.key.address, surface.key.bytes, surface.imageStamp);
    return (sharedOwner == 0u || live(sharedOwner)) && (writeOwner == 0u || writeOwner == Events::TargetOwner || live(writeOwner));
}

bool SurfaceTable::ChangedWithoutOwnerSinceWrite(const Surface& surface) const {
    std::lock_guard lock(mutex);
    return shared.ChangedWithoutOwnerSince(surface.key.address, surface.key.bytes, surface.stamp) || gpuWrites.ChangedWithoutOwnerSince(surface.key.address, surface.key.bytes, surface.imageStamp);
}

void SurfaceTable::Touch(Surface& surface) {
    std::lock_guard lock(mutex);
    surface.used = ++clock;
}

bool SurfaceTable::RefreshIfChanged(const std::shared_ptr<Surface>& surface) {
    if (surface == nullptr) return false;
    {
        std::shared_lock lock(mutex);
        if (surface->retired || surface->gpuNewer || surface->mirrorStale || surface->state != State::Ready) return false;
        if (!shared.ChangedSince(surface->key.address, surface->key.bytes, surface->stamp, OwnerOf(*surface))) return false;
    }
    std::lock_guard lock(mutex);
    if (surface->retired || surface->gpuNewer || surface->mirrorStale || surface->state != State::Ready) return false;
    const auto serial = shared.Serial();
    if (!shared.ChangedSince(surface->key.address, surface->key.bytes, surface->stamp, OwnerOf(*surface))) return false;
    if (surface->speculative && !shared.ChangedByCpuSince(surface->key.address, surface->key.bytes, surface->stamp)) {
        surface->stamp = serial;
        return false;
    }
    static const bool coarse = std::getenv("APS5_RECODE_REFRESH_COARSE") != nullptr;
    if (!coarse && !shared.ChangedSincePrecise(surface->key.address, surface->key.bytes, surface->stamp, OwnerOf(*surface))) {
        surface->stamp = serial;
        return false;
    }
    if (watchesLife()) watchLife("refresh refills from memory", *surface, changeOf(*surface));
    surface->state = State::Pending;
    surface->refreshing = true;
    work.push_back(surface);
    hasWork.store(true, std::memory_order_release);
    counts.stale++;
    return true;
}

std::string SurfaceTable::ChangeOf(const Surface& surface) const {
    std::lock_guard lock(mutex);
    return changeOf(surface);
}

std::string SurfaceTable::changeOf(const Surface& surface) const {
    const auto own = OwnerOf(surface);
    const auto describe = [&](const char* log, std::uintptr_t owner) {
        std::string text = std::string(log) + " owner " + (owner == 0u ? std::string("none (CPU or untracked)") : std::to_string(owner));
        for (const auto& [key, other] : surfaces) {
            if (OwnerOf(*other) != owner || owner == 0u) continue;
            char held[160];
            std::snprintf(held, sizeof(held), ": record 0x%llx+0x%llx %ux%u depth %u mips %u format %u dimension %u%s", static_cast<unsigned long long>(key.address), static_cast<unsigned long long>(key.bytes), key.width, key.height, key.depth, key.mips, key.format, key.dimension, other->retired ? " (retired)" : "");
            return text + held;
        }
        return text + (owner == own ? ": itself" : ": not a live record");
    };
    if (shared.ChangedSince(surface.key.address, surface.key.bytes, surface.stamp, own)) {
        auto text = describe("shared", shared.ChangedOwner(surface.key.address, surface.key.bytes, surface.stamp));
        if (const auto* source = shared.SourceWithoutOwner(surface.key.address, surface.key.bytes, surface.stamp); source != nullptr) text += std::string("; ownerless change by ") + source;
        return text;
    }
    if (gpuWrites.ChangedSince(surface.key.address, surface.key.bytes, surface.imageStamp, own)) return describe("gpu writes", gpuWrites.ChangedOwner(surface.key.address, surface.key.bytes, surface.imageStamp));
    return "unchanged";
}

namespace {

constexpr std::size_t ChangedSurfaceBound = 65536u;

struct ChangedSurfaceLog {
    std::atomic<bool> on{false};
    std::atomic<bool> pending{false};
    std::mutex mutex;
    std::vector<const void*> surfaces;
    bool overflowed = false;
};

ChangedSurfaceLog& changedSurfaceLog() {
    static ChangedSurfaceLog log;
    return log;
}

}

std::uint64_t NextGeneration() {
    static std::atomic<std::uint64_t> next{1};
    return next.fetch_add(1, std::memory_order_relaxed);
}

void RaiseGeneration(Surface& surface) {
    surface.generation = NextGeneration();
    auto& log = changedSurfaceLog();
    if (!log.on.load(std::memory_order_relaxed)) return;
    std::lock_guard lock(log.mutex);
    if (log.surfaces.size() >= ChangedSurfaceBound) {
        log.surfaces.clear();
        log.overflowed = true;
    }
    log.surfaces.push_back(&surface);
    log.pending.store(true, std::memory_order_release);
}

namespace {

constexpr std::size_t ReadyImageBound = 1024u;

struct ReadyImageLog {
    std::atomic<bool> on{false};
    std::atomic<bool> pending{false};
    std::mutex mutex;
    std::vector<ReadyImage> images;
};

ReadyImageLog& readyImageLog() {
    static ReadyImageLog log;
    return log;
}

}

void LogReadyImages(bool on) {
    auto& log = readyImageLog();
    std::lock_guard lock(log.mutex);
    log.on.store(on, std::memory_order_relaxed);
    log.images.clear();
    log.pending.store(false, std::memory_order_release);
}

void NoteReadyImage(const ReadyImage& image) {
    auto& log = readyImageLog();
    if (!log.on.load(std::memory_order_relaxed) || image.address == 0u) return;
    std::lock_guard lock(log.mutex);
    if (log.images.size() >= ReadyImageBound) log.images.erase(log.images.begin(), log.images.begin() + ReadyImageBound / 2u);
    log.images.push_back(image);
    log.pending.store(true, std::memory_order_release);
}

bool HasReadyImages() {
    return readyImageLog().pending.load(std::memory_order_acquire);
}

std::vector<ReadyImage> TakeReadyImages() {
    auto& log = readyImageLog();
    std::lock_guard lock(log.mutex);
    log.pending.store(false, std::memory_order_release);
    return std::exchange(log.images, {});
}

void LogChangedSurfaces(bool on) {
    auto& log = changedSurfaceLog();
    std::lock_guard lock(log.mutex);
    log.on.store(on, std::memory_order_relaxed);
    log.surfaces.clear();
    log.overflowed = false;
    log.pending.store(false, std::memory_order_release);
}

bool HasChangedSurfaces() {
    return changedSurfaceLog().pending.load(std::memory_order_acquire);
}

std::vector<const void*> TakeChangedSurfaces(bool& overflowed) {
    auto& log = changedSurfaceLog();
    if (!log.pending.load(std::memory_order_acquire)) {
        overflowed = false;
        return {};
    }
    std::lock_guard lock(log.mutex);
    overflowed = std::exchange(log.overflowed, false);
    log.pending.store(false, std::memory_order_release);
    return std::exchange(log.surfaces, {});
}

Occupancy::Occupancy() : bits(new std::atomic<std::uint64_t>[Words]()), chunks(Chunks) {}

std::uint32_t& Occupancy::heldIn(std::uint64_t block) {
    if (block >= OccupancyFlatBlocks) return highCounts[block];
    auto& chunk = chunks[static_cast<std::size_t>(block / ChunkBlocks)];
    if (chunk == nullptr) chunk = std::make_unique<std::uint32_t[]>(ChunkBlocks);
    return chunk[static_cast<std::size_t>(block % ChunkBlocks)];
}

void Occupancy::set(std::uint64_t block, bool on) {
    if (block < OccupancyFlatBlocks) {
        const auto mask = std::uint64_t{1} << (block % 64u);
        if (on) bits[static_cast<std::size_t>(block / 64u)].fetch_or(mask, std::memory_order_release);
        else bits[static_cast<std::size_t>(block / 64u)].fetch_and(~mask, std::memory_order_release);
        return;
    }
    std::lock_guard lock(highMutex);
    if (on) high[block] = 1u;
    else high.erase(block);
    highCount.store(high.size(), std::memory_order_release);
}

void Occupancy::Add(std::uint64_t address, std::uint64_t bytes) {
    if (bytes == 0u) return;
    const auto first = address / OccupancyBlockBytes;
    const auto last = (address + bytes - 1u) / OccupancyBlockBytes;
    std::uint64_t added = 0u;
    std::size_t pendingWord = 0u;
    std::uint64_t pendingMask = 0u;
    for (auto block = first; block <= last; ++block) {
        if (heldIn(block)++ != 0u) continue;
        ++added;
        if (block < OccupancyFlatBlocks) {
            const auto word = static_cast<std::size_t>(block / 64u);
            const auto bit = std::uint64_t{1} << (block % 64u);
            if (pendingMask != 0u && word != pendingWord) {
                bits[pendingWord].fetch_or(pendingMask, std::memory_order_release);
                pendingMask = 0u;
            }
            pendingWord = word;
            pendingMask |= bit;
        } else {
            set(block, true);
        }
    }
    if (pendingMask != 0u) bits[pendingWord].fetch_or(pendingMask, std::memory_order_release);
    if (added != 0u) blocks.fetch_add(added, std::memory_order_relaxed);
}

void Occupancy::Remove(std::uint64_t address, std::uint64_t bytes) {
    if (bytes == 0u) return;
    const auto first = address / OccupancyBlockBytes;
    const auto last = (address + bytes - 1u) / OccupancyBlockBytes;
    std::uint64_t removed = 0u;
    std::size_t pendingWord = 0u;
    std::uint64_t pendingMask = 0u;
    for (auto block = first; block <= last; ++block) {
        auto& held = heldIn(block);
        if (held == 0u) {
            if (block >= OccupancyFlatBlocks) highCounts.erase(block);
            continue;
        }
        if (--held != 0u) continue;
        if (block >= OccupancyFlatBlocks) highCounts.erase(block);
        ++removed;
        if (block < OccupancyFlatBlocks) {
            const auto word = static_cast<std::size_t>(block / 64u);
            const auto bit = std::uint64_t{1} << (block % 64u);
            if (pendingMask != 0u && word != pendingWord) {
                bits[pendingWord].fetch_and(~pendingMask, std::memory_order_release);
                pendingMask = 0u;
            }
            pendingWord = word;
            pendingMask |= bit;
        } else {
            set(block, false);
        }
    }
    if (pendingMask != 0u) bits[pendingWord].fetch_and(~pendingMask, std::memory_order_release);
    if (removed != 0u) blocks.fetch_sub(removed, std::memory_order_relaxed);
}

bool Occupancy::Occupied(std::uint64_t address, std::uint64_t bytes) const {
    if (bytes == 0u || blocks.load(std::memory_order_relaxed) == 0u) return false;
    const auto first = address / OccupancyBlockBytes;
    const auto last = address + bytes - 1u < address ? ~std::uint64_t{0} / OccupancyBlockBytes : (address + bytes - 1u) / OccupancyBlockBytes;
    auto block = first;
    while (block <= last && block < OccupancyFlatBlocks) {
        const auto word = bits[static_cast<std::size_t>(block / 64u)].load(std::memory_order_acquire);
        const auto from = block % 64u;
        const auto span = std::min<std::uint64_t>(64u - from, last - block + 1u);
        const auto mask = (span == 64u ? ~std::uint64_t{0} : ((std::uint64_t{1} << span) - 1u)) << from;
        if ((word & mask) != 0u) return true;
        block += span;
    }
    if (block > last || highCount.load(std::memory_order_acquire) == 0u) return false;
    std::lock_guard lock(highMutex);
    if (last - block >= high.size()) {
        for (const auto& [held, count] : high) {
            if (held >= block && held <= last) return true;
        }
        return false;
    }
    for (; block <= last; ++block) {
        if (high.contains(block)) return true;
    }
    return false;
}

bool SurfaceTable::OccupiedIn(std::span<const std::pair<std::uint64_t, std::uint64_t>> ranges) const {
    return std::ranges::any_of(ranges, [&](const auto& range) { return occupancy.Occupied(range.first, range.second); });
}

void SurfaceTable::NoteStorageShape(const SurfaceKey& key) {
    if (key.samples > 1u) return;
    std::lock_guard lock(storageShapesMutex);
    if (storageShapes.size() >= 65536u) storageShapes.clear();
    storageShapes.insert(storageShapeKeyOf(key));
    storageShapeCount.store(storageShapes.size(), std::memory_order_release);
}

bool SurfaceTable::NeedsStorageShape(const SurfaceKey& key) const {
    if (key.samples > 1u) return false;
    if (storageShapeCount.load(std::memory_order_acquire) == 0u) return false;
    std::shared_lock lock(storageShapesMutex);
    return storageShapes.contains(storageShapeKeyOf(key));
}

void SurfaceTable::ClearStorageShapes() {
    std::lock_guard lock(storageShapesMutex);
    storageShapes.clear();
    storageShapeCount.store(0u, std::memory_order_release);
}

void SurfaceTable::indexSurface(const std::shared_ptr<Surface>& surface) {
    occupancy.Add(surface->key.address, surface->key.bytes);
    if (surface->key.bytes == 0u) return;
    const auto firstBucket = surface->key.address >> AddressBucketShift;
    const auto lastBucket = (surface->key.address + surface->key.bytes - 1u) >> AddressBucketShift;
    if (surface->key.bytes > IndexedSurfaceBytes || (lastBucket - firstBucket + 1u) > AddressBucketSpanLimit) {
        large.push_back(surface);
        return;
    }
    for (auto b = firstBucket; b <= lastBucket; ++b) addressBuckets[b].push_back(surface);
}

void SurfaceTable::unindexSurface(const Surface& surface) {
    occupancy.Remove(surface.key.address, surface.key.bytes);
    std::erase_if(large, [&](const std::shared_ptr<Surface>& held) { return held.get() == &surface; });
    if (surface.key.bytes != 0u && surface.key.bytes <= IndexedSurfaceBytes) {
        const auto firstBucket = surface.key.address >> AddressBucketShift;
        const auto lastBucket = (surface.key.address + surface.key.bytes - 1u) >> AddressBucketShift;
        if ((lastBucket - firstBucket + 1u) <= AddressBucketSpanLimit) {
            for (auto b = firstBucket; b <= lastBucket; ++b) {
                const auto it = addressBuckets.find(b);
                if (it == addressBuckets.end()) continue;
                auto& bucket = it->second;
                for (std::size_t i = 0; i < bucket.size(); ++i) {
                    if (bucket[i].get() != &surface) continue;
                    bucket[i] = std::move(bucket.back());
                    bucket.pop_back();
                    break;
                }
                if (bucket.empty()) addressBuckets.erase(it);
            }
        }
    }
    Events::Images().Note(surface.key.address, surface.key.bytes, Events::ImageSetOwner);
}

template<typename TVisit>
bool SurfaceTable::visitOverlapping(std::uint64_t address, std::uint64_t bytes, TVisit&& visit) const {
    if (bytes == 0u || !occupancy.Occupied(address, bytes)) return false;
    const auto end = address + bytes;
    for (const auto& surface : large) {
        if (surface->key.address < end && address < surface->key.address + surface->key.bytes && visit(surface)) return true;
    }
    if (addressBuckets.empty()) return false;
    const auto firstBucket = address >> AddressBucketShift;
    const auto lastBucket = (end - 1u) >> AddressBucketShift;
    const auto visitBucket = [&](std::uint64_t b, const std::vector<std::shared_ptr<Surface>>& bucket) {
        for (const auto& surface : bucket) {
            const auto& key = surface->key;
            if (b > firstBucket && (key.address >> AddressBucketShift) < b) continue;
            if (key.address < end && address < key.address + key.bytes && visit(surface)) return true;
        }
        return false;
    };
    if ((lastBucket - firstBucket) < addressBuckets.size()) {
        for (auto b = firstBucket; b <= lastBucket; ++b) {
            const auto it = addressBuckets.find(b);
            if (it != addressBuckets.end() && visitBucket(b, it->second)) return true;
        }
    } else {
        for (const auto& [b, bucket] : addressBuckets) {
            if (b >= firstBucket && b <= lastBucket && visitBucket(b, bucket)) return true;
        }
    }
    return false;
}

void SurfaceTable::OverlappingInto(std::uint64_t address, std::uint64_t bytes, std::vector<std::shared_ptr<Surface>>& out) const {
    out.clear();
    std::lock_guard lock(mutex);
    static_cast<void>(visitOverlapping(address, bytes, [&](const std::shared_ptr<Surface>& surface) {
        out.push_back(surface);
        return false;
    }));
}

std::vector<std::shared_ptr<Surface>> SurfaceTable::Overlapping(std::uint64_t address, std::uint64_t bytes) const {
    std::vector<std::shared_ptr<Surface>> overlapping;
    OverlappingInto(address, bytes, overlapping);
    return overlapping;
}

bool SurfaceTable::Holds(std::uint64_t address, std::uint64_t bytes) const {
    std::lock_guard lock(mutex);
    return visitOverlapping(address, bytes, [](const std::shared_ptr<Surface>&) { return true; });
}

bool SurfaceTable::HoldsSeededBacking(const SurfaceKey& key) const {
    std::lock_guard lock(mutex);
    return visitOverlapping(key.address, key.bytes, [&](const std::shared_ptr<Surface>& surface) { return surface->seeded && !surface->retired && SameBacking(surface->key, key); });
}

void SurfaceTable::NoteRefused(std::string_view reason) {
    std::lock_guard lock(mutex);
    refusedImages++;
    const auto found = std::ranges::find(refusals, reason, &std::pair<std::string, std::uint64_t>::first);
    if (found != refusals.end()) found->second++;
    else if (refusals.size() < 16u) refusals.emplace_back(std::string(reason), 1u);
}

bool SurfaceTable::RetiredSince(std::uint64_t& cursor, std::vector<const Surface*>& out) const {
    std::lock_guard lock(mutex);
    const auto latest = retirements.load(std::memory_order_acquire);
    if (cursor >= latest) return true;
    if (retiredLog.empty() || retiredLog.front().first > cursor + 1u) {
        cursor = latest;
        return false;
    }
    const auto from = std::partition_point(retiredLog.begin(), retiredLog.end(), [&](const auto& entry) { return entry.first <= cursor; });
    for (auto entry = from; entry != retiredLog.end(); ++entry) out.push_back(entry->second);
    cursor = latest;
    return true;
}

void SurfaceTable::noteCreatedLocked(std::uint64_t address) {
    createdLog.emplace_back(creations.fetch_add(1, std::memory_order_release) + 1u, address);
    if (createdLog.size() > RetiredLogEntries) createdLog.pop_front();
}

bool SurfaceTable::CreatedSince(std::uint64_t& cursor, std::vector<std::uint64_t>& addresses) const {
    std::lock_guard lock(mutex);
    const auto latest = creations.load(std::memory_order_acquire);
    if (cursor >= latest) return true;
    if (createdLog.empty() || createdLog.front().first > cursor + 1u) {
        cursor = latest;
        return false;
    }
    const auto from = std::partition_point(createdLog.begin(), createdLog.end(), [&](const auto& entry) { return entry.first <= cursor; });
    for (auto entry = from; entry != createdLog.end(); ++entry) addresses.push_back(entry->second);
    cursor = latest;
    return true;
}

void SurfaceTable::Retire(const std::shared_ptr<Surface>& surface, const char* why) {
    std::uint64_t clearAddress = 0;
    std::uint64_t clearBytes = 0;
    {
    std::lock_guard lock(mutex);
    if (surface == nullptr || surface->retired) return;
    clearAddress = surface->key.address;
    clearBytes = surface->key.bytes;
    watchLife("retired", *surface, why);
    surface->retired = true;
    surface->gpuNewer = false;
    static_cast<void>(surface->ReleaseSlotOwner());
    RaiseGeneration(*surface);
    if (recentlyRetired.size() >= 8192u) {
        recentlyRetired.clear();
        recentlyRetiredWhy.clear();
    }
    recentlyRetired[surface->key] = surface->device;
    if (talliesRecreations()) recentlyRetiredWhy[surface->key] = why != nullptr ? why : "unnamed";
    retiredSurfaces.push_back(surface);
    const auto serial = retirements.fetch_add(1, std::memory_order_release) + 1u;
    retiredLog.emplace_back(serial, surface.get());
    if (retiredLog.size() > RetiredLogEntries) retiredLog.pop_front();
    if (parksShapes() && surface->device != nullptr) parkLocked(surface->key, surface->device);
    dropStale(*surface);
    const auto found = surfaces.find(surface->key);
    if (found != surfaces.end() && found->second == surface) {
        unindexSurface(*surface);
        heldBytes -= surface->key.bytes;
        if (budget != 0u && heldBytes <= budget - budget / 8u) evictRetryBytes = 0u;
        surfaces.erase(found);
    }
    if (!newer.empty() && std::erase_if(newer, [&](const std::shared_ptr<Surface>& other) { return other == surface; }) != 0u) {
        newerFlatDirty = true;
        newerFilter.InvalidateLocked();
        newerCount.store(newer.size(), std::memory_order_release);
    }
    counts.retired++;
    }
    if (clearBytes != 0u && clearBytes <= (256ull << 10u)) MemoryCore::Get().ClearWhole(clearAddress, clearBytes);
}

std::shared_ptr<Surface> SurfaceTable::Seed(const std::shared_ptr<Surface>& surface) {
    std::lock_guard lock(mutex);
    if (surface == nullptr || surface->seeded) return surface;
    surface->seeded = true;
    noteCreatedLocked(surface->key.address);
    if (surface->gpuNewer) {
        newerFlatDirty = true;
        newerFilter.InvalidateLocked();
    }
    RaiseGeneration(*surface);
    if (surface->state == State::Pending && !surface->gpuNewer) {
        work.push_back(surface);
        hasWork.store(true, std::memory_order_release);
    }
    return surface;
}

std::string SurfaceTable::OwnersLine() const {
    std::lock_guard lock(mutex);
    std::string line = "image records: " + std::to_string(surfaces.size()) + " holding " + std::to_string(heldBytes >> 20u) + " MiB; images the records refused " + std::to_string(refusedImages);
    for (const auto& [reason, count] : refusals) line += " [" + reason + " " + std::to_string(count) + "]";
    return line;
}

void SurfaceTable::Requeue(const std::shared_ptr<Surface>& surface) {
    std::lock_guard lock(mutex);
    surface->refreshing = false;
    work.push_back(surface);
    hasWork.store(true, std::memory_order_release);
}

TableCounts SurfaceTable::TakeCounts() {
    std::lock_guard lock(mutex);
    const auto taken = counts;
    counts = {};
    return taken;
}

std::size_t SurfaceTable::Size() const {
    std::lock_guard lock(mutex);
    return surfaces.size();
}

std::uint64_t SurfaceTable::HeldBytes() const {
    std::lock_guard lock(mutex);
    return heldBytes;
}

std::uint64_t SurfaceTable::ParkedMemory() const {
    std::lock_guard lock(mutex);
    return parkedBytes;
}

void SetMemoryReliefHook(MemoryReliefHook hook) {
    memoryReliefHook.store(hook, std::memory_order_release);
}

std::uint64_t SurfaceTable::UseClock() const {
    std::lock_guard lock(mutex);
    return clock;
}

std::uint64_t SurfaceTable::IdleBytes(std::uint64_t since) const {
    std::lock_guard lock(mutex);
    std::uint64_t bytes = 0;
    for (const auto& [key, surface] : surfaces) {
        if (surface->used < since) bytes += surface->key.bytes;
    }
    return bytes;
}

std::string SurfaceTable::Kinds() const {
    struct Group {
        std::uint64_t count = 0;
        std::uint64_t bytes = 0;
    };
    std::map<std::tuple<bool, std::uint32_t, std::uint32_t, std::uint32_t, std::uint32_t, std::uint32_t>, Group> groups;
    Group totals[2];
    std::uint64_t covered[2]{};
    std::vector<std::pair<std::uint64_t, std::uint64_t>> spans[2];
    {
        std::lock_guard lock(mutex);
        for (const auto& [key, surface] : surfaces) {
            const bool written = surface->lastWriter != 0u || surface->gpuNewer;
            auto& group = groups[{written, key.width, key.height, key.depth, key.format, key.mips}];
            group.count++;
            group.bytes += key.bytes;
            totals[written ? 1 : 0].count++;
            totals[written ? 1 : 0].bytes += key.bytes;
            spans[written ? 1 : 0].emplace_back(key.address, key.address + key.bytes);
        }
    }
    for (std::size_t kind = 0; kind < 2u; ++kind) {
        std::sort(spans[kind].begin(), spans[kind].end());
        std::uint64_t end = 0;
        for (const auto& [from, to] : spans[kind]) {
            if (to <= end) continue;
            covered[kind] += to - std::max(from, end);
            end = to;
        }
    }
    std::vector<std::pair<std::uint64_t, std::string>> rows;
    for (const auto& [key, group] : groups) {
        char text[128];
        std::snprintf(text, sizeof(text), "%s %ux%ux%u format %u mips %u x%llu %llu MiB", std::get<0>(key) ? "written" : "memory", std::get<1>(key), std::get<2>(key), std::get<3>(key), std::get<4>(key), std::get<5>(key), static_cast<unsigned long long>(group.count), static_cast<unsigned long long>(group.bytes >> 20u));
        rows.emplace_back(group.bytes, text);
    }
    std::sort(rows.begin(), rows.end(), [](const auto& left, const auto& right) { return left.first > right.first; });
    char head[256];
    std::snprintf(head, sizeof(head), "[recode-image-kinds] by guest bytes: made from memory %llu records %llu MiB over %llu MiB of memory; GPU-written %llu records %llu MiB over %llu MiB of memory; largest:", static_cast<unsigned long long>(totals[0].count), static_cast<unsigned long long>(totals[0].bytes >> 20u), static_cast<unsigned long long>(covered[0] >> 20u), static_cast<unsigned long long>(totals[1].count), static_cast<unsigned long long>(totals[1].bytes >> 20u), static_cast<unsigned long long>(covered[1] >> 20u));
    std::string line = head;
    for (std::size_t index = 0; index < rows.size() && index < 24u; ++index) line += (index == 0u ? " " : "; ") + rows[index].second;
    return line + "\n";
}

std::vector<std::pair<std::uint64_t, std::uint64_t>> SurfaceTable::Spans(bool written) const {
    std::lock_guard lock(mutex);
    std::vector<std::pair<std::uint64_t, std::uint64_t>> spans;
    for (const auto& [key, surface] : surfaces) {
        if ((surface->lastWriter != 0u) == written) spans.emplace_back(key.address, key.bytes);
    }
    return spans;
}

SurfaceTable::MirrorSpans SurfaceTable::SpansForMirror(std::uint64_t quietBefore) const {
    std::lock_guard lock(mutex);
    MirrorSpans spans;
    for (const auto& [key, surface] : surfaces) {
        if (surface->lastWriter != 0u || surface->gpuNewer || surface->mirrorStale) {
            spans.written.emplace_back(key.address, key.bytes);
            continue;
        }
        const bool quiet = surface->state == State::Ready && !surface->refreshing && !surface->retired && surface->mirrorUse != 0u && surface->mirrorUse < quietBefore;
        (quiet ? spans.quiet : spans.busy).emplace_back(key.address, key.bytes);
    }
    return spans;
}

std::pair<std::uint64_t, std::uint64_t> SurfaceTable::RetiredAlive() const {
    std::lock_guard lock(mutex);
    std::erase_if(retiredSurfaces, [](const std::weak_ptr<Surface>& surface) { return surface.expired(); });
    std::uint64_t bytes = 0;
    for (const auto& weak : retiredSurfaces) {
        if (const auto surface = weak.lock()) bytes += surface->key.bytes;
    }
    return {retiredSurfaces.size(), bytes};
}

void SurfaceTable::ReleaseAllStorageSlotOwners() {
    std::lock_guard lock(mutex);
    for (const auto& [key, surface] : surfaces) {
        if (surface != nullptr) static_cast<void>(surface->ReleaseStorageSlotOwner());
    }
}

}
