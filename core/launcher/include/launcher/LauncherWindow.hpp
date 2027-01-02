#ifndef CORE_LAUNCHER_INCLUDE_LAUNCHER_LAUNCHERWINDOW_HPP
#define CORE_LAUNCHER_INCLUDE_LAUNCHER_LAUNCHERWINDOW_HPP

#include <launcher/Banner.hpp>
#include <launcher/GameInfo.hpp>
#include <launcher/GameProcess.hpp>
#include <launcher/LauncherSettings.hpp>
#include <launcher/RunHistory.hpp>
#include <filesystem>
#include <optional>
#include <string>
#include <vector>

struct ImFont;
struct SDL_Renderer;
struct SDL_Texture;
struct SDL_Window;

namespace Launcher {

struct Choice {
    std::string Label;
    std::string Value;
};

class LauncherWindow {
public:
    LauncherWindow(std::filesystem::path launcher, GameInfo info, std::optional<Picture> banner);
    ~LauncherWindow();
    LauncherWindow(const LauncherWindow&) = delete;
    LauncherWindow& operator=(const LauncherWindow&) = delete;

    void Run();

private:
    void create(const std::optional<Picture>& banner);
    void release() noexcept;
    void loadFonts();
    void listDevices();
    void checkFolder();
    void pollGame();
    void play();
    void save();
    void draw();
    void drawBanner(float width, float height);
    void drawMain();
    void drawSettings();
    void drawDebug();
    void drawPlayBar();
    void choice(const char* label, const char* variable, const std::vector<Choice>& choices, const char* help);
    void toggle(const char* label, const char* variable, const char* value, const char* help);
    void upscaling();
    std::string upscalingObstacle() const;
    std::filesystem::path besideLauncher(const char* suffix) const;

    std::filesystem::path launcherPath;
    std::filesystem::path gamePath;
    GameInfo gameInfo;
    LauncherSettings settings;
    LauncherSettings savedSettings;
    GameProcess game;
    std::optional<RunSummary> lastRun;
    std::optional<PictureSize> lastOutput;
    std::optional<PictureSize> largestDisplay;
    std::vector<Choice> displays;
    std::vector<Choice> graphicsCards;
    std::vector<Choice> audioDevices;
    std::vector<char> otherVariables;
    std::string problem;
    std::string message;
    SDL_Window* window = nullptr;
    SDL_Renderer* renderer = nullptr;
    SDL_Texture* bannerTexture = nullptr;
    float bannerWidth = 0.0f;
    float bannerHeight = 0.0f;
    ImFont* textFont = nullptr;
    ImFont* titleFont = nullptr;
    bool contextCreated = false;
    bool platformReady = false;
    bool rendererReady = false;
};

}

#endif
