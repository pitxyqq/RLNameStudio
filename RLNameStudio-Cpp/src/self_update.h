#pragma once

#include "update_checker.h"
#include <cstdint>
#include <filesystem>
#include <functional>
#include <string>

// Installs a release over this program, only after the user asked for it. The new version is
// written into the same file, because Windows gives a replaced file a new place on the desktop.
// That is only possible while the program is closed, so a copy of it in the app's data folder
// waits for that, writes the file and starts it. The same copy is the backup if this fails.
namespace self_update {
using Progress = std::function<void(int percent)>;
using Download = std::function<bool(const std::string& url, std::uint64_t max_bytes, const Progress& progress,
                                    std::string& body, std::string& error)>;

std::filesystem::path this_program();

// HTTPS only, redirects included.
bool https_download(const std::string& url, std::uint64_t max_bytes, const Progress& progress,
                    std::string& body, std::string& error);

std::filesystem::path staging_folder(); // Holds the new version and the backup during an update.

// Downloads the release, checks its SHA-256 and puts the new version and a backup of `program`
// into `staging`. `program` is not changed, and a failure leaves no files behind.
bool prepare(const update::ReleaseInfo& release, const std::filesystem::path& program, const std::filesystem::path& staging,
             const Download& download, const Progress& progress, std::string& error);

// Writes the new version into `program`, or the backup if that fails. `program` must be closed;
// waits up to `wait_ms` for that.
bool install(const std::filesystem::path& program, const std::filesystem::path& staging, unsigned long wait_ms, std::string& error);
bool restore(const std::filesystem::path& program, const std::filesystem::path& staging);
bool start(const std::filesystem::path& program, std::string& error);

// Starts the waiting copy. Call this last, when the app is about to end.
bool start_installer(const std::filesystem::path& program, std::string& error);
// True when this process was started as that copy; it has then finished its job.
bool run_if_requested(const wchar_t* command_line);

// Deletes what an earlier update left behind. False: a file is still in use, try again.
bool clean_up(const std::filesystem::path& program, const std::filesystem::path& staging);
}
