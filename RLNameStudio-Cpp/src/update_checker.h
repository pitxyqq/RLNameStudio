#pragma once

#include <cstdint>
#include <string>

namespace update {
struct ReleaseInfo {
    bool available = false;
    std::string current_version;
    std::string latest_version;
    std::string release_url;
    std::string release_notes;
    std::string asset_name;
    std::string asset_url;
    std::uint64_t asset_size = 0;
    std::string asset_digest; // "sha256:…" as GitHub calculated it; may be empty.
    std::string checksum_url; // The attached "<asset>.sha256" file.
    std::string published_at;
    std::string error;
};

// Compares dotted numeric versions such as "2.2.0" and "v2.1.3".
// Returns -1 when left is older, 0 when equal, and 1 when left is newer.
int compare_versions(const std::string& left, const std::string& right);

// Queries the latest GitHub Release for this repository. Network failures and
// GitHub errors are returned in ReleaseInfo::error rather than thrown.
ReleaseInfo check_latest(const std::string& current_version);
}
