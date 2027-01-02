#include <launcher/LauncherResources.hpp>
#include <launcher/LauncherWindow.hpp>
#include <prx/libc/include/HostExecutable.hpp>
#include <span>
#include <stdexcept>

namespace {

constexpr std::uint32_t BannerPixels = 1920;

std::span<const std::uint8_t> resource(const std::uint16_t type) {
    const auto found = FindResourceW(nullptr, MAKEINTRESOURCEW(1), MAKEINTRESOURCEW(type));
    const auto loaded = found == nullptr ? nullptr : LoadResource(nullptr, found);
    if (loaded == nullptr) return {};
    return {static_cast<const std::uint8_t*>(LockResource(loaded)), SizeofResource(nullptr, found)};
}

}

int WINAPI wWinMain(HINSTANCE, HINSTANCE, PWSTR, int) {
    try {
        const auto info = resource(Launcher::GameInfoResource);
        if (info.empty()) throw std::runtime_error("This program belongs to no game yet. The relinker makes a game's launcher with --launcher.");
        std::optional<Launcher::Picture> banner;
        if (const auto png = resource(Launcher::BannerResource); !png.empty()) banner = Launcher::Shrink(Launcher::DecodePicture(png), BannerPixels);
        Launcher::LauncherWindow(HostExecutable::Own("launcher"), Launcher::ParseGameInfo({reinterpret_cast<const char*>(info.data()), info.size()}), std::move(banner)).Run();
        return 0;
    } catch (const std::exception& error) {
        const auto text = std::string(error.what());
        std::wstring wide(text.size() + 1, L'\0');
        wide.resize(static_cast<std::size_t>(MultiByteToWideChar(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), wide.data(), static_cast<int>(wide.size()))));
        MessageBoxW(nullptr, wide.c_str(), L"Launcher", MB_OK | MB_ICONERROR);
        return 1;
    }
}
