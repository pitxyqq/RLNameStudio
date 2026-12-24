#include "win_proxy_settings.h"
#include "app_util.h"
#include "proxy_server.h"

#include <windows.h>
#include <wininet.h>
#include <nlohmann/json.hpp>
#include <fstream>
#include <string>
#include <vector>
#include <array>
#include <cstring>
#include <system_error>
#include <stdexcept>

namespace {
using Json = nlohmann::json;
// The tests build this file against their own key and without the notification below: calling
// WinINET can copy values into the real settings even from a process that redirects HKCU.
#ifndef RLNS_INTERNET_SETTINGS_KEY
#define RLNS_INTERNET_SETTINGS_KEY L"Software\\Microsoft\\Windows\\CurrentVersion\\Internet Settings"
#endif
constexpr wchar_t kKeyPath[] = RLNS_INTERNET_SETTINGS_KEY;
constexpr std::array<const wchar_t*, 5> kValueNames = {
    L"ProxyEnable", L"ProxyServer", L"ProxyOverride", L"AutoConfigURL", L"AutoDetect"
};

// Windows mirrors the values above into these binary blobs and keeps old strings in them after
// the values are deleted, so they are saved and put back as well.
constexpr wchar_t kConnectionsPath[] = RLNS_INTERNET_SETTINGS_KEY L"\\Connections";
constexpr std::array<const wchar_t*, 2> kBlobNames = {L"DefaultConnectionSettings", L"SavedLegacySettings"};
constexpr std::size_t kBlobCounterOffset = 4; // DWORD that increases with every change

void notify_windows() {
#ifndef RLNS_NO_WININET_NOTIFY
    InternetSetOptionW(nullptr, INTERNET_OPTION_SETTINGS_CHANGED, nullptr, 0);
    InternetSetOptionW(nullptr, INTERNET_OPTION_REFRESH, nullptr, 0);
#endif
}

std::string to_utf8(const std::wstring& text) {
    if (text.empty()) return {};
    int n = WideCharToMultiByte(CP_UTF8, 0, text.data(), (int)text.size(), nullptr, 0, nullptr, nullptr);
    std::string out((size_t)n, '\0');
    if (n > 0) WideCharToMultiByte(CP_UTF8, 0, text.data(), (int)text.size(), out.data(), n, nullptr, nullptr);
    return out;
}
std::wstring to_wide(const std::string& text) {
    if (text.empty()) return {};
    int n = MultiByteToWideChar(CP_UTF8, 0, text.data(), (int)text.size(), nullptr, 0);
    std::wstring out((size_t)n, L'\0');
    if (n > 0) MultiByteToWideChar(CP_UTF8, 0, text.data(), (int)text.size(), out.data(), n);
    return out;
}

Json read_one_value(HKEY key, const wchar_t* name) {
    DWORD type = 0, bytes = 0;
    LONG rc = RegQueryValueExW(key, name, nullptr, &type, nullptr, &bytes);
    if (rc == ERROR_FILE_NOT_FOUND) return Json{{"exists", false}};
    if (rc != ERROR_SUCCESS) throw std::runtime_error("Could not read Windows proxy registry value (error " + std::to_string(rc) + ").");
    std::vector<BYTE> data(bytes);
    rc = RegQueryValueExW(key, name, nullptr, &type, data.empty() ? nullptr : data.data(), &bytes);
    if (rc != ERROR_SUCCESS) throw std::runtime_error("Could not read Windows proxy registry value (error " + std::to_string(rc) + ").");
    Json raw = Json::array();
    for (DWORD i = 0; i < bytes; ++i) raw.push_back(data[i]);
    return Json{{"exists", true}, {"type", type}, {"data", std::move(raw)}};
}

Json read_snapshot() {
    HKEY key = nullptr;
    LONG rc = RegOpenKeyExW(HKEY_CURRENT_USER, kKeyPath, 0, KEY_QUERY_VALUE, &key);
    if (rc != ERROR_SUCCESS) throw std::runtime_error("Could not open Internet Settings registry key (error " + std::to_string(rc) + ").");
    Json snapshot = Json::object();
    try {
        for (const auto* name : kValueNames) {
            snapshot[to_utf8(name)] = read_one_value(key, name);
        }
    } catch (...) { RegCloseKey(key); throw; }
    RegCloseKey(key);
    Json blobs = Json::object();
    if (RegOpenKeyExW(HKEY_CURRENT_USER, kConnectionsPath, 0, KEY_QUERY_VALUE, &key) == ERROR_SUCCESS) {
        try {
            for (const auto* name : kBlobNames) blobs[to_utf8(name)] = read_one_value(key, name);
        } catch (...) { RegCloseKey(key); throw; }
        RegCloseKey(key);
    }
    snapshot["Connections"] = std::move(blobs);
    return snapshot;
}

void save_snapshot_atomic(const Json& snapshot) {
    const auto path = app::recovery_path();
    const std::filesystem::path temp = path.wstring() + L".tmp";
    {
        std::ofstream out(temp, std::ios::binary | std::ios::trunc);
        if (!out) throw std::runtime_error("Could not create the proxy recovery snapshot.");
        out << Json{{"version", 1}, {"settings", snapshot}}.dump(2) << "\n";
        out.flush();
        if (!out) throw std::runtime_error("Could not write the proxy recovery snapshot.");
    }
    if (!MoveFileExW(temp.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        DeleteFileW(temp.c_str());
        throw std::runtime_error("Could not atomically save the proxy recovery snapshot (Windows error " + std::to_string(GetLastError()) + ").");
    }
}

void restore_connection_blobs(const Json& snapshot, std::vector<std::string>& failures) {
    const auto blobs = snapshot.find("Connections"); // Absent in snapshots from earlier versions.
    if (blobs == snapshot.end() || !blobs->is_object()) return;
    HKEY key = nullptr;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, kConnectionsPath, 0, KEY_SET_VALUE | KEY_QUERY_VALUE, &key) != ERROR_SUCCESS) return;
    for (const auto* name : kBlobNames) {
        const std::string key_name = to_utf8(name);
        try {
            const auto it = blobs->find(key_name);
            if (it == blobs->end() || !it->value("exists", false)) continue;
            std::vector<BYTE> data;
            for (const auto& byte : it->at("data")) data.push_back((BYTE)byte.get<unsigned int>());
            // Keep the change counter moving forward so that running programs notice the change.
            BYTE current[4096]{};
            DWORD bytes = sizeof(current), counter = 0;
            if (data.size() >= kBlobCounterOffset + sizeof(counter) &&
                RegQueryValueExW(key, name, nullptr, nullptr, current, &bytes) == ERROR_SUCCESS &&
                bytes >= kBlobCounterOffset + sizeof(counter)) {
                memcpy(&counter, current + kBlobCounterOffset, sizeof(counter));
                ++counter;
                memcpy(data.data() + kBlobCounterOffset, &counter, sizeof(counter));
            }
            const LONG rc = RegSetValueExW(key, name, 0, it->at("type").get<DWORD>(), data.data(), (DWORD)data.size());
            if (rc != ERROR_SUCCESS) failures.push_back(key_name + ": restore failed with error " + std::to_string(rc));
        } catch (const std::exception& e) { failures.push_back(key_name + ": " + e.what()); }
    }
    RegCloseKey(key);
}

// Restores the static proxy values, the AutoConfigURL value, or both.
std::vector<std::string> restore_snapshot(const Json& snapshot, bool static_values = true, bool auto_config = true) {
    std::vector<std::string> failures;
    HKEY key = nullptr;
    LONG rc = RegOpenKeyExW(HKEY_CURRENT_USER, kKeyPath, 0, KEY_SET_VALUE | KEY_QUERY_VALUE, &key);
    if (rc != ERROR_SUCCESS) return {"Could not open Internet Settings registry key (error " + std::to_string(rc) + ")."};
    for (const auto* name : kValueNames) {
        const std::string key_name = to_utf8(name);
        if (!(key_name == "AutoConfigURL" ? auto_config : static_values)) continue;
        try {
            auto it = snapshot.find(key_name);
            if (it == snapshot.end() || !it->is_object() || !it->value("exists", false)) {
                rc = RegDeleteValueW(key, name);
                if (rc != ERROR_SUCCESS && rc != ERROR_FILE_NOT_FOUND) failures.push_back(key_name + ": delete failed with error " + std::to_string(rc));
                continue;
            }
            DWORD type = it->at("type").get<DWORD>();
            std::vector<BYTE> data;
            for (const auto& byte : it->at("data")) data.push_back((BYTE)byte.get<unsigned int>());
            rc = RegSetValueExW(key, name, 0, type, data.empty() ? nullptr : data.data(), (DWORD)data.size());
            if (rc != ERROR_SUCCESS) failures.push_back(key_name + ": restore failed with error " + std::to_string(rc));
        } catch (const std::exception& e) { failures.push_back(key_name + ": " + e.what()); }
    }
    RegFlushKey(key);
    RegCloseKey(key);
    // Skipped when another program changed something meanwhile: the blobs then hold its values.
    if (static_values && auto_config) restore_connection_blobs(snapshot, failures);
    notify_windows();
    return failures;
}

// True while ProxyServer still points at this app's listener range.
bool proxy_server_is_ours() {
    wchar_t value[256]{};
    DWORD bytes = sizeof(value);
    if (RegGetValueW(HKEY_CURRENT_USER, kKeyPath, L"ProxyServer", RRF_RT_REG_SZ, nullptr, value, &bytes) != ERROR_SUCCESS) return false;
    for (unsigned short offset = 0; offset < kProxyPortAttempts; ++offset) {
        if (to_wide(std::string(kProxyHost) + ":" + std::to_string(kDefaultProxyPort + offset)) == value) return true;
    }
    return false;
}

std::wstring pac_url_prefix(int port) {
    return to_wide("http://" + std::string(kProxyHost) + ":" + std::to_string(port) + kPacPath);
}

// True while AutoConfigURL is this app's rule, or absent (earlier versions removed the value).
bool auto_config_is_ours() {
    wchar_t value[2048]{};
    DWORD bytes = sizeof(value);
    const LONG rc = RegGetValueW(HKEY_CURRENT_USER, kKeyPath, L"AutoConfigURL", RRF_RT_REG_SZ, nullptr, value, &bytes);
    if (rc == ERROR_FILE_NOT_FOUND) return true;
    if (rc != ERROR_SUCCESS) return false;
    for (int offset = 0; offset < kProxyPortAttempts; ++offset) {
        if (std::wstring(value).starts_with(pac_url_prefix(kDefaultProxyPort + offset))) return true;
    }
    return false;
}

bool write_reg(HKEY key, const wchar_t* name, DWORD type, const void* data, DWORD bytes, std::string& error) {
    LONG rc = RegSetValueExW(key, name, 0, type, static_cast<const BYTE*>(data), bytes);
    if (rc != ERROR_SUCCESS) { error = "Could not set Windows proxy value (error " + std::to_string(rc) + ")."; return false; }
    return true;
}
}

bool WindowsProxySettings::has_recovery_snapshot() const {
    return std::filesystem::exists(app::recovery_path());
}

std::string WindowsProxySettings::own_proxy() const {
    DWORD enabled = 0, bytes = sizeof(enabled);
    if (RegGetValueW(HKEY_CURRENT_USER, kKeyPath, L"ProxyEnable", RRF_RT_REG_DWORD, nullptr, &enabled, &bytes) != ERROR_SUCCESS || !enabled) return {};
    wchar_t value[512]{};
    bytes = sizeof(value);
    if (RegGetValueW(HKEY_CURRENT_USER, kKeyPath, L"ProxyServer", RRF_RT_REG_SZ, nullptr, value, &bytes) != ERROR_SUCCESS) return {};
    std::string proxy = to_utf8(value);
    if (proxy.starts_with("http://")) proxy.erase(0, 7);
    // Goes into the routing script, so accept nothing but a plain host:port.
    if (proxy.find(':') == std::string::npos || proxy_server_is_ours() ||
        proxy.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789.-:") != std::string::npos) return {};
    return proxy;
}

bool WindowsProxySettings::activate(unsigned short port, std::string& error) {
    if (has_recovery_snapshot()) {
        error = "A previous proxy recovery snapshot already exists. Restore it before activating the proxy again.";
        return false;
    }
    Json snapshot;
    try { snapshot = read_snapshot(); save_snapshot_atomic(snapshot); }
    catch (const std::exception& e) { error = e.what(); return false; }

    HKEY key = nullptr;
    LONG rc = RegOpenKeyExW(HKEY_CURRENT_USER, kKeyPath, 0, KEY_SET_VALUE | KEY_QUERY_VALUE, &key);
    if (rc != ERROR_SUCCESS) {
        DeleteFileW(app::recovery_path().c_str());
        error = "Could not open Windows Internet Settings (error " + std::to_string(rc) + ").";
        return false;
    }
    DWORD enable = 1;
    const std::wstring proxy = to_wide(std::string(kProxyHost) + ":" + std::to_string(port));
    // Loopback, link-local and private LAN traffic never needs the relay; keeping it direct
    // means local tools and LAN devices are untouched while the proxy is active.
    std::wstring override = L"localhost;127.*;10.*;192.168.*;169.254.*";
    for (int octet = 16; octet <= 31; ++octet) override += L";172." + std::to_wstring(octet) + L".*";
    override += L";<local>";
    const auto wide_bytes = [](const std::wstring& text) { return static_cast<DWORD>((text.size() + 1) * sizeof(wchar_t)); };
    DWORD autodetect = 0;
    // Two settings on purpose. Programs that support a routing rule (browsers and most apps)
    // prefer it over the static proxy, and the rule sends only Epic's name hosts here. The static
    // value is for programs that read nothing else, which may include Rocket League.
    // The query makes each URL new, so Windows does not reuse a cached rule.
    const std::wstring pac_url = pac_url_prefix(port) + L"?" + std::to_wstring(GetTickCount64());
    // The rule goes first so there is no moment with only the static proxy, and ProxyEnable last.
    bool ok = write_reg(key, L"AutoConfigURL", REG_SZ, pac_url.c_str(), wide_bytes(pac_url), error) &&
              write_reg(key, L"ProxyServer", REG_SZ, proxy.c_str(), wide_bytes(proxy), error) &&
              write_reg(key, L"ProxyOverride", REG_SZ, override.c_str(), wide_bytes(override), error) &&
              write_reg(key, L"AutoDetect", REG_DWORD, &autodetect, sizeof(autodetect), error) &&
              write_reg(key, L"ProxyEnable", REG_DWORD, &enable, sizeof(enable), error);
    RegFlushKey(key);
    RegCloseKey(key);
    if (!ok) {
        auto failures = restore_snapshot(snapshot);
        if (failures.empty()) DeleteFileW(app::recovery_path().c_str());
        else error += " Recovery also reported: " + failures.front();
        return false;
    }
    notify_windows();
    app::log_line("WARN", "Windows per-user proxy settings updated to " + std::string(kProxyHost) + ":" + std::to_string(port) + "; recovery snapshot saved.");
    error.clear();
    return true;
}

bool WindowsProxySettings::restore(std::string& error) {
    const auto path = app::recovery_path();
    if (!std::filesystem::exists(path)) { error.clear(); return true; }
    Json root;
    try {
        std::ifstream in(path, std::ios::binary);
        in >> root;
        if (root.value("version", 0) != 1 || !root.contains("settings") || !root["settings"].is_object()) throw std::runtime_error("Unsupported proxy recovery snapshot format.");
    } catch (const std::exception& e) { error = "Could not read recovery snapshot: " + std::string(e.what()); return false; }
    // If the user or another program (a VPN, for example) changed the proxy meanwhile, their newer
    // choice wins and the old snapshot is dropped.
    const bool server_ours = proxy_server_is_ours();
    const bool rule_ours = auto_config_is_ours();
    const bool ours = server_ours && rule_ours;
    if (!ours) app::log_line("WARN", "Windows proxy settings were changed by something else; its values were left as they are.");
    const auto failures = restore_snapshot(root["settings"], server_ours, rule_ours);
    if (!failures.empty()) {
        error = "Some Windows proxy settings could not be restored: " + failures.front();
        return false;
    }
    if (!DeleteFileW(path.c_str())) {
        error = "Proxy settings were restored, but the recovery snapshot could not be deleted (error " + std::to_string(GetLastError()) + ").";
        return false;
    }
    if (ours) app::log_line("INFO", "Restored original per-user Windows proxy settings.");
    error.clear();
    return true;
}

bool WindowsProxySettings::recover_stale_snapshot(std::string& error) {
    if (!has_recovery_snapshot()) { error.clear(); return false; }
    if (!restore(error)) return false;
    return true;
}
