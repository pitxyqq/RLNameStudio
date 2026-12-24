#pragma once

#include <windows.h>
#include <string>

// Epic Games Launcher (or Steam) reads the Windows proxy when it starts and keeps it until it is
// closed. If it starts while the setting is borrowed for the game, it keeps calling this app's
// port long after the app has stopped. So a closed launcher is opened first, on normal settings.
namespace store_launcher {
struct Launcher {
    std::wstring process_name; // For example EpicGamesLauncher.exe
    std::wstring executable;   // Empty if it could not be found.
    std::wstring arguments;
};

struct WaitOptions {
    DWORD timeout_ms = 60000;
    DWORD settle_ms = 4000;      // How long it must stay connected before it counts as ready.
    bool allow_loopback = false; // Only for the tests, which must not use the internet.
};

// The launcher that handles a steam:// or com.epicgames.launcher:// address.
Launcher for_uri(const std::wstring& uri);
bool is_running(const Launcher& launcher);
// Opens the launcher and waits until it has gone online by itself. Blocks: not for the UI thread.
bool open_and_wait(const Launcher& launcher, const WaitOptions& options, std::string& error);
}
