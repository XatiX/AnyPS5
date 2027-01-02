#ifndef CORE_SHADER_RECOMPILER_OPTIMIZATION_RESOURCEPROGRAM_HPP
#define CORE_SHADER_RECOMPILER_OPTIMIZATION_RESOURCEPROGRAM_HPP

#include "Recompiler.hpp"
#include "IntermediateRepresentation/IrProgram.hpp"
#include "Optimization/SrtWalker.hpp"
#include <cstdint>
#include <memory>
#include <span>

namespace ShaderRecompiler {

struct PreparedControlFlow;
struct SourceEntry;
class ShaderPreparationContext {
public:
    [[nodiscard]] std::shared_ptr<const PreparedControlFlow> AcquireFrontend(const RecompileRequest& request);
    [[nodiscard]] std::uint32_t ResourcePrograms() const;

private:
    friend IrProgram BuildResourceProgram(const RecompileRequest& request, ShaderPreparationContext* preparation, bool bufferLoadsIgnorePrevious);
    friend struct PreparedInterface;
    std::shared_ptr<const PreparedControlFlow> frontend;
    std::shared_ptr<SourceEntry> interfaceSource;
    std::unique_ptr<IrProgram> interfaceProgram;
    std::uint32_t resourcePrograms = 0;
};

[[nodiscard]] IrProgram PrepareResourceProgram(const RecompileRequest& request);
[[nodiscard]] IrProgram PrepareResourceProgram(const RecompileRequest& request, ShaderPreparationContext* preparation);
[[nodiscard]] std::uint64_t FrontEndBuilds();
[[nodiscard]] std::shared_ptr<const IrResourcePlan> GetResourcePlan(const RecompileRequest& request);

struct ResourceCapture {
    std::shared_ptr<const IrResourcePlan> plan;
    ResourceSnapshot snapshot;
    // The cache entry the plan belongs to; null when the request bypasses the cache.
    std::shared_ptr<SourceEntry> source;
    // The walk's read addresses when the plan has pure flat slots (the leaf of each pure slot,
    // and every other read sorted and deduplicated); empty otherwise.
    SrtReadTrace readTrace;
    SrtUserDataUse userDataUse;
    // APS5_PROFILE_DRAW: what CaptureResources spent resolving the source (the stage inputs, the
    // key over the code, the plan) before the walk.
    std::uint64_t sourceNanoseconds = 0;
    std::optional<std::shared_ptr<SourceEntry>> bindlessBorderSource;
    bool runtimeBufferDescriptors = false;
};
[[nodiscard]] std::shared_ptr<const ResourceCapture> CaptureResources(const RecompileRequest& request, const SrtRuntime& runtime);
[[nodiscard]] bool RepatchUserWords(const ResourceCapture& from, std::span<const std::uint32_t> userData, std::uint64_t words, ResourceCapture& out);

// The resolved source of a request (its cache entry with the plan built), for a driver that
// memoizes it per registered shader: ResolveSource is what CaptureResources does before the walk
// (the stage input validation, the key over the code, the lookup, the first-sight plan build), and
// the overload below captures over a handle without repeating it. A handle stays valid for every
// request with the same code and the same cache key fields (RecompileCacheKey::ContextHash plus
// the target); the vertex stages' input validation is repeated per capture because it reads V#
// fields the key does not cover. Null for a request that bypasses the cache (useCache false).
struct ResultTemplate {
    static constexpr std::uint32_t NoBinding = ~0u;
    std::shared_ptr<const RecompileResult> result;
    std::vector<std::pair<std::uint32_t, std::vector<std::uint32_t>>> buffers;
    std::vector<std::uint32_t> userWords;
    std::uint32_t shaderData = NoBinding;
    std::uint32_t flattenedSrt = NoBinding;
    bool pushData = false;
    bool refillable = false;
    std::uint64_t snapshotKey = 0;
};
struct TemplateWords {
    std::vector<std::byte> pushConstants;
    std::vector<std::pair<std::uint32_t, std::vector<std::uint32_t>>> bindings;
    std::uint32_t poisonedSrtReads = 0;
};
void RefillTemplate(const ResultTemplate& entry, const ResourceSnapshot& snapshot, TemplateWords& out);
[[nodiscard]] std::uint64_t ResultTemplateBytes(const ResultTemplate& entry);
[[nodiscard]] const char* TemplateWordsDifference(const ResultTemplate& entry, const TemplateWords& words, const RecompileResult& full);

struct CompiledVariant;
struct SourceHandle {
    std::shared_ptr<SourceEntry> source;
    std::shared_ptr<const CompiledVariant> artifact;
    std::vector<std::uint64_t> staticKey;
    bool gcnGuestShaders = false;
};
class PreparedShaderInvocation {
public:
    static std::optional<PreparedShaderInvocation> TryCreate(const RecompileRequest& request, const std::shared_ptr<const SourceHandle>& handle);
    static std::optional<PreparedShaderInvocation> TryCreate(const RecompileRequest& request, const std::shared_ptr<const SourceHandle>& handle, std::span<const std::uint64_t> key);
    const RecompileRequest& Request() const { return request; }
    std::shared_ptr<const SourceHandle> Source() const { return handle; }
    std::shared_ptr<const ResourceCapture> Capture(const SrtRuntime& runtime) const;
    std::shared_ptr<const RecompileResult> Materialize(const ResourceCapture& capture) const;
    [[nodiscard]] std::shared_ptr<const RecompileResult> MaterializeIfMemoized(const ResourceCapture& capture, bool* contended = nullptr) const;
    [[nodiscard]] PreparedShaderInvocation Rebound(const RecompileRequest& request) const;
    [[nodiscard]] std::uint64_t SnapshotKey(const ResourceCapture& capture) const;
    [[nodiscard]] std::uint64_t TemplateSnapshotKey(const ResourceCapture& capture) const;
    [[nodiscard]] std::uint64_t TemplateKey(const ResourceCapture& capture) const;
    [[nodiscard]] std::shared_ptr<const ResultTemplate> BuildTemplate(const ResourceCapture& capture) const;
    [[nodiscard]] std::shared_ptr<const RecompileResult> MaterializeUnshared(const ResourceCapture& capture) const;

private:
    PreparedShaderInvocation(const RecompileRequest& request, const std::shared_ptr<const SourceHandle>& handle);
    RecompileRequest request;
    std::shared_ptr<const SourceHandle> handle;
};
[[nodiscard]] std::span<const std::uint32_t> GetPreparedCode(const SourceHandle& handle);
[[nodiscard]] std::shared_ptr<const SourceHandle> PrepareShader(const RecompileRequest& request);
[[nodiscard]] std::shared_ptr<const SourceHandle> PrepareShader(const RecompileRequest& request, ShaderPreparationContext* preparation);
[[nodiscard]] bool MatchesPreparedShader(const RecompileRequest& request, const SourceHandle& handle);
void BuildPreparedShaderKey(const RecompileRequest& request, std::vector<std::uint64_t>& key);
[[nodiscard]] bool MatchesPreparedShader(const RecompileRequest& request, const SourceHandle& handle, std::span<const std::uint64_t> key);
[[nodiscard]] const CompiledShaderArtifact& GetPreparedArtifact(const SourceHandle& handle);
[[nodiscard]] std::shared_ptr<const RecompileResult> RegistrationResult(const RecompileRequest& request, const SourceHandle& handle);
[[nodiscard]] std::shared_ptr<const RecompileResult> MaterializeShader(const RecompileRequest& request, const ResourceCapture& capture, const SourceHandle& handle);
[[nodiscard]] std::shared_ptr<const SourceHandle> ResolveSource(const RecompileRequest& request);
void ReleaseUndrawnResourcePlan(const SourceHandle& handle);
[[nodiscard]] std::shared_ptr<const ResourceCapture> CaptureResources(const RecompileRequest& request, const SrtRuntime& runtime, const SourceHandle& handle);

}

#endif
