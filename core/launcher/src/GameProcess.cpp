#include <launcher/GameProcess.hpp>
#include <prx/libc/include/HostExecutable.hpp>
#include <tlhelp32.h>
#include <algorithm>
#include <cwchar>
#include <memory>
#include <system_error>
#include <vector>

namespace Launcher {

namespace {

struct NameOrder {
    bool operator()(const std::wstring& left, const std::wstring& right) const {
        return CompareStringOrdinal(left.c_str(), static_cast<int>(left.size()), right.c_str(), static_cast<int>(right.size()), TRUE) == CSTR_LESS_THAN;
    }
};

struct HandleCloser {
    void operator()(void* handle) const { CloseHandle(handle); }
};

using OwnedHandle = std::unique_ptr<void, HandleCloser>;

OwnedHandle owned(const HANDLE handle) {
    return OwnedHandle(handle == INVALID_HANDLE_VALUE ? nullptr : handle);
}

[[noreturn]] void fail(const char* action) {
    throw std::system_error(static_cast<int>(GetLastError()), std::system_category(), action);
}

}

std::wstring EnvironmentBlock(const std::map<std::string, std::string>& changes) {
    std::map<std::wstring, std::wstring, NameOrder> values;
    std::wstring drives;
    auto* const inherited = GetEnvironmentStringsW();
    if (inherited == nullptr) fail("the environment cannot be read");
    for (const auto* entry = inherited; *entry != L'\0'; entry += std::wcslen(entry) + 1) {
        const std::wstring line(entry);
        const auto separator = line.find(L'=', 1);
        if (line.front() == L'=') drives += line + L'\0';
        else if (separator != std::wstring::npos) values.insert_or_assign(line.substr(0, separator), line.substr(separator + 1));
    }
    FreeEnvironmentStringsW(inherited);
    for (const auto& [name, value] : changes) values.insert_or_assign(HostExecutable::Wide(name, "launcher setting"), HostExecutable::Wide(value, "launcher setting"));
    auto block = std::move(drives);
    for (const auto& [name, value] : values) block += name + L'=' + value + L'\0';
    block += L'\0';
    return block;
}

GameProcess::~GameProcess() {
    if (process != nullptr) CloseHandle(process);
}

bool GameProcess::IsRunning(const std::filesystem::path& executable) {
    const auto snapshot = owned(CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0));
    if (!snapshot) return false;
    PROCESSENTRY32W entry{};
    entry.dwSize = sizeof(entry);
    for (auto found = Process32FirstW(snapshot.get(), &entry); found; found = Process32NextW(snapshot.get(), &entry)) {
        if (CompareStringOrdinal(entry.szExeFile, -1, executable.filename().c_str(), -1, TRUE) != CSTR_EQUAL) continue;
        const auto candidate = owned(OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, entry.th32ProcessID));
        std::wstring path(32768, L'\0');
        auto length = static_cast<DWORD>(path.size());
        if (!candidate || !QueryFullProcessImageNameW(candidate.get(), 0, path.data(), &length)) continue;
        path.resize(length);
        std::error_code error;
        if (std::filesystem::equivalent(path, executable, error)) return true;
    }
    return false;
}

void GameProcess::Start(const std::filesystem::path& executable, const std::map<std::string, std::string>& environment, const std::optional<std::filesystem::path>& log) {
    auto block = EnvironmentBlock(environment);
    auto command = HostExecutable::QuotedArgument(executable.wstring());
    STARTUPINFOW startup{};
    startup.cb = sizeof(startup);
    OwnedHandle output;
    OwnedHandle input;
    if (log) {
        SECURITY_ATTRIBUTES inheritable{sizeof(SECURITY_ATTRIBUTES), nullptr, TRUE};
        output = owned(CreateFileW(log->c_str(), GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_DELETE, &inheritable, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr));
        input = owned(CreateFileW(L"NUL", GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, &inheritable, OPEN_EXISTING, 0, nullptr));
        if (!output || !input) fail("the log file cannot be written");
        startup.dwFlags = STARTF_USESTDHANDLES;
        startup.hStdInput = input.get();
        startup.hStdOutput = output.get();
        startup.hStdError = output.get();
    }
    PROCESS_INFORMATION information{};
    const auto directory = HostExecutable::LaunchDirectory(executable.parent_path().wstring(), "launcher");
    const DWORD flags = CREATE_UNICODE_ENVIRONMENT | (log ? CREATE_NO_WINDOW : CREATE_NEW_CONSOLE);
    if (!CreateProcessW(executable.c_str(), command.data(), nullptr, nullptr, log.has_value(), flags, block.data(), directory.c_str(), &startup, &information)) fail("the game cannot be started");
    CloseHandle(information.hThread);
    if (process != nullptr) CloseHandle(process);
    process = information.hProcess;
}

std::optional<std::uint32_t> GameProcess::PollExit() {
    if (process == nullptr || WaitForSingleObject(process, 0) != WAIT_OBJECT_0) return std::nullopt;
    DWORD code = 0;
    GetExitCodeProcess(process, &code);
    CloseHandle(process);
    process = nullptr;
    return code;
}

}
