#include "proxy_guard.h"
#include "app_util.h"
#include "win_proxy_settings.h"

#include <windows.h>
#include <shellapi.h>
#include <cwchar>
#include <vector>

namespace {
constexpr wchar_t kArgument[] = L"--put-back-windows-proxy-after";
}

namespace proxy_guard {
bool start(std::string& error) {
    std::wstring self(32768, L'\0');
    const DWORD length = GetModuleFileNameW(nullptr, self.data(), static_cast<DWORD>(self.size()));
    if (length == 0 || length >= self.size()) { error = "the program path is unknown"; return false; }
    self.resize(length);
    const std::wstring command = L"\"" + self + L"\" " + kArgument + L" " + std::to_wstring(GetCurrentProcessId());
    std::vector<wchar_t> buffer(command.begin(), command.end());
    buffer.push_back(L'\0');
    STARTUPINFOW startup{};
    startup.cb = sizeof(startup);
    PROCESS_INFORMATION process{};
    if (!CreateProcessW(self.c_str(), buffer.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr, nullptr, &startup, &process)) {
        error = "Windows error " + std::to_string(GetLastError());
        return false;
    }
    CloseHandle(process.hThread);
    CloseHandle(process.hProcess);
    return true;
}

bool run_if_requested(const wchar_t* command_line) {
    int count = 0;
    LPWSTR* arguments = CommandLineToArgvW(command_line, &count);
    if (!arguments) return false;
    const bool requested = count == 3 && wcscmp(arguments[1], kArgument) == 0;
    const DWORD app_id = requested ? wcstoul(arguments[2], nullptr, 10) : 0;
    LocalFree(arguments);
    if (!requested) return false;

    WindowsProxySettings settings;
    HANDLE app_process = app_id ? OpenProcess(SYNCHRONIZE, FALSE, app_id) : nullptr;
    // The snapshot disappears as soon as the app has put the setting back itself.
    while (settings.has_recovery_snapshot()) {
        if (app_process && WaitForSingleObject(app_process, 500) == WAIT_TIMEOUT) continue;
        std::string error;
        if (settings.restore(error)) app::log_line("WARN", "The app ended while the Windows proxy was in use; the previous settings were put back.");
        else app::log_line("ERROR", "The app ended while the Windows proxy was in use, and the settings could not be put back: " + error);
        break;
    }
    if (app_process) CloseHandle(app_process);
    return true;
}
}
