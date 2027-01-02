#include "prx/libSceAgcDriver/Unified/src/GpuImages/Shared.hpp"

namespace AgcDriver::Unified::GpuImages {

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
    const auto cap = Capacity();
    if (entries.size() * 4u <= cap * 3u) return read;
    std::vector<std::pair<std::uint64_t, const Key*>> unused;
    for (const auto& [key, entry] : entries) {
        if (now >= entry.lastUsed + UnusedFrames) unused.emplace_back(entry.lastUsed, &key);
    }
    std::ranges::sort(unused, [](const auto& left, const auto& right) { return left.first < right.first; });
    std::vector<Key> dropped;
    for (const auto& [lastUsed, key] : unused) {
        if ((entries.size() - dropped.size()) * 4u <= cap * 3u) break;
        dropped.push_back(*key);
    }
    const auto evictedCount = retireKeys(dropped, openSerial);
    if (evictedCount != 0u) noteCause(PassCause::Evict);
    rememberEvicted(dropped);
    counts.evictedUnused += evictedCount;
    return read;
}

Directory::Recheck Directory::checkEntry(const Key& key, Entry& entry, std::uint64_t serial, const Binder& binder, bool creates, PassCause cause) {
    if (!entry.bound.current || entry.bound.current()) return Recheck::Current;
    if (!binder) return Recheck::Failed;
    Bound fresh;
    std::string refusal;
    entry.requests.creates = creates;
    const bool bound = binder(entry.requests, fresh, refusal);
    entry.requests.creates = false;
    if (!bound) return Recheck::Failed;
    const auto oldSource = entry.bound.source;
    const bool oldHadCurrent = static_cast<bool>(entry.bound.current);
    Recheck outcome = Recheck::Refreshed;
    fresh.slot = entry.requests.samplerOnly ? 0u : fresh.slot;
    fresh.samplerSlot = entry.requests.samplerVariant != 0u ? entry.requests.samplerVariant : fresh.samplerSlot;
    if (fresh.slot == entry.bound.slot && fresh.samplerSlot == entry.bound.samplerSlot) {
        unindexLiveSpan(entry.bound, entry.noBacking);
        if (fresh.owner != entry.bound.owner || fresh.slotOwner != entry.bound.slotOwner || fresh.samplerOwner != entry.bound.samplerOwner) held.push_back({serial, std::move(entry.bound)});
        entry.bound = std::move(fresh);
        indexLiveSpan(entry.bound, entry.noBacking);
        ++counts.refreshes;
    } else {
        Graphics::DeviceImageValue value;
        value.slot = fresh.slot;
        value.mode = entry.requests.mode;
        value.samplerSlot = fresh.samplerSlot;
        if (keys.Insert(key, value) == Graphics::DeviceImageKeys::Insertion::Full) return Recheck::Failed;
        noteCause(cause);
        unindexLiveSpan(entry.bound, entry.noBacking);
        held.push_back({serial, std::move(entry.bound)});
        entry.bound = std::move(fresh);
        indexLiveSpan(entry.bound, entry.noBacking);
        ++counts.updates;
        outcome = Recheck::Updated;
    }
    ++epoch;
    if (entry.bound.source != oldSource || (oldSource == nullptr && static_cast<bool>(entry.bound.current) != oldHadCurrent)) {
        unindexSource(key, oldSource);
        indexSource(key, entry.bound.source, static_cast<bool>(entry.bound.current));
    }
    return outcome;
}

bool Directory::SetCurrent(const KeySet& set, std::uint64_t events) {
    if (set.keys.empty()) return true;
    const auto known = checkedSets.find(set.id);
    if (known == checkedSets.end() || known->second.epoch != epoch) return false;
    if (known->second.events == events && events == Events::Shared().Serial()) return true;
    if (known->second.hasUnrangedRefresh || Events::Shared().RegionsChangedSince(known->second.regions, known->second.events)) return false;
    known->second.events = events;
    return true;
}

std::size_t Directory::BindInOrder(const KeySet& set, const Binder& binder, std::uint64_t serial, std::uint64_t events) {
    if (set.keys.empty()) return 0u;
    if (SetCurrent(set, events)) {
        ++counts.setsCurrent;
        counts.keysChecked += set.keys.size();
        counts.keysCurrent += set.keys.size();
        return 0u;
    }
    std::size_t changed = 0;
    bool settled = true;
    std::vector<Key> stale;
    for (const auto& streamKey : set.keys) {
        ++counts.keysChecked;
        const auto found = entries.find(Probe{&streamKey.key, streamKey.hash});
        if (found != entries.end()) {
            auto& entry = found->second;
            entry.ordered = true;
            entry.lastUsed = now;
            const auto outcome = checkEntry(streamKey.key, entry, serial, binder, true, PassCause::SlotChange);
            switch (outcome) {
                case Recheck::Current:
                    if (entry.cleanEvents != events) {
                        if (entry.bound.refresh && entry.bound.refresh()) {
                            ++refreshed;
                            ++counts.bytesRefreshed;
                        }
                        entry.cleanEvents = events;
                    }
                    ++counts.keysCurrent;
                    break;
                case Recheck::Refreshed:
                    entry.cleanEvents = events;
                    ++counts.keysRefreshed;
                    ++changed;
                    break;
                case Recheck::Updated:
                    entry.cleanEvents = events;
                    ++counts.keysRebound;
                    ++changed;
                    break;
                case Recheck::Failed:
                    stale.push_back(streamKey.key);
                    ++counts.keysUnbound;
                    settled = false;
                    break;
            }
            continue;
        }
        KeyRequests requests;
        std::string refusal;
        Bound result;
        Graphics::DeviceImageValue value;
        bool refused = false;
        if (!RequestsFor(streamKey.key, requests, refusal)) {
            refused = true;
        } else {
            requests.creates = true;
            const bool ready = requests.settled || binder(requests, result, refusal);
            requests.creates = false;
            if (!ready) {
                if (refusal == ClearedDepth) {
                    ++counts.clearedDepths;
                    clearSeen = true;
                } else {
                    ++counts.keysUnbound;
                    ++counts.unbound;
                }
                settled = false;
                continue;
            }
        }
        value.mode = requests.mode;
        if (refused) {
            value.fault = RefusedFault;
            ++counts.refusals;
        } else {
            value.slot = requests.samplerOnly ? 0u : result.slot;
            value.samplerSlot = requests.samplerVariant != 0u ? requests.samplerVariant : result.samplerSlot;
            result.slot = value.slot;
            result.samplerSlot = value.samplerSlot;
        }
        if (entries.size() >= Capacity()) static_cast<void>(evictOldest(Capacity() / 2u));
        auto insertion = entries.size() >= Capacity() ? Graphics::DeviceImageKeys::Insertion::Full : keys.Insert(streamKey.key, value);
        if (insertion == Graphics::DeviceImageKeys::Insertion::Full && purge() != 0u) insertion = keys.Insert(streamKey.key, value);
        if (insertion == Graphics::DeviceImageKeys::Insertion::Full) {
            ++counts.keysFull;
            ++counts.full;
            settled = false;
            continue;
        }
        if (dead.erase(streamKey.key) != 0u) {
            ++counts.revived;
            noteInsertion(streamKey.key, Graphics::DeviceImageKeys::Insertion::Updated, PassCause::SlotChange);
        } else {
            ++counts.inserts;
            noteInsertion(streamKey.key, insertion, PassCause::SlotChange);
        }
        if (const auto previous = retired.find(streamKey.key); previous != retired.end()) {
            ++counts.reinserts;
            retired.erase(previous);
        }
        indexSource(streamKey.key, result.source, static_cast<bool>(result.current));
        const bool noBacking = refused || requests.settled || requests.samplerOnly || (requests.image.flags & Heap::RequestFlag::Inactive) != 0u;
        if (const auto existing = entries.find(streamKey.key); existing != entries.end()) unindexLiveSpan(existing->second.bound, existing->second.noBacking);
        auto& stored = entries[streamKey.key];
        stored = {std::move(result), requests, now, true, events, noBacking};
        learnReady(streamKey.key, stored.bound, false);
        indexLiveSpan(stored.bound, stored.noBacking);
        ++counts.keysInserted;
        ++changed;
    }
    if (!stale.empty()) {
        const auto dropped = retireKeys(stale, serial);
        if (dropped != 0u) noteCause(PassCause::SlotChange);
        for (const auto& key : stale) ++retired[key];
        counts.retires += dropped;
    }
    if (settled) {
        if (checkedSets.size() >= CheckedSets) checkedSets.clear();
        std::vector<std::uint32_t> regions;
        bool hasUnrangedRefresh = false;
        for (const auto& streamKey : set.keys) {
            const auto found = entries.find(Probe{&streamKey.key, streamKey.hash});
            if (found == entries.end() || !found->second.bound.refresh) continue;
            if (found->second.bound.bytes != 0u) Events::ChangeLog::AppendRegions(found->second.bound.address, found->second.bound.bytes, regions);
            else hasUnrangedRefresh = true;
        }
        if (hasUnrangedRefresh) {
            regions.clear();
        } else {
            std::ranges::sort(regions);
            regions.erase(std::unique(regions.begin(), regions.end()), regions.end());
        }
        checkedSets[set.id] = {epoch, events, std::move(regions), hasUnrangedRefresh};
    }
    return changed;
}

std::size_t Directory::retireStale(const std::vector<Key>& stale, std::uint64_t serial, const Binder& binder) {
    if (stale.empty()) return 0u;
    const auto dropped = retireKeys(stale, serial);
    if (dropped != 0u) noteCause(PassCause::Check);
    for (const auto& key : stale) ++retired[key];
    counts.retires += dropped;
    if (!binder) {
        for (const auto& key : stale) Want(key);
    }
    return dropped;
}

std::size_t Directory::Check(std::uint64_t serial, const Binder& binder, bool includeOrdered) {
    std::vector<Key> stale;
    for (auto& [key, entry] : entries) {
        if (entry.ordered && !includeOrdered) continue;
        if (checkEntry(key, entry, serial, binder, false, PassCause::Check) == Recheck::Failed) stale.push_back(key);
    }
    return retireStale(stale, serial, binder);
}

std::size_t Directory::CheckUnsourced(std::uint64_t serial, const Binder& binder) {
    if (unsourcedChecked.empty()) return 0u;
    std::vector<Key> candidates(unsourcedChecked.begin(), unsourcedChecked.end());
    std::vector<Key> stale;
    for (const auto& key : candidates) {
        const auto found = entries.find(key);
        if (found == entries.end() || found->second.ordered) continue;
        ++counts.rechecked;
        if (checkEntry(key, found->second, serial, binder, false, PassCause::Check) == Recheck::Failed) stale.push_back(key);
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
        if (checkEntry(key, found->second, serial, binder, false, PassCause::Check) == Recheck::Failed) stale.push_back(key);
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
        else if (evicted.contains(miss.key)) ++counts.missesEvicted;
        else ++counts.missesOther;
        Want(miss.key, true);
    }
}

}
