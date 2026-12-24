#include "store_launcher.h"
#include "app_util.h"

#include <winsock2.h>
#include <ws2tcpip.h>
#include <iphlpapi.h>
#include <shellapi.h>
#include <tlhelp32.h>
#include <algorithm>
#include <vector>

namespace {
std::vector<DWORD> process_ids(const std::wstring& name) {
    std::vector<DWORD> ids;
    HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snapshot == INVALID_HANDLE_VALUE) return ids;
    PROCESSENTRY32W entry{};
    entry.dwSize = sizeof(entry);
    if (Process32FirstW(snapshot, &entry)) {
        do {
            if (_wcsicmp(entry.szExeFile, name.c_str()) == 0) ids.push_back(entry.th32ProcessID);
        } while (Process32NextW(snapshot, &entry));
    }
    CloseHandle(snapshot);
    return ids;
}

std::vector<unsigned char> tcp_table(ULONG family) {
    std::vector<unsigned char> table;
    ULONG size = 0;
    DWORD result = ERROR_INSUFFICIENT_BUFFER;
    for (int attempt = 0; attempt < 4 && result == ERROR_INSUFFICIENT_BUFFER; ++attempt) {
        table.resize(size);
        result = GetExtendedTcpTable(table.empty() ? nullptr : table.data(), &size, FALSE, family, TCP_TABLE_OWNER_PID_CONNECTIONS, 0);
    }
    if (result != NO_ERROR) table.clear();
    return table;
}

bool is_online(const std::vector<DWORD>& ids, bool allow_loopback) {
    const auto ours = [&](DWORD id) { return std::find(ids.begin(), ids.end(), id) != ids.end(); };
    if (const auto table = tcp_table(AF_INET); !table.empty()) {
        const auto* rows = reinterpret_cast<const MIB_TCPTABLE_OWNER_PID*>(table.data());
        for (DWORD i = 0; i < rows->dwNumEntries; ++i) {
            const auto& row = rows->table[i];
            const bool loopback = (ntohl(row.dwRemoteAddr) >> 24) == 127;
            if (row.dwState == MIB_TCP_STATE_ESTAB && ours(row.dwOwningPid) && (allow_loopback || !loopback)) return true;
        }
    }
    if (const auto table = tcp_table(AF_INET6); !table.empty()) {
        const auto* rows = reinterpret_cast<const MIB_TCP6TABLE_OWNER_PID*>(table.data());
        for (DWORD i = 0; i < rows->dwNumEntries; ++i) {
            const auto& row = rows->table[i];
            const bool loopback = IN6_IS_ADDR_LOOPBACK(reinterpret_cast<const IN6_ADDR*>(row.ucRemoteAddr)) != 0;
            if (row.dwState == MIB_TCP_STATE_ESTAB && ours(row.dwOwningPid) && (allow_loopback || !loopback)) return true;
        }
    }
    return false;
}

std::wstring registry_text(HKEY root, const wchar_t* key, const wchar_t* name) {
    DWORD bytes = 0;
    if (RegGetValueW(root, key, name, RRF_RT_REG_SZ, nullptr, nullptr, &bytes) != ERROR_SUCCESS || bytes < sizeof(wchar_t)) return {};
    std::wstring value(bytes / sizeof(wchar_t), L'\0');
    if (RegGetValueW(root, key, name, RRF_RT_REG_SZ, nullptr, value.data(), &bytes) != ERROR_SUCCESS) return {};
    value.resize(wcslen(value.c_str()));
    return value;
}
}

namespace store_launcher {
Launcher for_uri(const std::wstring& uri) {
    Launcher launcher;
    launcher.arguments = L"-silent"; // What both launchers use when they start with Windows.
    if (uri.starts_with(L"steam:")) {
        launcher.process_name = L"steam.exe";
        launcher.executable = registry_text(HKEY_CURRENT_USER, L"Software\\Valve\\Steam", L"SteamExe");
        std::replace(launcher.executable.begin(), launcher.executable.end(), L'/', L'\\');
        return launcher;
    }
    launcher.process_name = L"EpicGamesLauncher.exe";
    const std::wstring command = registry_text(HKEY_CLASSES_ROOT, L"com.epicgames.launcher\\shell\\open\\command", nullptr);
    int count = 0;
    if (LPWSTR* parts = command.empty() ? nullptr : CommandLineToArgvW(command.c_str(), &count)) {
        if (count > 0) launcher.executable = parts[0];
        LocalFree(parts);
    }
    return launcher;
}

bool is_running(const Launcher& launcher) { return !process_ids(launcher.process_name).empty(); }

bool open_and_wait(const Launcher& launcher, const WaitOptions& options, std::string& error) {
    if (launcher.executable.empty()) {
        error = "The game launcher could not be found. Open it yourself, then try again.";
        return false;
    }
    const auto opened = reinterpret_cast<INT_PTR>(ShellExecuteW(nullptr, L"open", launcher.executable.c_str(),
        launcher.arguments.c_str(), nullptr, SW_SHOWMINNOACTIVE));
    if (opened <= 32) {
        error = "The game launcher could not be opened (error " + std::to_string(opened) + "). Open it yourself, then try again.";
        return false;
    }
    const ULONGLONG started = GetTickCount64();
    std::vector<DWORD> online_ids;
    ULONGLONG online_since = 0;
    while (GetTickCount64() - started < options.timeout_ms) {
        Sleep(250);
        auto ids = process_ids(launcher.process_name);
        std::sort(ids.begin(), ids.end());
        if (ids.empty() || !is_online(ids, options.allow_loopback)) { online_since = 0; continue; }
        // A launcher that updates itself restarts, so the count begins again with the new process.
        if (online_since == 0 || ids != online_ids) { online_since = GetTickCount64(); online_ids = std::move(ids); continue; }
        if (GetTickCount64() - online_since >= options.settle_ms) {
            app::log_line("INFO", "Opened the game launcher before using the Windows proxy; it was ready after " +
                                  std::to_string((GetTickCount64() - started + 500) / 1000) + " s.");
            return true;
        }
    }
    if (is_running(launcher)) {
        // Open this long, it has read its settings even if no steady connection was seen.
        app::log_line("WARN", "The game launcher is open, but no steady internet connection was seen; starting the game anyway.");
        return true;
    }
    error = "The game launcher closed before it was ready. Open it yourself, then try again.";
    return false;
}
}
