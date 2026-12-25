#include "prx/libSceAgcDriver/Unified/include/InterfaceHistory.hpp"
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

using namespace AgcDriver::Unified::InterfaceHistory;
using namespace ShaderRecompiler;

namespace {

int failures = 0;

void Expect(bool condition, const char* what) {
    if (condition) return;
    std::fprintf(stderr, "FAIL: %s\n", what);
    ++failures;
}

const std::vector<std::uint32_t> Code(4096u, 0xbf800000u);
const std::vector<std::uint32_t> UserData(12u, 7u);

RecompileRequest request(std::uint32_t interpolators) {
    ShaderPixelStageInfo pixel{};
    pixel.interpolatorCount = interpolators;
    for (std::uint32_t index = 0; index < interpolators; ++index) pixel.interpolatorSettings[index] = 0x400u + index;
    pixel.posX = true;
    pixel.targetOutputMode[0] = 4u;
    pixel.sampleOrder = {1u, 2u, 3u, 4u};
    RecompileRequest value{
        {ShaderStage::Fragment, 0x10000u, Code, 0, {}},
        {32u, 0u, UserData, std::nullopt, pixel, std::nullopt, {}, ShaderFloatMode{0xc0u, true, false, true}},
        {},
        {0u, 0u, 128u, 64u},
    };
    value.context.layerRowSamples = true;
    return value;
}

Record describe(std::uint32_t interpolators) {
    return Describe(request(interpolators), CodeHash(Code), Code.size(), 0u).value();
}

void testRoundTrip() {
    const auto drawn = request(5u);
    const auto record = describe(5u);
    const std::vector<std::uint32_t> zeros(UserData.size());
    const auto rebuilt = Rebuild(record, drawn.shader, zeros, drawn.target);
    Expect(rebuilt.has_value(), "a stored interface rebuilds its request");
    if (!rebuilt.has_value()) return;
    const auto again = Describe(*rebuilt, record.code, Code.size(), 0u);
    Expect(again.has_value() && Identity(*again) == Identity(record) && again->context == record.context, "the rebuilt request has the draw's key");
    Expect(rebuilt->layout.pushConstantOffsetBytes == 128u && rebuilt->layout.pushConstantSizeBytes == 64u && rebuilt->context.layerRowSamples && rebuilt->context.pixel->sampleOrder[3] == 4u, "layout and sample state are kept");
    auto damaged = record;
    damaged.pixel[0] ^= std::byte{1};
    Expect(!Rebuild(damaged, drawn.shader, zeros, drawn.target).has_value(), "a damaged record is refused");
    Expect(!Rebuild(record, drawn.shader, {}, drawn.target).has_value(), "another user data count is refused");
}

void testRefusals() {
    auto merged = request(3u);
    merged.context.pixel->targetMerges.emplace_back();
    Expect(!Describe(merged, 1u, Code.size(), 0u).has_value(), "target merges are not stored");
    auto linked = request(3u);
    linked.context.linkedCallFallbacks = UserData;
    Expect(!Describe(linked, 1u, Code.size(), 0u).has_value(), "linked calls are not stored");
    auto compute = request(3u);
    compute.shader.stage = ShaderStage::Compute;
    Expect(!Describe(compute, 1u, Code.size(), 0u).has_value(), "only pixel shaders are stored");
}

void testFile() {
    const auto file = std::filesystem::temp_directory_path() / "aps5-interface-history-test.bin";
    std::filesystem::remove(file);
    const auto code = CodeHash(Code);
    {
        History history(file);
        Expect(history.Size() == 0u, "a new file is empty");
        Expect(history.Add(describe(1u)) && history.Add(describe(2u)) && !history.Add(describe(1u)), "an interface is stored once");
    }
    const auto whole = std::filesystem::file_size(file);
    {
        std::ofstream tail(file, std::ios::binary | std::ios::app);
        tail << "torn record";
    }
    {
        History history(file);
        Expect(history.Size() == 2u && history.Find(code, Code.size()).size() == 2u, "stored interfaces are read back");
        Expect(history.Find(code, Code.size() + 1u).empty() && history.Find(code + 1u, Code.size()).empty(), "other code finds nothing");
        Expect(std::filesystem::file_size(file) == whole, "a torn tail is cut off");
        Expect(history.Add(describe(3u)), "a repaired file takes more records");
    }
    Expect(History(file).Size() == 3u, "records after a repair are read back");
    {
        std::ofstream other(file, std::ios::binary | std::ios::trunc);
        other << "not a history file, but long enough to hold a header";
    }
    Expect(History(file).Size() == 0u && History(file).Add(describe(1u)) && History(file).Size() == 1u, "a foreign file is started again");
    std::filesystem::remove(file);
}

}

int main() {
    testRoundTrip();
    testRefusals();
    testFile();
    if (failures == 0) std::printf("interface history: all tests passed\n");
    return failures == 0 ? 0 : 1;
}
