#include "net_blip.h"
#include "app_util.h"

#include <shellapi.h>
#include <cwchar>
#include <string>

namespace net_blip {
namespace {

constexpr wchar_t kUnblockArg[] = L"--rl-net-unblock";

enum ExitCode : DWORD {
    kOk = 0,
    kUnblockFailed = 5,
};

// Elevated code must never resolve netsh through PATH or the current directory.
std::wstring netsh_path() {
    wchar_t system_dir[MAX_PATH]{};
    const UINT length = GetSystemDirectoryW(system_dir, MAX_PATH);
    if (length == 0 || length >= MAX_PATH) return {};
    return std::wstring(system_dir, length) + L"\\netsh.exe";
}

// Runs netsh hidden and returns its exit code, or -1 if it could not start.
int run_netsh(const std::wstring& arguments) {
    const std::wstring exe = netsh_path();
    if (exe.empty()) return -1;
    std::wstring command_line = L"\"" + exe + L"\" " + arguments;
    STARTUPINFOW startup{};
    startup.cb = sizeof(startup);
    PROCESS_INFORMATION info{};
    if (!CreateProcessW(exe.c_str(), command_line.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW,
                        nullptr, nullptr, &startup, &info)) {
        return -1;
    }
    CloseHandle(info.hThread);
    WaitForSingleObject(info.hProcess, 15000);
    DWORD code = static_cast<DWORD>(-1);
    GetExitCodeProcess(info.hProcess, &code);
    CloseHandle(info.hProcess);
    return static_cast<int>(code);
}

bool remove_rules() {
    // netsh deletes every rule with this name (both directions); 1 means none existed.
    const int code = run_netsh(L"advfirewall firewall delete rule name=\"" + std::wstring(kRuleName) + L"\"");
    return code == 0 || code == 1;
}

bool launch_elevated(const std::wstring& parameters, HWND owner, HANDLE& process, std::string& error) {
    std::wstring self(32768, L'\0');
    const DWORD length = GetModuleFileNameW(nullptr, self.data(), static_cast<DWORD>(self.size()));
    if (length == 0 || length >= self.size()) { error = "Could not locate this app's executable."; return false; }
    self.resize(length);
    SHELLEXECUTEINFOW info{};
    info.cbSize = sizeof(info);
    info.fMask = SEE_MASK_NOCLOSEPROCESS | SEE_MASK_NOASYNC;
    info.hwnd = owner;
    info.lpVerb = L"runas";
    info.lpFile = self.c_str();
    info.lpParameters = parameters.c_str();
    info.nShow = SW_HIDE;
    if (!ShellExecuteExW(&info) || !info.hProcess) {
        const DWORD code = GetLastError();
        error = code == ERROR_CANCELLED
            ? "The administrator prompt was declined, so nothing was changed."
            : "Could not start the administrator helper (Windows error " + std::to_string(code) + ").";
        return false;
    }
    process = info.hProcess;
    return true;
}

} // namespace

bool run_helper_if_requested(const wchar_t* command_line, int& exit_code) {
    int argc = 0;
    LPWSTR* argv = CommandLineToArgvW(command_line, &argc);
    if (!argv) return false;
    struct Free { LPWSTR* p; ~Free() { LocalFree(p); } } free_args{argv};
    for (int i = 0; i < argc; ++i) {
        if (_wcsicmp(argv[i], kUnblockArg) == 0) {
            exit_code = remove_rules() ? kOk : kUnblockFailed;
            return true;
        }
    }
    return false;
}

bool leftover_rule_exists() {
    return run_netsh(L"advfirewall firewall show rule name=\"" + std::wstring(kRuleName) + L"\"") == 0;
}

bool remove_leftover(HWND owner, std::string& error) {
    HANDLE process = nullptr;
    if (!launch_elevated(kUnblockArg, owner, process, error)) return false;
    WaitForSingleObject(process, 20000);
    DWORD code = static_cast<DWORD>(-1);
    GetExitCodeProcess(process, &code);
    CloseHandle(process);
    if (code != kOk) { error = app::wide_to_utf8(describe_exit_code(code)); return false; }
    return true;
}

std::wstring describe_exit_code(DWORD code) {
    switch (code) {
    case kOk: return L"The leftover Rocket League firewall block was removed.";
    case kUnblockFailed: return L"The temporary firewall block could not be removed. The app will offer to remove it on next start.";
    default: return L"The network cut helper ended unexpectedly (code " + std::to_wstring(code) + L").";
    }
}

}
