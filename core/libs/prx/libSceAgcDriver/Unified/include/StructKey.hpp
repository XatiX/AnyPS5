#ifndef CORE_LIBS_PRX_LIBSCEAGCDRIVER_UNIFIED_INCLUDE_STRUCTKEY_HPP
#define CORE_LIBS_PRX_LIBSCEAGCDRIVER_UNIFIED_INCLUDE_STRUCTKEY_HPP

#include "prx/libSceAgcDriver/Unified/include/Operation.hpp"
#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <vector>

namespace AgcDriver {
struct QueueState;
}

namespace AgcDriver::Unified {

enum class KeyPart : std::uint8_t {
    Packet,
    Program,
    Shader,
    Context,
    UserConfig,
    Layout,
    Scalars,
    Count,
};

enum class OpClass : std::uint8_t {
    Draw,
    Dispatch,
    Other,
    Count,
};

inline constexpr std::size_t KeyParts = static_cast<std::size_t>(KeyPart::Count);
inline constexpr std::size_t OpClasses = static_cast<std::size_t>(OpClass::Count);
inline constexpr std::size_t MissBuckets = KeyParts + 1;

[[nodiscard]] constexpr OpClass ClassOf(OpKind kind) {
    return IsDraw(kind) ? OpClass::Draw : IsDispatch(kind) ? OpClass::Dispatch : OpClass::Other;
}

[[nodiscard]] constexpr bool CutsRun(OpKind kind) {
    return kind == OpKind::Wait || kind == OpKind::RenderingWait || kind == OpKind::LabelStore || kind == OpKind::Flip || kind == OpKind::SubmissionEnd;
}

struct ReplayTally {
    std::uint64_t frames = 0;
    std::array<std::uint64_t, OpClasses> operations{};
    std::array<std::uint64_t, OpClasses> seen{};
    std::uint64_t distinctKeys = 0;
    std::uint64_t runs = 0;
    std::uint64_t workRuns = 0;
    std::uint64_t runsAtOrdinal = 0;
    std::uint64_t runsAnywhere = 0;
    std::uint64_t workInRunsAtOrdinal = 0;
    std::uint64_t workInRunsAnywhere = 0;
    std::array<std::uint64_t, MissBuckets> missedParts{};

    void Add(const ReplayTally& other);
};

struct ReplayShares {
    double frames = 0.0;
    std::array<double, OpClasses> operationsPerFrame{};
    double runsPerFrame = 0.0;
    double workRunsPerFrame = 0.0;
    double distinctKeysPerFrame = 0.0;
    double keysSeen = 0.0;
    std::array<double, OpClasses> keysSeenByClass{};
    double runsAtOrdinal = 0.0;
    double runsAnywhere = 0.0;
    double workInRunsAtOrdinal = 0.0;
    double workInRunsAnywhere = 0.0;
    std::array<double, OpClasses> missesPerFrame{};
    std::array<double, MissBuckets> missedPartsPerFrame{};
};

[[nodiscard]] ReplayShares Summarize(const ReplayTally& tally);

namespace StructKey {

[[nodiscard]] bool Enabled();
[[nodiscard]] std::span<const std::uint32_t> TargetAddressRegisters();
void Publish(const ReplayTally& frame);
[[nodiscard]] ReplayTally TakeCensus();
[[nodiscard]] std::string FormatCensus(const ReplayTally& tally);
[[nodiscard]] std::string CensusLine();

}

class StructKeys {
public:
    static constexpr std::size_t PatchCapacity = std::size_t{1} << 16u;
    static constexpr std::size_t PatchLimit = 512;

    StructKeys();
    StructKeys(const StructKeys&) = delete;
    StructKeys& operator=(const StructKeys&) = delete;

    void Draw(Operation& operation, std::span<const std::uint32_t> packet, const QueueState& queue);
    void Dispatch(Operation& operation, std::span<const std::uint32_t> packet, const QueueState& queue);
    void Other(Operation& operation);

    [[nodiscard]] std::span<const PatchWord> Patch(const Operation& operation) const;
    [[nodiscard]] std::uint64_t PreviousRun(std::uint32_t ordinal) const;
    [[nodiscard]] std::uint64_t LastRunKey() const { return lastRunKey; }
    [[nodiscard]] const std::array<std::uint64_t, KeyParts>& LastParts() const { return parts; }
    [[nodiscard]] std::uint64_t FramesEnded() const { return framesEnded; }

private:
    class KeySet {
    public:
        bool Insert(std::uint64_t key);
        [[nodiscard]] bool Contains(std::uint64_t key) const;
        void Clear();

    private:
        void grow();
        std::vector<std::uint64_t> slots = std::vector<std::uint64_t>(4096);
        std::size_t count = 0;
    };

    struct BankPart {
        std::uint64_t id = 0;
        std::uint64_t part = 0;
        std::uint64_t program = 0;
        std::uint64_t layout = 0;
        std::vector<PatchWord> words;
    };

    struct OpParts {
        std::array<std::uint64_t, KeyParts> parts{};
        OpClass kind = OpClass::Other;
    };

    void begin();
    void push(PatchSource source, std::uint32_t index, std::uint32_t value);
    void pushWide(PatchSource source, std::uint32_t lowIndex, std::uint64_t value);
    void append(const BankPart& bank);
    std::uint64_t packetPart(const Operation& operation, std::span<const std::uint32_t> packet, std::uint32_t dataWords);
    void contextPart(std::uint64_t id, const QueueState& queue);
    void drawShaderPart(std::uint64_t id, const QueueState& queue);
    void dispatchShaderPart(std::uint64_t id, const QueueState& queue);
    void userConfigPart(std::uint64_t id, const QueueState& queue);
    void finish(Operation& operation, OpClass kind);
    void closeRun();
    void endFrame(bool flipped);
    std::size_t missedPart(const OpParts& now, std::uint32_t position) const;

    std::vector<PatchWord> ring = std::vector<PatchWord>(PatchCapacity);
    std::uint64_t written = 0;
    std::uint64_t patchFirst = 0;
    std::array<std::uint64_t, KeyParts> parts{};
    BankPart context;
    BankPart drawShader;
    BankPart dispatchShader;
    BankPart userConfig;
    std::uint64_t runSerial = 1;
    std::uint32_t runOrdinal = 0;
    std::uint32_t runPosition = 0;
    std::uint64_t runHash = 0;
    std::uint32_t runWork = 0;
    std::size_t runStart = 0;
    std::uint64_t lastRunKey = 0;
    std::uint64_t flipsSeen = 0;
    std::uint64_t framesEnded = 0;
    bool havePrevious = false;
    ReplayTally tally;
    KeySet currentKeys;
    KeySet previousKeys;
    KeySet currentRunSet;
    KeySet previousRunSet;
    std::vector<std::uint64_t> currentRuns;
    std::vector<std::uint64_t> previousRuns;
    std::vector<std::size_t> currentRunStarts;
    std::vector<std::size_t> previousRunStarts;
    std::vector<OpParts> currentOps;
    std::vector<OpParts> previousOps;
};

}

#endif
