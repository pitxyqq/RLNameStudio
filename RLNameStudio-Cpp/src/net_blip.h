#pragma once

#include <windows.h>
#include <string>

// Cleanup only. Earlier versions could take Rocket League offline with a temporary Windows
// Firewall block; this version never adds one, but still offers to remove a leftover rule.
// Removal needs administrator rights, so it runs in an elevated copy of this exe.
namespace net_blip {

inline constexpr wchar_t kRuleName[] = L"RLNameStudio-NetworkBlip";

// If the command line asks for the elevated helper, runs it and returns true with exit_code set.
bool run_helper_if_requested(const wchar_t* command_line, int& exit_code);

// True when a block rule from an interrupted cut is still in Windows Firewall.
bool leftover_rule_exists();

// Removes leftover block rules through the elevated helper and waits for it.
bool remove_leftover(HWND owner, std::string& error);

std::wstring describe_exit_code(DWORD code);

}
