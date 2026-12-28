#pragma once

#include <filesystem>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace app {
struct NameTagSettings {
    std::string value;
    bool enabled = false;
};

struct ControllerDeadzoneSettings { // 0 leaves that stick to the setting inside the game.
    double left = 0.0;
    double right = 0.0;
    bool enabled = true; // Off keeps the values but uses neither of them.
};

struct OverlayHotkeySettings {
    std::uint32_t virtual_key = 0x24;
};

std::filesystem::path app_dir();
std::filesystem::path config_path();
std::filesystem::path log_path();
std::filesystem::path network_log_path();
std::filesystem::path recovery_path();
std::string load_display_name();
NameTagSettings load_name_tag();
bool save_name_tag(const NameTagSettings& settings, std::string& error);
bool load_stop_after_name();
bool save_stop_after_name(bool enabled, std::string& error);
std::string load_game_store(); // "auto", "epic" or "steam".
bool save_game_store(const std::string& store, std::string& error);
ControllerDeadzoneSettings load_controller_deadzones();
bool save_controller_deadzones(const ControllerDeadzoneSettings& settings, std::string& error);
OverlayHotkeySettings load_overlay_hotkey();
bool save_overlay_hotkey(const OverlayHotkeySettings& settings, std::string& error);
std::string load_selected_profile();
bool save_display_name(const std::string& name, std::string& error);
std::vector<std::string> load_name_profiles();
bool save_name_profile(const std::string& name, std::string& error);
bool select_name_profile(const std::string& name, std::string& error);
bool delete_name_profile(const std::string& name, std::string& error);
void log_line(std::string_view level, std::string_view message);
void log_network_activity(std::uint64_t timestamp_ms, std::string_view host,
                          std::string_view route, std::string_view result,
                          std::uint64_t duration_ms, std::string_view detail);
bool export_logs(const std::filesystem::path& destination, std::string& error);
std::wstring utf8_to_wide(const std::string& text);
std::string wide_to_utf8(const std::wstring& text);
size_t utf8_codepoint_count(const std::string& text);
bool valid_display_name(const std::string& name, std::string& reason);
bool valid_name_tag(const std::string& tag, std::string& reason);
}
