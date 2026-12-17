#include "game_settings.h"

#include "app_util.h"

#include <windows.h>
#include <shlobj.h>
#include <tlhelp32.h>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <array>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <sstream>
#include <string_view>

namespace {
using Json = nlohmann::json;
constexpr std::string_view kInputSection = "[TAGame.PlayerInput_TA]";
constexpr std::string_view kDeadzoneKey = "GamepadDeadzone";
constexpr std::size_t kMaximumConfigBytes = 2 * 1024 * 1024;

std::filesystem::path deadzone_backup_path() {
    return app::app_dir() / L"game_deadzone_backup.json";
}

bool game_is_running(std::string& error) {
    HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snapshot == INVALID_HANDLE_VALUE) {
        error = "Could not check whether Rocket League is running (Windows error " +
            std::to_string(GetLastError()) + ").";
        return false;
    }

    PROCESSENTRY32W entry{};
    entry.dwSize = sizeof(entry);
    if (!Process32FirstW(snapshot, &entry)) {
        const DWORD code = GetLastError();
        CloseHandle(snapshot);
        error = "Could not enumerate running processes (Windows error " + std::to_string(code) + ").";
        return false;
    }

    bool running = false;
    do {
        if (_wcsicmp(entry.szExeFile, L"RocketLeague.exe") == 0) {
            running = true;
            break;
        }
    } while (Process32NextW(snapshot, &entry));

    const DWORD code = GetLastError();
    CloseHandle(snapshot);
    if (!running && code != ERROR_NO_MORE_FILES) {
        error = "Could not finish checking running processes (Windows error " + std::to_string(code) + ").";
        return false;
    }
    error.clear();
    return running;
}

bool rocket_league_input_path(std::filesystem::path& path, std::string& error) {
    PWSTR documents = nullptr;
    const HRESULT result = SHGetKnownFolderPath(FOLDERID_Documents, KF_FLAG_DEFAULT, nullptr, &documents);
    if (FAILED(result) || !documents) {
        error = "Could not locate the current user's Documents folder (HRESULT " +
            std::to_string(static_cast<unsigned long>(result)) + ").";
        CoTaskMemFree(documents);
        return false;
    }

    path = std::filesystem::path(documents) / L"My Games" / L"Rocket League" /
        L"TAGame" / L"Config" / L"TAInput.ini";
    CoTaskMemFree(documents);

    std::error_code ec;
    if (!std::filesystem::is_regular_file(path, ec) || ec) {
        error = "Rocket League's TAInput.ini was not found in the current user's Documents folder.";
        return false;
    }
    error.clear();
    return true;
}

bool read_file(const std::filesystem::path& path, std::string& contents, std::string& error) {
    std::error_code ec;
    const auto size = std::filesystem::file_size(path, ec);
    if (ec || size > kMaximumConfigBytes) {
        error = ec ? "Could not inspect TAInput.ini: " + ec.message()
                   : "TAInput.ini is unexpectedly large; no changes were made.";
        return false;
    }
    std::ifstream input(path, std::ios::binary);
    if (!input) {
        error = "Could not open Rocket League's TAInput.ini.";
        return false;
    }
    contents.assign(std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>());
    if (input.bad()) {
        error = "Could not read Rocket League's TAInput.ini.";
        return false;
    }
    if (contents.size() != size || contents.find('\0') != std::string::npos) {
        error = "TAInput.ini has an unsupported encoding or changed while it was being read.";
        return false;
    }
    error.clear();
    return true;
}

std::string trim_ascii(std::string_view value) {
    const auto first = value.find_first_not_of(" \t\r\n");
    if (first == std::string_view::npos) return {};
    const auto last = value.find_last_not_of(" \t\r\n");
    return std::string(value.substr(first, last - first + 1));
}

bool replace_deadzone(std::string_view contents, const std::string& replacement,
                      std::string& updated, std::string& old_value, std::string& error) {
    std::size_t position = 0;
    std::size_t setting_start = std::string_view::npos;
    std::size_t setting_end = std::string_view::npos;
    std::size_t value_start = std::string_view::npos;
    std::size_t value_end = std::string_view::npos;
    bool in_section = false;
    unsigned int matches = 0;

    while (position < contents.size()) {
        const std::size_t line_end = contents.find('\n', position);
        const std::size_t raw_end = line_end == std::string_view::npos ? contents.size() : line_end;
        std::size_t text_end = raw_end;
        if (text_end > position && contents[text_end - 1] == '\r') --text_end;
        const std::string_view line = contents.substr(position, text_end - position);
        const std::string trimmed = trim_ascii(line);

        if (!trimmed.empty() && trimmed.front() == '[') {
            in_section = trimmed == kInputSection;
        } else if (in_section) {
            const std::size_t equals = line.find('=');
            if (equals != std::string_view::npos &&
                trim_ascii(line.substr(0, equals)) == kDeadzoneKey) {
                ++matches;
                if (matches == 1) {
                    setting_start = position;
                    setting_end = raw_end;
                    std::size_t value_begin = position + equals + 1;
                    while (value_begin < text_end && (contents[value_begin] == ' ' || contents[value_begin] == '\t')) {
                        ++value_begin;
                    }
                    std::size_t value_finish = text_end;
                    while (value_finish > value_begin && (contents[value_finish - 1] == ' ' || contents[value_finish - 1] == '\t')) {
                        --value_finish;
                    }
                    value_start = value_begin;
                    value_end = value_finish;
                    old_value = trim_ascii(contents.substr(value_start, value_end - value_start));
                }
            }
        }

        if (line_end == std::string_view::npos) break;
        position = line_end + 1;
    }

    if (matches != 1) {
        error = matches == 0
            ? "GamepadDeadzone was not found in Rocket League's input settings section."
            : "TAInput.ini contains multiple GamepadDeadzone settings in the target section; no changes were made.";
        return false;
    }
    if (old_value.empty()) {
        error = "Rocket League's GamepadDeadzone setting is empty; no changes were made.";
        return false;
    }

    updated.assign(contents);
    updated.replace(value_start, value_end - value_start, replacement);
    error.clear();
    return true;
}

bool atomic_write(const std::filesystem::path& path, const std::string& contents, std::string& error) {
    auto temporary = path;
    temporary += L".rlname-studio.tmp";
    {
        std::ofstream output(temporary, std::ios::binary | std::ios::trunc);
        if (!output || !output.write(contents.data(), static_cast<std::streamsize>(contents.size()))) {
            std::error_code ignored;
            std::filesystem::remove(temporary, ignored);
            error = "Could not write the temporary Rocket League settings file.";
            return false;
        }
        output.flush();
        if (!output) {
            std::error_code ignored;
            std::filesystem::remove(temporary, ignored);
            error = "Could not flush the temporary Rocket League settings file.";
            return false;
        }
    }
    if (!MoveFileExW(temporary.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        const DWORD code = GetLastError();
        DeleteFileW(temporary.c_str());
        error = "Could not safely replace TAInput.ini (Windows error " + std::to_string(code) + ").";
        return false;
    }
    error.clear();
    return true;
}

bool write_backup(const Json& backup, std::string& error) {
    const auto path = deadzone_backup_path();
    const auto temporary = path.wstring() + L".tmp";
    {
        std::ofstream output(temporary, std::ios::binary | std::ios::trunc);
        if (!output || !(output << backup.dump(2) << '\n')) {
            DeleteFileW(temporary.c_str());
            error = "Could not save the original Rocket League deadzone for restoration.";
            return false;
        }
        output.flush();
        if (!output) {
            DeleteFileW(temporary.c_str());
            error = "Could not flush the Rocket League deadzone backup.";
            return false;
        }
    }
    if (!MoveFileExW(temporary.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        const DWORD code = GetLastError();
        DeleteFileW(temporary.c_str());
        error = "Could not save the Rocket League deadzone backup (Windows error " + std::to_string(code) + ").";
        return false;
    }
    error.clear();
    return true;
}

bool read_backup(Json& backup, std::string& error) {
    std::ifstream input(deadzone_backup_path(), std::ios::binary);
    if (!input) {
        error = "There is no saved original Rocket League deadzone to restore.";
        return false;
    }
    try {
        input >> backup;
        if (!backup.is_object() || !backup.contains("path") || !backup["path"].is_string() ||
            !backup.contains("original") || !backup["original"].is_string() ||
            !backup.contains("applied") || !backup["applied"].is_array()) {
            error = "The saved Rocket League deadzone backup is invalid.";
            return false;
        }
    } catch (const std::exception& exception) {
        error = "Could not read the Rocket League deadzone backup: " + std::string(exception.what());
        return false;
    }
    error.clear();
    return true;
}

bool same_path(const std::string& saved_path, const std::filesystem::path& current_path) {
    const std::wstring saved = app::utf8_to_wide(saved_path);
    return !saved.empty() && _wcsicmp(std::filesystem::path(saved).lexically_normal().c_str(),
                                      current_path.lexically_normal().c_str()) == 0;
}
}

namespace game_settings {
bool apply_controller_deadzone(double deadzone, std::string& error) {
    if (!std::isfinite(deadzone) || deadzone < 0.0 || deadzone > 0.3) {
        error = "Controller deadzone must be between 0.00 and 0.30.";
        return false;
    }

    const bool running = game_is_running(error);
    if (!error.empty()) return false;
    if (running) {
        error = "Close Rocket League before applying its controller deadzone. Restart the game after applying.";
        return false;
    }

    std::filesystem::path path;
    if (!rocket_league_input_path(path, error)) return false;
    std::string contents;
    if (!read_file(path, contents, error)) return false;

    std::ostringstream value;
    value << std::fixed << std::setprecision(2) << deadzone;
    std::string updated;
    std::string current_value;
    if (!replace_deadzone(contents, value.str(), updated, current_value, error)) return false;

    Json backup;
    std::string backup_error;
    if (!read_backup(backup, backup_error)) {
        if (std::filesystem::exists(deadzone_backup_path())) {
            error = backup_error;
            return false;
        }
        backup = {
            {"path", app::wide_to_utf8(path.wstring())},
            {"original", current_value},
            {"applied", Json::array()}
        };
    } else if (!same_path(backup.value("path", std::string()), path)) {
        error = "The saved deadzone backup belongs to a different Rocket League config path; restore it there before applying here.";
        return false;
    }
    if (backup["original"] == current_value) {
        backup["applied"].push_back(value.str());
    } else if (std::find(backup["applied"].begin(), backup["applied"].end(), Json(value.str())) == backup["applied"].end()) {
        backup["applied"].push_back(value.str());
    }
    if (!write_backup(backup, error)) return false;
    if (!atomic_write(path, updated, error)) return false;
    error.clear();
    return true;
}

bool restore_controller_deadzone(std::string& error) {
    const bool running = game_is_running(error);
    if (!error.empty()) return false;
    if (running) {
        error = "Close Rocket League before restoring its original controller deadzone.";
        return false;
    }

    Json backup;
    if (!read_backup(backup, error)) return false;
    std::filesystem::path path;
    if (!rocket_league_input_path(path, error)) return false;
    if (!same_path(backup.value("path", std::string()), path)) {
        error = "The saved deadzone backup belongs to a different Rocket League config path.";
        return false;
    }

    std::string contents;
    if (!read_file(path, contents, error)) return false;
    std::string updated;
    std::string current_value;
    const std::string original = backup["original"].get<std::string>();
    if (!replace_deadzone(contents, original, updated, current_value, error)) return false;
    bool is_known_value = current_value == original;
    for (const auto& value : backup["applied"]) {
        if (value.is_string() && value.get<std::string>() == current_value) {
            is_known_value = true;
            break;
        }
    }
    if (!is_known_value) {
        error = "GamepadDeadzone changed outside this app after it was applied. The current value was left untouched.";
        return false;
    }
    if (current_value != original && !atomic_write(path, updated, error)) return false;
    error.clear();
    return true;
}
}
