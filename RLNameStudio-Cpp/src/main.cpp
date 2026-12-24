#include "app_util.h"
#include "cert_manager.h"
#include "game_controllers.h"
#include "game_deadzones.h"
#include "proxy_guard.h"
#include "proxy_server.h"
#include "resource.h"
#include "store_launcher.h"
#include "win_proxy_settings.h"
#include "net_blip.h"
#include "update_checker.h"

#include <windows.h>
#include <Xinput.h>
#include <map>
#include <hidusage.h>
#include <hidsdi.h>
#include <unknwn.h>
#include <shellapi.h>
#include <commdlg.h>
#include <wintrust.h>
#include <softpub.h>
#include <tlhelp32.h>
#include <openssl/ssl.h>
#include <WebView2.h>
#include <nlohmann/json.hpp>
#include <wrl.h>
#include <algorithm>
#include <atomic>
#include <cwctype>
#include <memory>
#include <mutex>
#include <regex>
#include <string>
#include <thread>
#include <utility>
#include <vector>
#include <cstdlib>
#include <fstream>
#include <filesystem>

#ifndef RLNAME_STUDIO_VERSION
#define RLNAME_STUDIO_VERSION "0.0.0"
#endif

namespace {
constexpr wchar_t kClassName[] = L"RLNameStudioCppWindow";
constexpr DWORD kRuntimeInstallTimeout = 10 * 60 * 1000;
constexpr int kOverlayHotkeyId = 1;
using Microsoft::WRL::Callback;
using Microsoft::WRL::ComPtr;

HINSTANCE g_instance = nullptr;
HWND g_window = nullptr;
HANDLE g_single_instance = nullptr;
std::unique_ptr<CertificateManager> g_certs;
std::unique_ptr<ProxyServer> g_proxy;
WindowsProxySettings g_settings;
ComPtr<ICoreWebView2Environment> g_webview_environment;
ComPtr<ICoreWebView2Controller> g_webview_controller;
ComPtr<ICoreWebView2> g_webview;
EventRegistrationToken g_web_message_token{};
std::string g_display_name;
std::string g_selected_profile;
app::NameTagSettings g_name_tag;
bool g_stop_after_name = false; // Optional: stop the proxy once the name has been applied.
std::uint64_t g_stop_after_count = 0;
ULONGLONG g_stop_after_quiet_since = 0;
app::ControllerDeadzoneSettings g_controller_deadzones;
std::vector<std::string> g_profiles;
std::wstring g_status_text = L"Ready.";
bool g_status_error = false;
std::wstring g_network_test_status = L"Not run yet.";
bool g_network_test_error = false;
app::OverlayHotkeySettings g_overlay_hotkey;
bool g_overlay_enabled = false;
bool g_overlay_hotkey_capture = false;
std::atomic<bool> g_restart_in_progress{false};
std::atomic<bool> g_restart_restores_proxy{true};
std::thread g_restart_thread;
std::thread g_controller_thread;
bool g_controller_busy = false;
bool g_controller_tab_open = false;
constexpr UINT kRestartCompleteMessage = WM_APP + 1;
constexpr UINT kUpdateCheckCompleteMessage = WM_APP + 2;
constexpr UINT kTrayMessage = WM_APP + 3;
constexpr UINT kShowWindowMessage = WM_APP + 4; // Posted by a second copy of the app.
constexpr UINT kControllerActionMessage = WM_APP + 5; // A connect or disconnect has finished.
constexpr UINT kTrayIconId = 1;
constexpr UINT kTrayOpenCommand = 1;
constexpr UINT kTrayQuitCommand = 2;
UINT g_taskbar_created_message = 0;
bool g_tray_icon_added = false;
bool g_quit_requested = false;
update::ReleaseInfo g_update_info;
update::ReleaseInfo g_update_pending;
std::mutex g_update_mutex;
std::atomic<bool> g_update_check_running{false};
std::atomic<bool> g_update_check_announce{false};
std::atomic<bool> g_update_startup_check_started{false};
// Runs only while the Windows proxy is borrowed for a game start: checks every second and hands
// the setting back as soon as the game has asked for the name, or when the time limit passes.
constexpr UINT_PTR kRestartWatchTimer = 4;
constexpr int kRestartWatchLimitSeconds = 180;
// While the proxy runs: notices when Rocket League has closed, then stops the proxy.
constexpr UINT_PTR kGameWatchTimer = 5;
constexpr UINT kGameWatchIntervalMs = 2000;
constexpr UINT_PTR kControllerListTimer = 7;
constexpr UINT_PTR kUpdateRetryTimer = 8;
constexpr UINT kUpdateRetryMs = 30000;
int g_update_retries_left = 3; // The check at start can fail when the internet connection is not up yet.
constexpr UINT_PTR kStopAfterNameTimer = 6;
// The game asks for the name two or three times while it logs in, so wait until that is over.
constexpr ULONGLONG kStopAfterNameQuietMs = 10000;
constexpr int kGameGoneTicks = 5; // About 10 s, longer than the hand-over from the launcher to the game.
bool g_game_seen = false;
int g_game_gone_ticks = 0;
bool g_game_start_pending = false; // A start was requested and the name has not arrived yet.
std::uint64_t g_restart_watch_base = 0;
ULONGLONG g_restart_watch_started = 0;
// Captured after the old game has exited, so its last requests cannot end the borrow early.
std::atomic<std::uint64_t> g_restart_served_base{0};
ULONGLONG g_restart_clicked_at = 0;
bool g_stop_proxy_if_start_fails = false; // Play turned the proxy on for this start.
constexpr DWORD kGracefulCloseTimeoutMs = 20000;
bool detect_game_process(bool& running, std::string& error);
DWORD find_game_pid();
bool detect_game_state(bool& running, bool& starting, std::string& error);

std::string proxy_display_name() {
    if (!g_name_tag.enabled || g_name_tag.value.empty()) return g_display_name;

    const std::string prefix = "[" + g_name_tag.value + "] ";
    const size_t available_name_characters = 32 - app::utf8_codepoint_count(prefix);
    size_t name_bytes = 0;
    size_t name_characters = 0;
    while (name_bytes < g_display_name.size() && name_characters < available_name_characters) {
        const unsigned char first_byte = static_cast<unsigned char>(g_display_name[name_bytes]);
        const size_t character_bytes = first_byte < 0x80 ? 1
            : (first_byte & 0xE0) == 0xC0 ? 2
            : (first_byte & 0xF0) == 0xE0 ? 3
            : 4;
        name_bytes += character_bytes;
        ++name_characters;
    }
    return prefix + g_display_name.substr(0, name_bytes);
}

std::wstring overlay_hotkey_label(std::uint32_t virtual_key) {
    const UINT scan_code = MapVirtualKeyW(virtual_key, MAPVK_VK_TO_VSC);
    LONG key_data = static_cast<LONG>(scan_code << 16);
    switch (virtual_key) {
    case VK_HOME:
    case VK_END:
    case VK_INSERT:
    case VK_DELETE:
    case VK_PRIOR:
    case VK_NEXT:
    case VK_LEFT:
    case VK_RIGHT:
    case VK_UP:
    case VK_DOWN:
    case VK_DIVIDE:
    case VK_NUMLOCK:
        key_data |= 1L << 24;
        break;
    default:
        break;
    }
    wchar_t name[64]{};
    const int length = GetKeyNameTextW(key_data, name, static_cast<int>(_countof(name)));
    return length > 0 ? std::wstring(name, static_cast<size_t>(length))
                      : L"VK " + std::to_wstring(virtual_key);
}

enum class RuntimeSetupResult {
    ready,
    cancelled,
    failed
};

bool webview_runtime_available(std::wstring& error) {
    LPWSTR version = nullptr;
    const HRESULT result = GetAvailableCoreWebView2BrowserVersionString(nullptr, &version);
    if (SUCCEEDED(result)) {
        const bool available = version && *version;
        CoTaskMemFree(version);
        error.clear();
        return available;
    }
    CoTaskMemFree(version);
    if (result == HRESULT_FROM_WIN32(ERROR_FILE_NOT_FOUND) ||
        result == HRESULT_FROM_WIN32(ERROR_PATH_NOT_FOUND)) {
        error.clear();
        return false;
    }
    error = L"Could not check for the Microsoft WebView2 Runtime (HRESULT " +
        std::to_wstring(static_cast<unsigned long>(result)) + L").";
    return false;
}

bool extract_runtime_installer(std::filesystem::path& installer_path, std::wstring& error) {
    HRSRC resource = FindResourceW(g_instance, MAKEINTRESOURCEW(IDR_WEBVIEW_INSTALLER), RT_RCDATA);
    if (!resource) {
        error = L"The embedded Microsoft WebView2 installer is missing.";
        return false;
    }
    HGLOBAL loaded_resource = LoadResource(g_instance, resource);
    const DWORD resource_size = SizeofResource(g_instance, resource);
    const void* resource_data = loaded_resource ? LockResource(loaded_resource) : nullptr;
    if (!resource_data || resource_size == 0) {
        error = L"The embedded Microsoft WebView2 installer could not be read.";
        return false;
    }

    installer_path = app::app_dir() / L"MicrosoftEdgeWebView2Setup.exe";
    auto temporary_path = installer_path;
    temporary_path += L".tmp";
    {
        std::ofstream output(temporary_path, std::ios::binary | std::ios::trunc);
        if (!output || !output.write(static_cast<const char*>(resource_data),
                                     static_cast<std::streamsize>(resource_size))) {
            std::error_code ignored;
            std::filesystem::remove(temporary_path, ignored);
            error = L"The embedded Microsoft WebView2 installer could not be extracted to your app data folder.";
            return false;
        }
    }
    if (!MoveFileExW(temporary_path.c_str(), installer_path.c_str(),
                     MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        const DWORD code = GetLastError();
        std::error_code ignored;
        std::filesystem::remove(temporary_path, ignored);
        error = L"The WebView2 installer could not be prepared (Windows error " +
            std::to_wstring(code) + L").";
        return false;
    }
    error.clear();
    return true;
}

bool verify_microsoft_signature(const std::filesystem::path& path, std::wstring& error) {
    WINTRUST_FILE_INFO file_info{};
    file_info.cbStruct = sizeof(file_info);
    file_info.pcwszFilePath = path.c_str();

    WINTRUST_DATA trust_data{};
    trust_data.cbStruct = sizeof(trust_data);
    trust_data.dwUIChoice = WTD_UI_NONE;
    trust_data.fdwRevocationChecks = WTD_REVOKE_NONE;
    trust_data.dwUnionChoice = WTD_CHOICE_FILE;
    trust_data.pFile = &file_info;
    trust_data.dwStateAction = WTD_STATEACTION_VERIFY;
    trust_data.dwProvFlags = WTD_REVOCATION_CHECK_NONE | WTD_CACHE_ONLY_URL_RETRIEVAL;

    GUID policy = WINTRUST_ACTION_GENERIC_VERIFY_V2;
    const LONG status = WinVerifyTrust(nullptr, &policy, &trust_data);
    trust_data.dwStateAction = WTD_STATEACTION_CLOSE;
    WinVerifyTrust(nullptr, &policy, &trust_data);
    if (status != ERROR_SUCCESS) {
        error = L"The embedded WebView2 installer failed Microsoft's signature check (Windows trust error " +
            std::to_wstring(static_cast<unsigned long>(status)) + L").";
        return false;
    }
    error.clear();
    return true;
}

RuntimeSetupResult ensure_webview_runtime(std::wstring& error) {
    if (webview_runtime_available(error)) return RuntimeSetupResult::ready;
    if (!error.empty()) {
        app::log_line("ERROR", app::wide_to_utf8(error));
        return RuntimeSetupResult::failed;
    }

    const int choice = MessageBoxW(nullptr,
        L"The Microsoft Edge WebView2 Runtime is not installed. This standalone app includes Microsoft's signed installer and can install the runtime for your Windows account now.\n\nInternet access may be required. Continue?",
        L"WebView2 Runtime required", MB_YESNO | MB_ICONINFORMATION | MB_DEFBUTTON1);
    if (choice != IDYES) {
        error.clear();
        app::log_line("INFO", "WebView2 runtime installation was declined.");
        return RuntimeSetupResult::cancelled;
    }

    std::filesystem::path installer_path;
    if (!extract_runtime_installer(installer_path, error) ||
        !verify_microsoft_signature(installer_path, error)) {
        app::log_line("ERROR", app::wide_to_utf8(error));
        return RuntimeSetupResult::failed;
    }

    MessageBoxW(nullptr,
        L"Installing the Microsoft WebView2 Runtime. This may take a few minutes. The app will continue automatically when setup finishes.",
        L"Installing WebView2 Runtime", MB_OK | MB_ICONINFORMATION);

    SHELLEXECUTEINFOW launch{};
    launch.cbSize = sizeof(launch);
    launch.fMask = SEE_MASK_NOCLOSEPROCESS;
    launch.lpVerb = L"open";
    launch.lpFile = installer_path.c_str();
    launch.lpParameters = L"/silent /install";
    launch.nShow = SW_HIDE;
    if (!ShellExecuteExW(&launch) || !launch.hProcess) {
        const DWORD code = GetLastError();
        error = L"The Microsoft WebView2 installer could not be started (Windows error " +
            std::to_wstring(code) + L").";
        app::log_line("ERROR", app::wide_to_utf8(error));
        return RuntimeSetupResult::failed;
    }

    const DWORD wait_result = WaitForSingleObject(launch.hProcess, kRuntimeInstallTimeout);
    DWORD installer_exit_code = 0;
    if (wait_result == WAIT_OBJECT_0) {
        if (!GetExitCodeProcess(launch.hProcess, &installer_exit_code)) {
            const DWORD code = GetLastError();
            CloseHandle(launch.hProcess);
            error = L"Could not read the WebView2 installer result (Windows error " +
                std::to_wstring(code) + L").";
            app::log_line("ERROR", app::wide_to_utf8(error));
            return RuntimeSetupResult::failed;
        }
    }
    const DWORD wait_error = wait_result == WAIT_FAILED ? GetLastError() : ERROR_SUCCESS;
    CloseHandle(launch.hProcess);

    if (wait_result != WAIT_OBJECT_0) {
        error = wait_result == WAIT_TIMEOUT
            ? L"WebView2 setup is still running. Wait for it to finish, then open RL Name Spoofer again."
            : L"Could not wait for the WebView2 installer to finish (Windows error " +
                std::to_wstring(wait_error) + L").";
        app::log_line("ERROR", app::wide_to_utf8(error));
        return RuntimeSetupResult::failed;
    }

    if (installer_exit_code != ERROR_SUCCESS) {
        error = L"The WebView2 installer failed (exit code " + std::to_wstring(installer_exit_code) +
            L"). Check your internet connection and try again.";
        app::log_line("ERROR", app::wide_to_utf8(error));
        return RuntimeSetupResult::failed;
    }

    if (!webview_runtime_available(error)) {
        if (error.empty()) error = L"WebView2 setup finished but the runtime is still unavailable. Restart Windows and try again.";
        app::log_line("ERROR", app::wide_to_utf8(error));
        return RuntimeSetupResult::failed;
    }

    DeleteFileW(installer_path.c_str());
    app::log_line("INFO", "Microsoft WebView2 Runtime installed successfully.");
    return RuntimeSetupResult::ready;
}

nlohmann::json name_requests_json(const ProxyDiagnostics& network) {
    nlohmann::json out = nlohmann::json::array();
    for (const auto& item : network.name_requests) {
        out.push_back({{"timestampMs", item.timestamp_ms}, {"host", item.host}, {"path", item.path},
                       {"name", item.name}, {"changed", item.changed}});
    }
    return out;
}

void publish_state() {
    if (!g_webview) return;
    ProxyDiagnostics network;
    if (g_proxy) network = g_proxy->diagnostics();
    bool game_running = false;
    bool game_starting = false;
    std::string game_status_error;
    const bool game_status_known = detect_game_state(game_running, game_starting, game_status_error);
    if (!game_status_known) {
        app::log_line("WARN", "Could not update Rocket League process status: " + game_status_error);
    }
    nlohmann::json activity = nlohmann::json::array();
    for (const auto& item : network.recent_activity) {
        activity.push_back({
            {"host", item.host},
            {"route", item.route},
            {"result", item.result},
            {"detail", item.detail},
            {"timestampMs", item.timestamp_ms},
            {"durationMs", item.duration_ms}
        });
    }
    nlohmann::json state{
        {"type", "state"},
        {"gameStatusKnown", game_status_known},
        {"gameRunning", game_running},
        {"gameStarting", game_starting},
        {"displayName", g_display_name},
        {"nameTag", g_name_tag.value},
        {"nameTagEnabled", g_name_tag.enabled},
        {"stopAfterName", g_stop_after_name},
        {"controllerDeadzones", {
            {"left", g_controller_deadzones.left},
            {"right", g_controller_deadzones.right},
            {"enabled", g_controller_deadzones.enabled}
        }},
        {"overlayEnabled", g_overlay_enabled},
        {"overlayHotkey", g_overlay_hotkey.virtual_key},
        {"overlayHotkeyLabel", app::wide_to_utf8(overlay_hotkey_label(g_overlay_hotkey.virtual_key))},
        {"proxyDisplayName", proxy_display_name()},
        {"lastServed", {
            {"name", network.last_served_name},
            {"host", network.last_served_host},
            {"timestampMs", network.last_served_ms}
        }},
        {"nameRequests", name_requests_json(network)},
        {"selectedProfile", g_selected_profile},
        {"profiles", g_profiles},
        {"active", g_proxy && g_proxy->is_running()},
        {"windowsProxyInUse", g_settings.has_recovery_snapshot()},
        {"busy", g_restart_in_progress.load()},
        {"restartRestoresProxy", g_restart_restores_proxy.load()},
        {"certificate", g_certs && g_certs->is_installed()},
        {"network", {
            {"running", g_proxy && g_proxy->is_running()},
            {"port", g_proxy ? g_proxy->port() : kDefaultProxyPort},
            {"totalConnections", network.total_connections},
            {"activeConnections", network.active_connections},
            {"rejectedConnections", network.rejected_connections},
            {"interceptedConnections", network.intercepted_connections},
            {"tunneledConnections", network.tunneled_connections},
            {"failedConnections", network.failed_connections},
            {"rewrittenResponses", network.rewritten_responses},
            {"lastHost", network.last_host},
            {"lastError", network.last_error},
            {"recentActivity", std::move(activity)},
            {"testStatus", app::wide_to_utf8(g_network_test_status)},
            {"testError", g_network_test_error}
        }},
        {"status", app::wide_to_utf8(g_status_text)},
        {"error", g_status_error},
        {"version", RLNAME_STUDIO_VERSION},
        {"update", {
            {"checking", g_update_check_running.load()},
            {"available", g_update_info.available},
            {"currentVersion", RLNAME_STUDIO_VERSION},
            {"latestVersion", g_update_info.latest_version},
            {"releaseUrl", g_update_info.release_url},
            {"releaseNotes", g_update_info.release_notes},
            {"assetName", g_update_info.asset_name},
            {"assetUrl", g_update_info.asset_url},
            {"assetSize", g_update_info.asset_size},
            {"publishedAt", g_update_info.published_at},
            {"error", g_update_info.error}
        }}
    };
    const std::wstring payload = app::utf8_to_wide(state.dump());
    const HRESULT result = g_webview->PostWebMessageAsJson(payload.c_str());
    if (FAILED(result)) app::log_line("ERROR", "Could not update the HTML UI (HRESULT " + std::to_string(result) + ").");
}

void publish_game_status() {
    if (!g_webview) return;
    bool game_running = false;
    bool game_starting = false;
    std::string error;
    const bool known = detect_game_state(game_running, game_starting, error);
    if (!known) {
        app::log_line("WARN", "Could not update Rocket League process status: " + error);
    }
    ProxyDiagnostics network;
    if (g_proxy) network = g_proxy->diagnostics();
    const nlohmann::json status{
        {"type", "game_status"},
        {"gameStatusKnown", known},
        {"gameRunning", game_running},
        {"gameStarting", game_starting},
        {"active", g_proxy && g_proxy->is_running()},
        {"proxyDisplayName", proxy_display_name()},
        {"lastServed", {
            {"name", network.last_served_name},
            {"host", network.last_served_host},
            {"timestampMs", network.last_served_ms}
        }},
        {"nameRequests", name_requests_json(network)}
    };
    const std::wstring payload = app::utf8_to_wide(status.dump());
    const HRESULT result = g_webview->PostWebMessageAsJson(payload.c_str());
    if (FAILED(result)) app::log_line("ERROR", "Could not update Rocket League status in the HTML UI (HRESULT " + std::to_string(result) + ").");
}

void publish_controller_status() {
    if (!g_webview) return;
    nlohmann::json controllers = nlohmann::json::array();
    const auto normalize_axis = [](SHORT value) {
        const double normalized = value < 0
            ? static_cast<double>(value) / 32768.0
            : static_cast<double>(value) / 32767.0;
        return std::clamp(normalized, -1.0, 1.0);
    };
    for (DWORD index = 0; index < XUSER_MAX_COUNT; ++index) {
        XINPUT_STATE input{};
        if (XInputGetState(index, &input) != ERROR_SUCCESS) continue;
        const auto& gamepad = input.Gamepad;
        controllers.push_back({
            {"id", "xinput:" + std::to_string(index)},
            {"label", "Xbox-compatible controller " + std::to_string(index + 1)},
            {"leftX", normalize_axis(gamepad.sThumbLX)},
            {"leftY", -normalize_axis(gamepad.sThumbLY)},
            {"rightX", normalize_axis(gamepad.sThumbRX)},
            {"rightY", -normalize_axis(gamepad.sThumbRY)},
            {"buttons", {
                {"A", (gamepad.wButtons & XINPUT_GAMEPAD_A) != 0},
                {"B", (gamepad.wButtons & XINPUT_GAMEPAD_B) != 0},
                {"X", (gamepad.wButtons & XINPUT_GAMEPAD_X) != 0},
                {"Y", (gamepad.wButtons & XINPUT_GAMEPAD_Y) != 0},
                {"LB", (gamepad.wButtons & XINPUT_GAMEPAD_LEFT_SHOULDER) != 0},
                {"RB", (gamepad.wButtons & XINPUT_GAMEPAD_RIGHT_SHOULDER) != 0},
                {"LT", gamepad.bLeftTrigger >= XINPUT_GAMEPAD_TRIGGER_THRESHOLD},
                {"RT", gamepad.bRightTrigger >= XINPUT_GAMEPAD_TRIGGER_THRESHOLD},
                {"Back", (gamepad.wButtons & XINPUT_GAMEPAD_BACK) != 0},
                {"Start", (gamepad.wButtons & XINPUT_GAMEPAD_START) != 0},
                {"LS", (gamepad.wButtons & XINPUT_GAMEPAD_LEFT_THUMB) != 0},
                {"RS", (gamepad.wButtons & XINPUT_GAMEPAD_RIGHT_THUMB) != 0},
                {"DPadUp", (gamepad.wButtons & XINPUT_GAMEPAD_DPAD_UP) != 0},
                {"DPadDown", (gamepad.wButtons & XINPUT_GAMEPAD_DPAD_DOWN) != 0},
                {"DPadLeft", (gamepad.wButtons & XINPUT_GAMEPAD_DPAD_LEFT) != 0},
                {"DPadRight", (gamepad.wButtons & XINPUT_GAMEPAD_DPAD_RIGHT) != 0}
            }},
            {"leftTrigger", static_cast<double>(gamepad.bLeftTrigger) / 255.0},
            {"rightTrigger", static_cast<double>(gamepad.bRightTrigger) / 255.0}
        });
    }
    nlohmann::json devices = nlohmann::json::array();
    for (const auto& item : game_controllers::list()) {
        devices.push_back({
            {"id", app::wide_to_utf8(item.id)},
            {"inputId", app::wide_to_utf8(item.input_id)},
            {"name", item.name},
            {"bluetooth", !item.address.empty()},
            {"tag", item.address.empty() ? "" : app::wide_to_utf8(item.address.substr(8))},
            {"state", item.state == game_controllers::State::connected ? "connected" : item.state == game_controllers::State::off ? "off" : "disabled"}
        });
    }
    const nlohmann::json status{
        {"type", "controller_status"},
        {"controllers", std::move(controllers)},
        {"devices", std::move(devices)},
        {"busy", g_controller_busy}
    };
    const std::wstring payload = app::utf8_to_wide(status.dump());
    const HRESULT result = g_webview->PostWebMessageAsJson(payload.c_str());
    if (FAILED(result)) app::log_line("ERROR", "Could not update controller status in the HTML UI (HRESULT " + std::to_string(result) + ").");
}

// While the Controller tab is open, a button press lights up that controller in the list. That is
// how two controllers with the same name are told apart. Nothing is read when the tab is closed.
struct PressedButtons {
    std::string input_id;
    std::vector<BYTE> layout;
    bool down = false;
};
std::map<HANDLE, PressedButtons> g_raw_controllers;

void watch_controller_buttons(bool enable) {
    if (enable == g_controller_tab_open) return;
    RAWINPUTDEVICE devices[2]{};
    for (int i = 0; i < 2; ++i) {
        devices[i].usUsagePage = HID_USAGE_PAGE_GENERIC;
        devices[i].usUsage = i == 0 ? HID_USAGE_GENERIC_GAMEPAD : HID_USAGE_GENERIC_JOYSTICK;
        devices[i].dwFlags = enable ? RIDEV_INPUTSINK : RIDEV_REMOVE;
        devices[i].hwndTarget = enable ? g_window : nullptr;
    }
    if (!RegisterRawInputDevices(devices, 2, sizeof(devices[0]))) app::log_line("WARN", "Controller button presses cannot be shown in the list.");
    g_controller_tab_open = enable;
    g_raw_controllers.clear();
}

void note_controller_input(HRAWINPUT handle) {
    if (!g_controller_tab_open || !g_webview || !IsWindowVisible(g_window)) return;
    alignas(8) BYTE buffer[2048];
    UINT size = sizeof(buffer);
    const UINT copied = GetRawInputData(handle, RID_INPUT, buffer, &size, sizeof(RAWINPUTHEADER));
    if (copied == static_cast<UINT>(-1) || copied == 0) return;
    auto& input = *reinterpret_cast<RAWINPUT*>(buffer);
    if (input.header.dwType != RIM_TYPEHID || input.data.hid.dwCount == 0) return;
    auto& device = g_raw_controllers[input.header.hDevice];
    if (device.input_id.empty()) {
        wchar_t path[512]{};
        UINT length = 512;
        if (GetRawInputDeviceInfoW(input.header.hDevice, RIDI_DEVICENAME, path, &length) == static_cast<UINT>(-1)) return;
        device.input_id = app::wide_to_utf8(game_controllers::device_id_from_path(path));
        if (device.input_id.empty()) device.input_id = "unknown";
        UINT bytes = 0;
        GetRawInputDeviceInfoW(input.header.hDevice, RIDI_PREPARSEDDATA, nullptr, &bytes);
        device.layout.resize(bytes);
        if (bytes == 0 || GetRawInputDeviceInfoW(input.header.hDevice, RIDI_PREPARSEDDATA, device.layout.data(), &bytes) == static_cast<UINT>(-1)) device.layout.clear();
    }
    if (device.layout.empty()) return;
    USAGE pressed[64]{};
    ULONG count = 64;
    if (HidP_GetUsages(HidP_Input, HID_USAGE_PAGE_BUTTON, 0, pressed, &count, reinterpret_cast<PHIDP_PREPARSED_DATA>(device.layout.data()),
            reinterpret_cast<PCHAR>(input.data.hid.bRawData), input.data.hid.dwSizeHid) != HIDP_STATUS_SUCCESS) return;
    const bool down = count > 0;
    if (down && !device.down) {
        const nlohmann::json message{{"type", "controller_pressed"}, {"inputId", device.input_id}};
        g_webview->PostWebMessageAsJson(app::utf8_to_wide(message.dump()).c_str());
    }
    device.down = down;
}

// A game update can reset its input settings, so they are checked before each start.
// A stick at 0 is left alone here; moving its slider to 0 is what removes the setting.
void prepare_game_deadzones() {
    const auto settings = app::load_controller_deadzones();
    const auto change = game_deadzones::change_for(settings.left, settings.right, settings.enabled, std::nullopt);
    std::string error;
    if (!game_deadzones::apply(game_deadzones::input_file(), app::app_dir() / L"TAInput-original.ini", change, error)) {
        app::log_line("WARN", "The stick deadzones could not be set for Rocket League: " + error);
    }
}

void set_status(const std::wstring& message, bool is_error = false) {
    g_status_text = message;
    g_status_error = is_error;
    publish_state();
}

// Shared icons: Windows keeps one copy per size and frees it with the process.
HICON app_icon(int width_metric, int height_metric) {
    // The app itself is not DPI-aware, so ask for the size the taskbar really uses. Otherwise
    // Windows stretches the 100% icon on scaled displays.
    const auto previous = SetThreadDpiAwarenessContext(DPI_AWARENESS_CONTEXT_SYSTEM_AWARE);
    const UINT dpi = GetDpiForSystem();
    const int width = GetSystemMetricsForDpi(width_metric, dpi);
    const int height = GetSystemMetricsForDpi(height_metric, dpi);
    if (previous) SetThreadDpiAwarenessContext(previous);
    const auto icon = static_cast<HICON>(LoadImageW(GetModuleHandleW(nullptr), MAKEINTRESOURCEW(IDI_APP), IMAGE_ICON, width, height, LR_SHARED));
    return icon ? icon : LoadIconW(nullptr, IDI_APPLICATION);
}
HICON large_app_icon() { return app_icon(SM_CXICON, SM_CYICON); }
HICON small_app_icon() { return app_icon(SM_CXSMICON, SM_CYSMICON); }

bool add_tray_icon() {
    NOTIFYICONDATAW icon{};
    icon.cbSize = sizeof(icon);
    icon.hWnd = g_window;
    icon.uID = kTrayIconId;
    icon.uFlags = NIF_MESSAGE | NIF_ICON | NIF_TIP | NIF_SHOWTIP;
    icon.uCallbackMessage = kTrayMessage;
    icon.hIcon = small_app_icon();
    wcscpy_s(icon.szTip, L"RL Name Spoofer");
    g_tray_icon_added = Shell_NotifyIconW(NIM_ADD, &icon) == TRUE;
    if (g_tray_icon_added) {
        icon.uVersion = NOTIFYICON_VERSION_4;
        Shell_NotifyIconW(NIM_SETVERSION, &icon);
    }
    return g_tray_icon_added;
}

void remove_tray_icon() {
    if (!g_tray_icon_added) return;
    NOTIFYICONDATAW icon{};
    icon.cbSize = sizeof(icon);
    icon.hWnd = g_window;
    icon.uID = kTrayIconId;
    Shell_NotifyIconW(NIM_DELETE, &icon);
    g_tray_icon_added = false;
}

void notify_from_tray(const std::wstring& text) {
    if (!g_tray_icon_added) return;
    NOTIFYICONDATAW icon{};
    icon.cbSize = sizeof(icon);
    icon.hWnd = g_window;
    icon.uID = kTrayIconId;
    icon.uFlags = NIF_INFO | NIF_SHOWTIP;
    icon.dwInfoFlags = NIIF_USER | NIIF_LARGE_ICON | NIIF_NOSOUND | NIIF_RESPECT_QUIET_TIME;
    icon.hBalloonIcon = large_app_icon();
    wcscpy_s(icon.szInfoTitle, L"RL Name Spoofer");
    wcsncpy_s(icon.szInfo, text.c_str(), _TRUNCATE);
    Shell_NotifyIconW(NIM_MODIFY, &icon);
}

// Hides the window only when the tray icon exists, so there is always a way back.
bool hide_to_tray(const std::wstring& text) {
    if (!g_tray_icon_added && !add_tray_icon()) return false;
    ShowWindow(g_window, SW_HIDE);
    notify_from_tray(text);
    return true;
}

void show_main_window() {
    ShowWindow(g_window, IsIconic(g_window) ? SW_RESTORE : SW_SHOW);
    SetForegroundWindow(g_window);
    publish_state();
}

void show_tray_menu() {
    HMENU menu = CreatePopupMenu();
    if (!menu) return;
    AppendMenuW(menu, MF_STRING, kTrayOpenCommand, L"Open RL Name Spoofer");
    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(menu, MF_STRING, kTrayQuitCommand, L"Quit");
    SetMenuDefaultItem(menu, kTrayOpenCommand, FALSE);
    POINT cursor{};
    GetCursorPos(&cursor);
    SetForegroundWindow(g_window); // Without this the menu stays open when clicking elsewhere.
    const UINT command = static_cast<UINT>(TrackPopupMenu(menu, TPM_RETURNCMD | TPM_NONOTIFY | TPM_RIGHTBUTTON,
                                                          cursor.x, cursor.y, 0, g_window, nullptr));
    PostMessageW(g_window, WM_NULL, 0, 0);
    DestroyMenu(menu);
    if (command == kTrayOpenCommand) {
        show_main_window();
    } else if (command == kTrayQuitCommand) {
        g_quit_requested = true;
        PostMessageW(g_window, WM_CLOSE, 0, 0);
    }
}

void start_update_check(bool announce) {
    if (g_update_check_running.exchange(true)) {
        if (announce) set_status(L"An update check is already running.");
        return;
    }
    g_update_check_announce.store(announce);
    if (announce) {
        set_status(L"Checking GitHub for updates…");
    } else {
        publish_state();
    }

    std::thread([] {
        update::ReleaseInfo result = update::check_latest(RLNAME_STUDIO_VERSION);
        {
            std::lock_guard<std::mutex> lock(g_update_mutex);
            g_update_pending = std::move(result);
        }
        if (!PostMessageW(g_window, kUpdateCheckCompleteMessage, 0, 0)) {
            g_update_check_running.store(false);
        }
    }).detach();
}

bool update_overlay_hotkey(std::uint32_t virtual_key, std::wstring& error) {
    const auto previous = g_overlay_hotkey;
    if (g_overlay_enabled) UnregisterHotKey(g_window, kOverlayHotkeyId);

    if (g_overlay_enabled &&
        !RegisterHotKey(g_window, kOverlayHotkeyId, MOD_NOREPEAT, virtual_key)) {
        const DWORD code = GetLastError();
        if (!RegisterHotKey(g_window, kOverlayHotkeyId, MOD_NOREPEAT, previous.virtual_key)) {
            app::log_line("ERROR", "Could not restore the previous overlay hotkey after registration failed.");
            g_overlay_enabled = false;
            SetWindowPos(g_window, HWND_NOTOPMOST, 0, 0, 0, 0,
                         SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
        }
        g_overlay_hotkey_capture = false;
        error = L"Windows could not register that key as a global hotkey (error " +
            std::to_wstring(code) + L"). Choose another key.";
        return false;
    }

    std::string save_error;
    if (!app::save_overlay_hotkey({virtual_key}, save_error)) {
        if (g_overlay_enabled) {
            UnregisterHotKey(g_window, kOverlayHotkeyId);
            if (!RegisterHotKey(g_window, kOverlayHotkeyId, MOD_NOREPEAT, previous.virtual_key)) {
                app::log_line("ERROR", "Could not restore the previous overlay hotkey after its config could not be saved.");
                g_overlay_enabled = false;
                SetWindowPos(g_window, HWND_NOTOPMOST, 0, 0, 0, 0,
                             SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
            }
        }
        g_overlay_hotkey_capture = false;
        error = L"Could not save the overlay hotkey: " + app::utf8_to_wide(save_error);
        return false;
    }
    g_overlay_hotkey.virtual_key = virtual_key;
    g_overlay_hotkey_capture = false;
    error.clear();
    return true;
}

void set_overlay_enabled(bool enabled) {
    if (enabled == g_overlay_enabled) return;
    if (enabled) {
        if (!RegisterHotKey(g_window, kOverlayHotkeyId, MOD_NOREPEAT, g_overlay_hotkey.virtual_key)) {
            const DWORD code = GetLastError();
            set_status(L"Could not enable the overlay hotkey (Windows error " +
                       std::to_wstring(code) + L"). Try a different key.", true);
            return;
        }
        g_overlay_enabled = true;
        if (!SetWindowPos(g_window, HWND_TOPMOST, 0, 0, 0, 0,
                          SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE)) {
            const DWORD code = GetLastError();
            UnregisterHotKey(g_window, kOverlayHotkeyId);
            g_overlay_enabled = false;
            set_status(L"Could not enable the overlay window (Windows error " +
                       std::to_wstring(code) + L").", true);
            return;
        }
        set_status(L"Overlay enabled. Press " + overlay_hotkey_label(g_overlay_hotkey.virtual_key) +
                       L" to hide or show RL Name Spoofer.");
        ShowWindow(g_window, SW_HIDE);
        return;
    }

    UnregisterHotKey(g_window, kOverlayHotkeyId);
    g_overlay_enabled = false;
    SetWindowPos(g_window, HWND_NOTOPMOST, 0, 0, 0, 0,
                 SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
    if (!IsWindowVisible(g_window)) ShowWindow(g_window, SW_RESTORE);
    set_status(L"Overlay disabled. Back to the desktop app.");
}

void refresh_ca_status() {
    publish_state();
}

// Rocket League on Epic starts through Easy Anti-Cheat: Epic spawns Binaries\Win64\Launcher.exe
// (the EAC bootstrapper), which hands off to RocketLeague.exe a few seconds later. A bootstrapper
// counts as "starting" only when it sits next to RocketLeague.exe, since Launcher.exe is a common name.
bool is_rocket_league_bootstrapper(DWORD pid) {
    HANDLE process = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!process) return false;
    std::wstring image_path(32768, L'\0');
    DWORD length = static_cast<DWORD>(image_path.size());
    const BOOL ok = QueryFullProcessImageNameW(process, 0, image_path.data(), &length);
    CloseHandle(process);
    if (!ok) return false;
    image_path.resize(length);
    std::error_code ec;
    return std::filesystem::exists(std::filesystem::path(image_path).parent_path() / L"RocketLeague.exe", ec) && !ec;
}

bool detect_game_state(bool& running, bool& starting, std::string& error) {
    running = false;
    starting = false;
    HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snapshot == INVALID_HANDLE_VALUE) {
        error = "Could not inspect running applications (Windows error " +
            std::to_string(GetLastError()) + ").";
        return false;
    }

    PROCESSENTRY32W entry{};
    entry.dwSize = sizeof(entry);
    if (!Process32FirstW(snapshot, &entry)) {
        const DWORD code = GetLastError();
        CloseHandle(snapshot);
        error = "Could not enumerate running applications (Windows error " + std::to_string(code) + ").";
        return false;
    }
    do {
        if (_wcsicmp(entry.szExeFile, L"RocketLeague.exe") == 0) {
            running = true;
            break;
        }
        if (!starting && (_wcsicmp(entry.szExeFile, L"Launcher.exe") == 0 || _wcsicmp(entry.szExeFile, L"RocketLeague_EAC.exe") == 0) &&
            is_rocket_league_bootstrapper(entry.th32ProcessID)) {
            starting = true;
        }
    } while (Process32NextW(snapshot, &entry));

    const DWORD code = GetLastError();
    CloseHandle(snapshot);
    if (!running && code != ERROR_NO_MORE_FILES) {
        error = "Could not finish checking running applications (Windows error " + std::to_string(code) + ").";
        return false;
    }
    if (running) starting = false;
    error.clear();
    return true;
}

bool detect_game_process(bool& running, std::string& error) {
    bool starting = false;
    const bool known = detect_game_state(running, starting, error);
    running = running || starting;
    return known;
}

bool save_current_name(const std::string& name, bool show_success) {
    std::string error;
    if (!app::valid_display_name(name, error)) {
        set_status(app::utf8_to_wide(error), true);
        return false;
    }
    if (!app::save_display_name(name, error)) {
        set_status(L"Could not save the display name: " + app::utf8_to_wide(error), true);
        return false;
    }
    g_display_name = name;
    g_selected_profile = std::find(g_profiles.begin(), g_profiles.end(), name) != g_profiles.end()
        ? name : std::string();
    if (g_proxy && g_proxy->is_running()) g_proxy->update_name(proxy_display_name());
    if (show_success) set_status(L"Name saved. The spoofer is ready to use it.");
    return true;
}

// Earlier versions created a CA that could sign for any website. Replace it before use.
bool replace_unrestricted_certificate() {
    if (!g_certs || !g_certs->is_available() || g_certs->is_restricted()) return true;
    std::string error;
    if (g_certs->is_installed()) {
        const int choice = MessageBoxW(g_window,
            L"The certificate installed by an earlier version of this app is trusted for every website. This version uses one that is limited to Epic's domains.\n\nRemove the old certificate and create the limited one? Windows may ask you to confirm the removal.",
            L"Replace the old certificate", MB_YESNO | MB_ICONWARNING | MB_DEFBUTTON1);
        if (choice != IDYES) {
            set_status(L"Cancelled: the old unrestricted certificate must be replaced first.", true);
            return false;
        }
        if (!g_certs->remove_for_current_user(error)) {
            set_status(L"The old certificate was not removed: " + app::utf8_to_wide(error), true);
            return false;
        }
    }
    if (!g_certs->regenerate(error)) {
        set_status(L"Could not create the limited certificate: " + app::utf8_to_wide(error), true);
        return false;
    }
    publish_state();
    return true;
}

// Rocket League reads the Windows proxy setting once, at startup. The setting is therefore
// borrowed only around a game start; the listener alone keeps serving the game afterwards.
bool borrow_windows_proxy(std::string& error) {
    if (!g_proxy || !g_proxy->is_running()) {
        error = "The local proxy is not running.";
        return false;
    }
    if (g_settings.has_recovery_snapshot() && !g_settings.restore(error)) return false;
    g_proxy->set_other_route(g_settings.own_proxy());
    if (!g_settings.activate(g_proxy->port(), error)) return false;
    if (std::string guard_error; !proxy_guard::start(guard_error)) {
        app::log_line("WARN", "Could not start the guard that puts the Windows proxy back after a crash: " + guard_error);
    }
    return true;
}

// Returns the Windows setting. The snapshot is kept on failure so it can be retried.
bool return_windows_proxy(std::string& error) {
    if (g_window) KillTimer(g_window, kRestartWatchTimer);
    g_game_start_pending = false;
    return g_settings.restore(error);
}

void watch_game_start(std::uint64_t served_base, ULONGLONG started) {
    g_restart_watch_base = served_base;
    g_restart_watch_started = started;
    g_game_start_pending = true;
    if (SetTimer(g_window, kRestartWatchTimer, 1000, nullptr) == 0) {
        std::string error;
        return_windows_proxy(error);
        set_status(L"Could not monitor the game start, so the Windows proxy setting was put back. Try again.", true);
    }
}

bool activate_proxy(const std::string& name) {
    if (!save_current_name(name, false)) return false;
    if (g_settings.has_recovery_snapshot()) {
        set_status(L"A recovery snapshot exists. Restore it before activating again.", true);
        MessageBoxW(g_window, L"A previous proxy recovery snapshot exists. Click Restore & restart, verify the original settings are back, and then activate again.", L"Recovery required", MB_OK | MB_ICONWARNING);
        return false;
    }
    if (!replace_unrestricted_certificate()) return false;
    if (!g_certs || !g_certs->is_installed()) {
        int choice = MessageBoxW(g_window,
            L"The RL Name Studio C++ certificate is not installed. The local proxy cannot read the name responses until you explicitly trust its CA.\n\nInstall it in Current User → Trusted Root Certification Authorities now? The certificate is restricted to api.epicgames.dev and epicgames.com, so it cannot vouch for any other website.",
            L"Certificate required", MB_YESNO | MB_ICONWARNING | MB_DEFBUTTON2);
        if (choice != IDYES) {
            set_status(L"Activation cancelled: the app-specific certificate is not trusted.", true);
            return false;
        }
        std::string error;
        if (!g_certs->install_for_current_user(error)) {
            MessageBoxW(g_window, app::utf8_to_wide(error).c_str(), L"Certificate installation failed", MB_OK | MB_ICONERROR);
            refresh_ca_status();
            return false;
        }
        refresh_ca_status();
    }

    std::string error;
    if (!g_proxy->start(proxy_display_name(), error)) {
        MessageBoxW(g_window, app::utf8_to_wide(error).c_str(), L"Could not start local proxy", MB_OK | MB_ICONERROR);
        set_status(L"Spoofer offline.");
        return false;
    }
    set_status(find_game_pid() != 0
        ? L"Armed. Rocket League must be restarted from this app to get your name. Windows settings have not been changed."
        : L"Armed. Start Rocket League from this app to get your name. Windows settings have not been changed.");
    app::log_line("INFO", "User activated the native C++ proxy.");
    g_game_seen = false;
    g_game_gone_ticks = 0;
    if (SetTimer(g_window, kGameWatchTimer, kGameWatchIntervalMs, nullptr) == 0) {
        app::log_line("WARN", "Could not watch for Rocket League closing; the proxy must be stopped by hand.");
    }
    return true;
}

void deactivate_proxy() {
    std::string error;
    if (!return_windows_proxy(error)) {
        set_status(L"Restore failed. Keep this window open and try Restore & restart again.", true);
        MessageBoxW(g_window, app::utf8_to_wide(error).c_str(), L"Proxy restore failed", MB_OK | MB_ICONERROR);
        return;
    }
    KillTimer(g_window, kGameWatchTimer);
    if (g_proxy && g_proxy->is_running()) g_proxy->stop();
    set_status(find_game_pid() != 0
        ? L"Proxy stopped. Restart Rocket League: it keeps looking for the proxy until it restarts."
        : L"Proxy stopped. Windows proxy settings are as they were.");
    app::log_line("INFO", "Proxy deactivated; Windows proxy settings are not in use by this app.");
}

// The game is using the listener, or is being started with it.
bool game_needs_proxy() {
    return g_proxy && g_proxy->is_running() && (g_game_start_pending || find_game_pid() != 0);
}

// Runs every two seconds while the proxy is on. Stops it once a game that was seen has gone.
void watch_for_game_exit() {
    if (g_restart_in_progress.load() || g_game_start_pending) {
        g_game_gone_ticks = 0;
        return;
    }
    if (!g_proxy || !g_proxy->is_running()) {
        KillTimer(g_window, kGameWatchTimer);
        return;
    }
    bool running = false;
    std::string error;
    if (!detect_game_process(running, error)) return; // Unknown is not the same as closed.
    if (running) {
        g_game_seen = true;
        g_game_gone_ticks = 0;
        return;
    }
    if (!g_game_seen || ++g_game_gone_ticks < kGameGoneTicks) return;

    KillTimer(g_window, kGameWatchTimer); // Before anything that could show a dialog.
    app::log_line("INFO", "Rocket League closed; stopping the proxy automatically.");
    deactivate_proxy();
    if (g_proxy->is_running()) return; // deactivate_proxy() reported the problem.
    set_status(L"Rocket League closed, so the proxy was stopped. Press Play when you want to go again.");
    if (!IsWindowVisible(g_window)) notify_from_tray(L"Rocket League closed, so the proxy was stopped.");
}

// The optional switch: the game keeps the name it already has, and nothing stays running.
void stop_after_name_if_quiet() {
    if (!g_stop_after_name || !g_proxy || !g_proxy->is_running() || g_game_start_pending || g_restart_in_progress.load()) {
        KillTimer(g_window, kStopAfterNameTimer);
        return;
    }
    const auto count = g_proxy->served_request_count();
    if (count != g_stop_after_count) {
        g_stop_after_count = count;
        g_stop_after_quiet_since = GetTickCount64();
        return;
    }
    if (GetTickCount64() - g_stop_after_quiet_since < kStopAfterNameQuietMs) return;
    KillTimer(g_window, kStopAfterNameTimer);
    app::log_line("INFO", "The name is applied; stopping the proxy because of the 'stop after the name change' switch.");
    deactivate_proxy();
    if (g_proxy->is_running()) return; // deactivate_proxy() reported the problem.
    set_status(L"Name applied and the proxy is off. Epic voice chat, achievements and cloud saves are unavailable until the game restarts.");
}

void install_certificate() {
    if (g_proxy && g_proxy->is_running() && !g_certs->is_restricted()) return;
    if (!replace_unrestricted_certificate()) return;
    const int choice = MessageBoxW(g_window,
        L"This installs the RL Name Studio C++ local certificate into Current User → Trusted Root Certification Authorities. The certificate is restricted to api.epicgames.dev and epicgames.com, so programs that enforce certificate restrictions will not accept it for any other website. A trusted root is still security-sensitive; remove it when you stop using the app.\n\nContinue?",
        L"Install local CA certificate", MB_YESNO | MB_ICONWARNING | MB_DEFBUTTON2);
    if (choice != IDYES) return;
    std::string error;
    if (!g_certs->install_for_current_user(error)) {
        MessageBoxW(g_window, app::utf8_to_wide(error).c_str(), L"Certificate installation failed", MB_OK | MB_ICONERROR);
    } else {
        MessageBoxW(g_window, L"The app-specific certificate is installed for the current Windows user. It has not been installed for all users.", L"Certificate status", MB_OK | MB_ICONINFORMATION);
    }
    refresh_ca_status();
}

void remove_certificate() {
    if (g_proxy && g_proxy->is_running()) {
        MessageBoxW(g_window, L"Disarm the proxy before removing the certificate.", L"Proxy is active", MB_OK | MB_ICONWARNING);
        return;
    }
    const int choice = MessageBoxW(g_window,
        L"Remove only the exact RL Name Studio C++ certificate created by this copy from the current user's Trusted Root store? Other certificates will not be touched.",
        L"Remove local CA certificate", MB_YESNO | MB_ICONWARNING | MB_DEFBUTTON2);
    if (choice != IDYES) return;
    std::string error;
    if (!g_certs->remove_for_current_user(error)) MessageBoxW(g_window, app::utf8_to_wide(error).c_str(), L"Certificate removal failed", MB_OK | MB_ICONERROR);
    else MessageBoxW(g_window, L"The app-specific certificate has been removed.", L"Certificate removed", MB_OK | MB_ICONINFORMATION);
    refresh_ca_status();
}

struct GameProcess {
    HANDLE handle = nullptr;
    DWORD process_id = 0;
    std::wstring image_path;
    bool bootstrapper = false;
};

void close_game_processes(std::vector<GameProcess>& processes) {
    for (auto& process : processes) {
        if (process.handle) CloseHandle(process.handle);
        process.handle = nullptr;
    }
}

struct GameProcessHandleGuard {
    std::vector<GameProcess>& processes;
    ~GameProcessHandleGuard() { close_game_processes(processes); }
};

bool find_game_processes(std::vector<GameProcess>& processes, std::string& error) {
    HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snapshot == INVALID_HANDLE_VALUE) {
        error = "Could not inspect running applications (Windows error " + std::to_string(GetLastError()) + ").";
        return false;
    }
    PROCESSENTRY32W entry{};
    entry.dwSize = sizeof(entry);
    if (!Process32FirstW(snapshot, &entry)) {
        error = "Could not enumerate running applications (Windows error " + std::to_string(GetLastError()) + ").";
        CloseHandle(snapshot);
        return false;
    }
    do {
        const bool game = _wcsicmp(entry.szExeFile, L"RocketLeague.exe") == 0;
        // The EAC bootstrapper next to the game is only waited for, so Epic does not still see the
        // game as running when the relaunch request arrives. It exits by itself with the game.
        const bool bootstrapper = !game &&
            (_wcsicmp(entry.szExeFile, L"Launcher.exe") == 0 || _wcsicmp(entry.szExeFile, L"RocketLeague_EAC.exe") == 0) &&
            is_rocket_league_bootstrapper(entry.th32ProcessID);
        if (!game && !bootstrapper) continue;
        HANDLE process = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION | SYNCHRONIZE, FALSE, entry.th32ProcessID);
        if (!process && bootstrapper) continue; // Best effort: a protected bootstrapper exits with the game.
        if (!process) {
            error = "Could not access Rocket League (Windows error " + std::to_string(GetLastError()) + "). Close it manually and try Restore again.";
            CloseHandle(snapshot);
            close_game_processes(processes);
            return false;
        }
        std::wstring image_path(32768, L'\0');
        DWORD path_length = static_cast<DWORD>(image_path.size());
        if (!QueryFullProcessImageNameW(process, 0, image_path.data(), &path_length)) {
            const DWORD code = GetLastError();
            CloseHandle(process);
            error = "Could not identify the running Rocket League executable (Windows error " + std::to_string(code) + ").";
            CloseHandle(snapshot);
            close_game_processes(processes);
            return false;
        }
        image_path.resize(path_length);
        if (bootstrapper) image_path = (std::filesystem::path(image_path).parent_path() / L"RocketLeague.exe").wstring();
        processes.push_back({process, entry.th32ProcessID, std::move(image_path), bootstrapper});
    } while (Process32NextW(snapshot, &entry));
    CloseHandle(snapshot);
    error.clear();
    return true;
}

std::wstring lowercase(std::wstring value) {
    std::transform(value.begin(), value.end(), value.begin(), [](wchar_t c) { return static_cast<wchar_t>(std::towlower(c)); });
    return value;
}

std::filesystem::path environment_folder(const wchar_t* name) {
    wchar_t* value = nullptr;
    size_t length = 0;
    if (_wdupenv_s(&value, &length, name) != 0 || !value) return {};
    std::filesystem::path out(value);
    free(value);
    return out;
}

struct EpicInstall {
    std::filesystem::path dir;
    std::string catalog_namespace;
    std::string catalog_item_id;
    std::string app_name;
};

bool rocket_league_files_present(const std::filesystem::path& dir) {
    std::error_code ec;
    return !dir.empty() && std::filesystem::exists(dir / L"Binaries" / L"Win64" / L"RocketLeague.exe", ec) && !ec;
}

// Current Epic Games Launcher (per-user, com.epicgames.eglv2): installations.jsonl is an
// append-only journal; the last record per installationId wins and {"deleted": true} removes it.
bool find_epic_install_v2(EpicInstall& out) {
    const auto local = environment_folder(L"LOCALAPPDATA");
    if (local.empty()) return false;
    std::ifstream input(local / L"com.epicgames.eglv2" / L"installations.jsonl", std::ios::binary);
    if (!input) return false;
    std::vector<std::pair<std::string, nlohmann::json>> latest;
    std::string line;
    while (std::getline(input, line)) {
        if (line.empty() || line == "\r") continue;
        try {
            auto record = nlohmann::json::parse(line);
            if (!record.is_object() || !record.contains("installationId") || !record["installationId"].is_string()) continue;
            const auto id = record["installationId"].get<std::string>();
            auto found = std::find_if(latest.begin(), latest.end(), [&](const auto& item) { return item.first == id; });
            if (found == latest.end()) latest.emplace_back(id, std::move(record));
            else found->second = std::move(record);
        } catch (const std::exception&) {
            // A torn final line while the launcher writes is expected; skip it.
        }
    }
    for (const auto& [id, record] : latest) {
        if (record.value("deleted", false)) continue;
        if (record.value("artifactId", std::string()) != "Sugar") continue;
        if (record.value("platform", std::string("Windows")) != "Windows") continue;
        const std::filesystem::path dir(app::utf8_to_wide(record.value("dir", std::string())));
        if (!rocket_league_files_present(dir)) continue;
        out = {dir, record.value("namespace", std::string()), record.value("itemId", std::string()), "Sugar"};
        return true;
    }
    return false;
}

// Older machine-wide Epic Games Launcher: ProgramData\Epic\EpicGamesLauncher\Data\Manifests\*.item.
bool find_epic_install_legacy(EpicInstall& out) {
    const auto program_data = environment_folder(L"PROGRAMDATA");
    if (program_data.empty()) return false;
    const auto manifests = program_data / L"Epic" / L"EpicGamesLauncher" / L"Data" / L"Manifests";
    std::error_code ec;
    if (!std::filesystem::exists(manifests, ec) || ec) return false;
    for (std::filesystem::directory_iterator it(manifests, ec), end; !ec && it != end; it.increment(ec)) {
        if (!it->is_regular_file(ec) || it->path().extension() != L".item") continue;
        try {
            std::ifstream input(it->path(), std::ios::binary);
            if (!input) continue;
            const auto manifest = nlohmann::json::parse(input);
            if (manifest.value("AppName", std::string()) != "Sugar") continue;
            out = {std::filesystem::path(app::utf8_to_wide(manifest.value("InstallLocation", std::string()))),
                   manifest.value("CatalogNamespace", std::string()),
                   manifest.value("CatalogItemId", std::string()), "Sugar"};
            return true;
        } catch (const std::exception& exception) {
            app::log_line("WARN", "Could not read an Epic Games manifest: " + std::string(exception.what()));
        }
    }
    return false;
}

bool epic_protocol_registered() {
    HKEY key = nullptr;
    if (RegOpenKeyExW(HKEY_CLASSES_ROOT, L"com.epicgames.launcher\\shell\\open\\command", 0, KEY_QUERY_VALUE, &key) != ERROR_SUCCESS) return false;
    RegCloseKey(key);
    return true;
}

// The launch must go through the Epic Games Launcher: it supplies the login and starts Easy
// Anti-Cheat. Starting RocketLeague.exe directly would skip both.
std::wstring epic_launch_uri(const EpicInstall& install) {
    if (!install.catalog_namespace.empty() && !install.catalog_item_id.empty()) {
        return L"com.epicgames.launcher://apps/" + app::utf8_to_wide(install.catalog_namespace) + L"%3A" +
               app::utf8_to_wide(install.catalog_item_id) + L"%3A" + app::utf8_to_wide(install.app_name) +
               L"?action=launch&silent=true";
    }
    return L"com.epicgames.launcher://apps/Sugar?action=launch&silent=true";
}

bool epic_rocket_league_uri(std::wstring& uri, std::string& error) {
    EpicInstall install;
    if (find_epic_install_v2(install) || find_epic_install_legacy(install)) {
        uri = epic_launch_uri(install);
        app::log_line("INFO", "Found Epic Games Rocket League at " + app::wide_to_utf8(install.dir.wstring()) + ".");
        error.clear();
        return true;
    }
    error = epic_protocol_registered()
        ? "The Epic Games Launcher is installed, but its install records do not list Rocket League."
        : "Rocket League is not installed through Epic Games on this PC.";
    return false;
}

bool steam_rocket_league_installed(std::wstring& uri) {
    HKEY key = nullptr;
    LONG result = RegOpenKeyExW(HKEY_CURRENT_USER, L"Software\\Valve\\Steam", 0, KEY_QUERY_VALUE, &key);
    if (result != ERROR_SUCCESS) return false;
    wchar_t steam_path[MAX_PATH]{};
    DWORD bytes = sizeof(steam_path);
    DWORD type = 0;
    result = RegQueryValueExW(key, L"SteamPath", nullptr, &type, reinterpret_cast<BYTE*>(steam_path), &bytes);
    RegCloseKey(key);
    if (result != ERROR_SUCCESS || type != REG_SZ || steam_path[0] == L'\0') return false;
    const auto root = std::filesystem::path(steam_path);
    std::error_code ec;
    std::vector<std::filesystem::path> libraries{root};
    std::ifstream library_file(root / L"steamapps" / L"libraryfolders.vdf", std::ios::binary);
    if (library_file) {
        const std::string contents((std::istreambuf_iterator<char>(library_file)), std::istreambuf_iterator<char>());
        const std::regex library_path(R"REGEX("path"\s*"([^"]+)")REGEX");
        for (std::sregex_iterator it(contents.begin(), contents.end(), library_path), end; it != end; ++it) {
            std::string path = (*it)[1].str();
            for (size_t slash = 0; (slash = path.find("\\\\", slash)) != std::string::npos; ) path.replace(slash, 2, "\\");
            const std::filesystem::path library(app::utf8_to_wide(path));
            if (!library.empty()) libraries.push_back(library);
        }
    }
    bool installed = false;
    for (const auto& library : libraries) {
        ec.clear();
        if (std::filesystem::exists(library / L"steamapps" / L"appmanifest_252950.acf", ec) && !ec) {
            installed = true;
            break;
        }
    }
    if (!installed) return false;
    uri = L"steam://rungameid/252950";
    return true;
}

bool game_launch_uri(const std::vector<GameProcess>& processes, std::wstring& uri, std::string& error) {
    for (const auto& process : processes) {
        const std::wstring path = lowercase(process.image_path);
        if (path.find(L"steamapps") != std::wstring::npos) {
            uri = L"steam://rungameid/252950";
            error.clear();
            return true;
        }
    }
    if (epic_rocket_league_uri(uri, error)) return true;
    for (const auto& process : processes) {
        const std::wstring path = lowercase(process.image_path);
        if ((path.find(L"epic games") != std::wstring::npos || path.find(L"epicgames") != std::wstring::npos) && epic_protocol_registered()) {
            uri = epic_launch_uri({});
            error.clear();
            return true;
        }
    }
    if (steam_rocket_league_installed(uri)) {
        error.clear();
        return true;
    }
    return false;
}

struct CloseRequest {
    DWORD process_id = 0;
    int windows = 0;
};

BOOL CALLBACK request_window_close(HWND window, LPARAM parameter) {
    auto& request = *reinterpret_cast<CloseRequest*>(parameter);
    DWORD owner = 0;
    GetWindowThreadProcessId(window, &owner);
    if (owner == request.process_id && IsWindowVisible(window) && GetWindow(window, GW_OWNER) == nullptr &&
        PostMessageW(window, WM_CLOSE, 0, 0)) ++request.windows;
    return TRUE;
}

// Asks the game to close the way its own window button does and lets it shut down normally.
// It is never terminated: if it stays open, the user is asked to close it.
bool stop_game_processes(std::vector<GameProcess>& processes, std::string& error) {
    for (const auto& process : processes) {
        if (process.bootstrapper || WaitForSingleObject(process.handle, 0) == WAIT_OBJECT_0) continue;
        CloseRequest request{process.process_id, 0};
        EnumWindows(request_window_close, reinterpret_cast<LPARAM>(&request));
        if (request.windows == 0 && WaitForSingleObject(process.handle, 0) != WAIT_OBJECT_0) {
            error = "Rocket League has no window to close yet. Wait for it to finish starting, or close it yourself, then try again.";
            return false;
        }
    }
    const ULONGLONG deadline = GetTickCount64() + kGracefulCloseTimeoutMs;
    for (const auto& process : processes) {
        const ULONGLONG now = GetTickCount64();
        const DWORD remaining = now < deadline ? static_cast<DWORD>(deadline - now) : 0;
        if (WaitForSingleObject(process.handle, remaining) != WAIT_OBJECT_0) {
            error = "Rocket League is still open after being asked to close. Close it yourself, then try again.";
            return false;
        }
    }
    error.clear();
    return true;
}

struct RestartResult {
    std::wstring status;
    std::wstring error;
};

RestartResult perform_game_restart(bool restore_proxy) {
    if (restore_proxy) {
        std::string error;
        if (!g_settings.restore(error)) {
            return {L"Proxy restore failed. Rocket League was not restarted.", app::utf8_to_wide(error)};
        }
        if (g_proxy && g_proxy->is_running()) g_proxy->stop();
    } else if (!g_proxy || !g_proxy->is_running()) {
        return {L"Activate the proxy before using Restart Rocket League (keep proxy).",
                L"The proxy is not active, so the game was not restarted."};
    }

    std::string error;
    std::vector<GameProcess> processes;
    GameProcessHandleGuard process_handles{processes};
    if (!find_game_processes(processes, error)) {
        return {restore_proxy
                    ? L"Proxy settings were restored, but Rocket League could not be restarted: " + app::utf8_to_wide(error)
                    : L"The proxy remains active, but Rocket League could not be restarted: " + app::utf8_to_wide(error),
                app::utf8_to_wide(error)};
    }
    std::wstring uri;
    if (!game_launch_uri(processes, uri, error)) {
        return {restore_proxy
                    ? L"Proxy settings were restored, but Rocket League could not be located: " + app::utf8_to_wide(error)
                    : L"The proxy remains active, but Rocket League could not be located: " + app::utf8_to_wide(error),
                app::utf8_to_wide(error)};
    }
    if (!stop_game_processes(processes, error)) {
        return {restore_proxy
                    ? L"Proxy settings were restored, but Rocket League did not close: " + app::utf8_to_wide(error)
                    : L"The proxy remains active, but Rocket League did not close: " + app::utf8_to_wide(error),
                app::utf8_to_wide(error)};
    }

    prepare_game_deadzones();
    if (!restore_proxy) {
        const auto launcher = store_launcher::for_uri(uri);
        if (!store_launcher::is_running(launcher) && !store_launcher::open_and_wait(launcher, {}, error)) {
            return {L"Rocket League was not started: " + app::utf8_to_wide(error), app::utf8_to_wide(error)};
        }
        g_restart_served_base = g_proxy->served_request_count();
        g_restart_clicked_at = GetTickCount64(); // The time limit covers the game, not the launcher.
        if (!borrow_windows_proxy(error)) {
            return {L"Rocket League was not started: the Windows proxy setting could not be applied.", app::utf8_to_wide(error)};
        }
    }
    const auto launch_result = reinterpret_cast<INT_PTR>(ShellExecuteW(nullptr, L"open", uri.c_str(), nullptr, nullptr, SW_SHOWNORMAL));
    if (launch_result <= 32) {
        if (!restore_proxy) {
            std::string restore_error;
            if (!g_settings.restore(restore_error)) app::log_line("ERROR", "Could not restore Windows proxy settings after a failed launch: " + restore_error);
        }
        error = "Windows could not open the Rocket League launcher (error " + std::to_string(launch_result) + ").";
        return {restore_proxy
                    ? L"Proxy settings were restored, but Rocket League could not be launched."
                    : L"Rocket League could not be launched.",
                app::utf8_to_wide(error)};
    }
    app::log_line("INFO", restore_proxy
        ? "Restored proxy settings and restarted Rocket League."
        : "Restarted Rocket League while keeping the proxy active.");
    return {restore_proxy
                ? L"Proxy settings restored. Rocket League is restarting."
                : L"Rocket League is starting. The Windows proxy setting is in use only until your name arrives.",
            {}};
}

void start_game_restart(bool restore_proxy) {
    // Restart (keep proxy) is the name-apply path and runs at once; only the restore variant,
    // which also changes Windows settings, asks first.
    if (restore_proxy) {
        const int choice = MessageBoxW(g_window,
            L"This restores your previous Windows proxy settings, asks Rocket League to close if it is running, and starts the game again. Continue?",
            L"Restore and restart Rocket League", MB_YESNO | MB_ICONWARNING | MB_DEFBUTTON2);
        if (choice != IDYES) return;
    }

    bool expected = false;
    if (!g_restart_in_progress.compare_exchange_strong(expected, true)) return;

    g_restart_restores_proxy.store(restore_proxy);
    KillTimer(g_window, kRestartWatchTimer);
    g_restart_clicked_at = GetTickCount64();
    set_status(restore_proxy
        ? L"Restoring proxy settings and restarting Rocket League..."
        : L"Restarting Rocket League while keeping the proxy active...");
    try {
        g_restart_thread = std::thread([restore_proxy] {
            RestartResult result;
            try {
                result = perform_game_restart(restore_proxy);
            } catch (const std::exception& exception) {
                result.status = L"Restore & restart failed unexpectedly. Check the app log.";
                result.error = app::utf8_to_wide(exception.what());
                if (result.error.empty()) result.error = L"Unexpected error while restarting Rocket League. Check the app log.";
                app::log_line("ERROR", "Restore & restart failed: " + std::string(exception.what()));
            }
            auto completion = std::make_unique<RestartResult>(std::move(result));
            if (!PostMessageW(g_window, kRestartCompleteMessage, 0, reinterpret_cast<LPARAM>(completion.get()))) {
                app::log_line("ERROR", "Could not report the Rocket League restart result to the app window.");
                g_restart_in_progress.store(false);
                return;
            }
            completion.release();
        });
    } catch (const std::exception& exception) {
        g_restart_in_progress.store(false);
        set_status(L"Could not start the Rocket League restart task: " + app::utf8_to_wide(exception.what()), true);
    }
}

void restore_and_restart_game() {
    start_game_restart(true);
}

void restart_game_keep_proxy() {
    start_game_restart(false);
}

DWORD find_game_pid() {
    HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snapshot == INVALID_HANDLE_VALUE) return 0;
    PROCESSENTRY32W entry{};
    entry.dwSize = sizeof(entry);
    DWORD pid = 0;
    if (Process32FirstW(snapshot, &entry)) {
        do {
            if (_wcsicmp(entry.szExeFile, L"RocketLeague.exe") == 0) { pid = entry.th32ProcessID; break; }
        } while (Process32NextW(snapshot, &entry));
    }
    CloseHandle(snapshot);
    return pid;
}

bool launch_game() {
    bool game_running = false;
    std::string error;
    if (!detect_game_process(game_running, error)) {
        set_status(L"Could not check Rocket League process status: " + app::utf8_to_wide(error), true);
        return false;
    }
    if (game_running) {
        set_status(L"Rocket League is already running or starting.");
        return false;
    }

    std::vector<GameProcess> no_running_processes;
    std::wstring uri;
    if (!game_launch_uri(no_running_processes, uri, error)) {
        set_status(L"Could not find a supported Rocket League installation: " + app::utf8_to_wide(error), true);
        return false;
    }
    const bool armed = g_proxy && g_proxy->is_running();
    if (armed && !store_launcher::is_running(store_launcher::for_uri(uri))) {
        // Opening the launcher takes a while, so the background task does this start.
        start_game_restart(false);
        if (!g_restart_in_progress.load()) return false;
        set_status(L"Opening your game launcher first, then Rocket League. This can take a minute.");
        return true;
    }
    prepare_game_deadzones();
    const std::uint64_t served_base = armed ? g_proxy->served_request_count() : 0;
    if (armed && !borrow_windows_proxy(error)) {
        set_status(L"Rocket League was not started: " + app::utf8_to_wide(error), true);
        return false;
    }
    const auto launch_result = reinterpret_cast<INT_PTR>(
        ShellExecuteW(nullptr, L"open", uri.c_str(), nullptr, nullptr, SW_SHOWNORMAL));
    if (launch_result <= 32) {
        if (armed) {
            std::string restore_error;
            if (!return_windows_proxy(restore_error)) app::log_line("ERROR", "Could not restore Windows proxy settings after a failed launch: " + restore_error);
        }
        error = "Windows could not open the Rocket League launcher (error " +
            std::to_string(launch_result) + ").";
        set_status(L"Could not launch Rocket League: " + app::utf8_to_wide(error), true);
        return false;
    }
    app::log_line("INFO", "Launched Rocket League through its detected game launcher.");
    set_status(armed
        ? L"Rocket League is starting. The Windows proxy setting is in use only until your name arrives."
        : L"Rocket League launch requested. The launcher is starting the game.");
    if (armed) watch_game_start(served_base, GetTickCount64());
    return true;
}

// Nothing was started, so do not leave the proxy on. The launch error stays visible.
void stop_proxy_after_failed_start() {
    KillTimer(g_window, kGameWatchTimer);
    if (g_proxy && !g_settings.has_recovery_snapshot()) g_proxy->stop();
    publish_state();
}

// One click: arm the proxy if needed, then start the game, or restart it when the button said so.
void play(const std::string& name, bool restart_confirmed) {
    bool running = false;
    bool starting = false;
    std::string error;
    if (!detect_game_state(running, starting, error)) {
        set_status(L"Could not check Rocket League process status: " + app::utf8_to_wide(error), true);
        return;
    }
    if (starting || g_game_start_pending) {
        set_status(L"Rocket League is already starting. Wait for it to reach the main menu.");
        return;
    }
    if (running && !restart_confirmed) {
        set_status(L"Rocket League is already open. Press the button again to restart it with your name.");
        return;
    }
    const bool was_armed = g_proxy && g_proxy->is_running();
    if (was_armed ? !save_current_name(name, false) : !activate_proxy(name)) return;
    if (running) {
        restart_game_keep_proxy();
    } else if (!launch_game()) {
        if (!was_armed) stop_proxy_after_failed_start();
    } else {
        g_stop_proxy_if_start_fails = !was_armed && g_restart_in_progress.load();
    }
}

void save_profile(const std::string& name) {
    if (!save_current_name(name, false)) return;
    std::string error;
    if (!app::save_name_profile(name, error)) {
        set_status(L"Could not save this name configuration: " + app::utf8_to_wide(error), true);
        return;
    }
    g_selected_profile = name;
    g_profiles = app::load_name_profiles();
    set_status(L"Name configuration saved.");
}

void select_profile(const std::string& name) {
    std::string error;
    if (!app::select_name_profile(name, error)) {
        set_status(L"Could not select this name configuration: " + app::utf8_to_wide(error), true);
        return;
    }
    g_display_name = name;
    g_selected_profile = name;
    if (g_proxy && g_proxy->is_running()) g_proxy->update_name(proxy_display_name());
    set_status(L"Name configuration selected.");
}

void delete_profile(const std::string& name) {
    std::string error;
    if (!app::delete_name_profile(name, error)) {
        set_status(L"Could not delete this name configuration: " + app::utf8_to_wide(error), true);
        return;
    }
    if (g_selected_profile == name) g_selected_profile.clear();
    g_profiles = app::load_name_profiles();
    set_status(L"Name configuration deleted. Your current display name is unchanged.");
}

// Windows can take a few seconds, or wait for permission, so this runs in the background.
void switch_controller(const std::wstring& id, bool connect) {
    if (g_controller_thread.joinable()) g_controller_thread.join();
    g_controller_busy = true;
    set_status(connect ? L"Connecting the controller…" : L"Disconnecting the controller…");
    publish_controller_status();
    g_controller_thread = std::thread([id, connect, window = g_window] {
        const HRESULT com = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
        auto error = std::make_unique<std::string>();
        const bool done = connect ? game_controllers::connect(id, window, *error) : game_controllers::disconnect(id, window, *error);
        if (SUCCEEDED(com)) CoUninitialize();
        if (done) error->clear();
        else if (error->empty()) *error = "The controller could not be changed.";
        if (PostMessageW(window, kControllerActionMessage, connect ? 1 : 0, reinterpret_cast<LPARAM>(error.get()))) error.release();
    });
}

void handle_web_message(ICoreWebView2WebMessageReceivedEventArgs* args) {
    LPWSTR source = nullptr;
    const HRESULT source_result = args->get_Source(&source);
    const bool trusted_source = SUCCEEDED(source_result) && source && std::wstring_view(source) == L"about:blank";
    CoTaskMemFree(source);
    if (!trusted_source) {
        app::log_line("WARN", "Ignored a WebView message from an unexpected document.");
        return;
    }

    LPWSTR raw_message = nullptr;
    if (FAILED(args->TryGetWebMessageAsString(&raw_message)) || !raw_message) {
        set_status(L"The user interface sent an invalid command.", true);
        CoTaskMemFree(raw_message);
        return;
    }
    const std::wstring message(raw_message);
    CoTaskMemFree(raw_message);
    try {
        const auto request = nlohmann::json::parse(app::wide_to_utf8(message));
        if (!request.is_object() || !request.contains("type") || !request["type"].is_string()) {
            set_status(L"The user interface sent an invalid command.", true);
            return;
        }
        const std::string type = request["type"].get<std::string>();
        const std::string name = request.value("name", std::string());
        if (g_restart_in_progress.load() &&
            (type == "activate" || type == "deactivate" || type == "recover" ||
             type == "restart_game" || type == "launch_game" || type == "play" || type == "install_certificate" || type == "remove_certificate" ||
             type == "name_tag_changed")) {
            app::log_line("INFO", "Ignored a conflicting UI command while Rocket League restart is in progress.");
            return;
        }
        if (type == "ready") {
            publish_state();
            if (!g_update_startup_check_started.exchange(true)) start_update_check(false);
        } else if (type == "check_updates") {
            start_update_check(true);
        } else if (type == "open_update_page") {
            if (g_update_info.release_url.empty()) {
                set_status(L"No update release page is available. Check for updates first.", true);
                return;
            }
            const std::wstring url = app::utf8_to_wide(g_update_info.release_url);
            if (url.rfind(L"https://github.com/pitxyqq/RLNameStudio/", 0) != 0) {
                set_status(L"The update link was not a trusted GitHub URL.", true);
                return;
            }
            const auto result = reinterpret_cast<INT_PTR>(
                ShellExecuteW(g_window, L"open", url.c_str(), nullptr, nullptr, SW_SHOWNORMAL));
            if (result <= 32) {
                set_status(L"Could not open the GitHub release page (error " +
                           std::to_wstring(result) + L").", true);
            } else {
                set_status(L"Opened the GitHub release page in your browser.");
            }
        } else if (type == "network_stats") {
            publish_state();
        } else if (type == "status_refresh") {
            publish_game_status();
        } else if (type == "controller_refresh") {
            publish_controller_status();
        } else if (type == "controller_tab") {
            const bool open = request.contains("open") && request["open"].is_boolean() && request["open"].get<bool>();
            watch_controller_buttons(open);
            if (open) publish_controller_status();
        } else if (type == "controller_connect" || type == "controller_disconnect") {
            if (!request.contains("id") || !request["id"].is_string() || g_controller_busy) return;
            switch_controller(app::utf8_to_wide(request["id"].get<std::string>()), type == "controller_connect");
        } else if (type == "overlay_enable") {
            if (!request.contains("enabled") || !request["enabled"].is_boolean()) {
                set_status(L"The overlay setting was invalid.", true);
                return;
            }
            set_overlay_enabled(request["enabled"].get<bool>());
        } else if (type == "overlay_hotkey_capture") {
            if (!request.contains("capturing") || !request["capturing"].is_boolean()) {
                set_status(L"The overlay hotkey capture setting was invalid.", true);
                return;
            }
            const bool capturing = request["capturing"].get<bool>();
            if (capturing && g_overlay_enabled && !g_overlay_hotkey_capture) {
                UnregisterHotKey(g_window, kOverlayHotkeyId);
                g_overlay_hotkey_capture = true;
            } else if (!capturing && g_overlay_hotkey_capture) {
                g_overlay_hotkey_capture = false;
                if (g_overlay_enabled &&
                    !RegisterHotKey(g_window, kOverlayHotkeyId, MOD_NOREPEAT, g_overlay_hotkey.virtual_key)) {
                    const DWORD code = GetLastError();
                    g_overlay_enabled = false;
                    SetWindowPos(g_window, HWND_NOTOPMOST, 0, 0, 0, 0,
                                 SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
                    set_status(L"Could not restore the overlay hotkey (Windows error " +
                               std::to_wstring(code) + L"). The overlay was disabled.", true);
                }
            }
        } else if (type == "overlay_hotkey_changed") {
            if (!request.contains("virtualKey") || !request["virtualKey"].is_number_integer()) {
                set_status(L"The overlay hotkey was invalid.", true);
                return;
            }
            const auto& value = request["virtualKey"];
            std::uint32_t virtual_key = 0;
            if (value.is_number_unsigned()) {
                const auto candidate = value.get<std::uint64_t>();
                if (candidate < 1 || candidate > 255) {
                    set_status(L"Choose a regular keyboard key for the overlay hotkey.", true);
                    return;
                }
                virtual_key = static_cast<std::uint32_t>(candidate);
            } else {
                const auto candidate = value.get<std::int64_t>();
                if (candidate < 1 || candidate > 255) {
                    set_status(L"Choose a regular keyboard key for the overlay hotkey.", true);
                    return;
                }
                virtual_key = static_cast<std::uint32_t>(candidate);
            }
            std::wstring error;
            if (!update_overlay_hotkey(virtual_key, error)) {
                set_status(error, true);
                return;
            }
            set_status(L"Overlay hotkey set to " + overlay_hotkey_label(virtual_key) + L".");
        } else if (type == "open_bluetooth_settings") {
            const auto result = reinterpret_cast<INT_PTR>(
                ShellExecuteW(g_window, L"open", L"ms-settings:bluetooth", nullptr, nullptr, SW_SHOWNORMAL));
            if (result <= 32) {
                set_status(L"Could not open Windows Bluetooth settings (error " + std::to_wstring(result) + L").", true);
            }
        } else if (type == "network_reset") {
            if (g_proxy) g_proxy->reset_diagnostics();
            g_network_test_status = L"Not run yet.";
            g_network_test_error = false;
            set_status(L"Network experiment counters reset.");
        } else if (type == "network_test") {
            std::string error;
            const bool passed = g_proxy && g_proxy->test_local_connection(error);
            g_network_test_status = passed
                ? L"Passed — the local proxy accepted a loopback health check."
                : app::utf8_to_wide(error.empty() ? "The local proxy is unavailable." : error);
            g_network_test_error = !passed;
            set_status(g_network_test_status, g_network_test_error);
        } else if (type == "export_logs") {
            wchar_t file_name[32768]{};
            wcscpy_s(file_name, L"RLNameStudio-Logs.txt");
            const wchar_t filter[] = L"Text log (*.txt)\0*.txt\0All files (*.*)\0*.*\0\0";
            OPENFILENAMEW dialog{};
            dialog.lStructSize = sizeof(dialog);
            dialog.hwndOwner = g_window;
            dialog.lpstrFilter = filter;
            dialog.lpstrFile = file_name;
            dialog.nMaxFile = _countof(file_name);
            dialog.lpstrDefExt = L"txt";
            dialog.Flags = OFN_EXPLORER | OFN_PATHMUSTEXIST | OFN_OVERWRITEPROMPT | OFN_NOCHANGEDIR;
            if (!GetSaveFileNameW(&dialog)) {
                const DWORD dialog_error = CommDlgExtendedError();
                if (dialog_error != 0) {
                    set_status(L"Could not open the log export dialog (Windows error " +
                               std::to_wstring(dialog_error) + L").", true);
                }
                return;
            }
            std::string error;
            if (!app::export_logs(file_name, error)) {
                set_status(L"Could not export logs: " + app::utf8_to_wide(error), true);
                return;
            }
            app::log_line("INFO", "Exported application and proxy metadata logs to a user-selected text file.");
            set_status(L"Logs exported successfully.");
        } else if (type == "controller_deadzones_changed") {
            if (!request.contains("deadzones") || !request["deadzones"].is_object()) {
                set_status(L"The controller deadzone settings were invalid.", true);
                return;
            }
            const auto& values = request["deadzones"];
            if (!values.contains("left") || !values["left"].is_number() ||
                !values.contains("right") || !values["right"].is_number()) {
                set_status(L"The controller deadzone settings were incomplete.", true);
                return;
            }
            app::ControllerDeadzoneSettings settings{
                values["left"].get<double>(),
                values["right"].get<double>(),
                values.contains("enabled") && values["enabled"].is_boolean() ? values["enabled"].get<bool>() : g_controller_deadzones.enabled
            };
            std::string error;
            if (!app::save_controller_deadzones(settings, error)) {
                set_status(L"Could not save controller deadzone settings: " + app::utf8_to_wide(error), true);
                return;
            }
            const auto change = game_deadzones::change_for(settings.left, settings.right, settings.enabled,
                game_deadzones::Change{g_controller_deadzones.left, g_controller_deadzones.right});
            g_controller_deadzones = settings;
            if (!game_deadzones::apply(game_deadzones::input_file(), app::app_dir() / L"TAInput-original.ini", change, error)) {
                set_status(L"Deadzones saved here, but not in Rocket League: " + app::utf8_to_wide(error), true);
                return;
            }
            set_status(settings.enabled
                ? L"Deadzones saved for Rocket League. They apply the next time the game starts."
                : L"Deadzones are off. From its next start, Rocket League uses its own setting.");
        } else if (type == "name_changed") {
            save_current_name(name, true);
        } else if (type == "play") {
            play(name, request.contains("restart") && request["restart"].is_boolean() && request["restart"].get<bool>());
        } else if (type == "launch_game") {
            launch_game();
        } else if (type == "name_tag_changed") {
            if (!request.contains("tag") || !request["tag"].is_string() ||
                !request.contains("enabled") || !request["enabled"].is_boolean()) {
                set_status(L"The local name tag settings were invalid.", true);
                return;
            }
            app::NameTagSettings settings{
                request["tag"].get<std::string>(),
                request["enabled"].get<bool>()
            };
            std::string error;
            if (!settings.value.empty() && !app::valid_name_tag(settings.value, error)) {
                set_status(app::utf8_to_wide(error), true);
                return;
            }
            if (!app::save_name_tag(settings, error)) {
                set_status(L"Could not save the local name tag: " + app::utf8_to_wide(error), true);
                return;
            }
            g_name_tag = std::move(settings);
            if (g_proxy && g_proxy->is_running()) g_proxy->update_name(proxy_display_name());
            set_status(g_name_tag.enabled
                ? L"Tag enabled in the display name returned by supported proxied profile responses. It does not change your club tag."
                : L"Tag disabled in the proxied display name.");
        } else if (type == "stop_after_name") {
            if (!request.contains("enabled") || !request["enabled"].is_boolean()) return;
            const bool enabled = request["enabled"].get<bool>();
            std::string error;
            if (!app::save_stop_after_name(enabled, error)) {
                set_status(L"Could not save this switch: " + app::utf8_to_wide(error), true);
                return;
            }
            g_stop_after_name = enabled;
            set_status(enabled
                ? L"From the next start, the proxy turns off about 10 seconds after your name is applied."
                : L"The proxy stays on while you play and turns off when the game closes.");
        } else if (type == "profile_save") {
            save_profile(name);
        } else if (type == "profile_select") {
            select_profile(name);
        } else if (type == "profile_delete") {
            delete_profile(name);
        } else if (type == "activate") {
            activate_proxy(name);
        } else if (type == "deactivate") {
            deactivate_proxy();
        } else if (type == "recover") {
            if (!save_current_name(name, false)) return;
            restore_and_restart_game();
        } else if (type == "restart_game") {
            if (!save_current_name(name, false)) return;
            restart_game_keep_proxy();
        } else if (type == "install_certificate") {
            install_certificate();
        } else if (type == "remove_certificate") {
            remove_certificate();
        } else {
            app::log_line("WARN", "Ignored an unknown command from the HTML UI.");
        }
    } catch (const std::exception& error) {
        set_status(L"Could not process the user interface command.", true);
        app::log_line("ERROR", "Could not process a WebView command: " + std::string(error.what()));
    }
}

void resize_webview() {
    if (!g_webview_controller || !g_window) return;
    RECT bounds{};
    GetClientRect(g_window, &bounds);
    const HRESULT result = g_webview_controller->put_Bounds(bounds);
    if (FAILED(result)) app::log_line("ERROR", "Could not resize the HTML UI (HRESULT " + std::to_string(result) + ").");
}

HRESULT create_webview() {
    std::error_code ec;
    const auto data_path = app::app_dir() / L"WebView2";
    std::filesystem::create_directories(data_path, ec);
    if (ec) {
        set_status(L"Could not create the WebView2 data folder: " + app::utf8_to_wide(ec.message()), true);
        return HRESULT_FROM_WIN32(static_cast<DWORD>(ec.value()));
    }
    const HRESULT result = CreateCoreWebView2EnvironmentWithOptions(
        nullptr, data_path.c_str(), nullptr,
        Callback<ICoreWebView2CreateCoreWebView2EnvironmentCompletedHandler>(
            [](HRESULT environment_result, ICoreWebView2Environment* environment) -> HRESULT {
                if (FAILED(environment_result) || !environment) {
                    set_status(L"WebView2 could not start. Install the Microsoft Edge WebView2 Runtime.", true);
                    MessageBoxW(g_window, L"RL Name Spoofer needs the Microsoft Edge WebView2 Runtime to display its interface. Install that runtime, then start the app again.", L"WebView2 Runtime required", MB_OK | MB_ICONERROR);
                    app::log_line("ERROR", "WebView2 environment creation failed (HRESULT " + std::to_string(environment_result) + ").");
                    return environment_result;
                }
                g_webview_environment = environment;
                return environment->CreateCoreWebView2Controller(
                    g_window,
                    Callback<ICoreWebView2CreateCoreWebView2ControllerCompletedHandler>(
                        [](HRESULT controller_result, ICoreWebView2Controller* controller) -> HRESULT {
                            if (FAILED(controller_result) || !controller) {
                                set_status(L"Could not create the app window. Check the WebView2 Runtime installation.", true);
                                MessageBoxW(g_window, L"RL Name Spoofer could not create its WebView2 interface. Repair or reinstall the Microsoft Edge WebView2 Runtime.", L"Could not create the app interface", MB_OK | MB_ICONERROR);
                                app::log_line("ERROR", "WebView2 controller creation failed (HRESULT " + std::to_string(controller_result) + ").");
                                return controller_result;
                            }
                            g_webview_controller = controller;
                            const HRESULT view_result = controller->get_CoreWebView2(&g_webview);
                            if (FAILED(view_result) || !g_webview) {
                                set_status(L"Could not initialize the app interface.", true);
                                app::log_line("ERROR", "Could not get the WebView2 interface (HRESULT " + std::to_string(view_result) + ").");
                                return view_result;
                            }
                            const HRESULT message_result = g_webview->add_WebMessageReceived(
                                Callback<ICoreWebView2WebMessageReceivedEventHandler>(
                                    [](ICoreWebView2*, ICoreWebView2WebMessageReceivedEventArgs* args) -> HRESULT {
                                        handle_web_message(args);
                                        return S_OK;
                                    }).Get(),
                                &g_web_message_token);
                            if (FAILED(message_result)) {
                                set_status(L"Could not connect the app interface to the native app.", true);
                                app::log_line("ERROR", "Could not register the WebView message handler (HRESULT " + std::to_string(message_result) + ").");
                                return message_result;
                            }
                            resize_webview();
                            HRSRC resource = FindResourceW(g_instance, MAKEINTRESOURCEW(IDR_APP_HTML), RT_RCDATA);
                            if (!resource) {
                                set_status(L"The embedded HTML interface is missing from this executable.", true);
                                app::log_line("ERROR", "Could not locate the embedded HTML interface resource.");
                                return HRESULT_FROM_WIN32(GetLastError());
                            }
                            HGLOBAL loaded = LoadResource(g_instance, resource);
                            const DWORD size = SizeofResource(g_instance, resource);
                            const char* html = loaded ? static_cast<const char*>(LockResource(loaded)) : nullptr;
                            if (!html || size == 0) {
                                set_status(L"The embedded HTML interface could not be loaded.", true);
                                app::log_line("ERROR", "Could not load the embedded HTML interface resource.");
                                return E_FAIL;
                            }
                            const std::string source(html, size);
                            const std::wstring page = app::utf8_to_wide(source);
                            const HRESULT navigate_result = g_webview->NavigateToString(page.c_str());
                            if (FAILED(navigate_result)) {
                                set_status(L"Could not load the app interface.", true);
                                app::log_line("ERROR", "Could not load the embedded HTML interface (HRESULT " + std::to_string(navigate_result) + ").");
                            }
                            return navigate_result;
                        }).Get());
            }).Get());
    if (FAILED(result)) {
        set_status(L"WebView2 could not start. Install the Microsoft Edge WebView2 Runtime.", true);
        app::log_line("ERROR", "WebView2 initialization failed (HRESULT " + std::to_string(result) + ").");
    }
    return result;
}

LRESULT CALLBACK window_proc(HWND window, UINT message, WPARAM wparam, LPARAM lparam) {
    if (g_taskbar_created_message != 0 && message == g_taskbar_created_message) {
        // Explorer restarted and dropped the icon. Never leave a hidden window without one.
        if (!add_tray_icon() && !g_overlay_enabled && !IsWindowVisible(window)) show_main_window();
        return 0;
    }
    switch (message) {
    case WM_CREATE:
        g_window = window;
        if (FAILED(create_webview())) return -1;
        return 0;
    case WM_SIZE:
        resize_webview();
        return 0;
    case WM_SHOWWINDOW:
        // Lets the hidden page idle while playing.
        if (g_webview_controller) g_webview_controller->put_IsVisible(wparam ? TRUE : FALSE);
        break;
    case kTrayMessage:
        switch (LOWORD(lparam)) {
        case NIN_SELECT:
        case NIN_KEYSELECT:
        case NIN_BALLOONUSERCLICK:
            show_main_window();
            break;
        case WM_CONTEXTMENU:
            show_tray_menu();
            break;
        default:
            break;
        }
        return 0;
    case kShowWindowMessage:
        show_main_window();
        return 0;
    case WM_HOTKEY:
        if (wparam == kOverlayHotkeyId && g_overlay_enabled && !g_overlay_hotkey_capture) {
            if (IsWindowVisible(window) && !IsIconic(window)) {
                ShowWindow(window, SW_HIDE);
            } else {
                ShowWindow(window, SW_RESTORE);
                if (!SetWindowPos(window, HWND_TOPMOST, 0, 0, 0, 0,
                                  SWP_NOMOVE | SWP_NOSIZE | SWP_SHOWWINDOW)) {
                    const DWORD code = GetLastError();
                    set_status(L"Could not show the overlay window (Windows error " +
                               std::to_wstring(code) + L").", true);
                    return 0;
                }
                SetForegroundWindow(window);
                if (!ClipCursor(nullptr)) {
                    const DWORD code = GetLastError();
                    set_status(L"The overlay is visible, but Windows could not release the cursor clip (error " +
                               std::to_wstring(code) + L").", true);
                }
                BringWindowToTop(window);
                if (g_webview_controller) {
                    const HRESULT focus_result =
                        g_webview_controller->MoveFocus(COREWEBVIEW2_MOVE_FOCUS_REASON_PROGRAMMATIC);
                    if (FAILED(focus_result)) {
                        app::log_line("WARN", "Could not focus the overlay WebView (HRESULT " +
                                      std::to_string(focus_result) + ").");
                    }
                }
            }
            return 0;
        }
        break;
    case WM_GETMINMAXINFO: {
        auto* limits = reinterpret_cast<MINMAXINFO*>(lparam);
        limits->ptMinTrackSize.x = 650;
        limits->ptMinTrackSize.y = 560;
        return 0;
        }
    case kUpdateCheckCompleteMessage: {
        update::ReleaseInfo result;
        {
            std::lock_guard<std::mutex> lock(g_update_mutex);
            result = std::move(g_update_pending);
            g_update_pending = {};
        }
        g_update_info = std::move(result);
        g_update_check_running.store(false);
        const bool announce = g_update_check_announce.exchange(false);

        if (g_update_info.available) {
            app::log_line("INFO", "Update available: v" + g_update_info.latest_version +
                                  " (current v" + std::string(RLNAME_STUDIO_VERSION) + ").");
        } else if (!g_update_info.error.empty()) {
            app::log_line("WARN", "Update check failed: " + g_update_info.error);
            if (g_update_retries_left > 0 && SetTimer(window, kUpdateRetryTimer, kUpdateRetryMs, nullptr) != 0) --g_update_retries_left;
        } else {
            app::log_line("INFO", "Update check: up to date (v" + std::string(RLNAME_STUDIO_VERSION) + ").");
        }

        if (announce) {
            if (g_update_info.available) {
                set_status(L"Update available: v" + app::utf8_to_wide(g_update_info.latest_version) +
                           L". Use the banner to download it.");
            } else if (!g_update_info.error.empty()) {
                set_status(L"Could not check for updates: " + app::utf8_to_wide(g_update_info.error), true);
            } else {
                set_status(L"You're up to date (v" +
                           app::utf8_to_wide(std::string(RLNAME_STUDIO_VERSION)) + L").");
            }
        } else {
            publish_state();
        }
        return 0;
    }
    case WM_INPUT:
        note_controller_input(reinterpret_cast<HRAWINPUT>(lparam));
        return DefWindowProcW(window, message, wparam, lparam);
    case WM_DEVICECHANGE: // Several of these arrive for each controller that comes or goes.
        if (g_controller_tab_open) SetTimer(window, kControllerListTimer, 400, nullptr);
        return TRUE;
    case kControllerActionMessage: {
        const std::unique_ptr<std::string> error(reinterpret_cast<std::string*>(lparam));
        if (g_controller_thread.joinable()) g_controller_thread.join();
        g_controller_busy = false;
        if (!error->empty()) set_status(app::utf8_to_wide(*error), true);
        else set_status(wparam ? L"Controller connected." : L"Controller disconnected.");
        app::log_line("INFO", error->empty() ? (wparam ? "A controller was connected." : "A controller was disconnected.") : "Controller change failed: " + *error);
        publish_controller_status();
        return 0;
    }
    case kRestartCompleteMessage: {
        std::unique_ptr<RestartResult> result(reinterpret_cast<RestartResult*>(lparam));
        if (g_restart_thread.joinable()) g_restart_thread.join();
        g_restart_in_progress.store(false);
        const bool stop_if_failed = std::exchange(g_stop_proxy_if_start_fails, false);
        if (!result) {
            set_status(L"Restore & restart finished without a result. Check the app log.", true);
            return 0;
        }
        set_status(result->status, !result->error.empty());
        if (!result->error.empty()) {
            if (stop_if_failed) stop_proxy_after_failed_start();
            show_main_window();
            MessageBoxW(window, result->error.c_str(), L"Rocket League was not started", MB_OK | MB_ICONERROR);
        } else if (!g_restart_restores_proxy.load() && g_proxy && g_proxy->is_running()) {
            watch_game_start(g_restart_served_base.load(), g_restart_clicked_at);
        }
        return 0;
    }
    case WM_TIMER:
        if (wparam == kGameWatchTimer) {
            watch_for_game_exit();
            return 0;
        }
        if (wparam == kUpdateRetryTimer) {
            KillTimer(window, kUpdateRetryTimer);
            start_update_check(false);
            return 0;
        }
        if (wparam == kControllerListTimer) {
            KillTimer(window, kControllerListTimer);
            publish_controller_status();
            return 0;
        }
        if (wparam == kStopAfterNameTimer) {
            stop_after_name_if_quiet();
            return 0;
        }
        if (wparam == kRestartWatchTimer) {
            const ULONGLONG elapsed_ms = GetTickCount64() - g_restart_watch_started;
            const bool listening = g_proxy && g_proxy->is_running();
            const bool served = listening && g_proxy->served_request_count() > g_restart_watch_base;
            const bool expired = elapsed_ms > static_cast<ULONGLONG>(kRestartWatchLimitSeconds) * 1000;
            if (listening && !served && !expired) return 0;

            std::string error;
            if (!return_windows_proxy(error)) {
                set_status(L"Windows proxy settings could not be put back: " + app::utf8_to_wide(error) + L" Press Stop to retry.", true);
                return 0;
            }
            if (served) {
                const auto seconds = static_cast<unsigned long long>((elapsed_ms + 500) / 1000);
                app::log_line("INFO", "Rocket League asked for the name " + std::to_string(seconds) + " s after the start request; Windows proxy returned.");
                const std::wstring applied = L"Name applied after " + std::to_wstring(seconds) + L" s, and Windows proxy settings are back to normal. ";
                if (g_stop_after_name) {
                    g_stop_after_count = g_proxy->served_request_count();
                    g_stop_after_quiet_since = GetTickCount64();
                    if (SetTimer(window, kStopAfterNameTimer, 1000, nullptr) == 0) app::log_line("WARN", "Could not schedule stopping the proxy after the name change.");
                }
                set_status(applied + (g_stop_after_name
                    ? L"The app's own proxy stops in about 10 seconds."
                    : L"The app stays in the tray while you play."));
                if (!g_overlay_enabled && IsWindowVisible(window)) {
                    hide_to_tray(g_stop_after_name
                        ? L"Your name is applied. The proxy turns off in about 10 seconds."
                        : L"Your name is applied. The app waits here while you play and stops when the game closes.");
                }
            } else if (expired) {
                set_status(L"Rocket League has not asked for your name within 3 minutes, so Windows proxy settings were put back. Check that the game reached the main menu, then press Play again.", true);
            } else {
                publish_state();
            }
            return 0;
        }
        break;
    case WM_ENDSESSION:
        // Signing out or shutting down: no WM_CLOSE arrives, so return the setting here.
        if (wparam && g_settings.has_recovery_snapshot()) {
            std::string error;
            if (!g_settings.restore(error)) app::log_line("ERROR", "Could not restore Windows proxy settings at sign-out: " + error);
        }
        return 0;
    case WM_CLOSE: {
        // The close button must not cut off a running game; Quit in the tray menu still can.
        const bool quit = std::exchange(g_quit_requested, false);
        if (!quit && game_needs_proxy() &&
            hide_to_tray(L"Still running, because Rocket League needs it. Right-click this icon to quit.")) return 0;
        if (g_restart_in_progress.load()) {
            if (quit) show_main_window();
            set_status(L"Please wait for Rocket League to start before closing the app.", true);
            return 0;
        }
        if (g_restart_thread.joinable()) g_restart_thread.join();
        if (g_proxy && g_proxy->is_running() && find_game_pid() != 0) {
            // Rocket League reads the Windows proxy setting once at startup and keeps sending its
            // Epic traffic to this proxy until it restarts, even after the setting is restored.
            const int choice = MessageBoxW(window,
                L"Rocket League is running and keeps using this app's proxy until the game restarts.\n\n"
                L"If you close the app now, the game loses its Epic connection (friends, presence, account) until you restart Rocket League.\n\n"
                L"Close anyway?",
                L"Rocket League is still using the proxy", MB_YESNO | MB_ICONWARNING | MB_DEFBUTTON2);
            if (choice != IDYES) return 0;
        }
        if (g_proxy && g_proxy->is_running()) {
            deactivate_proxy();
            if (g_proxy->is_running() || g_settings.has_recovery_snapshot()) return 0;
        } else if (g_settings.has_recovery_snapshot()) {
            std::string error;
            if (!g_settings.restore(error)) {
                MessageBoxW(window,
                    (L"Windows proxy settings could not be restored: " + app::utf8_to_wide(error) + L"\n\nKeep this window open and use Restore & restart to retry. The recovery snapshot must be preserved.").c_str(),
                    L"Restore required", MB_OK | MB_ICONWARNING);
                return 0;
            }
        }
        if (g_webview_controller) g_webview_controller->Close();
        g_webview.Reset();
        g_webview_controller.Reset();
        g_webview_environment.Reset();
        DestroyWindow(window);
        return 0;
    }
    case WM_DESTROY:
        if (g_controller_thread.joinable()) g_controller_thread.join();
        remove_tray_icon();
        if (g_overlay_enabled) {
            UnregisterHotKey(window, kOverlayHotkeyId);
            g_overlay_enabled = false;
        }
        g_overlay_hotkey_capture = false;
        if (g_restart_thread.joinable()) g_restart_thread.join();
        {
            MSG completion{};
            while (PeekMessageW(&completion, window, kRestartCompleteMessage, kRestartCompleteMessage, PM_REMOVE)) {
                delete reinterpret_cast<RestartResult*>(completion.lParam);
            }
        }
        if (g_settings.has_recovery_snapshot()) {
            std::string error;
            if (!g_settings.restore(error)) {
                app::log_line("ERROR", "Could not restore Windows proxy settings while closing: " + error);
            }
        }
        if (g_proxy && g_proxy->is_running()) g_proxy->stop();
        if (g_webview_controller) g_webview_controller->Close();
        g_webview.Reset();
        g_webview_controller.Reset();
        g_webview_environment.Reset();
        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProcW(window, message, wparam, lparam);
}
}

int WINAPI wWinMain(HINSTANCE instance, HINSTANCE, PWSTR, int show_command) {
    // Elevated network-cut helper: does its job and exits before any UI or single-instance check.
    if (int helper_exit = 0; net_blip::run_helper_if_requested(GetCommandLineW(), helper_exit)) return helper_exit;
    if (int helper_exit = 0; game_controllers::run_helper_if_requested(GetCommandLineW(), helper_exit)) return helper_exit;
    // Windowless copy that puts the Windows proxy back if the app crashes while it is in use.
    if (proxy_guard::run_if_requested(GetCommandLineW())) return 0;
    const HRESULT com_result = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    if (FAILED(com_result)) {
        MessageBoxW(nullptr, L"Could not initialize Windows COM for the app interface.", L"RL Name Spoofer", MB_OK | MB_ICONERROR);
        return 1;
    }
    struct ComUninitializer {
        ~ComUninitializer() { CoUninitialize(); }
    } com_uninitializer;

    g_instance = instance;
    SetLastError(ERROR_SUCCESS);
    g_single_instance = CreateMutexW(nullptr, TRUE, L"Local\\RLNameStudioCpp_SingleInstance_v2");
    if (!g_single_instance || GetLastError() == ERROR_ALREADY_EXISTS) {
        // It may be hidden in the tray: bring it forward instead of only saying so.
        const HWND existing = FindWindowW(kClassName, nullptr);
        DWORD existing_pid = 0;
        if (existing) GetWindowThreadProcessId(existing, &existing_pid);
        if (existing_pid) AllowSetForegroundWindow(existing_pid);
        if (!existing || !PostMessageW(existing, kShowWindowMessage, 0, 0)) {
            MessageBoxW(nullptr, L"RL Name Spoofer is already running.", L"RL Name Spoofer", MB_OK | MB_ICONINFORMATION);
        }
        if (g_single_instance) CloseHandle(g_single_instance);
        return 0;
    }

    std::wstring runtime_error;
    const RuntimeSetupResult runtime_result = ensure_webview_runtime(runtime_error);
    if (runtime_result != RuntimeSetupResult::ready) {
        if (runtime_result == RuntimeSetupResult::failed) {
            if (runtime_error.empty()) runtime_error = L"WebView2 Runtime setup failed. Check your internet connection and the app log, then try again.";
            MessageBoxW(nullptr, runtime_error.c_str(), L"WebView2 Runtime setup failed", MB_OK | MB_ICONERROR);
        }
        ReleaseMutex(g_single_instance);
        CloseHandle(g_single_instance);
        g_single_instance = nullptr;
        return runtime_result == RuntimeSetupResult::cancelled ? 0 : 1;
    }

    OPENSSL_init_ssl(0, nullptr);
    g_display_name = app::load_display_name();
    g_selected_profile = app::load_selected_profile();
    g_name_tag = app::load_name_tag();
    g_stop_after_name = app::load_stop_after_name();
    g_controller_deadzones = app::load_controller_deadzones();
    g_overlay_hotkey = app::load_overlay_hotkey();
    g_profiles = app::load_name_profiles();
    g_certs = std::make_unique<CertificateManager>();
    g_proxy = std::make_unique<ProxyServer>(*g_certs);

    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.hInstance = instance;
    wc.lpfnWndProc = window_proc;
    wc.lpszClassName = kClassName;
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.hIcon = large_app_icon();
    wc.hIconSm = small_app_icon();
    wc.hbrBackground = CreateSolidBrush(RGB(9, 12, 21));
    if (!RegisterClassExW(&wc)) {
        MessageBoxW(nullptr, L"Could not register the application window class.", L"RL Name Spoofer", MB_OK | MB_ICONERROR);
        return 1;
    }

    g_window = CreateWindowExW(0, kClassName, L"RL Name Spoofer", WS_OVERLAPPEDWINDOW,
                               CW_USEDEFAULT, CW_USEDEFAULT, 1000, 880, nullptr, nullptr, instance, nullptr);
    if (!g_window) {
        MessageBoxW(nullptr, L"Could not create the application window.", L"RL Name Spoofer", MB_OK | MB_ICONERROR);
        return 1;
    }
    g_taskbar_created_message = RegisterWindowMessageW(L"TaskbarCreated");
    if (!add_tray_icon()) app::log_line("WARN", "The tray icon could not be added.");
    ShowWindow(g_window, show_command);
    UpdateWindow(g_window);

    if (g_settings.has_recovery_snapshot()) {
        std::string error;
        if (g_settings.recover_stale_snapshot(error)) set_status(L"Recovered previous proxy settings from the saved snapshot.");
        else set_status(L"RECOVERY NEEDED: " + app::utf8_to_wide(error) + L" Use Restore & restart.");
    }
    if (net_blip::leftover_rule_exists()) {
        const int choice = MessageBoxW(g_window,
            L"A temporary firewall block on Rocket League from an interrupted network cut is still in Windows Firewall, so the game can't go online.\n\nRemove it now? Windows will ask for administrator permission.",
            L"Leftover network block", MB_YESNO | MB_ICONWARNING | MB_DEFBUTTON1);
        if (choice == IDYES) {
            std::string error;
            if (net_blip::remove_leftover(g_window, error)) set_status(L"Removed the leftover Rocket League firewall block.");
            else set_status(L"Leftover firewall block not removed: " + app::utf8_to_wide(error), true);
        } else {
            set_status(L"Rocket League is still blocked by a leftover firewall rule named RLNameStudio-NetworkBlip.", true);
        }
    }

    MSG message{};
    while (GetMessageW(&message, nullptr, 0, 0) > 0) {
        TranslateMessage(&message);
        DispatchMessageW(&message);
    }
    if (g_settings.has_recovery_snapshot()) {
        std::string restore_error;
        if (!g_settings.restore(restore_error)) {
            app::log_line("ERROR", "Final shutdown proxy restore failed: " + restore_error);
        }
    }
    if (g_proxy && g_proxy->is_running()) g_proxy->stop();
    if (g_single_instance) { ReleaseMutex(g_single_instance); CloseHandle(g_single_instance); }
    return (int)message.wParam;
}
