#include <GameLauncher.hpp>
#include <domain/Types.hpp>
#include <elfpatcher/windows/WindowsLauncherBuilder.hpp>
#include <io/FileReader.hpp>
#include <io/NativePath.hpp>
#include <launcher/LauncherResources.hpp>
#include "prx/libc/include/HostExecutable.hpp"
#include "prx/libkernel/AppMetadata/include/ParamJsonParser.hpp"
#include "prx/libkernel/AppMetadata/include/ParamSfoParser.hpp"
#include <algorithm>
#include <optional>

namespace Cli {

namespace {

std::optional<std::vector<std::uint8_t>> readOptional(const std::filesystem::path& path) {
    if (!std::filesystem::is_regular_file(path)) return std::nullopt;
    return Io::FileReader().Read(Io::Utf8Path(path));
}

std::string singleLine(std::string text) {
    std::replace_if(text.begin(), text.end(), [](const char value) {
        const auto byte = static_cast<unsigned char>(value);
        return byte < 0x20 || byte == 0x7f;
    }, ' ');
    return text;
}

}

std::filesystem::path LauncherProgramPath() {
    return HostExecutable::Own("LauncherProgramPath").parent_path() / Launcher::ProgramName;
}

std::filesystem::path LauncherMetadataDirectory(const std::filesystem::path& input, const std::filesystem::path& executable) {
    const auto beside = input.parent_path() / "sce_sys";
    const auto runtime = executable.parent_path() / "app0" / "sce_sys";
    return !std::filesystem::is_directory(beside) && std::filesystem::is_directory(runtime) ? runtime : beside;
}

std::filesystem::path LauncherOutputPath(const std::filesystem::path& executable) {
    return executable.parent_path() / Io::NativePath(Io::Utf8Path(executable.stem()) + std::string(Launcher::OutputSuffix));
}

std::string LauncherGameInfo(const std::filesystem::path& sceSysDirectory, const std::filesystem::path& executable) {
    const bool json = std::filesystem::exists(sceSysDirectory / "param.json");
    const auto path = sceSysDirectory / (json ? "param.json" : "param.sfo");
    ParsedParamJson metadata;
    if (json || std::filesystem::exists(path)) {
        try {
            metadata = json ? parseParamJson(path) : parseParamSfo(path);
        } catch (const std::exception& error) {
            throw Domain::RelinkerException("Invalid '" + Io::Utf8Path(path) + "': " + error.what());
        }
    }
    const auto title = metadata.title.empty() ? Io::Utf8Path(executable.stem()) : metadata.title;
    return "executable=" + singleLine(Io::Utf8Path(executable.filename())) + "\ntitle=" + singleLine(title) +
           "\ntitleId=" + singleLine(metadata.titleId) + "\nversion=" + singleLine(metadata.contentVersion) + '\n';
}

GameLauncher PrepareGameLauncher(const std::filesystem::path& program, const std::filesystem::path& sceSysDirectory, const std::filesystem::path& executable) {
    auto bytes = readOptional(program);
    if (!bytes) throw Domain::RelinkerException("The launcher program is missing: " + Io::Utf8Path(program) + ". Put " + std::string(Launcher::ProgramName) + " beside the relinker or leave out --launcher");
    Elfpatcher::Windows::LauncherContent content;
    content.IconPath = sceSysDirectory / "icon0.png";
    content.Icon = readOptional(content.IconPath);
    for (const auto* name : {"pic0.png", "pic1.png"}) {
        content.BannerPath = sceSysDirectory / name;
        content.Banner = readOptional(content.BannerPath);
        if (content.Banner) break;
    }
    content.GameInfo = LauncherGameInfo(sceSysDirectory, executable);
    return {LauncherOutputPath(executable), Elfpatcher::Windows::WindowsLauncherBuilder().Build(std::move(*bytes), content)};
}

}
