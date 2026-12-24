#pragma once
#include <string>

// While the Windows proxy setting is borrowed, a second, windowless copy of this program waits
// beside the app. If the app crashes or is ended, that copy puts the setting back.
namespace proxy_guard {
bool start(std::string& error);
// True when this process was started as the guard; it has then finished its job.
bool run_if_requested(const wchar_t* command_line);
}
