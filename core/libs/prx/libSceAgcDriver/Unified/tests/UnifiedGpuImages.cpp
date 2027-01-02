#include "prx/libSceAgcDriver/Unified/include/GpuImages.hpp"
#include "prx/libSceAgcDriver/Unified/include/Events.hpp"
#include "prx/libSceAgcDriver/Unified/include/Heap.hpp"
#include "prx/libSceAgcDriver/Unified/include/Images.hpp"
#include "prx/libSceAgcDriver/Unified/include/VulkanImages.hpp"
#include "prx/libSceAgcDriver/Unified/include/ReadLists.hpp"
#include "prx/libSceAgcDriver/Unified/include/Resolve.hpp"
#include "prx/libSceAgcDriver/Graphics/include/DeviceImageKeys.hpp"
#include "Optimization/ResourceMaterializer.hpp"
#include "Optimization/ResourceProgram.hpp"
#include "CompiledVariant.hpp"
#include "BdaAbi.hpp"
#include "BindlessImageAbi.hpp"
#include "DeviceImageTableAbi.hpp"
#include "ImageTableAbi.hpp"
#include "Recompiler.hpp"
#include <spirv/unified1/spirv.hpp>
#include <algorithm>
#include <array>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <exception>
#include <map>
#include <memory>
#include <set>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

using namespace AgcDriver::Unified;

namespace {

namespace Abi = ShaderRecompiler::DeviceImageTableAbi;
namespace Bindless = ShaderRecompiler::BindlessImageAbi;

int failures = 0;

void Expect(bool condition, const std::string& what) {
    if (condition) return;
    std::fprintf(stderr, "FAIL: %s\n", what.c_str());
    ++failures;
}

constexpr std::uint32_t Records = 8;
constexpr std::uint32_t Format8888UNorm = 56;
constexpr std::uint32_t Type2D = 9;

struct alignas(256) Texture {
    std::array<std::uint8_t, 256> bytes{};
};

struct alignas(4096) Guest {
    std::array<std::array<std::uint32_t, 8>, Records> heap{};
    std::array<std::array<std::uint32_t, 4>, 3> materials{};
    std::array<std::uint32_t, 4> output{};
    std::array<std::uint32_t, 20> srt{};
};

const std::vector<std::uint32_t> WholeCode{0xf4080100u, 0xfa000000u, 0xf4080200u, 0xfa000010u, 0xf4080300u, 0xfa000020u, 0xf4080700u, 0xfa000030u, 0x7e200500u, 0x8f108510u, 0xf42c0502u, 0x20000000u, 0xf09c0f08u, 0x00450000u, 0xe0700000u, 0x80070000u, 0xbf810000u};
const std::vector<std::uint32_t> PixelCode{0xf4080100u, 0xfa000000u, 0xf4080200u, 0xfa000010u, 0xf4080300u, 0xfa000020u, 0xf4080700u, 0xfa000030u, 0x7e200500u, 0x8f108510u, 0xf42c0502u, 0x20000000u, 0xf09c0f08u, 0x00450000u, 0xf800180fu, 0x03020100u, 0xbf810000u};

std::uint64_t Address(const void* pointer) {
    return static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(pointer));
}

std::array<std::uint32_t, 8> ImageWords(const void* base, std::uint32_t height) {
    const auto address = Address(base);
    return {static_cast<std::uint32_t>(address >> 8u), static_cast<std::uint32_t>((address >> 40u) & 0xffu) | (Format8888UNorm << 20u) | (3u << 30u), height << 14u, 0xfacu | (Type2D << 28u), 0u, 0u, 0u, 0u};
}

std::array<std::uint32_t, 4> BufferWords(const void* base, std::uint32_t stride, std::uint32_t records) {
    const auto address = Address(base);
    return {static_cast<std::uint32_t>(address), static_cast<std::uint32_t>((address >> 32u) & 0xffffu) | (stride << 16u), records, stride == 0u ? 0x31016facu : 0x01016facu};
}

struct Fixture {
    Texture textures[2];
    Guest guest;
    std::array<std::uint32_t, 2> userData{};
    ShaderRecompiler::ShaderStage stage = ShaderRecompiler::ShaderStage::Compute;
    std::shared_ptr<const ShaderRecompiler::ResourceCapture> capture;
    std::shared_ptr<const ShaderRecompiler::RecompileResult> result;
    std::shared_ptr<const ShaderRecompiler::CompiledVariant> variant;

    [[nodiscard]] const std::vector<std::uint32_t>& Code() const { return stage == ShaderRecompiler::ShaderStage::Compute ? WholeCode : PixelCode; }
};

bool HostRead(void*, std::uint64_t address, std::uint32_t* value) {
    std::memcpy(value, reinterpret_cast<const void*>(static_cast<std::uintptr_t>(address)), sizeof(*value));
    return true;
}

ShaderRecompiler::RecompileRequest Request(const Fixture& fixture, bool bindless) {
    using namespace ShaderRecompiler;
    static constexpr std::array<std::uint32_t, 7> capabilities{29u, spv::CapabilityInt64, spv::CapabilityPhysicalStorageBufferAddresses, spv::CapabilityStorageBuffer8BitAccess, spv::CapabilityGroupNonUniform, spv::CapabilityGroupNonUniformBallot, spv::CapabilityGroupNonUniformQuad};
    static constexpr std::array<std::string_view, 2> extensions{"SPV_KHR_physical_storage_buffer", "SPV_KHR_8bit_storage"};
    RecompileRequest request{};
    request.shader = {fixture.stage, Address(fixture.Code().data()), fixture.Code(), 0, {}};
    request.context.waveSize = 64;
    request.context.userDataBaseRegister = 0;
    request.context.userData = fixture.userData;
    if (fixture.stage == ShaderStage::Compute) {
        request.context.compute = ShaderComputeStageInfo{{64u, 1u, 1u}, 0u, {false, false, false}, false, 1u};
    } else {
        request.context.pixel = ShaderPixelStageInfo{};
        request.context.pixel->wave32 = true;
        request.context.pixel->targetOutputMode[0] = 9u;
        request.context.waveSize = 32u;
    }
    request.target.vulkanVersion = 0x00401000u;
    request.target.spirvVersion = 0x00010300u;
    request.target.subgroupSize = 32u;
    request.target.supportedCapabilities = capabilities;
    request.target.supportedExtensions = extensions;
    request.target.bdaAbiVersion = BdaAbi::Version;
    request.target.fragmentShaderBarycentricEnabled = false;
    request.target.directResources = true;
    request.target.bindlessImages = bindless;
    request.layout.pushConstantSizeBytes = 128;
    request.useCache = false;
    return request;
}

std::array<ShaderRecompiler::MemoryRegion, 2> Regions(const Fixture& fixture) {
    const auto* guest = reinterpret_cast<const std::byte*>(&fixture.guest);
    const auto* code = reinterpret_cast<const std::byte*>(fixture.Code().data());
    return {{{Address(guest), std::span(guest, sizeof(Guest))}, {Address(code), std::span(code, fixture.Code().size() * sizeof(std::uint32_t))}}};
}

void Compile(Fixture& fixture, const ShaderRecompiler::RecompileRequest& request) {
    ShaderRecompiler::SrtRuntime runtime{};
    runtime.userData = request.context.userData;
    runtime.shaderBase = request.shader.codeAddress;
    runtime.readMemory = &HostRead;
    runtime.readSpecializationMemory = &HostRead;
    const auto source = ShaderRecompiler::PrepareShader(request);
    const auto invocation = ShaderRecompiler::PreparedShaderInvocation::TryCreate(request, source);
    if (source == nullptr || source->artifact == nullptr || !invocation.has_value()) throw std::runtime_error("the image program did not prepare");
    fixture.variant = source->artifact;
    fixture.capture = invocation->Capture(runtime);
    if (!fixture.capture) throw std::runtime_error("the image program did not capture");
    fixture.result = invocation->Materialize(*fixture.capture);
}

std::unique_ptr<Fixture> Compile(bool bindless, ShaderRecompiler::ShaderStage stage = ShaderRecompiler::ShaderStage::Compute) {
    auto fixture = std::make_unique<Fixture>();
    fixture->stage = stage;
    auto& guest = fixture->guest;
    for (std::uint32_t record = 0; record < Records; ++record) guest.heap[record] = ImageWords(fixture->textures[record & 1u].bytes.data(), 1u + record % 3u);
    const auto heap = BufferWords(guest.heap.data(), 32u, Records);
    const auto materials = BufferWords(guest.materials.data(), 16u, 3u);
    const auto output = BufferWords(guest.output.data(), 0u, 16u);
    std::copy(heap.begin(), heap.end(), guest.srt.begin());
    std::copy(materials.begin(), materials.end(), guest.srt.begin() + 8);
    std::copy(output.begin(), output.end(), guest.srt.begin() + 12);
    const auto srt = Address(guest.srt.data());
    fixture->userData = {static_cast<std::uint32_t>(srt), static_cast<std::uint32_t>(srt >> 32u)};
    auto request = Request(*fixture, bindless);
    const auto regions = Regions(*fixture);
    request.context.memory = regions;
    Compile(*fixture, request);
    return fixture;
}

ShaderRecompiler::CompiledShaderInfo InfoOf(const Fixture& fixture) {
    return fixture.variant->info;
}

Abi::Key KeyOf(const Fixture& fixture, std::uint32_t record, const GpuImages::Use& use) {
    std::array<std::uint32_t, 8> masked{};
    for (std::uint32_t word = 0; word < masked.size(); ++word) masked[word] = Bindless::MaskedDescriptorWord(word, fixture.guest.heap[record][word]);
    return Bindless::MakeKey(std::span<const std::uint32_t, Abi::DescriptorWords>(masked.data(), Abi::DescriptorWords), use.interfaceId, use.samplerClass, std::span<const std::uint32_t, Abi::SamplerWords>(use.sampler.data(), Abi::SamplerWords));
}

struct Slots {
    std::uint32_t next = 1;
    std::uint32_t generation = 0;
    std::uint64_t calls = 0;
    bool refuse = false;
    const char* reason = "deferred";
    std::vector<std::weak_ptr<const void>> owners;

    GpuImages::Directory::Binder Binder() {
        return [this](const GpuImages::KeyRequests& requests, GpuImages::Bound& out, std::string& refusal) {
            ++calls;
            if (refuse) {
                refusal = reason;
                return false;
            }
            out.slot = next++;
            out.samplerSlot = requests.sampled ? 7u : 0u;
            auto owner = std::make_shared<int>(static_cast<int>(out.slot));
            owners.push_back(owner);
            out.owner = owner;
            const auto at = generation;
            out.current = [this, at] { return generation == at; };
            return true;
        };
    }
};

void testStorageGate(std::span<const std::uint32_t> code, bool wide) {
    namespace Flag = Heap::RequestFlag;
    constexpr std::uint32_t Format32UInt = 20;
    constexpr std::uint32_t Format32_32UInt = 62;
    Fixture fixture;
    const auto output = BufferWords(fixture.guest.output.data(), 0u, sizeof(fixture.guest.output));
    const auto address = Address(fixture.textures);
    const auto format = wide ? Format32_32UInt : Format32UInt;
    std::array<std::uint32_t, 16> userData{};
    std::copy(output.begin(), output.end(), userData.begin() + 4);
    userData[8] = static_cast<std::uint32_t>(address >> 8u);
    userData[9] = static_cast<std::uint32_t>((address >> 40u) & 0xffu) | (format << 20u) | (3u << 30u);
    userData[10] = 1u | (7u << 14u);
    userData[11] = 0xfacu | (Type2D << 28u);
    auto request = Request(fixture, false);
    request.shader = {ShaderRecompiler::ShaderStage::Compute, Address(code.data()), code, 0, {}};
    const std::array<ShaderRecompiler::MemoryRegion, 1> memory{{{request.shader.codeAddress, std::as_bytes(code)}}};
    request.context.memory = memory;
    request.context.userData = userData;
    Compile(fixture, request);
    Expect(fixture.result && fixture.result->directHeap, "atomic shader uses direct slots");
    std::vector<Heap::SlotRequest> requests;
    Heap::SlotStatistics statistics{};
    std::string reason;
    if (!Heap::BuildSlotRequests(fixture.variant->info, fixture.capture->snapshot, requests, statistics, reason, true)) throw std::runtime_error("direct storage requests: " + reason);
    std::size_t active = 0;
    for (std::size_t index = 0; index < requests.size(); ++index) {
        const auto& slot = requests[index];
        if ((slot.flags & Flag::Inactive) != 0u) continue;
        ++active;
        const auto key = Images::KeyOf(slot.words, reason);
        if (!key) throw std::runtime_error("direct storage key: " + reason);
        Expect(key->surface.address == address && key->surface.format == format, "storage slot retains its texture");
        Expect(slot.kind == (wide ? 52u : 45u), "direct 2D atomic binding kind");
        Expect(slot.flags == (Flag::Storage | Flag::Written | (wide ? Flag::Atomic64 : Flag::Atomic)), "direct storage atomic width and write flags");
        const bool accepted = Resolve::StorageRecordShape(slot);
        std::printf("storage %u-bit slot %zu kind %u flags 0x%x shape %s\n", wide ? 64u : 32u, index, slot.kind, slot.flags, accepted ? "accepted" : "refused");
        Expect(accepted, "direct 2D atomic must pass the storage shape check");
        if (wide) {
            auto control = slot;
            control.flags |= Flag::Atomic;
            Expect(!Resolve::StorageRecordShape(control), "conflicting atomic widths must fail");
            control = slot;
            control.words[1] = (control.words[1] & ~(0x3ffu << 20u)) | (Format32UInt << 20u);
            Expect(!Resolve::StorageRecordShape(control), "a single 32-bit component cannot hold a wide atomic");
            control = slot;
            control.flags |= 1u << Flag::MipShift;
            Expect(!Resolve::StorageRecordShape(control), "out of range mip must not be clamped");
            control = slot;
            control.kind = 45u;
            Expect(!Resolve::StorageRecordShape(control), "narrow storage binding cannot serve a wide atomic");
            control = slot;
            control.resource = Heap::NoSlot;
            Expect(!Resolve::StorageRecordShape(control), "an image table must not enter the direct atomic path");
        } else {
            struct NoAllocation final : Images::SurfaceDevice {
                std::shared_ptr<Images::DeviceSurface> Create(const Images::SurfaceKey&, std::span<const std::uint32_t, 8>, std::string&) override {
                    throw std::runtime_error("unexpected storage allocation");
                }
            } device;
            Events::ChangeLog shared, writes;
            Images::SurfaceTable table(device, shared, writes);
            writes.Note(address, key->surface.bytes);
            const auto found = table.Find(key->surface, slot.words, reason);
            Expect(found && found->gpuWritten && !found->surface, "a shape that passed can separately lack ownership");
        }
    }
    Expect(active == 1u, "one active storage slot per direct atomic");
}

VkFormatFeatureFlags wideFeatures = 0;

VKAPI_ATTR void VKAPI_CALL WideProperties(VkPhysicalDevice, VkFormat format, VkFormatProperties* out) {
    *out = {};
    if (format == VK_FORMAT_R64_UINT || format == VK_FORMAT_R32G32_UINT) out->optimalTilingFeatures = wideFeatures;
}

void testAtomic64Formats() {
    AgcDriver::Graphics::Context context{};
    context.formatProperties = WideProperties;
    context.imageInt64Atomics = true;
    wideFeatures = VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT;
    Expect(Images::Atomic64StorageFormat(context) == VK_FORMAT_UNDEFINED, "native shader requires format atomic support");
    wideFeatures |= VK_FORMAT_FEATURE_STORAGE_IMAGE_ATOMIC_BIT;
    Expect(Images::Atomic64StorageFormat(context) == VK_FORMAT_R64_UINT, "native atomic uses one 64-bit component");
    context.imageInt64Atomics = false;
    Expect(Images::Atomic64StorageFormat(context) == VK_FORMAT_UNDEFINED, "locked shader requires a lock table");
    context.atomicLockTable = 4096u;
    wideFeatures = VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT;
    Expect(Images::Atomic64StorageFormat(context) == VK_FORMAT_R32G32_UINT, "locked atomic uses two 32-bit components");
    wideFeatures = 0;
    Expect(Images::Atomic64StorageFormat(context) == VK_FORMAT_UNDEFINED, "locked shader requires storage support");
}

void testDirectStorage() {
    alignas(256) static constexpr std::array<std::uint32_t, 10> readBack32{
        0x7e100280, 0x7e120280, 0x7e140280, 0xf0442108, 0x00020a08, 0xbf8c3f70, 0x7e060280, 0xe0701000, 0x80010a03, 0xbf810000,
    };
    alignas(256) static constexpr std::array<std::uint32_t, 11> readBack64{
        0x7e100280, 0x7e120280, 0x7e140280, 0x7e160280, 0xf0442308, 0x00020a08, 0xbf8c3f70, 0x7e060280, 0xe0741000, 0x80010a03, 0xbf810000,
    };
    testStorageGate(readBack32, false);
    testStorageGate(readBack64, true);
}

void testSettings() {
    using ShaderRecompiler::ShaderStage;
    const auto off = GpuImages::ParseSettings("0", nullptr, nullptr);
    Expect(!off.enabled && !GpuImages::Lowers(off, ShaderStage::Compute, 0x1234u), "settings: 0 lowers nothing");
    Expect(!off.keys, "settings: keys are formed without the table");
    const auto standard = GpuImages::ParseSettings(nullptr, nullptr, nullptr);
    Expect(GpuImages::Lowers(standard, ShaderStage::Compute, 0x1234u) && !GpuImages::Lowers(standard, ShaderStage::Fragment, 0x1234u) && !GpuImages::Lowers(standard, ShaderStage::Vertex, 0x1234u), "settings: the default lowers compute stages only");
    Expect(!GpuImages::Lowers(standard, ShaderStage::Mesh, 0x1234u), "settings: the default never lowers mesh stages");
    Expect(standard.keys, "settings: stream-order keys are on by default with the table");
    const auto compute = GpuImages::ParseSettings("1", "compute", nullptr);
    Expect(GpuImages::Lowers(compute, ShaderStage::Compute, 0x1234u) && !GpuImages::Lowers(compute, ShaderStage::Fragment, 0x1234u), "settings: stages=compute keeps compute-only lowering");
    const auto all = GpuImages::ParseSettings("1", "all", nullptr);
    Expect(GpuImages::Lowers(all, ShaderStage::Fragment, 0x1234u) && !GpuImages::Lowers(all, ShaderStage::Mesh, 0x1234u), "settings: all lowers graphics but never mesh");
    const auto keyless = GpuImages::ParseSettings("1", nullptr, nullptr, "0");
    Expect(keyless.enabled && !keyless.keys, "settings: 0 does not turn the keys off");
    const auto listed = GpuImages::ParseSettings("1", nullptr, "00000000deadbeef");
    Expect(GpuImages::Lowers(listed, ShaderStage::Compute, 0xdeadbeefu) && !GpuImages::Lowers(listed, ShaderStage::Compute, 0xfeedu), "settings: the program list filters by hash prefix");
    Fixture fixture;
    auto request = Request(fixture, false);
    const auto before = request.target.bindlessImages;
    GpuImages::Apply(request, request.shader.codeAddress);
    Expect(request.target.bindlessImages == before, "settings: Apply without an installed table leaves the request alone");
}

void testServedCapture(const Fixture& served, const Fixture& cpu) {
    Expect(served.result && served.result->bindlessHeap && served.result->directHeap, "capture: the served stage was not lowered to the direct heap");
    Expect(served.capture->snapshot.tables.tables.empty(), "capture: the served stage snapshotted its table on the CPU");
    Expect(cpu.capture->snapshot.tables.tables.size() == 1u, "capture: the CPU stage lost its table snapshot");
    Expect(ShaderRecompiler::ResourceMaterializer::BindlessServesTables(served.capture->plan->info, served.capture->plan->stage), "capture: the served plan's tables are not all bindless");
    Expect(ReadLists::Ineligible(served.capture->snapshot) == nullptr, "capture: the served snapshot is ineligible for a read list");
}

struct CountedReads {
    std::uint64_t begin = 0;
    std::uint64_t end = 0;
    std::uint64_t reads = 0;
    std::uint64_t tableReads = 0;
};

ReadLists::ReadStatus CountedRead(void* context, std::uint64_t address, std::uint64_t, std::uint32_t& value) {
    auto& counted = *static_cast<CountedReads*>(context);
    ++counted.reads;
    if (address >= counted.begin && address < counted.end) ++counted.tableReads;
    std::memcpy(&value, reinterpret_cast<const void*>(static_cast<std::uintptr_t>(address)), sizeof(value));
    return ReadLists::ReadStatus::Ok;
}

void testReadListEligibility(const Fixture& served, const Fixture& cpu) {
    const char* refusal = nullptr;
    const auto userWords = static_cast<std::uint32_t>(served.capture->snapshot.userData.size());
    const auto refused = ReadLists::ShapeFor(served.capture->plan, userWords, refusal, false);
    Expect(refused == nullptr && refusal != nullptr && std::string_view(refusal) == "whole image tables", std::string("read list: without the device table the shape was not refused for tables: ") + (refusal != nullptr ? refusal : "accepted"));
    refusal = nullptr;
    const auto shape = ReadLists::ShapeFor(served.capture->plan, userWords, refusal, true);
    Expect(shape != nullptr, std::string("read list: the served stage's shape was refused: ") + (refusal != nullptr ? refusal : "?"));
    refusal = nullptr;
    const bool cpuServed = GpuImages::Served(cpu.result.get(), InfoOf(cpu));
    const auto cpuShape = ReadLists::ShapeFor(cpu.capture->plan, static_cast<std::uint32_t>(cpu.capture->snapshot.userData.size()), refusal, cpuServed);
    Expect(!cpuServed && cpuShape == nullptr, "read list: a stage with CPU tables became eligible");
    Expect(GpuImages::Served(served.result.get(), InfoOf(served)), "read list: the lowered stage does not count as served");
    if (shape == nullptr) return;
    const auto regions = Regions(served);
    refusal = nullptr;
    const auto list = ReadLists::Compile(shape, served.capture->snapshot.userData, regions, &served.capture->snapshot, refusal);
    Expect(list != nullptr, std::string("read list: the served stage's list did not compile: ") + (refusal != nullptr ? refusal : "?"));
    if (list == nullptr) return;
    CountedReads counted{Address(served.guest.heap.data()), Address(served.guest.heap.data()) + sizeof(served.guest.heap)};
    ReadLists::RunState state;
    const auto outcome = ReadLists::Run(*list, served.capture->snapshot.userData, ReadLists::Reader{&CountedRead, &counted}, state);
    Expect(outcome == ReadLists::Outcome::Hit, "read list: the served stage's list missed on unchanged memory");
    Expect(counted.reads != 0u && counted.tableReads == 0u, "read list: the served stage's list read table records, " + std::to_string(counted.tableReads) + " of " + std::to_string(counted.reads));
}

void testLifecycle(const Fixture& served) {
    const auto uses = GpuImages::UsesOf(InfoOf(served), served.capture->snapshot);
    Expect(!uses.empty(), "lifecycle: the served stage has no table uses");
    if (uses.empty()) return;
    GpuImages::Primer primer(64u);
    for (const auto& record : served.guest.heap) primer.Note(record);
    for (const auto& record : served.guest.heap) primer.Note(record);
    Expect(primer.End() - primer.Begin() == 6u, "primer: the eight records with six distinct T#s were not deduplicated to six");
    GpuImages::Directory directory(64u, 256u);
    directory.Register(uses);
    const auto primed = directory.Prime(primer, GpuImages::PrimeBudget);
    Expect(primed == 6u * uses.size(),"prime: the primed keys are not every distinct record times every use, got " + std::to_string(primed));
    Expect(directory.Prime(primer, GpuImages::PrimeBudget) == 0u, "prime: a second prime with nothing new wanted keys again");
    Slots slots;
    const auto bound = directory.Bind(slots.Binder(), GpuImages::BindBudget);
    Expect(bound == primed && directory.Live() == primed && directory.Totals().inserts == primed, "bind: not every primed key was inserted");
    const auto key = KeyOf(served, 0u, uses[0]);
    const auto found = directory.Find(key);
    Expect(found.has_value() && found->fault == 0u && found->slot != 0u, "bind: the first record's key is not live with a slot");
    if (!found.has_value()) return;
    const auto firstSlot = found->slot;

    const auto retired = directory.Retire([&](const Abi::Key& candidate) { return candidate == key; }, 5u);
    Expect(retired == 1u && !directory.Present(key) && directory.Pending() == 1u && directory.TakeClearSeen(), "retire: the key was not removed, held and the seen table cleared");
    const auto heldOwner = std::find_if(slots.owners.begin(), slots.owners.end(), [&](const std::weak_ptr<const void>& owner) { return !owner.expired() && *static_cast<const int*>(owner.lock().get()) == static_cast<int>(firstSlot); });
    Expect(heldOwner != slots.owners.end(), "retire: the retired entry's owner was dropped before completion");
    Expect(directory.Release(4u) == 0u && directory.Pending() == 1u, "release: an entry was released before its serial completed");
    Expect(directory.Release(5u) == 1u && directory.Pending() == 0u, "release: the entry was not released once its serial completed");
    Expect(heldOwner == slots.owners.end() || heldOwner->expired(), "release: the slot's owner outlived completion, so the slot is never reused");

    std::vector<std::uint32_t> ring(Abi::RingRecordsWord + 4u * Abi::RecordWords, 0u);
    ring[Abi::RingCountWord] = 3u;
    for (std::uint32_t record = 0; record < 3u; ++record) {
        std::copy(key.begin(), key.end(), ring.begin() + Abi::RingRecordsWord + record * Abi::RecordWords);
        ring[Abi::RingRecordsWord + record * Abi::RecordWords + Abi::RecordPcWord] = 0x40u + record;
    }
    const auto drained = AgcDriver::Graphics::DecodeDeviceImageRing(ring, 4u);
    const auto distinct = AgcDriver::Graphics::DistinctDeviceImageMisses(drained.misses);
    Expect(drained.misses.size() == 3u && distinct.size() == 1u, "ring: three misses of one key did not drain to one distinct miss");
    directory.NoteMisses(distinct);
    Expect(directory.Totals().misses == 1u && directory.Wanted() == 1u, "ring: the drained miss was not wanted");
    Expect(directory.Bind(slots.Binder(), GpuImages::BindBudget) == 1u && directory.Present(key) && directory.Totals().reinserts == 1u, "ring: the missed key was not re-inserted");
    const auto again = directory.Find(key);
    Expect(again.has_value() && again->slot != firstSlot, "ring: the re-inserted key reused the released slot value without a new bind");

    const auto liveBefore = directory.Live();
    ++slots.generation;
    const auto stale = directory.Check(9u, {});
    Expect(stale == liveBefore && directory.Live() == 0u && directory.Wanted() == liveBefore && directory.Pending() == liveBefore, "check: entries with an old record generation were not retired and wanted again");
    Expect(directory.Bind(slots.Binder(), GpuImages::BindBudget) == liveBefore && directory.Totals().reinserts == 1u + liveBefore, "check: the stale entries were not re-inserted");
    Expect(directory.Release(8u) == 0u && directory.Release(9u) == liveBefore, "check: stale entries were released before their serial completed");

    const auto inserts = directory.Totals().inserts;
    slots.refuse = true;
    ++slots.generation;
    static_cast<void>(directory.Check(10u, {}));
    Expect(directory.Bind(slots.Binder(), GpuImages::BindBudget) == 0u && directory.Totals().unheld >= liveBefore && directory.Totals().unbound == 0u && directory.TakeClearSeen(), "unheld: keys wanted again after a retirement were inserted, counted as unbound, or the seen table was kept");
    Expect(directory.Totals().inserts == inserts, "unheld: a key without a record was inserted without a slot");
    std::vector<AgcDriver::Graphics::DeviceImageMiss> misses{{key, 0x40u}};
    directory.NoteMisses(misses);
    Expect(directory.Bind(slots.Binder(), GpuImages::BindBudget) == 0u && directory.Totals().unbound == 1u && directory.TakeClearSeen(), "unbound: a missed key the binder deferred was inserted or the seen table was kept");
    Expect(directory.Totals().inserts == inserts, "unbound: a deferred key was inserted without a slot");
    slots.reason = GpuImages::ClearedDepth;
    directory.NoteMisses(misses);
    Expect(directory.Bind(slots.Binder(), GpuImages::BindBudget) == 0u && !directory.Present(key) && directory.Totals().clearedDepths == 1u && directory.Totals().unbound == 1u && directory.TakeClearSeen(), "cleared depth: a missed key of cleared depth was bound, counted as unbound, or the seen table was kept");
    slots.reason = "deferred";
    slots.refuse = false;
    directory.NoteMisses(misses);
    Expect(directory.Bind(slots.Binder(), GpuImages::BindBudget) == 1u && directory.Present(key), "unbound: the key reported again by the shader was not bound");

    auto refusedKey = key;
    refusedKey[Abi::InterfaceWord] ^= 0x5a5a5a5au;
    directory.Want(refusedKey);
    static_cast<void>(directory.Bind(slots.Binder(), GpuImages::BindBudget));
    const auto refusedValue = directory.Find(refusedKey);
    Expect(refusedValue.has_value() && refusedValue->fault == GpuImages::RefusedFault && directory.Totals().refusals == 1u, "refused: a key without an interface was not inserted with a fault");
}

struct StableSlots {
    std::uint32_t next = 1;
    std::uint32_t generation = 0;
    std::uint64_t calls = 0;
    std::uint64_t creating = 0;
    bool refuse = false;
    std::map<std::array<std::uint32_t, 8>, std::pair<std::uint32_t, std::shared_ptr<const void>>> assigned;

    GpuImages::Directory::Binder Binder() {
        return [this](const GpuImages::KeyRequests& requests, GpuImages::Bound& out, std::string& refusal) {
            ++calls;
            if (requests.creates) ++creating;
            if (refuse) {
                refusal = "no record";
                return false;
            }
            auto& slot = assigned[requests.image.words];
            if (slot.second == nullptr) {
                slot.first = next++;
                slot.second = std::make_shared<int>(static_cast<int>(slot.first));
            }
            out.slot = slot.first;
            out.samplerSlot = requests.sampled ? 7u : 0u;
            out.owner = slot.second;
            const auto at = generation;
            out.current = [this, at] { return generation == at; };
            return true;
        };
    }

    std::weak_ptr<const void> Move(std::uint32_t slot) {
        for (auto& [words, held] : assigned) {
            if (held.first != slot) continue;
            std::weak_ptr<const void> old = held.second;
            held.first = next++;
            held.second = std::make_shared<int>(static_cast<int>(held.first));
            return old;
        }
        return {};
    }
};

void testChurn(const Fixture& served) {
    const auto uses = GpuImages::UsesOf(InfoOf(served), served.capture->snapshot);
    if (uses.empty()) return;
    GpuImages::Primer primer(64u);
    for (const auto& record : served.guest.heap) primer.Note(record);
    GpuImages::Directory directory(64u, 256u);
    directory.Register(uses);
    static_cast<void>(directory.Prime(primer, GpuImages::PrimeBudget));
    StableSlots slots;
    const auto binder = slots.Binder();
    const auto live = directory.Bind(binder, GpuImages::BindBudget);
    Expect(live != 0u && directory.Live() == live, "churn: the primed keys were not bound");
    Expect(slots.creating == 0u, "churn: a primed key asked the binder to create a record");
    static_cast<void>(directory.Keys().TakeChanged());
    static_cast<void>(directory.TakeClearSeen());

    auto calls = slots.calls;
    Expect(directory.Check(3u, binder) == 0u && slots.calls == calls, "churn: an unchanged entry was bound again by the frame check, " + std::to_string(slots.calls - calls) + " binder calls");

    const auto before = directory.Totals();
    ++slots.generation;
    calls = slots.calls;
    const auto retired = directory.Check(4u, binder);
    const auto& after = directory.Totals();
    Expect(retired == 0u && after.retires == before.retires && after.inserts == before.inserts && after.reinserts == before.reinserts, "churn: a record generation change with the same slot retired or re-inserted entries, " + std::to_string(after.retires - before.retires) + " retired");
    Expect(directory.Live() == live && directory.Wanted() == 0u && directory.Pending() == 0u, "churn: a generation change with the same slot dropped entries, wanted keys again or held bindings");
    Expect(after.refreshes - before.refreshes == live && after.updates == before.updates, "churn: the entries were not refreshed in place");
    Expect(slots.calls - calls == live && slots.creating == 0u, "churn: the frame check did not look each changed entry up once, or asked to create a record");
    Expect(directory.Keys().TakeChanged().empty() && !directory.TakeClearSeen(), "churn: a refresh in place rewrote table buckets or cleared the seen table");
    calls = slots.calls;
    static_cast<void>(directory.Check(5u, binder));
    Expect(slots.calls == calls, "churn: a refreshed entry was looked up again without a change");

    const auto key = KeyOf(served, 0u, uses[0]);
    const auto found = directory.Find(key);
    Expect(found.has_value(), "moved: the first record's key is not live");
    if (!found.has_value()) return;
    const auto oldSlot = found->slot;
    const auto oldOwner = slots.Move(oldSlot);
    const auto beforeMove = directory.Totals();
    ++slots.generation;
    Expect(directory.Check(6u, binder) == 0u, "moved: a moved image retired its entry instead of rebinding it");
    const auto moved = directory.Find(key);
    const auto& afterMove = directory.Totals();
    const auto updated = afterMove.updates - beforeMove.updates;
    Expect(moved.has_value() && moved->slot != oldSlot && updated != 0u && afterMove.retires == beforeMove.retires, "moved: the moved image's entry kept its old slot");
    Expect(directory.Pending() == updated && !oldOwner.expired(), "moved: the old binding was not held until completion");
    Expect(!directory.Keys().TakeChanged().empty(), "moved: the rebound entry did not rewrite its bucket");
    Expect(directory.Release(5u) == 0u && !oldOwner.expired(), "moved: the old binding was released before its serial completed");
    Expect(directory.Release(6u) == updated && directory.Pending() == 0u && oldOwner.expired(), "moved: the old binding outlived completion");
    Expect(slots.creating == 0u, "moved: rebinding asked the binder to create a record");

    slots.refuse = true;
    ++slots.generation;
    Expect(directory.Check(7u, binder) == live && directory.Live() == 0u && directory.Wanted() == 0u && directory.TakeClearSeen(), "gone: entries without a record were not retired, were wanted again, or kept the seen table");
    Expect(directory.Dead() == live && slots.creating == 0u, "gone: entries without a record were not retired in place, or asked for a new record");
    Expect(directory.Release(7u) == live && directory.Pending() == 0u, "gone: retired bindings were not released at completion");
    slots.refuse = false;
    std::vector<AgcDriver::Graphics::DeviceImageMiss> misses{{key, 0x40u}};
    directory.NoteMisses(misses);
    Expect(directory.Bind(binder, GpuImages::BindBudget) == 1u && directory.Present(key) && slots.creating == 1u, "gone: a key the shader missed was not bound with creation allowed");
}

Abi::Key RefusedKey(const Abi::Key& base, std::uint32_t index) {
    auto key = base;
    key[Abi::InterfaceWord] ^= 0x5a5a5a5au + index;
    key[Abi::InterfaceWord + 1u] ^= 0xa5a5a5a5u;
    return key;
}

void InsertMissed(GpuImages::Directory& directory, const Abi::Key& key, const GpuImages::Directory::Binder& binder) {
    std::vector<AgcDriver::Graphics::DeviceImageMiss> misses{{key, 0x40u}};
    directory.NoteMisses(misses);
    static_cast<void>(directory.Bind(binder, GpuImages::BindBudget));
}

std::vector<std::uint32_t> UsedStamps(const GpuImages::Directory& directory, std::span<const Abi::Key> stamped, std::uint64_t frame) {
    std::vector<std::uint32_t> used(directory.Keys().Buckets(), 0u);
    for (const auto& key : stamped) {
        if (const auto bucket = directory.Keys().BucketOf(key); bucket.has_value()) used[*bucket] = Abi::FrameStamp(frame);
    }
    return used;
}

void testEviction(const Fixture& served) {
    const auto uses = GpuImages::UsesOf(InfoOf(served), served.capture->snapshot);
    if (uses.empty()) return;
    const auto valid = KeyOf(served, 0u, uses[0]);
    Slots slots;
    const auto binder = slots.Binder();

    GpuImages::Directory aged(16u, 256u);
    aged.Advance(10u, 1u);
    std::vector<Abi::Key> keys;
    for (std::uint32_t index = 0; index < 10u; ++index) keys.push_back(RefusedKey(valid, index));
    for (std::uint32_t index = 0; index < 6u; ++index) InsertMissed(aged, keys[index], binder);
    const auto smallLayout = aged.Keys().Layout();
    const auto smallUsed = UsedStamps(aged, std::span(keys).first(6u), 12u);
    for (std::uint32_t index = 6; index < 10u; ++index) InsertMissed(aged, keys[index], binder);
    Expect(aged.Live() == 10u && aged.Keys().Buckets() > 16u && aged.Keys().Layout() != smallLayout, "eviction: the ten keys did not grow the table");
    Expect(aged.LastUsed(keys[0]) == std::optional<std::uint64_t>(10u), "eviction: an inserted key does not carry its insert frame");
    aged.Advance(80u, 2u);
    Expect(aged.NoteUsed(smallUsed, smallLayout) == 0u && aged.Totals().staleReads == 1u && aged.Live() == 10u && aged.Totals().evictedUnused == 0u, "stamps: a readback of the layout before the growth was applied");
    const auto stamps = UsedStamps(aged, std::span(keys).first(5u), 78u);
    Expect(aged.NoteUsed(stamps, aged.Keys().Layout()) == 5u && aged.Totals().stampsRead == 5u && aged.Totals().usedReads == 1u, "stamps: the readback after the growth did not map to the five stamped keys");
    Expect(aged.LastUsed(keys[0]) == std::optional<std::uint64_t>(78u) && aged.LastUsed(keys[4]) == std::optional<std::uint64_t>(78u), "stamps: a stamped key's last use is not the stamped frame");
    Expect(aged.Live() == 10u && aged.Totals().evictedUnused == 0u && aged.Pending() == 0u && aged.Present(keys[5]), "eviction: keys unused for 64 frames were evicted from a table below three quarters of its cap");
    aged.Advance(150u, 3u);
    InsertMissed(aged, keys[0], binder);
    Expect(aged.LastUsed(keys[0]) == std::optional<std::uint64_t>(150u), "eviction: a miss on a live key did not mark it used");

    GpuImages::Directory crowded(16u, 16u);
    for (std::uint32_t index = 0; index < 7u; ++index) {
        crowded.Advance(index + 1u, index + 1u);
        InsertMissed(crowded, keys[index], binder);
    }
    crowded.Advance(90u, 9u);
    const auto recent = UsedStamps(crowded, std::span(keys).subspan(5u, 2u), 89u);
    Expect(crowded.NoteUsed(recent, crowded.Keys().Layout()) == 2u, "pressure stamps: the two stamped keys were not read");
    Expect(crowded.Live() == 6u && crowded.Totals().evictedUnused == 1u && !crowded.Present(keys[0]) && crowded.Present(keys[1]) && crowded.Present(keys[5]) && crowded.Present(keys[6]), "pressure stamps: unused keys were not evicted oldest first only down to three quarters of the cap");
    Expect(crowded.Pending() == 1u && crowded.Release(8u) == 0u && crowded.Release(9u) == 1u, "pressure stamps: the evicted binding was not held until its serial completed");
    std::vector<AgcDriver::Graphics::DeviceImageMiss> evictedMiss{{keys[0], 0x40u}, {RefusedKey(valid, 40u), 0x44u}};
    const auto before = crowded.Totals();
    crowded.NoteMisses(evictedMiss);
    Expect(crowded.Totals().missesEvicted == before.missesEvicted + 1u && crowded.Totals().missesOther == before.missesOther + 1u && crowded.Totals().missesChanged == before.missesChanged, "census: a miss on an evicted key and a new key were not split");

    GpuImages::Directory pressed(16u, 16u);
    Expect(pressed.Capacity() == 8u, "pressure: the cap is not half the maximum buckets");
    for (std::uint32_t index = 0; index < 7u; ++index) {
        pressed.Advance(index + 1u, index + 1u);
        InsertMissed(pressed, keys[index], binder);
    }
    Expect(pressed.Live() == 7u && pressed.Evict() == 3u && pressed.Live() == 4u && pressed.Totals().evictedPressure == 3u, "pressure: a table above three quarters of its cap was not cut to half");
    Expect(!pressed.Present(keys[0]) && !pressed.Present(keys[2]) && pressed.Present(keys[3]) && pressed.Present(keys[6]), "pressure: the evicted keys were not the least recently used");
    Expect(pressed.Evict() == 0u, "pressure: a table at half its cap was evicted again");

    GpuImages::Directory full(16u, 16u);
    for (std::uint32_t index = 0; index < 8u; ++index) {
        full.Advance(index + 1u, index + 1u);
        InsertMissed(full, keys[index], binder);
    }
    Expect(full.Live() == 8u, "full: the table did not fill to its cap");
    const auto calls = slots.calls;
    full.Want(valid);
    Expect(full.Bind(binder, GpuImages::BindBudget) == 0u && slots.calls == calls && !full.Present(valid) && full.Totals().primeSkips == 1u, "full: a primed key over the cap was bound");
    full.Advance(20u, 20u);
    InsertMissed(full, valid, binder);
    Expect(slots.calls == calls + 1u && full.Present(valid) && full.Totals().full == 0u, "full: a missed key over the cap was not bound once after an eviction");
    Expect(full.Totals().evictedPressure == 4u && full.Live() == 5u && !full.Present(keys[0]) && full.Present(keys[7]), "full: the missed key did not evict the least recently used half");
}

void testRetireInPlace(const Fixture& served) {
    const auto uses = GpuImages::UsesOf(InfoOf(served), served.capture->snapshot);
    if (uses.empty()) return;
    const auto valid = KeyOf(served, 0u, uses[0]);
    Slots slots;
    const auto binder = slots.Binder();
    std::vector<Abi::Key> keys;
    for (std::uint32_t index = 0; index < 9u; ++index) keys.push_back(RefusedKey(valid, index));

    GpuImages::Directory directory(64u, 256u);
    directory.Advance(1u, 1u);
    for (std::uint32_t index = 0; index < 4u; ++index) InsertMissed(directory, keys[index], binder);
    static_cast<void>(directory.Keys().TakeChanged());
    static_cast<void>(directory.TakeClearSeen());
    const auto layout = directory.Keys().Layout();
    Expect(directory.Retire([&](const Abi::Key& candidate) { return candidate == keys[0]; }, 2u) == 1u, "in place: the key was not retired");
    const auto marked = directory.Keys().Find(keys[0]);
    Expect(directory.Keys().Layout() == layout && !directory.Keys().Rebuilt() && directory.Dead() == 1u && !directory.Present(keys[0]) && !directory.Find(keys[0]).has_value(), "in place: retiring a key rebuilt the table or left the key live");
    Expect(marked.has_value() && marked->samplerSlot == GpuImages::DeadSamplerSlot && static_cast<std::uint32_t>(marked->samplerSlot + 1u) == 0u, "in place: the retired key's bucket does not read as a miss to the lookup");
    Expect(directory.Keys().TakeChanged().size() == 1u && directory.TakeClearSeen(), "in place: the retired key's bucket was not rewritten alone, or the seen table was kept");
    InsertMissed(directory, keys[0], binder);
    Expect(directory.Present(keys[0]) && directory.Dead() == 0u && directory.Totals().revived == 1u && directory.Keys().Layout() == layout, "in place: a missed dead key was not bound again in its own bucket");

    Expect(directory.Retire([&](const Abi::Key& candidate) { return candidate == keys[1] || candidate == keys[2]; }, 3u) == 2u && directory.Dead() == 2u, "compact: two keys were not retired in place");
    Expect(directory.Compact() == 0u && directory.Dead() == 2u, "compact: dead keys were dropped before 64 frames had passed");
    directory.Advance(80u, 4u);
    Expect(directory.Compact() == 2u && directory.Dead() == 0u && directory.Keys().Entries() == 2u && directory.Keys().Layout() != layout && directory.Totals().compactions == 1u, "compact: the dead keys were not dropped once they were a quarter of the table");
    Expect(!directory.Keys().Find(keys[1]).has_value() && directory.Present(keys[0]) && directory.Present(keys[3]), "compact: the wrong keys left the table");

    GpuImages::Directory full(16u, 16u);
    for (std::uint32_t index = 0; index < 7u; ++index) {
        full.Advance(index + 1u, index + 1u);
        InsertMissed(full, keys[index], binder);
    }
    Expect(full.Retire([&](const Abi::Key& candidate) { return candidate == keys[0] || candidate == keys[1] || candidate == keys[2]; }, 8u) == 3u && full.Keys().Entries() == 7u && full.Dead() == 3u, "full: the retired keys did not stay in their buckets");
    InsertMissed(full, keys[7], binder);
    InsertMissed(full, keys[8], binder);
    Expect(full.Present(keys[7]) && full.Present(keys[8]) && full.Totals().full == 0u && full.Totals().compactions == 1u && full.Dead() == 0u, "full: an insert into a table holding dead keys did not drop them and go in");
}

struct RecordSlots {
    std::map<std::array<std::uint32_t, 8>, std::shared_ptr<int>> records;
    std::map<const void*, std::uint32_t> generations;
    std::set<const void*> retired;
    std::uint32_t next = 1;
    std::uint64_t calls = 0;
    std::uint64_t creating = 0;

    void Retire(const void* record) {
        retired.insert(record);
        ++generations[record];
    }

    GpuImages::Directory::Binder Binder() {
        return [this](const GpuImages::KeyRequests& requests, GpuImages::Bound& out, std::string& refusal) {
            ++calls;
            if (requests.creates) ++creating;
            auto& record = records[requests.image.words];
            const bool gone = record != nullptr && retired.contains(record.get());
            if (gone && !requests.creates) {
                refusal = "no record";
                return false;
            }
            if (record == nullptr || gone) record = std::make_shared<int>(static_cast<int>(next++));
            out.slot = static_cast<std::uint32_t>(*record);
            out.samplerSlot = requests.sampled ? 7u : 0u;
            out.owner = record;
            out.source = record.get();
            const auto at = generations[record.get()];
            out.current = [this, source = record.get(), at] { return generations[source] == at; };
            return true;
        };
    }
};

void testChangedRecords(const Fixture& served) {
    const auto uses = GpuImages::UsesOf(InfoOf(served), served.capture->snapshot);
    if (uses.empty()) return;
    GpuImages::Primer primer(64u);
    for (const auto& record : served.guest.heap) primer.Note(record);
    GpuImages::Directory directory(64u, 256u);
    directory.Register(uses);
    directory.Advance(1u, 1u);
    static_cast<void>(directory.Prime(primer, GpuImages::PrimeBudget));
    RecordSlots slots;
    const auto binder = slots.Binder();
    const auto live = directory.Bind(binder, GpuImages::BindBudget);
    Expect(live != 0u && directory.Live() == live, "changed: the primed keys were not bound");
    const auto key = KeyOf(served, 0u, uses[0]);
    GpuImages::KeyRequests requests;
    std::string refusal;
    const bool requested = GpuImages::RequestsFor(key, requests, refusal) && !requests.settled;
    Expect(requested, "changed: the first record's key has no image request");
    if (!requested) return;
    const void* source = slots.records[requests.image.words].get();
    Expect(directory.Present(key) && source != nullptr, "changed: the first record's key is not bound to a record");
    if (source == nullptr) return;

    const void* unrelated = &slots;
    auto calls = slots.calls;
    Expect(directory.CheckChanged(std::vector<const void*>{unrelated}, 2u, binder) == 0u && slots.calls == calls && directory.Totals().rechecked == 0u, "changed: a record with no bound keys looked entries up");

    ++slots.generations[source];
    const auto before = directory.Totals();
    Expect(directory.CheckChanged(std::vector<const void*>{source, source}, 2u, binder) == 0u, "changed: a record raised in place retired its keys");
    const auto rechecked = directory.Totals().rechecked - before.rechecked;
    Expect(rechecked != 0u && rechecked < live && slots.calls - calls == rechecked, "changed: the keys of the changed record were not looked up once each, or other keys were, " + std::to_string(rechecked) + " rechecked");
    Expect(directory.Totals().refreshes - before.refreshes == rechecked && directory.Live() == live && directory.Totals().retires == before.retires, "changed: the raised record's keys were not refreshed in place");

    slots.Retire(source);
    const auto creating = slots.creating;
    Expect(directory.CheckChanged(std::vector<const void*>{source}, 3u, binder) == rechecked && !directory.Present(key) && directory.Dead() == rechecked && slots.creating == creating, "changed: keys whose record went away were not retired in place, or a record was created for them");
    const auto dead = directory.Keys().Find(key);
    Expect(dead.has_value() && dead->samplerSlot == GpuImages::DeadSamplerSlot, "changed: the retired key's bucket was not marked dead");
    calls = slots.calls;
    Expect(directory.CheckChanged(std::vector<const void*>{source}, 3u, binder) == 0u && slots.calls == calls, "changed: retired keys were still indexed under their old record");

    std::vector<AgcDriver::Graphics::DeviceImageMiss> misses{{key, 0x40u}};
    directory.NoteMisses(misses);
    Expect(directory.Bind(binder, GpuImages::BindBudget) == 1u && directory.Present(key) && slots.creating == creating + 1u && directory.Totals().revived == 1u, "changed: the missed key was not bound to a new record in its own bucket");
    const void* created = slots.records[requests.image.words].get();
    Expect(created != source, "changed: the missed key did not get a new record");
    ++slots.generations[created];
    Expect(directory.CheckChanged(std::vector<const void*>{created}, 4u, binder) == 0u && directory.Present(key) && directory.Totals().refreshes - before.refreshes == rechecked + 1u, "changed: the key was not rechecked under its new record");
}

void testPrimeBound(const Fixture& served) {
    const auto uses = GpuImages::UsesOf(InfoOf(served), served.capture->snapshot);
    if (uses.empty()) return;
    GpuImages::Primer primer(64u);
    for (const auto& record : served.guest.heap) primer.Note(record);
    const auto everything = 6u * uses.size();
    GpuImages::Directory directory(64u, 256u);
    directory.Register(uses);
    directory.Advance(1u, 1u);
    const auto first = directory.Prime(primer, 4u);
    Expect(first != 0u && first <= 4u, "prime: the first frame primed nothing or more than its budget");
    Expect(directory.Prime(primer, 4u) == 0u, "prime: a second prime in the same frame exceeded the frame's budget");
    std::size_t total = first;
    for (std::uint64_t frame = 2; frame < 40u && total < everything; ++frame) {
        directory.Advance(frame, frame);
        const auto primed = directory.Prime(primer, 4u);
        Expect(primed <= 4u, "prime: a frame primed more than its budget");
        total += primed;
    }
    Expect(total == everything, "prime: the budgeted frames did not prime every key in the end");

    GpuImages::Directory small(16u, 16u);
    small.Register(uses);
    small.Advance(1u, 1u);
    const auto capped = small.Prime(primer, GpuImages::PrimeBudget);
    Expect(capped <= small.Capacity() / 2u && small.Wanted() <= small.Capacity() / 2u, "prime: priming went past half the cap");
    small.Advance(2u, 2u);
    Expect(small.Prime(primer, GpuImages::PrimeBudget) == 0u || small.Wanted() <= small.Capacity() / 2u, "prime: a later frame primed past half the cap");
}

void testRequests(const Fixture& served) {
    const auto uses = GpuImages::UsesOf(InfoOf(served), served.capture->snapshot);
    if (uses.empty()) return;
    const auto& use = uses[0];
    GpuImages::KeyRequests requests;
    std::string refusal;
    const auto key = KeyOf(served, 1u, use);
    const bool accepted = GpuImages::RequestsFor(key, requests, refusal);
    Expect(accepted, "requests: the record's key was refused: " + refusal);
    Expect(requests.settled || (requests.image.kind >= Heap::FirstImageKind && requests.image.kind <= Heap::LastSampledKind), "requests: the image request is not a sampled kind");
    Expect(requests.settled || std::equal(requests.image.words.begin(), requests.image.words.begin() + 3, key.begin()), "requests: the image request does not carry the key's T# words");
    Expect(requests.sampled == (use.samplerClass != Bindless::NoSamplerClass), "requests: the sampler request does not follow the use's sampler class");
}

struct HostTables {
    std::uint64_t begin = 0;
    std::uint64_t end = 0;
    std::uint64_t gpuBegin = 0;
    std::uint64_t gpuEnd = 0;
    std::uint64_t reads = 0;
};

GpuImages::TableRead HostTable(void* context, std::uint64_t address, std::uint32_t* words, std::size_t count) {
    auto& host = *static_cast<HostTables*>(context);
    ++host.reads;
    const auto last = address + count * sizeof(std::uint32_t);
    if (address < host.gpuEnd && last > host.gpuBegin) return GpuImages::TableRead::GpuWritten;
    if (address < host.begin || last > host.end) return GpuImages::TableRead::Unreadable;
    std::memcpy(words, reinterpret_cast<const void*>(static_cast<std::uintptr_t>(address)), count * sizeof(std::uint32_t));
    return GpuImages::TableRead::Ok;
}

HostTables HostOf(const Fixture& fixture) {
    return {Address(&fixture.guest), Address(&fixture.guest) + sizeof(Guest), 0u, 0u, 0u};
}

std::shared_ptr<const GpuImages::KeySet> FormOn(const Fixture& fixture, HostTables& host, GpuImages::FormNotes& notes) {
    return GpuImages::FormKeys(*fixture.capture->plan, InfoOf(fixture), fixture.capture->snapshot, fixture.userData, Address(fixture.Code().data()), GpuImages::TableSource{&HostTable, &host}, notes);
}

std::set<Abi::Key> ExpectedKeys(const Fixture& fixture) {
    std::set<Abi::Key> expected;
    for (const auto& use : GpuImages::UsesOf(InfoOf(fixture), fixture.capture->snapshot)) {
        for (std::uint32_t record = 0; record < Records; ++record) expected.insert(KeyOf(fixture, record, use));
    }
    return expected;
}

std::set<std::array<std::uint32_t, 8>> Relative(const std::set<std::array<std::uint32_t, 8>>& words) {
    if (words.empty()) return {};
    const auto baseOf = [](const std::array<std::uint32_t, 8>& descriptor) {
        return (static_cast<std::uint64_t>(descriptor[1] & 0xffu) << 32u) | descriptor[0];
    };
    auto first = ~std::uint64_t{0};
    for (const auto& descriptor : words) first = std::min(first, baseOf(descriptor));
    std::set<std::array<std::uint32_t, 8>> relative;
    for (auto descriptor : words) {
        const auto delta = baseOf(descriptor) - first;
        descriptor[0] = static_cast<std::uint32_t>(delta);
        descriptor[1] = (descriptor[1] & ~0xffu) | static_cast<std::uint32_t>((delta >> 32u) & 0xffu);
        relative.insert(descriptor);
    }
    return relative;
}

std::set<std::array<std::uint32_t, 8>> TableWords(const Fixture& cpu) {
    std::set<std::array<std::uint32_t, 8>> read;
    for (const auto& table : cpu.capture->snapshot.tables.tables) {
        for (std::uint32_t record = 0; record < table.keys && record < table.codes.size(); ++record) {
            const auto code = table.codes[record];
            if ((code & 0x80000000u) != 0u || code >= table.words.size()) continue;
            std::array<std::uint32_t, 8> masked{};
            for (std::uint32_t word = 0; word < masked.size(); ++word) masked[word] = Bindless::MaskedDescriptorWord(word, table.words[code].dwords[word]);
            read.insert(masked);
        }
    }
    return read;
}

std::set<std::array<std::uint32_t, 8>> KeyWords(const std::set<Abi::Key>& keys) {
    std::set<std::array<std::uint32_t, 8>> words;
    for (const auto& key : keys) {
        std::array<std::uint32_t, 8> descriptor{};
        std::copy_n(key.begin(), descriptor.size(), descriptor.begin());
        words.insert(descriptor);
    }
    return words;
}

void testKeyForming(const Fixture& served, const Fixture& cpu) {
    auto host = HostOf(served);
    GpuImages::FormNotes notes;
    const auto set = FormOn(served, host, notes);
    Expect(set != nullptr && notes.tables == 1u, "keys: the served stage's table was not read once");
    if (set == nullptr) return;
    const auto expected = ExpectedKeys(served);
    std::set<Abi::Key> formed;
    bool hashed = true;
    for (const auto& streamKey : set->keys) {
        formed.insert(streamKey.key);
        hashed = hashed && streamKey.hash == Abi::Hash(streamKey.key);
    }
    Expect(!expected.empty() && formed == expected && formed.size() == set->keys.size(), "keys: the formed keys are not every record's T# with every use, " + std::to_string(formed.size()) + " formed, " + std::to_string(expected.size()) + " expected");
    Expect(hashed, "keys: a formed key carries a hash other than the shader's");
    const auto uses = GpuImages::UsesOf(InfoOf(served), served.capture->snapshot);
    for (const auto& use : uses) {
        const auto id = static_cast<std::uint64_t>(use.interfaceId);
        Expect(ShaderRecompiler::ResourceMaterializer::FindBindlessInterface(id) != nullptr, "keys: a use's interface id is not the one the shader registered");
    }
    const auto& tables = cpu.capture->snapshot.tables.tables;
    Expect(tables.size() == 1u && tables[0].keys == Records, "keys: the CPU table path did not read the same eight records");
    if (tables.size() != 1u) return;
    const auto cpuWords = TableWords(cpu);
    const auto keyWords = KeyWords(formed);
    Expect(!cpuWords.empty() && Relative(cpuWords) == Relative(keyWords), "keys: the T#s behind the keys are not the ones the CPU table path read, " + std::to_string(keyWords.size()) + " against " + std::to_string(cpuWords.size()));
    GpuImages::FormNotes again;
    const auto second = FormOn(served, host, again);
    Expect(second != nullptr && second->keys == set->keys && second->id != set->id, "keys: forming twice over unchanged memory gave different keys");
}

void testDrawStage(const Fixture& pixel, const Fixture& cpu) {
    Expect(pixel.result != nullptr && pixel.result->bindlessHeap, "draw stage: the pixel stage was not lowered to the GPU image table");
    Expect(pixel.capture->snapshot.tables.tables.empty(), "draw stage: the pixel stage resolved its table on the CPU");
    Expect(GpuImages::Served(pixel.result.get(), InfoOf(pixel)), "draw stage: the pixel stage does not count as served");
    Expect(ReadLists::Ineligible(pixel.capture->snapshot) == nullptr, "draw stage: the served pixel snapshot is ineligible for a read list");
    const char* refusal = nullptr;
    const auto shape = ReadLists::ShapeFor(pixel.capture->plan, static_cast<std::uint32_t>(pixel.capture->snapshot.userData.size()), refusal, true);
    Expect(shape != nullptr, std::string("draw stage: the served pixel stage's read list shape was refused: ") + (refusal != nullptr ? refusal : "?"));
    if (shape != nullptr) {
        const auto regions = Regions(pixel);
        refusal = nullptr;
        const auto list = ReadLists::Compile(shape, pixel.capture->snapshot.userData, regions, &pixel.capture->snapshot, refusal);
        Expect(list != nullptr, std::string("draw stage: the served pixel stage's read list did not compile: ") + (refusal != nullptr ? refusal : "?"));
        if (list != nullptr) {
            CountedReads counted{Address(pixel.guest.heap.data()), Address(pixel.guest.heap.data()) + sizeof(pixel.guest.heap)};
            ReadLists::RunState state;
            Expect(ReadLists::Run(*list, pixel.capture->snapshot.userData, ReadLists::Reader{&CountedRead, &counted}, state) == ReadLists::Outcome::Hit && counted.tableReads == 0u, "draw stage: the read list missed or read the table's T# words");
        }
    }
    auto host = HostOf(pixel);
    GpuImages::FormNotes notes;
    const auto set = FormOn(pixel, host, notes);
    std::set<Abi::Key> formed;
    if (set != nullptr) {
        for (const auto& streamKey : set->keys) formed.insert(streamKey.key);
    }
    const auto cpuWords = TableWords(cpu);
    const auto uses = GpuImages::UsesOf(InfoOf(pixel), pixel.capture->snapshot);
    Expect(set != nullptr && !cpuWords.empty() && Relative(KeyWords(formed)) == Relative(cpuWords) && formed.size() == cpuWords.size() * uses.size(), "draw stage: the pixel stage's keys are not the T#s the CPU table path reads for it, with its uses: " + std::to_string(formed.size()) + " keys, " + std::to_string(cpuWords.size()) + " T#s");
}

void testGpuWrittenTable(const Fixture& served) {
    auto host = HostOf(served);
    host.gpuBegin = Address(served.guest.heap.data()) + 64u;
    host.gpuEnd = host.gpuBegin + 4u;
    GpuImages::FormNotes notes;
    const auto set = FormOn(served, host, notes);
    Expect(set != nullptr && set->keys.empty() && notes.tables == 0u && notes.skipped[static_cast<std::size_t>(GpuImages::TableSkip::GpuWritten)] == 1u, "gpu-written: a table with a GPU-written record formed keys instead of staying on the miss path");
    const auto& plan = *served.capture->plan;
    if (plan.info.images.empty() || plan.info.images[0].source >= plan.descriptorSources.size() || !plan.descriptorSources[plan.info.images[0].source].tableColumn.has_value()) return;
    if (plan.descriptorSources[plan.info.images[0].source].tableColumn->maxKey != 0xffffffffu) return;
    auto& guest = const_cast<Guest&>(served.guest);
    const auto saved = guest.srt[2];
    guest.srt[2] = ShaderRecompiler::ImageTableAbi::MaxKeys + 1u;
    auto large = HostOf(served);
    GpuImages::FormNotes largeNotes;
    const auto none = FormOn(served, large, largeNotes);
    Expect(none != nullptr && none->keys.empty() && largeNotes.skipped[static_cast<std::size_t>(GpuImages::TableSkip::TooLarge)] == 1u && large.reads < 64u, "too large: a table past the CPU path's key limit was read");
    guest.srt[2] = 512u;
    auto medium = HostOf(served);
    GpuImages::FormNotes mediumNotes;
    const auto skipped = FormOn(served, medium, mediumNotes);
    guest.srt[2] = saved;
    Expect(skipped != nullptr && skipped->keys.empty() && mediumNotes.skipped[static_cast<std::size_t>(GpuImages::TableSkip::TooLarge)] == 1u && medium.reads < 64u, "too large: a table past the stream-order key cap was read");
}

struct OrderedRecords {
    std::map<std::array<std::uint32_t, 8>, std::shared_ptr<int>> records;
    std::map<const void*, std::uint32_t> generations;
    std::set<const void*> moved;
    std::uint32_t next = 1;
    std::uint64_t calls = 0;
    std::uint64_t creating = 0;

    GpuImages::Directory::Binder Binder() {
        return [this](const GpuImages::KeyRequests& requests, GpuImages::Bound& out, std::string&) {
            ++calls;
            if (requests.creates) ++creating;
            auto& record = records[requests.image.words];
            if (record == nullptr || moved.contains(record.get())) record = std::make_shared<int>(static_cast<int>(next++));
            out.slot = static_cast<std::uint32_t>(*record);
            out.samplerSlot = requests.sampled ? 7u : 0u;
            out.owner = record;
            out.source = record.get();
            const auto at = generations[record.get()];
            out.current = [this, source = record.get(), at] { return generations[source] == at; };
            return true;
        };
    }
};

void testStreamOrder(const Fixture& served) {
    auto host = HostOf(served);
    GpuImages::FormNotes notes;
    const auto set = FormOn(served, host, notes);
    if (set == nullptr || set->keys.empty()) {
        Expect(false, "stream order: no keys to bind");
        return;
    }
    const auto count = set->keys.size();
    GpuImages::Directory directory(64u, 256u);
    directory.Advance(1u, 1u);
    OrderedRecords records;
    const auto binder = records.Binder();
    Expect(directory.BindInOrder(*set, binder, 1u, 10u) == count, "stream order: the absent keys were not all inserted");
    const auto inserted = directory.TakeInserted();
    const auto changed = directory.Keys().TakeChanged();
    Expect(directory.Totals().keysInserted == count && directory.Live() == count && records.creating == records.calls, "stream order: the absent keys were not bound with creation allowed");
    Expect(inserted.size() == count && std::ranges::all_of(changed, [&](std::uint32_t bucket) { return std::ranges::find(inserted, bucket) != inserted.end(); }), "stream order: an insert changed a bucket other than its own empty one");
    Expect(directory.TakeCauses() == 0u, "stream order: inserting absent keys needs a stream publication, which would break an open pass");
    for (const auto& streamKey : set->keys) Expect(directory.Ordered(streamKey.key), "stream order: an inserted key is not ordered");

    auto calls = records.calls;
    Expect(directory.BindInOrder(*set, binder, 1u, 10u) == 0u && records.calls == calls && directory.Totals().setsCurrent == 1u, "stream order: a current key set was checked key by key or bound again");
    Expect(directory.BindInOrder(*set, binder, 1u, 11u) == 0u && records.calls == calls && directory.Totals().keysCurrent == 2u * count, "stream order: current keys were bound again after a write elsewhere");
    Expect(directory.Keys().TakeChanged().empty() && directory.TakeInserted().empty(), "stream order: current keys changed table buckets");

    GpuImages::KeyRequests requests;
    std::string refusal;
    const bool requested = GpuImages::RequestsFor(set->keys.front().key, requests, refusal) && !requests.settled;
    Expect(requested, "stream order: the first key has no image request");
    if (!requested) return;
    const void* source = records.records[requests.image.words].get();
    ++records.generations[source];
    directory.NoteRecordChanges();
    const auto before = directory.Totals();
    calls = records.calls;
    Expect(directory.BindInOrder(*set, binder, 2u, 11u) != 0u, "stream order: a changed record was not rebound");
    const auto refreshed = directory.Totals().keysRefreshed - before.keysRefreshed;
    Expect(refreshed != 0u && refreshed < count && records.calls - calls == refreshed && directory.Totals().keysRebound == before.keysRebound, "stream order: the keys of the raised record were not refreshed in place once each");
    Expect(directory.Keys().TakeChanged().empty() && directory.TakeCauses() == 0u && directory.Pending() == 0u, "stream order: a refresh in place rewrote a bucket or held a binding");

    records.moved.insert(source);
    ++records.generations[source];
    directory.NoteRecordChanges();
    const auto oldSlot = directory.Find(set->keys.front().key);
    Expect(directory.BindInOrder(*set, binder, 3u, 11u) != 0u, "stream order: a moved record was not rebound");
    const auto rebound = directory.Totals().keysRebound - before.keysRebound;
    const auto newSlot = directory.Find(set->keys.front().key);
    Expect(rebound == refreshed && oldSlot.has_value() && newSlot.has_value() && newSlot->slot != oldSlot->slot, "stream order: the keys of the moved record did not move to the new slot");
    Expect(!directory.Keys().TakeChanged().empty() && (directory.TakeCauses() & (1u << static_cast<std::uint32_t>(GpuImages::PassCause::SlotChange))) != 0u && directory.TakeInserted().empty(), "stream order: a slot change was not published in the stream as a slot change");
    Expect(directory.Pending() == rebound && directory.Release(2u) == 0u && directory.Release(3u) == rebound, "stream order: the old bindings were not held until the operation's serial completed");

    std::vector<GpuImages::StreamKey> extra(set->keys.begin(), set->keys.end());
    auto fresh = set->keys.front().key;
    fresh[0] ^= 0x100u;
    extra.push_back(GpuImages::Hashed(fresh));
    GpuImages::KeySet grown{extra, set->id + 1000u};
    const auto liveBefore = directory.Live();
    Expect(directory.BindInOrder(grown, binder, 4u, 11u) == 1u && directory.Live() == liveBefore + 1u && directory.TakeInserted().size() == 1u && directory.TakeCauses() == 0u, "stream order: a new key in a known set was not inserted alone without a stream publication");
    Expect(directory.Totals().keysChecked == directory.Totals().keysCurrent + directory.Totals().keysRefreshed + directory.Totals().keysRebound + directory.Totals().keysInserted + directory.Totals().keysUnbound, "census: the checked keys do not split into current, refreshed, rebound, inserted and unbound");
}

void testOrderedCheck(const Fixture& served) {
    auto host = HostOf(served);
    GpuImages::FormNotes notes;
    const auto set = FormOn(served, host, notes);
    if (set == nullptr || set->keys.empty()) return;
    GpuImages::Directory directory(64u, 256u);
    directory.Advance(1u, 1u);
    OrderedRecords records;
    const auto binder = records.Binder();
    static_cast<void>(directory.BindInOrder(*set, binder, 1u, 1u));
    for (auto& [words, record] : records.records) ++records.generations[record.get()];
    const auto calls = records.calls;
    Expect(directory.Check(2u, binder) == 0u && records.calls == calls, "ordered: the frame check rebound keys bound in stream order");
    static_cast<void>(directory.Check(2u, binder, true));
    Expect(records.calls > calls, "ordered: overflow check did not rebind stale ordered keys");
}

void testBindBenchmark(const Fixture& served) {
    const auto uses = GpuImages::UsesOf(InfoOf(served), served.capture->snapshot);
    if (uses.empty()) return;
    constexpr std::uint32_t Keys = 4096u;
    GpuImages::KeySet set;
    set.id = 77u;
    for (std::uint32_t index = 0; index < Keys; ++index) {
        auto key = KeyOf(served, index % Records, uses[index % uses.size()]);
        key[0] += index * 0x10u;
        set.keys.push_back(GpuImages::Hashed(key));
    }
    GpuImages::Directory directory(16384u, 16384u);
    directory.Advance(1u, 1u);
    StableSlots slots;
    const auto binder = slots.Binder();
    static_cast<void>(directory.BindInOrder(set, binder, 1u, 1u));
    Expect(directory.Live() == Keys, "benchmark: the key set did not bind, " + std::to_string(directory.Live()) + " live");
    constexpr std::uint64_t Rounds = 64u;
    const auto calls = slots.calls;
    const auto start = std::chrono::steady_clock::now();
    for (std::uint64_t round = 0; round < Rounds; ++round) static_cast<void>(directory.BindInOrder(set, binder, 1u, 2u + round));
    const auto perKey = static_cast<double>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - start).count()) / static_cast<double>(Rounds * Keys);
    const auto setStart = std::chrono::steady_clock::now();
    for (std::uint64_t round = 0; round < Rounds; ++round) static_cast<void>(directory.BindInOrder(set, binder, 1u, 1u + Rounds));
    const auto perSet = static_cast<double>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - setStart).count()) / static_cast<double>(Rounds);
    std::printf("gpu image keys: %.1f ns a current key checked in stream order, %.1f ns a current set\n", perKey, perSet);
    Expect(slots.calls == calls, "benchmark: a current key called the binder");
    Expect(perKey < 400.0, "benchmark: a current key took " + std::to_string(perKey) + " ns");
}

void testPrepareOnceSetCurrentAndPrimer(const Fixture& served) {
    const auto uses = GpuImages::UsesOf(InfoOf(served), served.capture->snapshot);
    if (uses.empty()) return;
    GpuImages::KeySet set;
    set.id = 88u;
    for (std::uint32_t index = 0; index < 8u; ++index) {
        auto key = KeyOf(served, index % Records, uses[index % uses.size()]);
        key[0] += index * 0x10u;
        set.keys.push_back(GpuImages::Hashed(key));
    }
    GpuImages::Directory directory(1024u, 1024u);
    directory.Advance(1u, 1u);
    const std::uint64_t boundAddress = 0x100000000ull;
    const std::uint64_t otherAddress = 0x200000000ull;
    const GpuImages::Directory::Binder rangedBinder = [&](const GpuImages::KeyRequests&, GpuImages::Bound& out, std::string&) {
        out.slot = 1u;
        out.samplerSlot = 1u;
        out.address = boundAddress;
        out.bytes = 4096u;
        out.refresh = [] { return false; };
        return true;
    };
    const auto initialSerial = Events::Shared().Serial();
    Expect(!directory.SetCurrent(set, initialSerial), "prepare once: set is not current before binding");
    static_cast<void>(directory.BindInOrder(set, rangedBinder, 1u, initialSerial));
    Expect(directory.SetCurrent(set, initialSerial), "prepare once: set is current after binding");
    const auto unrelatedSerial = Events::Shared().Note(otherAddress, 4096u);
    Expect(directory.SetCurrent(set, unrelatedSerial), "prepare once: unrelated write keeps set current");
    const auto touchedSerial = Events::Shared().Note(boundAddress, 4096u);
    Expect(!directory.SetCurrent(set, touchedSerial), "prepare once: write to bound range invalidates set");
    static_cast<void>(directory.BindInOrder(set, rangedBinder, 1u, touchedSerial));
    Expect(directory.SetCurrent(set, touchedSerial), "prepare once: set is current at new event serial");
    directory.NoteRecordChanges();
    Expect(!directory.SetCurrent(set, touchedSerial), "prepare once: record change invalidates set");
    static_cast<void>(directory.BindInOrder(set, rangedBinder, 1u, touchedSerial));
    Expect(directory.SetCurrent(set, touchedSerial), "prepare once: set is current again after rebind");

    GpuImages::Primer primer;
    const std::array<std::uint32_t, 8> desc{0x12340001u, 0x2000u, 0x3000u, 0x4000u, 0u, 0u, 0u, 0u};
    primer.Note(desc);
    const auto endAfterFirst = primer.End();
    primer.Note(desc);
    Expect(primer.End() == endAfterFirst, "prepare once: repeated descriptor hits primer cache");

    constexpr std::uint64_t Ops = 100000u;
    std::uint64_t hits = 0;
    const auto start = std::chrono::steady_clock::now();
    for (std::uint64_t op = 0; op < Ops; ++op) {
        primer.Note(desc);
        if (directory.SetCurrent(set, touchedSerial)) ++hits;
    }
    const auto nsPerOp = static_cast<double>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - start).count()) / static_cast<double>(Ops);
    Expect(hits == Ops, "prepare once: all benchmark ops stayed current");
    std::printf("gpu image prepare-once micro-benchmark: %.1f ns per unchanged operation (Primer::Note + Directory::SetCurrent)\n", nsPerOp);
    Expect(nsPerOp < 200.0, "prepare once: unchanged op took " + std::to_string(nsPerOp) + " ns");
}

void testLiveSpansNoBacking(const Fixture& fixture) {
    const auto uses = GpuImages::UsesOf(InfoOf(fixture), fixture.capture->snapshot);
    Expect(!uses.empty(), "noBacking: expected at least one use");
    GpuImages::Directory directory(1024u, 1024u);
    directory.Advance(1u, 1u);
    const auto activeKey = KeyOf(fixture, 0u, uses[0]);
    Abi::Key refusedKey = activeKey;
    for (std::size_t i = 0; i < 8u; ++i) refusedKey[i] = 0u;
    GpuImages::KeySet set;
    set.id = 999u;
    set.keys.push_back(GpuImages::Hashed(activeKey));
    set.keys.push_back(GpuImages::Hashed(refusedKey));
    const GpuImages::Directory::Binder binder = [&](const GpuImages::KeyRequests& requests, GpuImages::Bound& out, std::string&) {
        out.slot = 1u;
        out.samplerSlot = requests.sampled ? 2u : 0u;
        if ((requests.image.flags & Heap::RequestFlag::Inactive) == 0u) {
            out.address = 0x100000u;
            out.bytes = 0x4000u;
        }
        return true;
    };
    directory.BindInOrder(set, binder, 1u, 1u);
    std::vector<std::pair<std::uint64_t, std::uint64_t>> spans;
    bool unbounded = true;
    directory.CopyLiveSpans(spans, unbounded);
    Expect(!unbounded, "noBacking: refused/inactive BindInOrder key made live spans unbounded");
    Expect(spans.size() == 1u && spans[0].first == 0x100000u && spans[0].second == 0x104000u, "noBacking: live spans did not match active key range");
    Expect(directory.OverlapsLive(0x100000u, 0x101000u), "overlapsLive: active span missed");
    Expect(!directory.OverlapsLive(0x0f0000u, 0x100000u), "overlapsLive: left boundary hit");
    Expect(!directory.OverlapsLive(0x104000u, 0x108000u), "overlapsLive: right boundary hit");
    Expect(directory.OverlapsLive(0u, ~std::uint64_t{0}), "overlapsLive: huge range missed active span");

    auto dupKey = activeKey;
    dupKey[0] += 0x100u;
    auto largeKey = activeKey;
    largeKey[0] += 0x200u;
    auto unboundedKey = activeKey;
    unboundedKey[0] += 0x300u;
    auto movedKey = activeKey;
    movedKey[0] += 0x400u;
    bool movedValid = true;
    std::uint64_t movedAddr = 0x50000000ull;
    const auto bindMulti = [&](const GpuImages::Key& k, std::uint64_t addr, std::uint64_t bytes, bool trackMoved = false) {
        GpuImages::KeySet single;
        single.id = static_cast<std::uint64_t>(k[0]) + 10000u;
        single.keys.push_back(GpuImages::Hashed(k));
        directory.BindInOrder(single, [&](const GpuImages::KeyRequests& requests, GpuImages::Bound& out, std::string&) {
            out.slot = 3u;
            out.samplerSlot = requests.sampled ? 4u : 0u;
            out.address = addr;
            out.bytes = bytes;
            if (trackMoved) out.current = [&] { return movedValid; };
            return true;
        }, 2u, 2u);
    };
    bindMulti(dupKey, 0x100000u, 0x4000u);
    bindMulti(largeKey, 0x20000000ull, 32ull << 20u);
    bindMulti(movedKey, movedAddr, 0x8000u, true);
    Expect(directory.OverlapsLive(0x21ff0000ull, 0x22010000ull), "overlapsLive: large span missed");
    Expect(!directory.OverlapsLive(0x22000000ull, 0x22100000ull), "overlapsLive: past large span hit");
    Expect(directory.OverlapsLive(0x50001000ull, 0x50002000ull), "overlapsLive: moved span initial address missed");
    movedValid = false;
    movedAddr = 0x60000000ull;
    directory.Check(3u, [&](const GpuImages::KeyRequests& requests, GpuImages::Bound& out, std::string&) {
        out.slot = 5u;
        out.samplerSlot = requests.sampled ? 4u : 0u;
        out.address = movedAddr;
        out.bytes = 0x8000u;
        out.current = [] { return true; };
        return true;
    }, true);
    Expect(!directory.OverlapsLive(0x50001000ull, 0x50002000ull), "overlapsLive: old moved span still overlapped");
    Expect(directory.OverlapsLive(0x60001000ull, 0x60002000ull), "overlapsLive: new moved span missed");

    static_cast<void>(directory.Retire([&](const GpuImages::Key& k) { return k == activeKey; }, 4u));
    Expect(directory.OverlapsLive(0x100000u, 0x104000u), "overlapsLive: duplicate refcount dropped early");
    static_cast<void>(directory.Retire([&](const GpuImages::Key& k) { return k == dupKey; }, 5u));
    Expect(!directory.OverlapsLive(0x100000u, 0x104000u), "overlapsLive: retired span still overlapped");

    bindMulti(unboundedKey, 0u, 0u);
    Expect(directory.OverlapsLive(0x99990000ull, 0x99991000ull), "overlapsLive: active unbounded entry did not overlap");
    static_cast<void>(directory.Retire([&](const GpuImages::Key& k) { return k == unboundedKey; }, 6u));
    Expect(!directory.OverlapsLive(0x99990000ull, 0x99991000ull), "overlapsLive: retired unbounded entry still overlapped");
}

void testSlotOwnerHeldUntilRelease(const Fixture& served) {
    const auto uses = GpuImages::UsesOf(InfoOf(served), served.capture->snapshot);
    if (uses.empty()) return;
    const auto key = KeyOf(served, 0u, uses[0]);
    GpuImages::Directory directory(32u, 64u);
    directory.Advance(1u, 1u);
    directory.Want(key, true);
    auto sharedDevice = std::make_shared<int>(1);
    auto firstLease = std::make_shared<int>(10);
    std::weak_ptr<const void> weakFirst = firstLease;
    auto secondLease = std::make_shared<int>(20);
    std::weak_ptr<const void> weakSecond = secondLease;
    bool current = true;
    std::uint32_t bindCount = 0;
    const GpuImages::Directory::Binder binder = [&](const GpuImages::KeyRequests& requests, GpuImages::Bound& out, std::string&) {
        ++bindCount;
        out.slot = 42u;
        out.samplerSlot = requests.sampled ? 7u : 0u;
        out.owner = sharedDevice;
        out.slotOwner = bindCount == 1u ? firstLease : secondLease;
        out.current = [&] { return current; };
        return true;
    };
    Expect(directory.Bind(binder, 1u) == 1u, "slotOwner: initial bind failed");
    firstLease.reset();
    Expect(!weakFirst.expired(), "slotOwner: live directory entry did not keep slotOwner alive");
    current = false;
    Expect(directory.Check(5u, binder) == 0u && bindCount == 2u, "slotOwner: same-slot refresh with rotated slotOwner did not refresh in place");
    secondLease.reset();
    Expect(!weakFirst.expired(), "slotOwner: same-slot refresh with same device owner dropped prior slotOwner before completion");
    Expect(!weakSecond.expired(), "slotOwner: refreshed entry did not keep new slotOwner alive");
    Expect(directory.Release(4u) == 0u && !weakFirst.expired(), "slotOwner: prior slotOwner released before its completion serial");
    Expect(directory.Release(5u) == 1u && weakFirst.expired(), "slotOwner: prior slotOwner stayed alive past its completion serial");
    Expect(directory.Retire([&](const GpuImages::Key& k) { return k == key; }, 8u) == 1u, "slotOwner: retire did not drop live entry");
    Expect(!weakSecond.expired(), "slotOwner: retiring entry dropped slotOwner before completion");
    Expect(directory.Release(7u) == 0u && !weakSecond.expired(), "slotOwner: retired slotOwner released early");
    Expect(directory.Release(8u) == 1u && weakSecond.expired(), "slotOwner: retired slotOwner stayed alive past completion");
}

}

void testReadyImages(const Fixture& served) {
    const auto uses = GpuImages::UsesOf(InfoOf(served), served.capture->snapshot);
    if (uses.empty()) return;
    auto first = KeyOf(served, 0u, uses[0]);
    first[Abi::DescriptorWords - 2u] = 0x10000000u;
    first[Abi::DescriptorWords - 1u] = 0x00426942u;
    constexpr std::uint64_t firstAddress = 0x4269220000ull;
    constexpr std::uint64_t secondAddress = 0x4268b30000ull;
    first = GpuImages::KeyAt(first, firstAddress);
    const auto second = GpuImages::KeyAt(first, secondAddress);
    const auto metadataOf = [](const Abi::Key& key) { return (static_cast<std::uint64_t>(key[7]) << 16u) | ((key[6] >> 24u) << 8u); };
    Expect(GpuImages::KeyAddress(first) >> 16u == firstAddress >> 16u && GpuImages::KeyAddress(second) >> 16u == secondAddress >> 16u, "drawn: a moved key does not name the new address");
    Expect(metadataOf(second) - secondAddress == metadataOf(first) - firstAddress, "drawn: a moved key's metadata did not move with it");
    Expect(GpuImages::KeyAt(second, firstAddress) == first && GpuImages::KeyAt(GpuImages::KeyAt(first, 0u), secondAddress) == second, "drawn: moving a key there and back changed it");

    std::map<std::uint64_t, std::uint32_t> depths;
    std::uint64_t creating = 0;
    std::uint32_t slot = 1;
    const GpuImages::Directory::Binder binder = [&](const GpuImages::KeyRequests& requests, GpuImages::Bound& out, std::string& refusal) {
        if (requests.creates) ++creating;
        const auto address = (((static_cast<std::uint64_t>(requests.image.words[1] & 0xffu) << 32u) | requests.image.words[0]) << 8u) & ~std::uint64_t{0xffffu};
        const auto live = depths.find(address);
        if (live == depths.end()) {
            refusal = "no record";
            return false;
        }
        out.slot = slot++;
        out.owner = std::make_shared<int>(0);
        out.address = address;
        out.bytes = 0x200000u;
        out.kind = GpuImages::ImageKind::Depth;
        out.width = 1024u;
        out.height = 1024u;
        out.current = [&depths, address, version = live->second] {
            const auto now = depths.find(address);
            return now != depths.end() && now->second == version;
        };
        return true;
    };
    GpuImages::Directory directory(16u, 64u);
    std::vector<GpuImages::ReadyImage> ready{{firstAddress, GpuImages::ImageKind::Depth, 0u, 1024u, 1024u}};
    depths[firstAddress] = 1u;
    Expect(directory.BindReady(ready, binder, 1u) == 0u, "drawn: a depth map of a shape no shader read was bound");
    InsertMissed(directory, first, binder);
    Expect(directory.Present(first) && creating == 1u, "drawn: the missed depth key was not bound");

    depths[secondAddress] = 1u;
    ready = {{secondAddress, GpuImages::ImageKind::Depth, 0u, 1024u, 1024u}};
    Expect(directory.BindReady(ready, binder, 2u) == 1u && directory.Present(second) && creating == 1u, "drawn: a depth map drawn at a new address was not bound before a shader missed it");
    ready = {{secondAddress, GpuImages::ImageKind::Depth, 0u, 512u, 512u}};
    Expect(directory.BindReady(ready, binder, 2u) == 0u, "drawn: a depth map of another size took the keys of this one");

    depths.erase(firstAddress);
    Expect(directory.CheckUnsourced(3u, binder) == 1u && !directory.Present(first), "drawn: the key of a retired depth map stayed live");
    depths[firstAddress] = 2u;
    ready = {{firstAddress, GpuImages::ImageKind::Depth, 0u, 1024u, 1024u}};
    Expect(directory.BindReady(ready, binder, 4u) == 1u && directory.Present(first) && directory.Totals().revived == 1u, "drawn: a depth map drawn again at a used address did not bring its key back");
    const auto before = directory.Find(first);
    depths[firstAddress] = 3u;
    Expect(directory.BindReady(ready, binder, 5u) == 1u && directory.Find(first)->slot != before->slot, "drawn: a live key kept the view of the replaced depth map");
    Expect(directory.BindReady(ready, binder, 5u) == 0u && creating == 1u, "drawn: a current key was bound again, or a record was created for it");

    for (std::uint32_t index = 0; directory.Live() < directory.Capacity() / 2u; ++index) InsertMissed(directory, RefusedKey(first, index), binder);
    constexpr std::uint64_t thirdAddress = 0x425b500000ull;
    depths[thirdAddress] = 1u;
    ready = {{thirdAddress, GpuImages::ImageKind::Depth, 0u, 1024u, 1024u}};
    Expect(directory.BindReady(ready, binder, 6u) == 1u && directory.Present(GpuImages::KeyAt(first, thirdAddress)), "drawn: a half full table refused a drawn depth map");
}

void testReadyColorImages(const Fixture& served) {
    const auto uses = GpuImages::UsesOf(InfoOf(served), served.capture->snapshot);
    if (uses.empty()) return;
    constexpr std::uint64_t firstAddress = 0x425c28d000ull;
    constexpr std::uint64_t secondAddress = 0x425caae000ull;
    constexpr std::uint64_t thirdAddress = 0x425ea51000ull;
    const auto first = GpuImages::KeyMovedTo(KeyOf(served, 0u, uses[0]), firstAddress);
    const auto second = GpuImages::KeyMovedTo(first, secondAddress);
    Expect(GpuImages::KeyAddress(first) == firstAddress && GpuImages::KeyAddress(second) == secondAddress, "ready: a moved key lost the low bits of the new address");
    Expect(GpuImages::KeyMovedTo(second, firstAddress) == first, "ready: moving a key there and back changed it");

    std::set<std::uint64_t> written{firstAddress};
    std::uint32_t slot = 1;
    std::uint32_t asked = 0;
    const GpuImages::Directory::Binder binder = [&](const GpuImages::KeyRequests& requests, GpuImages::Bound& out, std::string& refusal) {
        ++asked;
        const auto address = ((static_cast<std::uint64_t>(requests.image.words[1] & 0xffu) << 32u) | requests.image.words[0]) << 8u;
        if (!written.contains(address)) {
            refusal = "no record";
            return false;
        }
        out.slot = slot++;
        out.owner = std::make_shared<int>(0);
        out.address = address;
        out.bytes = 0x200000u;
        out.kind = GpuImages::ImageKind::Color;
        out.format = 13u;
        out.width = 1024u;
        out.height = 1024u;
        out.current = [] { return true; };
        return true;
    };
    const auto readyAt = [](std::uint64_t address, std::uint32_t format) { return std::vector<GpuImages::ReadyImage>{{address, GpuImages::ImageKind::Color, format, 1024u, 1024u}}; };
    GpuImages::Directory directory(16u, 64u);
    Expect(directory.BindReady(readyAt(firstAddress, 13u), binder, 1u) == 0u && asked == 0u, "ready: an image of a shape no shader missed was looked up");
    Expect(!directory.ReadsAny(readyAt(firstAddress, 13u)), "ready: a shape no shader missed counts as read");
    InsertMissed(directory, first, binder);
    Expect(directory.ReadsAny(readyAt(secondAddress, 13u)) && !directory.ReadsAny(readyAt(secondAddress, 14u)), "ready: the shape of a missed image is not the one that counts as read");
    Expect(directory.Present(first), "ready: the missed key was not bound");
    written.insert(secondAddress);
    Expect(directory.BindReady(readyAt(secondAddress, 13u), binder, 2u) == 1u && directory.Present(second), "ready: an image written at a new address was not bound before a shader missed it");
    const auto before = asked;
    Expect(directory.BindReady(readyAt(thirdAddress, 14u), binder, 3u) == 0u && asked == before, "ready: an image of another format took the keys of this one");
    Expect(directory.BindReady(readyAt(thirdAddress, 13u), binder, 3u) == 0u && !directory.Present(GpuImages::KeyMovedTo(first, thirdAddress)), "ready: a key was bound for an image that has no record");
}

void testTableImageAndSamplerSplit(const Fixture& served) {
    const auto uses = GpuImages::UsesOf(InfoOf(served), served.capture->snapshot);
    Expect(!uses.empty(), "table split: served stage produced no uses");
    const auto tableImageUse = GpuImages::Use{uses[0].interfaceId, Bindless::TableImageKeyClass, {}};
    const auto imageKey = KeyOf(served, 0u, tableImageUse);
    GpuImages::KeyRequests imageRequests;
    std::string refusal;
    Expect(GpuImages::RequestsFor(imageKey, imageRequests, refusal), "table split: TableImageKeyClass was refused: " + refusal);
    Expect(!imageRequests.samplerOnly && !imageRequests.sampled && (imageRequests.samplerVariant & Bindless::SamplerVariant::OpaqueWhite) != 0u, "table split: TableImageKeyClass did not compute OpaqueWhite variant without sampler");

    const std::array<std::uint32_t, 4> validSampler{0u, 0u, 0u, 0u};
    const auto samplerKey = Bindless::MakeSamplerKey(imageRequests.samplerVariant, validSampler);
    GpuImages::KeyRequests samplerRequests;
    Expect(GpuImages::RequestsFor(samplerKey, samplerRequests, refusal), "table split: TableSamplerKeyClass was refused: " + refusal);
    Expect(samplerRequests.samplerOnly && samplerRequests.sampled && (samplerRequests.sampler.flags & Heap::RequestFlag::TableSampler) != 0u, "table split: TableSamplerKeyClass did not mark samplerOnly/TableSampler");

    std::array<std::uint32_t, 4> unnormalizedSampler{1u << 15u, 0u, 0u, 0u};
    const auto badSamplerKey = Bindless::MakeSamplerKey(0u, unnormalizedSampler);
    Expect(!GpuImages::RequestsFor(badSamplerKey, samplerRequests, refusal), "table split: unnormalized TableSamplerKeyClass was not refused");

    GpuImages::Directory directory(16u, 64u);
    std::uint32_t imageBinds = 0;
    std::uint32_t samplerBinds = 0;
    const GpuImages::Directory::Binder binder = [&](const GpuImages::KeyRequests& requests, GpuImages::Bound& out, std::string&) {
        if (requests.samplerOnly) {
            ++samplerBinds;
            out.samplerSlot = 42u;
            out.samplerOwner = std::make_shared<int>(42);
            return true;
        }
        ++imageBinds;
        out.slot = 17u;
        out.owner = std::make_shared<int>(17);
        out.current = [] { return true; };
        return true;
    };
    directory.Want(imageKey, true);
    directory.Want(samplerKey, true);
    Expect(directory.Bind(binder, 8u) == 2u, "table split: directory did not bind image and sampler keys");
    Expect(imageBinds == 1u && samplerBinds == 1u, "table split: unexpected bind counts");
    const auto imageBucket = directory.Keys().BucketOf(imageKey);
    const auto samplerBucket = directory.Keys().BucketOf(samplerKey);
    Expect(imageBucket.has_value() && samplerBucket.has_value(), "table split: bound keys missing from table");
    const auto& tableWords = directory.Keys().Words();
    const auto readValue = [&](std::uint32_t bucket) {
        const auto base = static_cast<std::size_t>(bucket) * Abi::BucketWords;
        return std::array<std::uint32_t, 4>{tableWords[base + Abi::SlotWord], tableWords[base + Abi::ModeWord], tableWords[base + Abi::FaultWord], tableWords[base + Abi::SamplerSlotWord]};
    };
    const auto imageValue = readValue(*imageBucket);
    const auto samplerValue = readValue(*samplerBucket);
    Expect(imageValue[0] == 17u && imageValue[3] == imageRequests.samplerVariant, "table split: TableImageKeyClass value did not publish slot and samplerVariant");
    Expect(samplerValue[0] == 0u && samplerValue[3] == 42u, "table split: TableSamplerKeyClass value did not publish zero image slot and samplerSlot");
}

int main(int argc, char** argv) {
    try {
        if (argc == 2 && std::string_view(argv[1]) == "atomic-formats") {
            testAtomic64Formats();
            return failures == 0 ? 0 : 1;
        }
        if (argc == 2 && std::string_view(argv[1]) == "direct-storage") {
            testDirectStorage();
            return failures == 0 ? 0 : 1;
        }
        testSettings();
        const auto served = Compile(true);
        const auto cpu = Compile(false);
        testServedCapture(*served, *cpu);
        testReadListEligibility(*served, *cpu);
        testRequests(*served);
        testLifecycle(*served);
        testChurn(*served);
        testEviction(*served);
        testRetireInPlace(*served);
        testChangedRecords(*served);
        testPrimeBound(*served);
        testKeyForming(*served, *cpu);
        const auto pixel = Compile(true, ShaderRecompiler::ShaderStage::Fragment);
        const auto pixelCpu = Compile(false, ShaderRecompiler::ShaderStage::Fragment);
        testDrawStage(*pixel, *pixelCpu);
        testGpuWrittenTable(*served);
        testStreamOrder(*served);
        testOrderedCheck(*served);
        testBindBenchmark(*served);
        testPrepareOnceSetCurrentAndPrimer(*served);
        testLiveSpansNoBacking(*served);
        testSlotOwnerHeldUntilRelease(*served);
        testReadyImages(*served);
        testReadyColorImages(*served);
        testTableImageAndSamplerSplit(*served);
    } catch (const std::exception& error) {
        std::fprintf(stderr, "FAIL: threw %s\n", error.what());
        return 1;
    }
    if (failures != 0) {
        std::fprintf(stderr, "%d failures\n", failures);
        return 1;
    }
    std::printf("gpu image tables: settings, served capture, read-list eligibility, requests, prime, bind, retire, release after completion, ring drain and re-insert, refresh in place, moved rebind, lookup-only rebinding, eviction by pressure, stamp readback, retirement in place, compaction, rechecks after record changes, priming bound, key forming, served draw stage, GPU-written and large tables, stream-order binding, ordered keys outside the frame check, per-key check cost, keys of images first written by the GPU passed\n");
    return 0;
}
