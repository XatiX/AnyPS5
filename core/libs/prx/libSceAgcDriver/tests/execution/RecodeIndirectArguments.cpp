#include "prx/libSceAgcDriver/Graphics/include/Resources.hpp"
#include "VulkanTestDevice.hpp"
#include <algorithm>
#include <cstdint>
#include <cstring>
#include <iostream>
#include <string>
#include <vector>

#if defined(ANYPS5_UNIFIED)
#include "prx/libSceAgcDriver/Execution/include/GuestMemory.hpp"
#include "prx/libSceAgcDriver/Graphics/include/Recorder.hpp"
#include "prx/libSceAgcDriver/Graphics/include/VertexInput.hpp"
#include "prx/libSceAgcDriver/Unified/include/DrawRecorder.hpp"
#include "prx/libSceAgcDriver/Unified/include/IndirectArguments.hpp"
#include "prx/libSceAgcDriver/Unified/include/VulkanHeap.hpp"
#include "SpirvBackend/SpirvModule.hpp"

namespace AgcDriver {

struct VulkanDeviceTestAccess {
    static Graphics::Context ContextOf(const VulkanDevice& device) { return device.graphicsContext(); }
};

}

namespace {

using namespace AgcDriver::Graphics;
using AgcDriver::Unified::Record::PatchableArguments;
using AgcDriver::Unified::Record::PatchIndirectArguments;
using IndirectDraw = AgcDriver::Pm4::DrawParameters::IndirectDraw;
using Rule = IndirectDraw::Rule;

struct Case {
    const char* name;
    std::uint32_t recordBytes;
    std::uint32_t stride;
    std::uint32_t count;
    Rule vertexRule;
    Rule instanceRule;
};

constexpr std::size_t SourceOffset = 48;
constexpr std::size_t DestinationOffset = 80;
constexpr std::size_t Margin = 64;
constexpr int Untouched = 0xee;

IndirectDraw argumentsOf(const Case& one) {
    IndirectDraw arguments{};
    arguments.recordBytes = one.recordBytes;
    arguments.stride = one.stride;
    arguments.count = one.count;
    arguments.vertexRule = one.vertexRule;
    arguments.instanceRule = one.instanceRule;
    arguments.vertexConstant = 0x11223344u;
    arguments.instanceConstant = 0x55667788u;
    return arguments;
}

void patch(const Context& context, const Case& one) {
    const auto arguments = argumentsOf(one);
    Require(PatchableArguments(arguments), std::string(one.name) + ": refused");
    const auto bytes = static_cast<std::size_t>(arguments.RangeBytes());
    Buffer source(context, SourceOffset + bytes + Margin, VK_BUFFER_USAGE_TRANSFER_SRC_BIT);
    Buffer destination(context, DestinationOffset + bytes + Margin, VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT);
    std::uint32_t state = 0x9e3779b9u;
    for (auto& byte : source.Bytes()) {
        state = state * 1664525u + 1013904223u;
        byte = static_cast<std::byte>(state >> 24u);
    }
    std::memset(destination.Bytes().data(), Untouched, destination.Bytes().size());
    std::vector<std::byte> expected(destination.Bytes().begin(), destination.Bytes().end());
    std::memcpy(expected.data() + DestinationOffset, source.Bytes().data() + SourceOffset, bytes);
    for (std::uint32_t record = 0; record < one.count; ++record) {
        const auto base = DestinationOffset + static_cast<std::size_t>(record) * one.stride;
        if (one.vertexRule == Rule::Constant) std::memcpy(expected.data() + base + arguments.VertexDwordOffset(), &arguments.vertexConstant, 4);
        if (one.instanceRule == Rule::Constant) std::memcpy(expected.data() + base + arguments.InstanceDwordOffset(), &arguments.instanceConstant, 4);
    }
    CommandBatch batch(context);
    PatchIndirectArguments(context, batch.Handle(), arguments, source.Handle(), SourceOffset, destination.Handle(), DestinationOffset);
    RecordMemoryBarrier(context, batch.Handle(), VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_HOST_BIT, VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_HOST_READ_BIT);
    batch.SubmitAndWait();
    std::size_t wrong = 0;
    std::size_t first = expected.size();
    for (std::size_t at = 0; at < expected.size(); ++at) {
        if (destination.Bytes()[at] == expected[at]) continue;
        ++wrong;
        first = std::min(first, at);
    }
    std::cout << one.name << ": " << bytes << " bytes, " << wrong << " wrong" << '\n';
    Require(wrong == 0u, std::string(one.name) + ": " + std::to_string(wrong) + " bytes differ, the first at " + std::to_string(first));
}

void testMeshRestartTableKernel(const Context& context, Recorder& recorder) {
    if (!context.bufferDeviceAddress) return;
    constexpr std::uint32_t Count = 300u;
    for (const std::uint32_t indexSize : {2u, 4u}) {
        for (const std::size_t byteLead : {std::size_t{0}, indexSize == 2u ? std::size_t{2} : std::size_t{0}}) {
            std::vector<std::byte> raw(Count * indexSize);
            for (std::uint32_t pos = 0; pos < Count; ++pos) {
                const bool restart = pos == 0u || pos == 17u || pos == 255u || pos == 256u || pos == 288u;
                if (indexSize == 2u) {
                    const std::uint16_t value = restart ? 0xffffu : static_cast<std::uint16_t>(pos + 10u);
                    std::memcpy(raw.data() + pos * 2u, &value, sizeof(value));
                } else {
                    const std::uint32_t value = restart ? 0xffffffffu : (pos + 10u);
                    std::memcpy(raw.data() + pos * 4u, &value, sizeof(value));
                }
            }
            const auto expected = MeshRestartTable(raw, indexSize);
            Require(expected.size() == Count, "MeshRestartTable expected size mismatch");
            Buffer indices(context, byteLead + raw.size() + 16u, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT);
            std::memset(indices.Bytes().data(), 0, indices.Bytes().size());
            std::memcpy(indices.Bytes().data() + byteLead, raw.data(), raw.size());
            const std::size_t outWords = ShaderRecompiler::MeshRestartTableDword + Count;
            Buffer destination(context, outWords * sizeof(std::uint32_t), VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT | VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT);
            std::memset(destination.Bytes().data(), 0xcc, destination.Bytes().size());
            recorder.OpenBatch();
            Require(recorder.RecordMeshRestartTable(recorder.Commands(), indices.DeviceAddress() + byteLead, destination.DeviceAddress(), Count, indexSize), "RecordMeshRestartTable failed");
            recorder.Sync();
            destination.Invalidate();
            std::vector<std::uint32_t> actual(outWords);
            std::memcpy(actual.data(), destination.Bytes().data(), actual.size() * sizeof(std::uint32_t));
            Require(actual[ShaderRecompiler::MeshRestartLengthDword] == Count, "RecordMeshRestartTable length mismatch");
            for (std::uint32_t pos = 0; pos < Count; ++pos) {
                Require(actual[ShaderRecompiler::MeshRestartTableDword + pos] == expected[pos], "RecordMeshRestartTable entry mismatch at " + std::to_string(pos));
            }
        }
    }
}

void testDispatchArgumentsMaxTotal(const Context& context, Recorder& recorder) {
    if (!context.bufferDeviceAddress) return;
    Buffer source(context, 32u, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT);
    Buffer destination(context, 32u, VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT | VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT);
    const std::array<std::uint32_t, 3> fits{16u, 16u, 2u};
    std::memcpy(source.Bytes().data(), fits.data(), sizeof(fits));
    std::memset(destination.Bytes().data(), 0, destination.Bytes().size());
    recorder.OpenBatch();
    Require(recorder.RecordDispatchArguments(recorder.Commands(), source.DeviceAddress(), destination.DeviceAddress(), nullptr, 512u), "RecordDispatchArguments fits failed");
    recorder.Sync();
    destination.Invalidate();
    std::array<std::uint32_t, 3> out{};
    std::memcpy(out.data(), destination.Bytes().data(), sizeof(out));
    Require(out == fits, "RecordDispatchArguments zeroed an in-range dispatch");

    const std::array<std::uint32_t, 3> exceeds{16u, 16u, 3u};
    std::memcpy(source.Bytes().data(), exceeds.data(), sizeof(exceeds));
    std::memcpy(destination.Bytes().data(), exceeds.data(), sizeof(exceeds));
    recorder.OpenBatch();
    Require(recorder.RecordDispatchArguments(recorder.Commands(), source.DeviceAddress(), destination.DeviceAddress(), nullptr, 512u), "RecordDispatchArguments exceeds failed");
    recorder.Sync();
    destination.Invalidate();
    std::memcpy(out.data(), destination.Bytes().data(), sizeof(out));
    Require(out == std::array<std::uint32_t, 3>{0u, 0u, 0u}, "RecordDispatchArguments accepted an over-limit dispatch");
}

std::vector<std::uint32_t> buildWorkgroupBufferComputeShader(std::uint32_t strideDwords) {
    ShaderRecompiler::SpirvModule module;
    module.EmitCapability(spv::CapabilityShader);
    module.EmitCapability(spv::CapabilityInt64);
    module.EmitCapability(spv::CapabilityPhysicalStorageBufferAddresses);
    module.EmitExtension("SPV_KHR_physical_storage_buffer");
    module.AddMemoryModel(spv::AddressingModelPhysicalStorageBuffer64, spv::MemoryModelGLSL450);
    const auto voidType = module.Type(spv::OpTypeVoid);
    const auto u32 = module.Type(spv::OpTypeInt, 32u, 0u);
    const auto u64 = module.Type(spv::OpTypeInt, 64u, 0u);
    const auto uvec3 = module.Type(spv::OpTypeVector, u32, 3u);
    const auto runtimeArray = module.DecoratedType(spv::OpTypeRuntimeArray, {{spv::OpDecorate, {spv::DecorationArrayStride, 4u}}}, u32);
    const auto ssboStruct = module.DecoratedType(spv::OpTypeStruct, {{spv::OpDecorate, {spv::DecorationBlock}}, {spv::OpMemberDecorate, {0u, spv::DecorationOffset, 0u}}}, runtimeArray);
    const auto ssboPtr = module.Type(spv::OpTypePointer, spv::StorageClassStorageBuffer, ssboStruct);
    const auto ssboElemPtr = module.Type(spv::OpTypePointer, spv::StorageClassStorageBuffer, u32);
    const auto wgVar = module.DefineGlobalVariable(ssboPtr, spv::StorageClassStorageBuffer);
    module.AddAnnotation(spv::OpDecorate, wgVar, spv::DecorationDescriptorSet, ShaderRecompiler::WorkgroupMemoryDescriptorSet);
    module.AddAnnotation(spv::OpDecorate, wgVar, spv::DecorationBinding, 0u);

    const auto pushStruct = module.DecoratedType(spv::OpTypeStruct, {{spv::OpDecorate, {spv::DecorationBlock}}, {spv::OpMemberDecorate, {0u, spv::DecorationOffset, 0u}}}, u64);
    const auto pushPtr = module.Type(spv::OpTypePointer, spv::StorageClassPushConstant, pushStruct);
    const auto pushElemPtr = module.Type(spv::OpTypePointer, spv::StorageClassPushConstant, u64);
    const auto pushVar = module.DefineGlobalVariable(pushPtr, spv::StorageClassPushConstant);

    const auto inVecPtr = module.Type(spv::OpTypePointer, spv::StorageClassInput, uvec3);
    const auto inU32Ptr = module.Type(spv::OpTypePointer, spv::StorageClassInput, u32);
    const auto wgIdVar = module.DefineGlobalVariable(inVecPtr, spv::StorageClassInput);
    module.AddAnnotation(spv::OpDecorate, wgIdVar, spv::DecorationBuiltIn, spv::BuiltInWorkgroupId);

    const auto physElemPtr = module.Type(spv::OpTypePointer, spv::StorageClassPhysicalStorageBuffer, u32);

    const auto c0 = module.Constant(spv::OpConstant, u32, 0u);
    const auto cStride = module.Constant(spv::OpConstant, u32, strideDwords);
    const auto cMagic = module.Constant(spv::OpConstant, u32, 0x10203000u);
    const auto cShift = module.Constant(spv::OpConstant, u64, 2u, 0u);

    const auto entry = module.AllocateId();
    module.AddFunction(spv::OpFunction, voidType, entry, spv::FunctionControlMaskNone, module.Type(spv::OpTypeFunction, voidType));
    module.AddFunction(spv::OpLabel, module.AllocateId());

    const auto wgXPtr = module.AllocateId();
    module.AddFunction(spv::OpAccessChain, inU32Ptr, wgXPtr, wgIdVar, c0);
    const auto wgX = module.AllocateId();
    module.AddFunction(spv::OpLoad, u32, wgX, wgXPtr);

    const auto slot = module.AllocateId();
    module.AddFunction(spv::OpIMul, u32, slot, wgX, cStride);
    const auto writtenVal = module.AllocateId();
    module.AddFunction(spv::OpIAdd, u32, writtenVal, cMagic, wgX);

    const auto wgSlotPtr = module.AllocateId();
    module.AddFunction(spv::OpAccessChain, ssboElemPtr, wgSlotPtr, wgVar, c0, slot);
    module.AddFunction(spv::OpStore, wgSlotPtr, writtenVal);
    const auto readBack = module.AllocateId();
    module.AddFunction(spv::OpLoad, u32, readBack, wgSlotPtr);

    const auto addrPtr = module.AllocateId();
    module.AddFunction(spv::OpAccessChain, pushElemPtr, addrPtr, pushVar, c0);
    const auto baseAddr = module.AllocateId();
    module.AddFunction(spv::OpLoad, u64, baseAddr, addrPtr);
    const auto wgX64 = module.AllocateId();
    module.AddFunction(spv::OpUConvert, u64, wgX64, wgX);
    const auto byteOff = module.AllocateId();
    module.AddFunction(spv::OpShiftLeftLogical, u64, byteOff, wgX64, cShift);
    const auto outAddr = module.AllocateId();
    module.AddFunction(spv::OpIAdd, u64, outAddr, baseAddr, byteOff);
    const auto outPtr = module.AllocateId();
    module.AddFunction(spv::OpConvertUToPtr, physElemPtr, outPtr, outAddr);
    module.AddFunction(spv::OpStore, outPtr, readBack, spv::MemoryAccessAlignedMask, 4u);

    module.AddFunction(spv::OpReturn);
    module.AddFunction(spv::OpFunctionEnd);
    module.EmitEntryPoint(spv::ExecutionModelGLCompute, entry, "main", {wgIdVar});
    module.AddExecutionMode(entry, spv::ExecutionModeLocalSize, 1u, 1u, 1u);
    return module.Finalize();
}

void testRecodeWorkgroupMemoryAndMeshStripPrecheck(AgcDriver::VulkanDevice& device, const Context& context, Recorder& recorder) {
    if (!context.bufferDeviceAddress || !AgcDriver::Unified::Heap::VulkanHeapDevice::Supported(context)) return;
    std::shared_ptr<AgcDriver::VulkanDevice> borrowed(&device, [](AgcDriver::VulkanDevice*) {});
    AgcDriver::Unified::Resolve::Attach(borrowed);
    if (AgcDriver::Unified::Resolve::HeapDevice() == nullptr) {
        AgcDriver::Unified::Resolve::Attach(nullptr);
        return;
    }
    struct DetachTestResolve {
        const Context& ctx;
        Recorder& rec;
        ~DetachTestResolve() {
            AgcDriver::Unified::Record::DeviceReplaced(ctx, rec);
            AgcDriver::Unified::Resolve::Attach(nullptr);
        }
    } detach{context, recorder};

    constexpr std::uint32_t Groups = 4u;
    constexpr std::uint32_t StrideDwords = 1024u;
    Buffer output(context, Groups * sizeof(std::uint32_t), VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT);
    std::memset(output.Bytes().data(), 0, output.Bytes().size());
    const VkDeviceAddress outAddress = output.DeviceAddress();

    auto compiled = std::make_shared<ShaderRecompiler::RecompileResult>();
    compiled->spirv = ShaderRecompiler::SharedSpirv(buildWorkgroupBufferComputeShader(StrideDwords));
    compiled->workgroupMemoryDwords = StrideDwords;
    compiled->pushConstants.resize(sizeof(VkDeviceAddress));

    const std::array<std::uint32_t, 4> dummyCode{0xbf810000u, 0u, 0u, 0u};
    AgcDriver::Unified::Resolve::ResolvedStage computeStage;
    computeStage.program.stage = ShaderRecompiler::ShaderStage::Compute;
    computeStage.program.codeAddress = reinterpret_cast<std::uintptr_t>(dummyCode.data());
    computeStage.program.result = compiled;
    computeStage.program.words.pushConstants.resize(sizeof(VkDeviceAddress));
    std::memcpy(computeStage.program.words.pushConstants.data(), &outAddress, sizeof(outAddress));

    AgcDriver::Unified::Resolve::ResolvedDraw dispatch;
    dispatch.stages.push_back(std::move(computeStage));
    dispatch.complete = true;

    std::string reason;
    Require(AgcDriver::Unified::Record::RecordDispatchPrecheck(context, device, dispatch, reason), "RecordDispatchPrecheck refused workgroup memory buffer: " + reason);
    Require(AgcDriver::Unified::Record::RecordDispatch(context, dispatch, {Groups, 1u, 1u}, reason), "RecordDispatch failed on workgroup memory buffer: " + reason);
    recorder.Sync();
    output.Invalidate();
    std::array<std::uint32_t, Groups> results{};
    std::memcpy(results.data(), output.Bytes().data(), sizeof(results));
    for (std::uint32_t g = 0; g < Groups; ++g) {
        Require(results[g] == 0x10203000u + g, "workgroup memory dispatch output mismatch at group " + std::to_string(g));
    }

    auto meshCompiled = std::make_shared<ShaderRecompiler::RecompileResult>();
    auto fragCompiled = std::make_shared<ShaderRecompiler::RecompileResult>();
    auto drawState = std::make_shared<State>();
    drawState->primitiveRestart = true;
    drawState->stages.mesh = ShaderRecompiler::MeshConfiguration{5u, 64u, 66u, 66u, 64u, 64u, 0u, 0u};

    AgcDriver::Unified::Resolve::ResolvedStage meshStage;
    meshStage.program.stage = ShaderRecompiler::ShaderStage::Mesh;
    meshStage.program.codeAddress = 0x500539a00ull;
    meshStage.program.result = meshCompiled;
    AgcDriver::Unified::Resolve::ResolvedStage fragStage;
    fragStage.program.stage = ShaderRecompiler::ShaderStage::Fragment;
    fragStage.program.codeAddress = 0x500539b00ull;
    fragStage.program.result = fragCompiled;

    AgcDriver::Unified::Resolve::ResolvedDraw meshDraw;
    meshDraw.state = drawState;
    meshDraw.stages = {meshStage, fragStage};
    meshDraw.complete = true;

    AgcDriver::Pm4::DrawParameters params{};
    params.indexed = true;
    params.indexAddress = 0x100000ull;
    params.indexCount = 12u;
    params.indexSize = 2u;
    params.instanceCount = 1u;

    std::vector<std::pair<std::uint64_t, std::uint64_t>> reads;
    for (const std::uint32_t prim : {5u, 6u}) {
        drawState->stages.mesh->inputPrimitive = prim;
        reason.clear();
        Require(AgcDriver::Unified::Record::RecordPrecheck(meshDraw, params, reads, reason), "RecordPrecheck refused mesh strip/fan with primitive restart: " + reason);
    }
}

}

int main() {
    try {
        auto device = OpenVulkanTestDevice();
        if (!device) return VulkanTestSkipped;
        {
            const auto context = AgcDriver::VulkanDeviceTestAccess::ContextOf(*device);
            const Case cases[] = {
                {"one record, both constant", 16u, 16u, 1u, Rule::Constant, Rule::Constant},
                {"one indexed record, both constant", 20u, 20u, 1u, Rule::Constant, Rule::Constant},
                {"one indexed record, stride 0", 20u, 0u, 1u, Rule::Constant, Rule::Constant},
                {"one record, vertex constant", 16u, 16u, 1u, Rule::Constant, Rule::InPlace},
                {"one indexed record, instance constant", 20u, 20u, 1u, Rule::InPlace, Rule::Constant},
                {"seven records, stride 32", 16u, 32u, 7u, Rule::Constant, Rule::Constant},
                {"five indexed records, stride 28", 20u, 28u, 5u, Rule::Constant, Rule::InPlace},
                {"1024 indexed records", 20u, 20u, 1024u, Rule::Constant, Rule::Constant},
                {"no records", 20u, 20u, 0u, Rule::Constant, Rule::Constant},
            };
            int failed = 0;
            for (const auto& one : cases) {
                try {
                    patch(context, one);
                } catch (const std::exception& error) {
                    std::cerr << "FAIL " << error.what() << '\n';
                    ++failed;
                }
            }
            const Case refused[] = {
                {"1025 records", 20u, 20u, 1025u, Rule::Constant, Rule::Constant},
                {"stride 18", 16u, 18u, 2u, Rule::Constant, Rule::Constant},
                {"stride below the record", 20u, 16u, 2u, Rule::Constant, Rule::Constant},
            };
            for (const auto& one : refused) {
                if (!PatchableArguments(argumentsOf(one))) continue;
                std::cerr << "FAIL " << one.name << ": accepted" << '\n';
                ++failed;
            }
            {
                std::lock_guard gpuLock(AgcDriver::GuestMemory::GpuMutex());
                if (auto* recorder = Recorder::Active(); recorder != nullptr) {
                    testMeshRestartTableKernel(context, *recorder);
                    testDispatchArgumentsMaxTotal(context, *recorder);
                    testRecodeWorkgroupMemoryAndMeshStripPrecheck(*device, context, *recorder);
                }
            }
            device->WaitIdle();
            if (failed != 0) return 1;
        }
        device.reset();
        std::puts("recode indirect argument tests passed");
        return 0;
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
#else
int main() {
    std::puts("skipped, the unified backend is not built");
    return VulkanTestSkipped;
}
#endif
