#include <elfpatcher/windows/WindowsLauncherBuilder.hpp>
#include <elfpatcher/windows/WindowsPeFormat.hpp>
#include <elfpatcher/windows/WindowsPeWriter.hpp>
#include <launcher/LauncherResources.hpp>
#include <domain/Types.hpp>
#include <io/BufferUtils.hpp>
#include <algorithm>
#include <array>
#include <iostream>
#include <map>
#include <stdexcept>
#include <string>

namespace {

using Bytes = std::vector<std::uint8_t>;
using namespace Elfpatcher::Windows;

constexpr std::size_t Pe = 0x80;
constexpr std::size_t Optional = Pe + 24;
constexpr std::size_t Table = Optional + 240;

const Bytes Png{
    0x89, 0x50, 0x4e, 0x47, 0x0d, 0x0a, 0x1a, 0x0a, 0x00, 0x00, 0x00, 0x0d, 0x49, 0x48, 0x44, 0x52,
    0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x01, 0x08, 0x06, 0x00, 0x00, 0x00, 0x1f, 0x15, 0xc4,
    0x89, 0x00, 0x00, 0x00, 0x0d, 0x49, 0x44, 0x41, 0x54, 0x78, 0x9c, 0x63, 0xf8, 0xcf, 0xc0, 0xf0,
    0x1f, 0x00, 0x05, 0x00, 0x01, 0xff, 0x89, 0x99, 0x3d, 0x1d, 0x00, 0x00, 0x00, 0x00, 0x49, 0x45,
    0x4e, 0x44, 0xae, 0x42, 0x60, 0x82};

void require(const bool condition, const std::string& message) {
    if (!condition) throw std::runtime_error(message);
}

Bytes program() {
    const std::vector<PeSection> sections{{".text", LoadRva, SectionRead | SectionExecute | 0x20u, Bytes(0x321, 0xc3)}};
    return WindowsPeWriter().Write(sections, LoadRva, std::array<PeDirectory, 16>{}, true, ImageBase, false, false);
}

std::map<std::uint32_t, Bytes> resources(const Bytes& image) {
    const auto rva = Io::ReadU32(image, Optional + 128);
    const auto header = Table + 40;
    require(Io::ReadU32(image, header + 12) == rva, "The resource directory does not start the new section");
    const auto raw = Io::ReadU32(image, header + 20);
    const Bytes data(image.begin() + raw, image.begin() + raw + Io::ReadU32(image, header + 8));
    std::map<std::uint32_t, Bytes> result;
    const auto count = Io::ReadU16(data, 14);
    for (std::size_t index = 0; index < count; ++index) {
        const auto names = Io::ReadU32(data, 20 + 8 * index) & 0x7fffffffu;
        const auto languages = Io::ReadU32(data, names + 20) & 0x7fffffffu;
        const auto entry = Io::ReadU32(data, languages + 20);
        const auto offset = Io::ReadU32(data, entry) - rva;
        result[Io::ReadU32(data, 16 + 8 * index)] = Bytes(data.begin() + offset, data.begin() + offset + Io::ReadU32(data, entry + 4));
    }
    return result;
}

LauncherContent content() {
    return {Png, "icon0.png", Png, "pic0.png", "executable=Game.exe\n"};
}

template <typename TChange>
void refuses(const std::string& name, TChange change) {
    auto image = program();
    auto values = content();
    change(image, values);
    try {
        WindowsLauncherBuilder().Build(image, values);
    } catch (const Domain::RelinkerException&) {
        return;
    }
    throw std::runtime_error("Accepted " + name);
}

void addsResources() {
    const auto original = program();
    const auto image = WindowsLauncherBuilder().Build(original, content());
    require(Io::ReadU16(image, Pe + 6) == 2, "The section count did not grow by one");
    require(std::equal(original.begin() + LoadRva, original.end(), image.begin() + LoadRva), "The program's own section changed");
    require(Io::ReadU32(image, Table + 52) == Io::ReadU32(original, Optional + 56), "The new section does not follow the image");
    require(image.size() % FileAlignment == 0 && Io::ReadU32(image, Optional + 56) % SectionAlignment == 0, "The image is not aligned");
    require(Io::ReadU32(image, Table + 56) + Io::ReadU32(image, Table + 60) == image.size(), "The new section does not end the file");
    const auto found = resources(image);
    require(found.contains(3) && found.at(3) == Png && found.contains(14) && found.contains(24), "The icon or the manifest is missing");
    require(found.at(Launcher::BannerResource) == Png, "The banner differs");
    const auto& info = found.at(Launcher::GameInfoResource);
    require(std::string(info.begin(), info.end()) == "executable=Game.exe\n", "The game information differs");
}

void acceptsMissingPictures() {
    auto values = content();
    values.Icon.reset();
    values.Banner.reset();
    const auto found = resources(WindowsLauncherBuilder().Build(program(), values));
    require(found.size() == 2 && found.contains(24) && found.contains(Launcher::GameInfoResource), "A launcher without pictures holds other resources");
}

void refusesInvalidInput() {
    refuses("an empty file", [](Bytes& image, LauncherContent&) { image.clear(); });
    refuses("a cut header", [](Bytes& image, LauncherContent&) { image.resize(Pe + 10); });
    refuses("a 32-bit program", [](Bytes& image, LauncherContent&) { Io::WriteU16(image, Pe + 4, 0x14c); });
    refuses("a full section table", [](Bytes& image, LauncherContent&) { Io::WriteU32(image, Optional + 60, Table + 79); });
    refuses("another section alignment", [](Bytes& image, LauncherContent&) { Io::WriteU32(image, Optional + 32, 0x2000); });
    refuses("a launcher that belongs to a game", [](Bytes& image, LauncherContent& values) { image = WindowsLauncherBuilder().Build(image, values); });
    refuses("a damaged banner", [](Bytes&, LauncherContent& values) { values.Banner->resize(20); });
    refuses("a damaged icon", [](Bytes&, LauncherContent& values) { values.Icon->resize(20); });
}

}

int main() {
    try {
        addsResources();
        acceptsMissingPictures();
        refusesInvalidInput();
        std::cout << "Windows launcher builder tests passed\n";
        return 0;
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
