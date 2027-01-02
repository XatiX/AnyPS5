#ifndef CORE_LIBS_PRX_LIBSCEAGCDRIVER_UNIFIED_SRC_GPUIMAGES_SHARED_HPP
#define CORE_LIBS_PRX_LIBSCEAGCDRIVER_UNIFIED_SRC_GPUIMAGES_SHARED_HPP

#include "prx/libSceAgcDriver/Unified/include/GpuImages.hpp"
#include "prx/libSceAgcDriver/Unified/include/TableUpdates.hpp"
#include "prx/libSceAgcDriver/Unified/include/FastLock.hpp"
#include "prx/libSceAgcDriver/Graphics/include/Context.hpp"
#include "prx/libSceAgcDriver/Graphics/include/Recorder.hpp"
#include "prx/libSceAgcDriver/Graphics/include/Resources.hpp"
#include "prx/libSceAgcDriver/Graphics/include/Sampler.hpp"
#include "prx/libSceAgcDriver/Graphics/include/Texture.hpp"
#include "prx/libSceAgcDriver/Unified/include/Downgrades.hpp"
#include "prx/libSceAgcDriver/Unified/include/Events.hpp"
#include "prx/libSceAgcDriver/Unified/include/Heap.hpp"
#include "prx/libSceAgcDriver/Unified/include/MemoryCore.hpp"
#include "prx/libSceAgcDriver/Unified/include/ResidencyService.hpp"
#include "prx/libSceAgcDriver/Unified/include/ShaderStages.hpp"
#include "prx/libSceAgcDriver/Execution/include/GuestMemory.hpp"
#include "IntermediateRepresentation/IrProgram.hpp"
#include "Optimization/ResourceMaterializer.hpp"
#include "Optimization/SrtWalker.hpp"
#include "ImageTableAbi.hpp"
#include <algorithm>
#include <bit>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <numeric>
#include <string_view>
#include <utility>

namespace AgcDriver::Unified::GpuImages {

namespace {

namespace Abi = ShaderRecompiler::DeviceImageTableAbi;
namespace Bindless = ShaderRecompiler::BindlessImageAbi;

std::uint32_t causeBit(PassCause cause) {
    return 1u << static_cast<std::uint32_t>(cause);
}

struct FormTally {
    std::atomic<std::uint64_t> sets{0};
    std::atomic<std::uint64_t> memoHits{0};
    std::atomic<std::uint64_t> tables{0};
    std::atomic<std::uint64_t> keys{0};
    std::array<std::atomic<std::uint64_t>, TableSkips> skipped{};
};

FormTally& formTally() {
    static FormTally tally;
    return tally;
}

std::atomic<DeviceTable*>& installed() {
    static std::atomic<DeviceTable*> table{nullptr};
    return table;
}

}

struct DeviceTable::Rings {
    std::mutex mutex;
    std::uint32_t capacity = 0;
    std::vector<std::shared_ptr<Graphics::Buffer>> free;
    std::vector<Graphics::DeviceImageMiss> misses;
    std::uint64_t drained = 0;
    std::uint64_t written = 0;
    std::uint64_t dropped = 0;
    bool clearSeen = false;
    std::vector<std::uint32_t> used;
    std::uint64_t usedLayout = 0;
    bool usedReady = false;
    std::atomic<bool> pending{false};
};

}

#endif
