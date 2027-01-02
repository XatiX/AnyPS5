#include <launcher/LauncherSettings.hpp>
#include <algorithm>
#include <fstream>
#include <iterator>
#include <stdexcept>

namespace Launcher {

namespace {

std::string_view trimmed(std::string_view text) {
    const auto first = text.find_first_not_of(" \t\r");
    if (first == std::string_view::npos) return {};
    return text.substr(first, text.find_last_not_of(" \t\r") - first + 1);
}

bool contains(std::span<const std::string_view> names, std::string_view name) {
    return std::find(names.begin(), names.end(), name) != names.end();
}

}

bool LauncherSettings::ValidVariableName(std::string_view name) {
    if (name.empty() || (name.front() >= '0' && name.front() <= '9')) return false;
    return std::all_of(name.begin(), name.end(), [](const char value) {
        return (value >= 'A' && value <= 'Z') || (value >= 'a' && value <= 'z') || (value >= '0' && value <= '9') || value == '_';
    });
}

LauncherSettings LauncherSettings::Parse(std::string_view text) {
    LauncherSettings settings;
    while (!text.empty()) {
        const auto end = text.find('\n');
        const auto line = trimmed(text.substr(0, end));
        text.remove_prefix(end == std::string_view::npos ? text.size() : end + 1);
        const auto separator = line.find('=');
        if (separator == std::string_view::npos) continue;
        const auto name = trimmed(line.substr(0, separator));
        if (name == LogToFile || ValidVariableName(name)) settings.Set(name, trimmed(line.substr(separator + 1)));
    }
    return settings;
}

LauncherSettings LauncherSettings::Load(const std::filesystem::path& path) {
    std::ifstream stream(path, std::ios::binary);
    if (!stream) return {};
    return Parse(std::string{std::istreambuf_iterator<char>(stream), std::istreambuf_iterator<char>()});
}

std::string LauncherSettings::Serialize() const {
    std::string text;
    for (const auto& [name, value] : values) text += name + '=' + value + '\n';
    return text;
}

void LauncherSettings::Save(const std::filesystem::path& path) const {
    auto temporary = path;
    temporary += ".new";
    {
        std::ofstream stream(temporary, std::ios::binary | std::ios::trunc);
        stream << Serialize() << std::flush;
        if (!stream) throw std::runtime_error("the settings cannot be written beside the launcher");
    }
    std::filesystem::rename(temporary, path);
}

std::string LauncherSettings::Get(std::string_view name) const {
    const auto found = values.find(name);
    return found == values.end() ? std::string() : found->second;
}

void LauncherSettings::Set(std::string_view name, std::string_view value) {
    if (value.empty()) {
        if (const auto found = values.find(name); found != values.end()) values.erase(found);
        return;
    }
    std::string line(value);
    std::erase_if(line, [](const char character) { return character == '\n' || character == '\r' || character == '\0'; });
    values.insert_or_assign(std::string(name), std::move(line));
}

void LauncherSettings::Reset(std::span<const std::string_view> names) {
    std::erase_if(values, [&](const auto& entry) { return contains(names, entry.first); });
}

std::map<std::string, std::string> LauncherSettings::Environment() const {
    std::map<std::string, std::string> result;
    for (const auto& [name, value] : values)
        if (ValidVariableName(name)) result.emplace(name, value);
    return result;
}

std::string LauncherSettings::OtherVariables(std::span<const std::string_view> known) const {
    std::string text;
    for (const auto& [name, value] : values)
        if (ValidVariableName(name) && !contains(known, name)) text += name + '=' + value + '\n';
    return text;
}

void LauncherSettings::SetOtherVariables(std::span<const std::string_view> known, std::string_view text) {
    std::erase_if(values, [&](const auto& entry) { return ValidVariableName(entry.first) && !contains(known, entry.first); });
    for (const auto& [name, value] : Parse(text).values)
        if (ValidVariableName(name) && !contains(known, name)) Set(name, value);
}

}
