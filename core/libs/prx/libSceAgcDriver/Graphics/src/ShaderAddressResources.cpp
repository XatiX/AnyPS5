#include "prx/libSceAgcDriver/Graphics/include/ShaderResources.hpp"
#include "IntermediateRepresentation/IrMetadata/CompiledShaderInfo.hpp"
#include "BindlessImageAbi.hpp"
#include "RuntimeAbi.hpp"
#include <spirv/unified1/spirv.hpp>
#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#if ANYPS5_UNIFIED
#include "prx/libSceAgcDriver/Unified/include/FastLock.hpp"
#include <shared_mutex>
#endif
#include <tuple>
#include <unordered_map>
#include <unordered_set>
#include <utility>

namespace AgcDriver::Graphics {

namespace {

std::uint32_t pointerOperandStored(std::uint32_t opcode, std::span<const std::uint32_t> instruction) {
    switch (static_cast<spv::Op>(opcode)) {
    case spv::OpStore:
    case spv::OpCopyMemory:
    case spv::OpCopyMemorySized:
    case spv::OpAtomicStore:
    case spv::OpAtomicFlagClear:
    case spv::OpCooperativeMatrixStoreKHR:
    case spv::OpCooperativeMatrixStoreNV:
    case spv::OpCooperativeMatrixStoreTensorNV:
        return instruction.size() > 1 ? instruction[1] : 0u;
    case spv::OpAtomicExchange:
    case spv::OpAtomicCompareExchange:
    case spv::OpAtomicCompareExchangeWeak:
    case spv::OpAtomicIIncrement:
    case spv::OpAtomicIDecrement:
    case spv::OpAtomicIAdd:
    case spv::OpAtomicISub:
    case spv::OpAtomicSMin:
    case spv::OpAtomicUMin:
    case spv::OpAtomicSMax:
    case spv::OpAtomicUMax:
    case spv::OpAtomicAnd:
    case spv::OpAtomicOr:
    case spv::OpAtomicXor:
    case spv::OpAtomicFlagTestAndSet:
    case spv::OpAtomicFMinEXT:
    case spv::OpAtomicFMaxEXT:
    case spv::OpAtomicFAddEXT:
        return instruction.size() > 3 ? instruction[3] : 0u;
    default:
        return 0u;
    }
}

bool definesNoPointerValue(std::uint32_t opcode) {
    switch (static_cast<spv::Op>(opcode)) {
    case spv::OpTypePointer:
    case spv::OpTypeUntypedPointerKHR:
    case spv::OpTypeForwardPointer:
    case spv::OpName:
    case spv::OpMemberName:
    case spv::OpDecorate:
    case spv::OpMemberDecorate:
    case spv::OpDecorateId:
    case spv::OpDecorateString:
    case spv::OpMemberDecorateString:
        return true;
    default:
        return false;
    }
}

bool referencesNoValue(std::uint32_t opcode) {
    switch (static_cast<spv::Op>(opcode)) {
    case spv::OpCapability:
    case spv::OpExtension:
    case spv::OpExtInstImport:
    case spv::OpMemoryModel:
    case spv::OpEntryPoint:
    case spv::OpExecutionMode:
    case spv::OpExecutionModeId:
    case spv::OpSource:
    case spv::OpSourceExtension:
    case spv::OpString:
    case spv::OpLine:
    case spv::OpNoLine:
    case spv::OpModuleProcessed:
    case spv::OpConstantTrue:
    case spv::OpConstantFalse:
    case spv::OpConstant:
    case spv::OpConstantComposite:
    case spv::OpConstantNull:
    case spv::OpSpecConstantTrue:
    case spv::OpSpecConstantFalse:
    case spv::OpSpecConstant:
    case spv::OpSpecConstantComposite:
    case spv::OpSpecConstantOp:
        return true;
    default:
        return definesNoPointerValue(opcode) || (opcode >= spv::OpTypeVoid && opcode <= spv::OpTypeForwardPointer);
    }
}

template<typename TVisit>
bool forEachInstruction(std::span<const std::uint32_t> words, const TVisit& visit) {
    for (std::size_t at = 5; at < words.size();) {
        const auto count = words[at] >> 16u;
        if (count == 0 || at + count > words.size()) return false;
        visit(words[at] & 0xffffu, words.subspan(at, count));
        at += count;
    }
    return true;
}

std::unordered_set<std::uint32_t> heapHeaderPointers(std::span<const std::uint32_t> words) {
    std::unordered_map<std::uint32_t, std::uint32_t> sets;
    std::unordered_map<std::uint32_t, std::uint32_t> bindings;
    std::unordered_map<std::uint32_t, std::span<const std::uint32_t>> definitions;
    forEachInstruction(words, [&](std::uint32_t opcode, std::span<const std::uint32_t> instruction) {
        if (opcode == spv::OpDecorate && instruction.size() == 4 && instruction[2] == spv::DecorationDescriptorSet) sets[instruction[1]] = instruction[3];
        if (opcode == spv::OpDecorate && instruction.size() == 4 && instruction[2] == spv::DecorationBinding) bindings[instruction[1]] = instruction[3];
        const bool defined = opcode == spv::OpAccessChain || opcode == spv::OpInBoundsAccessChain || opcode == spv::OpLoad || opcode == spv::OpUConvert || opcode == spv::OpShiftLeftLogical || opcode == spv::OpBitwiseOr || opcode == spv::OpIAdd || opcode == spv::OpConvertUToPtr;
        if (defined && instruction.size() > 3) definitions[instruction[2]] = instruction;
    });
    const auto definition = [&](std::uint32_t id, spv::Op opcode, std::size_t operands) -> std::span<const std::uint32_t> {
        const auto found = definitions.find(id);
        if (found == definitions.end() || (found->second[0] & 0xffffu) != static_cast<std::uint32_t>(opcode) || found->second.size() != 3u + operands) return {};
        return found->second;
    };
    const auto headerVariable = [&](std::uint32_t id) {
        const auto set = sets.find(id);
        const auto binding = bindings.find(id);
        if (set == sets.end() || binding == bindings.end()) return false;
        return (set->second == ShaderRecompiler::BindlessImageAbi::HeapDescriptorSet && binding->second == ShaderRecompiler::BindlessImageAbi::HeaderBinding) ||
               (set->second == ShaderRecompiler::RuntimeAbi::DirectHeapSet && binding->second == ShaderRecompiler::RuntimeAbi::DirectHeapImageTableBinding);
    };
    const auto headerWide = [&](std::uint32_t id) {
        const auto widened = definition(id, spv::OpUConvert, 1u);
        if (widened.empty()) return false;
        const auto load = definitions.find(widened[3]);
        if (load == definitions.end() || (load->second[0] & 0xffffu) != spv::OpLoad || load->second.size() < 4u) return false;
        const auto chain = definitions.find(load->second[3]);
        if (chain == definitions.end() || ((chain->second[0] & 0xffffu) != spv::OpAccessChain && (chain->second[0] & 0xffffu) != spv::OpInBoundsAccessChain)) return false;
        return headerVariable(chain->second[3]);
    };
    const auto headerAddress = [&](std::uint32_t id) {
        const auto joined = definition(id, spv::OpBitwiseOr, 2u);
        if (joined.empty()) return false;
        for (std::size_t low = 3; low < 5; ++low) {
            const auto high = definition(joined[low == 3 ? 4 : 3], spv::OpShiftLeftLogical, 2u);
            if (headerWide(joined[low]) && !high.empty() && headerWide(high[3])) return true;
        }
        return false;
    };
    std::unordered_set<std::uint32_t> result;
    for (const auto& [id, instruction] : definitions) {
        if ((instruction[0] & 0xffffu) != spv::OpConvertUToPtr || instruction.size() != 4u) continue;
        const auto sum = definition(instruction[3], spv::OpIAdd, 2u);
        if (!sum.empty() && (headerAddress(sum[3]) || headerAddress(sum[4]))) result.insert(id);
    }
    return result;
}

bool storesThroughAddressesCached(const ShaderRecompiler::SharedSpirv& spirv) {
#if ANYPS5_UNIFIED
    static Unified::SrwMutex mutex;
#else
    static std::mutex mutex;
#endif
    static std::map<std::pair<std::uint64_t, std::uint64_t>, bool> known;
    const auto hash = spirv.ContentHash();
    const std::pair key{hash.low, hash.high};
    {
#if ANYPS5_UNIFIED
        std::shared_lock lock(mutex);
#else
        std::lock_guard lock(mutex);
#endif
        if (const auto found = known.find(key); found != known.end()) return found->second;
    }
    const bool stores = SpirvStoresThroughAddresses(spirv.Words());
    std::lock_guard lock(mutex);
    known.emplace(key, stores);
    return stores;
}

bool faultReportOnlyCached(const ShaderRecompiler::SharedSpirv& spirv, std::uint32_t set, std::uint32_t binding) {
#if ANYPS5_UNIFIED
    static Unified::SrwMutex mutex;
#else
    static std::mutex mutex;
#endif
    static std::map<std::tuple<std::uint64_t, std::uint64_t, std::uint32_t, std::uint32_t>, bool> known;
    const auto hash = spirv.ContentHash();
    const std::tuple key{hash.low, hash.high, set, binding};
    {
#if ANYPS5_UNIFIED
        std::shared_lock lock(mutex);
#else
        std::lock_guard lock(mutex);
#endif
        if (const auto found = known.find(key); found != known.end()) return found->second;
    }
    const bool reportOnly = SpirvFaultReportOnly(spirv.Words(), set, binding);
    std::lock_guard lock(mutex);
    known.emplace(key, reportOnly);
    return reportOnly;
}

std::uint64_t hashGuestBases(std::span<const KnownBufferGuestBase> guestBases) {
    std::uint64_t hash = 0xcbf29ce484222325ull;
    for (const auto& base : guestBases) {
        const std::uint64_t packed = (static_cast<std::uint64_t>(base.knownIndex) << 40u) | (static_cast<std::uint64_t>(base.flattenedSrt ? 1u : 0u) << 39u) | (static_cast<std::uint64_t>(base.full64 ? 1u : 0u) << 38u) | (static_cast<std::uint64_t>(base.lowDword & 0x7ffffu) << 19u) | (base.highDword & 0x7ffffu);
        hash = (hash ^ packed) * 0x100000001b3ull;
    }
    return hash;
}

SpirvKnownBufferAnalysis analyzeKnownBuffersCached(const ShaderRecompiler::SharedSpirv& spirv, std::uint32_t knownBufferDword, std::uint32_t knownBufferCount, std::span<const KnownBufferGuestBase> guestBases) {
#if ANYPS5_UNIFIED
    static Unified::SrwMutex mutex;
#else
    static std::mutex mutex;
#endif
    struct Slot {
        std::mutex mutex;
        std::optional<SpirvKnownBufferAnalysis> analysis;
    };
    static std::map<std::tuple<std::uint64_t, std::uint64_t, std::uint32_t, std::uint32_t, std::uint64_t>, std::shared_ptr<Slot>> known;
    const auto hash = spirv.ContentHash();
    const std::tuple key{hash.low, hash.high, knownBufferDword, knownBufferCount, hashGuestBases(guestBases)};
    std::shared_ptr<Slot> slot;
    {
#if ANYPS5_UNIFIED
        std::shared_lock lock(mutex);
#else
        std::lock_guard lock(mutex);
#endif
        if (const auto found = known.find(key); found != known.end()) slot = found->second;
    }
    if (slot == nullptr) {
        std::lock_guard lock(mutex);
        auto& held = known[key];
        if (held == nullptr) held = std::make_shared<Slot>();
        slot = held;
    }
    std::lock_guard lock(slot->mutex);
    if (!slot->analysis.has_value()) slot->analysis = SpirvAnalyzeKnownBuffers(spirv.Words(), knownBufferDword, knownBufferCount, guestBases);
    return *slot->analysis;
}

}

std::vector<KnownBufferGuestBase> CollectKnownBufferGuestBases(const ShaderRecompiler::CompiledShaderInfo& info, const ShaderRecompiler::IrResourcePlan* plan) {
    std::vector<KnownBufferGuestBase> out;
    if (plan == nullptr || info.info.knownBuffers.empty()) return out;
    const auto& regs = info.bindings.userDataRegisters;
    const auto limit = std::min<std::size_t>(info.info.knownBuffers.size(), 64u);
    out.reserve(limit);
    if (!plan->compact.values.empty()) {
        const auto& compact = plan->compact;
        const auto resolveCompactUserData = [&](std::uint32_t valueId, std::uint32_t& dwordOut) -> bool {
            if (valueId >= compact.values.size()) return false;
            const auto& v = compact.values[valueId];
            if (v.hasImmediate || v.opcode != ShaderRecompiler::IrOpcode::GetUserData || v.argumentCount != 1u || v.firstArgument >= compact.arguments.size()) return false;
            const auto argId = compact.arguments[v.firstArgument];
            if (argId >= compact.values.size() || compact.values[argId].type != ShaderRecompiler::IrType::ScalarReg) return false;
            const auto reg = compact.values[argId].registerIndex;
            const auto found = std::lower_bound(regs.begin(), regs.end(), reg);
            if (found == regs.end() || *found != reg) return false;
            dwordOut = static_cast<std::uint32_t>(found - regs.begin());
            return true;
        };
        std::unordered_map<std::uint32_t, std::uint32_t> srtCompactOffsets;
        const auto srtCount = std::min(plan->srtReads.size(), compact.srtReads.size());
        if (srtCount != 0u) {
            srtCompactOffsets.reserve(srtCount);
            for (std::size_t slot = 0; slot < srtCount; ++slot) {
                const auto valueId = compact.srtReads[slot];
                if (valueId != ShaderRecompiler::CompactResourcePlan::NoValue) srtCompactOffsets[valueId] = plan->srtReads[slot].flatOffset;
            }
        }
        for (std::size_t index = 0; index < limit; ++index) {
            const auto& kb = info.info.knownBuffers[index];
            if (kb.source >= plan->descriptorSources.size() || plan->descriptorSources[kb.source].dwordCount < 2u) continue;
            if (kb.source * 8u + 1u >= compact.sourceDwords.size()) continue;
            const auto d0 = compact.sourceDwords[kb.source * 8u];
            const auto d1 = compact.sourceDwords[kb.source * 8u + 1u];
            if (d0 == ShaderRecompiler::CompactResourcePlan::NoValue || d1 == ShaderRecompiler::CompactResourcePlan::NoValue) continue;
            std::uint32_t lo = 0;
            std::uint32_t hi = 0;
            if (resolveCompactUserData(d0, lo) && resolveCompactUserData(d1, hi)) {
                out.push_back({static_cast<std::uint32_t>(index), false, kb.Pointer(), lo, hi});
            } else if (!srtCompactOffsets.empty()) {
                const auto it0 = srtCompactOffsets.find(d0);
                const auto it1 = srtCompactOffsets.find(d1);
                if (it0 != srtCompactOffsets.end() && it1 != srtCompactOffsets.end()) {
                    out.push_back({static_cast<std::uint32_t>(index), true, kb.Pointer(), it0->second, it1->second});
                }
            }
        }
        return out;
    }
    const auto resolveUserData = [&](const ShaderRecompiler::IrValue* value, std::uint32_t& dwordOut) -> bool {
        if (value == nullptr || value->HasImmediate() || value->Opcode() != ShaderRecompiler::IrOpcode::GetUserData) return false;
        if (value->ArgumentCount() != 1u || value->Argument(0) == nullptr || value->Argument(0)->Type() != ShaderRecompiler::IrType::ScalarReg) return false;
        const auto reg = static_cast<std::uint32_t>(value->Argument(0)->Register().index);
        const auto found = std::lower_bound(regs.begin(), regs.end(), reg);
        if (found == regs.end() || *found != reg) return false;
        dwordOut = static_cast<std::uint32_t>(found - regs.begin());
        return true;
    };
    std::unordered_map<const ShaderRecompiler::IrValue*, std::uint32_t> srtOffsets;
    if (!plan->srtReads.empty()) {
        srtOffsets.reserve(plan->srtReads.size());
        for (const auto& read : plan->srtReads) {
            if (read.value != nullptr) srtOffsets[read.value->Resolve()] = read.flatOffset;
        }
    }
    for (std::size_t index = 0; index < limit; ++index) {
        const auto& kb = info.info.knownBuffers[index];
        if (kb.source >= plan->descriptorSources.size()) continue;
        const auto& src = plan->descriptorSources[kb.source];
        if (src.dwordCount < 2u || src.dwords[0] == nullptr || src.dwords[1] == nullptr) continue;
        const auto* d0 = src.dwords[0]->Resolve();
        const auto* d1 = src.dwords[1]->Resolve();
        std::uint32_t lo = 0;
        std::uint32_t hi = 0;
        if (resolveUserData(d0, lo) && resolveUserData(d1, hi)) {
            out.push_back({static_cast<std::uint32_t>(index), false, kb.Pointer(), lo, hi});
        } else if (!srtOffsets.empty()) {
            const auto it0 = srtOffsets.find(d0);
            const auto it1 = srtOffsets.find(d1);
            if (it0 != srtOffsets.end() && it1 != srtOffsets.end()) {
                out.push_back({static_cast<std::uint32_t>(index), true, kb.Pointer(), it0->second, it1->second});
            }
        }
    }
    return out;
}

SpirvKnownBufferAnalysis ShaderAnalyzeKnownBuffers(const ShaderRecompiler::SharedSpirv& spirv, std::uint32_t knownBufferDword, std::uint32_t knownBufferCount, std::span<const KnownBufferGuestBase> guestBases) {
    return analyzeKnownBuffersCached(spirv, knownBufferDword, knownBufferCount, guestBases);
}

std::uint64_t ShaderKnownBufferWriteOnlyMask(const ShaderRecompiler::SharedSpirv& spirv, std::uint32_t knownBufferDword, std::uint32_t knownBufferCount, std::span<const KnownBufferGuestBase> guestBases) {
    if (knownBufferCount == 0u) return 0ull;
    return analyzeKnownBuffersCached(spirv, knownBufferDword, knownBufferCount, guestBases).writeOnlyMask;
}

std::uint64_t SpirvKnownBufferWriteOnlyMask(std::span<const std::uint32_t> words, std::uint32_t knownBufferDword, std::uint32_t knownBufferCount, std::span<const KnownBufferGuestBase> guestBases) {
    if (knownBufferCount == 0u) return 0ull;
    return SpirvAnalyzeKnownBuffers(words, knownBufferDword, knownBufferCount, guestBases).writeOnlyMask;
}

SpirvKnownBufferAnalysis SpirvAnalyzeKnownBuffers(std::span<const std::uint32_t> words, std::uint32_t knownBufferDword, std::uint32_t knownBufferCount, std::span<const KnownBufferGuestBase> guestBases) {
    if (words.size() < 5u || words[0] != spv::MagicNumber) return {0ull, true, true, 0ull, 0ull, true};
    const auto count = std::min<std::uint32_t>(knownBufferCount, 64u);
    std::unordered_map<std::uint32_t, std::uint32_t> sets;
    std::unordered_map<std::uint32_t, std::uint32_t> bindings;
    std::unordered_map<std::uint32_t, std::uint32_t> constants;
    std::unordered_set<std::uint32_t> zeroIds;
    std::unordered_set<std::uint32_t> mask48Ids;
    std::unordered_set<std::uint32_t> pushVars;
    std::unordered_set<std::uint32_t> namedFaultVars;
    std::unordered_set<std::uint32_t> internalFuncs;
    std::unordered_set<std::uint32_t> lookupFuncs;
    std::unordered_set<std::uint32_t> bindlessLookupFuncs;
    std::unordered_map<std::uint32_t, std::size_t> knownFormattedAnchorParam;
    std::unordered_set<std::uint32_t> physPtrTypes;
    std::unordered_set<std::uint32_t> u64Types;
    std::unordered_map<std::uint32_t, std::span<const std::uint32_t>> defs;
    const bool readable = forEachInstruction(words, [&](std::uint32_t opcode, std::span<const std::uint32_t> inst) {
        if (opcode == spv::OpDecorate && inst.size() == 4u && inst[2] == spv::DecorationDescriptorSet) sets[inst[1]] = inst[3];
        else if (opcode == spv::OpDecorate && inst.size() == 4u && inst[2] == spv::DecorationBinding) bindings[inst[1]] = inst[3];
        else if (opcode == spv::OpName && inst.size() >= 3u) {
            const auto* raw = reinterpret_cast<const char*>(inst.data() + 2u);
            const auto maxBytes = (inst.size() - 2u) * sizeof(std::uint32_t);
            const auto len = static_cast<std::size_t>(std::find(raw, raw + maxBytes, '\0') - raw);
            const std::string_view name(raw, len);
            if (name == "fault_buffer") namedFaultVars.insert(inst[1]);
            else if (name == "bda_store_page_pointer") internalFuncs.insert(inst[1]);
            else if (name == "get_bda_pointer" || name == "probe_bda_pointer" || name == "get_bda_write_pointer" || name == "probe_bda_write_pointer" || name == "get_bda_atomic_pointer" || name == "bda_anchor_range") lookupFuncs.insert(inst[1]);
            else if (name == "bindless_lookup" || name == "bindless_probe" || name == "bindless_lookup_table_sampler" || name == "bindless_probe_table_sampler") bindlessLookupFuncs.insert(inst[1]);
            else if (name.starts_with("load_known_formatted_gpu_buffer_")) knownFormattedAnchorParam[inst[1]] = 10u;
            else if (name.starts_with("store_known_formatted_gpu_buffer_")) knownFormattedAnchorParam[inst[1]] = 11u;
        } else if (opcode == spv::OpTypeInt && inst.size() >= 4u && inst[2] == 64u) {
            u64Types.insert(inst[1]);
        } else if (opcode == spv::OpConstant && inst.size() == 4u) {
            constants[inst[2]] = inst[3];
            if (inst[3] == 0u) zeroIds.insert(inst[2]);
        } else if (opcode == spv::OpConstant && inst.size() == 5u && inst[4] == 0u) {
            constants[inst[2]] = inst[3];
            if (inst[3] == 0u) zeroIds.insert(inst[2]);
        } else if (opcode == spv::OpConstant && inst.size() == 5u && inst[3] == 0xffffffffu && inst[4] == 0xffffu) {
            mask48Ids.insert(inst[2]);
        } else if (opcode == spv::OpConstantNull && inst.size() == 3u) zeroIds.insert(inst[2]);
        else if (opcode == spv::OpVariable && inst.size() >= 4u && inst[3] == spv::StorageClassPushConstant) pushVars.insert(inst[2]);
        else if ((opcode == spv::OpTypePointer || opcode == spv::OpTypeUntypedPointerKHR) && inst.size() > 2u && inst[2] == spv::StorageClassPhysicalStorageBuffer) physPtrTypes.insert(inst[1]);
        if ((opcode == spv::OpAccessChain || opcode == spv::OpInBoundsAccessChain || opcode == spv::OpIAdd || opcode == spv::OpISub) && inst.size() > 3u) defs[inst[2]] = inst;
    });
    if (!readable) return {0ull, true, true, 0ull, 0ull, true};
    if (physPtrTypes.empty()) return {0ull, false, false, 0ull, 0ull, false};
    std::unordered_set<std::uint32_t> shaderDataVars;
    std::unordered_set<std::uint32_t> flattenedSrtVars;
    std::unordered_set<std::uint32_t> faultVars = std::move(namedFaultVars);
    std::unordered_set<std::uint32_t> headerVars;
    constexpr auto BindingCount = static_cast<std::uint32_t>(ShaderRecompiler::RuntimeAbi::Binding::Count);
    constexpr auto MaxNativeBinding = ShaderRecompiler::RuntimeAbi::StageCount * BindingCount;
    for (const auto& [id, binding] : bindings) {
        const auto setIt = sets.find(id);
        if (setIt == sets.end()) continue;
        const auto set = setIt->second;
        if ((set == ShaderRecompiler::BindlessImageAbi::HeapDescriptorSet && binding == ShaderRecompiler::BindlessImageAbi::HeaderBinding) ||
            (set == ShaderRecompiler::RuntimeAbi::DirectHeapSet && binding == ShaderRecompiler::RuntimeAbi::DirectHeapImageTableBinding)) {
            headerVars.insert(id);
        } else if ((set == ShaderRecompiler::RuntimeAbi::DescriptorSet || set == ShaderRecompiler::RuntimeAbi::FragmentDescriptorSet) && binding < MaxNativeBinding) {
            const auto kind = binding % BindingCount;
            if (kind == static_cast<std::uint32_t>(ShaderRecompiler::RuntimeAbi::Binding::ShaderData)) shaderDataVars.insert(id);
            else if (kind == static_cast<std::uint32_t>(ShaderRecompiler::RuntimeAbi::Binding::FlattenedSrt)) flattenedSrtVars.insert(id);
            else if (kind == static_cast<std::uint32_t>(ShaderRecompiler::RuntimeAbi::Binding::FaultBuffer)) faultVars.insert(id);
        }
    }
    std::unordered_set<std::uint32_t> physPtrs;
    std::unordered_map<std::uint32_t, std::uint64_t> originMask;
    std::unordered_set<std::uint32_t> internalIds;
    std::unordered_map<std::uint32_t, std::uint32_t> knownDwordLoad;
    std::unordered_map<std::uint32_t, std::uint64_t> guestLoLoadMask;
    std::unordered_map<std::uint32_t, std::uint64_t> guestHiLoadMask;
    std::unordered_map<std::uint32_t, std::uint64_t> guestHiFullLoadMask;
    const auto resolveDwordIndex = [&](std::span<const std::uint32_t> chain, std::uint32_t& dwordIdx) -> bool {
        if (chain.size() != 6u) return false;
        const auto base = chain[3];
        if (shaderDataVars.contains(base)) {
            const auto c = constants.find(chain[5]);
            if (c == constants.end()) return false;
            dwordIdx = c->second;
            return true;
        }
        if (pushVars.contains(base)) {
            if (const auto c = constants.find(chain[5]); c != constants.end()) {
                dwordIdx = c->second;
                return true;
            }
            const auto addIt = defs.find(chain[5]);
            if (addIt == defs.end() || (addIt->second[0] & 0xffffu) != spv::OpIAdd || addIt->second.size() != 5u) return false;
            const auto checkSide = [&](std::uint32_t constOp, std::uint32_t subOp) {
                const auto c = constants.find(constOp);
                const auto s = defs.find(subOp);
                if (c == constants.end() || s == defs.end() || (s->second[0] & 0xffffu) != spv::OpISub) return false;
                dwordIdx = c->second;
                return true;
            };
            return checkSide(addIt->second[4], addIt->second[3]) || checkSide(addIt->second[3], addIt->second[4]);
        }
        return false;
    };
    const auto recordGuestDword = [&](std::uint32_t loadId, bool fromSrt, std::uint32_t dwordIdx) {
        for (const auto& base : guestBases) {
            if (base.flattenedSrt != fromSrt || base.knownIndex >= count) continue;
            const std::uint64_t bit = std::uint64_t{1} << base.knownIndex;
            if (dwordIdx == base.lowDword) guestLoLoadMask[loadId] |= bit;
            if (dwordIdx == base.highDword) {
                guestHiLoadMask[loadId] |= bit;
                if (base.full64) guestHiFullLoadMask[loadId] |= bit;
            }
        }
    };
    forEachInstruction(words, [&](std::uint32_t opcode, std::span<const std::uint32_t> inst) {
        if (inst.size() > 2u && !definesNoPointerValue(opcode) && physPtrTypes.contains(inst[1])) physPtrs.insert(inst[2]);
        if (opcode == spv::OpLoad && inst.size() >= 4u) {
            const auto chainIt = defs.find(inst[3]);
            if (chainIt != defs.end()) {
                const auto chainOp = chainIt->second[0] & 0xffffu;
                if ((chainOp == spv::OpAccessChain || chainOp == spv::OpInBoundsAccessChain) && chainIt->second.size() > 3u) {
                    const auto var = chainIt->second[3];
                    if (headerVars.contains(var) || faultVars.contains(var)) {
                        internalIds.insert(inst[2]);
                    } else if (flattenedSrtVars.contains(var) && chainIt->second.size() == 6u) {
                        if (const auto c = constants.find(chainIt->second[5]); c != constants.end()) {
                            recordGuestDword(inst[2], true, c->second);
                        }
                    } else {
                        std::uint32_t dwordIdx = 0u;
                        if (resolveDwordIndex(chainIt->second, dwordIdx)) {
                            if (dwordIdx >= knownBufferDword && dwordIdx < knownBufferDword + count * 4u) {
                                const auto rem = (dwordIdx - knownBufferDword) % 4u;
                                if (rem == 0u || rem == 1u) knownDwordLoad[inst[2]] = (dwordIdx - knownBufferDword) / 4u;
                            }
                            if (!guestBases.empty()) recordGuestDword(inst[2], false, dwordIdx);
                        }
                    }
                }
            }
        }
    });
    std::unordered_set<std::uint32_t> entryFuncs;
    struct FuncBody {
        std::uint32_t id = 0;
        std::vector<std::pair<std::uint32_t, std::uint32_t>> params;
        std::vector<std::span<const std::uint32_t>> insts;
    };
    std::vector<FuncBody> functions;
    std::unordered_map<std::uint32_t, std::size_t> funcById;
    bool inFunc = false;
    forEachInstruction(words, [&](std::uint32_t opcode, std::span<const std::uint32_t> inst) {
        if (opcode == spv::OpEntryPoint && inst.size() > 2u) {
            entryFuncs.insert(inst[2]);
            return;
        }
        if (opcode == spv::OpFunction && inst.size() > 2u) {
            funcById[inst[2]] = functions.size();
            functions.push_back({inst[2], {}, {}});
            inFunc = true;
            return;
        }
        if (opcode == spv::OpFunctionEnd) {
            inFunc = false;
            return;
        }
        if (!inFunc) return;
        auto& fn = functions.back();
        if (opcode == spv::OpFunctionParameter && inst.size() > 2u) {
            fn.params.emplace_back(inst[1], inst[2]);
            return;
        }
        fn.insts.push_back(inst);
    });
    if (entryFuncs.empty()) return {0ull, false, false, 0ull, 0ull, false};
    struct HelperSummary {
        std::uint64_t readParamMask = 0ull;
        std::uint64_t storeParamMask = 0ull;
        std::uint64_t returnParamMask = 0ull;
        std::uint64_t readKnownMask = 0ull;
        std::uint64_t storeKnownMask = 0ull;
        std::uint64_t returnKnownMask = 0ull;
        bool unattributedRead = false;
        bool unattributedStore = false;
    };
    std::unordered_map<std::uint32_t, HelperSummary> helpers;
    const auto buildKnownAnchorMask = [&](const std::vector<std::span<const std::uint32_t>>& insts) {
        std::unordered_map<std::uint32_t, std::uint64_t> mask;
        if (knownDwordLoad.empty()) return mask;
        const auto maskOf = [&](std::uint32_t id) {
            const auto it = mask.find(id);
            return it != mask.end() ? it->second : 0ull;
        };
        for (int pass = 0; pass < 4; ++pass) {
            bool changed = false;
            for (const auto inst : insts) {
                if (inst.size() < 4u) continue;
                const auto opcode = inst[0] & 0xffffu;
                const auto res = inst[2];
                std::uint64_t nextMask = 0ull;
                switch (static_cast<spv::Op>(opcode)) {
                    case spv::OpUConvert:
                        if (const auto kb = knownDwordLoad.find(inst[3]); kb != knownDwordLoad.end()) nextMask |= std::uint64_t{1} << kb->second;
                        nextMask |= maskOf(inst[3]);
                        break;
                    case spv::OpShiftLeftLogical:
                        nextMask = maskOf(inst[3]);
                        break;
                    case spv::OpBitwiseOr:
                        if (inst.size() >= 5u) nextMask = maskOf(inst[3]) | maskOf(inst[4]);
                        break;
                    case spv::OpCopyObject:
                    case spv::OpBitcast:
                        nextMask = maskOf(inst[3]);
                        break;
                    case spv::OpSelect:
                        if (inst.size() >= 6u) nextMask = maskOf(inst[4]) | maskOf(inst[5]);
                        break;
                    case spv::OpPhi:
                        for (std::size_t k = 3u; k + 1u < inst.size(); k += 2u) nextMask |= maskOf(inst[k]);
                        break;
                    default:
                        break;
                }
                if (nextMask != 0ull) {
                    auto& dst = mask[res];
                    if ((dst | nextMask) != dst) {
                        dst |= nextMask;
                        changed = true;
                    }
                }
            }
            if (!changed) break;
        }
        return mask;
    };
    const auto propagateMask = [&](const std::vector<std::span<const std::uint32_t>>& insts, std::unordered_map<std::uint32_t, std::uint64_t>& maskMap, std::unordered_set<std::uint32_t>& intern, bool useKnownLoads, bool useHelpers) {
        const auto maskOf = [&](std::uint32_t id) {
            const auto it = maskMap.find(id);
            return it != maskMap.end() ? it->second : 0ull;
        };
        const auto mapLookup = [](const std::unordered_map<std::uint32_t, std::uint64_t>& m, std::uint32_t id) {
            const auto it = m.find(id);
            return it != m.end() ? it->second : 0ull;
        };
        const auto constEquals = [&](std::uint32_t id, std::uint32_t expected) {
            const auto it = constants.find(id);
            return it != constants.end() && it->second == expected;
        };
        std::unordered_map<std::uint32_t, std::uint64_t> hi16Mask;
        std::unordered_map<std::uint32_t, std::uint64_t> u64LoMask;
        std::unordered_map<std::uint32_t, std::uint64_t> u64HiPreMask;
        std::unordered_map<std::uint32_t, std::uint64_t> u64HiShiftedMask;
        std::unordered_map<std::uint32_t, std::uint64_t> u64HiRawPreMask;
        std::unordered_map<std::uint32_t, std::uint64_t> u64HiRawShiftedMask;
        std::unordered_map<std::uint32_t, std::uint64_t> u64Raw48PairMask;
        const bool trackGuest = useKnownLoads && (!guestLoLoadMask.empty() || !guestHiLoadMask.empty());
        for (int pass = 0; pass < 8; ++pass) {
            bool changed = false;
            for (const auto inst : insts) {
                if (inst.size() < 4u) continue;
                const auto opcode = inst[0] & 0xffffu;
                const auto res = inst[2];
                std::uint64_t nextMask = 0ull;
                bool nextInternal = false;
                if (trackGuest) {
                    if (opcode == spv::OpBitFieldUExtract && inst.size() >= 6u && constEquals(inst[4], 0u) && constEquals(inst[5], 16u)) {
                        if (const auto hm = mapLookup(guestHiLoadMask, inst[3]); hm != 0ull) {
                            auto& dst = hi16Mask[res];
                            if ((dst | hm) != dst) {
                                dst |= hm;
                                changed = true;
                            }
                        }
                    } else if (opcode == spv::OpBitwiseAnd && inst.size() >= 5u) {
                        std::uint64_t hm = 0ull;
                        if (constEquals(inst[4], 0xffffu)) hm = mapLookup(guestHiLoadMask, inst[3]);
                        else if (constEquals(inst[3], 0xffffu)) hm = mapLookup(guestHiLoadMask, inst[4]);
                        if (hm != 0ull) {
                            auto& dst = hi16Mask[res];
                            if ((dst | hm) != dst) {
                                dst |= hm;
                                changed = true;
                            }
                        }
                    }
                }
                switch (static_cast<spv::Op>(opcode)) {
                    case spv::OpUConvert:
                        if (!u64Types.contains(inst[1])) break;
                        if (intern.contains(inst[3])) {
                            nextInternal = true;
                        } else {
                            if (useKnownLoads) {
                                if (const auto kb = knownDwordLoad.find(inst[3]); kb != knownDwordLoad.end()) nextMask |= std::uint64_t{1} << kb->second;
                                if (trackGuest) {
                                    if (const auto lm = mapLookup(guestLoLoadMask, inst[3]); lm != 0ull) {
                                        auto& dst = u64LoMask[res];
                                        if ((dst | lm) != dst) {
                                            dst |= lm;
                                            changed = true;
                                        }
                                    }
                                    const auto hm = mapLookup(hi16Mask, inst[3]) | mapLookup(guestHiFullLoadMask, inst[3]);
                                    if (hm != 0ull) {
                                        auto& dst = u64HiPreMask[res];
                                        if ((dst | hm) != dst) {
                                            dst |= hm;
                                            changed = true;
                                        }
                                    }
                                    if (const auto rawHm = mapLookup(guestHiLoadMask, inst[3]); rawHm != 0ull) {
                                        auto& dst = u64HiRawPreMask[res];
                                        if ((dst | rawHm) != dst) {
                                            dst |= rawHm;
                                            changed = true;
                                        }
                                    }
                                }
                            }
                            nextMask |= maskOf(inst[3]);
                        }
                        break;
                    case spv::OpShiftLeftLogical:
                        if (intern.contains(inst[3])) {
                            nextInternal = true;
                        } else {
                            if (trackGuest && inst.size() >= 5u && constEquals(inst[4], 32u)) {
                                if (const auto hm = mapLookup(u64HiPreMask, inst[3]); hm != 0ull) {
                                    auto& dst = u64HiShiftedMask[res];
                                    if ((dst | hm) != dst) {
                                        dst |= hm;
                                        changed = true;
                                    }
                                }
                                if (const auto rawHm = mapLookup(u64HiRawPreMask, inst[3]); rawHm != 0ull) {
                                    auto& dst = u64HiRawShiftedMask[res];
                                    if ((dst | rawHm) != dst) {
                                        dst |= rawHm;
                                        changed = true;
                                    }
                                }
                            }
                            nextMask = maskOf(inst[3]);
                        }
                        break;
                    case spv::OpBitwiseOr:
                    case spv::OpBitwiseAnd:
                    case spv::OpIAdd:
                    case spv::OpISub:
                        if (inst.size() >= 5u) {
                            if (opcode == spv::OpBitwiseAnd) {
                                const auto c3 = constants.find(inst[3]);
                                const auto c4 = constants.find(inst[4]);
                                if ((c3 != constants.end() && c3->second < 0x10000u) || (c4 != constants.end() && c4->second < 0x10000u)) break;
                            }
                            if (intern.contains(inst[3]) || intern.contains(inst[4])) {
                                nextInternal = true;
                            } else {
                                if (trackGuest && opcode == spv::OpBitwiseOr) {
                                    nextMask |= (mapLookup(u64LoMask, inst[3]) & mapLookup(u64HiShiftedMask, inst[4])) | (mapLookup(u64LoMask, inst[4]) & mapLookup(u64HiShiftedMask, inst[3]));
                                    const auto rawPair = (mapLookup(u64LoMask, inst[3]) & mapLookup(u64HiRawShiftedMask, inst[4])) | (mapLookup(u64LoMask, inst[4]) & mapLookup(u64HiRawShiftedMask, inst[3]));
                                    if (rawPair != 0ull) {
                                        auto& dst = u64Raw48PairMask[res];
                                        if ((dst | rawPair) != dst) {
                                            dst |= rawPair;
                                            changed = true;
                                        }
                                    }
                                }
                                if (trackGuest && opcode == spv::OpBitwiseAnd) {
                                    if (mask48Ids.contains(inst[4])) nextMask |= mapLookup(u64Raw48PairMask, inst[3]);
                                    else if (mask48Ids.contains(inst[3])) nextMask |= mapLookup(u64Raw48PairMask, inst[4]);
                                }
                                nextMask |= maskOf(inst[3]) | maskOf(inst[4]);
                            }
                        }
                        break;
                    case spv::OpSelect:
                        if (inst.size() >= 6u) {
                            const bool i4 = intern.contains(inst[4]);
                            const bool i5 = intern.contains(inst[5]);
                            nextMask = maskOf(inst[4]) | maskOf(inst[5]);
                            nextInternal = nextMask == 0ull && (i4 || i5) && (i4 || zeroIds.contains(inst[4])) && (i5 || zeroIds.contains(inst[5]));
                        }
                        break;
                    case spv::OpCompositeConstruct:
                        for (std::size_t k = 3u; k < inst.size(); ++k) {
                            nextMask |= maskOf(inst[k]);
                            if (intern.contains(inst[k])) nextInternal = true;
                        }
                        if (nextMask != 0ull) nextInternal = false;
                        break;
                    case spv::OpCompositeExtract:
                        nextMask = maskOf(inst[3]);
                        nextInternal = nextMask == 0ull && intern.contains(inst[3]);
                        break;
                    case spv::OpVectorShuffle:
                        if (inst.size() >= 5u) {
                            nextMask = maskOf(inst[3]) | maskOf(inst[4]);
                            nextInternal = nextMask == 0ull && (intern.contains(inst[3]) || intern.contains(inst[4]));
                        }
                        break;
                    case spv::OpPhi:
                        for (std::size_t k = 3u; k + 1u < inst.size(); k += 2u) {
                            nextMask |= maskOf(inst[k]);
                            if (intern.contains(inst[k])) nextInternal = true;
                        }
                        if (nextMask != 0ull) nextInternal = false;
                        break;
                    case spv::OpCopyObject:
                    case spv::OpBitcast:
                    case spv::OpConvertUToPtr:
                        if (intern.contains(inst[3]) || (opcode == spv::OpConvertUToPtr && zeroIds.contains(inst[3]))) {
                            nextInternal = true;
                        } else {
                            nextMask = maskOf(inst[3]);
                        }
                        break;
                    case spv::OpAccessChain:
                    case spv::OpInBoundsAccessChain:
                    case spv::OpPtrAccessChain:
                        if (intern.contains(inst[3])) {
                            nextInternal = true;
                        } else {
                            nextMask = maskOf(inst[3]);
                        }
                        break;
                    case spv::OpFunctionCall:
                        if (useHelpers && inst.size() >= 4u) {
                            if (const auto hit = helpers.find(inst[3]); hit != helpers.end()) {
                                if (hit->second.returnParamMask != 0ull) {
                                    for (std::size_t k = 4u; k < inst.size() && k - 4u < 64u; ++k) {
                                        if ((hit->second.returnParamMask & (std::uint64_t{1} << (k - 4u))) != 0ull) nextMask |= maskOf(inst[k]);
                                    }
                                }
                                if (useKnownLoads) nextMask |= hit->second.returnKnownMask;
                            }
                        }
                        break;
                    default:
                        continue;
                }
                if (nextMask != 0ull) {
                    auto& cur = maskMap[res];
                    if ((cur | nextMask) != cur) {
                        cur |= nextMask;
                        changed = true;
                    }
                }
                if (nextInternal && intern.insert(res).second) changed = true;
            }
            if (!changed) break;
        }
    };
    static const bool interprocWriteOnly = [] {
        const char* value = std::getenv("APS5_RECODE_INTERPROC_WRITE_ONLY");
        return value == nullptr || *value == '\0' || std::strcmp(value, "0") != 0;
    }();
    for (int round = 0; interprocWriteOnly && round < 8; ++round) {
        bool helperChanged = false;
        for (const auto& fn : functions) {
            if (entryFuncs.contains(fn.id)) continue;
            if (internalFuncs.contains(fn.id)) {
                helpers[fn.id] = {};
                continue;
            }
            if (lookupFuncs.contains(fn.id) && !fn.params.empty()) {
                bool touchesPhys = false;
                for (const auto inst : fn.insts) {
                    if (inst.empty()) continue;
                    const auto op = inst[0] & 0xffffu;
                    if ((op == spv::OpLoad || op == spv::OpAtomicLoad || op == spv::OpCooperativeMatrixLoadKHR) && inst.size() > 3u && physPtrs.contains(inst[3])) touchesPhys = true;
                    else if ((op == spv::OpStore || op == spv::OpAtomicStore || op == spv::OpCooperativeMatrixStoreKHR) && inst.size() > 1u && physPtrs.contains(inst[1])) touchesPhys = true;
                    else if ((op == spv::OpCopyMemory || op == spv::OpCopyMemorySized) && inst.size() > 2u && (physPtrs.contains(inst[1]) || physPtrs.contains(inst[2]))) touchesPhys = true;
                    else if (op == spv::OpExtInst) {
                        for (std::size_t k = 5u; k < inst.size(); ++k) {
                            if (physPtrs.contains(inst[k])) touchesPhys = true;
                        }
                    }
                    if (touchesPhys) break;
                }
                if (!touchesPhys) {
                    const HelperSummary lookupSum{0ull, 0ull, 1ull, 0ull, 0ull, 0ull, false, false};
                    const auto prevIt = helpers.find(fn.id);
                    if (prevIt == helpers.end() || prevIt->second.returnParamMask != 1ull || prevIt->second.readParamMask != 0ull || prevIt->second.storeParamMask != 0ull || prevIt->second.readKnownMask != 0ull || prevIt->second.storeKnownMask != 0ull || prevIt->second.returnKnownMask != 0ull || prevIt->second.unattributedRead || prevIt->second.unattributedStore) {
                        helpers[fn.id] = lookupSum;
                        helperChanged = true;
                    }
                    continue;
                }
            }
            std::unordered_map<std::uint32_t, std::uint64_t> pMask;
            for (std::size_t p = 0; p < fn.params.size() && p < 64u; ++p) {
                if (u64Types.contains(fn.params[p].first) || physPtrTypes.contains(fn.params[p].first)) {
                    pMask[fn.params[p].second] = std::uint64_t{1} << p;
                }
            }
            auto localIntern = internalIds;
            propagateMask(fn.insts, pMask, localIntern, false, round > 0);
            std::unordered_map<std::uint32_t, std::uint64_t> kMask;
            if (!knownDwordLoad.empty() || !guestLoLoadMask.empty() || !guestHiLoadMask.empty() || round > 0) {
                propagateMask(fn.insts, kMask, localIntern, true, round > 0);
            }
            const auto formattedIt = knownFormattedAnchorParam.find(fn.id);
            const bool isKnownFormatted = formattedIt != knownFormattedAnchorParam.end();
            const std::uint64_t formattedAnchorBit = isKnownFormatted && formattedIt->second < fn.params.size() && formattedIt->second < 64u ? (std::uint64_t{1} << formattedIt->second) : 0ull;
            const std::uint32_t formattedAnchorId = formattedAnchorBit != 0ull ? fn.params[formattedIt->second].second : 0u;
            const auto helperAnchorOriginMask = buildKnownAnchorMask(fn.insts);
            struct AnchorMask {
                std::uint64_t param = 0;
                std::uint64_t known = 0;
            };
            std::unordered_map<std::uint32_t, AnchorMask> helperAnchorNeZero;
            std::unordered_map<std::uint32_t, AnchorMask> helperAnchorEqZero;
            if (formattedAnchorId != 0u || !helperAnchorOriginMask.empty()) {
                for (const auto inst : fn.insts) {
                    if (inst.size() < 4u) continue;
                    const auto opcode = inst[0] & 0xffffu;
                    if ((opcode == spv::OpINotEqual || opcode == spv::OpIEqual) && inst.size() >= 5u) {
                        const auto p3 = (formattedAnchorId != 0u && inst[3] == formattedAnchorId) ? formattedAnchorBit : 0ull;
                        const auto p4 = (formattedAnchorId != 0u && inst[4] == formattedAnchorId) ? formattedAnchorBit : 0ull;
                        const auto k3 = helperAnchorOriginMask.contains(inst[3]) ? helperAnchorOriginMask.at(inst[3]) : 0ull;
                        const auto k4 = helperAnchorOriginMask.contains(inst[4]) ? helperAnchorOriginMask.at(inst[4]) : 0ull;
                        AnchorMask anchorMask{};
                        if ((p3 != 0ull || k3 != 0ull) && zeroIds.contains(inst[4])) anchorMask = {p3, k3};
                        else if ((p4 != 0ull || k4 != 0ull) && zeroIds.contains(inst[3])) anchorMask = {p4, k4};
                        if (anchorMask.param != 0ull || anchorMask.known != 0ull) {
                            if (opcode == spv::OpINotEqual) helperAnchorNeZero[inst[2]] = anchorMask;
                            else helperAnchorEqZero[inst[2]] = anchorMask;
                        }
                    } else if (opcode == spv::OpLogicalNot) {
                        if (const auto it = helperAnchorNeZero.find(inst[3]); it != helperAnchorNeZero.end()) helperAnchorEqZero[inst[2]] = it->second;
                        else if (const auto it2 = helperAnchorEqZero.find(inst[3]); it2 != helperAnchorEqZero.end()) helperAnchorNeZero[inst[2]] = it2->second;
                    }
                }
            }
            std::vector<std::pair<std::uint32_t, AnchorMask>> helperFallbackStack;
            std::unordered_map<std::uint32_t, std::pair<std::uint32_t, AnchorMask>> helperPendingFallback;
            std::uint32_t helperLastMerge = 0u;
            AnchorMask helperFallbackMask{};
            const auto refreshHelperFallback = [&] {
                helperFallbackMask = {};
                for (const auto& [mergeId, mask] : helperFallbackStack) {
                    helperFallbackMask.param |= mask.param;
                    helperFallbackMask.known |= mask.known;
                }
            };
            HelperSummary sum;
            const auto noteHelperRead = [&](std::uint32_t ptr) {
                if (ptr == 0u || !physPtrs.contains(ptr) || localIntern.contains(ptr)) return;
                const auto pIt = pMask.find(ptr);
                const auto pM = pIt != pMask.end() ? pIt->second : 0ull;
                const auto kIt = kMask.find(ptr);
                const auto kM = kIt != kMask.end() ? kIt->second : 0ull;
                if (isKnownFormatted && helperFallbackMask.param != 0ull && (pM & helperFallbackMask.param) == 0ull && kM == 0ull) {
                    sum.readParamMask |= helperFallbackMask.param;
                    sum.readKnownMask |= helperFallbackMask.known;
                } else if (pM != 0ull || kM != 0ull) {
                    sum.readParamMask |= pM;
                    sum.readKnownMask |= kM;
                } else if (helperFallbackMask.param != 0ull || helperFallbackMask.known != 0ull) {
                    sum.readParamMask |= helperFallbackMask.param;
                    sum.readKnownMask |= helperFallbackMask.known;
                } else {
                    sum.unattributedRead = true;
                }
            };
            const auto noteHelperStore = [&](std::uint32_t ptr) {
                if (ptr == 0u || !physPtrs.contains(ptr) || localIntern.contains(ptr)) return;
                const auto pIt = pMask.find(ptr);
                const auto pM = pIt != pMask.end() ? pIt->second : 0ull;
                const auto kIt = kMask.find(ptr);
                const auto kM = kIt != kMask.end() ? kIt->second : 0ull;
                if (isKnownFormatted && helperFallbackMask.param != 0ull && (pM & helperFallbackMask.param) == 0ull && kM == 0ull) {
                    sum.storeParamMask |= helperFallbackMask.param;
                    sum.storeKnownMask |= helperFallbackMask.known;
                } else if (pM != 0ull || kM != 0ull) {
                    sum.storeParamMask |= pM;
                    sum.storeKnownMask |= kM;
                } else if (helperFallbackMask.param != 0ull || helperFallbackMask.known != 0ull) {
                    sum.storeParamMask |= helperFallbackMask.param;
                    sum.storeKnownMask |= helperFallbackMask.known;
                } else {
                    sum.unattributedStore = true;
                }
            };
            for (const auto inst : fn.insts) {
                if (inst.empty()) continue;
                const auto opcode = inst[0] & 0xffffu;
                switch (static_cast<spv::Op>(opcode)) {
                    case spv::OpLabel:
                        if (!helperAnchorNeZero.empty() || !helperAnchorEqZero.empty()) {
                            if (inst.size() > 1u) {
                                const auto lbl = inst[1];
                                std::erase_if(helperFallbackStack, [lbl](const auto& entry) { return entry.first == lbl; });
                                if (const auto hit = helperPendingFallback.find(lbl); hit != helperPendingFallback.end()) {
                                    helperFallbackStack.push_back(hit->second);
                                    helperPendingFallback.erase(hit);
                                }
                                refreshHelperFallback();
                            }
                            helperLastMerge = 0u;
                        }
                        break;
                    case spv::OpSelectionMerge:
                        if ((!helperAnchorNeZero.empty() || !helperAnchorEqZero.empty()) && inst.size() > 1u) helperLastMerge = inst[1];
                        break;
                    case spv::OpBranchConditional:
                        if (helperLastMerge != 0u && inst.size() >= 4u) {
                            if (const auto it = helperAnchorNeZero.find(inst[1]); it != helperAnchorNeZero.end()) {
                                if (inst[3] != helperLastMerge) helperPendingFallback[inst[3]] = {helperLastMerge, it->second};
                            } else if (const auto it2 = helperAnchorEqZero.find(inst[1]); it2 != helperAnchorEqZero.end()) {
                                if (inst[2] != helperLastMerge) helperPendingFallback[inst[2]] = {helperLastMerge, it2->second};
                            }
                        }
                        helperLastMerge = 0u;
                        break;
                    case spv::OpLoad:
                    case spv::OpAtomicLoad:
                        if (inst.size() > 3u) noteHelperRead(inst[3]);
                        break;
                    case spv::OpStore:
                    case spv::OpAtomicStore:
                    case spv::OpAtomicFlagClear:
                        if (inst.size() > 1u) noteHelperStore(inst[1]);
                        break;
                    case spv::OpCopyMemory:
                    case spv::OpCopyMemorySized:
                        if (inst.size() > 2u) {
                            noteHelperStore(inst[1]);
                            noteHelperRead(inst[2]);
                        }
                        break;
                    case spv::OpAtomicExchange:
                    case spv::OpAtomicCompareExchange:
                    case spv::OpAtomicCompareExchangeWeak:
                    case spv::OpAtomicIIncrement:
                    case spv::OpAtomicIDecrement:
                    case spv::OpAtomicIAdd:
                    case spv::OpAtomicISub:
                    case spv::OpAtomicSMin:
                    case spv::OpAtomicUMin:
                    case spv::OpAtomicSMax:
                    case spv::OpAtomicUMax:
                    case spv::OpAtomicAnd:
                    case spv::OpAtomicOr:
                    case spv::OpAtomicXor:
                    case spv::OpAtomicFlagTestAndSet:
                    case spv::OpAtomicFMinEXT:
                    case spv::OpAtomicFMaxEXT:
                    case spv::OpAtomicFAddEXT:
                        if (inst.size() > 3u) {
                            noteHelperRead(inst[3]);
                            noteHelperStore(inst[3]);
                        }
                        break;
                    case spv::OpCooperativeMatrixLoadKHR:
                        if (inst.size() > 3u) noteHelperRead(inst[3]);
                        break;
                    case spv::OpCooperativeMatrixStoreKHR:
                        if (inst.size() > 1u) noteHelperStore(inst[1]);
                        break;
                    case spv::OpExtInst:
                        for (std::size_t k = 5u; k < inst.size(); ++k) {
                            noteHelperRead(inst[k]);
                            noteHelperStore(inst[k]);
                        }
                        break;
                    case spv::OpReturnValue:
                        if (inst.size() > 1u) {
                            if (const auto it = pMask.find(inst[1]); it != pMask.end()) sum.returnParamMask |= it->second;
                            if (const auto it = kMask.find(inst[1]); it != kMask.end()) sum.returnKnownMask |= it->second;
                        }
                        break;
                    case spv::OpFunctionCall:
                        if (inst.size() >= 4u) {
                            const auto hit = helpers.find(inst[3]);
                            const bool hasFallback = helperFallbackMask.param != 0ull || helperFallbackMask.known != 0ull;
                            if (hit == helpers.end()) {
                                if (round > 0) {
                                    if (hasFallback) {
                                        sum.readParamMask |= helperFallbackMask.param;
                                        sum.readKnownMask |= helperFallbackMask.known;
                                        sum.storeParamMask |= helperFallbackMask.param;
                                        sum.storeKnownMask |= helperFallbackMask.known;
                                    } else {
                                        sum.unattributedRead = true;
                                        sum.unattributedStore = true;
                                    }
                                }
                            } else {
                                sum.readKnownMask |= hit->second.readKnownMask;
                                sum.storeKnownMask |= hit->second.storeKnownMask;
                                if (hit->second.unattributedRead) {
                                    if (hasFallback) {
                                        sum.readParamMask |= helperFallbackMask.param;
                                        sum.readKnownMask |= helperFallbackMask.known;
                                    } else {
                                        sum.unattributedRead = true;
                                    }
                                }
                                if (hit->second.unattributedStore) {
                                    if (hasFallback) {
                                        sum.storeParamMask |= helperFallbackMask.param;
                                        sum.storeKnownMask |= helperFallbackMask.known;
                                    } else {
                                        sum.unattributedStore = true;
                                    }
                                }
                                for (std::size_t k = 4u; k < inst.size() && k - 4u < 64u; ++k) {
                                    const auto bit = std::uint64_t{1} << (k - 4u);
                                    const auto pIt = pMask.find(inst[k]);
                                    const auto argP = pIt != pMask.end() ? pIt->second : 0ull;
                                    const auto kIt = kMask.find(inst[k]);
                                    const auto argK = kIt != kMask.end() ? kIt->second : 0ull;
                                    if ((hit->second.readParamMask & bit) != 0ull) {
                                        if (isKnownFormatted && helperFallbackMask.param != 0ull && (argP & helperFallbackMask.param) == 0ull && argK == 0ull) {
                                            sum.readParamMask |= helperFallbackMask.param;
                                            sum.readKnownMask |= helperFallbackMask.known;
                                        } else if (argP != 0ull || argK != 0ull) {
                                            sum.readParamMask |= argP;
                                            sum.readKnownMask |= argK;
                                        } else if (!localIntern.contains(inst[k])) {
                                            if (hasFallback) {
                                                sum.readParamMask |= helperFallbackMask.param;
                                                sum.readKnownMask |= helperFallbackMask.known;
                                            } else {
                                                sum.unattributedRead = true;
                                            }
                                        }
                                    }
                                    if ((hit->second.storeParamMask & bit) != 0ull) {
                                        if (isKnownFormatted && helperFallbackMask.param != 0ull && (argP & helperFallbackMask.param) == 0ull && argK == 0ull) {
                                            sum.storeParamMask |= helperFallbackMask.param;
                                            sum.storeKnownMask |= helperFallbackMask.known;
                                        } else if (argP != 0ull || argK != 0ull) {
                                            sum.storeParamMask |= argP;
                                            sum.storeKnownMask |= argK;
                                        } else if (!localIntern.contains(inst[k])) {
                                            if (hasFallback) {
                                                sum.storeParamMask |= helperFallbackMask.param;
                                                sum.storeKnownMask |= helperFallbackMask.known;
                                            } else {
                                                sum.unattributedStore = true;
                                            }
                                        }
                                    }
                                }
                            }
                        }
                        break;
                    default:
                        break;
                }
            }
            const auto prevIt = helpers.find(fn.id);
            if (prevIt == helpers.end() || prevIt->second.readParamMask != sum.readParamMask || prevIt->second.storeParamMask != sum.storeParamMask || prevIt->second.returnParamMask != sum.returnParamMask || prevIt->second.readKnownMask != sum.readKnownMask || prevIt->second.storeKnownMask != sum.storeKnownMask || prevIt->second.returnKnownMask != sum.returnKnownMask || prevIt->second.unattributedRead != sum.unattributedRead || prevIt->second.unattributedStore != sum.unattributedStore) {
                helpers[fn.id] = sum;
                helperChanged = true;
            }
        }
        if (round > 0 && !helperChanged) break;
    }
    std::uint64_t readMask = 0ull;
    std::uint64_t storedMask = 0ull;
    bool unattributedRead = false;
    bool unattributedStore = false;
    bool bindlessDescriptorRead = false;
    std::uint64_t activeFallbackMask = 0ull;
    const auto noteRead = [&](std::uint32_t ptr) {
        if (ptr == 0u || !physPtrs.contains(ptr) || internalIds.contains(ptr)) return;
        const auto it = originMask.find(ptr);
        const auto mask = it != originMask.end() ? it->second : 0ull;
        if (mask != 0ull) readMask |= mask;
        else if (activeFallbackMask != 0ull) readMask |= activeFallbackMask;
        else unattributedRead = true;
    };
    const auto noteStore = [&](std::uint32_t ptr) {
        if (ptr == 0u || !physPtrs.contains(ptr) || internalIds.contains(ptr)) return;
        const auto it = originMask.find(ptr);
        const auto mask = it != originMask.end() ? it->second : 0ull;
        if (mask != 0ull) storedMask |= mask;
        else if (activeFallbackMask != 0ull) storedMask |= activeFallbackMask;
        else unattributedStore = true;
    };
    for (const auto& fn : functions) {
        if (!entryFuncs.contains(fn.id)) continue;
        propagateMask(fn.insts, originMask, internalIds, true, interprocWriteOnly);
        const auto knownAnchorOriginMask = buildKnownAnchorMask(fn.insts);
        std::unordered_map<std::uint32_t, std::uint64_t> anchorNeZero;
        std::unordered_map<std::uint32_t, std::uint64_t> anchorEqZero;
        if (!knownAnchorOriginMask.empty()) {
            for (const auto inst : fn.insts) {
                if (inst.size() < 4u) continue;
                const auto opcode = inst[0] & 0xffffu;
                if ((opcode == spv::OpINotEqual || opcode == spv::OpIEqual) && inst.size() >= 5u) {
                    const auto m3 = knownAnchorOriginMask.contains(inst[3]) ? knownAnchorOriginMask.at(inst[3]) : 0ull;
                    const auto m4 = knownAnchorOriginMask.contains(inst[4]) ? knownAnchorOriginMask.at(inst[4]) : 0ull;
                    std::uint64_t anchorMask = 0ull;
                    if (m3 != 0ull && zeroIds.contains(inst[4])) anchorMask = m3;
                    else if (m4 != 0ull && zeroIds.contains(inst[3])) anchorMask = m4;
                    if (anchorMask != 0ull) {
                        if (opcode == spv::OpINotEqual) anchorNeZero[inst[2]] = anchorMask;
                        else anchorEqZero[inst[2]] = anchorMask;
                    }
                } else if (opcode == spv::OpLogicalNot) {
                    if (const auto it = anchorNeZero.find(inst[3]); it != anchorNeZero.end()) anchorEqZero[inst[2]] = it->second;
                    else if (const auto it2 = anchorEqZero.find(inst[3]); it2 != anchorEqZero.end()) anchorNeZero[inst[2]] = it2->second;
                }
            }
        }
        std::vector<std::pair<std::uint32_t, std::uint64_t>> fallbackStack;
        std::unordered_map<std::uint32_t, std::pair<std::uint32_t, std::uint64_t>> pendingFallback;
        std::uint32_t lastMerge = 0u;
        const auto refreshFallback = [&] {
            activeFallbackMask = 0ull;
            for (const auto& [mergeId, mask] : fallbackStack) activeFallbackMask |= mask;
        };
        for (const auto inst : fn.insts) {
            if (inst.empty()) continue;
            const auto opcode = inst[0] & 0xffffu;
            switch (static_cast<spv::Op>(opcode)) {
                case spv::OpLabel:
                    if (inst.size() > 1u) {
                        const auto lbl = inst[1];
                        std::erase_if(fallbackStack, [lbl](const auto& entry) { return entry.first == lbl; });
                        if (const auto hit = pendingFallback.find(lbl); hit != pendingFallback.end()) {
                            fallbackStack.push_back(hit->second);
                            pendingFallback.erase(hit);
                        }
                        refreshFallback();
                    }
                    lastMerge = 0u;
                    break;
                case spv::OpSelectionMerge:
                    if (inst.size() > 1u) lastMerge = inst[1];
                    break;
                case spv::OpBranchConditional:
                    if (lastMerge != 0u && inst.size() >= 4u) {
                        if (const auto it = anchorNeZero.find(inst[1]); it != anchorNeZero.end()) {
                            if (inst[3] != lastMerge) pendingFallback[inst[3]] = {lastMerge, it->second};
                        } else if (const auto it2 = anchorEqZero.find(inst[1]); it2 != anchorEqZero.end()) {
                            if (inst[2] != lastMerge) pendingFallback[inst[2]] = {lastMerge, it2->second};
                        }
                    }
                    lastMerge = 0u;
                    break;
                case spv::OpLoad:
                case spv::OpAtomicLoad:
                    if (inst.size() > 3u) noteRead(inst[3]);
                    break;
                case spv::OpStore:
                case spv::OpAtomicStore:
                case spv::OpAtomicFlagClear:
                    if (inst.size() > 1u) noteStore(inst[1]);
                    break;
                case spv::OpCopyMemory:
                case spv::OpCopyMemorySized:
                    if (inst.size() > 2u) {
                        noteStore(inst[1]);
                        noteRead(inst[2]);
                    }
                    break;
                case spv::OpAtomicExchange:
                case spv::OpAtomicCompareExchange:
                case spv::OpAtomicCompareExchangeWeak:
                case spv::OpAtomicIIncrement:
                case spv::OpAtomicIDecrement:
                case spv::OpAtomicIAdd:
                case spv::OpAtomicISub:
                case spv::OpAtomicSMin:
                case spv::OpAtomicUMin:
                case spv::OpAtomicSMax:
                case spv::OpAtomicUMax:
                case spv::OpAtomicAnd:
                case spv::OpAtomicOr:
                case spv::OpAtomicXor:
                case spv::OpAtomicFlagTestAndSet:
                case spv::OpAtomicFMinEXT:
                case spv::OpAtomicFMaxEXT:
                case spv::OpAtomicFAddEXT:
                    if (inst.size() > 3u) {
                        noteRead(inst[3]);
                        noteStore(inst[3]);
                    }
                    break;
                case spv::OpCooperativeMatrixLoadKHR:
                    if (inst.size() > 3u) noteRead(inst[3]);
                    break;
                case spv::OpCooperativeMatrixStoreKHR:
                    if (inst.size() > 1u) noteStore(inst[1]);
                    break;
                case spv::OpExtInst:
                    for (std::size_t k = 5u; k < inst.size(); ++k) {
                        noteRead(inst[k]);
                        noteStore(inst[k]);
                    }
                    break;
                case spv::OpFunctionCall:
                    if (!interprocWriteOnly) {
                        unattributedRead = true;
                        unattributedStore = true;
                    } else if (inst.size() >= 4u) {
                        const auto hit = helpers.find(inst[3]);
                        if (hit == helpers.end()) {
                            if (activeFallbackMask != 0ull) {
                                readMask |= activeFallbackMask;
                                storedMask |= activeFallbackMask;
                            } else {
                                unattributedRead = true;
                                unattributedStore = true;
                            }
                        } else {
                            readMask |= hit->second.readKnownMask;
                            storedMask |= hit->second.storeKnownMask;
                            if (hit->second.unattributedRead) {
                                if (activeFallbackMask != 0ull) readMask |= activeFallbackMask;
                                else unattributedRead = true;
                            }
                            if (hit->second.unattributedStore) {
                                if (activeFallbackMask != 0ull) storedMask |= activeFallbackMask;
                                else unattributedStore = true;
                            }
                            const bool isBindlessReadOnly = bindlessLookupFuncs.contains(inst[3]) && hit->second.storeParamMask == 0ull && hit->second.storeKnownMask == 0ull && !hit->second.unattributedStore && !hit->second.unattributedRead;
                            for (std::size_t k = 4u; k < inst.size() && k - 4u < 64u; ++k) {
                                const auto bit = std::uint64_t{1} << (k - 4u);
                                const auto it = originMask.find(inst[k]);
                                const auto argM = it != originMask.end() ? it->second : 0ull;
                                if ((hit->second.readParamMask & bit) != 0ull) {
                                    if (argM == 0ull && !internalIds.contains(inst[k])) {
                                        if (activeFallbackMask != 0ull) readMask |= activeFallbackMask;
                                        else if (isBindlessReadOnly) bindlessDescriptorRead = true;
                                        else unattributedRead = true;
                                    } else {
                                        readMask |= argM;
                                    }
                                }
                                if ((hit->second.storeParamMask & bit) != 0ull) {
                                    if (argM == 0ull && !internalIds.contains(inst[k])) {
                                        if (activeFallbackMask != 0ull) storedMask |= activeFallbackMask;
                                        else unattributedStore = true;
                                    } else {
                                        storedMask |= argM;
                                    }
                                }
                            }
                        }
                    }
                    break;
                default:
                    break;
            }
        }
        activeFallbackMask = 0ull;
    }
    const std::uint64_t allMask = count == 64u ? ~0ull : ((std::uint64_t{1} << count) - 1ull);
    const bool hasAnyStore = storedMask != 0ull || unattributedStore;
    const std::uint64_t writeOnlyMask = (unattributedRead || bindlessDescriptorRead || !hasAnyStore) ? 0ull : ((~readMask) & allMask);
    return {writeOnlyMask, unattributedRead, unattributedStore, readMask, storedMask, true, bindlessDescriptorRead};
}

bool ShaderStoresThroughAddresses(const ShaderRecompiler::SharedSpirv& spirv) {
    return storesThroughAddressesCached(spirv);
}

bool SpirvStoresThroughAddresses(std::span<const std::uint32_t> words) {
    if (words.size() < 5 || words[0] != spv::MagicNumber) return true;
    std::unordered_set<std::uint32_t> pointerTypes;
    const bool readable = forEachInstruction(words, [&](std::uint32_t opcode, std::span<const std::uint32_t> instruction) {
        if ((opcode == spv::OpTypePointer || opcode == spv::OpTypeUntypedPointerKHR) && instruction.size() > 2 && instruction[2] == spv::StorageClassPhysicalStorageBuffer) pointerTypes.insert(instruction[1]);
    });
    if (!readable) return true;
    if (pointerTypes.empty()) return false;
    std::unordered_set<std::uint32_t> pointers;
    forEachInstruction(words, [&](std::uint32_t opcode, std::span<const std::uint32_t> instruction) {
        if (instruction.size() > 2 && !definesNoPointerValue(opcode) && pointerTypes.contains(instruction[1])) pointers.insert(instruction[2]);
    });
    const auto heapHeader = heapHeaderPointers(words);
    bool stores = false;
    forEachInstruction(words, [&](std::uint32_t opcode, std::span<const std::uint32_t> instruction) {
        const auto pointer = pointerOperandStored(opcode, instruction);
        const bool extendedWithPointer = opcode == spv::OpExtInst && std::any_of(instruction.begin() + static_cast<std::ptrdiff_t>(std::min<std::size_t>(5u, instruction.size())), instruction.end(), [&](std::uint32_t operand) { return pointers.contains(operand); });
        stores = stores || extendedWithPointer || (pointer != 0 && pointers.contains(pointer) && !heapHeader.contains(pointer));
    });
    return stores;
}

bool SpirvFaultReportOnly(std::span<const std::uint32_t> words, std::uint32_t set, std::uint32_t binding) {
    constexpr std::uint32_t reportWords = sizeof(ShaderRecompiler::BdaAbi::Fault) / sizeof(std::uint32_t);
    if (words.size() < 5 || words[0] != spv::MagicNumber) return false;
    std::unordered_map<std::uint32_t, std::uint32_t> sets;
    std::unordered_map<std::uint32_t, std::uint32_t> bindings;
    std::unordered_map<std::uint32_t, std::uint32_t> constants;
    std::unordered_map<std::uint32_t, std::pair<std::uint32_t, std::uint32_t>> selects;
    const bool readable = forEachInstruction(words, [&](std::uint32_t opcode, std::span<const std::uint32_t> instruction) {
        if (opcode == spv::OpDecorate && instruction.size() == 4 && instruction[2] == spv::DecorationDescriptorSet) sets[instruction[1]] = instruction[3];
        if (opcode == spv::OpDecorate && instruction.size() == 4 && instruction[2] == spv::DecorationBinding) bindings[instruction[1]] = instruction[3];
        if (opcode == spv::OpConstant && instruction.size() == 4) constants[instruction[2]] = instruction[3];
        if (opcode == spv::OpSelect && instruction.size() == 6) selects[instruction[2]] = {instruction[4], instruction[5]};
    });
    if (!readable) return false;
    std::unordered_set<std::uint32_t> buffers;
    for (const auto& [id, number] : bindings) {
        if (const auto found = sets.find(id); number == binding && found != sets.end() && found->second == set) buffers.insert(id);
    }
    const auto constantBelow = [&](std::uint32_t id, std::uint32_t limit) {
        const auto below = [&](std::uint32_t value) {
            const auto found = constants.find(value);
            return found != constants.end() && found->second < limit;
        };
        const auto selected = selects.find(id);
        return below(id) || (selected != selects.end() && below(selected->second.first) && below(selected->second.second));
    };
    const auto chainsBuffer = [&](std::uint32_t opcode, std::span<const std::uint32_t> instruction) {
        return (opcode == spv::OpAccessChain || opcode == spv::OpInBoundsAccessChain) && instruction.size() > 3 && buffers.contains(instruction[3]);
    };
    bool reportOnly = !buffers.empty();
    std::unordered_set<std::uint32_t> reportPointers;
    forEachInstruction(words, [&](std::uint32_t opcode, std::span<const std::uint32_t> instruction) {
        if (!chainsBuffer(opcode, instruction)) return;
        reportOnly = reportOnly && instruction.size() == 6 && constantBelow(instruction[4], 1) && constantBelow(instruction[5], reportWords);
        reportPointers.insert(instruction[2]);
    });
    forEachInstruction(words, [&](std::uint32_t opcode, std::span<const std::uint32_t> instruction) {
        if (!reportOnly || referencesNoValue(opcode) || chainsBuffer(opcode, instruction) || (opcode == spv::OpVariable && instruction.size() > 2 && buffers.contains(instruction[2]))) return;
        const auto accessed = opcode == spv::OpLoad || opcode == spv::OpAtomicLoad ? (instruction.size() > 3 ? instruction[3] : 0u) : pointerOperandStored(opcode, instruction);
        const auto references = std::count_if(instruction.begin() + 1, instruction.end(), [&](std::uint32_t word) { return buffers.contains(word) || reportPointers.contains(word); });
        reportOnly = references == (reportPointers.contains(accessed) ? 1 : 0);
    });
    return reportOnly;
}

void ShaderResources::prepareAddressBindings(std::span<const CompiledShader> shaders, std::span<const GuestMemorySnapshot> snapshots) {
    static const bool loopGuarded = std::getenv("APS5_LOOP_GUARD") != nullptr;
    for (const auto& shader : shaders) {
        Require(shader.program != nullptr, "missing compiled shader");
        std::uint32_t tables = 0;
        std::uint32_t faults = 0;
        for (const auto& binding : shader.program->bindings) {
            if (binding.role != ShaderRecompiler::DescriptorRole::BdaPagetable && binding.role != ShaderRecompiler::DescriptorRole::FaultBuffer) continue;
            Require(binding.kind == ShaderRecompiler::DescriptorKind::StorageBuffer && binding.count == 1 && binding.guestDescriptor.empty() && !binding.readOnly, "invalid BDA descriptor contract");
            if (binding.role == ShaderRecompiler::DescriptorRole::BdaPagetable) {
                ++tables;
            } else {
                ++faults;
                faultReportOnly = faultReportOnly && faultReportOnlyCached(shader.program->spirv, binding.descriptorSet, binding.binding);
            }
        }
        const bool faultOnly = tables == 0 && faults == 1 && ShaderRecompiler::BdaAbi::Known(shader.program->bdaAbiVersion);
        Require((tables == faults || faultOnly) && tables <= 1 && faults <= 1, "invalid BDA table and fault descriptors");
        Require((faults == 0 ? shader.program->bdaAbiVersion == 0u : ShaderRecompiler::BdaAbi::Known(shader.program->bdaAbiVersion)), "incompatible BDA ABI version");
        // Rect-list validation needs a fault buffer, but never accesses guest addresses.
        usesBda = usesBda || tables != 0;
        if (tables != 0 && storesThroughAddressesCached(shader.program->spirv)) bdaReadOnly = false;
        usesFaultBuffer = usesFaultBuffer || faults != 0;
        const bool tableFaultsOnly = std::any_of(shader.program->bindings.begin(), shader.program->bindings.end(), [](const ShaderRecompiler::DescriptorBinding& binding) { return binding.role == ShaderRecompiler::DescriptorRole::ImageTableMap; });
        faultChecks = faultChecks || tables != 0 || (faults != 0 && (!tableFaultsOnly || shader.program->imageTableFaults != 0 || shader.program->poisonedSrtReads != 0 || shader.program->windowLaneGuards != 0 || shader.program->descriptorFaults != 0 || shader.program->splitStateLanes != 0 || loopGuarded));
    }
    if (usesBda) {
        Require(context.bufferDeviceAddress, "buffer device address is not enabled");
        static const bool profile = std::getenv("APS5_PROFILE_DRAW") != nullptr;
        guestMemory.AcquireRegistered();
        if (!bdaReadOnly) guestMemory.AllowAddressStores();
        static const bool noShadowOverlay = std::getenv("APS5_NO_BDA_SHADOW_OVERLAY") != nullptr;
        if (!noShadowOverlay && context.bufferDeviceAddress) guestMemory.AllowShadowOverlay();
        const auto snapshotsStart = profile ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
        for (const auto& snapshot : snapshots) guestMemory.AddSnapshot(snapshot);
        if (profile) GuestBufferMemory::CountAddressBuild(std::chrono::duration<double, std::micro>(std::chrono::steady_clock::now() - snapshotsStart).count());
    }
}

VkDescriptorBufferInfo ShaderResources::descriptor(Allocation& allocation) {
    if (allocation.guest) return wholeDwordRange(guestMemory.Descriptor(allocation.address, allocation.size, allocation.adjustment));
    if (allocation.role == ShaderRecompiler::DescriptorRole::GuestBuffers) {
        if (allocation.oversized && context.nullDescriptors) return {VK_NULL_HANDLE, 0, VK_WHOLE_SIZE};
        const auto placeholder = allocation.oversized ? context.oversizedBuffer : context.emptyBuffer;
        Require(placeholder != VK_NULL_HANDLE, "no placeholder buffer for a null V#");
        return {placeholder, 0, allocation.size};
    }
    if (allocation.role == ShaderRecompiler::DescriptorRole::BdaPagetable || allocation.role == ShaderRecompiler::DescriptorRole::FaultBuffer) {
        Require(bda != nullptr, "BDA descriptors have no memory owner");
        return allocation.role == ShaderRecompiler::DescriptorRole::BdaPagetable ? bda->Table() : bda->Fault();
    }
    Require(allocation.buffer != nullptr, "shader data has no buffer owner");
    return {allocation.buffer->Handle(), 0, allocation.size};
}

VkDescriptorBufferInfo ShaderResources::wholeDwordRange(VkDescriptorBufferInfo info) const {
    if (context.exactRobustLoads && info.range >= 4u) info.range &= ~VkDeviceSize{3};
    return info;
}

}
