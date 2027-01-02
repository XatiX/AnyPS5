#include "prx/libSceAgcDriver/Unified/src/GpuImages/Shared.hpp"

namespace AgcDriver::Unified::GpuImages {

std::size_t Directory::KeyHash::operator()(const Key& key) const {
    return Abi::Hash(key);
}

Directory::Directory(std::uint32_t buckets, std::uint32_t maxBuckets) : keys(buckets, maxBuckets) {}

void Directory::Advance(std::uint64_t frame, std::uint64_t serial) {
    if (frame != now) ++epoch;
    now = frame;
    openSerial = serial;
}

bool Directory::Ordered(const Key& key) const {
    const auto found = entries.find(key);
    return found != entries.end() && found->second.ordered;
}

void Directory::noteInsertion(const Key& key, Graphics::DeviceImageKeys::Insertion insertion, PassCause cause) {
    ++epoch;
    if (insertion == Graphics::DeviceImageKeys::Insertion::Inserted) {
        if (const auto bucket = keys.BucketOf(key); bucket.has_value()) inserted.push_back(*bucket);
        return;
    }
    noteCause(cause);
}

void Directory::rememberEvicted(std::span<const Key> evictedKeys) {
    for (const auto& key : evictedKeys) {
        if (!evicted.insert(key).second) continue;
        evictedOrder.push_back(key);
        while (evictedOrder.size() > EvictedMemory) {
            evicted.erase(evictedOrder.front());
            evictedOrder.pop_front();
        }
    }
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

bool Directory::bindKey(const Key& key, Wanting wanting, const Binder& binder, std::vector<Key>& later) {
    const bool missed = wanting == Wanting::Missed;
    const bool primed = wanting == Wanting::Primed;
    if (entries.contains(key)) return false;
    if (primed && entries.size() >= Capacity() / 2u) {
        ++counts.primeSkips;
        return false;
    }
    if (!primed && entries.size() >= Capacity()) static_cast<void>(evictOldest(Capacity() / 2u));
    if (entries.size() >= Capacity()) {
        ++counts.full;
        clearSeen = true;
        return false;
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
            if (refusal == ClearedDepth) {
                ++counts.clearedDepths;
                clearSeen = true;
            } else if (missed) {
                ++counts.unbound;
                later.push_back(key);
            } else {
                ++counts.unheld;
            }
            return false;
        }
    }
    value.mode = requests.mode;
    if (refused) {
        value.fault = RefusedFault;
        value.samplerSlot = 0u;
        ++counts.refusals;
    } else {
        value.slot = requests.samplerOnly ? 0u : result.slot;
        value.samplerSlot = requests.samplerVariant != 0u ? requests.samplerVariant : result.samplerSlot;
        result.slot = value.slot;
        result.samplerSlot = value.samplerSlot;
    }
    auto insertion = keys.Insert(key, value);
    if (insertion == Graphics::DeviceImageKeys::Insertion::Full && purge() != 0u) insertion = keys.Insert(key, value);
    if (insertion == Graphics::DeviceImageKeys::Insertion::Full) {
        ++counts.full;
        clearSeen = true;
        return false;
    }
    if (dead.erase(key) != 0u) ++counts.revived;
    else if (insertion == Graphics::DeviceImageKeys::Insertion::Updated) ++counts.updates;
    else ++counts.inserts;
    noteInsertion(key, insertion, PassCause::Miss);
    if (const auto previous = retired.find(key); previous != retired.end()) {
        ++counts.reinserts;
        retired.erase(previous);
    }
    indexSource(key, result.source, static_cast<bool>(result.current));
    const bool noBacking = refused || requests.settled || requests.samplerOnly || (requests.image.flags & Heap::RequestFlag::Inactive) != 0u;
    if (const auto existing = entries.find(key); existing != entries.end()) unindexLiveSpan(existing->second.bound, existing->second.noBacking);
    auto& stored = entries[key];
    stored = {std::move(result), requests, now, false, 0u, noBacking};
    indexLiveSpan(stored.bound, stored.noBacking);
    learnReady(key, stored.bound, missed);
    return true;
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
        if (bindKey(key, missed ? Wanting::Missed : Wanting::Primed, binder, later)) ++bound;
    }
    if (!later.empty()) clearSeen = true;
    return bound;
}

void Directory::learnReady(const Key& key, const Bound& bound, bool missed) {
    Key form;
    if (bound.kind == ImageKind::Depth) {
        if ((KeyAddress(key) & ~std::uint64_t{0xffffu}) != (bound.address & ~std::uint64_t{0xffffu})) return;
        form = KeyAt(key, 0u);
    } else if (bound.kind == ImageKind::Color) {
        if (!missed || KeyAddress(key) != bound.address) return;
        form = KeyMovedTo(key, 0u);
    } else {
        return;
    }
    const std::tuple shape{bound.kind, bound.format, bound.width, bound.height};
    auto found = readyKeys.find(shape);
    if (found == readyKeys.end()) {
        if (readyKeys.size() >= ReadyShapes) return;
        found = readyKeys.try_emplace(shape).first;
    }
    auto& known = found->second;
    if (std::ranges::find(known, form) != known.end()) return;
    if (known.size() >= ReadyShapeKeys) known.pop_front();
    known.push_back(form);
}

bool Directory::ReadsAny(std::span<const ReadyImage> ready) const {
    return std::ranges::any_of(ready, [this](const ReadyImage& image) { return readyKeys.contains({image.kind, image.format, image.width, image.height}); });
}

std::size_t Directory::BindReady(std::span<const ReadyImage> ready, const Binder& binder, std::uint64_t serial) {
    std::size_t bound = 0;
    std::vector<Key> stale;
    std::vector<Key> later;
    for (const auto& image : ready) {
        ++counts.imagesReady;
        const auto shape = readyKeys.find({image.kind, image.format, image.width, image.height});
        if (shape == readyKeys.end()) continue;
        const std::vector<Key> forms(shape->second.begin(), shape->second.end());
        for (const auto& form : forms) {
            const auto key = image.kind == ImageKind::Depth ? KeyAt(form, image.address) : KeyMovedTo(form, image.address);
            const auto found = entries.find(key);
            if (found == entries.end()) {
                bound += bindKey(key, Wanting::Ready, binder, later) ? 1u : 0u;
                continue;
            }
            const auto outcome = checkEntry(key, found->second, serial, binder, false, PassCause::Check);
            if (outcome == Recheck::Failed) stale.push_back(key);
            else if (outcome != Recheck::Current) ++bound;
        }
    }
    static_cast<void>(retireStale(stale, serial, binder));
    counts.readyKeys += bound;
    return bound;
}

void Directory::indexSource(const Key& key, const void* source, bool hasCurrent) {
    if (source != nullptr) bySource[source].push_back(key);
    else if (hasCurrent) unsourcedChecked.insert(key);
}

void Directory::unindexSource(const Key& key, const void* source) {
    if (source == nullptr) {
        unsourcedChecked.erase(key);
        return;
    }
    const auto found = bySource.find(source);
    if (found == bySource.end()) return;
    auto& bound = found->second;
    bound.erase(std::remove(bound.begin(), bound.end(), key), bound.end());
    if (bound.empty()) bySource.erase(found);
}

void Directory::indexLiveSpan(const Bound& bound, bool noBacking) {
    if (noBacking) return;
    if (bound.address == 0u || bound.bytes == 0u) {
        ++unboundedLiveCount;
        return;
    }
    const std::uint64_t begin = bound.address;
    const std::uint64_t end = bound.bytes > (~std::uint64_t{0} - begin) ? ~std::uint64_t{0} : (begin + bound.bytes);
    const auto addSpan = [begin, end](std::vector<LiveSpanCount>& list) {
        for (auto& span : list) {
            if (span.begin == begin && span.end == end) {
                ++span.count;
                return;
            }
        }
        list.push_back({begin, end, 1u});
    };
    if (bound.bytes > LargeLiveSpanBytes) {
        addSpan(largeLiveSpans);
        return;
    }
    const std::uint64_t firstBucket = begin >> LiveBucketShift;
    const std::uint64_t lastBucket = (end - 1u) >> LiveBucketShift;
    for (std::uint64_t bucket = firstBucket; bucket <= lastBucket; ++bucket) {
        addSpan(liveBuckets[bucket]);
    }
}

void Directory::unindexLiveSpan(const Bound& bound, bool noBacking) {
    if (noBacking) return;
    if (bound.address == 0u || bound.bytes == 0u) {
        if (unboundedLiveCount != 0u) --unboundedLiveCount;
        return;
    }
    const std::uint64_t begin = bound.address;
    const std::uint64_t end = bound.bytes > (~std::uint64_t{0} - begin) ? ~std::uint64_t{0} : (begin + bound.bytes);
    const auto removeSpan = [begin, end](std::vector<LiveSpanCount>& list) {
        for (std::size_t index = 0; index < list.size(); ++index) {
            if (list[index].begin == begin && list[index].end == end) {
                if (--list[index].count == 0u) {
                    if (index + 1u < list.size()) list[index] = list.back();
                    list.pop_back();
                }
                return;
            }
        }
    };
    if (bound.bytes > LargeLiveSpanBytes) {
        removeSpan(largeLiveSpans);
        return;
    }
    const std::uint64_t firstBucket = begin >> LiveBucketShift;
    const std::uint64_t lastBucket = (end - 1u) >> LiveBucketShift;
    for (std::uint64_t bucket = firstBucket; bucket <= lastBucket; ++bucket) {
        const auto found = liveBuckets.find(bucket);
        if (found == liveBuckets.end()) continue;
        removeSpan(found->second);
        if (found->second.empty()) liveBuckets.erase(found);
    }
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
        unindexLiveSpan(found->second.bound, found->second.noBacking);
        held.push_back({serial, std::move(found->second.bound)});
        entries.erase(found);
        ++count;
    }
    if (count != 0u) {
        clearSeen = true;
        ++epoch;
    }
    return count;
}

std::size_t Directory::retire(const std::function<bool(const Key&)>& drop, std::uint64_t serial) {
    std::vector<Key> dropped;
    for (const auto& [key, entry] : entries) {
        if (drop(key)) dropped.push_back(key);
    }
    const auto count = retireKeys(dropped, serial);
    if (count != 0u) noteCause(PassCause::Evict);
    rememberEvicted(dropped);
    return count;
}

std::size_t Directory::Retire(const std::function<bool(const Key&)>& drop, std::uint64_t serial) {
    std::vector<Key> dropped;
    for (const auto& [key, entry] : entries) {
        if (drop(key)) dropped.push_back(key);
    }
    const auto count = retireKeys(dropped, serial);
    if (count != 0u) noteCause(PassCause::Check);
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
    const auto evictedCount = retire([&](const Key& key) { return oldest.contains(key); }, openSerial);
    counts.evictedPressure += evictedCount;
    return evictedCount;
}

std::size_t Directory::Evict() {
    const auto cap = Capacity();
    if (entries.size() * 4u <= cap * 3u) return 0u;
    return evictOldest(cap / 2u);
}

}
