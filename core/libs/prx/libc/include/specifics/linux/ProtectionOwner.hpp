#ifndef PRX_LIBC_INCLUDE_SPECIFICS_LINUX_PROTECTIONOWNER_HPP
#define PRX_LIBC_INCLUDE_SPECIFICS_LINUX_PROTECTIONOWNER_HPP

#include "prx/libc/include/GuestArena.hpp"
#include "prx/libc/include/specifics/linux/HostMapping.hpp"
#include <algorithm>
#include <atomic>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <list>
#include <map>
#include <mutex>
#include <set>
#include <span>
#include <stdexcept>
#include <sys/mman.h>
#include <utility>
#include <vector>

class ProtectionOwner {
public:
    static constexpr std::uint32_t CapNone = 0;
    static constexpr std::uint32_t CapReadOnly = 1;
    static constexpr std::uint32_t CapNoAccess = 2;

    bool TrackProtect(std::uintptr_t address, std::size_t bytes, std::uint32_t cap, bool* held) {
        const auto start = pageDown(address);
        const auto end = pageDown(address + bytes + PageBytes - 1);
        std::lock_guard lock(mutex);
        if (cap != CapNone) arms.fetch_add(1, std::memory_order_release);
        bool any = false;
        bool done = true;
        bool kept = false;
        HostMapping::Walk(start, end, "protection owner", [&](const HostMapping::Mapping& mapping) {
            const int current = protectionOf(mapping);
            const auto stop = std::min<std::uintptr_t>(end, mapping.end);
            auto run = std::max<std::uintptr_t>(start, mapping.start);
            int runProtection = current;
            const auto flush = [&](std::uintptr_t to) {
                if (to > run && runProtection != current && ::mprotect(reinterpret_cast<void*>(run), to - run, runProtection) != 0) {
                    done = false;
                } else if (cap == CapNone && to > run) {
                    owned.erase(owned.lower_bound(run), owned.lower_bound(to));
                }
                run = to;
            };
            for (auto page = run; page < stop; page += PageBytes) {
                any = true;
                const auto found = owned.find(page);
                const auto* changing = changingAt(page);
                const int guest = changing != nullptr ? changing->protection
                    : found != owned.end() && capped(found->second.guest, found->second.cap) == current ? found->second.guest : current;
                const bool refused = cap != CapNone && (onStack(page) || refuseIfPinned(page));
                const auto applying = refused ? CapNone : cap;
                if (refused || (cap == CapNone && (guest & PROT_WRITE) == 0)) kept = true;
                if (applying != CapNone) owned.insert_or_assign(page, Owned{guest, applying});
                else if (cap != CapNone && found != owned.end()) owned.erase(found);
                const int target = capped(guest, applying);
                if (target != runProtection) {
                    flush(page);
                    runProtection = target;
                }
            }
            flush(stop);
        });
        if (held != nullptr) *held = kept;
        return done && any;
    }

    bool TryArmPlanes(std::span<const GuestArena::PlaneSpan> planes) {
        if (planes.empty()) return false;
        std::lock_guard lock(mutex);
        for (const auto& [address, bytes] : planes) {
            if (!bytes || bytes > UINTPTR_MAX - address || ((address | bytes) & (PageBytes - 1)) != 0) return false;
            const auto end = address + bytes;
            for (const auto& [begin, limit] : registeringStacks) {
                if (begin < end && address < limit) return false;
            }
            for (const auto& pin : pins) {
                if (pin.begin < end && address < pin.end) return false;
            }
            for (auto page = address; page < end; page += PageBytes) {
                if (onStack(page) || changingAt(page) != nullptr) return false;
            }
        }
        std::vector<Changing> prior;
        std::map<std::uintptr_t, Owned> pending;
        for (const auto& [address, bytes] : planes) {
            const auto end = address + bytes;
            auto cursor = address;
            bool valid = true;
            HostMapping::Walk(address, end, "plane protection", [&](const HostMapping::Mapping& mapping) {
                if (!valid || mapping.start > cursor) {
                    valid = false;
                    return;
                }
                const auto stop = std::min<std::uintptr_t>(end, mapping.end);
                const int current = protectionOf(mapping);
                if (current != PROT_NONE) prior.push_back({cursor, stop, current});
                for (; cursor < stop; cursor += PageBytes) {
                    const auto old = owned.find(cursor);
                    if (old != owned.end() && capped(old->second.guest, old->second.cap) != current) {
                        valid = false;
                        return;
                    }
                    const int guest = old != owned.end() ? old->second.guest : current;
                    if (!pending.emplace(cursor, Owned{guest, CapNoAccess}).second) {
                        valid = false;
                        return;
                    }
                }
            });
            if (!valid || cursor != end) return false;
        }
        arms.fetch_add(1, std::memory_order_release);
        for (const auto& run : prior) {
            if (::mprotect(reinterpret_cast<void*>(run.begin), run.end - run.begin, PROT_NONE) == 0) continue;
            for (const auto& undo : prior) {
                if (::mprotect(reinterpret_cast<void*>(undo.begin), undo.end - undo.begin, undo.protection) != 0) {
                    std::fprintf(stderr, "[recode-protect] failed to restore Linux plane protection at 0x%llx\n",
                                 static_cast<unsigned long long>(undo.begin));
                }
                if (&undo == &run) break;
            }
            return false;
        }
        owned.merge(pending);
        for (const auto& [page, record] : pending) owned.at(page) = record;
        return true;
    }

    using StackGate = bool (*)(std::uintptr_t, std::size_t);

    std::vector<std::pair<std::uintptr_t, std::uintptr_t>> NoteStack(std::uintptr_t address, std::size_t bytes, StackGate gate = nullptr) {
        std::vector<std::pair<std::uintptr_t, std::uintptr_t>> lifted;
        if (bytes == 0) return lifted;
        if (bytes > UINTPTR_MAX - address || address + bytes > UINTPTR_MAX - (PageBytes - 1))
            throw std::invalid_argument("guest stack range overflows");
        std::unique_lock lock(mutex);
        const auto first = owned.lower_bound(pageDown(address));
        if (gate != nullptr && first != owned.end() && first->first < address + bytes) {
            const auto pending = registeringStacks.emplace(registeringStacks.end(), address, address + bytes);
            lock.unlock();
            try {
                if (!gate(address, bytes)) throw std::runtime_error("guest stack registration could not settle GPU writes");
            } catch (...) {
                lock.lock();
                registeringStacks.erase(pending);
                throw;
            }
            lock.lock();
            registeringStacks.erase(pending);
        }
        noted.insert({address, address + bytes});
        cover(address, address + bytes, 1);
        for (auto it = owned.lower_bound(pageDown(address)); it != owned.end() && it->first < address + bytes;) {
            const auto* changing = changingAt(it->first);
            if (::mprotect(reinterpret_cast<void*>(it->first), PageBytes, changing != nullptr ? changing->protection : it->second.guest) != 0) {
                ++it;
                continue;
            }
            if (!lifted.empty() && lifted.back().second == it->first) lifted.back().second += PageBytes;
            else lifted.emplace_back(it->first, it->first + PageBytes);
            it = owned.erase(it);
        }
        return lifted;
    }

    void ForgetStack(std::uintptr_t address, std::size_t bytes) {
        std::lock_guard lock(mutex);
        const auto found = noted.find({address, address + bytes});
        if (found == noted.end()) return;
        noted.erase(found);
        cover(address, address + bytes, -1);
    }

    bool StackIn(std::uintptr_t address, std::size_t bytes, std::uintptr_t& begin, std::uintptr_t& end) {
        std::lock_guard lock(mutex);
        auto it = coverage.upper_bound(address);
        if (it != coverage.begin() && std::prev(it)->second > 0) --it;
        while (it != coverage.end() && it->second == 0) ++it;
        if (it == coverage.end() || it->first >= address + bytes) return false;
        begin = it->first;
        while (it->second > 0) ++it;
        end = it->first;
        return true;
    }

    std::uint64_t ArmSerial() const { return arms.load(std::memory_order_acquire); }

    bool Armed(std::uintptr_t address, std::uintptr_t& end, bool& readable, bool& writable) {
        std::lock_guard lock(mutex);
        const auto page = pageDown(address);
        auto it = owned.lower_bound(page);
        if (it == owned.end() || it->first != page) {
            end = it == owned.end() ? UINTPTR_MAX : it->first;
            return false;
        }
        end = page + PageBytes;
        if (const auto* changing = changingAt(page)) {
            readable = (changing->protection & PROT_READ) != 0;
            writable = (changing->protection & PROT_WRITE) != 0;
            return true;
        }
        const int guest = it->second.guest;
        const auto cap = it->second.cap;
        const auto mapping = HostMapping::Find(page, "protection owner");
        if (!mapping || protectionOf(*mapping) != capped(guest, cap)) {
            owned.erase(it);
            return false;
        }
        readable = (guest & PROT_READ) != 0;
        writable = (guest & PROT_WRITE) != 0;
        for (++it; it != owned.end() && it->first == end && end < mapping->end && it->second.guest == guest && it->second.cap == cap && changingAt(end) == nullptr; ++it) end += PageBytes;
        return true;
    }

    template <typename Change>
    int GuestProtect(std::uintptr_t address, std::size_t bytes, int protection, Change&& change) {
        std::list<Changing>::iterator listed;
        {
            std::lock_guard lock(mutex);
            listed = inFlight.insert(inFlight.end(), {pageDown(address), address + bytes, protection});
        }
        const Unlist unlist{*this, listed};
        const int error = change();
        if (error != 0) return error;
        std::lock_guard lock(mutex);
        int restoreError = 0;
        for (auto it = owned.lower_bound(pageDown(address)); it != owned.end() && it->first < address + bytes; ++it) {
            it->second.guest = protection;
            if (::mprotect(reinterpret_cast<void*>(it->first), PageBytes, capped(protection, it->second.cap)) != 0 && restoreError == 0) restoreError = errno;
        }
        return restoreError;
    }

    int RemapDirect(std::uintptr_t address, std::size_t bytes, int protection, int file, std::uint64_t offset) {
        std::lock_guard lock(mutex);
        const auto end = address + bytes;
        auto next = owned.lower_bound(address);
        for (auto at = address; at < end;) {
            const auto first = next;
            int target = protection;
            auto stop = end;
            if (next != owned.end() && next->first < end) {
                stop = next->first;
                if (stop == at) {
                    target = capped(protection, next->second.cap);
                    while (next != owned.end() && next->first == stop && stop < end && capped(protection, next->second.cap) == target) {
                        stop += PageBytes;
                        ++next;
                    }
                }
            }
            if (::mmap(reinterpret_cast<void*>(at), stop - at, target, MAP_SHARED | MAP_FIXED, file, static_cast<off_t>(offset + (at - address))) == MAP_FAILED) return errno;
            for (auto it = first; it != next; ++it) it->second.guest = protection;
            at = stop;
        }
        return 0;
    }

    void Forget(std::uintptr_t address, std::size_t bytes) {
        std::lock_guard lock(mutex);
        owned.erase(owned.lower_bound(pageDown(address)), owned.lower_bound(address + bytes));
    }

    enum class PinResult { Plain, Capped, ReadOnly };

    PinResult Pin(std::uintptr_t address, std::size_t bytes) {
        std::lock_guard lock(mutex);
        auto result = PinResult::Plain;
        for (auto it = owned.lower_bound(pageDown(address)); it != owned.end() && it->first < address + bytes; ++it) {
            const auto* changing = changingAt(it->first);
            const int guest = changing != nullptr ? changing->protection : it->second.guest;
            if ((guest & PROT_WRITE) == 0) return PinResult::ReadOnly;
            result = PinResult::Capped;
        }
        pins.push_back({address, address + bytes, false});
        active.store(pins.size(), std::memory_order_release);
        return result;
    }

    void AssistHostOpen(std::uintptr_t page, std::uintptr_t address, std::size_t bytes) {
        if (!bytes || bytes > UINTPTR_MAX - address || pageDown(page) != page || page < pageDown(address) || page >= address + bytes) return;
        std::lock_guard lock(mutex);
        const auto it = owned.find(page);
        if (it == owned.end() || it->second.cap != CapReadOnly || (it->second.guest & PROT_WRITE) == 0 || changingAt(page)) return;
        if (std::none_of(pins.begin(), pins.end(), [&](const Pinned& pin) { return pin.begin == address && pin.end == address + bytes; })) return;
        const auto mapping = HostMapping::Find(page, "competing host write");
        if (!mapping || protectionOf(*mapping) != capped(it->second.guest, CapReadOnly)) return;
        if (::mprotect(reinterpret_cast<void*>(page), PageBytes, it->second.guest) == 0) owned.erase(it);
    }

    bool Unpin(std::uintptr_t address, std::size_t bytes) {
        if (active.load(std::memory_order_acquire) == 0) return false;
        std::lock_guard lock(mutex);
        for (auto it = pins.rbegin(); it != pins.rend(); ++it) {
            if (it->begin != address || it->end != address + bytes) continue;
            const bool refused = it->refused;
            pins.erase(std::next(it).base());
            active.store(pins.size(), std::memory_order_release);
            return refused;
        }
        return false;
    }

private:
    static constexpr std::uintptr_t PageBytes = 4096;

    struct Owned {
        int guest;
        std::uint32_t cap;
    };

    struct Pinned {
        std::uintptr_t begin;
        std::uintptr_t end;
        bool refused;
    };

    struct Changing {
        std::uintptr_t begin;
        std::uintptr_t end;
        int protection;
    };

    struct Unlist {
        ProtectionOwner& owner;
        std::list<Changing>::iterator listed;
        ~Unlist() {
            std::lock_guard lock(owner.mutex);
            owner.inFlight.erase(listed);
        }
    };

    static int protectionOf(const HostMapping::Mapping& mapping) {
        return (mapping.readable ? PROT_READ : 0) | (mapping.writable ? PROT_WRITE : 0) | (mapping.executable ? PROT_EXEC : 0);
    }

    const Changing* changingAt(std::uintptr_t page) const {
        for (auto it = inFlight.rbegin(); it != inFlight.rend(); ++it) {
            if (it->begin < page + PageBytes && it->end > page) return &*it;
        }
        return nullptr;
    }

    static std::uintptr_t pageDown(std::uintptr_t address) { return address & ~(PageBytes - 1); }

    static int capped(int protection, std::uint32_t cap) {
        if (cap == CapNoAccess) return PROT_NONE;
        return cap == CapReadOnly ? protection & ~PROT_WRITE : protection;
    }

    bool onStack(std::uintptr_t page) const {
        const auto it = coverage.upper_bound(page);
        return it != coverage.begin() && std::prev(it)->second > 0;
    }

    void split(std::uintptr_t at) {
        const auto it = coverage.upper_bound(at);
        coverage.emplace_hint(it, at, it == coverage.begin() ? 0 : std::prev(it)->second);
    }

    void cover(std::uintptr_t begin, std::uintptr_t end, int delta) {
        const auto first = pageDown(begin);
        const auto last = pageDown(end + PageBytes - 1);
        if (first >= last) return;
        split(first);
        split(last);
        for (auto it = coverage.find(first); it->first != last; ++it) it->second += delta;
        auto it = coverage.find(first);
        int before = it == coverage.begin() ? 0 : std::prev(it)->second;
        while (it != coverage.end() && it->first <= last) {
            if (it->second == before) {
                it = coverage.erase(it);
            } else {
                before = it->second;
                ++it;
            }
        }
    }

    bool refuseIfPinned(std::uintptr_t page) {
        bool pinned = false;
        for (auto& pin : pins) {
            if (pin.begin >= page + PageBytes || pin.end <= page) continue;
            pin.refused = true;
            pinned = true;
        }
        return pinned;
    }

    std::mutex mutex;
    std::map<std::uintptr_t, Owned> owned;
    std::list<std::pair<std::uintptr_t, std::uintptr_t>> registeringStacks;
    std::multiset<std::pair<std::uintptr_t, std::uintptr_t>> noted;
    std::map<std::uintptr_t, int> coverage;
    std::vector<Pinned> pins;
    std::list<Changing> inFlight;
    std::atomic<std::size_t> active{0};
    std::atomic<std::uint64_t> arms{0};
};

#endif
