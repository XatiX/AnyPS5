#include "prx/libSceAgcDriver/Unified/include/Heap.hpp"
#include <algorithm>
#include <utility>

namespace AgcDriver::Unified::Heap {

namespace {

constexpr std::size_t LargeTable = 1024;
constexpr std::chrono::milliseconds VainSweepPause{5};
constexpr std::chrono::seconds CrowdedSweepPause{1};

bool SameControlBlock(const std::weak_ptr<const void>& a, const std::shared_ptr<const void>& b) {
    return !a.owner_before(b) && !b.owner_before(a);
}

bool NamesAnotherView(const std::weak_ptr<const void>& known, const std::shared_ptr<const void>& asked) {
    if (asked != nullptr) return !SameControlBlock(known, asked);
    const std::weak_ptr<const void> none;
    return known.expired() && (known.owner_before(none) || none.owner_before(known));
}

void AttachOwner(std::weak_ptr<const void>& primary, std::vector<std::weak_ptr<const void>>& extras, const std::shared_ptr<const void>& next) {
    if (!primary.expired() && SameControlBlock(primary, next)) return;
    std::erase_if(extras, [](const std::weak_ptr<const void>& held) { return held.expired(); });
    for (const auto& held : extras) {
        if (SameControlBlock(held, next)) return;
    }
    if (!primary.expired()) extras.push_back(std::move(primary));
    primary = next;
}

}

std::uint32_t WideSlotsWithin(std::uint32_t sampledSlots, std::uint32_t wanted, std::uint32_t limit) {
    constexpr std::uint64_t OtherSets = 16384;
    if (wanted <= sampledSlots) return sampledSlots;
    if (limit == 0u) return wanted;
    const auto taken = static_cast<std::uint64_t>(sampledSlots) * (LastSampledKind - FirstImageKind) + OtherSets;
    if (limit <= taken + sampledSlots) return sampledSlots;
    return static_cast<std::uint32_t>(std::min<std::uint64_t>(wanted, limit - taken));
}

SlotTable::SlotTable(HeapDevice& device, std::uint32_t sampledSlots, std::uint32_t samplerSlots, std::uint32_t storageSlots, std::uint32_t wideSlots) : device(device), sampledSlots(sampledSlots), samplerSlots(samplerSlots), storageSlots(storageSlots), wideSlots(std::max(wideSlots, sampledSlots)) {}

std::uint32_t SlotTable::Capacity(std::uint32_t kind) const noexcept {
    if (kind == WideSampledKind) return wideSlots;
    return kind <= LastSampledKind ? sampledSlots : storageSlots;
}

std::size_t SlotTable::sweepLocked(KindSlots& table) {
    auto freed = std::erase_if(table.slots, [&](const auto& entry) {
        if (entry.second.Alive()) return false;
        table.free.push_back(entry.second.index);
        return true;
    });
    if (!table.retired.empty()) {
        freed += std::erase_if(table.retired, [&](const Entry& entry) {
            if (entry.Alive()) return false;
            table.free.push_back(entry.index);
            return true;
        });
    }
    table.sweptAt = std::chrono::steady_clock::now();
    table.sweptInVain = freed == 0u;
    counts.sweeps++;
    return freed;
}

void SlotTable::updateSampledPressureLocked(std::uint32_t kind) {
    if (kind > LastSampledKind) return;
    auto& table = kinds[kind];
    const auto capacity = Capacity(kind);
    if (table.Remaining(capacity) < capacity / 4u) {
        if (std::chrono::steady_clock::now() - table.sweptAt < CrowdedSweepPause) return;
        static_cast<void>(sweepLocked(table));
    } else if (!table.crowded) {
        return;
    }
    table.crowded = table.Remaining(capacity) < capacity / 4u;
    sampledPressure.store(std::any_of(kinds.begin() + FirstImageKind, kinds.begin() + LastSampledKind + 1u, [](const KindSlots& slots) { return slots.crowded; }), std::memory_order_release);
}

void SlotTable::updateStoragePressureLocked(std::uint32_t kind) noexcept {
    if (kind <= LastSampledKind || kind > LastStorageKind || storageSlots <= 1u) return;
    const auto& table = kinds[kind];
    const auto remaining = (storageSlots > table.next ? storageSlots - table.next : 0u) + static_cast<std::uint32_t>(table.free.size());
    const auto reserve = std::min<std::uint32_t>(512u, storageSlots / 4u);
    kindPressured[kind] = remaining <= reserve;
    bool any = false;
    for (auto k = LastSampledKind + 1u; k <= LastStorageKind; ++k) {
        if (kindPressured[k]) {
            any = true;
            break;
        }
    }
    storagePressure.store(any, std::memory_order_release);
}

std::size_t SlotTable::SweepStorage() {
    std::lock_guard lock(mutex);
    std::size_t freed = 0;
    for (auto kind = LastSampledKind + 1u; kind <= LastStorageKind; ++kind) {
        freed += sweepLocked(kinds[kind]);
        updateStoragePressureLocked(kind);
    }
    return freed;
}

std::uint32_t SlotTable::ImageSlot(std::uint32_t kind, const ImageRef& image, std::uint32_t minFreeSlots) {
    const auto capacity = Capacity(kind);
    if (kind < FirstImageKind || kind > LastStorageKind || capacity <= 1u || image.view == 0u || image.owner == nullptr) return NoSlot;
    std::lock_guard lock(mutex);
    auto& table = kinds[kind];
    const SlotKey slotKey{image.view, image.layout};
    if (const auto found = table.slots.find(slotKey); found != table.slots.end()) {
        auto& entry = found->second;
        const bool alive = entry.Alive();
        const bool sameView = !NamesAnotherView(entry.viewOwner, image.viewOwner) && (alive || image.viewOwner != nullptr);
        if (sameView) {
            if (alive) {
                AttachOwner(entry.owner, entry.extraOwners, image.owner);
            } else {
                entry.extraOwners.clear();
                entry.owner = image.owner;
            }
            counts.hits++;
            return entry.index;
        }
        const std::weak_ptr<const void> none;
        const bool hadNamedView = entry.viewOwner.owner_before(none) || none.owner_before(entry.viewOwner);
        if (alive && hadNamedView && !entry.viewOwner.expired()) {
            table.retired.push_back(std::move(entry));
            table.slots.erase(found);
            counts.replaced++;
        } else {
            if (alive && !hadNamedView) {
                AttachOwner(entry.owner, entry.extraOwners, image.owner);
            } else {
                entry.extraOwners.clear();
                entry.owner = image.owner;
            }
            entry.viewOwner = image.viewOwner;
            device.WriteImage(kind, entry.index, image.view, image.layout);
            counts.writes++;
            if (alive) counts.replaced++;
            else counts.recycled++;
            return entry.index;
        }
    }
    auto remaining = table.Remaining(capacity);
    if (remaining == 0u || (minFreeSlots != 0u && remaining <= minFreeSlots)) {
        const bool waits = table.sweptInVain && table.slots.size() >= LargeTable && std::chrono::steady_clock::now() - table.sweptAt < VainSweepPause;
        if (!waits) static_cast<void>(sweepLocked(table));
        remaining = table.Remaining(capacity);
    }
    if (minFreeSlots != 0u && remaining <= minFreeSlots) {
        if (kind > LastSampledKind) updateStoragePressureLocked(kind);
        return NoSlot;
    }
    std::uint32_t index = NoSlot;
    if (!table.free.empty()) {
        index = table.free.back();
        table.free.pop_back();
        counts.recycled++;
    } else if (table.next < capacity) {
        index = table.next++;
    } else {
        counts.full++;
        if (kind > LastSampledKind) updateStoragePressureLocked(kind);
        else updateSampledPressureLocked(kind);
        return NoSlot;
    }
    table.slots.emplace(slotKey, Entry{index, image.owner, image.viewOwner, {}});
    device.WriteImage(kind, index, image.view, image.layout);
    counts.writes++;
    if (kind > LastSampledKind) updateStoragePressureLocked(kind);
    else updateSampledPressureLocked(kind);
    return index;
}

std::uint32_t SlotTable::SamplerSlot(std::uint64_t sampler, std::shared_ptr<const void> keep) {
    if (sampler == 0u) return NoSlot;
    std::lock_guard lock(mutex);
    if (const auto found = samplers.find(sampler); found != samplers.end()) {
        counts.hits++;
        return found->second;
    }
    if (nextSampler >= samplerSlots) {
        counts.full++;
        return NoSlot;
    }
    const auto index = nextSampler++;
    samplers.emplace(sampler, index);
    keptSamplers.push_back(std::move(keep));
    device.WriteSampler(index, sampler);
    counts.writes++;
    return index;
}

SlotCounts SlotTable::Counts() const {
    std::lock_guard lock(mutex);
    auto now = counts;
    double most = -1.0;
    for (auto kind = FirstImageKind; kind <= LastStorageKind; ++kind) {
        const auto capacity = Capacity(kind);
        const auto used = static_cast<std::uint32_t>(kinds[kind].slots.size());
        const auto share = capacity != 0u ? static_cast<double>(used) / capacity : 0.0;
        if (share <= most) continue;
        most = share;
        now.fullestKind = kind;
        now.fullestSlots = used;
        now.fullestCapacity = capacity;
    }
    return now;
}

std::size_t Memo::KeyHash::operator()(const DescriptorKey& key) const {
    std::uint64_t hash = 0xcbf29ce484222325ull ^ key.kind;
    for (const auto word : key.words) hash = (hash ^ word) * 0x100000001b3ull;
    return static_cast<std::size_t>(hash ^ (hash >> 32u));
}

Memo::Memo(const Events::ChangeLog& shared, const Events::ChangeLog& images, std::size_t bound) : shared(shared), images(images), bound(bound == 0u ? 1u : bound) {}

std::optional<std::uint32_t> Memo::Find(const DescriptorKey& key, Span* image, std::shared_ptr<const void>* owner) {
    const auto found = entries.find(key);
    if (found == entries.end()) {
        counts.misses++;
        return std::nullopt;
    }
    const auto& entry = found->second;
    auto strong = entry.owner.lock();
    if (strong == nullptr) {
        counts.expired++;
        counts.misses++;
        entries.erase(found);
        return std::nullopt;
    }
    const bool descriptorChanged = entry.descriptor.bytes != 0u && shared.ChangedSince(entry.descriptor.address, entry.descriptor.bytes, entry.stamps.shared);
    const bool imageChanged = entry.image.bytes != 0u && (shared.ChangedSince(entry.image.address, entry.image.bytes, entry.stamps.shared) || images.ChangedSince(entry.image.address, entry.image.bytes, entry.stamps.images));
    if (descriptorChanged || imageChanged) {
        counts.stale++;
        counts.misses++;
        entries.erase(found);
        return std::nullopt;
    }
    counts.hits++;
    if (image != nullptr) *image = entry.image;
    if (owner != nullptr) *owner = std::move(strong);
    return entry.slot;
}

void Memo::Store(const DescriptorKey& key, std::uint32_t slot, std::weak_ptr<const void> owner, Span descriptor, Span image, Stamps before) {
    if (slot == NoSlot || owner.expired()) return;
    if (entries.size() >= bound && entries.find(key) == entries.end()) {
        std::erase_if(entries, [](const auto& item) { return item.second.owner.expired(); });
        if (entries.size() >= bound) {
            entries.clear();
            counts.clears++;
        }
    }
    entries.insert_or_assign(key, Entry{slot, std::move(owner), descriptor, image, before});
    counts.stores++;
}

}
