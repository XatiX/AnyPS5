#include <elfpatcher/windows/WindowsLauncherBuilder.hpp>
#include <elfpatcher/windows/WindowsIconResourceBuilder.hpp>
#include <elfpatcher/windows/WindowsPeFormat.hpp>
#include <launcher/LauncherResources.hpp>
#include <domain/Types.hpp>
#include <io/BufferUtils.hpp>
#include <io/PngValidation.hpp>
#include <algorithm>
#include <string_view>

namespace Elfpatcher::Windows {

namespace {

constexpr std::string_view SectionName = ".launch";
constexpr std::size_t SectionHeaderBytes = 40;

std::uint32_t readValue(const std::vector<std::uint8_t>& bytes, const std::size_t offset, const std::size_t size) {
    if (offset > bytes.size() || size > bytes.size() - offset) throw Domain::RelinkerException("The launcher program is truncated", offset);
    std::uint32_t value = 0;
    for (std::size_t index = size; index-- > 0;) value = value << 8 | bytes[offset + index];
    return value;
}

void validateBanner(const LauncherContent& content) {
    if (!content.Banner) return;
    try {
        Io::Png::Validate(*content.Banner);
    } catch (const std::invalid_argument& error) {
        const auto path = content.BannerPath.u8string();
        throw Domain::RelinkerException("Invalid launcher banner PNG '" + std::string(path.begin(), path.end()) + "': " + error.what());
    }
}

}

std::vector<std::uint8_t> WindowsLauncherBuilder::Build(std::vector<std::uint8_t> launcher, const LauncherContent& content) const {
    validateBanner(content);
    const std::size_t pe = readValue(launcher, 0x3c, 4);
    const std::size_t optional = pe + 24;
    if (readValue(launcher, 0, 2) != 0x5a4d || readValue(launcher, pe, 4) != 0x4550 || readValue(launcher, pe + 4, 2) != 0x8664 || readValue(launcher, optional, 2) != 0x20b)
        throw Domain::RelinkerException("The launcher program is not a 64-bit Windows executable");
    const std::size_t count = readValue(launcher, pe + 6, 2);
    const std::size_t table = optional + readValue(launcher, pe + 20, 2);
    const std::size_t header = table + count * SectionHeaderBytes;
    const auto fileAlignment = readValue(launcher, optional + 36, 4);
    const auto headerBytes = readValue(launcher, optional + 60, 4);
    if (count == 0 || readValue(launcher, optional + 32, 4) != SectionAlignment || fileAlignment < FileAlignment || (fileAlignment & (fileAlignment - 1)) != 0 || readValue(launcher, optional + 108, 4) < 3)
        throw Domain::RelinkerException("The launcher program has an unsupported section layout");
    if (header + SectionHeaderBytes > headerBytes || headerBytes > launcher.size())
        throw Domain::RelinkerException("The launcher program has no room for another section");
    for (std::size_t index = 0; index < count; ++index) {
        const auto name = launcher.begin() + static_cast<std::ptrdiff_t>(table + index * SectionHeaderBytes);
        if (std::equal(SectionName.begin(), SectionName.end(), name)) throw Domain::RelinkerException("The launcher program already belongs to a game");
    }

    const std::string_view info = content.GameInfo;
    std::vector<WindowsIconResourceBuilder::Resource> resources;
    if (content.Banner) resources.emplace_back(Launcher::BannerResource, *content.Banner);
    resources.emplace_back(Launcher::GameInfoResource, std::vector<std::uint8_t>(info.begin(), info.end()));
    std::vector<PeSection> sections;
    const auto rva = readValue(launcher, optional + 56, 4);
    const auto directory = WindowsIconResourceBuilder().Build(content.Icon, content.IconPath, sections, rva, resources);
    const auto& data = sections.front().Data;

    const auto rawOffset = CheckedRva(Io::AlignUp(static_cast<std::uint64_t>(launcher.size()), static_cast<std::uint64_t>(fileAlignment)));
    const auto rawSize = CheckedRva(Io::AlignUp(static_cast<std::uint64_t>(data.size()), static_cast<std::uint64_t>(fileAlignment)));
    CheckedRva(static_cast<std::uint64_t>(rawOffset) + rawSize);
    launcher.resize(rawOffset);
    launcher.insert(launcher.end(), data.begin(), data.end());
    launcher.resize(static_cast<std::size_t>(rawOffset) + rawSize);
    std::fill_n(launcher.begin() + static_cast<std::ptrdiff_t>(header), SectionHeaderBytes, std::uint8_t{0});
    std::copy(SectionName.begin(), SectionName.end(), launcher.begin() + static_cast<std::ptrdiff_t>(header));
    Io::WriteU32(launcher, header + 8, CheckedRva(data.size()));
    Io::WriteU32(launcher, header + 12, rva);
    Io::WriteU32(launcher, header + 16, rawSize);
    Io::WriteU32(launcher, header + 20, rawOffset);
    Io::WriteU32(launcher, header + 36, sections.front().Characteristics);
    Io::WriteU16(launcher, pe + 6, static_cast<std::uint16_t>(count + 1));
    Io::WriteU32(launcher, optional + 8, CheckedRva(static_cast<std::uint64_t>(readValue(launcher, optional + 8, 4)) + rawSize));
    Io::WriteU32(launcher, optional + 56, AlignRva(static_cast<std::uint64_t>(rva) + data.size()));
    Io::WriteU32(launcher, optional + 64, 0);
    Io::WriteU32(launcher, optional + 128, directory.Rva);
    Io::WriteU32(launcher, optional + 132, directory.Size);
    return launcher;
}

}
