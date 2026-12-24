#pragma once
#include <filesystem>
#include <optional>
#include <string>

// Per-stick deadzones for Rocket League. The game reads them once, at start, from the
// GamepadDeadzones lines in Documents\My Games\Rocket League\TAGame\Config\TAInput.ini.
namespace game_deadzones {
struct Change {
    // No value: leave that stick's lines alone. 0: remove them, so the in-game setting applies.
    std::optional<double> left;
    std::optional<double> right;
};

// What to write for these settings. `before` is what was set until now, if this is a change by the
// user: only then does a stick at 0 lose its lines. Switched off, both sticks lose them.
Change change_for(double left, double right, bool enabled, const std::optional<Change>& before);

// Returns the edited file text, or empty with an error when this is not the expected file.
std::string edit(const std::string& ini, const Change& change, std::string& error);

std::filesystem::path input_file();
// Writes only when something differs. The first time, the original is copied to `backup`.
bool apply(const std::filesystem::path& file, const std::filesystem::path& backup, const Change& change, std::string& error);
}
