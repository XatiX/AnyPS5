#include <launcher/LauncherWindow.hpp>
#include <prx/libc/include/HostExecutable.hpp>
#include <SDL.h>
#include <imgui.h>
#include <backends/imgui_impl_sdl2.h>
#include <backends/imgui_impl_sdlrenderer2.h>
#include <algorithm>
#include <array>
#include <charconv>
#include <cstdio>
#include <stdexcept>
#include <string_view>

namespace Launcher {

namespace {

constexpr int WindowWidth = 960;
constexpr int WindowHeight = 900;
constexpr float BannerShare = 0.28f;
constexpr float BannerPosition = 0.25f;
constexpr float TextSize = 17.0f;
constexpr float TitleSize = 38.0f;
constexpr float LabelWidth = 250.0f;
constexpr int FramesAfterEvent = 3;
constexpr int IdleMilliseconds = 400;
constexpr std::size_t OtherVariablesBytes = 8192;

constexpr std::array<std::string_view, 13> SettingVariables{
    "APS5_OUTPUT_RESOLUTION", "ANYPS5_FULLSCREEN", "ANYPS5_WINDOW_SIZE", "ANYPS5_DISPLAY_INDEX", "ANYPS5_GPU", "ANYPS5_PRESENT_MODE", "ANYPS5_FPS_LIMIT", "ANYPS5_ASPECT",
    "ANYPS5_UPSCALE", "ANYPS5_FSR_SHARPNESS", "APS5_FORCE_SDR", "ANYPS5_AUDIO_DEVICE", "ANYPS5_SUBTITLES"};
constexpr std::array<std::string_view, 7> DebugVariables{
    "ANYPS5_OVERLAY", "APS5_RAYTRACING", "APS5_RECODE_DOWNGRADES", "APS5_RECODE_LONG_FRAME_MS", "APS5_RECODE_FRAME_TIMELINE", "APS5_RECODE_HANG_MARKS", LauncherSettings::LogToFile};

std::vector<std::string_view> knownVariables() {
    std::vector<std::string_view> names(SettingVariables.begin(), SettingVariables.end());
    names.insert(names.end(), DebugVariables.begin(), DebugVariables.end());
    return names;
}

std::string utf8(const std::wstring& text) {
    const auto bytes = std::filesystem::path(text).u8string();
    return {bytes.begin(), bytes.end()};
}

[[noreturn]] void failSdl(const char* action) {
    throw std::runtime_error(std::string(action) + ": " + SDL_GetError());
}

void help(const char* text) {
    if (text != nullptr && ImGui::IsItemHovered(ImGuiHoveredFlags_ForTooltip | ImGuiHoveredFlags_AllowWhenDisabled)) {
        ImGui::BeginTooltip();
        ImGui::PushTextWrapPos(ImGui::GetFontSize() * 26.0f);
        ImGui::TextUnformatted(text);
        ImGui::PopTextWrapPos();
        ImGui::EndTooltip();
    }
}

void row(const char* label) {
    ImGui::AlignTextToFramePadding();
    ImGui::TextUnformatted(label);
    ImGui::SameLine(LabelWidth * ImGui::GetStyle().FontScaleDpi);
    ImGui::SetNextItemWidth(-1.0f);
}

void applyStyle(const float scale) {
    ImGui::StyleColorsDark();
    auto& style = ImGui::GetStyle();
    style.WindowPadding = {24.0f, 14.0f};
    style.FramePadding = {12.0f, 7.0f};
    style.ItemSpacing = {12.0f, 10.0f};
    style.FrameRounding = 5.0f;
    style.PopupRounding = 5.0f;
    style.GrabRounding = 5.0f;
    style.ChildRounding = 5.0f;
    style.TabRounding = 5.0f;
    style.WindowBorderSize = 0.0f;
    style.ScaleAllSizes(scale);
    style.FontScaleDpi = scale;
    const ImVec4 accent{0.16f, 0.44f, 0.86f, 1.0f};
    const ImVec4 bright{0.24f, 0.54f, 0.97f, 1.0f};
    const ImVec4 field{0.14f, 0.16f, 0.20f, 1.0f};
    const ImVec4 fieldHovered{0.19f, 0.22f, 0.28f, 1.0f};
    style.Colors[ImGuiCol_WindowBg] = {0.07f, 0.08f, 0.10f, 1.0f};
    style.Colors[ImGuiCol_PopupBg] = {0.10f, 0.12f, 0.15f, 1.0f};
    style.Colors[ImGuiCol_FrameBg] = field;
    style.Colors[ImGuiCol_FrameBgHovered] = fieldHovered;
    style.Colors[ImGuiCol_FrameBgActive] = fieldHovered;
    style.Colors[ImGuiCol_Button] = field;
    style.Colors[ImGuiCol_ButtonHovered] = fieldHovered;
    style.Colors[ImGuiCol_ButtonActive] = accent;
    style.Colors[ImGuiCol_Header] = accent;
    style.Colors[ImGuiCol_HeaderHovered] = bright;
    style.Colors[ImGuiCol_HeaderActive] = bright;
    style.Colors[ImGuiCol_CheckMark] = bright;
    style.Colors[ImGuiCol_SliderGrab] = accent;
    style.Colors[ImGuiCol_SliderGrabActive] = bright;
    style.Colors[ImGuiCol_Tab] = {0.10f, 0.12f, 0.15f, 1.0f};
    style.Colors[ImGuiCol_TabHovered] = bright;
    style.Colors[ImGuiCol_TabSelected] = accent;
}

}

LauncherWindow::LauncherWindow(std::filesystem::path launcher, GameInfo info, std::optional<Picture> banner) : launcherPath(std::move(launcher)), gameInfo(std::move(info)), otherVariables(OtherVariablesBytes) {
    gamePath = launcherPath.parent_path() / std::filesystem::path(std::u8string(gameInfo.Executable.begin(), gameInfo.Executable.end()));
    settings = LauncherSettings::Load(besideLauncher(".ini"));
    savedSettings = settings;
    const auto other = settings.OtherVariables(knownVariables());
    std::copy_n(other.begin(), std::min(other.size(), otherVariables.size() - 1), otherVariables.begin());
    try {
        create(banner);
        listDevices();
        checkFolder();
    } catch (...) {
        release();
        throw;
    }
}

LauncherWindow::~LauncherWindow() {
    release();
}

void LauncherWindow::create(const std::optional<Picture>& banner) {
    SDL_SetHint(SDL_HINT_WINDOWS_DPI_AWARENESS, "permonitorv2");
    SDL_SetHint(SDL_HINT_RENDER_SCALE_QUALITY, "linear");
    SDL_SetHint(SDL_HINT_VIDEO_ALLOW_SCREENSAVER, "1");
    if (SDL_Init(SDL_INIT_VIDEO) != 0) failSdl("SDL cannot start");
    if (SDL_InitSubSystem(SDL_INIT_AUDIO) != 0) message = "No sound devices were found.";
    const float scale = ImGui_ImplSDL2_GetContentScaleForDisplay(0);
    SDL_Rect area{0, 0, WindowWidth, WindowHeight};
    SDL_GetDisplayUsableBounds(0, &area);
    const int width = std::min(static_cast<int>(static_cast<float>(WindowWidth) * scale), area.w * 9 / 10);
    const int height = std::min(static_cast<int>(static_cast<float>(WindowHeight) * scale), area.h * 9 / 10);
    window = SDL_CreateWindow(gameInfo.Title.c_str(), SDL_WINDOWPOS_CENTERED, SDL_WINDOWPOS_CENTERED, width, height, SDL_WINDOW_RESIZABLE | SDL_WINDOW_ALLOW_HIGHDPI | SDL_WINDOW_HIDDEN);
    if (window == nullptr) failSdl("the window cannot be opened");
    renderer = SDL_CreateRenderer(window, -1, SDL_RENDERER_PRESENTVSYNC);
    if (renderer == nullptr) failSdl("the window cannot be drawn");
    SDL_SetWindowMinimumSize(window, std::min(width, static_cast<int>(700.0f * scale)), std::min(height, static_cast<int>(520.0f * scale)));
    if (banner) {
        bannerTexture = SDL_CreateTexture(renderer, SDL_PIXELFORMAT_RGBA32, SDL_TEXTUREACCESS_STATIC, static_cast<int>(banner->Width), static_cast<int>(banner->Height));
        if (bannerTexture == nullptr || SDL_UpdateTexture(bannerTexture, nullptr, banner->Pixels.data(), static_cast<int>(banner->Width * 4u)) != 0) failSdl("the banner cannot be shown");
        bannerWidth = static_cast<float>(banner->Width);
        bannerHeight = static_cast<float>(banner->Height);
    }
    IMGUI_CHECKVERSION();
    ImGui::CreateContext();
    contextCreated = true;
    auto& io = ImGui::GetIO();
    io.IniFilename = nullptr;
    io.LogFilename = nullptr;
    io.ConfigFlags |= ImGuiConfigFlags_NavEnableKeyboard;
    applyStyle(scale);
    platformReady = ImGui_ImplSDL2_InitForSDLRenderer(window, renderer);
    rendererReady = platformReady && ImGui_ImplSDLRenderer2_Init(renderer);
    if (!rendererReady) throw std::runtime_error("the window's controls cannot be created");
    loadFonts();
    SDL_ShowWindow(window);
}

void LauncherWindow::release() noexcept {
    if (rendererReady) ImGui_ImplSDLRenderer2_Shutdown();
    if (platformReady) ImGui_ImplSDL2_Shutdown();
    if (contextCreated) ImGui::DestroyContext();
    rendererReady = platformReady = contextCreated = false;
    if (bannerTexture != nullptr) SDL_DestroyTexture(bannerTexture);
    if (renderer != nullptr) SDL_DestroyRenderer(renderer);
    if (window != nullptr) SDL_DestroyWindow(window);
    bannerTexture = nullptr;
    renderer = nullptr;
    window = nullptr;
    SDL_Quit();
}

void LauncherWindow::loadFonts() {
    std::wstring directory(MAX_PATH, L'\0');
    directory.resize(GetWindowsDirectoryW(directory.data(), static_cast<UINT>(directory.size())));
    const auto fonts = std::filesystem::path(directory) / "Fonts";
    auto& atlas = *ImGui::GetIO().Fonts;
    const auto load = [&](const char* name, const float size) {
        const auto path = fonts / name;
        ImFont* font = std::filesystem::exists(path) ? atlas.AddFontFromFileTTF(utf8(path.wstring()).c_str(), size) : nullptr;
        if (font == nullptr) return atlas.AddFontDefault();
        ImFontConfig merged;
        merged.MergeMode = true;
        for (const auto* fallback : {"YuGothM.ttc", "malgun.ttf", "msyh.ttc", "seguisym.ttf"})
            if (std::filesystem::exists(fonts / fallback)) atlas.AddFontFromFileTTF(utf8((fonts / fallback).wstring()).c_str(), size, &merged);
        return font;
    };
    textFont = load("segoeui.ttf", TextSize);
    titleFont = load("segoeuib.ttf", TitleSize);
    ImGui::GetStyle().FontSizeBase = TextSize;
}

void LauncherWindow::listDevices() {
    displays = {{"Main monitor", ""}};
    for (int index = 0; index < SDL_GetNumVideoDisplays(); ++index) {
        SDL_DisplayMode mode{};
        if (SDL_GetDesktopDisplayMode(index, &mode) != 0) continue;
        const auto* name = SDL_GetDisplayName(index);
        const auto size = std::to_string(mode.w) + "x" + std::to_string(mode.h);
        displays.push_back({std::to_string(index + 1) + ": " + (name == nullptr ? "Monitor" : name) + ", " + size + ", " + std::to_string(mode.refresh_rate) + " Hz", std::to_string(index)});
        if (!largestDisplay || static_cast<std::uint32_t>(mode.w) > largestDisplay->Width) largestDisplay = PictureSize{static_cast<std::uint32_t>(mode.w), static_cast<std::uint32_t>(mode.h)};
    }
    graphicsCards = {{"Automatic", ""}};
    DISPLAY_DEVICEW device{};
    device.cb = sizeof(device);
    for (DWORD index = 0; EnumDisplayDevicesW(nullptr, index, &device, 0); ++index) {
        const auto name = utf8(device.DeviceString);
        if ((device.StateFlags & DISPLAY_DEVICE_MIRRORING_DRIVER) == 0 && std::ranges::none_of(graphicsCards, [&](const Choice& known) { return known.Value == name; })) graphicsCards.push_back({name, name});
        device.cb = sizeof(device);
    }
    audioDevices = {{"Windows default", ""}};
    for (int index = 0; index < SDL_GetNumAudioDevices(0); ++index)
        if (const auto* name = SDL_GetAudioDeviceName(index, 0)) audioDevices.push_back({name, name});
}

void LauncherWindow::checkFolder() {
    problem.clear();
    const auto folder = gamePath.parent_path();
    if (!std::filesystem::is_regular_file(gamePath)) problem = gameInfo.Executable + " is not in this folder.";
    else if (!std::filesystem::is_directory(folder / "libs")) problem = "The libs folder with the system libraries is missing.";
    else if (!std::filesystem::is_directory(folder / "app0") && !std::filesystem::is_regular_file(folder / "app0.zar")) problem = "The app0 folder with the game's files is missing.";
    lastRun = LoadRunReport(folder);
    lastOutput = LoadLastOutputSize(folder);
}

std::filesystem::path LauncherWindow::besideLauncher(const char* suffix) const {
    auto path = launcherPath;
    path.replace_extension();
    path += suffix;
    return path;
}

void LauncherWindow::save() {
    if (settings == savedSettings) return;
    try {
        settings.Save(besideLauncher(".ini"));
        savedSettings = settings;
    } catch (const std::exception& error) {
        message = error.what();
    }
}

void LauncherWindow::play() {
    message.clear();
    checkFolder();
    if (!problem.empty()) return;
    save();
    try {
        if (GameProcess::IsRunning(gamePath)) {
            message = gameInfo.Title + " is already running.";
            return;
        }
        std::optional<std::filesystem::path> log;
        if (!settings.Get(LauncherSettings::LogToFile).empty()) log = besideLauncher(".log");
        game.Start(gamePath, settings.Environment(), log);
        SDL_MinimizeWindow(window);
    } catch (const std::exception& error) {
        message = error.what();
    }
}

void LauncherWindow::pollGame() {
    const auto code = game.PollExit();
    if (!code) return;
    checkFolder();
    char text[16];
    std::snprintf(text, sizeof(text), *code > 0xffffu ? "0x%08X" : "%u", static_cast<unsigned>(*code));
    message = *code == 0u ? std::string() : gameInfo.Title + " ended with code " + text + ".";
    SDL_RestoreWindow(window);
}

void LauncherWindow::Run() {
    int frames = FramesAfterEvent;
    while (true) {
        SDL_Event event{};
        bool received = frames > 0 ? SDL_PollEvent(&event) != 0 : SDL_WaitEventTimeout(&event, IdleMilliseconds) != 0;
        while (received) {
            ImGui_ImplSDL2_ProcessEvent(&event);
            if (event.type == SDL_QUIT) {
                save();
                return;
            }
            frames = FramesAfterEvent;
            received = SDL_PollEvent(&event) != 0;
        }
        const bool active = game.Active();
        pollGame();
        if (active != game.Active()) frames = FramesAfterEvent;
        if ((SDL_GetWindowFlags(window) & SDL_WINDOW_MINIMIZED) != 0) {
            frames = 0;
            continue;
        }
        if (ImGui::GetIO().WantTextInput) frames = std::max(frames, 1);
        if (frames == 0) continue;
        --frames;
        draw();
    }
}

void LauncherWindow::draw() {
    ImGui_ImplSDLRenderer2_NewFrame();
    ImGui_ImplSDL2_NewFrame();
    ImGui::NewFrame();
    drawMain();
    ImGui::Render();
    const auto& io = ImGui::GetIO();
    SDL_RenderSetScale(renderer, io.DisplayFramebufferScale.x, io.DisplayFramebufferScale.y);
    SDL_SetRenderDrawColor(renderer, 18, 20, 25, 255);
    SDL_RenderClear(renderer);
    ImGui_ImplSDLRenderer2_RenderDrawData(ImGui::GetDrawData(), renderer);
    SDL_RenderPresent(renderer);
}

void LauncherWindow::drawBanner(const float width, const float height) {
    auto* const list = ImGui::GetWindowDrawList();
    const auto origin = ImGui::GetWindowPos();
    const ImVec2 end{origin.x + width, origin.y + height};
    if (bannerTexture != nullptr) {
        const auto region = CoverRegion(bannerWidth, bannerHeight, width, height, BannerPosition);
        list->AddImage(reinterpret_cast<ImTextureID>(bannerTexture), origin, end, {region.Left, region.Top}, {region.Right, region.Bottom});
    } else {
        list->AddRectFilledMultiColor(origin, end, IM_COL32(24, 46, 88, 255), IM_COL32(18, 28, 50, 255), IM_COL32(18, 20, 25, 255), IM_COL32(18, 20, 25, 255));
    }
    const ImVec2 middle{origin.x, origin.y + height * 0.5f};
    list->AddRectFilledMultiColor(middle, end, IM_COL32(18, 20, 25, 0), IM_COL32(18, 20, 25, 0), IM_COL32(18, 20, 25, 255), IM_COL32(18, 20, 25, 255));
    const auto scale = ImGui::GetStyle().FontScaleDpi;
    const auto left = origin.x + ImGui::GetStyle().WindowPadding.x;
    const auto titleTop = end.y - (TitleSize + TextSize + 22.0f) * scale;
    const auto shadow = 2.0f * scale;
    list->AddText(titleFont, TitleSize * scale, {left + shadow, titleTop + shadow}, IM_COL32(0, 0, 0, 200), gameInfo.Title.c_str());
    list->AddText(titleFont, TitleSize * scale, {left, titleTop}, IM_COL32(255, 255, 255, 255), gameInfo.Title.c_str());
    auto details = gameInfo.TitleId;
    if (!gameInfo.Version.empty()) details += (details.empty() ? "Version " : "  |  Version ") + gameInfo.Version;
    if (lastRun) {
        details += "  |  Last report " + lastRun->Date;
        if (lastRun->AverageFps) {
            char fps[32];
            std::snprintf(fps, sizeof(fps), ", %.0f fps on average", *lastRun->AverageFps);
            details += fps;
        }
    }
    list->AddText(textFont, TextSize * scale, {left, end.y - (TextSize + 14.0f) * scale}, IM_COL32(205, 212, 222, 255), details.c_str());
    ImGui::SetCursorPosY(height);
}

void LauncherWindow::drawMain() {
    const auto* viewport = ImGui::GetMainViewport();
    ImGui::SetNextWindowPos(viewport->Pos);
    ImGui::SetNextWindowSize(viewport->Size);
    ImGui::Begin("launcher", nullptr, ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoBringToFrontOnFocus | ImGuiWindowFlags_NoScrollWithMouse);
    drawBanner(viewport->Size.x, viewport->Size.y * BannerShare + 40.0f * ImGui::GetStyle().FontScaleDpi);
    const auto bar = 74.0f * ImGui::GetStyle().FontScaleDpi;
    if (ImGui::BeginTabBar("pages")) {
        if (ImGui::BeginTabItem("Settings")) {
            ImGui::BeginChild("settings", {0.0f, -bar});
            drawSettings();
            ImGui::EndChild();
            ImGui::EndTabItem();
        }
        if (ImGui::BeginTabItem("Debug")) {
            ImGui::BeginChild("debug", {0.0f, -bar});
            drawDebug();
            ImGui::EndChild();
            ImGui::EndTabItem();
        }
        ImGui::EndTabBar();
    }
    drawPlayBar();
    ImGui::End();
    if (!ImGui::IsAnyItemActive()) save();
}

void LauncherWindow::choice(const char* label, const char* variable, const std::vector<Choice>& choices, const char* text) {
    const auto value = settings.Get(variable);
    const auto selected = std::ranges::find(choices, value, &Choice::Value);
    const auto shown = selected == choices.end() ? value : selected->Label;
    row(label);
    ImGui::PushID(variable);
    const bool open = ImGui::BeginCombo("##value", shown.c_str());
    if (!open) help(text);
    if (open) {
        for (std::size_t index = 0; index < choices.size(); ++index) {
            ImGui::PushID(static_cast<int>(index));
            if (ImGui::Selectable(choices[index].Label.c_str(), choices[index].Value == value)) settings.Set(variable, choices[index].Value);
            ImGui::PopID();
        }
        ImGui::EndCombo();
    }
    ImGui::PopID();
}

void LauncherWindow::toggle(const char* label, const char* variable, const char* value, const char* text) {
    bool on = !settings.Get(variable).empty();
    row(label);
    ImGui::PushID(variable);
    if (ImGui::Checkbox("##value", &on)) settings.Set(variable, on ? value : "");
    help(text);
    ImGui::PopID();
}

std::string LauncherWindow::upscalingObstacle() const {
    const auto requested = settings.Get("APS5_OUTPUT_RESOLUTION");
    auto output = lastOutput;
    if (requested == "3840x2160") output = PictureSize{3840, 2160};
    else if (requested == "1920x1080") output.reset();
    if (!output) return {};
    auto target = largestDisplay;
    if (const auto fixed = ParsePictureSize(settings.Get("ANYPS5_WINDOW_SIZE")); fixed && settings.Get("ANYPS5_FULLSCREEN").empty()) target = fixed;
    if (!target || target->Width > output->Width || target->Height > output->Height) return {};
    return "No effect: the game already outputs " + std::to_string(output->Width) + "x" + std::to_string(output->Height) + ", which fills this window.";
}

void LauncherWindow::upscaling() {
    const auto obstacle = upscalingObstacle();
    bool on = !settings.Get("ANYPS5_UPSCALE").empty();
    row("FSR 1 upscaling");
    ImGui::BeginDisabled(!obstacle.empty());
    if (ImGui::Checkbox("##upscale", &on)) settings.Set("ANYPS5_UPSCALE", on ? "fsr" : "");
    help(obstacle.empty() ? "Sharper scaling of the finished picture when the window is larger than the game's output. The game does not draw less." : obstacle.c_str());
    if (on && obstacle.empty()) {
        ImGui::SameLine();
        float sharpness = 0.2f;
        const auto text = settings.Get("ANYPS5_FSR_SHARPNESS");
        std::from_chars(text.data(), text.data() + text.size(), sharpness);
        ImGui::SetNextItemWidth(-1.0f);
        if (ImGui::SliderFloat("##sharpness", &sharpness, 0.0f, 2.0f, "Softness %.1f", ImGuiSliderFlags_AlwaysClamp)) {
            char value[16];
            std::snprintf(value, sizeof(value), "%.1f", static_cast<double>(sharpness));
            settings.Set("ANYPS5_FSR_SHARPNESS", value);
        }
    }
    ImGui::EndDisabled();
    if (!obstacle.empty()) {
        ImGui::SameLine();
        ImGui::TextDisabled("%s", obstacle.c_str());
    }
}

void LauncherWindow::drawSettings() {
    ImGui::SeparatorText("Picture");
    choice("Tell the game", "APS5_OUTPUT_RESOLUTION", {{"Automatic, from your monitor", ""}, {"4K", "3840x2160"}, {"1080p", "1920x1080"}}, "A PS5 reports only these two output sizes. With 1080p a game may draw less. Each game decides.");
    choice("Window", "ANYPS5_FULLSCREEN", {{"In a window", ""}, {"Full screen", "1"}}, "F11 switches while playing.");
    ImGui::BeginDisabled(!settings.Get("ANYPS5_FULLSCREEN").empty());
    choice("Window size", "ANYPS5_WINDOW_SIZE", {{"Automatic", ""}, {"1280x720", "1280x720"}, {"1920x1080", "1920x1080"}, {"2560x1440", "2560x1440"}, {"3440x1440", "3440x1440"}, {"3840x2160", "3840x2160"}}, "Only scales the finished picture. The game draws the same.");
    ImGui::EndDisabled();
    choice("Monitor", "ANYPS5_DISPLAY_INDEX", displays, nullptr);
    choice("Graphics card", "ANYPS5_GPU", graphicsCards, nullptr);
    choice("Display sync", "ANYPS5_PRESENT_MODE", {{"V-Sync", ""}, {"V-Sync, newest picture", "fifo_latest_ready"}, {"Mailbox", "mailbox"}, {"Off, may tear", "immediate"}}, "A mode the graphics card does not offer may stop the start.");
    choice("Frame limit", "ANYPS5_FPS_LIMIT", {{"None", ""}, {"30 fps", "30"}, {"60 fps", "60"}, {"120 fps", "120"}}, nullptr);
    choice("Picture shape", "ANYPS5_ASPECT", {{"Keep shape", ""}, {"Stretch to the window", "stretch"}, {"Original size, centred", "native"}}, nullptr);
    upscaling();
    toggle("Turn HDR off", "APS5_FORCE_SDR", "1", nullptr);
    ImGui::SeparatorText("Sound and text");
    choice("Sound output", "ANYPS5_AUDIO_DEVICE", audioDevices, nullptr);
    choice("Subtitles", "ANYPS5_SUBTITLES", {{"The game decides", ""}, {"On", "on"}, {"Off", "off"}}, "Passed on as the PS5's subtitle setting. A game may ignore it.");
    ImGui::Spacing();
    if (ImGui::Button("Reset settings")) settings.Reset(SettingVariables);
}

void LauncherWindow::drawDebug() {
    ImGui::TextDisabled("For finding faults. These can make the game slower.");
    choice("Overlay", "ANYPS5_OVERLAY", {{"Off", ""}, {"Simple", "1"}, {"Detailed", "2"}}, nullptr);
    choice("Ray tracing", "APS5_RAYTRACING", {{"Emulated", ""}, {"Off, rays hit nothing", "miss"}}, "Changing this builds the affected shaders again.");
    choice("Game log", LauncherSettings::LogToFile.data(), {{"Console window", ""}, {"File beside the launcher", "1"}}, nullptr);
    choice("Log long frames", "APS5_RECODE_LONG_FRAME_MS", {{"Off", ""}, {"Above 20 ms", "20"}, {"Above 33 ms", "33"}, {"Above 50 ms", "50"}, {"Above 100 ms", "100"}}, nullptr);
    toggle("Report fallbacks", "APS5_RECODE_DOWNGRADES", "10", "Every 10 seconds the log lists what the driver could not do exactly.");
    toggle("Frame timeline", "APS5_RECODE_FRAME_TIMELINE", "1", "Every 10 seconds the log shows where the time of a frame went.");
    toggle("Find GPU hangs", "APS5_RECODE_HANG_MARKS", "1", "Logs the shader the graphics card stopped in.");
    ImGui::TextUnformatted("Other variables, one NAME=value per line");
    if (ImGui::InputTextMultiline("##other", otherVariables.data(), otherVariables.size(), {-1.0f, ImGui::GetTextLineHeight() * 4.5f})) settings.SetOtherVariables(knownVariables(), otherVariables.data());
    if (ImGui::Button("Reset debug options")) {
        settings.Reset(DebugVariables);
        std::ranges::fill(otherVariables, '\0');
        settings.SetOtherVariables(knownVariables(), {});
    }
}

void LauncherWindow::drawPlayBar() {
    const auto scale = ImGui::GetStyle().FontScaleDpi;
    const ImVec2 playSize{170.0f * scale, 46.0f * scale};
    const ImVec2 compileSize{210.0f * scale, 46.0f * scale};
    ImGui::SetCursorPosY(ImGui::GetWindowHeight() - playSize.y - ImGui::GetStyle().WindowPadding.y);
    const auto top = ImGui::GetCursorPosY();
    const bool debugging = std::ranges::any_of(DebugVariables, [&](const auto name) { return !settings.Get(name).empty(); }) || otherVariables.front() != '\0';
    std::string text = game.Active() ? gameInfo.Title + " is running." : !problem.empty() ? problem : message;
    if (text.empty() && debugging) text = "Debug options are on.";
    const auto buttons = playSize.x + compileSize.x + ImGui::GetStyle().ItemSpacing.x;
    const auto right = ImGui::GetWindowWidth() - ImGui::GetStyle().WindowPadding.x;
    ImGui::SetCursorPosY(top + ImGui::GetStyle().FramePadding.y);
    ImGui::PushTextWrapPos(right - buttons - ImGui::GetStyle().ItemSpacing.x);
    ImGui::PushStyleColor(ImGuiCol_Text, problem.empty() ? ImVec4{0.78f, 0.82f, 0.88f, 1.0f} : ImVec4{1.0f, 0.62f, 0.45f, 1.0f});
    ImGui::TextUnformatted(text.c_str());
    ImGui::PopStyleColor();
    ImGui::PopTextWrapPos();
    ImGui::SetCursorPos({right - buttons, top});
    ImGui::BeginDisabled();
    ImGui::Button("Precompile shaders", compileSize);
    ImGui::EndDisabled();
    help("Not available yet.");
    ImGui::SetCursorPos({right - playSize.x, top});
    ImGui::BeginDisabled(game.Active());
    ImGui::PushStyleColor(ImGuiCol_Button, ImVec4{0.16f, 0.44f, 0.86f, 1.0f});
    ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImVec4{0.24f, 0.54f, 0.97f, 1.0f});
    if (ImGui::Button(game.Active() ? "Running" : "Play", playSize)) play();
    ImGui::PopStyleColor(2);
    ImGui::EndDisabled();
}

}
