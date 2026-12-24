#include "game_deadzones.h"

#include <windows.h>
#include <shlobj.h>
#include <algorithm>
#include <cmath>
#include <cctype>
#include <fstream>
#include <iterator>
#include <string_view>
#include <vector>

namespace {
constexpr std::string_view kSection = "[TAGame.PlayerInput_TA]";

std::string lower(std::string_view text) {
    std::string result(text);
    std::transform(result.begin(), result.end(), result.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return result;
}

// Lower-case, without any white space, so that spacing in the file does not matter.
std::string compact(std::string_view text) {
    std::string result = lower(text);
    std::erase_if(result, [](unsigned char c) { return std::isspace(c) != 0; });
    return result;
}

std::string field(const std::string& line, std::string_view name) {
    for (const char before : {'(', ','}) {
        const auto start = line.find(before + std::string(name) + "=");
        if (start == std::string::npos) continue;
        const auto value = start + name.size() + 2;
        return line.substr(value, line.find_first_of(",)", value) - value);
    }
    return {};
}

std::string number(double value) {
    const int hundredths = static_cast<int>(std::lround(value * 100));
    return "0." + std::string(hundredths < 10 ? "0" : "") + std::to_string(hundredths);
}
}

namespace game_deadzones {
Change change_for(double left, double right, bool enabled, const std::optional<Change>& before) {
    const auto stick = [&](double value, const std::optional<double>& old) -> std::optional<double> {
        const bool was_set = old && *old > 0;
        if (value > 0) return enabled ? value : 0.0;
        return was_set ? std::optional<double>(0.0) : std::nullopt;
    };
    return {stick(left, before ? before->left : std::nullopt), stick(right, before ? before->right : std::nullopt)};
}

std::string edit(const std::string& ini, const Change& change, std::string& error) {
    error.clear();
    for (const auto& value : {change.left, change.right}) {
        if (value && !(*value >= 0.0 && *value <= 0.9)) { error = "The deadzone is out of range."; return {}; }
    }
    if (ini.find('\0') != std::string::npos) { error = "TAInput.ini has an unexpected text format."; return {}; }
    const std::string newline = ini.find("\r\n") != std::string::npos ? "\r\n" : "\n";

    std::vector<std::string> lines; // Each keeps its own line ending.
    for (std::size_t start = 0; start < ini.size();) {
        const auto end = ini.find('\n', start);
        const auto next = end == std::string::npos ? ini.size() : end + 1;
        lines.push_back(ini.substr(start, next - start));
        start = next;
    }
    const auto section = std::find_if(lines.begin(), lines.end(), [](const std::string& line) { return compact(line) == lower(kSection); });
    if (section == lines.end()) { error = "TAInput.ini has no player input section."; return {}; }

    std::vector<std::string> body;
    std::vector<std::string> types;
    std::size_t insert_at = 0; // After the last setting, before the blank line that ends the section.
    auto line = section + 1;
    for (; line != lines.end() && !compact(*line).starts_with('['); ++line) {
        const std::string text = compact(*line);
        if (text.starts_with("gamepaddeadzones=")) {
            const std::string key = field(text, "key");
            const bool left = key == "xboxtypes_leftx" || key == "xboxtypes_lefty";
            const bool right = key == "xboxtypes_rightx" || key == "xboxtypes_righty";
            if ((left && change.left) || (right && change.right)) continue;
            // Use the controller types this version of the game lists itself, in its spelling.
            const auto at = lower(*line).find("ipt_");
            if (at != std::string::npos) {
                std::string type = line->substr(at, line->find_first_of(", )\t", at) - at);
                if (std::find(types.begin(), types.end(), type) == types.end()) types.push_back(std::move(type));
            }
        }
        body.push_back(*line);
        if (!text.empty()) insert_at = body.size();
    }
    if (types.empty()) types = {"IPT_360", "IPT_PS4", "IPT_XBOX_ONE"};

    std::vector<std::string> added;
    const auto add = [&](const std::optional<double>& value, const char* stick) {
        if (!value || std::lround(*value * 100) == 0) return;
        for (const auto& type : types) {
            for (const char* axis : {"X", "Y"}) {
                added.push_back("GamepadDeadzones=( Type=" + type + ", Key=XboxTypeS_" + stick + axis + ", DeadZone=" + number(*value) + " )" + newline);
            }
        }
    };
    add(change.left, "Left");
    add(change.right, "Right");
    if (!added.empty() && insert_at > 0 && !body[insert_at - 1].ends_with('\n')) body[insert_at - 1] += newline;
    body.insert(body.begin() + static_cast<std::ptrdiff_t>(insert_at), added.begin(), added.end());

    std::string result;
    result.reserve(ini.size() + 1024);
    for (auto it = lines.begin(); it != section + 1; ++it) result += *it;
    if (!result.ends_with('\n')) result += newline;
    for (const auto& item : body) result += item;
    for (; line != lines.end(); ++line) result += *line;
    return result;
}

std::filesystem::path input_file() {
    PWSTR documents = nullptr;
    const HRESULT found = SHGetKnownFolderPath(FOLDERID_Documents, 0, nullptr, &documents);
    const std::filesystem::path base = SUCCEEDED(found) && documents ? documents : L"";
    CoTaskMemFree(documents);
    return base.empty() ? base : base / L"My Games" / L"Rocket League" / L"TAGame" / L"Config" / L"TAInput.ini";
}

bool apply(const std::filesystem::path& file, const std::filesystem::path& backup, const Change& change, std::string& error) {
    error.clear();
    if (!change.left && !change.right) return true;
    try {
        std::string before;
        {
            std::ifstream in(file, std::ios::binary);
            if (!in) { error = "Rocket League's input settings were not found. Start the game once, then try again."; return false; }
            before.assign(std::istreambuf_iterator<char>(in), {});
            if (in.bad()) { error = "Rocket League's input settings could not be read."; return false; }
        }
        const std::string after = edit(before, change, error);
        if (!error.empty()) return false;
        if (after == before) return true;

        if (!std::filesystem::exists(backup)) std::filesystem::copy_file(file, backup);
        const std::filesystem::path temp = file.wstring() + L".rlns-tmp";
        {
            std::ofstream out(temp, std::ios::binary | std::ios::trunc);
            out << after;
            out.flush();
            if (!out) { error = "Rocket League's input settings could not be written."; }
        }
        // Keeps the file's own attributes and permissions, and never leaves half a file behind.
        if (error.empty() && !ReplaceFileW(file.c_str(), temp.c_str(), nullptr, 0, nullptr, nullptr)) {
            error = "Rocket League's input settings could not be replaced (Windows error " + std::to_string(GetLastError()) + ").";
        }
        if (error.empty()) return true;
        DeleteFileW(temp.c_str());
        return false;
    } catch (const std::exception& e) { error = e.what(); return false; }
}
}
