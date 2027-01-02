#ifndef CORE_LIBS_PRX_LIBSCEAGCDRIVER_UNIFIED_INCLUDE_DRAWRECORDER_HPP
#define CORE_LIBS_PRX_LIBSCEAGCDRIVER_UNIFIED_INCLUDE_DRAWRECORDER_HPP

#include "prx/libSceAgcDriver/Execution/include/Pm4.hpp"
#include "prx/libSceAgcDriver/Graphics/include/Context.hpp"
#include "prx/libSceAgcDriver/Graphics/include/GuestTextureResource.hpp"
#include "prx/libSceAgcDriver/Unified/include/ArgumentChecks.hpp"
#include "prx/libSceAgcDriver/Unified/include/RecordAhead.hpp"
#include "prx/libSceAgcDriver/Unified/include/Resolve.hpp"
#include <array>
#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>

namespace AgcDriver {
class VulkanDevice;
}

namespace AgcDriver::Graphics {
class Buffer;
class Recorder;
}

namespace AgcDriver::Unified::DrawPacks {
struct Pack;
}

namespace AgcDriver::Unified::Record {

[[nodiscard]] bool RecordActive();
enum class Kernel : std::uint8_t { Fill, Copy };
void FlipSource(const Graphics::Context& context, std::uint64_t address, std::uint64_t bytes);
struct DisplaySource {
    VkImage image = VK_NULL_HANDLE;
    VkFormat format = VK_FORMAT_UNDEFINED;
    Graphics::GuestTextureResource resource;
    std::shared_ptr<void> owner;
};
[[nodiscard]] std::optional<DisplaySource> DisplayRecord(std::uint64_t address, std::uint64_t bytes);
void PrepareDisplayRecord(const Graphics::Context& context, std::shared_ptr<void>& owner, bool needsR32UintView, VkImage& imageOut, VkImageLayout& layoutOut);
[[nodiscard]] bool PresentsExistingResidents();
struct SampleSlots {
    static constexpr std::uint64_t SlotBytes = 256;

    SampleSlots(const Graphics::Context& context, std::uint64_t count);

    std::shared_ptr<Graphics::Buffer> buffer;
    VkDevice device = VK_NULL_HANDLE;
    std::uint64_t count;
    std::uint64_t taken = 0;
    std::uint64_t kept = 0;
    std::atomic<std::uint64_t> landed{0};
};
struct SampleLanding {
    std::shared_ptr<SampleSlots> slots;
    std::uint64_t offset = 0;
};
[[nodiscard]] std::optional<SampleLanding> RecordSampleDump(const Graphics::Context& context, Graphics::Recorder& recorder, std::uint64_t address, std::uint64_t bytes, std::uint32_t blocks, bool deferEventNote = false);
[[nodiscard]] bool DumpSamplesToMirror(const Graphics::Context& context, Graphics::Recorder& recorder, std::uint64_t address, std::uint64_t bytes, std::uint32_t blocks);
void DeviceReplaced(const Graphics::Context& context, Graphics::Recorder& recorder);
[[nodiscard]] std::shared_ptr<Graphics::Buffer> ReadMirrorAfterBatch(const Graphics::Context& context, Graphics::Recorder& recorder, std::uint64_t address, std::uint64_t bytes);
[[nodiscard]] bool CopyInMirror(const Graphics::Context& context, Graphics::Recorder& recorder, const Pm4::MemoryCopy& copy);
[[nodiscard]] bool ImagesBesideCopy(const Graphics::Context& context, const Pm4::MemoryCopy& copy);
[[nodiscard]] std::shared_ptr<Graphics::Buffer> ReadForCopy(const Graphics::Context& context, Graphics::Recorder& recorder, const Pm4::MemoryCopy& copy);
struct GdsTransferHooks {
    bool (*busy)(std::uint64_t address, std::uint64_t bytes) = nullptr;
    void (*pending)(std::uint64_t address, std::uint64_t bytes) = nullptr;
    void (*landed)(std::uint64_t address, std::uint64_t bytes) = nullptr;
};
[[nodiscard]] bool TransferGds(const Graphics::Context& context, Graphics::Recorder& recorder, std::span<const std::uint32_t> packet, const GdsTransferHooks& hooks);
[[nodiscard]] std::string GdsTransferLine();
[[nodiscard]] int StoreToMirror(const Graphics::Context& context, Graphics::Recorder& recorder, std::uint64_t address, std::span<const std::byte> bytes, std::uint64_t stamp, std::uint32_t queue);
void NoteExistingPacket(std::span<const std::uint32_t> packet, std::uint32_t queue);
[[nodiscard]] bool LandingsPending();
[[nodiscard]] bool CapturesLoopEvents();
void NoteCaptureEvent(std::string line);
void LandAfterBatch(Graphics::Recorder& recorder, std::function<void()> landing);
void AfterLandings(std::function<void()> action);
void NoteLandingsAwaited();
void NoteLandingsDone();
[[nodiscard]] bool OnHostCopyThread();
void WaitForPriorHostCopies();
void DrainHostCopies();
[[nodiscard]] bool IdleStores();
struct IndirectPrepatchItem {
    const Resolve::ResolvedDraw* draw = nullptr;
    const Pm4::DrawParameters* parameters = nullptr;
};
[[nodiscard]] bool DrawHasNonTargetWrite(const Resolve::ResolvedDraw& draw);
[[nodiscard]] bool NeedsIndirectPrepatch(const Graphics::Context& context, const Resolve::ResolvedDraw& draw, const Pm4::DrawParameters& parameters);
void PrepatchIndirectArguments(const Graphics::Context& context, std::span<const IndirectPrepatchItem> items);
bool RecordPrecheck(const Resolve::ResolvedDraw& draw, const Pm4::DrawParameters& parameters, std::vector<std::pair<std::uint64_t, std::uint64_t>>& reads, std::string& reason);
bool RecordPrecheck(const Resolve::ResolvedDraw& draw, const Pm4::DrawParameters& parameters, std::string& reason);
bool RecordResolved(const Graphics::Context& context, const Resolve::ResolvedDraw& draw, const Pm4::DrawParameters& parameters, std::string& reason);
bool RecordResolved(const Graphics::Context& context, const std::shared_ptr<const Resolve::ResolvedDraw>& draw, const Pm4::DrawParameters& parameters, std::string& reason);
bool RecordChained(const Graphics::Context& context, const std::shared_ptr<const Resolve::ResolvedDraw>& draw, const Pm4::DrawParameters& parameters, const DrawPacks::Pack* pack = nullptr, std::uint32_t packDraw = 0);
struct RunStore {
    std::uint64_t address = 0;
    std::uint64_t bytes = 0;
    std::uint32_t count = 0;
};
struct RunDraw {
    const std::shared_ptr<const Resolve::ResolvedDraw>* draw = nullptr;
    const Pm4::DrawParameters* parameters = nullptr;
    const DrawPacks::Pack* pack = nullptr;
    std::uint32_t packDraw = 0;
    const std::shared_ptr<const DrawPacks::Pack>* owner = nullptr;
    std::span<const RunStore> stores;
    bool apart = false;
    bool onlyMarkers = false;
};
class RunSteps {
public:
    virtual void Prefetch(std::size_t index) = 0;
    virtual void PassStores(std::size_t index) = 0;

protected:
    ~RunSteps() = default;
};
inline constexpr std::size_t MostRunDraws = 64;
void PrepareOnBuilder(const Resolve::ResolvedDraw& work, std::uint64_t submission, const Graphics::Context* context = nullptr);
void WakeOnBuilder(const Resolve::ResolvedDraw& work);
void AnswerOnBuilder(const std::shared_ptr<const DrawPacks::Pack>& pack, std::uint32_t draw, std::uint64_t submission);
[[nodiscard]] std::uint64_t FollowedDraws();
[[nodiscard]] std::uint64_t StoresPassed();
[[nodiscard]] bool StorePassesChains(std::uint64_t address, std::uint64_t bytes);
[[nodiscard]] std::uint64_t DrawsLeftToEncoder();
[[nodiscard]] std::uint64_t PassesBegun();
[[nodiscard]] std::uint64_t PassesStarted();
[[nodiscard]] std::uint64_t PassesTakenUp();
[[nodiscard]] std::uint64_t ShortDispatchesRecorded();
[[nodiscard]] std::size_t RecordChainedRun(const Graphics::Context& context, std::span<const RunDraw> run, RunSteps& steps);
[[nodiscard]] bool DrawChainOpen();
[[nodiscard]] bool StartsPasses();
void BreakDrawChain();
bool RecordColorMetadataPass(const Graphics::Context& context, const Graphics::ColorMetadataPass& pass, std::string& reason);
bool RecordDepthExpandPass(const Graphics::Context& context, const Graphics::DepthExpandPass& pass, std::string& reason);
void NoteRecordFrame();
[[nodiscard]] bool RunNotesPending();
void NoteLoopItem(std::uint32_t queue, std::uint64_t run, bool operation);
void FlushRunNotes();
bool RecordDispatchPrecheck(const Graphics::Context& context, VulkanDevice& owner, const Resolve::ResolvedDraw& dispatch, std::string& reason);
bool RecordDispatchPipelinePending(const Graphics::Context& context, VulkanDevice& owner, const Resolve::ResolvedDraw& dispatch);
void BeginDispatchPipelineWait();
void EndDispatchPipelineWait();
using DispatchVisitor = std::function<bool(const Resolve::ResolvedDraw&)>;
using DispatchesAhead = std::function<void(const DispatchVisitor&)>;
bool RecordDispatch(const Graphics::Context& context, const Resolve::ResolvedDraw& dispatch, const std::array<std::uint32_t, 3>& groups, std::string& reason, const DispatchesAhead& ahead = {});
[[nodiscard]] bool RecordShortDispatch(const Graphics::Context& context, const std::shared_ptr<const Resolve::ResolvedDraw>& dispatch, const std::array<std::uint32_t, 3>& groups, const DrawPacks::Pack& pack, std::uint32_t packDraw, const DispatchesAhead& ahead);
void BreakDispatchChain();
void PrebuildDraw(const Graphics::Context& context, const Resolve::ResolvedDraw& draw);
bool RecordDrawPipelinePending(const Graphics::Context& context, const Resolve::ResolvedDraw& draw, bool prioritize = false);
void PrebuildDispatch(const Graphics::Context& context, VulkanDevice& owner, const Resolve::ResolvedDraw& dispatch);
void RefuseUnrecorded(std::string_view work, std::uint64_t codeAddress, std::string_view reason);
[[nodiscard]] std::string RecordLine();

}

#endif
