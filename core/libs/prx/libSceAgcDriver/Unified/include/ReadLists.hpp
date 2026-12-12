#ifndef CORE_LIBS_PRX_LIBSCEAGCDRIVER_UNIFIED_INCLUDE_READLISTS_HPP
#define CORE_LIBS_PRX_LIBSCEAGCDRIVER_UNIFIED_INCLUDE_READLISTS_HPP

#include "Optimization/ResourceProgram.hpp"
#include "CompiledVariant.hpp"
#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>
#include <string>
#include <vector>

namespace AgcDriver::Unified::ReadLists {

enum class Mode : std::uint8_t { Off, On, Verify };

[[nodiscard]] Mode CurrentMode();

void SetAllBranches(bool enabled);
[[nodiscard]] bool AllBranches();

enum class NodeOp : std::uint8_t {
    Fail,
    Const,
    UserData,
    Read,
    ReadConstBuffer,
    And32,
    And64,
    Or32,
    Xor32,
    Not32,
    IAdd32,
    IAdd64,
    ISub32,
    ISub64,
    IMul32,
    IMul64,
    Shl32,
    Shl64,
    Shr32,
    Shr64,
    ExtractHalf,
    AddCarry,
    ConstructU64,
    UExtract,
    Select,
    Opaque,
    ConvertF32U32,
    ConvertU32F32,
    FMul32,
    FTrunc32,
    FIsNan32,
    FOrdLessEqual32,
    FOrdGreaterEqual32,
    FUnordLessEqual32,
    FUnordGreaterEqual32,
    SMin32,
    UMin32,
    Sar32,
    Sar64,
    SExtract,
    Insert,
    IEqual32,
    INotEqual32,
    SLess32,
    ULess32,
    UGreater32,
    LogicalAnd,
    LogicalOr,
    LogicalXor,
    LogicalNot,
};

inline constexpr std::uint32_t NoNode = 0xffffffffu;
inline constexpr std::uint32_t NoGate = 0xffffffffu;

struct GraphNode {
    NodeOp op = NodeOp::Fail;
    bool loaded = false;
    std::uint8_t component = 0;
    std::uint8_t argumentCount = 0;
    std::int32_t baseWord = -1;
    std::uint32_t baseOffset = 0;
    std::uint32_t baseMask = ~std::uint32_t{0};
    std::array<std::uint32_t, 5> arguments{};
    std::uint64_t immediate = 0;
};

enum class Role : std::uint8_t { Buffer, KnownBuffer, KnownPointer, Image, Sampler, Flat, Guard, TableSource };

struct GraphOutput {
    Role role = Role::Buffer;
    std::uint32_t index = 0;
    std::uint32_t dword = 0;
    std::uint32_t node = 0;
    std::uint32_t gate = NoGate;
    std::uint32_t alsoGate = NoGate;
};

struct GraphBlock {
    std::uint32_t condition = NoNode;
    std::vector<std::uint32_t> successors;
    std::vector<std::uint32_t> gates;
};

struct ReadGraph {
    std::vector<GraphNode> nodes;
    std::vector<GraphOutput> outputs;
    std::uint32_t userWords = 0;
    std::vector<GraphBlock> blocks;
    std::uint32_t gates = 0;
    std::uint32_t imageGates = 0;
    std::uint32_t flatGates = 0;
    std::vector<std::vector<std::uint32_t>> requiredBlocks;
    std::vector<std::uint32_t> imageSources;
    std::vector<std::uint32_t> tableEvalSources;
    bool allBranches = false;
};

enum class LeafKind : std::uint8_t { Pass, Key, Address, Image };

inline constexpr std::uint16_t NoLeaf = 0xffffu;
inline constexpr std::size_t MaxUserWords = 64;
inline constexpr std::size_t MaxReads = 512;
inline constexpr std::size_t MaxLeaves = MaxUserWords + MaxReads;

struct ShapeRead {
    std::uint32_t node = 0;
    bool buffer = false;
    std::uint16_t lo = NoLeaf;
    std::uint16_t hi = NoLeaf;
    bool loAdds = false;
    std::uint32_t loAdd = 0;
    std::uint32_t loMask = ~std::uint32_t{0};
    std::uint32_t hiMask = ~std::uint32_t{0};
    std::uint32_t loNode = 0;
    std::uint32_t hiNode = 0;
};

struct Patch {
    Role role = Role::Buffer;
    std::uint32_t index = 0;
    std::uint32_t dword = 0;
    std::uint16_t leaf = 0;
    std::uint32_t output = 0;
};

struct Shape {
    ReadGraph graph;
    std::vector<ShapeRead> reads;
    std::vector<std::uint16_t> leafOfNode;
    std::vector<LeafKind> kinds;
    std::vector<std::uint32_t> keyMasks;
    std::vector<Patch> patches;
    std::vector<std::uint16_t> userChecks;
    std::vector<std::uint8_t> guardLeaves;
    std::shared_ptr<const ShaderRecompiler::IrResourcePlan> plan;
};

[[nodiscard]] std::shared_ptr<const Shape> Classify(ReadGraph graph, const char*& refusal);

enum class ReadMode : std::uint8_t { Word, BufferWord, BufferOutside, Skipped };

struct ListRead {
    std::uint16_t lo = NoLeaf;
    std::uint16_t hi = NoLeaf;
    ReadMode mode = ReadMode::Word;
    bool loAdds = false;
    std::uint32_t loAdd = 0;
    std::uint32_t loMask = ~std::uint32_t{0};
    std::uint32_t hiMask = ~std::uint32_t{0};
    std::uint64_t loConst = 0;
    std::uint64_t hiConst = 0;
    std::int64_t offset = 0;
    std::uint64_t learnedAddress = 0;
};

struct AtomicClockStamp {
    mutable std::atomic<std::uint64_t> value{0};
    AtomicClockStamp() = default;
    explicit AtomicClockStamp(std::uint64_t initial) : value(initial) {}
    AtomicClockStamp(const AtomicClockStamp& other) : value(other.value.load(std::memory_order_relaxed)) {}
    AtomicClockStamp& operator=(const AtomicClockStamp& other) {
        value.store(other.value.load(std::memory_order_relaxed), std::memory_order_relaxed);
        return *this;
    }
    [[nodiscard]] std::uint64_t Load() const noexcept { return value.load(std::memory_order_relaxed); }
    void Store(std::uint64_t next) const noexcept { value.store(next, std::memory_order_relaxed); }
};

struct LearnedTableSource {
    std::uint32_t source = 0;
    std::uint32_t dwordCount = 0;
    std::array<std::uint32_t, 8> dwords{};
};

struct TableValidation {
    std::uint64_t shaderBase = 0;
    std::uint64_t tableHash = 0;
    std::uint64_t userDataHash = 0;
    std::vector<LearnedTableSource> learnedSources;
    std::vector<std::pair<std::uint64_t, std::uint64_t>> ranges;
    mutable std::atomic<std::uint64_t> validSerial{0};
};

struct ReadList {
    std::shared_ptr<const Shape> shape;
    std::uint32_t userWords = 0;
    std::vector<ListRead> reads;
    std::vector<Patch> patches;
    std::vector<std::uint32_t> learned;
    std::uint64_t signature = 0;
    std::uint64_t shapeSignature = 0;
    std::shared_ptr<const ShaderRecompiler::CompiledVariant> variant;
    std::shared_ptr<const ShaderRecompiler::ResourceCapture> capture;
    std::shared_ptr<const ShaderRecompiler::RecompileResult> result;
    std::shared_ptr<const ShaderRecompiler::ResultTemplate> templateShape;
    ShaderRecompiler::TemplateWords words;
    std::vector<std::array<std::uint32_t, 8>> targetMerges;
    std::shared_ptr<const TableValidation> tableValidation;
    std::uint64_t allocationsGeneration = 0;
    bool registeredImages = false;
    mutable AtomicClockStamp used{};
};

[[nodiscard]] std::shared_ptr<ReadList> Compile(const std::shared_ptr<const Shape>& shape, std::span<const std::uint32_t> userData, std::span<const ShaderRecompiler::MemoryRegion> memory, const ShaderRecompiler::ResourceSnapshot* snapshot, const char*& refusal, std::uint64_t capturedSerial = 0u);

enum class ReadStatus : std::uint8_t { Ok, GpuOwned, Unreadable };

struct Reader {
    ReadStatus (*read)(void* context, std::uint64_t address, std::uint64_t learnedAddress, std::uint32_t& value) = nullptr;
    void* context = nullptr;
};

enum class Outcome : std::uint8_t { Hit, KeyChanged, ImageMoved, GpuOwned, Unreadable, Unsafe, ShortUserData, Count };

struct RunState {
    std::array<std::uint32_t, MaxLeaves> values{};
    std::array<std::uint64_t, MaxReads> addresses{};
    std::vector<std::pair<std::uint64_t, std::uint64_t>> extraReads;
    bool changed = false;
    bool guardChanged = false;
    bool imageMoved = false;
};

[[nodiscard]] Outcome Run(const ReadList& list, std::span<const std::uint32_t> userData, const Reader& reader, RunState& state, bool allowImageMove = false);
[[nodiscard]] std::shared_ptr<ReadList> CloneWithState(const ReadList& list, const RunState& state, std::shared_ptr<const ShaderRecompiler::ResourceCapture> capture, const ShaderRecompiler::TemplateWords& words);
void Apply(const ReadList& list, const RunState& state, ShaderRecompiler::ResourceSnapshot& snapshot);
void AppendReads(const ReadList& list, const RunState& state, std::vector<std::pair<std::uint64_t, std::uint64_t>>& reads);

[[nodiscard]] ReadGraph GraphFromPlan(const ShaderRecompiler::IrResourcePlan& plan, std::uint32_t userWords, const char*& refusal, bool gpuTables = false);
[[nodiscard]] std::shared_ptr<const Shape> ShapeFor(const std::shared_ptr<const ShaderRecompiler::IrResourcePlan>& plan, std::uint32_t userWords, const char*& refusal, bool gpuTables = false);
[[nodiscard]] const char* Ineligible(const ShaderRecompiler::ResourceSnapshot& snapshot);

[[nodiscard]] Reader GuestReader(void* pageCache);

struct GuestPageCache {
    std::uint64_t page = ~std::uint64_t{0};
};

struct StageKey {
    std::array<std::uint64_t, 12> words{};
    bool operator==(const StageKey&) const = default;
    [[nodiscard]] std::uint64_t Hash() const;
};

inline constexpr std::size_t Ways = 16;

struct Found {
    std::array<std::shared_ptr<const ReadList>, Ways> lists;
    std::size_t count = 0;
};

[[nodiscard]] Found Lookup(const StageKey& key);
void Touch(const ReadList& list);
void Store(const StageKey& key, std::shared_ptr<const ReadList> list);

enum class Count : std::uint8_t {
    Stages,
    Hits,
    PatchedHits,
    NoList,
    KeyChanged,
    ImageMoved,
    GpuOwned,
    Unreadable,
    Allocations,
    Ineligible,
    Compiles,
    CompileRefused,
    VerifyCompared,
    VerifyMismatches,
    Guarded,
    GuardChanged,
    Total,
};

void Note(Count count, std::uint64_t amount = 1);
void NoteIneligible(const char* reason);
void NoteCompileRefused(const char* reason);
void NoteRun(std::uint64_t nanoseconds);
[[nodiscard]] Count CountOf(Outcome outcome);
[[nodiscard]] std::string CensusLine(std::uint64_t frame);

}

#endif
