#include "self_update.h"
#include "app_util.h"

#include <windows.h>
#include <winhttp.h>
#include <openssl/evp.h>
#include <shellapi.h>
#include <algorithm>
#include <cctype>
#include <cwchar>
#include <fstream>
#include <iterator>
#include <memory>
#include <string_view>
#include <vector>

namespace {
constexpr char kDownloads[] = "https://github.com/pitxyqq/RLNameStudio/releases/download/";
constexpr std::uint64_t kMaxZip = 100ull * 1024 * 1024;
constexpr std::uint64_t kMaxHashFile = 4096;
constexpr wchar_t kProgramInZip[] = L"RLNameStudio.exe";
constexpr wchar_t kArgument[] = L"--install-update-after";
constexpr wchar_t kNewVersion[] = L"new.exe";
constexpr wchar_t kBackup[] = L"backup.exe";

std::string windows_error(const char* text) {
    return std::string(text) + " (Windows error " + std::to_string(GetLastError()) + ").";
}

// A running program refuses this with a sharing violation; a file without permission differently.
bool may_be_written(const std::filesystem::path& program) {
    const HANDLE file = CreateFileW(program.c_str(), GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, 0, nullptr);
    if (file == INVALID_HANDLE_VALUE) return GetLastError() == ERROR_SHARING_VIOLATION;
    CloseHandle(file);
    return true;
}

bool read_program(const std::filesystem::path& path, std::string& data) {
    std::ifstream in(path, std::ios::binary);
    data.assign(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
    return in.is_open() && !in.bad() && data.starts_with("MZ");
}

HANDLE open_when_closed(const std::filesystem::path& program, ULONGLONG wait_ms) {
    const ULONGLONG end = GetTickCount64() + wait_ms;
    for (;;) {
        const HANDLE file = CreateFileW(program.c_str(), GENERIC_WRITE, 0, nullptr, OPEN_EXISTING, 0, nullptr);
        if (file != INVALID_HANDLE_VALUE || GetTickCount64() >= end) return file;
        Sleep(100);
    }
}

bool write_into(HANDLE file, const std::string& data) {
    LARGE_INTEGER begin{};
    DWORD written = 0;
    return SetFilePointerEx(file, begin, nullptr, FILE_BEGIN) &&
           WriteFile(file, data.data(), static_cast<DWORD>(data.size()), &written, nullptr) && written == data.size() &&
           SetEndOfFile(file) && FlushFileBuffers(file);
}

std::string lowercase(std::string text) {
    std::transform(text.begin(), text.end(), text.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return text;
}

bool is_sha256(const std::string& text) {
    return text.size() == 64 && std::all_of(text.begin(), text.end(), [](unsigned char c) { return std::isxdigit(c) != 0; });
}

std::string sha256(const std::string& data) {
    unsigned char hash[EVP_MAX_MD_SIZE]{};
    unsigned int size = 0;
    if (EVP_Digest(data.data(), data.size(), hash, &size, EVP_sha256(), nullptr) != 1) return {};
    std::string out;
    for (unsigned int i = 0; i < size; ++i) {
        out += "0123456789abcdef"[hash[i] >> 4];
        out += "0123456789abcdef"[hash[i] & 15];
    }
    return out;
}

struct TemporaryFolder {
    std::filesystem::path path;
    ~TemporaryFolder() {
        std::error_code ignored;
        if (!path.empty()) std::filesystem::remove_all(path, ignored);
    }
    bool create() {
        std::error_code ec;
        const auto root = std::filesystem::temp_directory_path(ec);
        if (ec) return false;
        const auto wanted = root / (L"RLNameStudio-update-" + std::to_wstring(GetCurrentProcessId()) + L"-" + std::to_wstring(GetTickCount64()));
        if (!std::filesystem::create_directory(wanted, ec) || ec) return false; // Never reuses a folder.
        path = wanted;
        return true;
    }
};

// Windows 10 and 11 include tar.exe, which reads ZIP files.
bool unpack(const std::filesystem::path& zip, const std::filesystem::path& folder, std::string& error) {
    wchar_t system[MAX_PATH]{};
    if (GetSystemDirectoryW(system, MAX_PATH) == 0) { error = windows_error("The Windows folder is unknown"); return false; }
    const auto tar = std::filesystem::path(system) / L"tar.exe";
    std::wstring command = L"\"" + tar.wstring() + L"\" -xf \"" + zip.wstring() + L"\" -C \"" + folder.wstring() + L"\" " + kProgramInZip;
    STARTUPINFOW startup{};
    startup.cb = sizeof(startup);
    PROCESS_INFORMATION process{};
    if (!CreateProcessW(tar.c_str(), command.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr, folder.c_str(), &startup, &process)) {
        error = windows_error("The update could not be unpacked");
        return false;
    }
    CloseHandle(process.hThread);
    DWORD code = 1;
    if (WaitForSingleObject(process.hProcess, 60000) == WAIT_OBJECT_0) GetExitCodeProcess(process.hProcess, &code);
    else TerminateProcess(process.hProcess, 1);
    CloseHandle(process.hProcess);
    if (code != 0) error = "The update could not be unpacked.";
    return code == 0;
}

struct InternetHandle {
    HINTERNET value;
    ~InternetHandle() { if (value) WinHttpCloseHandle(value); }
};
}

namespace self_update {
std::filesystem::path this_program() {
    std::wstring path(32768, L'\0');
    const DWORD length = GetModuleFileNameW(nullptr, path.data(), static_cast<DWORD>(path.size()));
    path.resize(length < path.size() ? length : 0);
    return path;
}

bool https_download(const std::string& url, std::uint64_t max_bytes, const Progress& progress,
                    std::string& body, std::string& error) {
    body.clear();
    const std::wstring address = app::utf8_to_wide(url);
    URL_COMPONENTS parts{};
    parts.dwStructSize = sizeof(parts);
    wchar_t host[256]{};
    parts.lpszHostName = host;
    parts.dwHostNameLength = 256;
    parts.dwUrlPathLength = static_cast<DWORD>(-1);
    if (!WinHttpCrackUrl(address.c_str(), 0, 0, &parts) || parts.nScheme != INTERNET_SCHEME_HTTPS) {
        error = "The download address is not a secure web address.";
        return false;
    }
    // Direct, like the update check: it must not depend on the proxy this app may be running.
    InternetHandle session{WinHttpOpen(L"RLNameStudio", WINHTTP_ACCESS_TYPE_NO_PROXY, WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0)};
    if (session.value) WinHttpSetTimeouts(session.value, 5000, 10000, 15000, 15000);
    InternetHandle connection{session.value ? WinHttpConnect(session.value, host, parts.nPort, 0) : nullptr};
    // GitHub sends downloads on to another server. Windows never follows that from HTTPS to HTTP.
    InternetHandle request{connection.value ? WinHttpOpenRequest(connection.value, L"GET", parts.lpszUrlPath, nullptr,
        WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES, WINHTTP_FLAG_SECURE) : nullptr};
    if (!request.value || !WinHttpSendRequest(request.value, WINHTTP_NO_ADDITIONAL_HEADERS, 0, WINHTTP_NO_REQUEST_DATA, 0, 0, 0) ||
        !WinHttpReceiveResponse(request.value, nullptr)) {
        error = windows_error("GitHub could not be reached");
        return false;
    }
    const auto number = [&](DWORD what) {
        DWORD value = 0, size = sizeof(value);
        return WinHttpQueryHeaders(request.value, what | WINHTTP_QUERY_FLAG_NUMBER, WINHTTP_HEADER_NAME_BY_INDEX, &value, &size, WINHTTP_NO_HEADER_INDEX) ? value : 0;
    };
    if (const DWORD status = number(WINHTTP_QUERY_STATUS_CODE); status != HTTP_STATUS_OK) {
        error = "GitHub answered with HTTP " + std::to_string(status) + ".";
        return false;
    }
    const std::uint64_t total = number(WINHTTP_QUERY_CONTENT_LENGTH);
    std::vector<char> part(64 * 1024);
    for (;;) {
        DWORD read = 0;
        if (!WinHttpReadData(request.value, part.data(), static_cast<DWORD>(part.size()), &read)) {
            error = windows_error("The download was interrupted");
            return false;
        }
        if (read == 0) break;
        if (body.size() + read > max_bytes) { error = "The download is larger than expected."; return false; }
        body.append(part.data(), read);
        if (progress && total) progress(static_cast<int>(std::min<std::uint64_t>(100, body.size() * 100 / total)));
    }
    if (total && body.size() != total) { error = "The download was interrupted."; return false; }
    return true;
}

std::filesystem::path staging_folder() { return app::app_dir() / L"update"; }

bool prepare(const update::ReleaseInfo& release, const std::filesystem::path& program, const std::filesystem::path& staging,
             const Download& download, const Progress& progress, std::string& error) {
    const std::string folder = kDownloads + ("v" + release.latest_version) + "/";
    if (release.latest_version.empty() || !release.asset_url.starts_with(folder) || !release.checksum_url.starts_with(folder)) {
        error = "This release has no download with a SHA-256 file from the project's GitHub page.";
        return false;
    }
    if (!may_be_written(program)) { // Found out before downloading.
        error = "The app may not change its own file. Move it to a normal folder, such as Desktop or Documents, or update by hand.";
        return false;
    }
    std::error_code ec;
    std::filesystem::create_directories(staging, ec);
    struct RemoveUnlessKept {
        const std::filesystem::path& program;
        const std::filesystem::path& staging;
        bool keep = false;
        ~RemoveUnlessKept() { if (!keep) clean_up(program, staging); }
    } leftover{program, staging};

    std::string checksum, zip;
    if (!download(release.checksum_url, kMaxHashFile, {}, checksum, error)) return false;
    const std::string expected = lowercase(checksum.substr(0, checksum.find_first_of(" \t\r\n")));
    if (!is_sha256(expected)) { error = "The SHA-256 file of this release is not valid."; return false; }
    if (!download(release.asset_url, kMaxZip, progress, zip, error)) return false;
    const std::string actual = sha256(zip);
    if (actual != expected || (!release.asset_digest.empty() && lowercase(release.asset_digest) != "sha256:" + actual)) {
        error = "The SHA-256 of the download does not match, so it was thrown away. Nothing was changed.";
        return false;
    }

    TemporaryFolder temporary;
    if (!temporary.create()) { error = "A temporary folder could not be created."; return false; }
    const auto archive = temporary.path / L"update.zip";
    {
        std::ofstream out(archive, std::ios::binary);
        out.write(zip.data(), static_cast<std::streamsize>(zip.size()));
        out.close();
        if (!out) { error = "The download could not be saved. Is the disk full?"; return false; }
    }
    if (!unpack(archive, temporary.path, error)) return false;
    const auto unpacked = temporary.path / kProgramInZip;
    DWORD kind = 0;
    if (!GetBinaryTypeW(unpacked.c_str(), &kind) || kind != SCS_64BIT_BINARY) { error = "The update does not contain a working program."; return false; }
    if (!CopyFileW(unpacked.c_str(), (staging / kNewVersion).c_str(), FALSE) || !CopyFileW(program.c_str(), (staging / kBackup).c_str(), FALSE)) {
        error = windows_error("The new version could not be saved. Is the disk full?");
        return false;
    }
    leftover.keep = true;
    return true;
}

bool install(const std::filesystem::path& program, const std::filesystem::path& staging, unsigned long wait_ms, std::string& error) {
    std::string next, backup;
    if (!read_program(staging / kNewVersion, next) || !read_program(staging / kBackup, backup)) {
        error = "The downloaded version is missing.";
        return false;
    }
    const HANDLE file = open_when_closed(program, wait_ms);
    if (file == INVALID_HANDLE_VALUE) {
        error = windows_error("The app's file is still in use");
        return false;
    }
    const bool done = write_into(file, next);
    if (!done) {
        error = windows_error("The new version could not be written");
        if (!write_into(file, backup)) error += " A copy of the old version is here: " + app::wide_to_utf8((staging / kBackup).wstring());
    }
    CloseHandle(file);
    return done;
}

bool restore(const std::filesystem::path& program, const std::filesystem::path& staging) {
    std::string backup;
    if (!read_program(staging / kBackup, backup)) return false;
    const HANDLE file = open_when_closed(program, 5000);
    if (file == INVALID_HANDLE_VALUE) return false;
    const bool done = write_into(file, backup);
    CloseHandle(file);
    return done;
}

bool start_installer(const std::filesystem::path& program, std::string& error) {
    const auto copy = staging_folder() / kBackup;
    std::wstring command = L"\"" + copy.wstring() + L"\" " + kArgument + L" " + std::to_wstring(GetCurrentProcessId()) + L" \"" + program.wstring() + L"\"";
    STARTUPINFOW startup{};
    startup.cb = sizeof(startup);
    PROCESS_INFORMATION process{};
    if (!CreateProcessW(copy.c_str(), command.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr, nullptr, &startup, &process)) {
        error = windows_error("The update could not be started");
        return false;
    }
    AllowSetForegroundWindow(process.dwProcessId);
    CloseHandle(process.hThread);
    CloseHandle(process.hProcess);
    return true;
}

bool run_if_requested(const wchar_t* command_line) {
    int count = 0;
    LPWSTR* arguments = CommandLineToArgvW(command_line, &count);
    if (!arguments) return false;
    const bool requested = count == 4 && wcscmp(arguments[1], kArgument) == 0;
    const DWORD app_id = requested ? wcstoul(arguments[2], nullptr, 10) : 0;
    const std::filesystem::path program = requested ? arguments[3] : L"";
    LocalFree(arguments);
    if (!requested) return false;

    if (const HANDLE app_process = app_id ? OpenProcess(SYNCHRONIZE, FALSE, app_id) : nullptr) {
        WaitForSingleObject(app_process, 60000);
        CloseHandle(app_process);
    }
    const auto staging = staging_folder();
    std::string error;
    bool updated = install(program, staging, 15000, error); // An antivirus may hold the file for a moment.
    if (updated && !start(program, error)) {
        updated = false;
        if (!restore(program, staging)) error += " The old version could not be put back; it is here: " + app::wide_to_utf8((staging / kBackup).wstring());
    }
    if (updated) return true;
    app::log_line("ERROR", "Update not installed: " + error);
    MessageBoxW(nullptr, (L"The update was not installed, so you still have the old version.\n\n" + app::utf8_to_wide(error)).c_str(), L"RL Name Spoofer", MB_OK | MB_ICONERROR | MB_SETFOREGROUND);
    std::string ignored;
    start(program, ignored);
    return true;
}

bool start(const std::filesystem::path& program, std::string& error) {
    std::wstring command = L"\"" + program.wstring() + L"\"";
    STARTUPINFOW startup{};
    startup.cb = sizeof(startup);
    PROCESS_INFORMATION process{};
    if (!CreateProcessW(program.c_str(), command.data(), nullptr, nullptr, FALSE, 0, nullptr, program.parent_path().c_str(), &startup, &process)) {
        error = windows_error("The new version could not be started");
        return false;
    }
    AllowSetForegroundWindow(process.dwProcessId);
    CloseHandle(process.hThread);
    CloseHandle(process.hProcess);
    return true;
}

bool clean_up(const std::filesystem::path& program, const std::filesystem::path& staging) {
    bool done = true;
    auto left_by_2_7_new = program, left_by_2_7_old = program; // v2.7.0 and v2.7.1 kept these next to the app.
    left_by_2_7_new.replace_extension(L".update-new");
    left_by_2_7_old.replace_extension(L".update-old");
    for (const auto& path : {staging / kNewVersion, staging / kBackup, left_by_2_7_new, left_by_2_7_old}) {
        if (!DeleteFileW(path.c_str()) && GetLastError() != ERROR_FILE_NOT_FOUND && GetLastError() != ERROR_PATH_NOT_FOUND) done = false;
    }
    if (done) RemoveDirectoryW(staging.c_str()); // Only works when it is empty.
    return done;
}
}
