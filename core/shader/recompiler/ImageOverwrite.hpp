#ifndef CORE_SHADER_RECOMPILER_IMAGEOVERWRITE_HPP
#define CORE_SHADER_RECOMPILER_IMAGEOVERWRITE_HPP

#include <algorithm>
#include <array>
#include <cstdint>

namespace ShaderRecompiler {

inline constexpr std::uint32_t NoOverwriteRegister = 0xffffffffu;

struct ImageOverwriteConst {
    std::uint32_t knownBuffer = NoOverwriteRegister;
    std::uint32_t byteOffset = 0;
    std::uint32_t add = 0;
    std::uint32_t shiftRight = 0;
    std::uint32_t shiftLeft = 0;
    bool operator==(const ImageOverwriteConst& other) const = default;
    [[nodiscard]] bool Active() const { return knownBuffer != NoOverwriteRegister; }
};

struct ImageOverwriteConstReader {
    const void* context = nullptr;
    bool (*read)(const void* context, std::uint32_t knownBuffer, std::uint32_t byteOffset, std::uint32_t& out) = nullptr;
};

struct ImageOverwriteAxis {
    std::uint32_t groupAxis = 0;
    std::uint32_t tile = 0;
    std::uint32_t offsetRegister = NoOverwriteRegister;
    std::uint32_t boundRegister = NoOverwriteRegister;
    std::uint32_t boundImmediate = 0;
    std::uint32_t maxLane = 0;
    bool reversed = false;
    std::int32_t reverseShift = 0;
    ImageOverwriteConst baseConst{};
    ImageOverwriteConst boundConst{};
    bool operator==(const ImageOverwriteAxis& other) const = default;
};

struct ImageOverwriteRange {
    std::uint32_t groupAxis = 0;
    std::uint32_t scale = 0;
    std::int32_t minLane = 0;
    std::int32_t maxLane = 0;
    std::uint32_t bits = 0;
    bool operator==(const ImageOverwriteRange& other) const = default;
};

struct ImageOverwrite {
    bool proved = false;
    std::uint32_t fullGroups = 0;
    std::array<ImageOverwriteAxis, 2> axes{};
    std::array<ImageOverwriteRange, 4> ranges{};
    bool operator==(const ImageOverwrite& other) const = default;
};

struct ImageOverwriteDispatch {
    std::array<std::uint32_t, 3> groups{};
    std::array<std::uint32_t, 3> partialThreads{};
    std::array<std::uint32_t, 16> userData{};
    std::uint32_t userCount = 0;
};

[[nodiscard]] inline bool EvalImageOverwriteConst(const ImageOverwriteConst& term, const ImageOverwriteConstReader& reader, std::uint64_t& out) {
    if (reader.read == nullptr || term.shiftRight >= 32u || term.shiftLeft >= 24u) return false;
    std::uint32_t word = 0u;
    if (!reader.read(reader.context, term.knownBuffer, term.byteOffset, word)) return false;
    const auto sum = std::uint64_t{word} + std::uint64_t{term.add};
    if (sum > 0xffffffffull) return false;
    out = (sum >> term.shiftRight) << term.shiftLeft;
    return true;
}

[[nodiscard]] inline bool ImageOverwriteCovers(const ImageOverwrite& proof, const ImageOverwriteDispatch& dispatch, std::uint32_t width, std::uint32_t height, const ImageOverwriteConstReader& constReader = {}) {
    if (!proof.proved) return false;
    for (std::uint32_t axis = 0; axis < 3; ++axis) {
        if (dispatch.groups[axis] == 0u) return false;
        if ((proof.fullGroups & (1u << axis)) != 0u && dispatch.partialThreads[axis] != 0u) return false;
    }
    for (const auto& range : proof.ranges) {
        if (range.bits == 0u) continue;
        if (range.groupAxis >= 3u || range.minLane < 0 || dispatch.groups[range.groupAxis] == 0u) return false;
        const auto largest = std::uint64_t{range.scale} * (dispatch.groups[range.groupAxis] - 1u) + static_cast<std::uint64_t>(std::max(range.maxLane, 0));
        if (largest >= (std::uint64_t{1} << range.bits)) return false;
    }
    const std::array<std::uint32_t, 2> extent{width, height};
    for (std::size_t index = 0; index < proof.axes.size(); ++index) {
        const auto& axis = proof.axes[index];
        if (axis.groupAxis >= 3u || axis.tile == 0u) return false;
        const auto groups = std::uint64_t{dispatch.groups[axis.groupAxis]};
        if (axis.reversed) {
            if (axis.boundRegister != NoOverwriteRegister || axis.boundImmediate != 0u || axis.boundConst.Active()) return false;
            std::uint64_t baseValue = 0u;
            if (axis.baseConst.Active()) {
                if (axis.offsetRegister != NoOverwriteRegister || !EvalImageOverwriteConst(axis.baseConst, constReader, baseValue)) return false;
            } else if (axis.offsetRegister != NoOverwriteRegister) {
                if (axis.offsetRegister >= dispatch.userCount || axis.offsetRegister >= dispatch.userData.size()) return false;
                baseValue = dispatch.userData[axis.offsetRegister];
            } else {
                return false;
            }
            const auto shifted = static_cast<std::int64_t>(baseValue) - static_cast<std::int64_t>(axis.reverseShift);
            if (shifted < 0) return false;
            const auto base = static_cast<std::uint64_t>(shifted);
            if (base + axis.maxLane >= (std::uint64_t{1} << 31u)) return false;
            if (base > std::uint64_t{axis.tile} * (groups - 1u)) return false;
            if (base + axis.tile < extent[index]) return false;
            continue;
        }
        if (axis.offsetRegister != NoOverwriteRegister && (axis.offsetRegister >= dispatch.userCount || axis.offsetRegister >= dispatch.userData.size() || dispatch.userData[axis.offsetRegister] != 0u)) return false;
        if (axis.baseConst.Active()) {
            std::uint64_t baseValue = 0u;
            if (!EvalImageOverwriteConst(axis.baseConst, constReader, baseValue) || baseValue != 0u) return false;
        }
        if (axis.boundRegister != NoOverwriteRegister && (axis.boundRegister >= dispatch.userCount || axis.boundRegister >= dispatch.userData.size())) return false;
        if (std::uint64_t{axis.tile} * groups + axis.maxLane >= (std::uint64_t{1} << 31u)) return false;
        auto covered = std::uint64_t{axis.tile} * groups;
        if (axis.boundRegister != NoOverwriteRegister) covered = std::min<std::uint64_t>(covered, dispatch.userData[axis.boundRegister]);
        if (axis.boundImmediate != 0u) covered = std::min<std::uint64_t>(covered, axis.boundImmediate);
        if (axis.boundConst.Active()) {
            std::uint64_t boundValue = 0u;
            if (!EvalImageOverwriteConst(axis.boundConst, constReader, boundValue)) return false;
            covered = std::min<std::uint64_t>(covered, boundValue);
        }
        if (covered < extent[index]) return false;
    }
    return true;
}

}

#endif
