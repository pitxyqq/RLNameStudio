#include "game_library.h"
#include "app_util.h"

#include <windows.h>
#include <nlohmann/json.hpp>
#include <algorithm>
#include <cwctype>
#include <cstdlib>
#include <fstream>
#include <iterator>
#include <regex>
#include <utility>

namespace {
using Json = nlohmann::json;
constexpr wchar_t kSteamUri[] = L"steam://rungameid/252950";
constexpr wchar_t kEpicUri[] = L"com.epicgames.launcher://apps/Sugar?action=launch&silent=true";

std::filesystem::path environment_folder(const wchar_t* name) {
    wchar_t* value = nullptr;
    size_t length = 0;
    if (_wdupenv_s(&value, &length, name) != 0 || !value) return {};
    std::filesystem::path out(value);
    free(value);
    return out;
}

std::wstring registry_text(HKEY root, const wchar_t* key, const wchar_t* name) {
    wchar_t value[1024]{};
    DWORD bytes = sizeof(value);
    if (RegGetValueW(root, key, name, RRF_RT_REG_SZ, nullptr, value, &bytes) != ERROR_SUCCESS) return {};
    return value;
}

bool game_files_present(const std::filesystem::path& dir) {
    std::error_code ec;
    return !dir.empty() && std::filesystem::exists(dir / L"Binaries" / L"Win64" / L"RocketLeague.exe", ec) && !ec;
}

std::string text(const Json& record, const char* key) {
    const auto found = record.find(key);
    return found != record.end() && found->is_string() ? found->get<std::string>() : std::string();
}

// The launch must go through the Epic Games Launcher: it supplies the login and starts Easy
// Anti-Cheat. Starting RocketLeague.exe directly would skip both.
std::wstring epic_uri(const std::string& catalog_namespace, const std::string& item) {
    if (catalog_namespace.empty() || item.empty()) return kEpicUri;
    return L"com.epicgames.launcher://apps/" + app::utf8_to_wide(catalog_namespace) + L"%3A" +
           app::utf8_to_wide(item) + L"%3ASugar?action=launch&silent=true";
}

// Current Epic Games Launcher (per-user, com.epicgames.eglv2): installations.jsonl is an
// append-only journal; the last record per installationId wins and {"deleted": true} removes it.
std::wstring find_epic_current(const std::filesystem::path& local_app_data) {
    if (local_app_data.empty()) return {};
    std::ifstream input(local_app_data / L"com.epicgames.eglv2" / L"installations.jsonl", std::ios::binary);
    std::vector<std::pair<std::string, Json>> latest;
    std::string line;
    while (std::getline(input, line)) {
        auto record = Json::parse(line, nullptr, false); // A torn last line is expected while it is written.
        if (!record.is_object()) continue;
        const auto id = text(record, "installationId");
        if (id.empty()) continue;
        const auto found = std::find_if(latest.begin(), latest.end(), [&](const auto& item) { return item.first == id; });
        if (found == latest.end()) latest.emplace_back(id, std::move(record));
        else found->second = std::move(record);
    }
    for (const auto& [id, record] : latest) {
        const auto deleted = record.find("deleted");
        if (deleted != record.end() && deleted->is_boolean() && deleted->get<bool>()) continue;
        if (text(record, "artifactId") != "Sugar") continue;
        const auto platform = text(record, "platform");
        if (!platform.empty() && platform != "Windows") continue;
        if (!game_files_present(app::utf8_to_wide(text(record, "dir")))) continue;
        return epic_uri(text(record, "namespace"), text(record, "itemId"));
    }
    return {};
}

// Older machine-wide Epic Games Launcher: ProgramData\Epic\EpicGamesLauncher\Data\Manifests\*.item.
std::wstring find_epic_older(const std::filesystem::path& program_data) {
    if (program_data.empty()) return {};
    std::error_code ec;
    std::filesystem::directory_iterator it(program_data / L"Epic" / L"EpicGamesLauncher" / L"Data" / L"Manifests", ec);
    for (const std::filesystem::directory_iterator end; !ec && it != end; it.increment(ec)) {
        if (it->path().extension() != L".item") continue;
        std::ifstream input(it->path(), std::ios::binary);
        const auto record = Json::parse(input, nullptr, false);
        if (!record.is_object() || text(record, "AppName") != "Sugar") continue;
        if (!game_files_present(app::utf8_to_wide(text(record, "InstallLocation")))) continue; // Left behind by an old install.
        return epic_uri(text(record, "CatalogNamespace"), text(record, "CatalogItemId"));
    }
    return {};
}

std::wstring find_epic(const game_library::Folders& folders) {
    auto uri = find_epic_current(folders.local_app_data);
    return uri.empty() ? find_epic_older(folders.program_data) : uri;
}

std::wstring find_steam(const std::filesystem::path& steam) {
    if (steam.empty()) return {};
    std::vector<std::filesystem::path> libraries{steam};
    std::ifstream input(steam / L"steamapps" / L"libraryfolders.vdf", std::ios::binary);
    const std::string contents((std::istreambuf_iterator<char>(input)), std::istreambuf_iterator<char>());
    const std::regex library_path(R"REGEX("path"\s*"([^"]+)")REGEX");
    for (std::sregex_iterator it(contents.begin(), contents.end(), library_path), end; it != end; ++it) {
        std::string path = (*it)[1].str();
        for (size_t slash = 0; (slash = path.find("\\\\", slash)) != std::string::npos; ++slash) path.erase(slash, 1);
        libraries.emplace_back(app::utf8_to_wide(path));
    }
    for (const auto& library : libraries) {
        std::error_code ec;
        if (std::filesystem::exists(library / L"steamapps" / L"appmanifest_252950.acf", ec) && !ec) return kSteamUri;
    }
    return {};
}
}

namespace game_library {
Store store_from_text(std::string_view text) {
    return text == "epic" ? Store::epic : text == "steam" ? Store::steam : Store::automatic;
}

std::string_view store_text(Store store) {
    return store == Store::epic ? "epic" : store == Store::steam ? "steam" : "auto";
}

Folders this_pc() {
    Folders folders{environment_folder(L"LOCALAPPDATA"), environment_folder(L"PROGRAMDATA"), {}};
    folders.steam = registry_text(HKEY_CURRENT_USER, L"Software\\Valve\\Steam", L"SteamPath");
    if (folders.steam.empty()) folders.steam = registry_text(HKEY_LOCAL_MACHINE, L"SOFTWARE\\WOW6432Node\\Valve\\Steam", L"InstallPath");
    return folders;
}

bool launch_uri(Store choice, const std::vector<std::wstring>& running, const Folders& folders,
                std::wstring& uri, std::string& error) {
    const auto running_from = [&](std::initializer_list<const wchar_t*> names) {
        return std::any_of(running.begin(), running.end(), [&](std::wstring path) {
            std::transform(path.begin(), path.end(), path.begin(), [](wchar_t c) { return static_cast<wchar_t>(std::towlower(c)); });
            return std::any_of(names.begin(), names.end(), [&](const wchar_t* name) { return path.find(name) != std::wstring::npos; });
        });
    };
    const bool steam_running = running_from({L"steamapps"});
    std::wstring steam = steam_running ? kSteamUri : find_steam(folders.steam);
    std::wstring epic = find_epic(folders);
    if (epic.empty() && !steam_running && running_from({L"epic games", L"epicgames"})) epic = kEpicUri;

    uri.clear();
    error.clear();
    if (choice == Store::epic) uri = epic;
    else if (choice == Store::steam) uri = steam;
    else uri = steam_running || epic.empty() ? steam : epic;
    if (!uri.empty()) return true;

    if (epic.empty() && steam.empty()) {
        error = "Rocket League was not found in Epic Games or Steam on this PC. Install it there first. "
                "If you moved its folder yourself, let the launcher find or install it again.";
    } else {
        const std::string wanted = choice == Store::epic ? "Epic Games" : "Steam";
        const std::string other = choice == Store::epic ? "Steam" : "Epic Games";
        error = "Rocket League was not found in " + wanted + ", but it is installed through " + other +
                ". Set \"Start Rocket League from\" to Automatic or " + other + ".";
    }
    return false;
}
}
