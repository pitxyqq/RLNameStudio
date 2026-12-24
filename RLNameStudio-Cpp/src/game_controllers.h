#pragma once
#include <windows.h>
#include <string>
#include <vector>

// The game controllers Windows knows about, and switching them off and on.
namespace game_controllers {
enum class State {
    connected,
    off,      // Paired over Bluetooth but switched off. Only its own button can turn it on.
    disabled  // Turned off in Windows by this app (or by the user); can be turned on again.
};

struct Controller {
    std::wstring id;       // Windows device to act on, or "bluetooth:<address>" for one that is off.
    std::wstring input_id; // The HID device its input comes from.
    std::string name;
    std::wstring address;  // 12 hex digits for Bluetooth, empty for USB.
    State state = State::connected;
};

std::vector<Controller> list();

// Bluetooth: closes the wireless link, so the controller switches off and stays paired.
// USB: turns the device off until connect() or a restart of Windows; asks for administrator rights.
// Both wait for the result, so call them from a background thread. Only ids from list() are accepted.
bool disconnect(const std::wstring& id, HWND owner, std::string& error);
bool connect(const std::wstring& id, HWND owner, std::string& error);

// The elevated copy of the app that turns one USB controller off or on.
bool run_helper_if_requested(const wchar_t* command_line, int& exit_code);

// Pure helpers, separate for testing.
std::wstring bluetooth_address(const std::wstring& device_id);
std::wstring device_id_from_path(const std::wstring& interface_path);
std::string controller_name(const std::wstring& device_id, const std::string& fallback);
}
