#pragma once

#include <filesystem>
#include <string>
#include <string_view>
#include <vector>

// Finds Rocket League through the install lists of Epic Games and Steam, on any drive.
namespace game_library {
enum class Store { automatic, epic, steam };

Store store_from_text(std::string_view text); // Anything unknown is automatic.
std::string_view store_text(Store store);

struct Folders {
    std::filesystem::path local_app_data;
    std::filesystem::path program_data;
    std::filesystem::path steam; // Empty when Steam is not installed.
};
Folders this_pc();

// Gives the address that makes the launcher start the game. `running` holds the paths of the
// game's running programs: with Store::automatic, a restart stays with the store it runs from.
bool launch_uri(Store choice, const std::vector<std::wstring>& running, const Folders& folders,
                std::wstring& uri, std::string& error);
}
