#include "prx/libSceAgcDriver/Unified/include/GpuImages.hpp"
#include "prx/libSceAgcDriver/Unified/include/Heap.hpp"
#include "prx/libSceAgcDriver/Unified/include/ReadLists.hpp"
#include "prx/libSceAgcDriver/Graphics/include/DeviceImageKeys.hpp"
#include "Optimization/ResourceMaterializer.hpp"
#include "Optimization/ResourceProgram.hpp"
#include "CompiledVariant.hpp"
#include "BdaAbi.hpp"
#include "BindlessImageAbi.hpp"
#include "DeviceImageTableAbi.hpp"
#include "Recompiler.hpp"
#include <spirv/unified1/spirv.hpp>
#include <algorithm>
#include <array>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <exception>
#include <map>
#include <memory>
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
    std::shared_ptr<const ShaderRecompiler::ResourceCapture> capture;
    std::shared_ptr<const ShaderRecompiler::RecompileResult> result;
    std::shared_ptr<const ShaderRecompiler::CompiledVariant> variant;
};

bool HostRead(void*, std::uint64_t address, std::uint32_t* value) {
    std::memcpy(value, reinterpret_cast<const void*>(static_cast<std::uintptr_t>(address)), sizeof(*value));
    return true;
}

ShaderRecompiler::RecompileRequest Request(const Fixture& fixture, bool bindless) {
    using namespace ShaderRecompiler;
    static constexpr std::array<std::uint32_t, 4> capabilities{29u, spv::CapabilityInt64, spv::CapabilityPhysicalStorageBufferAddresses, spv::CapabilityStorageBuffer8BitAccess};
    static constexpr std::array<std::string_view, 2> extensions{"SPV_KHR_physical_storage_buffer", "SPV_KHR_8bit_storage"};
    RecompileRequest request{};
    request.shader = {ShaderStage::Compute, Address(WholeCode.data()), WholeCode, 0, {}};
    request.context.waveSize = 64;
    request.context.userDataBaseRegister = 0;
    request.context.userData = fixture.userData;
    request.context.compute = ShaderComputeStageInfo{{64u, 1u, 1u}, 0u, {false, false, false}, false, 1u};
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
    const auto* code = reinterpret_cast<const std::byte*>(WholeCode.data());
    return {{{Address(guest), std::span(guest, sizeof(Guest))}, {Address(code), std::span(code, WholeCode.size() * sizeof(std::uint32_t))}}};
}

std::unique_ptr<Fixture> Compile(bool bindless) {
    auto fixture = std::make_unique<Fixture>();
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
    ShaderRecompiler::SrtRuntime runtime{};
    runtime.userData = fixture->userData;
    runtime.shaderBase = request.shader.codeAddress;
    runtime.readMemory = &HostRead;
    runtime.readSpecializationMemory = &HostRead;
    const auto source = ShaderRecompiler::PrepareShader(request);
    const auto invocation = ShaderRecompiler::PreparedShaderInvocation::TryCreate(request, source);
    if (source == nullptr || source->artifact == nullptr || !invocation.has_value()) throw std::runtime_error("the table program did not prepare");
    fixture->variant = source->artifact;
    fixture->capture = invocation->Capture(runtime);
    fixture->result = invocation->Materialize(*fixture->capture);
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
    std::vector<std::weak_ptr<const void>> owners;

    GpuImages::Directory::Binder Binder() {
        return [this](const GpuImages::KeyRequests& requests, GpuImages::Bound& out, std::string& refusal) {
            ++calls;
            if (refuse) {
                refusal = "deferred";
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

void testSettings() {
    using ShaderRecompiler::ShaderStage;
    const auto off = GpuImages::ParseSettings(nullptr, nullptr, nullptr);
    Expect(!off.enabled && !GpuImages::Lowers(off, ShaderStage::Compute, 0x1234u), "settings: unset lowers nothing");
    const auto compute = GpuImages::ParseSettings("1", nullptr, nullptr);
    Expect(GpuImages::Lowers(compute, ShaderStage::Compute, 0x1234u), "settings: compute lowers by default");
    Expect(!GpuImages::Lowers(compute, ShaderStage::Fragment, 0x1234u), "settings: pixel stages need stages=all");
    const auto all = GpuImages::ParseSettings("1", "all", nullptr);
    Expect(GpuImages::Lowers(all, ShaderStage::Fragment, 0x1234u) && !GpuImages::Lowers(all, ShaderStage::Mesh, 0x1234u), "settings: all lowers graphics but never mesh");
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
    Expect(ReadLists::Ineligible(cpu.capture->snapshot) != nullptr, "capture: the CPU snapshot with a table is eligible for a read list");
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
    Expect(refused == nullptr && refusal != nullptr && std::string_view(refusal) == "image or sampler tables", std::string("read list: without the device table the shape was not refused for tables: ") + (refusal != nullptr ? refusal : "accepted"));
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
    Expect(directory.Release(7u) == live && directory.Pending() == 0u, "gone: retired bindings were not released at completion");
    slots.refuse = false;
    std::vector<AgcDriver::Graphics::DeviceImageMiss> misses{{key, 0x40u}};
    directory.NoteMisses(misses);
    Expect(directory.Bind(binder, GpuImages::BindBudget) == 1u && directory.Present(key) && slots.creating == 1u, "gone: a key the shader missed was not bound with creation allowed");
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

}

int main() {
    try {
        testSettings();
        const auto served = Compile(true);
        const auto cpu = Compile(false);
        testServedCapture(*served, *cpu);
        testReadListEligibility(*served, *cpu);
        testRequests(*served);
        testLifecycle(*served);
        testChurn(*served);
    } catch (const std::exception& error) {
        std::fprintf(stderr, "FAIL: threw %s\n", error.what());
        return 1;
    }
    if (failures != 0) {
        std::fprintf(stderr, "%d failures\n", failures);
        return 1;
    }
    std::printf("gpu image tables: settings, served capture, read-list eligibility, requests, prime, bind, retire, release after completion, ring drain and re-insert, refresh in place, moved rebind, lookup-only rebinding passed\n");
    return 0;
}
