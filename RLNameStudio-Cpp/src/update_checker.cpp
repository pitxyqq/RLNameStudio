#include "update_checker.h"

#include <windows.h>
#include <winhttp.h>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <cctype>
#include <climits>
#include <cstdint>
#include <string>
#include <vector>

namespace update {
namespace {
constexpr wchar_t kHost[] = L"api.github.com";
constexpr wchar_t kPath[] = L"/repos/pitxyqq/RLNameStudio/releases/latest";
constexpr size_t kMaxResponseBytes = 1024 * 1024;

struct WinHttpHandle {
    HINTERNET value = nullptr;
    WinHttpHandle() = default;
    explicit WinHttpHandle(HINTERNET handle) : value(handle) {}
    WinHttpHandle(const WinHttpHandle&) = delete;
    WinHttpHandle& operator=(const WinHttpHandle&) = delete;
    ~WinHttpHandle() {
        if (value) WinHttpCloseHandle(value);
    }
};

std::string windows_error(const char* action, DWORD code) {
    return std::string(action) + " (Windows error " + std::to_string(code) + ").";
}

std::wstring widen_ascii(const std::string& text) {
    std::wstring wide;
    wide.reserve(text.size());
    for (const char character : text) {
        wide.push_back(static_cast<unsigned char>(character));
    }
    return wide;
}

std::string trim_version(std::string value) {
    while (!value.empty() && std::isspace(static_cast<unsigned char>(value.front()))) {
        value.erase(value.begin());
    }
    while (!value.empty() && std::isspace(static_cast<unsigned char>(value.back()))) {
        value.pop_back();
    }
    if (!value.empty() && (value.front() == 'v' || value.front() == 'V')) {
        value.erase(value.begin());
    }
    return value;
}

std::vector<int> version_parts(std::string value) {
    value = trim_version(std::move(value));
    const size_t suffix = value.find_first_of("-+");
    if (suffix != std::string::npos) value.resize(suffix);

    std::vector<int> parts;
    size_t index = 0;
    while (index < value.size()) {
        while (index < value.size() && !std::isdigit(static_cast<unsigned char>(value[index]))) {
            ++index;
        }
        if (index >= value.size()) break;

        int number = 0;
        while (index < value.size() && std::isdigit(static_cast<unsigned char>(value[index]))) {
            const int digit = value[index] - '0';
            if (number > (INT_MAX - digit) / 10) {
                number = INT_MAX;
                break;
            }
            number = number * 10 + digit;
            ++index;
        }
        parts.push_back(number);
    }
    return parts;
}

bool ends_with_case_insensitive(const std::string& value, const std::string& suffix) {
    if (value.size() < suffix.size()) return false;
    const size_t offset = value.size() - suffix.size();
    for (size_t index = 0; index < suffix.size(); ++index) {
        if (std::tolower(static_cast<unsigned char>(value[offset + index])) !=
            std::tolower(static_cast<unsigned char>(suffix[index]))) {
            return false;
        }
    }
    return true;
}

bool read_response(HINTERNET request, std::string& body, std::string& error) {
    for (;;) {
        DWORD available = 0;
        if (!WinHttpQueryDataAvailable(request, &available)) {
            error = windows_error("Could not read the GitHub response", GetLastError());
            return false;
        }
        if (available == 0) return true;
        if (body.size() + available > kMaxResponseBytes) {
            error = "The GitHub response was too large.";
            return false;
        }

        const size_t old_size = body.size();
        body.resize(old_size + available);
        DWORD read = 0;
        if (!WinHttpReadData(request, body.data() + old_size, available, &read)) {
            error = windows_error("Could not read the GitHub response", GetLastError());
            return false;
        }
        body.resize(old_size + read);
        if (read == 0) return true;
    }
}

bool https_get(const std::wstring& user_agent, std::string& body, std::string& error) {
    WinHttpHandle session{WinHttpOpen(user_agent.c_str(), WINHTTP_ACCESS_TYPE_NO_PROXY,
                                      WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0)};
    if (!session.value) {
        error = windows_error("Could not start an HTTPS connection", GetLastError());
        return false;
    }
    WinHttpSetTimeouts(session.value, 5000, 5000, 10000, 10000);

    WinHttpHandle connection{WinHttpConnect(session.value, kHost, INTERNET_DEFAULT_HTTPS_PORT, 0)};
    if (!connection.value) {
        error = windows_error("Could not connect to GitHub", GetLastError());
        return false;
    }

    WinHttpHandle request{WinHttpOpenRequest(connection.value, L"GET", kPath, nullptr,
                                             WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES,
                                             WINHTTP_FLAG_SECURE)};
    if (!request.value) {
        error = windows_error("Could not create the GitHub request", GetLastError());
        return false;
    }

    const std::wstring headers =
        L"Accept: application/vnd.github+json\r\n"
        L"X-GitHub-Api-Version: 2022-11-28\r\n";
    if (!WinHttpAddRequestHeaders(request.value, headers.c_str(), static_cast<DWORD>(-1),
                                  WINHTTP_ADDREQ_FLAG_ADD | WINHTTP_ADDREQ_FLAG_REPLACE)) {
        error = windows_error("Could not prepare the GitHub request", GetLastError());
        return false;
    }

    if (!WinHttpSendRequest(request.value, WINHTTP_NO_ADDITIONAL_HEADERS, 0,
                            WINHTTP_NO_REQUEST_DATA, 0, 0, 0)) {
        error = windows_error("Could not send the GitHub request", GetLastError());
        return false;
    }
    if (!WinHttpReceiveResponse(request.value, nullptr)) {
        error = windows_error("Could not receive the GitHub response", GetLastError());
        return false;
    }

    DWORD status = 0;
    DWORD status_size = sizeof(status);
    if (!WinHttpQueryHeaders(request.value,
                             WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                             WINHTTP_HEADER_NAME_BY_INDEX, &status, &status_size,
                             WINHTTP_NO_HEADER_INDEX)) {
        error = windows_error("Could not read the GitHub response status", GetLastError());
        return false;
    }
    if (status != HTTP_STATUS_OK) {
        if (status == HTTP_STATUS_FORBIDDEN || status == 429) {
            error = "GitHub rate limit reached. Try again later.";
        } else {
            error = "GitHub returned HTTP " + std::to_string(status) + ".";
        }
        return false;
    }
    return read_response(request.value, body, error);
}
} // namespace

int compare_versions(const std::string& left, const std::string& right) {
    const auto left_parts = version_parts(left);
    const auto right_parts = version_parts(right);
    const size_t count = std::max(left_parts.size(), right_parts.size());
    for (size_t index = 0; index < count; ++index) {
        const int left_value = index < left_parts.size() ? left_parts[index] : 0;
        const int right_value = index < right_parts.size() ? right_parts[index] : 0;
        if (left_value < right_value) return -1;
        if (left_value > right_value) return 1;
    }
    return 0;
}

ReleaseInfo check_latest(const std::string& current_version) {
    ReleaseInfo info;
    info.current_version = current_version;

    std::string body;
    std::string error;
    const std::wstring user_agent = L"RLNameStudio/" + widen_ascii(current_version);
    if (!https_get(user_agent, body, error)) {
        info.error = std::move(error);
        return info;
    }
    if (body.empty()) {
        info.error = "GitHub returned an empty response.";
        return info;
    }

    try {
        const auto response = nlohmann::json::parse(body);
        if (!response.is_object()) {
            info.error = "GitHub returned an unexpected response.";
            return info;
        }

        info.latest_version = trim_version(response.value("tag_name", std::string()));
        info.release_url = response.value("html_url", std::string());
        info.published_at = response.value("published_at", std::string());

        std::string notes = response.value("body", std::string());
        if (notes.size() > 4000) {
            notes.resize(4000);
            notes += "\n\n...";
        }
        info.release_notes = std::move(notes);

        if (info.latest_version.empty()) {
            info.error = "The latest GitHub release has no version tag.";
            return info;
        }

        int best_asset_score = -1;
        if (response.contains("assets") && response["assets"].is_array()) {
            for (const auto& asset : response["assets"]) {
                if (!asset.is_object()) continue;
                const std::string name = asset.value("name", std::string());
                const std::string url = asset.value("browser_download_url", std::string());
                if (name.empty() || url.empty()) continue;

                int score = -1;
                if (ends_with_case_insensitive(name, ".zip")) {
                    score = 1;
                } else if (ends_with_case_insensitive(name, ".exe")) {
                    score = 0;
                }
                if (score > best_asset_score) {
                    best_asset_score = score;
                    info.asset_name = name;
                    info.asset_url = url;
                    info.asset_size = asset.value("size", std::uint64_t{0});
                    info.asset_digest = asset.contains("digest") && asset["digest"].is_string() ? asset["digest"].get<std::string>() : std::string();
                }
            }
            for (const auto& asset : response["assets"]) {
                if (asset.is_object() && !info.asset_name.empty() && asset.value("name", std::string()) == info.asset_name + ".sha256") {
                    info.checksum_url = asset.value("browser_download_url", std::string());
                }
            }
        }

        info.available = compare_versions(info.latest_version, current_version) > 0;
    } catch (const std::exception& exception) {
        info.error = std::string("Could not read the GitHub response: ") + exception.what();
    }
    return info;
}
}
