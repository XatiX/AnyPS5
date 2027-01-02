#include "prx/libSceAgcDriver/Unified/src/Resolve/Resolver.hpp"

namespace AgcDriver::Unified::Resolve {

namespace {

constexpr std::uint32_t MultisampleShape = 4u;
constexpr std::uint32_t MultisampleArrayShape = 5u;

inline std::optional<Heap::ResolvedImage> Resolver::image(const Heap::SlotRequest& request) {
    if ((request.flags & Heap::RequestFlag::Storage) != 0u) return storageImage(request);
    if (!firstImage.load(std::memory_order_relaxed) && !firstImage.exchange(true, std::memory_order_relaxed)) {
        std::fprintf(stderr, "[recode-resolve] first image lookup\n");
    }
    if (surfaces != nullptr && ownedByRecord(request)) return deferredImage(request);
    if (surfaces != nullptr) {
        bool fallback = false;
        auto resolved = surfaceImage(request, fallback);
        if (!fallback) return resolved;
    }
    return deferredImage(request);
}

inline std::optional<Heap::ResolvedImage> Resolver::deferredImage(const Heap::SlotRequest& request) {
    if (const auto span = decodedSpanCached(request.words)) {
        Heap::ResolvedImage deferred;
        deferred.memory = *span;
        deferred.deferred = true;
        return deferred;
    }
    try {
        const auto resource = Graphics::DecodeTextureResource(request.words);
        Heap::ResolvedImage deferred;
        deferred.memory = {resource.baseAddress, Graphics::SurfaceGuestBytes(resource)};
        deferred.deferred = true;
        return deferred;
    } catch (const std::exception& error) {
        noteSurfaceReason(std::string("deferred image: ") + error.what());
        return std::nullopt;
    }
}

inline void Resolver::noteTargetWrites(std::span<const GuestUse> uses) {
    if (uses.empty()) return;
    struct TargetCache {
        std::array<std::pair<std::uint64_t, std::uint64_t>, 64> slots{};
        static std::size_t slotOf(std::uint64_t address, std::uint64_t size) noexcept {
            const auto h = address * 0x9e3779b97f4a7c15ull ^ (size * 0xc2b2ae3d27d4eb4full);
            return static_cast<std::size_t>((h ^ (h >> 32u)) & 63u);
        }
    };
    static FastTls<TargetCache> cacheTls;
    auto& cache = cacheTls.Get();
    bool anyUnseen = false;
    for (const auto& use : uses) {
        if (!use.write || use.size == 0u) continue;
        const auto& slot = cache.slots[TargetCache::slotOf(use.address, use.size)];
        if (slot.first != use.address || slot.second != use.size) {
            anyUnseen = true;
            break;
        }
    }
    if (!anyUnseen) return;
    bool anyMissing = false;
    {
        std::shared_lock lock(writtenTargetsMutex);
        for (const auto& use : uses) {
            if (!use.write || use.size == 0u) continue;
            if (!writtenTargets.contains({use.address, use.size})) {
                anyMissing = true;
                break;
            }
            cache.slots[TargetCache::slotOf(use.address, use.size)] = {use.address, use.size};
        }
    }
    if (!anyMissing) return;
    std::lock_guard lock(writtenTargetsMutex);
    for (const auto& use : uses) {
        if (!use.write || use.size == 0u) continue;
        const bool inserted = writtenTargets.emplace(use.address, use.size).second;
        cache.slots[TargetCache::slotOf(use.address, use.size)] = {use.address, use.size};
        if (inserted) Events::GpuWrites().Note(use.address, use.size, Events::TargetOwner);
    }
}

inline void Resolver::noteSurfaceReason(const std::string& why) {
    std::lock_guard lock(recordMutex);
    if (seenSurfaceReasons.insert(why).second) std::fprintf(stderr, "[recode-resolve] first surface refusal: %s\n", why.c_str());
    if (surfaceReasons.size() < 16u || surfaceReasons.contains(why)) surfaceReasons[why]++;
}

inline std::optional<Heap::ResolvedImage> Resolver::storageImage(const Heap::SlotRequest& request) {
    const auto shape = (request.kind - Heap::LastSampledKind - 1u) % StorageShapes;
    if (shape == MultisampleShape || shape == MultisampleArrayShape) {
        noteSurfaceReason("storage: multisampled");
        return std::nullopt;
    }
    try {
        const auto resource = Graphics::DecodeTextureResource(request.words);
        if (resource.mipCount == 0u) return std::nullopt;
        if (resource.dimension == Graphics::TextureDimension::k2DMsaa) {
            noteSurfaceReason("storage: multisampled surface");
            return std::nullopt;
        }
        Heap::ResolvedImage deferred;
        deferred.memory = {resource.baseAddress, Graphics::SurfaceGuestBytes(resource)};
        deferred.deferred = true;
        if ((request.flags & Heap::RequestFlag::Written) != 0u) {
            const GuestUse use{deferred.memory.address, deferred.memory.bytes, true};
            if (const auto record = storageRecordFor(request)) static_cast<void>(Events::GpuWrites().Note(record->key.address, record->key.bytes, Images::OwnerOf(*record)));
            else noteTargetWrites(std::span<const GuestUse>(&use, 1));
            if (!(surfaces != nullptr)) {
                const auto begin = deferred.memory.address;
                const auto end = begin + deferred.memory.bytes;
                if (end > begin) {
                    std::lock_guard lock(storageWrittenMutex);
                    auto it = storageWritten.upper_bound(begin);
                    if (it != storageWritten.begin() && std::prev(it)->second >= begin) --it;
                    if (it == storageWritten.end() || it->first > begin || it->second < end) {
                        auto mergedBegin = begin;
                        auto mergedEnd = end;
                        while (it != storageWritten.end() && it->first <= mergedEnd) {
                            mergedBegin = std::min(mergedBegin, it->first);
                            mergedEnd = std::max(mergedEnd, it->second);
                            it = storageWritten.erase(it);
                        }
                        storageWritten.emplace(mergedBegin, mergedEnd);
                        storageWrittenVersion.fetch_add(1, std::memory_order_release);
                    }
                }
            }
        }
        return deferred;
    } catch (const std::exception& error) {
        bool firstSeen = false;
        {
            std::lock_guard lock(recordMutex);
            firstSeen = seenSurfaceReasons.insert(std::string("words of storage: ") + error.what()).second;
        }
        if (firstSeen) {
            const auto& words = request.words;
            std::fprintf(stderr, "[recode-resolve] storage descriptor refused (%s): %08x %08x %08x %08x %08x %08x %08x %08x, kind %u, flags 0x%x\n", error.what(), words[0], words[1], words[2], words[3], words[4], words[5], words[6], words[7], request.kind, request.flags);
        }
        noteSurfaceReason(std::string("storage: ") + error.what());
        return std::nullopt;
    }
}

inline std::optional<Heap::ResolvedImage> Resolver::surfaceImage(const Heap::SlotRequest& request, bool& fallback) {
    std::string why;
    const auto key = Images::KeyOf(request.words, why);
    std::optional<Images::Found> found;
    std::uint64_t view = 0;
    if (key.has_value()) found = surfaces->Find(key->surface, request.words, why);
    if (found.has_value() && found->gpuWritten) {
        fallback = true;
        return std::nullopt;
    }
    std::shared_ptr<Images::DeviceSurface> dev;
    if (found.has_value()) {
        dev = found->surface->LoadDevice();
        if (dev != nullptr) view = dev->View(key->view, request.kind, why);
    }
    if (view == 0u || dev == nullptr) {
        surfaceRefusals.fetch_add(1u, std::memory_order_relaxed);
        noteSurfaceReason(why);
        fallback = true;
        return std::nullopt;
    }
    Heap::ResolvedImage resolved;
    resolved.image = {view, dev->Layout(), found->surface, std::move(dev)};
    resolved.memory = {key->surface.address, key->surface.bytes};
    return resolved;
}

inline std::optional<Heap::ResolvedSampler> Resolver::sampler(const Heap::SlotRequest& request) {
    if (context->samplerCache == nullptr) return std::nullopt;
    try {
        Graphics::BorderColor color{};
        const bool captured = (request.flags & Heap::RequestFlag::TableColor) != 0u;
        if (captured) std::ranges::copy(std::span(request.words).last(4), color.begin());
        const auto found = context->samplerCache->Get(*context, std::span<const std::uint32_t>(request.words).first(4), (request.flags & Heap::RequestFlag::Compare) != 0u, (request.flags & Heap::RequestFlag::Unnormalized) != 0u, (request.flags & Heap::RequestFlag::TableSampler) == 0u, (request.flags & Heap::RequestFlag::IntegerBorder) != 0u, std::nullopt, captured ? &color : nullptr, (request.flags & Heap::RequestFlag::Scaled) != 0u);
        if (found == nullptr) return std::nullopt;
        return Heap::ResolvedSampler{reinterpret_cast<std::uint64_t>(found->Handle()), found};
    } catch (const std::exception& error) {
        noteSurfaceReason(std::string("sampler: ") + error.what());
        return std::nullopt;
    }
}

inline std::size_t Resolver::tableMemoBudgetBytes() {
    static const std::size_t bytes = []() -> std::size_t {
        const auto total = BuildBudget::TotalMemoryBytes();
        if (total == 0u) return std::size_t{512} << 20u;
        return static_cast<std::size_t>(std::clamp<std::uint64_t>(total / 32u, Tables::ResolutionBytes, std::uint64_t{1024} << 20u));
    }();
    return bytes;
}

}

}
