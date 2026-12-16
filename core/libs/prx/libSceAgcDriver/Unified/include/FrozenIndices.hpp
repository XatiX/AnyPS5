#ifndef CORE_LIBS_PRX_LIBSCEAGCDRIVER_UNIFIED_INCLUDE_FROZENINDICES_HPP
#define CORE_LIBS_PRX_LIBSCEAGCDRIVER_UNIFIED_INCLUDE_FROZENINDICES_HPP

#include "prx/libSceAgcDriver/Execution/include/GuestMemory.hpp"
#include "prx/libSceAgcDriver/Unified/include/DataRing.hpp"
#include "prx/libSceAgcDriver/Unified/include/PageTable.hpp"
#include "prx/libSceAgcDriver/Unified/include/RecordPlans.hpp"
#include <algorithm>
#include <array>
#include <cstring>
#include <span>
#include <vector>
#include <vulkan/vulkan.h>

namespace AgcDriver::Unified {

inline std::optional<std::uint64_t> WriteRing(RingSpace& space, std::span<std::byte> ring, std::span<const std::byte> bytes,
                                              std::uint64_t serial, std::uint64_t completed) {
    if (ring.size() < space.Capacity()) return std::nullopt;
    const auto offset = space.Allocate(bytes.size(), serial, completed);
    if (offset) std::memcpy(ring.data() + *offset, bytes.data(), bytes.size());
    return offset;
}

struct DrawInput {
    VkBuffer buffer = VK_NULL_HANDLE;
    VkDeviceSize offset = 0;
};

inline constexpr std::uint16_t PatchIndexBuffer = 80;

inline std::array<RecordPlans::Operand, 3> IndexOperands(std::span<std::uint64_t> patch, DrawInput input, std::uint32_t size) {
    const auto type = size == 2u ? VK_INDEX_TYPE_UINT16 : VK_INDEX_TYPE_UINT32;
    const std::array<std::uint64_t, 3> values{reinterpret_cast<std::uintptr_t>(input.buffer), input.offset, static_cast<std::uint64_t>(type)};
    std::array<RecordPlans::Operand, 3> operands;
    for (std::uint16_t i = 0; i < values.size(); ++i) {
        const auto at = static_cast<std::uint16_t>(PatchIndexBuffer + i);
        patch[at] = values[i];
        operands[i] = {RecordPlans::Source::Patched, at, values[i]};
    }
    return operands;
}

class FrozenIndices {
public:
    using Range = std::pair<std::uint64_t, std::uint64_t>;
    static constexpr std::size_t Limit = 64u << 10u;
    static constexpr std::size_t MaxAttributes = 16;

    struct Fetch {
        std::uint64_t address, end;
        std::uint32_t stride, width;
        std::size_t group;
    };

    struct Window {
        Range full{};
        std::uint64_t begin = UINT64_MAX, end = 0;
        bool used = false;
        Range selected{};

        Range Select() {
            used = true;
            selected = {begin, end - begin};
            return selected;
        }
    };

    static bool CpuPages(const PageTable& pages, std::uint64_t address, std::uint64_t bytes) {
        if (!address || !bytes || address > UINTPTR_MAX - bytes || pages.GpuWrittenIn(address, bytes)) return false;
        const auto last = (address + bytes - 1) / PageBytes;
        for (auto page = address / PageBytes; page <= last; ++page) {
            const auto state = pages.StateOf(page * PageBytes);
            if (state != PageState::CpuClean && state != PageState::CpuDirty) return false;
        }
        return true;
    }

    bool Prepare(std::vector<std::byte>& scratch, std::uint64_t address, std::uint32_t count, std::uint32_t size, std::int32_t base,
                 std::span<const Fetch> fetches, std::span<const Range> unions) {
        bytes = {};
        if (!count || (size != 2 && size != 4) || count > Limit / size || fetches.empty() ||
            fetches.size() > MaxAttributes || unions.empty() || unions.size() > fetches.size()) return false;
        scratch.resize(count * size);
        if (GuestMemory::CopyMapped(address, scratch) != GuestMemory::Compare::Equal) return false;
        std::uint32_t low = UINT32_MAX, high = 0;
        for (std::size_t i = 0; i < scratch.size(); i += size) {
            std::uint32_t value = 0;
            if (size == 2) std::memcpy(&value, scratch.data() + i, sizeof(std::uint16_t));
            else std::memcpy(&value, scratch.data() + i, sizeof(value));
            if (value == (size == 2 ? UINT16_MAX : UINT32_MAX)) return false;
            low = std::min(low, value);
            high = std::max(high, value);
        }
        const auto first = static_cast<std::int64_t>(low) + base;
        const auto last = static_cast<std::int64_t>(high) + base;
        if (first < 0 || last > UINT32_MAX) return false;
        for (std::size_t i = 0; i < unions.size(); ++i) {
            const auto [begin, end] = unions[i];
            if (!begin || begin >= end) return false;
            windows[i] = Window{{begin, end - begin}};
        }
        for (const auto& f : fetches) {
            if (!f.stride || !f.width || f.group >= unions.size() || f.address < unions[f.group].first ||
                f.end > unions[f.group].second || f.end <= f.address) return false;
            const auto stop = static_cast<std::uint64_t>(last) * f.stride + f.width;
            if (stop > f.end - f.address) return false;
            auto& w = windows[f.group];
            w.begin = std::min(w.begin, f.address + static_cast<std::uint64_t>(first) * f.stride);
            w.end = std::max(w.end, f.address + stop);
        }
        groups = unions.size();
        for (std::size_t i = 0; i < groups; ++i) if (!windows[i].end) return false;
        bytes = scratch;
        return true;
    }

    Window* For(std::size_t i) {
        return !bytes.empty() && i < groups ? &windows[i] : nullptr;
    }

    void CountPages(std::uint64_t& full, std::uint64_t& selected) const {
        const auto pages = [](Range r) { return (r.first + r.second - 1) / PageBytes - r.first / PageBytes + 1; };
        for (const auto& w : std::span(windows).first(groups)) {
            if (!w.used) continue;
            full += pages(w.full);
            selected += pages(w.selected);
        }
    }

    template <typename Restore>
    std::optional<DrawInput> Upload(RingSpace& space, VkBuffer handle, std::span<std::byte> ring, std::uint64_t serial,
                                    std::uint64_t completed, Restore restore) const {
        if (bytes.empty()) return std::nullopt;
        const auto active = std::span(windows).first(groups);
        if (!std::ranges::any_of(active, &Window::used)) return std::nullopt;
        const auto offset = WriteRing(space, ring, bytes, serial, completed);
        if (offset) return DrawInput{handle, *offset};
        for (const auto& w : active) if (w.used) restore(w.full);
        return std::nullopt;
    }

private:
    std::span<const std::byte> bytes;
    std::array<Window, MaxAttributes> windows;
    std::size_t groups = 0;
};

}

#endif
