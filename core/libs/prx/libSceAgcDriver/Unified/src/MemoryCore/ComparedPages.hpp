#ifndef CORE_LIBS_PRX_LIBSCEAGCDRIVER_UNIFIED_SRC_MEMORYCORE_COMPAREDPAGES_HPP
#define CORE_LIBS_PRX_LIBSCEAGCDRIVER_UNIFIED_SRC_MEMORYCORE_COMPAREDPAGES_HPP

#include "prx/libSceAgcDriver/Unified/include/PageTable.hpp"
#include <array>
#include <cstddef>
#include <cstdint>

namespace AgcDriver::Unified {

class ComparedPages {
public:
    static constexpr std::size_t Most = 512;
    static constexpr std::size_t TableSize = 1024;

    struct Moment {
        std::uint64_t compares = 0;
        std::uint64_t viewWrites = 0;
        std::uint64_t allocations = 0;

        bool operator==(const Moment&) const = default;
    };

    void Begin(const Moment& now) {
        moment = now;
        count = 0;
        if (++gen == 0u) {
            slotGen.fill(0u);
            gen = 1u;
        }
    }
    [[nodiscard]] bool HasRoom() const noexcept { return count < Most; }
    [[nodiscard]] std::array<std::byte, PageBytes>& Slot() { return bytes[count]; }
    void Keep(std::uint64_t page) {
        if (page == 0u) return;
        std::size_t slot = hashSlot(page);
        for (std::size_t probe = 0; probe < TableSize; ++probe) {
            if (slotGen[slot] != gen) {
                if (count >= Most) return;
                const auto idx = static_cast<std::uint16_t>(count++);
                slotGen[slot] = gen;
                slotPage[slot] = page;
                slotIndex[slot] = idx;
                return;
            }
            if (slotPage[slot] == page) {
                if (count < Most) slotIndex[slot] = static_cast<std::uint16_t>(count++);
                return;
            }
            slot = (slot + 1u) & (TableSize - 1u);
        }
    }
    [[nodiscard]] bool HoldsAt(const Moment& now) const { return count != 0u && moment == now; }
    [[nodiscard]] const std::byte* Find(std::uint64_t page) const {
        if (page == 0u || count == 0u) return nullptr;
        std::size_t slot = hashSlot(page);
        for (std::size_t probe = 0; probe < TableSize; ++probe) {
            if (slotGen[slot] != gen) return nullptr;
            if (slotPage[slot] == page) return bytes[slotIndex[slot]].data();
            slot = (slot + 1u) & (TableSize - 1u);
        }
        return nullptr;
    }

private:
    static std::size_t hashSlot(std::uint64_t page) noexcept {
        return static_cast<std::size_t>(((page >> 12u) * 0x9e3779b97f4a7c15ull) >> 54u) & (TableSize - 1u);
    }

    Moment moment;
    std::size_t count = 0;
    std::uint32_t gen = 0;
    std::array<std::uint32_t, TableSize> slotGen{};
    std::array<std::uint64_t, TableSize> slotPage{};
    std::array<std::uint16_t, TableSize> slotIndex{};
    std::array<std::array<std::byte, PageBytes>, Most + 1u> bytes{};
};

}

#endif
