#pragma once

#include <string>

namespace game_settings {
bool apply_controller_deadzone(double deadzone, std::string& error);
bool restore_controller_deadzone(std::string& error);
}
