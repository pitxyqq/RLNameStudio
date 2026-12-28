#pragma once

#include "update_checker.h"
#include <cstdint>
#include <filesystem>
#include <functional>
#include <string>

// Installs a release over the running program, only after the user asked for it. The old file is
// moved aside, not deleted, until the new version has started and shown its window.
namespace self_update {
using Progress = std::function<void(int percent)>;
using Download = std::function<bool(const std::string& url, std::uint64_t max_bytes, const Progress& progress,
                                    std::string& body, std::string& error)>;

std::filesystem::path this_program();

// HTTPS only, redirects included.
bool https_download(const std::string& url, std::uint64_t max_bytes, const Progress& progress,
                    std::string& body, std::string& error);

// Downloads the release, checks its SHA-256 and places the new program next to `program`.
// Nothing is replaced yet, and a failure leaves no files behind.
bool prepare(const update::ReleaseInfo& release, const std::filesystem::path& program,
             const Download& download, const Progress& progress, std::string& error);

bool swap_in(const std::filesystem::path& program, std::string& error); // Windows allows this while it runs.
bool swap_back(const std::filesystem::path& program);                   // Undoes swap_in.
bool start(const std::filesystem::path& program, std::string& error);

// Deletes what an earlier update left behind. False: the old program is still closing, try again.
bool clean_up(const std::filesystem::path& program);
}
