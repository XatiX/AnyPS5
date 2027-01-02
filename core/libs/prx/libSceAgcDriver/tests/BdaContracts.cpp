#include "BdaShader.hpp"
#include "BindlessImageAbi.hpp"
#include "PipelineSpecialization.hpp"
#include "RuntimeAbi.hpp"
#include "Recompiler.hpp"
#include "prx/libSceAgcDriver/Graphics/include/ShaderResources.hpp"
#if ANYPS5_UNIFIED
#include "prx/libSceAgcDriver/Unified/include/KnownBuffers.hpp"
#endif
#include "ControlFlow/RequestSerializer.hpp"
#include "SpirvBackend/SpirvBda.hpp"
#include <spirv/unified1/GLSL.std.450.h>
#include <algorithm>
#include <cstring>
#include <functional>
#include <initializer_list>
#include <optional>
#include <string>
#include <string_view>
#include <span>
#include <ranges>
#include <vector>
#include <utility>
#include <array>
#include <initializer_list>
#include <unordered_map>
#include <unordered_set>

namespace {

struct ScanWords {
    std::vector<std::uint32_t> words;
    void Op(spv::Op opcode, std::initializer_list<std::uint32_t> operands) {
        words.push_back((static_cast<std::uint32_t>(operands.size() + 1u) << 16u) | static_cast<std::uint32_t>(opcode));
        words.insert(words.end(), operands.begin(), operands.end());
    }
    void OpString(spv::Op opcode, std::initializer_list<std::uint32_t> operands, const char* text) {
        std::vector<std::uint32_t> packed((std::strlen(text) + 4u) / 4u, 0u);
        std::memcpy(packed.data(), text, std::strlen(text));
        words.push_back((static_cast<std::uint32_t>(operands.size() + packed.size() + 1u) << 16u) | static_cast<std::uint32_t>(opcode));
        words.insert(words.end(), operands.begin(), operands.end());
        words.insert(words.end(), packed.begin(), packed.end());
    }
};

enum ScanId : std::uint32_t {
    IdVoid = 1, IdVoidFunction, IdUint, IdUlong, IdUintPointer, IdAddress, IdOne, IdDeviceScope, IdNoSemantics, IdPointerPointer, IdPointerFunction, IdBool, IdTrue, IdFloat, IdFloatPointer, IdGlsl, IdFunctionUintPointer, IdUntypedPointer, IdFloatOne, IdMain, IdMainLabel, IdPointer, IdHelper, IdHelperParameter, IdHelperLabel, IdBody,
};

bool ScanStores(const std::function<void(ScanWords&)>& main, const std::function<void(ScanWords&)>& after = {}) {
    ScanWords module{{spv::MagicNumber, 0x00010500u, 0u, 200u, 0u}};
    module.Op(spv::OpCapability, {spv::CapabilityShader});
    module.Op(spv::OpCapability, {spv::CapabilityInt64});
    module.Op(spv::OpCapability, {spv::CapabilityPhysicalStorageBufferAddresses});
    module.OpString(spv::OpExtInstImport, {IdGlsl}, "GLSL.std.450");
    module.Op(spv::OpMemoryModel, {spv::AddressingModelPhysicalStorageBuffer64, spv::MemoryModelGLSL450});
    module.OpString(spv::OpEntryPoint, {spv::ExecutionModelGLCompute, IdMain}, "main");
    module.Op(spv::OpTypeVoid, {IdVoid});
    module.Op(spv::OpTypeFunction, {IdVoidFunction, IdVoid});
    module.Op(spv::OpTypeInt, {IdUint, 32u, 0u});
    module.Op(spv::OpTypeInt, {IdUlong, 64u, 0u});
    module.Op(spv::OpTypeFloat, {IdFloat, 32u});
    module.Op(spv::OpTypeBool, {IdBool});
    module.Op(spv::OpTypePointer, {IdUintPointer, spv::StorageClassPhysicalStorageBuffer, IdUint});
    module.Op(spv::OpTypePointer, {IdPointerPointer, spv::StorageClassPhysicalStorageBuffer, IdUintPointer});
    module.Op(spv::OpTypePointer, {IdFloatPointer, spv::StorageClassPhysicalStorageBuffer, IdFloat});
    module.Op(spv::OpTypePointer, {IdPointerFunction, spv::StorageClassFunction, IdUint});
    module.Op(spv::OpTypeUntypedPointerKHR, {IdUntypedPointer, spv::StorageClassPhysicalStorageBuffer});
    module.Op(spv::OpTypeFunction, {IdFunctionUintPointer, IdVoid, IdUintPointer});
    module.Op(spv::OpConstant, {IdUlong, IdAddress, 0x1000u, 0u});
    module.Op(spv::OpConstant, {IdUint, IdOne, 1u});
    module.Op(spv::OpConstant, {IdUint, IdDeviceScope, spv::ScopeDevice});
    module.Op(spv::OpConstant, {IdUint, IdNoSemantics, 0u});
    module.Op(spv::OpConstant, {IdFloat, IdFloatOne, 0x3f800000u});
    module.Op(spv::OpConstantTrue, {IdBool, IdTrue});
    module.Op(spv::OpFunction, {IdVoid, IdMain, spv::FunctionControlMaskNone, IdVoidFunction});
    module.Op(spv::OpLabel, {IdMainLabel});
    module.Op(spv::OpConvertUToPtr, {IdUintPointer, IdPointer, IdAddress});
    main(module);
    module.Op(spv::OpReturn, {});
    module.Op(spv::OpFunctionEnd, {});
    if (after) after(module);
    return AgcDriver::Graphics::SpirvStoresThroughAddresses(module.words);
}

enum FaultScanId : std::uint32_t {
    FaultVoid = 1, FaultVoidFunction, FaultUint, FaultWords, FaultBlock, FaultBlockPointer, FaultWordPointer, FaultHelperFunction, FaultVariable, FaultZero, FaultReportLast, FaultOverflowWord, FaultScope, FaultSemantics, FaultMain, FaultMainLabel, FaultHelper, FaultHelperParameter, FaultHelperLabel, FaultBody,
};

bool ScanFaultReport(const std::function<void(ScanWords&)>& main, const std::function<void(ScanWords&)>& after = {}) {
    ScanWords module{{spv::MagicNumber, 0x00010300u, 0u, 100u, 0u}};
    module.Op(spv::OpCapability, {spv::CapabilityShader});
    module.Op(spv::OpMemoryModel, {spv::AddressingModelLogical, spv::MemoryModelGLSL450});
    module.OpString(spv::OpEntryPoint, {spv::ExecutionModelGLCompute, FaultMain}, "main");
    module.Op(spv::OpDecorate, {FaultVariable, spv::DecorationDescriptorSet, 0u});
    module.Op(spv::OpDecorate, {FaultVariable, spv::DecorationBinding, 5u});
    module.Op(spv::OpTypeVoid, {FaultVoid});
    module.Op(spv::OpTypeFunction, {FaultVoidFunction, FaultVoid});
    module.Op(spv::OpTypeInt, {FaultUint, 32u, 0u});
    module.Op(spv::OpTypeRuntimeArray, {FaultWords, FaultUint});
    module.Op(spv::OpTypeStruct, {FaultBlock, FaultWords});
    module.Op(spv::OpTypePointer, {FaultBlockPointer, spv::StorageClassStorageBuffer, FaultBlock});
    module.Op(spv::OpTypePointer, {FaultWordPointer, spv::StorageClassStorageBuffer, FaultUint});
    module.Op(spv::OpTypeFunction, {FaultHelperFunction, FaultVoid, FaultBlockPointer});
    module.Op(spv::OpConstant, {FaultUint, FaultZero, 0u});
    module.Op(spv::OpConstant, {FaultUint, FaultReportLast, 7u});
    module.Op(spv::OpConstant, {FaultUint, FaultOverflowWord, ShaderRecompiler::BdaAbi::WrittenDirtyWord});
    module.Op(spv::OpConstant, {FaultUint, FaultScope, spv::ScopeDevice});
    module.Op(spv::OpConstant, {FaultUint, FaultSemantics, 0u});
    module.Op(spv::OpVariable, {FaultBlockPointer, FaultVariable, spv::StorageClassStorageBuffer});
    module.Op(spv::OpFunction, {FaultVoid, FaultMain, spv::FunctionControlMaskNone, FaultVoidFunction});
    module.Op(spv::OpLabel, {FaultMainLabel});
    main(module);
    module.Op(spv::OpReturn, {});
    module.Op(spv::OpFunctionEnd, {});
    if (after) after(module);
    return AgcDriver::Graphics::SpirvFaultReportOnly(module.words, 0, 5);
}

void RunFaultReportScanTests() {
    using AgcDriver::Graphics::Require;
    Require(ScanFaultReport([](ScanWords& m) {
        m.Op(spv::OpAccessChain, {FaultWordPointer, FaultBody, FaultVariable, FaultZero, FaultZero});
        m.Op(spv::OpAtomicCompareExchange, {FaultUint, FaultBody + 1u, FaultBody, FaultScope, FaultSemantics, FaultSemantics, FaultReportLast, FaultZero});
        m.Op(spv::OpAccessChain, {FaultWordPointer, FaultBody + 2u, FaultVariable, FaultZero, FaultReportLast});
        m.Op(spv::OpStore, {FaultBody + 2u, FaultZero});
        m.Op(spv::OpAtomicOr, {FaultUint, FaultBody + 3u, FaultBody + 2u, FaultScope, FaultSemantics, FaultReportLast});
        m.Op(spv::OpLoad, {FaultUint, FaultBody + 4u, FaultBody + 2u});
    }), "fault scan: loads, stores and atomics on the report words were taken for writes past the report");
    Require(!ScanFaultReport([](ScanWords& m) {
        m.Op(spv::OpAccessChain, {FaultWordPointer, FaultBody, FaultVariable, FaultZero, FaultOverflowWord});
        m.Op(spv::OpStore, {FaultBody, FaultZero});
    }), "fault scan: a store to the written-page overflow word was missed");
    Require(!ScanFaultReport([](ScanWords& m) {
        m.Op(spv::OpIAdd, {FaultUint, FaultBody, FaultZero, FaultReportLast});
        m.Op(spv::OpAccessChain, {FaultWordPointer, FaultBody + 1u, FaultVariable, FaultZero, FaultBody});
        m.Op(spv::OpStore, {FaultBody + 1u, FaultZero});
    }), "fault scan: a store at a computed word was taken for a report store");
    Require(!ScanFaultReport([](ScanWords& m) {
        m.Op(spv::OpAccessChain, {FaultWordPointer, FaultBody, FaultVariable, FaultZero, FaultZero});
        m.Op(spv::OpCopyObject, {FaultWordPointer, FaultBody + 1u, FaultBody});
        m.Op(spv::OpStore, {FaultBody + 1u, FaultZero});
    }), "fault scan: a copied pointer to a report word was not followed");
    Require(!ScanFaultReport([](ScanWords& m) { m.Op(spv::OpFunctionCall, {FaultVoid, FaultBody, FaultHelper, FaultVariable}); }, [](ScanWords& m) {
        m.Op(spv::OpFunction, {FaultVoid, FaultHelper, spv::FunctionControlMaskNone, FaultHelperFunction});
        m.Op(spv::OpFunctionParameter, {FaultBlockPointer, FaultHelperParameter});
        m.Op(spv::OpLabel, {FaultHelperLabel});
        m.Op(spv::OpAccessChain, {FaultWordPointer, FaultBody + 1u, FaultHelperParameter, FaultZero, FaultOverflowWord});
        m.Op(spv::OpStore, {FaultBody + 1u, FaultZero});
        m.Op(spv::OpReturn, {});
        m.Op(spv::OpFunctionEnd, {});
    }), "fault scan: the fault buffer handed to a function was not followed");
}

void HeapHeaderStore(ScanWords& m, std::uint32_t binding, bool headerHigh) {
    const auto header = IdBody + 1u;
    m.Op(spv::OpDecorate, {header, spv::DecorationDescriptorSet, ShaderRecompiler::BindlessImageAbi::HeapDescriptorSet});
    m.Op(spv::OpDecorate, {header, spv::DecorationBinding, binding});
    m.Op(spv::OpVariable, {IdPointerFunction, header, spv::StorageClassStorageBuffer});
    m.Op(spv::OpAccessChain, {IdPointerFunction, IdBody + 2u, header, IdOne});
    m.Op(spv::OpLoad, {IdUint, IdBody + 3u, IdBody + 2u});
    m.Op(spv::OpAccessChain, {IdPointerFunction, IdBody + 4u, header, IdOne});
    m.Op(spv::OpLoad, {IdUint, IdBody + 5u, IdBody + 4u});
    m.Op(spv::OpUConvert, {IdUlong, IdBody + 6u, IdBody + 3u});
    m.Op(spv::OpUConvert, {IdUlong, IdBody + 7u, IdBody + 5u});
    m.Op(spv::OpShiftLeftLogical, {IdUlong, IdBody + 8u, headerHigh ? IdBody + 7u : IdAddress, IdOne});
    m.Op(spv::OpBitwiseOr, {IdUlong, IdBody + 9u, IdBody + 6u, IdBody + 8u});
    m.Op(spv::OpIAdd, {IdUlong, IdBody + 10u, IdBody + 9u, IdBody + 6u});
    m.Op(spv::OpConvertUToPtr, {IdUintPointer, IdBody + 11u, IdBody + 10u});
    m.Op(spv::OpStore, {IdBody + 11u, IdOne});
}

struct StorePagesShape {
    std::uint32_t low = ShaderRecompiler::BdaAbi::StorePagesWord;
    std::uint32_t high = ShaderRecompiler::BdaAbi::StorePagesWord + 1u;
    std::uint32_t highShift = 32u;
    std::uint32_t highShiftAbove = 0u;
    std::uint32_t highBuffer = IdBody + 1u;
};

void StorePagesStore(ScanWords& m, const StorePagesShape& shape) {
    m.Op(spv::OpVariable, {IdPointerFunction, IdBody + 1u, spv::StorageClassStorageBuffer});
    m.Op(spv::OpVariable, {IdPointerFunction, IdBody + 2u, spv::StorageClassStorageBuffer});
    m.Op(spv::OpConstant, {IdUint, IdBody + 3u, shape.low});
    m.Op(spv::OpConstant, {IdUint, IdBody + 4u, shape.high});
    m.Op(spv::OpConstant, {IdUlong, IdBody + 5u, shape.highShift, shape.highShiftAbove});
    m.Op(spv::OpAccessChain, {IdPointerFunction, IdBody + 6u, IdBody + 1u, IdNoSemantics, IdBody + 3u});
    m.Op(spv::OpLoad, {IdUint, IdBody + 7u, IdBody + 6u});
    m.Op(spv::OpAccessChain, {IdPointerFunction, IdBody + 8u, shape.highBuffer, IdNoSemantics, IdBody + 4u});
    m.Op(spv::OpLoad, {IdUint, IdBody + 9u, IdBody + 8u});
    m.Op(spv::OpUConvert, {IdUlong, IdBody + 10u, IdBody + 7u});
    m.Op(spv::OpUConvert, {IdUlong, IdBody + 11u, IdBody + 9u});
    m.Op(spv::OpShiftLeftLogical, {IdUlong, IdBody + 12u, IdBody + 11u, IdBody + 5u});
    m.Op(spv::OpBitwiseOr, {IdUlong, IdBody + 13u, IdBody + 10u, IdBody + 12u});
    m.Op(spv::OpIAdd, {IdUlong, IdBody + 14u, IdBody + 13u, IdAddress});
    m.Op(spv::OpConvertUToPtr, {IdUintPointer, IdBody + 15u, IdBody + 14u});
    m.Op(spv::OpAtomicOr, {IdUint, IdBody + 16u, IdBody + 15u, IdDeviceScope, IdNoSemantics, IdOne});
}

enum ClampedId : std::uint32_t {
    ClampedLookup = IdBody + 40u, ClampedLookupType, ClampedLookupAddress, ClampedLookupBytes, ClampedLookupSite, ClampedLookupLabel, ClampedPrivate, ClampedShared, ClampedBounds, ClampedShift, ClampedValue, ClampedLow, ClampedActive, ClampedBelow, ClampedMinimum, ClampedAbove, ClampedMaximum, ClampedSum, ClampedLess, ClampedMedian, ClampedHigh, ClampedWrite, ClampedMerge, ClampedWideLow, ClampedWideHigh, ClampedShifted, ClampedAddress, ClampedFound, ClampedPointer, ClampedHelper, ClampedHelperType, ClampedHelperAddress, ClampedHelperLabel, ClampedHelperIndex, ClampedHelperWide, ClampedHelperSum, ClampedHelperFound, ClampedHelperPointer, ClampedCall, ClampedOtherCall
};

struct ClampedShape {
    std::uint32_t privateHigh = 0x70000000u;
    std::uint32_t sharedHigh = 0x80000000u;
    std::uint32_t boundsError = 0u;
    std::uint32_t shift = 32u;
    std::uint32_t minimumOf = ClampedValue;
    bool minimumBelow = true;
    bool inactive = false;
    bool afterMerge = false;
    bool enteredAgain = false;
    bool bytes = false;
    bool otherCaller = false;
};

void ClampedStore(ScanWords& m, const ClampedShape& shape) {
    m.Op(spv::OpTypeFunction, {ClampedLookupType, IdUlong, IdUlong, IdUint, IdUint});
    m.Op(spv::OpTypeFunction, {ClampedHelperType, IdVoid, IdUlong});
    m.Op(spv::OpConstant, {IdUint, ClampedPrivate, shape.privateHigh});
    m.Op(spv::OpConstant, {IdUint, ClampedShared, shape.sharedHigh});
    m.Op(spv::OpConstant, {IdUint, ClampedBounds, shape.privateHigh + shape.sharedHigh + shape.boundsError});
    m.Op(spv::OpConstant, {IdUint, ClampedShift, shape.shift});
    m.Op(spv::OpLoad, {IdUint, ClampedValue, IdPointer});
    m.Op(spv::OpLoad, {IdUint, ClampedLow, IdPointer});
    m.Op(spv::OpINotEqual, {IdBool, ClampedActive, ClampedLow, IdOne});
    m.Op(shape.minimumBelow ? spv::OpULessThan : spv::OpUGreaterThan, {IdBool, ClampedBelow, ClampedPrivate, shape.minimumOf});
    m.Op(spv::OpSelect, {IdUint, ClampedMinimum, ClampedBelow, ClampedPrivate, shape.minimumOf});
    m.Op(spv::OpUGreaterThan, {IdBool, ClampedAbove, ClampedShared, ClampedValue});
    m.Op(spv::OpSelect, {IdUint, ClampedMaximum, ClampedAbove, ClampedShared, ClampedValue});
    m.Op(spv::OpIAdd, {IdUint, ClampedSum, ClampedBounds, ClampedValue});
    m.Op(spv::OpISub, {IdUint, ClampedLess, ClampedSum, ClampedMinimum});
    m.Op(spv::OpISub, {IdUint, ClampedMedian, ClampedLess, ClampedMaximum});
    m.Op(spv::OpSelect, {IdUint, ClampedHigh, ClampedActive, ClampedMedian, ClampedValue});
    if (!shape.enteredAgain) m.Op(spv::OpSelectionMerge, {ClampedMerge, spv::SelectionControlMaskNone});
    if (shape.inactive) m.Op(spv::OpBranchConditional, {ClampedActive, ClampedMerge, ClampedWrite});
    else m.Op(spv::OpBranchConditional, {ClampedActive, ClampedWrite, ClampedMerge});
    const auto store = [&] {
        m.Op(spv::OpUConvert, {IdUlong, ClampedWideLow, ClampedLow});
        m.Op(spv::OpUConvert, {IdUlong, ClampedWideHigh, ClampedHigh});
        m.Op(spv::OpShiftLeftLogical, {IdUlong, ClampedShifted, ClampedWideHigh, ClampedShift});
        m.Op(spv::OpBitwiseOr, {IdUlong, ClampedAddress, ClampedWideLow, ClampedShifted});
        if (shape.bytes) {
            m.Op(spv::OpFunctionCall, {IdVoid, ClampedCall, ClampedHelper, ClampedAddress});
            return;
        }
        m.Op(spv::OpFunctionCall, {IdUlong, ClampedFound, ClampedLookup, ClampedAddress, IdOne, IdOne});
        m.Op(spv::OpConvertUToPtr, {IdUintPointer, ClampedPointer, ClampedFound});
        m.Op(spv::OpStore, {ClampedPointer, IdOne});
    };
    m.Op(spv::OpLabel, {ClampedWrite});
    if (!shape.afterMerge) store();
    m.Op(spv::OpBranch, {ClampedMerge});
    m.Op(spv::OpLabel, {ClampedMerge});
    if (shape.afterMerge) store();
    if (shape.otherCaller) m.Op(spv::OpFunctionCall, {IdVoid, ClampedOtherCall, ClampedHelper, IdAddress});
    if (shape.enteredAgain) {
        m.Op(spv::OpBranch, {ClampedWrite});
        m.Op(spv::OpLabel, {ClampedOtherCall});
    }
}

void ClampedFunctions(ScanWords& m) {
    m.Op(spv::OpFunction, {IdUlong, ClampedLookup, spv::FunctionControlMaskNone, ClampedLookupType});
    m.Op(spv::OpFunctionParameter, {IdUlong, ClampedLookupAddress});
    m.Op(spv::OpFunctionParameter, {IdUint, ClampedLookupBytes});
    m.Op(spv::OpFunctionParameter, {IdUint, ClampedLookupSite});
    m.Op(spv::OpLabel, {ClampedLookupLabel});
    m.Op(spv::OpReturnValue, {ClampedLookupAddress});
    m.Op(spv::OpFunctionEnd, {});
    m.Op(spv::OpFunction, {IdVoid, ClampedHelper, spv::FunctionControlMaskNone, ClampedHelperType});
    m.Op(spv::OpFunctionParameter, {IdUlong, ClampedHelperAddress});
    m.Op(spv::OpLabel, {ClampedHelperLabel});
    m.Op(spv::OpLoad, {IdUint, ClampedHelperIndex, IdPointer});
    m.Op(spv::OpUConvert, {IdUlong, ClampedHelperWide, ClampedHelperIndex});
    m.Op(spv::OpIAdd, {IdUlong, ClampedHelperSum, ClampedHelperAddress, ClampedHelperWide});
    m.Op(spv::OpFunctionCall, {IdUlong, ClampedHelperFound, ClampedLookup, ClampedHelperSum, IdOne, IdOne});
    m.Op(spv::OpConvertUToPtr, {IdUintPointer, ClampedHelperPointer, ClampedHelperFound});
    m.Op(spv::OpStore, {ClampedHelperPointer, IdOne});
    m.Op(spv::OpReturn, {});
    m.Op(spv::OpFunctionEnd, {});
}

void RunClampedStoreScanTests() {
    using AgcDriver::Graphics::Require;
    const auto stores = [](const ClampedShape& shape, bool guestStore = false) {
        return ScanStores([&](ScanWords& m) {
            ClampedStore(m, shape);
            if (guestStore) m.Op(spv::OpStore, {IdPointer, IdOne});
        }, shape.bytes || shape.otherCaller ? std::function<void(ScanWords&)>(ClampedFunctions) : [](ScanWords& m) {
            ScanWords both;
            ClampedFunctions(both);
            std::size_t helper = 0;
            for (std::size_t at = 0; at < both.words.size(); at += both.words[at] >> 16u) {
                if ((both.words[at] & 0xffffu) == spv::OpFunction && both.words[at + 2u] == ClampedHelper) helper = at;
            }
            m.words.insert(m.words.end(), both.words.begin(), both.words.begin() + static_cast<std::ptrdiff_t>(helper));
        });
    };
    Require(!stores({}), "store scan: a store whose high address word is clamped between the private and the shared aperture was taken for a guest store");
    Require(!stores({.bytes = true}), "store scan: a byte store through a helper whose only caller passes a clamped address was taken for a guest store");
    Require(stores({}, true), "store scan: a guest store next to a clamped one was missed");
    Require(stores({.bytes = true, .otherCaller = true}), "store scan: a guest store through a helper that a clamped store also calls was missed");
    Require(stores({.boundsError = 1u}), "store scan: a sum that is not the median of its three terms was taken for a clamped address");
    Require(stores({.minimumOf = ClampedLow}), "store scan: a minimum of another value was taken for a clamped address");
    Require(stores({.minimumBelow = false}), "store scan: two maxima were taken for a clamped address");
    Require(stores({.privateHigh = 0x80000000u, .sharedHigh = 0x70000000u}), "store scan: crossed bounds were taken for a clamped address");
    Require(stores({.privateHigh = 0xffffu}), "store scan: an address clamped to a range that begins in guest memory was taken for one outside it");
    Require(!stores({.privateHigh = 0x10000u}), "store scan: an address clamped to a range right past guest memory was taken for one inside it");
    Require(stores({.shift = 8u}), "store scan: a clamped word that is not the high address word was taken for one");
    Require(stores({.inactive = true}), "store scan: the store of the lanes whose address is not clamped was missed");
    Require(stores({.afterMerge = true}), "store scan: a store reached by lanes whose address is not clamped was missed");
    Require(stores({.enteredAgain = true}), "store scan: a block that a later block also enters was taken for one that only lanes with a clamped address reach");
}

void LockTableUpdate(ScanWords& m, std::uint32_t firstSpecId, bool maskedSlot = true) {
    m.Op(spv::OpDecorate, {IdBody, spv::DecorationSpecId, firstSpecId});
    m.Op(spv::OpDecorate, {IdBody + 1u, spv::DecorationSpecId, firstSpecId + 1u});
    m.Op(spv::OpSpecConstant, {IdUint, IdBody, 0u});
    m.Op(spv::OpSpecConstant, {IdUint, IdBody + 1u, 0u});
    m.Op(spv::OpConstant, {IdUint, IdBody + 12u, 32u});
    m.Op(spv::OpConstant, {IdUint, IdBody + 13u, 2u});
    m.Op(spv::OpConstant, {IdUint, IdBody + 14u, ShaderRecompiler::RuntimeAbi::AtomicLockCount - 1u});
    m.Op(spv::OpUConvert, {IdUlong, IdBody + 2u, IdBody});
    m.Op(spv::OpUConvert, {IdUlong, IdBody + 3u, IdBody + 1u});
    m.Op(spv::OpShiftLeftLogical, {IdUlong, IdBody + 4u, IdBody + 3u, IdBody + 12u});
    m.Op(spv::OpBitwiseOr, {IdUlong, IdBody + 5u, IdBody + 2u, IdBody + 4u});
    m.Op(spv::OpLoad, {IdUint, IdBody + 16u, IdPointer});
    m.Op(spv::OpBitwiseAnd, {IdUint, IdBody + 15u, IdBody + 16u, IdBody + 14u});
    m.Op(spv::OpUConvert, {IdUlong, IdBody + 6u, maskedSlot ? IdBody + 15u : IdBody + 16u});
    m.Op(spv::OpShiftLeftLogical, {IdUlong, IdBody + 7u, IdBody + 6u, IdBody + 13u});
    m.Op(spv::OpIAdd, {IdUlong, IdBody + 8u, IdBody + 5u, IdBody + 7u});
    m.Op(spv::OpConvertUToPtr, {IdUintPointer, IdBody + 9u, IdBody + 8u});
    m.Op(spv::OpAtomicCompareExchange, {IdUint, IdBody + 10u, IdBody + 9u, IdDeviceScope, IdNoSemantics, IdNoSemantics, IdOne, IdNoSemantics});
    m.Op(spv::OpAtomicExchange, {IdUint, IdBody + 11u, IdBody + 9u, IdDeviceScope, IdNoSemantics, IdNoSemantics});
}

void LockTableBaseStore(ScanWords& m) {
    LockTableUpdate(m, ShaderRecompiler::PipelineSpecialization::AtomicLockTableBase);
    m.Op(spv::OpUConvert, {IdUlong, IdBody + 17u, IdBody + 16u});
    m.Op(spv::OpIAdd, {IdUlong, IdBody + 18u, IdBody + 5u, IdBody + 17u});
    m.Op(spv::OpConvertUToPtr, {IdUintPointer, IdBody + 19u, IdBody + 18u});
    m.Op(spv::OpStore, {IdBody + 19u, IdOne});
}

void LockTablePastEndStore(ScanWords& m) {
    LockTableUpdate(m, ShaderRecompiler::PipelineSpecialization::AtomicLockTableBase);
    m.Op(spv::OpConstant, {IdUlong, IdBody + 17u, ShaderRecompiler::RuntimeAbi::AtomicLockCount * 4u, 0u});
    m.Op(spv::OpIAdd, {IdUlong, IdBody + 18u, IdBody + 5u, IdBody + 17u});
    m.Op(spv::OpConvertUToPtr, {IdUintPointer, IdBody + 19u, IdBody + 18u});
    m.Op(spv::OpStore, {IdBody + 19u, IdOne});
}

bool TranslatedLockedImageAtomicStores(std::span<const std::uint32_t> setup, std::uint32_t coordinateRegister) {
    using namespace ShaderRecompiler;
    constexpr std::uint32_t Format32_32UInt = 62;
    constexpr std::uint32_t Type2D = 9;
    alignas(4096) static std::array<std::uint32_t, 512> texels{};
    const auto texelAddress = static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(texels.data()));
    const std::array<std::uint32_t, 16> userData{
        0u, 0u, 0u, 0u,
        0u, 0u, 0u, 0u,
        static_cast<std::uint32_t>(texelAddress >> 8u), static_cast<std::uint32_t>((texelAddress >> 40u) & 0xffu) | (Format32_32UInt << 20u) | (3u << 30u), 7u | (7u << 14u), 0xfacu | (Type2D << 28u),
        0u, 0u, 0u, 0u};
    std::vector<std::uint32_t> imageAtomic(setup.begin(), setup.end());
    imageAtomic.insert(imageAtomic.end(), {0xf03c0308u, 0x00020a00u | coordinateRegister, 0xbf810000u});
    const std::array<std::string_view, 2> extensions{"SPV_KHR_physical_storage_buffer", "SPV_KHR_8bit_storage"};
    const std::array<std::uint32_t, 6> capabilities{spv::CapabilityInt64, spv::CapabilityPhysicalStorageBufferAddresses, spv::CapabilityStorageBuffer8BitAccess, spv::CapabilityGroupNonUniform, spv::CapabilityGroupNonUniformBallot, spv::CapabilityShader};
    RecompileRequest request{};
    request.shader = {ShaderStage::Compute, 0x58000u, imageAtomic, 0, {}};
    request.context.waveSize = 32;
    request.context.userDataBaseRegister = 0;
    request.context.userData = userData;
    request.context.compute = ShaderComputeStageInfo{{32u, 1u, 1u}, 0u, {false, false, false}, false, 1u};
    request.target.vulkanVersion = 0x00401000u;
    request.target.spirvVersion = 0x00010300u;
    request.target.subgroupSize = 32;
    request.target.bdaAbiVersion = BdaAbi::Version;
    request.target.supportedCapabilities = capabilities;
    request.target.supportedExtensions = extensions;
    request.target.fragmentShaderBarycentricEnabled = false;
    request.layout.pushConstantSizeBytes = 128;
    request.useCache = false;
    const auto result = Recompile(request);
    const auto lockWords = std::ranges::count_if(result.specialization, [](const PipelineSpecializationConstant& constant) { return PipelineSpecialization::IsAtomicLockTable(constant.id); });
    AgcDriver::Graphics::Require(lockWords == PipelineSpecialization::AtomicLockTableWords, "store scan: a 64-bit image atomic on a 32_32 image without 64-bit image atomics did not take the atomic lock table");
    return AgcDriver::Graphics::SpirvStoresThroughAddresses(result.spirv.Words());
}

void RunAddressStoreScanTests() {
    using AgcDriver::Graphics::Require;
    RunClampedStoreScanTests();
    Require(!ScanStores([](ScanWords& m) { StorePagesStore(m, {}); }), "store scan: marking a page of the driver's store page pool was taken for a guest store");
    Require(ScanStores([](ScanWords& m) { StorePagesStore(m, {.low = ShaderRecompiler::BdaAbi::StorePagesWord - 1u}); }), "store scan: a store whose low address word is not the store page pool's was taken for a mark in it");
    Require(ScanStores([](ScanWords& m) { StorePagesStore(m, {.high = ShaderRecompiler::BdaAbi::StorePagesWord}); }), "store scan: a store whose high address word is not the store page pool's was taken for a mark in it");
    Require(ScanStores([](ScanWords& m) { StorePagesStore(m, {.highShift = 31u}); }), "store scan: a store with a misplaced high pool word was taken for a mark in the store page pool");
    Require(ScanStores([](ScanWords& m) { StorePagesStore(m, {.highShiftAbove = 1u}); }), "store scan: a 64-bit shift of more than 32 was taken for 32");
    Require(ScanStores([](ScanWords& m) { StorePagesStore(m, {.highBuffer = IdBody + 2u}); }), "store scan: a store through words of two buffers was taken for a mark in the store page pool");
    Require(!ScanStores([](ScanWords& m) { HeapHeaderStore(m, ShaderRecompiler::BindlessImageAbi::HeaderBinding, true); }), "store scan: a store into the heap's miss ring, through the address in its header, was taken for a guest store");
#if ANYPS5_UNIFIED
    Require(!ScanStores([](ScanWords& m) { HeapHeaderStore(m, ShaderRecompiler::RuntimeAbi::DirectHeapImageTableBinding, true); }), "store scan: a store through the direct-heap bindless header was taken for a guest store");
#endif
    Require(ScanStores([](ScanWords& m) { HeapHeaderStore(m, ShaderRecompiler::BindlessImageAbi::HeaderBinding + 1u, true); }), "store scan: a store through an address read from another binding was taken for a heap header store");
    Require(ScanStores([](ScanWords& m) { HeapHeaderStore(m, ShaderRecompiler::BindlessImageAbi::HeaderBinding, false); }), "store scan: a store whose high address word is not from the heap header was taken for a heap header store");
    Require(ScanStores([](ScanWords& m) {
        HeapHeaderStore(m, ShaderRecompiler::BindlessImageAbi::HeaderBinding, true);
        m.Op(spv::OpStore, {IdPointer, IdOne});
    }), "store scan: a guest store next to a heap header store was missed");
    Require(!ScanStores([](ScanWords& m) { LockTableUpdate(m, ShaderRecompiler::PipelineSpecialization::AtomicLockTableBase); }), "store scan: taking and releasing an atomic lock table word was taken for a guest store");
    Require(ScanStores([](ScanWords& m) { LockTableUpdate(m, ShaderRecompiler::PipelineSpecialization::AtomicLockTableBase + ShaderRecompiler::PipelineSpecialization::AtomicLockTableWords); }), "store scan: atomics through an address from other specialization constants were taken for lock table updates");
    Require(ScanStores([](ScanWords& m) {
        LockTableUpdate(m, ShaderRecompiler::PipelineSpecialization::AtomicLockTableBase);
        m.Op(spv::OpStore, {IdPointer, IdOne});
    }), "store scan: a guest store under an atomic lock table lock was missed");
    Require(ScanStores([](ScanWords& m) { LockTableUpdate(m, ShaderRecompiler::PipelineSpecialization::AtomicLockTableBase, false); }), "store scan: atomics through the lock table base plus an unmasked offset were taken for lock table updates");
    Require(ScanStores(LockTableBaseStore), "store scan: a store through the lock table base plus a guest address was taken for a lock table update");
    Require(ScanStores(LockTablePastEndStore), "store scan: a store through the lock table base plus a constant past the table's end was taken for a lock table update");
    const std::array<std::uint32_t, 2> constantTexel{0x7e100285u, 0x7e120280u};
    Require(!TranslatedLockedImageAtomicStores({}, 0u), "store scan: a translated 64-bit image atomic at a per-lane texel, done under an atomic lock table lock, was taken for a store through guest addresses");
    Require(!TranslatedLockedImageAtomicStores(constantTexel, 8u), "store scan: a translated 64-bit image atomic at a constant texel, done under an atomic lock table lock, was taken for a store through guest addresses");
    Require(!ScanStores([](ScanWords& m) { m.Op(spv::OpLoad, {IdUint, IdBody, IdPointer}); }), "store scan: a load through a physical pointer was taken for a store");
    Require(!ScanStores([](ScanWords& m) { m.Op(spv::OpAtomicLoad, {IdUint, IdBody, IdPointer, IdDeviceScope, IdNoSemantics}); }), "store scan: an atomic load was taken for a store");
    Require(ScanStores([](ScanWords& m) { m.Op(spv::OpStore, {IdPointer, IdOne}); }), "store scan: a store was missed");
    Require(ScanStores([](ScanWords& m) { m.Op(spv::OpAtomicStore, {IdPointer, IdDeviceScope, IdNoSemantics, IdOne}); }), "store scan: an atomic store was missed");
    for (const auto opcode : {spv::OpAtomicExchange, spv::OpAtomicIAdd, spv::OpAtomicISub, spv::OpAtomicSMin, spv::OpAtomicUMin, spv::OpAtomicSMax, spv::OpAtomicUMax, spv::OpAtomicAnd, spv::OpAtomicOr, spv::OpAtomicXor}) {
        Require(ScanStores([opcode](ScanWords& m) { m.Op(opcode, {IdUint, IdBody, IdPointer, IdDeviceScope, IdNoSemantics, IdOne}); }), "store scan: atomic opcode " + std::to_string(static_cast<std::uint32_t>(opcode)) + " was missed");
    }
    Require(ScanStores([](ScanWords& m) { m.Op(spv::OpAtomicIIncrement, {IdUint, IdBody, IdPointer, IdDeviceScope, IdNoSemantics}); }), "store scan: an atomic increment was missed");
    Require(ScanStores([](ScanWords& m) { m.Op(spv::OpAtomicCompareExchange, {IdUint, IdBody, IdPointer, IdDeviceScope, IdNoSemantics, IdNoSemantics, IdOne, IdOne}); }), "store scan: an atomic compare-exchange was missed");
    Require(ScanStores([](ScanWords& m) {
        m.Op(spv::OpConvertUToPtr, {IdPointerPointer, IdBody, IdAddress});
        m.Op(spv::OpLoad, {IdUintPointer, IdBody + 1u, IdBody});
        m.Op(spv::OpStore, {IdBody + 1u, IdOne});
    }), "store scan: a store through a pointer loaded from guest memory was missed");
    Require(ScanStores([](ScanWords& m) {
        m.Op(spv::OpSelect, {IdUintPointer, IdBody, IdTrue, IdPointer, IdPointer});
        m.Op(spv::OpStore, {IdBody, IdOne});
    }), "store scan: a store through a selected pointer was missed");
    Require(ScanStores([](ScanWords& m) { m.Op(spv::OpFunctionCall, {IdVoid, IdBody, IdHelper, IdPointer}); }, [](ScanWords& m) {
        m.Op(spv::OpFunction, {IdVoid, IdHelper, spv::FunctionControlMaskNone, IdFunctionUintPointer});
        m.Op(spv::OpFunctionParameter, {IdUintPointer, IdHelperParameter});
        m.Op(spv::OpLabel, {IdHelperLabel});
        m.Op(spv::OpStore, {IdHelperParameter, IdOne});
        m.Op(spv::OpReturn, {});
        m.Op(spv::OpFunctionEnd, {});
    }), "store scan: a store through a pointer parameter of a called function was missed");
    Require(!ScanStores([](ScanWords& m) {
        m.Op(spv::OpVariable, {IdPointerFunction, IdBody, spv::StorageClassFunction});
        m.Op(spv::OpCopyMemory, {IdBody, IdPointer});
    }), "store scan: a copy out of guest memory was taken for a store");
    Require(ScanStores([](ScanWords& m) {
        m.Op(spv::OpVariable, {IdPointerFunction, IdBody, spv::StorageClassFunction});
        m.Op(spv::OpCopyMemory, {IdPointer, IdBody});
    }), "store scan: a copy into guest memory was missed");
    Require(ScanStores([](ScanWords& m) {
        m.Op(spv::OpConvertUToPtr, {IdUntypedPointer, IdBody, IdAddress});
        m.Op(spv::OpStore, {IdBody, IdOne});
    }), "store scan: a store through an untyped physical pointer was missed");
    Require(ScanStores([](ScanWords& m) {
        m.Op(spv::OpConvertUToPtr, {IdFloatPointer, IdBody, IdAddress});
        m.Op(spv::OpExtInst, {IdFloat, IdBody + 1u, IdGlsl, GLSLstd450Modf, IdFloatOne, IdBody});
    }), "store scan: an extended instruction writing through a physical pointer was missed");
    Require(ScanStores([](ScanWords& m) { m.Op(spv::OpCooperativeMatrixStoreKHR, {IdPointer, IdOne, IdNoSemantics}); }), "store scan: a cooperative matrix store was missed");
}


template<typename TAction>
void reject(TAction action, const char* expected) {
    try { action(); }
    catch (const std::runtime_error& error) {
        AgcDriver::Graphics::Require(std::string(error.what()).find(expected) != std::string::npos, std::string("unexpected contract error: ") + error.what());
        return;
    }
    throw std::runtime_error(std::string("missing contract rejection: ") + expected);
}

std::uint32_t CallSites(const std::vector<std::uint32_t>& spirv, const char* name) {
    std::uint32_t function = 0;
    std::uint32_t calls = 0;
    for (std::size_t at = 5; at < spirv.size() && (spirv[at] >> 16u) != 0u; at += spirv[at] >> 16u) {
        const auto opcode = spirv[at] & 0xffffu;
        if (opcode == spv::OpName && std::strcmp(reinterpret_cast<const char*>(&spirv[at + 2u]), name) == 0) function = spirv[at + 1u];
        if (opcode == spv::OpFunctionCall && function != 0u && spirv[at + 3u] == function) ++calls;
    }
    return calls;
}

std::pair<std::uint32_t, std::uint32_t> LoopsKeptRolled(const std::vector<std::uint32_t>& spirv, const char* name) {
    std::uint32_t target = 0;
    for (std::size_t at = 5; at < spirv.size() && (spirv[at] >> 16u) != 0u; at += spirv[at] >> 16u) {
        if ((spirv[at] & 0xffffu) == spv::OpName && std::strcmp(reinterpret_cast<const char*>(&spirv[at + 2u]), name) == 0) target = spirv[at + 1u];
    }
    std::uint32_t function = 0;
    std::uint32_t loops = 0;
    std::uint32_t kept = 0;
    for (std::size_t at = 5; at < spirv.size() && (spirv[at] >> 16u) != 0u; at += spirv[at] >> 16u) {
        const auto opcode = spirv[at] & 0xffffu;
        if (opcode == spv::OpFunction) function = spirv[at + 2u];
        if (opcode == spv::OpLoopMerge && target != 0u && function == target) {
            ++loops;
            if ((spirv[at + 3u] & spv::LoopControlDontUnrollMask) != 0u) ++kept;
        }
    }
    return {loops, kept};
}

std::optional<std::size_t> CallNesting(const std::vector<std::uint32_t>& spirv, const char* caller, const char* callee) {
    std::uint32_t callerId = 0;
    std::uint32_t calleeId = 0;
    for (std::size_t at = 5; at < spirv.size() && (spirv[at] >> 16u) != 0u; at += spirv[at] >> 16u) {
        if ((spirv[at] & 0xffffu) != spv::OpName) continue;
        const auto* name = reinterpret_cast<const char*>(&spirv[at + 2u]);
        if (std::strcmp(name, caller) == 0) callerId = spirv[at + 1u];
        if (std::strcmp(name, callee) == 0) calleeId = spirv[at + 1u];
    }
    if (callerId == 0u || calleeId == 0u) return std::nullopt;
    std::optional<std::size_t> deepest;
    std::vector<std::uint32_t> merges;
    bool inside = false;
    for (std::size_t at = 5; at < spirv.size() && (spirv[at] >> 16u) != 0u; at += spirv[at] >> 16u) {
        const auto opcode = spirv[at] & 0xffffu;
        if (opcode == spv::OpFunction) {
            inside = spirv[at + 2u] == callerId;
            merges.clear();
        }
        if (!inside) continue;
        if (opcode == spv::OpSelectionMerge || opcode == spv::OpLoopMerge) merges.push_back(spirv[at + 1u]);
        if (opcode == spv::OpLabel) {
            while (!merges.empty() && merges.back() == spirv[at + 1u]) merges.pop_back();
        }
        if (opcode == spv::OpFunctionCall && spirv[at + 3u] == calleeId) deepest = std::max(deepest.value_or(0u), merges.size());
    }
    return deepest;
}

bool ReturnsBeforeCall(const std::vector<std::uint32_t>& spirv, const char* caller, const char* callee) {
    std::uint32_t callerId = 0;
    std::uint32_t calleeId = 0;
    std::unordered_map<std::uint32_t, std::uint32_t> constants;
    std::unordered_set<std::uint32_t> structs;
    std::unordered_map<std::uint32_t, std::uint32_t> lastConstituents;
    for (std::size_t at = 5; at < spirv.size() && (spirv[at] >> 16u) != 0u; at += spirv[at] >> 16u) {
        const auto opcode = spirv[at] & 0xffffu;
        const auto words = spirv[at] >> 16u;
        if (opcode == spv::OpName) {
            const auto* name = reinterpret_cast<const char*>(&spirv[at + 2u]);
            if (std::strcmp(name, caller) == 0) callerId = spirv[at + 1u];
            if (std::strcmp(name, callee) == 0) calleeId = spirv[at + 1u];
        }
        if (opcode == spv::OpConstant && words == 4u) constants[spirv[at + 2u]] = spirv[at + 3u];
        if (opcode == spv::OpTypeStruct) structs.insert(spirv[at + 1u]);
        if (opcode == spv::OpConstantComposite && words > 3u && structs.contains(spirv[at + 1u])) lastConstituents[spirv[at + 2u]] = spirv[at + words - 1u];
    }
    const auto stopsInvocation = [&](std::uint32_t value) {
        const auto last = lastConstituents.find(value);
        if (last == lastConstituents.end()) return false;
        const auto flag = constants.find(last->second);
        return flag != constants.end() && flag->second != 0u;
    };
    struct Block {
        std::vector<std::uint32_t> successors;
        bool calls = false;
        bool returns = false;
    };
    std::unordered_map<std::uint32_t, Block> blocks;
    std::uint32_t entry = 0;
    std::uint32_t label = 0;
    bool inside = false;
    for (std::size_t at = 5; at < spirv.size() && (spirv[at] >> 16u) != 0u; at += spirv[at] >> 16u) {
        const auto opcode = spirv[at] & 0xffffu;
        const auto words = spirv[at] >> 16u;
        if (opcode == spv::OpFunction) inside = spirv[at + 2u] == callerId;
        if (!inside) continue;
        if (opcode == spv::OpLabel) {
            label = spirv[at + 1u];
            if (entry == 0u) entry = label;
        }
        auto& block = blocks[label];
        if (opcode == spv::OpFunctionCall && spirv[at + 3u] == calleeId) block.calls = true;
        if (opcode == spv::OpBranch) block.successors.push_back(spirv[at + 1u]);
        if (opcode == spv::OpBranchConditional) block.successors.insert(block.successors.end(), {spirv[at + 2u], spirv[at + 3u]});
        if (opcode == spv::OpSwitch) {
            block.successors.push_back(spirv[at + 2u]);
            for (std::size_t target = 4; target < words; target += 2u) block.successors.push_back(spirv[at + target]);
        }
        if (opcode == spv::OpReturn || opcode == spv::OpKill || opcode == spv::OpTerminateInvocation || opcode == spv::OpUnreachable) block.returns = true;
        if (opcode == spv::OpReturnValue) block.returns = !stopsInvocation(spirv[at + 1u]);
    }
    if (entry == 0u || calleeId == 0u) return true;
    std::vector<std::uint32_t> pending{entry};
    std::unordered_set<std::uint32_t> seen{entry};
    while (!pending.empty()) {
        const auto& block = blocks[pending.back()];
        pending.pop_back();
        if (block.calls) continue;
        if (block.returns) return true;
        for (const auto next : block.successors) {
            if (seen.insert(next).second) pending.push_back(next);
        }
    }
    return false;
}

}

void RunBdaContractTests() {
    using namespace ShaderRecompiler;
    using AgcDriver::Graphics::SpirvStoresThroughAddresses;
    RunAddressStoreScanTests();
    RunFaultReportScanTests();
    AgcDriver::Graphics::Require(!SpirvStoresThroughAddresses(MakeBdaTestShader(0x1000, 32)), "a BDA read was taken for a store through an address");
    AgcDriver::Graphics::Require(!SpirvStoresThroughAddresses(MakeBdaDwordReadTestShader(0x1000, 4, false, false)), "BDA dword reads were taken for a store through an address");
    AgcDriver::Graphics::Require(SpirvStoresThroughAddresses(MakeBdaStoreTestShader(0x1000, 7, 32, false)), "a BDA store was not seen");
    AgcDriver::Graphics::Require(SpirvStoresThroughAddresses(MakeBdaWriteTestShader(0x1000, 7, 32, false)), "a BDA write was not seen");
    const std::array<std::uint32_t, 2> stored{7u, 9u};
    AgcDriver::Graphics::Require(SpirvStoresThroughAddresses(MakeBdaDwordWriteTestShader(0x1000, static_cast<std::uint32_t>(stored.size()), stored.data())), "BDA dword writes were not seen");
    const std::array<std::uint32_t, 5> headerOnly{spv::MagicNumber, 0x00010300u, 0u, 1u, 0u};
    AgcDriver::Graphics::Require(!SpirvStoresThroughAddresses(headerOnly), "a module without physical pointers was taken for one storing through addresses");
    const std::array<std::uint32_t, 2> truncated{spv::MagicNumber, 0u};
    AgcDriver::Graphics::Require(SpirvStoresThroughAddresses(truncated), "an unreadable module was taken for one without stores");
    auto unparsed = MakeBdaStoreTestShader(0x1000, 7, 32, false);
    unparsed[5] |= 0xffff0000u;
    AgcDriver::Graphics::Require(SpirvStoresThroughAddresses(unparsed), "a module with an instruction past its end was taken for one without stores");
    using AgcDriver::Graphics::SpirvFaultReportOnly;
    AgcDriver::Graphics::Require(SpirvFaultReportOnly(MakeBdaTestShader(0x1000, 32), 0, 1) && SpirvFaultReportOnly(MakeBdaDwordReadTestShader(0x1000, 4, false, false), 0, 1) && SpirvFaultReportOnly(MakeBdaFaultSequenceTestShader({BdaAbi::FaultReason::Unmapped, BdaAbi::FaultReason::Unaligned}), 0, 1), "a BDA read program, which writes only the fault report, was given a full fault buffer");
    AgcDriver::Graphics::Require(!SpirvFaultReportOnly(MakeBdaStoreTestShader(0x1000, 7, 32, false), 0, 1) && !SpirvFaultReportOnly(MakeBdaWriteTestShader(0x1000, 7, 32, false), 0, 1), "a BDA store program, which records written pages, was given a report-only fault buffer");
    AgcDriver::Graphics::Require(!SpirvFaultReportOnly(MakeBdaTestShader(0x1000, 32), 0, 3) && !SpirvFaultReportOnly(headerOnly, 0, 1) && !SpirvFaultReportOnly(truncated, 0, 1) && !SpirvFaultReportOnly(unparsed, 0, 1), "a module without the fault buffer, or one that cannot be read, was taken for a report-only one");
    const auto countOpArrayLength = [](std::span<const std::uint32_t> module) {
        std::uint32_t count = 0u;
        for (std::size_t at = 5u; at < module.size();) {
            const auto words = module[at] >> 16u;
            AgcDriver::Graphics::Require(words != 0u && at + words <= module.size(), "malformed shader while counting page-table length queries");
            if ((module[at] & 0xffffu) == spv::OpArrayLength) ++count;
            at += words;
        }
        return count;
    };
    AgcDriver::Graphics::Require(countOpArrayLength(MakeBdaTestShader(0x1000, 32)) == 1u, "every BDA lookup function validated the page-table header again");
    const std::array<std::uint32_t, 3> capabilities{spv::CapabilityInt64, spv::CapabilityPhysicalStorageBufferAddresses, spv::CapabilityStorageBuffer8BitAccess};
    const std::array<std::string_view, 2> extensions{"SPV_KHR_physical_storage_buffer", "SPV_KHR_8bit_storage"};
    SpirvTargetOptions target{0x00401000u, 0x00010300u, 32, BdaAbi::Version, capabilities, extensions};
    IrProgram program;
    program.Resources().stage = IrShaderStage::Compute;
    program.Info().usesDma = true;
    ValidateBdaTarget(program, target);
    const std::array<std::uint32_t, 2> wordCapabilities{spv::CapabilityInt64, spv::CapabilityPhysicalStorageBufferAddresses};
    const std::array<std::string_view, 1> wordExtensions{"SPV_KHR_physical_storage_buffer"};
    ValidateBdaTarget(program, SpirvTargetOptions{0x00401000u, 0x00010300u, 32, BdaAbi::Version, wordCapabilities, wordExtensions});
    const auto declaresBytes = [](const std::vector<std::uint32_t>& words) {
        for (std::size_t offset = 5; offset < words.size() && (words[offset] >> 16u) != 0u; offset += words[offset] >> 16u) {
            const auto opcode = words[offset] & 0xffffu;
            if (opcode == spv::OpCapability && words[offset + 1] == spv::CapabilityStorageBuffer8BitAccess) return true;
            if (opcode == spv::OpTypeInt && words[offset + 2] == 8u) return true;
        }
        return false;
    };
    for (const bool bytePointers : {true, false}) {
        SetBdaTestBytePointers(bytePointers);
        const std::array<std::pair<std::vector<std::uint32_t>, bool>, 4> shaders{{{MakeBdaTestShader(0x1001, 8), false}, {MakeBdaTestShader(0x1001, 16), false}, {MakeBdaStoreTestShader(0x1001, 7, 8, false), true}, {MakeBdaWriteTestShader(0x1001, 7, 32, true), true}}};
        for (const auto& [shader, stores] : shaders) {
            AgcDriver::Graphics::Require(declaresBytes(shader) == bytePointers, bytePointers ? "a BDA byte access did not use 8-bit pointers on a target with StorageBuffer8BitAccess" : "a BDA byte access declared 8-bit storage on a target without StorageBuffer8BitAccess");
            AgcDriver::Graphics::Require(SpirvStoresThroughAddresses(shader) == stores, "a BDA byte access was misread by the address store scan");
        }
    }
    const auto loadsAtomically = [](const std::vector<std::uint32_t>& words) {
        for (std::size_t offset = 5; offset < words.size() && (words[offset] >> 16u) != 0u; offset += words[offset] >> 16u) {
            if ((words[offset] & 0xffffu) == spv::OpAtomicLoad) return true;
        }
        return false;
    };
    for (const bool bytePointers : {true, false}) {
        SetBdaTestBytePointers(bytePointers);
        AgcDriver::Graphics::Require(loadsAtomically(MakeBdaTestShader(0x1001, 8)) == !bytePointers, bytePointers ? "a BDA read through an 8-bit pointer became atomic" : "a BDA byte read of a shared 32-bit word is not atomic");
    }
    SetBdaTestBytePointers(true);
    target.bdaAbiVersion = 0;
    reject([&] { ValidateBdaTarget(program, target); }, "ABI version");
    target.bdaAbiVersion = BdaAbi::Version;
    target.supportedCapabilities = {};
    reject([&] { ValidateBdaTarget(program, target); }, "capability");
    target.supportedCapabilities = capabilities;
    target.supportedExtensions = {};
    reject([&] { ValidateBdaTarget(program, target); }, "extension");
    target.supportedExtensions = extensions;
    auto& block = program.CreateBlock();
    block.AppendInstruction(&program.CreateValue(IrOpcode::Barrier, IrType::Void));
    program.BlockOrder().push_back(&block);
    ValidateBdaTarget(program, target);
    AgcDriver::Graphics::Require(!BdaInvocationsMayStop(program), "a BDA program with barriers must keep its invocations running");
    for (const auto opcode : {IrOpcode::ReadLane, IrOpcode::WriteLane}) {
        IrProgram lanes;
        lanes.Resources().stage = IrShaderStage::Pixel;
        auto& laneBlock = lanes.CreateBlock();
        laneBlock.AppendInstruction(&lanes.CreateValue(opcode, IrType::U32));
        lanes.BlockOrder().push_back(&laneBlock);
        AgcDriver::Graphics::Require(!BdaInvocationsMayStop(lanes), std::string("a pixel program with ") + (opcode == IrOpcode::ReadLane ? "v_readlane" : "v_writelane") + " must keep its invocations running: a waterfall over a mask that holds a stopped lane never clears its bit");
    }
    IrProgram plain;
    plain.Resources().stage = IrShaderStage::Pixel;
    auto& plainBlock = plain.CreateBlock();
    plainBlock.AppendInstruction(&plain.CreateValue(IrOpcode::ReadFirstLane, IrType::U32));
    plain.BlockOrder().push_back(&plainBlock);
    AgcDriver::Graphics::Require(BdaInvocationsMayStop(plain), "a BDA program with only v_readfirstlane must still stop a faulting invocation");
    IrProgram computeLanes;
    computeLanes.Resources().stage = IrShaderStage::Compute;
    auto& computeBlock = computeLanes.CreateBlock();
    computeBlock.AppendInstruction(&computeLanes.CreateValue(IrOpcode::ReadLane, IrType::U32));
    computeLanes.BlockOrder().push_back(&computeBlock);
    AgcDriver::Graphics::Require(BdaInvocationsMayStop(computeLanes), "a compute program with v_readlane and no barrier must still stop a faulting invocation");
    program.Resources().stage = IrShaderStage::TessellationControl;
    ValidateBdaTarget(program, target);
    program.Resources().stage = IrShaderStage::Compute;
    RecompileRequest request{};
    request.target.bdaAbiVersion = BdaAbi::Version;
    request.target.supportedCapabilities = capabilities;
    request.target.supportedExtensions = extensions;
    request.target.fragmentShaderBarycentricEnabled = false;
    const RequestSerializer serializer;
    const auto encoded = serializer.Serialize(request);
    const auto decoded = serializer.Deserialize(encoded);
    AgcDriver::Graphics::Require(decoded.request.target.bdaAbiVersion == BdaAbi::Version && decoded.request.target.supportedCapabilities.size() == capabilities.size() && decoded.request.target.supportedExtensions[1] == extensions[1], "BDA request serialization changed target contract");
    auto invalid = encoded;
    invalid[0] = invalid[0] == 'A' ? 'B' : 'A';
    reject([&] { static_cast<void>(serializer.Deserialize(invalid)); }, "request signature");
    reject([&] { static_cast<void>(serializer.Deserialize("NVNQQf////8=")); }, "serialization version");
    const auto ordered = [](std::initializer_list<BdaAbi::Range> ranges) { return BdaAbi::RangesOrdered(ranges.begin(), ranges.size()); };
    AgcDriver::Graphics::Require(ordered({}) && ordered({{0x1000, 0x2000, 1, 1, 0}, {0x2000, 0x2000, 1, 1, 0}, {0x2000, 0x3000, 1, 1, 0}, {0x4000, 0x5000, 1, 1, 0}}), "ascending BDA ranges were refused");
    AgcDriver::Graphics::Require(ordered({{0x1000, 0x3000, 1, 1, 0}, {0x2f00, 0x3100, 1, 1, 0}}), "BDA ranges ascending by begin and overlapping were refused");
    AgcDriver::Graphics::Require(!ordered({{0x4000, 0x5000, 1, 1, 0}, {0x1000, 0x2000, 1, 1, 0}}), "unsorted BDA ranges were accepted");
    for (const std::uint32_t bits : {8u, 16u, 32u}) {
        const auto shader = MakeBdaWriteTestShader(0x7fff1235fffdULL, 0xa1b2c3d4u, bits, false);
        const auto lookups = CallSites(shader, "get_bda_write_pointer");
        const auto loops = CallSites(shader, "write_bda_bytes");
        AgcDriver::Graphics::Require(loops == 1u && lookups == (bits == 32u ? 2u : 1u), "a runtime V# write of " + std::to_string(bits) + " bits has " + std::to_string(lookups) + " write lookups and " + std::to_string(loops) + " byte-loop calls, not its byte path through write_bda_bytes");
        const auto [byteLoops, rolled] = LoopsKeptRolled(shader, "write_bda_bytes");
        AgcDriver::Graphics::Require(byteLoops == 1u && rolled == 1u, "the byte loop of write_bda_bytes may be unrolled, which copies its write lookup once per byte");
    }
    for (const bool stops : {false, true}) {
        for (const bool coherent : {false, true}) {
            const auto shader = MakeBdaDwordReadTestShader(0x1000, 4, coherent, stops);
            const std::string span = std::string("read_bda_span") + (stops ? "_stop" : "") + (coherent ? "_coherent" : "");
            const std::string loader = coherent ? "load_bda_span_coherent" : "load_bda_span";
            const auto nesting = CallNesting(shader, span.c_str(), loader.c_str());
            AgcDriver::Graphics::Require(nesting.has_value(), "a four-dword BDA read has no call from " + span + " to " + loader);
            AgcDriver::Graphics::Require(*nesting == 0u, span + " calls " + loader + " inside a selection or loop; NVIDIA's Blackwell driver then gives the lanes that take the dword path the results of other lanes");
            AgcDriver::Graphics::Require(!ReturnsBeforeCall(shader, span.c_str(), loader.c_str()), span + " can return before it calls " + loader + " without stopping the invocation; every lane that enters it must reach that call, the only shape verified on NVIDIA's Blackwell driver");
        }
    }
    {
        std::uint32_t lookupFunctions = 0;
        for (const auto& shader : {MakeBdaDwordReadTestShader(0x1000, 4, false, false), MakeBdaWriteTestShader(0x7fff1235fffdULL, 0xa1b2c3d4u, 32u, false)}) {
            for (const char* lookup : {"get_bda_pointer", "probe_bda_pointer", "get_bda_write_pointer"}) {
                const auto [lookupLoops, rolled] = LoopsKeptRolled(shader, lookup);
                if (lookupLoops == 0u) continue;
                ++lookupFunctions;
                AgcDriver::Graphics::Require(lookupLoops == 2u && rolled == 1u, std::string(lookup) + " has " + std::to_string(lookupLoops) + " loops with " + std::to_string(rolled) + " kept rolled, not its single-pass exit loop kept rolled; unrolling it at every inlined call rematerializes the caller's derefs per call");
            }
        }
        AgcDriver::Graphics::Require(lookupFunctions >= 2u, "the BDA read and write test shaders define fewer than two lookup functions");
    }
    const std::array<std::uint32_t, 4> dwordValues{0x11223344u, 0x55667788u, 0x99aabbccu, 0xddeeff00u};
    for (const std::uint32_t dwords : {2u, 3u, 4u}) {
        const auto shader = MakeBdaDwordWriteTestShader(0x7fff12340f82ULL, dwords, dwordValues.data());
        const auto lookups = CallSites(shader, "get_bda_write_pointer");
        const auto loops = CallSites(shader, "write_bda_bytes");
        AgcDriver::Graphics::Require(lookups == 2u && loops == 1u, "the dword-by-dword fallback of a " + std::to_string(dwords) + "-dword write has " + std::to_string(lookups) + " write lookups and " + std::to_string(loops) + " byte-loop calls, not one dword store looped over its dwords");
    }
#if ANYPS5_UNIFIED
    {
        using AgcDriver::Unified::SpirvAnalyzeKnownBuffers;
        const auto readAnalysis = SpirvAnalyzeKnownBuffers(MakeBdaTestShader(0x1000, 32), 0u, 0u);
        AgcDriver::Graphics::Require(readAnalysis.unattributedRead && !readAnalysis.unattributedStore && readAnalysis.writeOnlyMask == 0ull, "BDA read-only shader with zero known buffers was not flagged with unattributedRead");
        const auto headerOnlyZero = SpirvAnalyzeKnownBuffers(headerOnly, 0u, 0u);
        AgcDriver::Graphics::Require(!headerOnlyZero.unattributedRead && !headerOnlyZero.unattributedStore && headerOnlyZero.writeOnlyMask == 0ull, "header-only module with zero known buffers flagged unattributed BDA access");
        const auto writeAnalysis = SpirvAnalyzeKnownBuffers(MakeBdaWriteTestShader(0x1000, 7, 32, false), 0u, 0u);
        AgcDriver::Graphics::Require(writeAnalysis.unattributedStore, "unattributed BDA write shader was not flagged with unattributedStore");
        const auto pureWriteAnalysis = SpirvAnalyzeKnownBuffers(MakeBdaWriteTestShader(0x1000, 7, 32, false), 0u, 1u);
        AgcDriver::Graphics::Require(pureWriteAnalysis.writeOnlyMask == 1ull && !pureWriteAnalysis.unattributedRead && pureWriteAnalysis.unattributedStore, "pure-write BDA shader without BDA reads did not get writeOnlyMask");
        const auto pureDwordWriteAnalysis = SpirvAnalyzeKnownBuffers(MakeBdaDwordWriteTestShader(0x1000, static_cast<std::uint32_t>(stored.size()), stored.data()), 0u, 1u);
        AgcDriver::Graphics::Require(pureDwordWriteAnalysis.writeOnlyMask == 1ull && !pureDwordWriteAnalysis.unattributedRead && pureDwordWriteAnalysis.unattributedStore, "pure-write BDA dword shader without BDA reads did not get writeOnlyMask");
        const auto readOneAnalysis = SpirvAnalyzeKnownBuffers(MakeBdaTestShader(0x1000, 32), 0u, 1u);
        AgcDriver::Graphics::Require(readOneAnalysis.writeOnlyMask == 0ull && readOneAnalysis.unattributedRead && !readOneAnalysis.unattributedStore, "BDA read shader got non-zero writeOnlyMask");
        const auto headerOnlyAnalysis = SpirvAnalyzeKnownBuffers(headerOnly, 0u, 1u);
        AgcDriver::Graphics::Require(!headerOnlyAnalysis.unattributedStore && !headerOnlyAnalysis.unattributedRead, "header-only module flagged unattributed BDA access");
        const auto truncatedAnalysis = SpirvAnalyzeKnownBuffers(truncated, 0u, 1u);
        AgcDriver::Graphics::Require(truncatedAnalysis.unattributedStore && truncatedAnalysis.unattributedRead, "truncated module was not conservatively flagged");

        using AgcDriver::Unified::KnownBufferGuestBase;
        ScanWords pushModule{{spv::MagicNumber, 0x00010500u, 0u, 200u, 0u}};
        pushModule.Op(spv::OpCapability, {spv::CapabilityShader});
        pushModule.Op(spv::OpCapability, {spv::CapabilityInt64});
        pushModule.Op(spv::OpCapability, {spv::CapabilityPhysicalStorageBufferAddresses});
        pushModule.Op(spv::OpMemoryModel, {spv::AddressingModelPhysicalStorageBuffer64, spv::MemoryModelGLSL450});
        pushModule.OpString(spv::OpEntryPoint, {spv::ExecutionModelGLCompute, 40u}, "main");
        pushModule.OpString(spv::OpName, {30u}, "get_bda_write_pointer");
        pushModule.OpString(spv::OpName, {35u}, "store_formatted_gpu_buffer_x4");
        pushModule.Op(spv::OpTypeVoid, {1u});
        pushModule.Op(spv::OpTypeFunction, {2u, 1u});
        pushModule.Op(spv::OpTypeInt, {3u, 32u, 0u});
        pushModule.Op(spv::OpTypeInt, {4u, 64u, 0u});
        pushModule.Op(spv::OpTypeArray, {5u, 3u, 14u});
        pushModule.Op(spv::OpTypeStruct, {6u, 5u});
        pushModule.Op(spv::OpTypePointer, {7u, spv::StorageClassPushConstant, 6u});
        pushModule.Op(spv::OpTypePointer, {8u, spv::StorageClassPushConstant, 3u});
        pushModule.Op(spv::OpTypePointer, {9u, spv::StorageClassPhysicalStorageBuffer, 3u});
        pushModule.Op(spv::OpTypeFunction, {10u, 4u, 4u, 3u});
        pushModule.Op(spv::OpTypeFunction, {11u, 1u, 4u, 3u});
        pushModule.Op(spv::OpConstant, {3u, 12u, 0u});
        pushModule.Op(spv::OpConstant, {3u, 13u, 1u});
        pushModule.Op(spv::OpConstant, {3u, 14u, 16u});
        pushModule.Op(spv::OpConstant, {4u, 15u, 32u, 0u});
        pushModule.Op(spv::OpConstant, {4u, 16u, 0u, 0u});
        pushModule.Op(spv::OpVariable, {7u, 17u, spv::StorageClassPushConstant});
        pushModule.Op(spv::OpFunction, {4u, 30u, spv::FunctionControlMaskNone, 10u});
        pushModule.Op(spv::OpFunctionParameter, {4u, 31u});
        pushModule.Op(spv::OpFunctionParameter, {3u, 32u});
        pushModule.Op(spv::OpLabel, {33u});
        pushModule.Op(spv::OpReturnValue, {16u});
        pushModule.Op(spv::OpFunctionEnd, {});
        pushModule.Op(spv::OpFunction, {1u, 35u, spv::FunctionControlMaskNone, 11u});
        pushModule.Op(spv::OpFunctionParameter, {4u, 36u});
        pushModule.Op(spv::OpFunctionParameter, {3u, 37u});
        pushModule.Op(spv::OpLabel, {38u});
        pushModule.Op(spv::OpUConvert, {4u, 50u, 37u});
        pushModule.Op(spv::OpIAdd, {4u, 51u, 36u, 50u});
        pushModule.Op(spv::OpFunctionCall, {4u, 52u, 30u, 51u, 37u});
        pushModule.Op(spv::OpConvertUToPtr, {9u, 53u, 52u});
        pushModule.Op(spv::OpStore, {53u, 37u});
        pushModule.Op(spv::OpReturn, {});
        pushModule.Op(spv::OpFunctionEnd, {});
        pushModule.Op(spv::OpFunction, {1u, 40u, spv::FunctionControlMaskNone, 2u});
        pushModule.Op(spv::OpLabel, {41u});
        pushModule.Op(spv::OpAccessChain, {8u, 60u, 17u, 12u, 12u});
        pushModule.Op(spv::OpLoad, {3u, 61u, 60u});
        pushModule.Op(spv::OpAccessChain, {8u, 62u, 17u, 12u, 13u});
        pushModule.Op(spv::OpLoad, {3u, 63u, 62u});
        pushModule.Op(spv::OpBitFieldUExtract, {3u, 64u, 63u, 12u, 14u});
        pushModule.Op(spv::OpUConvert, {4u, 65u, 64u});
        pushModule.Op(spv::OpShiftLeftLogical, {4u, 66u, 65u, 15u});
        pushModule.Op(spv::OpUConvert, {4u, 67u, 61u});
        pushModule.Op(spv::OpBitwiseOr, {4u, 68u, 67u, 66u});
        pushModule.Op(spv::OpFunctionCall, {1u, 69u, 35u, 68u, 12u});
        pushModule.Op(spv::OpReturn, {});
        pushModule.Op(spv::OpFunctionEnd, {});
        const std::array<KnownBufferGuestBase, 1> vsharpBase{{{0u, false, false, 0u, 1u}}};
        const auto vsharpAttributed = SpirvAnalyzeKnownBuffers(pushModule.words, 8u, 1u, vsharpBase);
        AgcDriver::Graphics::Require(vsharpAttributed.writeOnlyMask == 1ull && !vsharpAttributed.unattributedRead && !vsharpAttributed.unattributedStore && vsharpAttributed.hasPhysicalPointers && vsharpAttributed.readMask == 0ull && vsharpAttributed.storedMask == 1ull, "push-constant V# store helper was not attributed to knownBuffer 0");
        const auto vsharpUnattributed = SpirvAnalyzeKnownBuffers(pushModule.words, 8u, 1u);
        AgcDriver::Graphics::Require(vsharpUnattributed.unattributedStore && !vsharpUnattributed.unattributedRead, "push-constant store without guestBase metadata was not flagged unattributedStore");

        ScanWords fragModule{{spv::MagicNumber, 0x00010500u, 0u, 200u, 0u}};
        fragModule.Op(spv::OpCapability, {spv::CapabilityShader});
        fragModule.Op(spv::OpCapability, {spv::CapabilityInt64});
        fragModule.Op(spv::OpCapability, {spv::CapabilityPhysicalStorageBufferAddresses});
        fragModule.Op(spv::OpMemoryModel, {spv::AddressingModelPhysicalStorageBuffer64, spv::MemoryModelGLSL450});
        fragModule.OpString(spv::OpEntryPoint, {spv::ExecutionModelFragment, 40u}, "main");
        fragModule.Op(spv::OpDecorate, {17u, spv::DecorationDescriptorSet, ShaderRecompiler::RuntimeAbi::FragmentDescriptorSet});
        fragModule.Op(spv::OpDecorate, {17u, spv::DecorationBinding, static_cast<std::uint32_t>(ShaderRecompiler::RuntimeAbi::Binding::Count) + static_cast<std::uint32_t>(ShaderRecompiler::RuntimeAbi::Binding::ShaderData)});
        fragModule.Op(spv::OpTypeVoid, {1u});
        fragModule.Op(spv::OpTypeFunction, {2u, 1u});
        fragModule.Op(spv::OpTypeInt, {3u, 32u, 0u});
        fragModule.Op(spv::OpTypeInt, {4u, 64u, 0u});
        fragModule.Op(spv::OpTypeRuntimeArray, {5u, 3u});
        fragModule.Op(spv::OpTypeStruct, {6u, 5u});
        fragModule.Op(spv::OpTypePointer, {7u, spv::StorageClassStorageBuffer, 6u});
        fragModule.Op(spv::OpTypePointer, {8u, spv::StorageClassStorageBuffer, 3u});
        fragModule.Op(spv::OpTypePointer, {9u, spv::StorageClassPhysicalStorageBuffer, 3u});
        fragModule.Op(spv::OpConstant, {3u, 12u, 0u});
        fragModule.Op(spv::OpConstant, {3u, 13u, 37u});
        fragModule.Op(spv::OpConstant, {3u, 14u, 38u});
        fragModule.Op(spv::OpConstant, {4u, 15u, 32u, 0u});
        fragModule.Op(spv::OpVariable, {7u, 17u, spv::StorageClassStorageBuffer});
        fragModule.Op(spv::OpFunction, {1u, 35u, spv::FunctionControlMaskNone, 2u});
        fragModule.Op(spv::OpLabel, {36u});
        fragModule.Op(spv::OpAccessChain, {8u, 50u, 17u, 12u, 13u});
        fragModule.Op(spv::OpLoad, {3u, 51u, 50u});
        fragModule.Op(spv::OpUConvert, {4u, 52u, 51u});
        fragModule.Op(spv::OpAccessChain, {8u, 53u, 17u, 12u, 14u});
        fragModule.Op(spv::OpLoad, {3u, 54u, 53u});
        fragModule.Op(spv::OpUConvert, {4u, 55u, 54u});
        fragModule.Op(spv::OpShiftLeftLogical, {4u, 56u, 55u, 15u});
        fragModule.Op(spv::OpBitwiseOr, {4u, 57u, 52u, 56u});
        fragModule.Op(spv::OpConvertUToPtr, {9u, 58u, 57u});
        fragModule.Op(spv::OpLoad, {3u, 59u, 58u});
        fragModule.Op(spv::OpReturn, {});
        fragModule.Op(spv::OpFunctionEnd, {});
        fragModule.Op(spv::OpFunction, {1u, 40u, spv::FunctionControlMaskNone, 2u});
        fragModule.Op(spv::OpLabel, {41u});
        fragModule.Op(spv::OpFunctionCall, {1u, 60u, 35u});
        fragModule.Op(spv::OpReturn, {});
        fragModule.Op(spv::OpFunctionEnd, {});
        const auto fragAttributed = SpirvAnalyzeKnownBuffers(fragModule.words, 37u, 1u);
        AgcDriver::Graphics::Require(!fragAttributed.unattributedRead && !fragAttributed.unattributedStore && fragAttributed.writeOnlyMask == 0ull && fragAttributed.hasPhysicalPointers && fragAttributed.readMask == 1ull && fragAttributed.storedMask == 0ull, "outlined fragment helper reading knownBuffer anchor from shader_data was flagged unattributed");
        ScanWords noPhysModule{{spv::MagicNumber, 0x00010500u, 0u, 16u, 0u}};
        noPhysModule.Op(spv::OpCapability, {spv::CapabilityShader});
        noPhysModule.Op(spv::OpMemoryModel, {spv::AddressingModelLogical, spv::MemoryModelGLSL450});
        noPhysModule.OpString(spv::OpEntryPoint, {spv::ExecutionModelGLCompute, 4u}, "main");
        noPhysModule.Op(spv::OpTypeVoid, {1u});
        noPhysModule.Op(spv::OpTypeFunction, {2u, 1u});
        noPhysModule.Op(spv::OpFunction, {1u, 4u, spv::FunctionControlMaskNone, 2u});
        noPhysModule.Op(spv::OpLabel, {5u});
        noPhysModule.Op(spv::OpReturn, {});
        noPhysModule.Op(spv::OpFunctionEnd, {});
        const auto noPhysAnalysis = SpirvAnalyzeKnownBuffers(noPhysModule.words, 0u, 2u);
        AgcDriver::Graphics::Require(!noPhysAnalysis.hasPhysicalPointers && !noPhysAnalysis.unattributedRead && !noPhysAnalysis.unattributedStore && noPhysAnalysis.readMask == 0ull && noPhysAnalysis.storedMask == 0ull, "module without PhysicalStorageBuffer pointers reported physical pointers or BDA access");
        const auto fragWrongOffset = SpirvAnalyzeKnownBuffers(fragModule.words, 45u, 1u);
        AgcDriver::Graphics::Require(fragWrongOffset.unattributedRead && !fragWrongOffset.unattributedStore, "outlined fragment helper reading unknown shader_data dword was not flagged unattributedRead");

        ScanWords knownFmtModule{{spv::MagicNumber, 0x00010500u, 0u, 200u, 0u}};
        knownFmtModule.Op(spv::OpCapability, {spv::CapabilityShader});
        knownFmtModule.Op(spv::OpCapability, {spv::CapabilityInt64});
        knownFmtModule.Op(spv::OpCapability, {spv::CapabilityPhysicalStorageBufferAddresses});
        knownFmtModule.Op(spv::OpMemoryModel, {spv::AddressingModelPhysicalStorageBuffer64, spv::MemoryModelGLSL450});
        knownFmtModule.OpString(spv::OpEntryPoint, {spv::ExecutionModelGLCompute, 40u}, "main");
        knownFmtModule.OpString(spv::OpName, {30u}, "get_bda_pointer");
        knownFmtModule.OpString(spv::OpName, {35u}, "load_known_formatted_gpu_buffer_x1");
        knownFmtModule.Op(spv::OpDecorate, {17u, spv::DecorationDescriptorSet, ShaderRecompiler::RuntimeAbi::DescriptorSet});
        knownFmtModule.Op(spv::OpDecorate, {17u, spv::DecorationBinding, static_cast<std::uint32_t>(ShaderRecompiler::RuntimeAbi::Binding::ShaderData)});
        knownFmtModule.Op(spv::OpTypeVoid, {1u});
        knownFmtModule.Op(spv::OpTypeFunction, {2u, 1u});
        knownFmtModule.Op(spv::OpTypeInt, {3u, 32u, 0u});
        knownFmtModule.Op(spv::OpTypeInt, {4u, 64u, 0u});
        knownFmtModule.Op(spv::OpTypeBool, {10u});
        knownFmtModule.Op(spv::OpTypeRuntimeArray, {5u, 3u});
        knownFmtModule.Op(spv::OpTypeStruct, {6u, 5u});
        knownFmtModule.Op(spv::OpTypePointer, {7u, spv::StorageClassStorageBuffer, 6u});
        knownFmtModule.Op(spv::OpTypePointer, {8u, spv::StorageClassStorageBuffer, 3u});
        knownFmtModule.Op(spv::OpTypePointer, {9u, spv::StorageClassPhysicalStorageBuffer, 3u});
        knownFmtModule.Op(spv::OpTypeFunction, {20u, 4u, 4u});
        knownFmtModule.Op(spv::OpTypeFunction, {21u, 3u, 4u, 3u, 3u, 3u, 10u, 3u, 10u, 3u, 3u, 3u, 4u, 4u});
        knownFmtModule.Op(spv::OpConstant, {3u, 12u, 0u});
        knownFmtModule.Op(spv::OpConstant, {3u, 13u, 20u});
        knownFmtModule.Op(spv::OpConstant, {3u, 14u, 21u});
        knownFmtModule.Op(spv::OpConstant, {4u, 15u, 32u, 0u});
        knownFmtModule.Op(spv::OpConstant, {4u, 16u, 0u, 0u});
        knownFmtModule.Op(spv::OpConstantFalse, {10u, 18u});
        knownFmtModule.Op(spv::OpVariable, {7u, 17u, spv::StorageClassStorageBuffer});
        knownFmtModule.Op(spv::OpFunction, {4u, 30u, spv::FunctionControlMaskNone, 20u});
        knownFmtModule.Op(spv::OpFunctionParameter, {4u, 31u});
        knownFmtModule.Op(spv::OpLabel, {32u});
        knownFmtModule.Op(spv::OpReturnValue, {31u});
        knownFmtModule.Op(spv::OpFunctionEnd, {});
        knownFmtModule.Op(spv::OpFunction, {3u, 35u, spv::FunctionControlMaskNone, 21u});
        knownFmtModule.Op(spv::OpFunctionParameter, {4u, 36u});
        knownFmtModule.Op(spv::OpFunctionParameter, {3u, 80u});
        knownFmtModule.Op(spv::OpFunctionParameter, {3u, 81u});
        knownFmtModule.Op(spv::OpFunctionParameter, {3u, 82u});
        knownFmtModule.Op(spv::OpFunctionParameter, {10u, 83u});
        knownFmtModule.Op(spv::OpFunctionParameter, {3u, 84u});
        knownFmtModule.Op(spv::OpFunctionParameter, {10u, 85u});
        knownFmtModule.Op(spv::OpFunctionParameter, {3u, 86u});
        knownFmtModule.Op(spv::OpFunctionParameter, {3u, 87u});
        knownFmtModule.Op(spv::OpFunctionParameter, {3u, 88u});
        knownFmtModule.Op(spv::OpFunctionParameter, {4u, 37u});
        knownFmtModule.Op(spv::OpFunctionParameter, {4u, 89u});
        knownFmtModule.Op(spv::OpLabel, {38u});
        knownFmtModule.Op(spv::OpISub, {4u, 70u, 36u, 36u});
        knownFmtModule.Op(spv::OpUConvert, {3u, 71u, 70u});
        knownFmtModule.Op(spv::OpUConvert, {4u, 72u, 71u});
        knownFmtModule.Op(spv::OpIAdd, {4u, 73u, 37u, 72u});
        knownFmtModule.Op(spv::OpINotEqual, {10u, 50u, 37u, 16u});
        knownFmtModule.Op(spv::OpSelectionMerge, {53u, spv::SelectionControlMaskNone});
        knownFmtModule.Op(spv::OpBranchConditional, {50u, 51u, 52u});
        knownFmtModule.Op(spv::OpLabel, {51u});
        knownFmtModule.Op(spv::OpConvertUToPtr, {9u, 54u, 73u});
        knownFmtModule.Op(spv::OpLoad, {3u, 55u, 54u});
        knownFmtModule.Op(spv::OpBranch, {53u});
        knownFmtModule.Op(spv::OpLabel, {52u});
        knownFmtModule.Op(spv::OpFunctionCall, {4u, 56u, 30u, 36u});
        knownFmtModule.Op(spv::OpConvertUToPtr, {9u, 57u, 56u});
        knownFmtModule.Op(spv::OpLoad, {3u, 58u, 57u});
        knownFmtModule.Op(spv::OpBranch, {53u});
        knownFmtModule.Op(spv::OpLabel, {53u});
        knownFmtModule.Op(spv::OpPhi, {3u, 59u, 55u, 51u, 58u, 52u});
        knownFmtModule.Op(spv::OpReturnValue, {59u});
        knownFmtModule.Op(spv::OpFunctionEnd, {});
        knownFmtModule.Op(spv::OpFunction, {1u, 40u, spv::FunctionControlMaskNone, 2u});
        knownFmtModule.Op(spv::OpLabel, {41u});
        knownFmtModule.Op(spv::OpAccessChain, {8u, 60u, 17u, 12u, 13u});
        knownFmtModule.Op(spv::OpLoad, {3u, 61u, 60u});
        knownFmtModule.Op(spv::OpUConvert, {4u, 62u, 61u});
        knownFmtModule.Op(spv::OpAccessChain, {8u, 63u, 17u, 12u, 14u});
        knownFmtModule.Op(spv::OpLoad, {3u, 64u, 63u});
        knownFmtModule.Op(spv::OpUConvert, {4u, 65u, 64u});
        knownFmtModule.Op(spv::OpShiftLeftLogical, {4u, 66u, 65u, 15u});
        knownFmtModule.Op(spv::OpBitwiseOr, {4u, 67u, 62u, 66u});
        knownFmtModule.Op(spv::OpFunctionCall, {3u, 68u, 35u, 15u, 12u, 12u, 12u, 18u, 12u, 18u, 12u, 12u, 12u, 67u, 15u});
        knownFmtModule.Op(spv::OpReturn, {});
        knownFmtModule.Op(spv::OpFunctionEnd, {});
        const auto knownFmtAnalysis = SpirvAnalyzeKnownBuffers(knownFmtModule.words, 20u, 1u);
        AgcDriver::Graphics::Require(!knownFmtAnalysis.unattributedRead && !knownFmtAnalysis.unattributedStore && !knownFmtAnalysis.bindlessDescriptorRead && knownFmtAnalysis.readMask == 1ull && knownFmtAnalysis.storedMask == 0ull, "known formatted helper anchor fallback was flagged unattributed");

        ScanWords genericHelperNullBranch{{spv::MagicNumber, 0x00010500u, 0u, 200u, 0u}};
        genericHelperNullBranch.Op(spv::OpCapability, {spv::CapabilityShader});
        genericHelperNullBranch.Op(spv::OpCapability, {spv::CapabilityInt64});
        genericHelperNullBranch.Op(spv::OpCapability, {spv::CapabilityPhysicalStorageBufferAddresses});
        genericHelperNullBranch.Op(spv::OpMemoryModel, {spv::AddressingModelPhysicalStorageBuffer64, spv::MemoryModelGLSL450});
        genericHelperNullBranch.OpString(spv::OpEntryPoint, {spv::ExecutionModelGLCompute, 40u}, "main");
        genericHelperNullBranch.OpString(spv::OpName, {30u}, "get_bda_pointer");
        genericHelperNullBranch.OpString(spv::OpName, {35u}, "outlined_helper");
        genericHelperNullBranch.Op(spv::OpDecorate, {17u, spv::DecorationDescriptorSet, ShaderRecompiler::RuntimeAbi::DescriptorSet});
        genericHelperNullBranch.Op(spv::OpDecorate, {17u, spv::DecorationBinding, static_cast<std::uint32_t>(ShaderRecompiler::RuntimeAbi::Binding::ShaderData)});
        genericHelperNullBranch.Op(spv::OpTypeVoid, {1u});
        genericHelperNullBranch.Op(spv::OpTypeFunction, {2u, 1u});
        genericHelperNullBranch.Op(spv::OpTypeInt, {3u, 32u, 0u});
        genericHelperNullBranch.Op(spv::OpTypeInt, {4u, 64u, 0u});
        genericHelperNullBranch.Op(spv::OpTypeBool, {10u});
        genericHelperNullBranch.Op(spv::OpTypeRuntimeArray, {5u, 3u});
        genericHelperNullBranch.Op(spv::OpTypeStruct, {6u, 5u});
        genericHelperNullBranch.Op(spv::OpTypePointer, {7u, spv::StorageClassStorageBuffer, 6u});
        genericHelperNullBranch.Op(spv::OpTypePointer, {8u, spv::StorageClassStorageBuffer, 3u});
        genericHelperNullBranch.Op(spv::OpTypePointer, {9u, spv::StorageClassPhysicalStorageBuffer, 3u});
        genericHelperNullBranch.Op(spv::OpTypeFunction, {20u, 4u, 4u});
        genericHelperNullBranch.Op(spv::OpTypeFunction, {21u, 3u, 4u, 4u});
        genericHelperNullBranch.Op(spv::OpConstant, {3u, 12u, 0u});
        genericHelperNullBranch.Op(spv::OpConstant, {3u, 13u, 20u});
        genericHelperNullBranch.Op(spv::OpConstant, {3u, 14u, 21u});
        genericHelperNullBranch.Op(spv::OpConstant, {4u, 15u, 32u, 0u});
        genericHelperNullBranch.Op(spv::OpConstant, {4u, 16u, 0u, 0u});
        genericHelperNullBranch.Op(spv::OpVariable, {7u, 17u, spv::StorageClassStorageBuffer});
        genericHelperNullBranch.Op(spv::OpFunction, {4u, 30u, spv::FunctionControlMaskNone, 20u});
        genericHelperNullBranch.Op(spv::OpFunctionParameter, {4u, 31u});
        genericHelperNullBranch.Op(spv::OpLabel, {32u});
        genericHelperNullBranch.Op(spv::OpReturnValue, {31u});
        genericHelperNullBranch.Op(spv::OpFunctionEnd, {});
        genericHelperNullBranch.Op(spv::OpFunction, {3u, 35u, spv::FunctionControlMaskNone, 21u});
        genericHelperNullBranch.Op(spv::OpFunctionParameter, {4u, 36u});
        genericHelperNullBranch.Op(spv::OpFunctionParameter, {4u, 37u});
        genericHelperNullBranch.Op(spv::OpLabel, {38u});
        genericHelperNullBranch.Op(spv::OpINotEqual, {10u, 50u, 37u, 16u});
        genericHelperNullBranch.Op(spv::OpSelectionMerge, {53u, spv::SelectionControlMaskNone});
        genericHelperNullBranch.Op(spv::OpBranchConditional, {50u, 51u, 52u});
        genericHelperNullBranch.Op(spv::OpLabel, {51u});
        genericHelperNullBranch.Op(spv::OpBranch, {53u});
        genericHelperNullBranch.Op(spv::OpLabel, {52u});
        genericHelperNullBranch.Op(spv::OpFunctionCall, {4u, 56u, 30u, 15u});
        genericHelperNullBranch.Op(spv::OpConvertUToPtr, {9u, 57u, 56u});
        genericHelperNullBranch.Op(spv::OpLoad, {3u, 58u, 57u});
        genericHelperNullBranch.Op(spv::OpBranch, {53u});
        genericHelperNullBranch.Op(spv::OpLabel, {53u});
        genericHelperNullBranch.Op(spv::OpReturnValue, {12u});
        genericHelperNullBranch.Op(spv::OpFunctionEnd, {});
        genericHelperNullBranch.Op(spv::OpFunction, {1u, 40u, spv::FunctionControlMaskNone, 2u});
        genericHelperNullBranch.Op(spv::OpLabel, {41u});
        genericHelperNullBranch.Op(spv::OpAccessChain, {8u, 60u, 17u, 12u, 13u});
        genericHelperNullBranch.Op(spv::OpLoad, {3u, 61u, 60u});
        genericHelperNullBranch.Op(spv::OpUConvert, {4u, 62u, 61u});
        genericHelperNullBranch.Op(spv::OpAccessChain, {8u, 63u, 17u, 12u, 14u});
        genericHelperNullBranch.Op(spv::OpLoad, {3u, 64u, 63u});
        genericHelperNullBranch.Op(spv::OpUConvert, {4u, 65u, 64u});
        genericHelperNullBranch.Op(spv::OpShiftLeftLogical, {4u, 66u, 65u, 15u});
        genericHelperNullBranch.Op(spv::OpBitwiseOr, {4u, 67u, 62u, 66u});
        genericHelperNullBranch.Op(spv::OpFunctionCall, {3u, 68u, 35u, 15u, 67u});
        genericHelperNullBranch.Op(spv::OpReturn, {});
        genericHelperNullBranch.Op(spv::OpFunctionEnd, {});
        const auto genericHelperAnalysis = SpirvAnalyzeKnownBuffers(genericHelperNullBranch.words, 20u, 1u);
        AgcDriver::Graphics::Require(genericHelperAnalysis.unattributedRead, "generic helper null-param branch swallowed an unattributed BDA read");

        ScanWords guestPtrNullBranch{{spv::MagicNumber, 0x00010500u, 0u, 200u, 0u}};
        guestPtrNullBranch.Op(spv::OpCapability, {spv::CapabilityShader});
        guestPtrNullBranch.Op(spv::OpCapability, {spv::CapabilityInt64});
        guestPtrNullBranch.Op(spv::OpCapability, {spv::CapabilityPhysicalStorageBufferAddresses});
        guestPtrNullBranch.Op(spv::OpMemoryModel, {spv::AddressingModelPhysicalStorageBuffer64, spv::MemoryModelGLSL450});
        guestPtrNullBranch.OpString(spv::OpEntryPoint, {spv::ExecutionModelGLCompute, 40u}, "main");
        guestPtrNullBranch.OpString(spv::OpName, {30u}, "get_bda_pointer");
        guestPtrNullBranch.Op(spv::OpDecorate, {17u, spv::DecorationDescriptorSet, ShaderRecompiler::RuntimeAbi::DescriptorSet});
        guestPtrNullBranch.Op(spv::OpDecorate, {17u, spv::DecorationBinding, static_cast<std::uint32_t>(ShaderRecompiler::RuntimeAbi::Binding::ShaderData)});
        guestPtrNullBranch.Op(spv::OpTypeVoid, {1u});
        guestPtrNullBranch.Op(spv::OpTypeFunction, {2u, 1u});
        guestPtrNullBranch.Op(spv::OpTypeInt, {3u, 32u, 0u});
        guestPtrNullBranch.Op(spv::OpTypeInt, {4u, 64u, 0u});
        guestPtrNullBranch.Op(spv::OpTypeBool, {10u});
        guestPtrNullBranch.Op(spv::OpTypeRuntimeArray, {5u, 3u});
        guestPtrNullBranch.Op(spv::OpTypeStruct, {6u, 5u});
        guestPtrNullBranch.Op(spv::OpTypePointer, {7u, spv::StorageClassStorageBuffer, 6u});
        guestPtrNullBranch.Op(spv::OpTypePointer, {8u, spv::StorageClassStorageBuffer, 3u});
        guestPtrNullBranch.Op(spv::OpTypePointer, {9u, spv::StorageClassPhysicalStorageBuffer, 3u});
        guestPtrNullBranch.Op(spv::OpTypeFunction, {20u, 4u, 4u});
        guestPtrNullBranch.Op(spv::OpConstant, {3u, 12u, 0u});
        guestPtrNullBranch.Op(spv::OpConstant, {3u, 13u, 4u});
        guestPtrNullBranch.Op(spv::OpConstant, {3u, 14u, 5u});
        guestPtrNullBranch.Op(spv::OpConstant, {4u, 15u, 32u, 0u});
        guestPtrNullBranch.Op(spv::OpConstant, {4u, 16u, 0u, 0u});
        guestPtrNullBranch.Op(spv::OpVariable, {7u, 17u, spv::StorageClassStorageBuffer});
        guestPtrNullBranch.Op(spv::OpFunction, {4u, 30u, spv::FunctionControlMaskNone, 20u});
        guestPtrNullBranch.Op(spv::OpFunctionParameter, {4u, 31u});
        guestPtrNullBranch.Op(spv::OpLabel, {32u});
        guestPtrNullBranch.Op(spv::OpReturnValue, {31u});
        guestPtrNullBranch.Op(spv::OpFunctionEnd, {});
        guestPtrNullBranch.Op(spv::OpFunction, {1u, 40u, spv::FunctionControlMaskNone, 2u});
        guestPtrNullBranch.Op(spv::OpLabel, {41u});
        guestPtrNullBranch.Op(spv::OpAccessChain, {8u, 60u, 17u, 12u, 13u});
        guestPtrNullBranch.Op(spv::OpLoad, {3u, 61u, 60u});
        guestPtrNullBranch.Op(spv::OpUConvert, {4u, 62u, 61u});
        guestPtrNullBranch.Op(spv::OpAccessChain, {8u, 63u, 17u, 12u, 14u});
        guestPtrNullBranch.Op(spv::OpLoad, {3u, 64u, 63u});
        guestPtrNullBranch.Op(spv::OpUConvert, {4u, 65u, 64u});
        guestPtrNullBranch.Op(spv::OpShiftLeftLogical, {4u, 66u, 65u, 15u});
        guestPtrNullBranch.Op(spv::OpBitwiseOr, {4u, 67u, 62u, 66u});
        guestPtrNullBranch.Op(spv::OpIEqual, {10u, 50u, 67u, 16u});
        guestPtrNullBranch.Op(spv::OpSelectionMerge, {53u, spv::SelectionControlMaskNone});
        guestPtrNullBranch.Op(spv::OpBranchConditional, {50u, 51u, 52u});
        guestPtrNullBranch.Op(spv::OpLabel, {51u});
        guestPtrNullBranch.Op(spv::OpFunctionCall, {4u, 56u, 30u, 15u});
        guestPtrNullBranch.Op(spv::OpConvertUToPtr, {9u, 57u, 56u});
        guestPtrNullBranch.Op(spv::OpLoad, {3u, 58u, 57u});
        guestPtrNullBranch.Op(spv::OpBranch, {53u});
        guestPtrNullBranch.Op(spv::OpLabel, {52u});
        guestPtrNullBranch.Op(spv::OpBranch, {53u});
        guestPtrNullBranch.Op(spv::OpLabel, {53u});
        guestPtrNullBranch.Op(spv::OpReturn, {});
        guestPtrNullBranch.Op(spv::OpFunctionEnd, {});
        const std::array<AgcDriver::Unified::KnownBufferGuestBase, 1> guestNullBases{{{0u, false, true, 4u, 5u}}};
        const auto guestPtrNullAnalysis = SpirvAnalyzeKnownBuffers(guestPtrNullBranch.words, 20u, 1u, guestNullBases);
        AgcDriver::Graphics::Require(guestPtrNullAnalysis.unattributedRead, "entry-point guest-pointer null check swallowed an unattributed BDA read");

        ScanWords bindlessModule{{spv::MagicNumber, 0x00010500u, 0u, 100u, 0u}};
        bindlessModule.Op(spv::OpCapability, {spv::CapabilityShader});
        bindlessModule.Op(spv::OpCapability, {spv::CapabilityInt64});
        bindlessModule.Op(spv::OpCapability, {spv::CapabilityPhysicalStorageBufferAddresses});
        bindlessModule.Op(spv::OpMemoryModel, {spv::AddressingModelPhysicalStorageBuffer64, spv::MemoryModelGLSL450});
        bindlessModule.OpString(spv::OpEntryPoint, {spv::ExecutionModelGLCompute, 40u}, "main");
        bindlessModule.OpString(spv::OpName, {30u}, "probe_bda_pointer");
        bindlessModule.OpString(spv::OpName, {35u}, "bindless_probe");
        bindlessModule.Op(spv::OpTypeVoid, {1u});
        bindlessModule.Op(spv::OpTypeFunction, {2u, 1u});
        bindlessModule.Op(spv::OpTypeInt, {3u, 32u, 0u});
        bindlessModule.Op(spv::OpTypeInt, {4u, 64u, 0u});
        bindlessModule.Op(spv::OpTypePointer, {9u, spv::StorageClassPhysicalStorageBuffer, 3u});
        bindlessModule.Op(spv::OpTypeFunction, {20u, 4u, 4u});
        bindlessModule.Op(spv::OpTypeFunction, {21u, 3u, 4u});
        bindlessModule.Op(spv::OpConstant, {4u, 15u, 4096u, 0u});
        bindlessModule.Op(spv::OpFunction, {4u, 30u, spv::FunctionControlMaskNone, 20u});
        bindlessModule.Op(spv::OpFunctionParameter, {4u, 31u});
        bindlessModule.Op(spv::OpLabel, {32u});
        bindlessModule.Op(spv::OpReturnValue, {31u});
        bindlessModule.Op(spv::OpFunctionEnd, {});
        bindlessModule.Op(spv::OpFunction, {3u, 35u, spv::FunctionControlMaskNone, 21u});
        bindlessModule.Op(spv::OpFunctionParameter, {4u, 36u});
        bindlessModule.Op(spv::OpLabel, {38u});
        bindlessModule.Op(spv::OpFunctionCall, {4u, 50u, 30u, 36u});
        bindlessModule.Op(spv::OpConvertUToPtr, {9u, 51u, 50u});
        bindlessModule.Op(spv::OpLoad, {3u, 52u, 51u});
        bindlessModule.Op(spv::OpReturnValue, {52u});
        bindlessModule.Op(spv::OpFunctionEnd, {});
        bindlessModule.Op(spv::OpFunction, {1u, 40u, spv::FunctionControlMaskNone, 2u});
        bindlessModule.Op(spv::OpLabel, {41u});
        bindlessModule.Op(spv::OpFunctionCall, {3u, 60u, 35u, 15u});
        bindlessModule.Op(spv::OpReturn, {});
        bindlessModule.Op(spv::OpFunctionEnd, {});
        const auto bindlessAnalysis = SpirvAnalyzeKnownBuffers(bindlessModule.words, 0u, 0u);
        AgcDriver::Graphics::Require(!bindlessAnalysis.unattributedRead && !bindlessAnalysis.unattributedStore && bindlessAnalysis.bindlessDescriptorRead && bindlessAnalysis.writeOnlyMask == 0ull, "bindless_probe descriptor read was not classified separately from unattributed data reads");

        ScanWords directHeapBindless{{spv::MagicNumber, 0x00010500u, 0u, 150u, 0u}};
        directHeapBindless.Op(spv::OpCapability, {spv::CapabilityShader});
        directHeapBindless.Op(spv::OpCapability, {spv::CapabilityInt64});
        directHeapBindless.Op(spv::OpCapability, {spv::CapabilityPhysicalStorageBufferAddresses});
        directHeapBindless.Op(spv::OpMemoryModel, {spv::AddressingModelPhysicalStorageBuffer64, spv::MemoryModelGLSL450});
        directHeapBindless.OpString(spv::OpEntryPoint, {spv::ExecutionModelGLCompute, 40u}, "main");
        directHeapBindless.OpString(spv::OpName, {30u}, "probe_bda_pointer");
        directHeapBindless.OpString(spv::OpName, {35u}, "bindless_lookup");
        directHeapBindless.Op(spv::OpDecorate, {17u, spv::DecorationDescriptorSet, ShaderRecompiler::RuntimeAbi::DirectHeapSet});
        directHeapBindless.Op(spv::OpDecorate, {17u, spv::DecorationBinding, ShaderRecompiler::RuntimeAbi::DirectHeapImageTableBinding});
        directHeapBindless.Op(spv::OpDecorate, {18u, spv::DecorationDescriptorSet, ShaderRecompiler::RuntimeAbi::DescriptorSet});
        directHeapBindless.Op(spv::OpDecorate, {18u, spv::DecorationBinding, static_cast<std::uint32_t>(ShaderRecompiler::RuntimeAbi::Binding::ShaderData)});
        directHeapBindless.Op(spv::OpTypeVoid, {1u});
        directHeapBindless.Op(spv::OpTypeFunction, {2u, 1u});
        directHeapBindless.Op(spv::OpTypeInt, {3u, 32u, 0u});
        directHeapBindless.Op(spv::OpTypeInt, {4u, 64u, 0u});
        directHeapBindless.Op(spv::OpTypeRuntimeArray, {5u, 3u});
        directHeapBindless.Op(spv::OpTypeStruct, {6u, 5u});
        directHeapBindless.Op(spv::OpTypePointer, {7u, spv::StorageClassStorageBuffer, 6u});
        directHeapBindless.Op(spv::OpTypePointer, {8u, spv::StorageClassStorageBuffer, 3u});
        directHeapBindless.Op(spv::OpTypePointer, {9u, spv::StorageClassPhysicalStorageBuffer, 3u});
        directHeapBindless.Op(spv::OpTypeFunction, {20u, 4u, 4u});
        directHeapBindless.Op(spv::OpTypeFunction, {21u, 3u, 4u});
        directHeapBindless.Op(spv::OpConstant, {3u, 12u, 0u});
        directHeapBindless.Op(spv::OpConstant, {3u, 13u, 1u});
        directHeapBindless.Op(spv::OpConstant, {3u, 14u, 4u});
        directHeapBindless.Op(spv::OpConstant, {4u, 15u, 32u, 0u});
        directHeapBindless.Op(spv::OpConstant, {4u, 16u, 0xffffffffu, 0xffffu});
        directHeapBindless.Op(spv::OpVariable, {7u, 17u, spv::StorageClassStorageBuffer});
        directHeapBindless.Op(spv::OpVariable, {7u, 18u, spv::StorageClassStorageBuffer});
        directHeapBindless.Op(spv::OpFunction, {4u, 30u, spv::FunctionControlMaskNone, 20u});
        directHeapBindless.Op(spv::OpFunctionParameter, {4u, 31u});
        directHeapBindless.Op(spv::OpLabel, {32u});
        directHeapBindless.Op(spv::OpReturnValue, {31u});
        directHeapBindless.Op(spv::OpFunctionEnd, {});
        directHeapBindless.Op(spv::OpFunction, {3u, 35u, spv::FunctionControlMaskNone, 21u});
        directHeapBindless.Op(spv::OpFunctionParameter, {4u, 36u});
        directHeapBindless.Op(spv::OpLabel, {38u});
        directHeapBindless.Op(spv::OpAccessChain, {8u, 70u, 17u, 12u, 12u});
        directHeapBindless.Op(spv::OpLoad, {3u, 71u, 70u});
        directHeapBindless.Op(spv::OpUConvert, {4u, 72u, 71u});
        directHeapBindless.Op(spv::OpAccessChain, {8u, 73u, 17u, 12u, 13u});
        directHeapBindless.Op(spv::OpLoad, {3u, 74u, 73u});
        directHeapBindless.Op(spv::OpUConvert, {4u, 75u, 74u});
        directHeapBindless.Op(spv::OpShiftLeftLogical, {4u, 76u, 75u, 15u});
        directHeapBindless.Op(spv::OpBitwiseOr, {4u, 77u, 72u, 76u});
        directHeapBindless.Op(spv::OpIAdd, {4u, 78u, 77u, 15u});
        directHeapBindless.Op(spv::OpConvertUToPtr, {9u, 79u, 78u});
        directHeapBindless.Op(spv::OpStore, {79u, 13u});
        directHeapBindless.Op(spv::OpFunctionCall, {4u, 50u, 30u, 36u});
        directHeapBindless.Op(spv::OpConvertUToPtr, {9u, 51u, 50u});
        directHeapBindless.Op(spv::OpLoad, {3u, 52u, 51u});
        directHeapBindless.Op(spv::OpReturnValue, {52u});
        directHeapBindless.Op(spv::OpFunctionEnd, {});
        directHeapBindless.Op(spv::OpFunction, {1u, 40u, spv::FunctionControlMaskNone, 2u});
        directHeapBindless.Op(spv::OpLabel, {41u});
        directHeapBindless.Op(spv::OpAccessChain, {8u, 80u, 18u, 12u, 12u});
        directHeapBindless.Op(spv::OpLoad, {3u, 81u, 80u});
        directHeapBindless.Op(spv::OpUConvert, {4u, 82u, 81u});
        directHeapBindless.Op(spv::OpAccessChain, {8u, 83u, 18u, 12u, 13u});
        directHeapBindless.Op(spv::OpLoad, {3u, 84u, 83u});
        directHeapBindless.Op(spv::OpUConvert, {4u, 85u, 84u});
        directHeapBindless.Op(spv::OpShiftLeftLogical, {4u, 86u, 85u, 15u});
        directHeapBindless.Op(spv::OpBitwiseOr, {4u, 87u, 82u, 86u});
        directHeapBindless.Op(spv::OpBitwiseAnd, {4u, 88u, 87u, 16u});
        directHeapBindless.Op(spv::OpFunctionCall, {3u, 89u, 35u, 88u});
        directHeapBindless.Op(spv::OpReturn, {});
        directHeapBindless.Op(spv::OpFunctionEnd, {});
        const std::array<AgcDriver::Unified::KnownBufferGuestBase, 1> mask48Bases{{{0u, false, false, 0u, 1u}}};
        const auto directHeapAttributed = SpirvAnalyzeKnownBuffers(directHeapBindless.words, 20u, 1u, mask48Bases);
        AgcDriver::Graphics::Require(!directHeapAttributed.unattributedRead && !directHeapAttributed.unattributedStore && !directHeapAttributed.bindlessDescriptorRead && directHeapAttributed.readMask == 1ull && directHeapAttributed.storedMask == 0ull, "direct-heap bindless_lookup with 48-bit masked guest base was flagged unattributed");
        const auto directHeapBindlessOnly = SpirvAnalyzeKnownBuffers(directHeapBindless.words, 20u, 0u);
        AgcDriver::Graphics::Require(!directHeapBindlessOnly.unattributedRead && !directHeapBindlessOnly.unattributedStore && directHeapBindlessOnly.bindlessDescriptorRead, "direct-heap bindless_lookup header store polluted bindless classification");
    }
    {
        ShaderRecompiler::CompiledShaderInfo compiled{};
        compiled.bindings.userDataRegisters = {2u, 3u, 8u};
        ShaderRecompiler::KnownBuffer udBuffer{};
        udBuffer.source = 0u;
        ShaderRecompiler::KnownBuffer srtBuffer{};
        srtBuffer.source = 1u;
        srtBuffer.written = true;
        ShaderRecompiler::KnownBuffer missingBuffer{};
        missingBuffer.source = 2u;
        compiled.info.knownBuffers = {udBuffer, srtBuffer, missingBuffer};

        ShaderRecompiler::IrResourcePlan plan{};
        plan.descriptorSources.resize(3u);
        plan.descriptorSources[0].dwordCount = 4u;
        plan.descriptorSources[1].dwordCount = 4u;
        plan.descriptorSources[2].dwordCount = 4u;
        plan.srtReads.resize(2u);
        plan.srtReads[0].flatOffset = 10u;
        plan.srtReads[1].flatOffset = 11u;

        auto& compact = plan.compact;
        compact.values.resize(6u);
        compact.values[0].type = ShaderRecompiler::IrType::ScalarReg;
        compact.values[0].registerIndex = 2u;
        compact.values[1].type = ShaderRecompiler::IrType::ScalarReg;
        compact.values[1].registerIndex = 8u;
        compact.values[2].opcode = ShaderRecompiler::IrOpcode::GetUserData;
        compact.values[2].type = ShaderRecompiler::IrType::U32;
        compact.values[2].firstArgument = 0u;
        compact.values[2].argumentCount = 1u;
        compact.values[3].opcode = ShaderRecompiler::IrOpcode::GetUserData;
        compact.values[3].type = ShaderRecompiler::IrType::U32;
        compact.values[3].firstArgument = 1u;
        compact.values[3].argumentCount = 1u;
        compact.values[4].type = ShaderRecompiler::IrType::U32;
        compact.values[5].type = ShaderRecompiler::IrType::U32;
        compact.arguments = {0u, 1u};
        compact.srtReads = {4u, 5u};
        compact.sourceDwords.assign(24u, ShaderRecompiler::CompactResourcePlan::NoValue);
        compact.sourceDwords[0] = 2u;
        compact.sourceDwords[1] = 3u;
        compact.sourceDwords[8] = 4u;
        compact.sourceDwords[9] = 5u;

        const auto bases = AgcDriver::Unified::CollectKnownBufferGuestBases(compiled, &plan);
        AgcDriver::Graphics::Require(bases.size() == 2u, "compact plan known buffer guest bases count");
        AgcDriver::Graphics::Require(bases[0].knownIndex == 0u && !bases[0].flattenedSrt && bases[0].lowDword == 0u && bases[0].highDword == 2u, "compact plan user-data known buffer base");
        AgcDriver::Graphics::Require(bases[1].knownIndex == 1u && bases[1].flattenedSrt && bases[1].lowDword == 10u && bases[1].highDword == 11u, "compact plan SRT known buffer base");
    }
#endif
}
