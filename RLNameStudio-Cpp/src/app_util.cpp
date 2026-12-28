#include "app_util.h"
#include <windows.h>
#include <nlohmann/json.hpp>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <sstream>
#include <vector>
#include <cstdlib>
#include <algorithm>
#include <cmath>
#include <ctime>
#include <iomanip>

namespace {
std::mutex g_log_mutex;

using Json = nlohmann::json;

std::filesystem::path local_app_data() {
    wchar_t* raw = nullptr;
    size_t length = 0;
    if (_wdupenv_s(&raw, &length, L"APPDATA") == 0 && raw != nullptr) {
        std::wstring value(raw);
        free(raw);
        if (!value.empty()) return std::filesystem::path(value);
    }

    return std::filesystem::temp_directory_path();
}

Json read_config(std::string& error) {
    const auto path = app::config_path();
    std::error_code ec;
    const bool exists = std::filesystem::exists(path, ec);
    if (ec) {
        error = ec.message();
        return {};
    }
    if (!exists) {
        error.clear();
        return Json::object();
    }
    std::ifstream in(path, std::ios::binary);
    if (!in) {
        error = "Could not open the config file.";
        return {};
    }
    try {
        Json value;
        in >> value;
        if (!value.is_object()) {
            error = "The config file must contain a JSON object.";
            return {};
        }
        error.clear();
        return value;
    } catch (const std::exception& e) {
        error = e.what();
        return {};
    }
}

bool write_config(const Json& value, std::string& error) {
    try {
        const auto path = app::config_path();
        const std::filesystem::path temp = path.wstring() + L".tmp";
        {
            std::ofstream out(temp, std::ios::binary | std::ios::trunc);
            if (!out) { error = "Could not write the temporary config file."; return false; }
            out << value.dump(2) << "\n";
            out.flush();
            if (!out) { error = "Writing the config file failed."; return false; }
        }
        if (!MoveFileExW(temp.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
            error = "Could not atomically replace config.json (Windows error " + std::to_string(GetLastError()) + ").";
            DeleteFileW(temp.c_str());
            return false;
        }
        error.clear();
        return true;
    } catch (const std::exception& e) { error = e.what(); return false; }
}

std::vector<std::string> read_profiles(const Json& value) {
    std::vector<std::string> profiles;
    if (!value.contains("profiles") || !value["profiles"].is_array()) return profiles;
    for (const auto& item : value["profiles"]) {
        if (!item.is_string()) continue;
        const auto name = item.get<std::string>();
        std::string reason;
        if (app::valid_display_name(name, reason) &&
            std::find(profiles.begin(), profiles.end(), name) == profiles.end()) {
            profiles.push_back(name);
        }
    }
    return profiles;
}

Json profiles_json(const std::vector<std::string>& profiles) {
    return profiles;
}

bool valid_overlay_virtual_key(std::uint32_t key) {
    return key >= 1 && key <= 255 &&
        key != VK_SHIFT && key != VK_CONTROL && key != VK_MENU &&
        key != VK_LSHIFT && key != VK_RSHIFT &&
        key != VK_LCONTROL && key != VK_RCONTROL &&
        key != VK_LMENU && key != VK_RMENU;
}
}

namespace app {
std::filesystem::path app_dir() {
    auto path = local_app_data() / L"RLNameStudioCpp";
    std::error_code ec;
    std::filesystem::create_directories(path, ec);
    return path;
}
std::filesystem::path config_path() { return app_dir() / L"config.json"; }
std::filesystem::path log_path() { return app_dir() / L"app.log"; }
std::filesystem::path network_log_path() { return app_dir() / L"network.log"; }
std::filesystem::path recovery_path() { return app_dir() / L"proxy_recovery.json"; }

std::wstring utf8_to_wide(const std::string& text) {
    if (text.empty()) return {};
    int needed = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, text.data(), (int)text.size(), nullptr, 0);
    if (needed <= 0) return {};
    std::wstring out((size_t)needed, L'\0');
    MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, text.data(), (int)text.size(), out.data(), needed);
    return out;
}
std::string wide_to_utf8(const std::wstring& text) {
    if (text.empty()) return {};
    int needed = WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, text.data(), (int)text.size(), nullptr, 0, nullptr, nullptr);
    if (needed <= 0) return {};
    std::string out((size_t)needed, '\0');
    WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, text.data(), (int)text.size(), out.data(), needed, nullptr, nullptr);
    return out;
}

size_t utf8_codepoint_count(const std::string& text) {
    size_t count = 0;
    for (unsigned char c : text) {
        if ((c & 0xC0) != 0x80) ++count;
    }
    return count;
}

bool valid_display_name(const std::string& name, std::string& reason) {
    if (name.empty()) { reason = "Enter a display name."; return false; }
    if (name.find_first_not_of(" \t\r\n") == std::string::npos) { reason = "The display name cannot contain only spaces."; return false; }
    if (utf8_codepoint_count(name) > 32) { reason = "The display name must be 32 characters or fewer."; return false; }
    if (name.find('\r') != std::string::npos || name.find('\n') != std::string::npos || name.find('\0') != std::string::npos) {
        reason = "The display name cannot contain line breaks or NUL characters."; return false;
    }
    // Reject malformed UTF-8 instead of saving a value that can corrupt JSON.
    if (utf8_to_wide(name).empty()) { reason = "The display name is not valid UTF-8."; return false; }
    reason.clear();
    return true;
}

bool valid_name_tag(const std::string& tag, std::string& reason) {
    if (tag.empty()) {
        reason = "Enter a tag.";
        return false;
    }
    if (tag.size() > 8) {
        reason = "The tag must be 8 characters or fewer.";
        return false;
    }
    if (!std::all_of(tag.begin(), tag.end(), [](unsigned char c) {
            return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
                (c >= '0' && c <= '9') || c == '_' || c == '-';
        })) {
        reason = "Use only A-Z, 0-9, underscore, or hyphen in the tag.";
        return false;
    }
    reason.clear();
    return true;
}

std::string load_display_name() {
    try {
        std::string error;
        Json value = read_config(error);
        if (!error.empty()) {
            log_line("WARN", "Could not read config.json; using the default name: " + error);
            return "RL Name Studio";
        }
        if (value.contains("display_name") && value["display_name"].is_string()) {
            auto name = value["display_name"].get<std::string>();
            std::string reason;
            if (valid_display_name(name, reason)) return name;
        }
    } catch (const std::exception& e) {
        log_line("WARN", "Could not read config.json; using the default name: " + std::string(e.what()));
    }
    return "RL Name Studio";
}

NameTagSettings load_name_tag() {
    std::string error;
    const Json value = read_config(error);
    if (!error.empty()) {
        log_line("WARN", "Could not read the local name tag settings: " + error);
        return {};
    }
    NameTagSettings settings;
    if (value.contains("name_tag") && value["name_tag"].is_string()) {
        settings.value = value["name_tag"].get<std::string>();
    }
    if (value.contains("name_tag_enabled") && value["name_tag_enabled"].is_boolean()) {
        settings.enabled = value["name_tag_enabled"].get<bool>();
    }
    std::string validation_error;
    if (!settings.value.empty() && !valid_name_tag(settings.value, validation_error)) {
        log_line("WARN", "Ignoring invalid local name tag settings: " + validation_error);
        return {};
    }
    if (settings.enabled && settings.value.empty()) {
        log_line("WARN", "Ignoring enabled local name tag settings without a tag value.");
        return {};
    }
    return settings;
}

bool save_name_tag(const NameTagSettings& settings, std::string& error) {
    if (!settings.value.empty() && !valid_name_tag(settings.value, error)) return false;
    if (settings.enabled && settings.value.empty()) {
        error = "Enter a tag before enabling it.";
        return false;
    }
    Json value = read_config(error);
    if (!error.empty()) return false;
    value["name_tag"] = settings.value;
    value["name_tag_enabled"] = settings.enabled;
    return write_config(value, error);
}

bool load_stop_after_name() {
    std::string error;
    const Json value = read_config(error);
    return error.empty() && value.contains("stop_after_name") && value["stop_after_name"].is_boolean() && value["stop_after_name"].get<bool>();
}

bool save_stop_after_name(bool enabled, std::string& error) {
    Json value = read_config(error);
    if (!error.empty()) return false;
    value["stop_after_name"] = enabled;
    return write_config(value, error);
}

std::string load_game_store() {
    std::string error;
    const Json value = read_config(error);
    return error.empty() && value.contains("game_store") && value["game_store"].is_string() ? value["game_store"].get<std::string>() : "auto";
}

bool save_game_store(const std::string& store, std::string& error) {
    Json value = read_config(error);
    if (!error.empty()) return false;
    value["game_store"] = store;
    return write_config(value, error);
}

ControllerDeadzoneSettings load_controller_deadzones() {
    std::string error;
    const Json value = read_config(error);
    if (!error.empty()) {
        log_line("WARN", "Could not read the controller deadzone settings: " + error);
        return {};
    }
    ControllerDeadzoneSettings settings;
    if (!value.contains("controller_deadzones") || !value["controller_deadzones"].is_object()) return settings;
    const auto& stored = value["controller_deadzones"];
    const auto read = [&stored](const char* key, double fallback) {
        if (!stored.contains(key) || !stored[key].is_number()) return fallback;
        const double candidate = stored[key].get<double>();
        return std::isfinite(candidate) && candidate >= 0.0 && candidate <= 0.3 ? candidate : fallback;
    };
    settings.left = read("left", settings.left);
    settings.right = read("right", settings.right);
    if (stored.contains("enabled") && stored["enabled"].is_boolean()) settings.enabled = stored["enabled"].get<bool>();
    return settings;
}

bool save_controller_deadzones(const ControllerDeadzoneSettings& settings, std::string& error) {
    const auto valid = [](double value) {
        return std::isfinite(value) && value >= 0.0 && value <= 0.3;
    };
    if (!valid(settings.left) || !valid(settings.right)) {
        error = "Controller deadzones must be between 0.00 and 0.30.";
        return false;
    }
    Json value = read_config(error);
    if (!error.empty()) return false;
    value["controller_deadzones"] = {
        {"left", settings.left},
        {"right", settings.right},
        {"enabled", settings.enabled}
    };
    return write_config(value, error);
}

OverlayHotkeySettings load_overlay_hotkey() {
    std::string error;
    const Json value = read_config(error);
    if (!error.empty()) {
        log_line("WARN", "Could not read the overlay hotkey setting: " + error);
        return {};
    }
    if (!value.contains("overlay_hotkey") || !value["overlay_hotkey"].is_number_integer()) {
        return {};
    }
    const auto& stored = value["overlay_hotkey"];
    if (stored.is_number_unsigned()) {
        const auto key = stored.get<std::uint64_t>();
        if (key > 255 || !valid_overlay_virtual_key(static_cast<std::uint32_t>(key))) {
            log_line("WARN", "Ignoring invalid overlay hotkey setting.");
            return {};
        }
        return {static_cast<std::uint32_t>(key)};
    }
    const auto key = stored.get<std::int64_t>();
    if (key < 0 || key > 255 || !valid_overlay_virtual_key(static_cast<std::uint32_t>(key))) {
        log_line("WARN", "Ignoring invalid overlay hotkey setting.");
        return {};
    }
    return {static_cast<std::uint32_t>(key)};
}

bool save_overlay_hotkey(const OverlayHotkeySettings& settings, std::string& error) {
    const auto key = settings.virtual_key;
    if (!valid_overlay_virtual_key(key)) {
        error = "Choose a regular keyboard key for the overlay hotkey.";
        return false;
    }
    Json value = read_config(error);
    if (!error.empty()) return false;
    value["overlay_hotkey"] = key;
    return write_config(value, error);
}

std::string load_selected_profile() {
    std::string error;
    Json value = read_config(error);
    if (!error.empty()) {
        log_line("WARN", "Could not read the selected name profile: " + error);
        return {};
    }
    if (!value.contains("selected_profile") || !value["selected_profile"].is_string() ||
        !value.contains("display_name") || !value["display_name"].is_string()) return {};
    const auto selected = value["selected_profile"].get<std::string>();
    const auto profiles = read_profiles(value);
    const auto active_name = value["display_name"].get<std::string>();
    return active_name == selected && std::find(profiles.begin(), profiles.end(), selected) != profiles.end()
        ? selected : std::string();
}

bool save_display_name(const std::string& name, std::string& error) {
    std::string reason;
    if (!valid_display_name(name, reason)) { error = reason; return false; }
    Json value = read_config(error);
    if (!error.empty()) return false;
    value["display_name"] = name;
    const auto profiles = read_profiles(value);
    value["selected_profile"] = std::find(profiles.begin(), profiles.end(), name) != profiles.end()
        ? name : std::string();
    return write_config(value, error);
}

std::vector<std::string> load_name_profiles() {
    std::string error;
    Json value = read_config(error);
    if (!error.empty()) {
        log_line("WARN", "Could not read name profiles: " + error);
        return {};
    }
    return read_profiles(value);
}

bool save_name_profile(const std::string& name, std::string& error) {
    std::string reason;
    if (!valid_display_name(name, reason)) { error = reason; return false; }
    Json value = read_config(error);
    if (!error.empty()) return false;
    auto profiles = read_profiles(value);
    if (std::find(profiles.begin(), profiles.end(), name) == profiles.end()) profiles.push_back(name);
    value["profiles"] = profiles_json(profiles);
    value["display_name"] = name;
    value["selected_profile"] = name;
    return write_config(value, error);
}

bool select_name_profile(const std::string& name, std::string& error) {
    Json value = read_config(error);
    if (!error.empty()) return false;
    const auto profiles = read_profiles(value);
    if (std::find(profiles.begin(), profiles.end(), name) == profiles.end()) {
        error = "That saved name could not be found.";
        return false;
    }
    value["display_name"] = name;
    value["selected_profile"] = name;
    return write_config(value, error);
}

bool delete_name_profile(const std::string& name, std::string& error) {
    Json value = read_config(error);
    if (!error.empty()) return false;
    auto profiles = read_profiles(value);
    const auto profile = std::find(profiles.begin(), profiles.end(), name);
    if (profile == profiles.end()) {
        error = "That saved name could not be found.";
        return false;
    }
    profiles.erase(profile);
    value["profiles"] = profiles_json(profiles);
    if (value.contains("selected_profile") && value["selected_profile"].is_string() &&
        value["selected_profile"].get<std::string>() == name) value["selected_profile"] = "";
    return write_config(value, error);
}

namespace {
// Keeps each log bounded: past the limit the file becomes <name>.1 (replacing the previous one).
// Caller holds g_log_mutex.
void rotate_if_large(const std::filesystem::path& path, std::uintmax_t limit) {
    std::error_code ec;
    const auto size = std::filesystem::file_size(path, ec);
    if (ec || size < limit) return;
    std::filesystem::path rotated = path;
    rotated += L".1";
    MoveFileExW(path.c_str(), rotated.c_str(), MOVEFILE_REPLACE_EXISTING);
}
constexpr std::uintmax_t kMaxLogBytes = 4ull * 1024 * 1024;
}

void log_line(std::string_view level, std::string_view message) {
    std::lock_guard guard(g_log_mutex);
    rotate_if_large(log_path(), kMaxLogBytes);
    SYSTEMTIME st{};
    GetLocalTime(&st);
    std::ofstream out(log_path(), std::ios::app | std::ios::binary);
    if (out) {
        out << '[' << st.wYear << '-' << st.wMonth << '-' << st.wDay << ' '
            << st.wHour << ':' << st.wMinute << ':' << st.wSecond << "] ["
            << level << "] " << message << "\n";
    }
}

namespace {
std::string log_field(std::string_view value) {
    std::string safe(value);
    std::replace(safe.begin(), safe.end(), '\t', ' ');
    std::replace(safe.begin(), safe.end(), '\r', ' ');
    std::replace(safe.begin(), safe.end(), '\n', ' ');
    return safe;
}
}

void log_network_activity(std::uint64_t timestamp_ms, std::string_view host,
                          std::string_view route, std::string_view result,
                          std::uint64_t duration_ms, std::string_view detail) {
    const std::time_t seconds = static_cast<std::time_t>(timestamp_ms / 1000);
    std::tm local_time{};
    localtime_s(&local_time, &seconds);
    bool failed = false;
    {
        std::lock_guard guard(g_log_mutex);
        rotate_if_large(network_log_path(), kMaxLogBytes);
        std::ofstream out(network_log_path(), std::ios::app | std::ios::binary);
        if (!out) {
            failed = true;
        } else {
            out << std::put_time(&local_time, "%Y-%m-%d %H:%M:%S") << '.'
                << std::setw(3) << std::setfill('0') << (timestamp_ms % 1000) << std::setfill(' ') << '\t'
                << log_field(host) << '\t' << log_field(route) << '\t' << log_field(result) << '\t'
                << duration_ms << " ms\t" << log_field(detail) << "\n";
            failed = !out;
        }
    }
    if (failed) log_line("ERROR", "Could not write a proxy activity event to network.log.");
}

bool export_logs(const std::filesystem::path& destination, std::string& error) {
    std::lock_guard guard(g_log_mutex);
    for (const auto& source : {log_path(), network_log_path()}) {
        if (_wcsicmp(source.lexically_normal().c_str(), destination.lexically_normal().c_str()) == 0) {
            error = "Choose a separate destination; an app log cannot be used as its own export file.";
            return false;
        }
    }
    std::ofstream output(destination, std::ios::binary | std::ios::trunc);
    if (!output) {
        error = "Could not create the selected log export file.";
        return false;
    }
    output << "\xEF\xBB\xBF"
           << "RL Name Studio log export\n"
           << "Operational log and proxy connection metadata. HTTP headers and payloads are not recorded.\n\n"
           << "=== Application log ===\n";
    for (const auto& source : {log_path(), network_log_path()}) {
        if (source == network_log_path()) output << "\n=== Proxy connection activity ===\n";
        std::error_code ec;
        if (!std::filesystem::exists(source, ec)) {
            if (ec) {
                error = "Could not inspect a source log: " + ec.message();
                output.close();
                return false;
            }
            continue;
        }
        std::ifstream input(source, std::ios::binary);
        if (!input) {
            error = "Could not read a source log for export.";
            output.close();
            return false;
        }
        output << input.rdbuf();
        if (input.bad() || !output) {
            error = "Reading or writing the log export failed.";
            output.close();
            return false;
        }
    }
    output.flush();
    if (!output) {
        error = "Could not finish writing the log export.";
        return false;
    }
    error.clear();
    return true;
}
}
