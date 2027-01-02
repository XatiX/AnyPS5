#include <launcher/Banner.hpp>
#include <launcher/GameInfo.hpp>
#include <launcher/GameProcess.hpp>
#include <launcher/LauncherSettings.hpp>
#include <launcher/RunHistory.hpp>
#include <prx/libc/include/HostExecutable.hpp>
#include <array>
#include <chrono>
#include <cmath>
#include <fstream>
#include <iostream>
#include <iterator>
#include <stdexcept>
#include <thread>

namespace {

using namespace Launcher;

void require(const bool condition, const std::string& message) {
    if (!condition) throw std::runtime_error(message);
}

void gameInfo() {
    const auto info = ParseGameInfo("executable=Game.exe\ntitle=A=B\ntitleId=PPSA00000\nversion=01.000\nlater=1\n");
    require(info.Executable == "Game.exe" && info.Title == "A=B" && info.TitleId == "PPSA00000" && info.Version == "01.000", "The game information was misread");
    for (const auto* text : {"title=No program\n", "executable=..\\Game.exe\n", "executable=C:Game.exe\n", ""}) {
        bool refused = false;
        try {
            static_cast<void>(ParseGameInfo(text));
        } catch (const std::runtime_error&) {
            refused = true;
        }
        require(refused, std::string("Accepted game information: ") + text);
    }
}

void settings() {
    constexpr std::array<std::string_view, 2> known{"ANYPS5_OVERLAY", "ANYPS5_GPU"};
    auto values = LauncherSettings::Parse("ANYPS5_OVERLAY = 2\r\nnonsense\n1BAD=3\nAPS5_EXTRA=a=b\nlauncher.logToFile=1\nEMPTY=\n");
    require(values.Get("ANYPS5_OVERLAY") == "2" && values.Get("APS5_EXTRA") == "a=b" && values.Get("1BAD").empty(), "The settings were misread");
    require(values.Environment() == std::map<std::string, std::string>{{"ANYPS5_OVERLAY", "2"}, {"APS5_EXTRA", "a=b"}}, "The environment holds other names");
    require(LauncherSettings::Parse(values.Serialize()) == values, "The settings do not round trip");
    require(values.OtherVariables(known) == "APS5_EXTRA=a=b\n", "The other variables were misread");
    values.SetOtherVariables(known, "ANYPS5_OVERLAY=9\nAPS5_NEW=1\nhalf");
    require(values.Get("ANYPS5_OVERLAY") == "2" && values.Get("APS5_NEW") == "1" && values.Get("APS5_EXTRA").empty(), "The other variables were not replaced");
    require(values.Get(LauncherSettings::LogToFile) == "1", "The launcher's own setting was lost");
    values.Reset(known);
    require(values.Get("ANYPS5_OVERLAY").empty() && values.Get("APS5_NEW") == "1", "The reset changed other settings");
    values.Set("ANYPS5_GPU", "a\nAPS5_INJECTED=1");
    require(LauncherSettings::Parse(values.Serialize()).Get("APS5_INJECTED").empty(), "A value added another variable");
}

void history() {
    const auto summary = ParseRunReport(R"({"format": "anyps5-report", "generated": "2026-12-28T14:12:48Z", "run": {"exit": "clean", "averageFps": 48.189}})");
    require(summary && summary->Date == "2026-12-28" && summary->Exit == "clean" && summary->AverageFps && std::abs(*summary->AverageFps - 48.189) < 1e-9, "The run report was misread");
    const auto silent = ParseRunReport(R"({"format": "anyps5-report", "generated": "2026-12-28T14:12:48Z", "run": {"averageFps": null}})");
    require(silent && !silent->AverageFps, "A run without a frame rate was misread");
    require(!ParseRunReport("") && !ParseRunReport(R"({"format": "other", "generated": "2026-12-28T14:12:48Z", "run": {}})"), "Another file passed as a run report");
    require(LastOutputSize("{\"resolution\":\"1920x1080\"}\n{\"resolution\":\"3840x2160\"}\n") == PictureSize{3840, 2160}, "The last output size was misread");
    require(LastOutputSize("{\"resolution\":\"1920x1080\"}\n{\"resolution\":null}\n") == PictureSize{1920, 1080}, "An unknown size hid the one before");
    require(!LastOutputSize("") && !ParsePictureSize("0x10") && !ParsePictureSize("10x") && !ParsePictureSize("10x10x"), "An invalid size was accepted");
}

void banner() {
    Picture picture{4, 2, std::vector<std::uint8_t>(32, 0)};
    for (std::size_t index = 0; index < 32; ++index) picture.Pixels[index] = index % 8 < 4 ? 10 : 30;
    const auto small = Shrink(picture, 2);
    require(small.Width == 2 && small.Height == 1 && small.Pixels == std::vector<std::uint8_t>(8, 20), "The picture was shrunk wrongly");
    require(Shrink(picture, 4).Pixels == picture.Pixels, "A picture that fits was changed");
    const auto wide = CoverRegion(1600, 900, 1600, 300, 0.25f);
    require(wide.Left == 0.0f && wide.Right == 1.0f && std::abs(wide.Bottom - wide.Top - 1.0f / 3.0f) < 1e-5f && std::abs(wide.Top - 1.0f / 6.0f) < 1e-5f, "A wide banner shows the wrong part");
    const auto tall = CoverRegion(1600, 900, 300, 300, 0.25f);
    require(tall.Top == 0.0f && tall.Bottom == 1.0f && std::abs(tall.Left + tall.Right - 1.0f) < 1e-5f, "A tall banner is not centred");
}

void process() {
    const auto own = HostExecutable::Own("launcher tests");
    const auto folder = std::filesystem::temp_directory_path() / (L"anyps5 launcher \u00e4 " + std::to_wstring(GetCurrentProcessId()));
    std::filesystem::create_directories(folder);
    const auto log = folder / "run.log";
    require(GameProcess::IsRunning(own) && !GameProcess::IsRunning(folder / own.filename()), "The running program was not recognised");
    GameProcess game;
    game.Start(own, {{"LAUNCHER_TEST_CHILD", "sharp \xc3\xa4"}}, log);
    std::optional<std::uint32_t> code;
    for (int attempt = 0; attempt < 500 && !code; ++attempt) {
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
        code = game.PollExit();
    }
    require(code == 7u && !game.Active(), "The exit code was not reported");
    std::ifstream stream(log, std::ios::binary);
    const std::string text{std::istreambuf_iterator<char>(stream), std::istreambuf_iterator<char>()};
    stream.close();
    std::filesystem::remove_all(folder);
    require(text == "setting and folder arrived", "The started program reported: " + text);
}

int child(const wchar_t* value) {
    const auto folder = HostExecutable::Own("launcher tests").parent_path();
    const bool arrived = std::wstring_view(value) == L"sharp \u00e4" && std::filesystem::equivalent(std::filesystem::current_path(), folder) && _wgetenv(L"SystemRoot") != nullptr;
    std::cout << (arrived ? "setting and folder arrived" : "setting or folder is wrong") << std::flush;
    return 7;
}

}

int main() {
    if (const auto* value = _wgetenv(L"LAUNCHER_TEST_CHILD")) return child(value);
    try {
        gameInfo();
        settings();
        history();
        banner();
        process();
        std::cout << "Launcher core tests passed\n";
        return 0;
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
