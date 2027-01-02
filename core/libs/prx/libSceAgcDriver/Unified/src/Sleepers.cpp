#include "prx/libSceAgcDriver/Unified/include/Sleepers.hpp"
#include "prx/libSceAgcDriver/Unified/include/DrawInputs.hpp"
#include "prx/libSceAgcDriver/Unified/include/GpuWritten.hpp"
#include "prx/libSceAgcDriver/Unified/include/MemoryCore.hpp"
#include "prx/libSceAgcDriver/Unified/include/Resolve.hpp"
#include <algorithm>
#include <array>
#include <cstring>

namespace AgcDriver::Unified::Sleepers {

void PointerSearch::Begin(const Resolve::ResolvedDraw& operation) {
    asked = &operation;
    knowsStarts = false;
    halves.clear();
}

bool PointerSearch::startsABuffer(std::uint64_t address) {
    if (!knowsStarts) {
        knowsStarts = true;
        starts.clear();
        for (const auto& stage : asked->stages) {
            for (const auto& known : stage.knownBuffers) {
                if (!known.pointer && known.address != 0u) starts.push_back(known.address);
            }
        }
        if (!asked->stages.empty()) {
            for (const auto& attribute : asked->stages.front().program.vertexAttributes) starts.push_back(DrawInputs::VertexAddress(attribute));
        }
    }
    return std::ranges::find(starts, address) != starts.end();
}

void PointerSearch::In(const PageTable& pages, std::span<const std::byte> bytes) {
    const auto [minBlock, maxBlock] = pages.UnseenBlockBounds();
    if (minBlock > maxBlock) return;
    for (std::size_t offset = 0; offset + 8u <= bytes.size(); offset += 4u) {
        std::uint64_t value = 0;
        std::memcpy(&value, bytes.data() + offset, sizeof(value));
        const auto address = value & 0xffffffffffffull;
        const auto raw = address >> 21u;
        if (raw < minBlock || raw > maxBlock) continue;
        const auto base = pages.UnseenHalf(address);
        if (base == 0u || startsABuffer(address)) continue;
        if (std::ranges::find(halves, base) == halves.end()) halves.push_back(base);
    }
}

void PointerSearch::InWords(const PageTable& pages) {
    for (const auto& stage : asked->stages) {
        if (stage.program.capture == nullptr) continue;
        In(pages, std::as_bytes(std::span(stage.program.capture->snapshot.userData)));
        In(pages, std::as_bytes(std::span(stage.program.capture->snapshot.flattenedSrt)));
    }
}

bool ReadsThroughAddresses(const Resolve::ResolvedDraw& operation) {
    return std::ranges::any_of(operation.layout.bindings, [](const auto& binding) { return binding.source == Bindings::Source::PageTable; });
}

bool PointsToNone(const PageTable& pages, const GpuWritten& written, const Resolve::ResolvedDraw& operation, PointerSearch& search, Reads& left) {
    left.clear();
    search.Begin(operation);
    search.InWords(pages);
    std::array<std::byte, 1024> held;
    auto budget = MostScannedBytes;
    for (const auto& [address, size] : operation.decodeReads) {
        if (!search.Halves().empty()) return false;
        if (address == 0u || size == 0u) continue;
        if (size > budget) return false;
        budget -= size;
        if (written.Any(address, size) || !pages.NoGpuOwnedIn(address, size)) {
            if (left.size() == Resolve::AwakeAnswer::MostLeft) return false;
            left.emplace_back(address, size);
            continue;
        }
        for (std::uint64_t at = 0; at < size;) {
            const auto bytes = static_cast<std::size_t>(std::min<std::uint64_t>(size - at, held.size()));
            if (!MemoryCore::TryCopyGuest(address + at, held.data(), bytes)) return false;
            search.In(pages, std::span(held).first(bytes));
            if (at + bytes == size) break;
            at += bytes - sizeof(std::uint32_t);
        }
    }
    return search.Halves().empty();
}

}
