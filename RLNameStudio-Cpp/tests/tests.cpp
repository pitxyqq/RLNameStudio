// Tests for the parts that touch security or Windows settings.
// They never change the real proxy settings, install a certificate, or contact Epic.
#include "app_util.h"
#include "cert_manager.h"
#include "game_controllers.h"
#include "game_deadzones.h"
#include "game_library.h"
#include "profile_rewrite.h"
#include "proxy_guard.h"
#include "proxy_server.h"
#include "self_update.h"
#include "store_launcher.h"
#include "win_proxy_settings.h"

#include <windows.h>
#include <wincrypt.h>
#include <winhttp.h>
#include <openssl/evp.h>
#include <openssl/pem.h>
#include <openssl/x509v3.h>
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <string_view>
#include <vector>

namespace {
std::filesystem::path g_dir; // Fresh folder for this process.
int g_network_log_lines = 0;
int g_failures = 0;

void check(bool ok, const char* name) {
    std::printf("%s %s\n", ok ? "PASS" : "FAIL", name);
    if (!ok) ++g_failures;
}
}

// Stand-ins for app_util.cpp, so nothing is read from or written to the user's app folder.
namespace app {
std::filesystem::path app_dir() { return g_dir; }
std::filesystem::path recovery_path() { return g_dir / L"proxy_recovery.json"; }
std::wstring utf8_to_wide(const std::string& text) {
    std::wstring out(MultiByteToWideChar(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), nullptr, 0), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), out.data(), static_cast<int>(out.size()));
    return out;
}
std::string wide_to_utf8(const std::wstring& text) {
    std::string out;
    for (const wchar_t c : text) out += static_cast<char>(c);
    return out;
}
void log_line(std::string_view level, std::string_view message) {
    std::printf("  log %.*s: %.*s\n", static_cast<int>(level.size()), level.data(), static_cast<int>(message.size()), message.data());
}
void log_network_activity(std::uint64_t, std::string_view, std::string_view, std::string_view, std::uint64_t, std::string_view) {
    ++g_network_log_lines;
}
}

namespace {
constexpr wchar_t kRealKey[] = L"Software\\Microsoft\\Windows\\CurrentVersion\\Internet Settings";
constexpr wchar_t kTestRoot[] = L"Software\\RLNameStudioTests";

std::string read_file(const std::filesystem::path& path) {
    std::ifstream in(path, std::ios::binary);
    return {std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
}

// ---- certificates ---------------------------------------------------------
X509* parse_certificate(const std::string& pem) {
    BIO* bio = BIO_new_mem_buf(pem.data(), static_cast<int>(pem.size()));
    X509* cert = PEM_read_bio_X509(bio, nullptr, nullptr, nullptr);
    BIO_free(bio);
    return cert;
}

PCCERT_CONTEXT to_windows(X509* cert) {
    unsigned char* der = nullptr;
    const int size = i2d_X509(cert, &der);
    PCCERT_CONTEXT context = CertCreateCertificateContext(X509_ASN_ENCODING, der, static_cast<DWORD>(size));
    OPENSSL_free(der);
    return context;
}

bool openssl_accepts(X509* ca, X509* leaf, const char* host) {
    X509_STORE* store = X509_STORE_new();
    X509_STORE_add_cert(store, ca);
    X509_STORE_CTX* context = X509_STORE_CTX_new();
    X509_STORE_CTX_init(context, store, leaf, nullptr);
    X509_STORE_CTX_set_default(context, "ssl_server");
    X509_VERIFY_PARAM_set1_host(X509_STORE_CTX_get0_param(context), host, 0);
    const bool ok = X509_verify_cert(context) == 1;
    X509_STORE_CTX_free(context);
    X509_STORE_free(store);
    return ok;
}

// Uses a private chain engine whose only root is the test CA; the real trust store is not touched.
bool windows_accepts(X509* ca, X509* leaf) {
    HCERTSTORE store = CertOpenStore(CERT_STORE_PROV_MEMORY, 0, 0, 0, nullptr);
    PCCERT_CONTEXT root = to_windows(ca);
    PCCERT_CONTEXT site = to_windows(leaf);
    CertAddCertificateContextToStore(store, root, CERT_STORE_ADD_ALWAYS, nullptr);
    CERT_CHAIN_ENGINE_CONFIG config{};
    config.cbSize = sizeof(config);
    config.hExclusiveRoot = store;
    HCERTCHAINENGINE engine = nullptr;
    CertCreateCertificateChainEngine(&config, &engine);
    char server_auth[] = szOID_PKIX_KP_SERVER_AUTH;
    LPSTR usages[] = {server_auth};
    CERT_CHAIN_PARA parameters{};
    parameters.cbSize = sizeof(parameters);
    parameters.RequestedUsage.dwType = USAGE_MATCH_TYPE_AND;
    parameters.RequestedUsage.Usage = {1, usages};
    PCCERT_CHAIN_CONTEXT chain = nullptr;
    const bool built = engine && CertGetCertificateChain(engine, site, nullptr, store, &parameters, 0, nullptr, &chain);
    const bool ok = built && chain->TrustStatus.dwErrorStatus == CERT_TRUST_NO_ERROR;
    if (chain) CertFreeCertificateChain(chain);
    if (engine) CertFreeCertificateChainEngine(engine);
    CertFreeCertificateContext(site);
    CertFreeCertificateContext(root);
    CertCloseStore(store, 0);
    return ok;
}

std::string unseal(const std::string& sealed) {
    DATA_BLOB in{static_cast<DWORD>(sealed.size()), reinterpret_cast<BYTE*>(const_cast<char*>(sealed.data()))};
    DATA_BLOB out{};
    if (!CryptUnprotectData(&in, nullptr, nullptr, nullptr, nullptr, CRYPTPROTECT_UI_FORBIDDEN, &out)) return {};
    std::string plain(reinterpret_cast<const char*>(out.pbData), out.cbData);
    LocalFree(out.pbData);
    return plain;
}

void test_certificates() {
    std::string error;
    CertificateManager manager;
    check(manager.is_available() && manager.is_restricted(), "a new CA is limited to Epic's domains");
    const std::string bundle = unseal(read_file(g_dir / L"ca_bundle.dat"));
    X509* ca = parse_certificate(bundle.substr(bundle.find("-----BEGIN CERTIFICATE")));
    check(ca != nullptr, "the CA can be read back");
    const struct { const char* host; bool allowed; } cases[] = {
        {"api.epicgames.dev", true},
        {"account-public-service-prod.ol.epicgames.com", true},
        {"google.com", false},
        {"epicgames.com.example.org", false},
    };
    for (const auto& item : cases) {
        std::string cert_pem, key_pem;
        check(manager.make_leaf_pem(item.host, cert_pem, key_pem, error), item.host);
        X509* leaf = parse_certificate(cert_pem);
        check(openssl_accepts(ca, leaf, item.host) == item.allowed, item.allowed ? "  OpenSSL accepts it" : "  OpenSSL rejects it");
        check(windows_accepts(ca, leaf) == item.allowed, item.allowed ? "  Windows accepts it" : "  Windows rejects it");
        X509_free(leaf);
    }
    X509_free(ca);
}

void test_key_storage() {
    std::string error, thumbprint, plain;
    const auto sealed_path = g_dir / L"ca_bundle.dat";
    const auto legacy_path = g_dir / L"ca_bundle.pem";
    {
        CertificateManager manager;
        thumbprint = manager.thumbprint_hex();
        const std::string raw = read_file(sealed_path);
        plain = unseal(raw);
        check(!raw.empty() && raw.find("PRIVATE KEY") == std::string::npos, "the key is not stored as plain text");
        check(plain.find("PRIVATE KEY") != std::string::npos, "this Windows account can read it");
        check(!std::filesystem::exists(legacy_path), "no plain-text file is created");
    }
    { CertificateManager manager; check(manager.thumbprint_hex() == thumbprint, "the same CA is loaded next time"); }

    // Upgrade from a version that stored the bundle as plain text.
    std::filesystem::remove(sealed_path);
    { std::ofstream(legacy_path, std::ios::binary) << plain; }
    {
        CertificateManager manager;
        check(manager.thumbprint_hex() == thumbprint, "an older bundle keeps its CA, so no reinstall is needed");
        check(std::filesystem::exists(sealed_path) && !std::filesystem::exists(legacy_path), "the plain-text file is replaced");
    }
    { CertificateManager manager; check(manager.thumbprint_hex() == thumbprint, "the converted bundle loads"); }

    { std::ofstream(sealed_path, std::ios::binary | std::ios::trunc) << "copied from another PC"; }
    {
        CertificateManager manager;
        check(manager.is_available() && manager.thumbprint_hex() != thumbprint, "an unreadable bundle is replaced by a new CA");
        thumbprint = manager.thumbprint_hex();
        check(manager.regenerate(error) && manager.thumbprint_hex() != thumbprint, "regenerate creates a different CA");
    }
}

// ---- Windows proxy settings, against a private registry key ----------------
std::vector<BYTE> read_value(const std::wstring& key, const wchar_t* name) {
    DWORD bytes = 0;
    if (RegGetValueW(HKEY_CURRENT_USER, key.c_str(), name, RRF_RT_ANY, nullptr, nullptr, &bytes) != ERROR_SUCCESS) return {};
    std::vector<BYTE> data(bytes);
    RegGetValueW(HKEY_CURRENT_USER, key.c_str(), name, RRF_RT_ANY, nullptr, data.data(), &bytes);
    data.resize(bytes);
    return data;
}

std::vector<std::vector<BYTE>> real_settings() {
    std::vector<std::vector<BYTE>> values;
    for (const auto* name : {L"ProxyEnable", L"ProxyServer", L"ProxyOverride", L"AutoConfigURL", L"AutoDetect"}) values.push_back(read_value(kRealKey, name));
    for (const auto* name : {L"DefaultConnectionSettings", L"SavedLegacySettings"}) values.push_back(read_value(std::wstring(kRealKey) + L"\\Connections", name));
    return values;
}

DWORD number(const wchar_t* name) {
    const auto data = read_value(RLNS_INTERNET_SETTINGS_KEY, name);
    return data.size() == sizeof(DWORD) ? *reinterpret_cast<const DWORD*>(data.data()) : 0xFFFFFFFF;
}
std::wstring text(const wchar_t* name) {
    const auto data = read_value(RLNS_INTERNET_SETTINGS_KEY, name);
    return data.empty() ? L"<none>" : std::wstring(reinterpret_cast<const wchar_t*>(data.data()));
}

void test_settings() {
    const auto real_before = real_settings();
    RegDeleteTreeW(HKEY_CURRENT_USER, kTestRoot);
    HKEY key = nullptr, connections = nullptr;
    RegCreateKeyExW(HKEY_CURRENT_USER, RLNS_INTERNET_SETTINGS_KEY, 0, nullptr, 0, KEY_ALL_ACCESS, nullptr, &key, nullptr);
    RegCreateKeyExW(key, L"Connections", 0, nullptr, 0, KEY_ALL_ACCESS, nullptr, &connections, nullptr);
    const auto set_text = [&](const wchar_t* name, const std::wstring& value) {
        RegSetValueExW(key, name, 0, REG_SZ, reinterpret_cast<const BYTE*>(value.c_str()), static_cast<DWORD>((value.size() + 1) * sizeof(wchar_t)));
    };
    const DWORD off = 0;
    RegSetValueExW(key, L"ProxyEnable", 0, REG_DWORD, reinterpret_cast<const BYTE*>(&off), sizeof(off));
    set_text(L"AutoConfigURL", L"http://example.test/own.pac");
    const BYTE blob[] = {0x46, 0, 0, 0, 7, 0, 0, 0, 1, 0, 0, 0, 0, 0, 0, 0};
    RegSetValueExW(connections, L"DefaultConnectionSettings", 0, REG_BINARY, blob, sizeof(blob));

    std::string error;
    WindowsProxySettings settings;
    const unsigned short port = kDefaultProxyPort + 1;
    const std::wstring address = L"127.0.0.1:" + std::to_wstring(port);
    check(settings.activate(port, error) && number(L"ProxyEnable") == 1 && text(L"ProxyServer") == address &&
          text(L"AutoConfigURL").starts_with(L"http://" + address + L"/rlnamestudio.pac?"), "the proxy is borrowed");
    check(settings.has_recovery_snapshot(), "a recovery snapshot exists meanwhile");
    // Windows rewrites this copy by itself while the proxy is on.
    const BYTE changed[] = {0x46, 0, 0, 0, 9, 0, 0, 0, 7, 0, 0, 0, 'x', 'y', 'z', 0};
    RegSetValueExW(connections, L"DefaultConnectionSettings", 0, REG_BINARY, changed, sizeof(changed));
    check(settings.restore(error) && number(L"ProxyEnable") == 0 && text(L"ProxyServer") == L"<none>" &&
          text(L"ProxyOverride") == L"<none>" && text(L"AutoConfigURL") == L"http://example.test/own.pac", "every value is put back");
    const auto copy = read_value(std::wstring(RLNS_INTERNET_SETTINGS_KEY) + L"\\Connections", L"DefaultConnectionSettings");
    check(copy.size() == sizeof(blob) && std::equal(copy.begin() + 8, copy.end(), blob + 8), "Windows' second copy is put back");
    check(copy.size() == sizeof(blob) && copy[4] == 10, "its change counter moves forward");
    check(!settings.has_recovery_snapshot(), "the snapshot is gone afterwards");

    check(settings.activate(kDefaultProxyPort, error), "borrowed again");
    set_text(L"ProxyServer", L"vpn:1");
    check(settings.restore(error) && text(L"ProxyServer") == L"vpn:1" && number(L"ProxyEnable") == 1 &&
          text(L"AutoConfigURL") == L"http://example.test/own.pac", "another program's new proxy is kept, our rule removed");
    check(settings.own_proxy() == "vpn:1", "the user's own proxy is recognised");

    check(settings.activate(kDefaultProxyPort, error), "borrowed once more");
    set_text(L"AutoConfigURL", L"http://new.test/");
    check(settings.restore(error) && text(L"ProxyServer") == L"vpn:1" && text(L"AutoConfigURL") == L"http://new.test/",
          "another program's new rule is kept, our proxy removed");

    RegCloseKey(connections);
    RegCloseKey(key);
    RegDeleteTreeW(HKEY_CURRENT_USER, kTestRoot);
    check(real_settings() == real_before, "the real Windows settings did not change");
}

// The app "crashes" here while the Windows proxy is borrowed. No clean-up code runs.
int crash_while_borrowing(bool put_back_first) {
    std::string error;
    WindowsProxySettings settings;
    if (!settings.activate(kDefaultProxyPort, error) || !proxy_guard::start(error)) return 2;
    if (put_back_first) { settings.restore(error); return 0; }
    Sleep(700);
    TerminateProcess(GetCurrentProcess(), 3);
    return 3;
}

DWORD run_self(const std::wstring& arguments) {
    wchar_t self[MAX_PATH]{};
    GetModuleFileNameW(nullptr, self, MAX_PATH);
    std::wstring command = L"\"" + std::wstring(self) + L"\" " + arguments;
    STARTUPINFOW startup{};
    startup.cb = sizeof(startup);
    PROCESS_INFORMATION process{};
    if (!CreateProcessW(self, command.data(), nullptr, nullptr, FALSE, 0, nullptr, nullptr, &startup, &process)) return 99;
    WaitForSingleObject(process.hProcess, 20000);
    DWORD code = 99;
    GetExitCodeProcess(process.hProcess, &code);
    CloseHandle(process.hThread);
    CloseHandle(process.hProcess);
    return code;
}

template <typename Condition>
bool wait_for(Condition condition);

void test_guard() {
    const auto real_before = real_settings();
    RegDeleteTreeW(HKEY_CURRENT_USER, kTestRoot);
    HKEY key = nullptr;
    RegCreateKeyExW(HKEY_CURRENT_USER, RLNS_INTERNET_SETTINGS_KEY, 0, nullptr, 0, KEY_ALL_ACCESS, nullptr, &key, nullptr);
    const DWORD off = 0;
    RegSetValueExW(key, L"ProxyEnable", 0, REG_DWORD, reinterpret_cast<const BYTE*>(&off), sizeof(off));
    SetEnvironmentVariableW(L"RLNS_TEST_DIR", g_dir.c_str());
    const WindowsProxySettings settings;

    check(run_self(L"crash") == 3, "the app ends without cleaning up");
    check(wait_for([&] { return !settings.has_recovery_snapshot(); }), "the guard notices");
    check(number(L"ProxyEnable") == 0 && text(L"ProxyServer") == L"<none>" && text(L"AutoConfigURL") == L"<none>", "the Windows proxy is put back");
    check(run_self(L"no-crash") == 0 && number(L"ProxyEnable") == 0 && !settings.has_recovery_snapshot(), "a normal start is not disturbed");
    Sleep(1200);
    check(number(L"ProxyEnable") == 0 && text(L"ProxyServer") == L"<none>", "and stays that way");
    RegCloseKey(key);
    RegDeleteTreeW(HKEY_CURRENT_USER, kTestRoot);
    check(real_settings() == real_before, "the real Windows settings did not change");
}

// ---- deadzones -----------------------------------------------------------------
std::string file_text(const std::filesystem::path& path) {
    std::ifstream in(path, std::ios::binary);
    return {std::istreambuf_iterator<char>(in), {}};
}

void test_deadzones() {
    using game_deadzones::edit;
    const std::string head = "[Engine.PlayerInput]\r\nLookRightScale=300\r\n\r\n[TAGame.PlayerInput_TA]\r\nGamepadDeadzone=0.3\r\n"
        "GamepadDeadzones=( Type=IPT_360, Key=XboxTypeS_RightTriggerAxis, DeadZone=0.1 )\r\n"
        "GamepadDeadzones=( Type=IPT_PS4, Key=XboxTypeS_RightTriggerAxis, DeadZone=0.1 )\r\n";
    const std::string tail = "\r\n[ProjectX.ControlPreset_X]\r\nPCBindings=( Action=\"SteerRight\", Key=\"D\" )\r\n";
    const auto lines = [](const std::string& stick, const std::string& value) {
        std::string out;
        for (const char* type : {"IPT_360", "IPT_PS4"}) for (const char* axis : {"X", "Y"})
            out += std::string("GamepadDeadzones=( Type=") + type + ", Key=XboxTypeS_" + stick + axis + ", DeadZone=" + value + " )\r\n";
        return out;
    };
    std::string error;
    const std::string original = head + tail;
    const std::string right = edit(original, {std::nullopt, 0.3}, error);
    check(error.empty() && right == head + lines("Right", "0.30") + tail, "the right stick gets its own deadzone, nothing else changes");
    check(edit(right, {std::nullopt, 0.3}, error) == right, "saving again changes nothing");
    check(edit(right, {std::nullopt, 0.05}, error) == head + lines("Right", "0.05") + tail, "a new value replaces the old one");
    check(edit(right, {0.12, std::nullopt}, error) == head + lines("Right", "0.30") + lines("Left", "0.12") + tail, "the sticks are separate");
    check(edit(right, {std::nullopt, 0.0}, error) == original, "0 gives the stick back to the game");
    check(edit(right, {}, error) == right, "an unused stick is left alone");
    using game_deadzones::change_for;
    const auto off = change_for(0.0, 0.3, false, std::nullopt), on = change_for(0.0, 0.3, true, std::nullopt);
    check(edit(right, off, error) == original, "switched off, the game goes back to its own setting");
    check(edit(original, on, error) == right, "switched on again, the value returns");
    check(!on.left && !change_for(0.0, 0.0, true, std::nullopt).right, "a stick that was never set is not touched");
    check(change_for(0.0, 0.0, true, game_deadzones::Change{0.0, 0.3}).right == 0.0, "moving a slider to 0 removes the setting");
    std::string spaced = "[tagame.playerinput_ta]\nGamepadDeadzones=(Type=IPT_PS4,Key=xboxtypes_rightx,DeadZone=0.9)";
    check(edit(spaced, {std::nullopt, 0.0}, error) == "[tagame.playerinput_ta]\n", "spacing and capitals do not matter");
    check(edit("[Engine.PlayerInput]\r\n", {std::nullopt, 0.3}, error).empty() && !error.empty(), "a file without the section is refused");
    check(edit(original, {std::nullopt, 1.5}, error).empty() && !error.empty(), "an impossible value is refused");

    const auto file = g_dir / "TAInput.ini", backup = g_dir / "backup.ini";
    check(!game_deadzones::apply(file, backup, {std::nullopt, 0.3}, error) && !std::filesystem::exists(file), "a missing file is not created");
    std::ofstream(file, std::ios::binary) << original;
    check(game_deadzones::apply(file, backup, {std::nullopt, 0.3}, error) && file_text(file) == right, "the file is updated");
    check(game_deadzones::apply(file, backup, {std::nullopt, 0.1}, error) && file_text(backup) == original, "the backup stays the original");
    check(game_deadzones::apply(file, backup, {std::nullopt, 0.0}, error) && file_text(file) == original, "and it can be undone");
    SetFileAttributesW(file.c_str(), FILE_ATTRIBUTE_READONLY);
    const bool refused = !game_deadzones::apply(file, backup, {std::nullopt, 0.3}, error);
    check(refused && !error.empty() && file_text(file) == original, "a read-only file is respected");
    SetFileAttributesW(file.c_str(), FILE_ATTRIBUTE_NORMAL);
    check(std::distance(std::filesystem::directory_iterator(g_dir), {}) == 2, "no temporary files are left");
}

// ---- controllers ----------------------------------------------------------------
void test_controllers() {
    using namespace game_controllers;
    check(bluetooth_address(L"BTHENUM\\{00001124-0000-1000-8000-00805F9B34FB}_VID&0002054C_PID&09CC\\8&1A2B3C&0&0123456789AB_C00000000") == L"0123456789AB", "address of a connected Bluetooth controller");
    check(bluetooth_address(L"bthenum\\dev_0123456789ab\\8&1a2b3c&0&bluetoothdevice_0123456789ab") == L"0123456789AB", "address of a Bluetooth device");
    check(bluetooth_address(L"BTHLEDEVICE\\{00001812-0000-1000-8000-00805F9B34FB}_DEV_VID&02045E_PID&0B13_REV&0509_0123456789AB\\9&1&0&001C") == L"0123456789AB", "address of a Bluetooth LE controller");
    check(bluetooth_address(L"USB\\VID_054C&PID_09CC\\5&123&0&1").empty() && bluetooth_address(L"BTHENUM\\X").empty() && bluetooth_address(L"").empty(), "USB and odd ids have no address");
    check(device_id_from_path(L"\\\\?\\HID#VID_054C&PID_09CC&MI_03#8&1&0&0000#{4d1e55b2-f16f-11cf-88cb-001111000030}") == L"HID\\VID_054C&PID_09CC&MI_03\\8&1&0&0000", "input is matched to its device");
    check(device_id_from_path(L"nonsense").empty(), "an odd path is ignored");
    check(controller_name(L"HID\\{00001124-0000-1000-8000-00805F9B34FB}_VID&0002054C_PID&09CC\\1", "Wireless Controller") == "PlayStation 4 controller" &&
          controller_name(L"HID\\VID_054C&PID_0CE6&MI_03\\1", "x") == "PlayStation 5 controller" && controller_name(L"HID\\VID_1234&PID_0CE6\\1", "Pad") == "Pad", "names");
    std::string error;
    check(!disconnect(L"USB\\ROOT_HUB30\\4&1&0&0", nullptr, error) && !error.empty(), "only controllers can be disconnected");
    check(!connect(L"bluetooth:000000000000", nullptr, error) && !error.empty(), "an unknown controller cannot be connected");
    int code = 0;
    check(run_helper_if_requested(L"app.exe --controller-off \"USB\\ROOT_HUB30\\4&1&0&0\"", code) && code != 0, "the elevated helper refuses other devices");
    check(!run_helper_if_requested(L"app.exe", code) && !run_helper_if_requested(L"app.exe --controller-off", code), "a normal start is not a helper");
    list(); // Must not fail on a PC without Bluetooth, such as the build server.
}

// ---- names --------------------------------------------------------------------
void test_names() {
    const std::string me = "0123456789abcdef0123456789abcdef", friend_id = "fedcba9876543210fedcba9876543210";
    const std::string path = "/epic/id/v2/sdk/accounts?accountId=";
    const auto profile = [](const std::string& id, const std::string& name) {
        return R"([{"accountId":")" + id + R"(","displayName":")" + name + R"("}])";
    };
    check(account_from_login("/epic/oauth/v2/token", R"({"access_token":"x","account_id":")" + me + R"("})") == me, "your account is recognised at login");
    check(account_from_login("/epic/id/v2/sdk/accounts", R"({"account_id":")" + friend_id + R"("})").empty(), "other responses cannot claim to be a login");
    check(account_from_login("/epic/oauth/v2/token", R"({"access_token":"x"})").empty(), "a login without an account is ignored");
    check(account_from_login("/epic/oauth/v2/token", R"({"account_id":)").empty(), "broken data is ignored");

    std::string body = profile(me, "Real");
    check(rewrite_profile(body, path + me, "New", me) == NameResult::Changed && body == profile(me, "New"), "your own name is changed");
    check(rewrite_profile(body, path + me, "New", me) == NameResult::AlreadySet, "it is not changed twice");
    body = profile(friend_id, "Friend");
    check(rewrite_profile(body, path + friend_id, "New", me) == NameResult::SomeoneElse && body == profile(friend_id, "Friend"), "a friend looked up alone keeps their name");
    body = R"({"displayName":"Friend"})";
    check(rewrite_profile(body, path + friend_id, "New", me) == NameResult::SomeoneElse, "a friend known only from the request keeps their name");
    body = R"({"id":")" + me + R"(","displayName":"Real"})";
    check(rewrite_profile(body, "/account/api/public/account/" + me, "New", me) == NameResult::Changed, "the older account service works too");
    body = R"([{"accountId":")" + me + R"(","displayName":"Real"},{"accountId":")" + friend_id + R"(","displayName":"Friend"}])";
    const std::string list = body;
    check(rewrite_profile(body, path + me + "&accountId=" + friend_id, "New", me) == NameResult::NoProfile && body == list, "lists of players are not touched");
    body = profile(me, "Real");
    check(rewrite_profile(body, path + me, "New", "") == NameResult::Changed, "the name still works before a login was seen");
}

// ---- proxy ------------------------------------------------------------------
struct RunningProxy {
    CertificateManager certificates;
    ProxyServer server{certificates};
    bool started = false;
    RunningProxy() { std::string error; started = server.start("Test", error); check(started, "the listener starts"); }
    ~RunningProxy() { server.stop(); }
};

std::wstring route(unsigned short port, const wchar_t* url) {
    static int serial = 0;
    const std::wstring rule = L"http://127.0.0.1:" + std::to_wstring(port) + L"/rlnamestudio.pac?" + std::to_wstring(++serial);
    HINTERNET session = WinHttpOpen(L"rlns-tests", WINHTTP_ACCESS_TYPE_NO_PROXY, nullptr, nullptr, 0);
    WINHTTP_AUTOPROXY_OPTIONS options{};
    options.dwFlags = WINHTTP_AUTOPROXY_CONFIG_URL;
    options.lpszAutoConfigUrl = rule.c_str();
    WINHTTP_PROXY_INFO info{};
    std::wstring result = L"error";
    if (WinHttpGetProxyForUrl(session, url, &options, &info)) {
        result = info.dwAccessType == WINHTTP_ACCESS_TYPE_NO_PROXY ? L"DIRECT" : info.lpszProxy;
        if (info.lpszProxy) GlobalFree(info.lpszProxy);
        if (info.lpszProxyBypass) GlobalFree(info.lpszProxyBypass);
    }
    WinHttpCloseHandle(session);
    return result;
}

void send_request(unsigned short port, const std::string& request) {
    SOCKET client = socket(AF_INET, SOCK_STREAM, 0);
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_port = htons(port);
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (connect(client, reinterpret_cast<const sockaddr*>(&address), sizeof(address)) == 0) {
        send(client, request.data(), static_cast<int>(request.size()), 0);
        char reply[512];
        recv(client, reply, sizeof(reply), 0);
    }
    closesocket(client);
}

template <typename Condition>
bool wait_for(Condition condition) {
    for (int i = 0; i < 200; ++i) {
        if (condition()) return true;
        Sleep(100);
    }
    return condition();
}

void test_routing() {
    RunningProxy proxy;
    const auto port = proxy.server.port();
    const std::wstring app = L"127.0.0.1:" + std::to_wstring(port);
    check(route(port, L"https://api.epicgames.dev/x") == app, "Epic's API goes through the app");
    check(route(port, L"https://account-public-service-prod.ol.epicgames.com/") == app, "Epic's account service goes through the app");
    check(route(port, L"https://example.com/") == L"DIRECT", "other sites go direct");
    check(route(port, L"https://store.epicgames.com/") == L"DIRECT", "the Epic store goes direct");
    check(route(port, L"http://127.0.0.1:3000/") == L"DIRECT", "local apps go direct");
    proxy.server.set_other_route("corp:3128");
    check(route(port, L"https://example.com/") == L"corp:3128", "the user's own proxy is kept for other sites");
    check(proxy.server.diagnostics().recent_activity.empty(), "fetching the rule is not recorded");
}

void test_privacy() {
    RunningProxy proxy;
    const auto port = proxy.server.port();
    send_request(port, "CONNECT 127.0.0.1:1 HTTP/1.1\r\n\r\n");
    send_request(port, "GET http://127.0.0.1:1/secret HTTP/1.1\r\nHost: 127.0.0.1:1\r\n\r\n");
    check(wait_for([&] { return proxy.server.diagnostics().recent_activity.size() >= 2; }), "both connections finished");
    const auto state = proxy.server.diagnostics();
    bool hidden = state.last_host.empty() && state.last_error.find("127.0.0.1") == std::string::npos;
    for (const auto& item : state.recent_activity) hidden = hidden && item.host == "Another app" && item.detail.find("127.0.0.1") == std::string::npos;
    check(hidden, "sites used by other apps are not shown");
    if (!hidden) {
        std::printf("  last host: '%s', last error: '%s'\n", state.last_host.c_str(), state.last_error.c_str());
        for (const auto& item : state.recent_activity) std::printf("  shown: %s | %s | %s\n", item.host.c_str(), item.route.c_str(), item.detail.c_str());
    }
    check(g_network_log_lines == 0, "sites used by other apps are not logged");
    check(state.intercepted_connections == 0, "other apps are never decrypted");
}

// A copy of this program plays the launcher: it starts slowly, connects, and closes after a while.
int play_launcher(const std::string& port_text) {
    Sleep(1500);
    WSADATA data{};
    WSAStartup(MAKEWORD(2, 2), &data);
    if (const int port = std::atoi(port_text.c_str()); port != 0) {
        SOCKET client = socket(AF_INET, SOCK_STREAM, 0);
        sockaddr_in address{};
        address.sin_family = AF_INET;
        address.sin_port = htons(static_cast<unsigned short>(port));
        address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        connect(client, reinterpret_cast<const sockaddr*>(&address), sizeof(address));
        Sleep(5000);
    }
    return 0;
}

void test_launcher() {
    WSADATA data{};
    WSAStartup(MAKEWORD(2, 2), &data);
    SOCKET server = socket(AF_INET, SOCK_STREAM, 0);
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    int length = sizeof(address);
    bind(server, reinterpret_cast<const sockaddr*>(&address), sizeof(address));
    listen(server, 4);
    getsockname(server, reinterpret_cast<sockaddr*>(&address), &length);

    wchar_t self[MAX_PATH]{};
    GetModuleFileNameW(nullptr, self, MAX_PATH);
    store_launcher::Launcher launcher;
    launcher.process_name = L"RLNSTestLauncher.exe";
    launcher.executable = (std::filesystem::path(self).parent_path() / L"as-game" / launcher.process_name).wstring();
    launcher.arguments = L"play-launcher " + std::to_wstring(ntohs(address.sin_port));
    store_launcher::WaitOptions options;
    options.timeout_ms = 10000;
    options.settle_ms = 1000;
    options.allow_loopback = true;
    std::string error;

    check(!store_launcher::is_running(launcher), "a closed launcher is seen as closed");
    const ULONGLONG started = GetTickCount64();
    check(store_launcher::open_and_wait(launcher, options, error), "it is opened and becomes ready");
    check(GetTickCount64() - started >= 2500, "the wait lasts until it is online and settled");
    check(store_launcher::is_running(launcher), "it is still open when the game may start");
    check(wait_for([&] { return !store_launcher::is_running(launcher); }), "the stand-in closes");

    launcher.arguments = L"play-launcher 0"; // Closes without ever connecting.
    options.timeout_ms = 3000;
    check(!store_launcher::open_and_wait(launcher, options, error) && !error.empty(), "a launcher that closes again is reported");
    launcher.executable.clear();
    check(!store_launcher::open_and_wait(launcher, options, error) && !error.empty(), "a missing launcher is reported");
    check(store_launcher::for_uri(L"steam://rungameid/252950").process_name == L"steam.exe", "Steam addresses use Steam");
    check(store_launcher::for_uri(L"com.epicgames.launcher://apps/x").process_name == L"EpicGamesLauncher.exe", "Epic addresses use Epic");
    closesocket(server);
}

// Pretend PCs in the test folder: nothing here depends on what is installed on this one.
void test_library() {
    using game_library::Store;
    const auto write = [](const std::filesystem::path& path, const std::string& content) {
        std::filesystem::create_directories(path.parent_path());
        std::ofstream(path, std::ios::binary) << content;
    };
    const auto escaped = [](const std::filesystem::path& path) {
        std::string out;
        for (const char8_t c : path.u8string()) { if (c == u8'\\') out += '\\'; out += static_cast<char>(c); }
        return out;
    };
    const auto install = [&](const std::filesystem::path& dir) { write(dir / L"Binaries" / L"Win64" / L"RocketLeague.exe", "x"); };
    std::wstring uri;
    std::string error;
    const auto find = [&](const game_library::Folders& pc, Store store = Store::automatic, std::vector<std::wstring> running = {}) {
        return game_library::launch_uri(store, running, pc, uri, error);
    };
    const std::wstring steam_uri = L"steam://rungameid/252950";
    const std::wstring epic_uri = L"com.epicgames.launcher://apps/ns%3Aitem%3ASugar?action=launch&silent=true";

    const auto none = g_dir / L"none";
    check(!find({none, none, {}}) && error.find("Epic Games or Steam") != std::string::npos, "no install gives a message about both stores");
    check(!find({}), "missing folders are handled");

    const auto current = g_dir / L"current";
    const auto game = g_dir / L"J\u00f6rg \u6e38\u620f" / L"rocketleague"; // Names outside plain English.
    const auto journal = current / L"com.epicgames.eglv2" / L"installations.jsonl";
    const std::string record = R"({"installationId":"1","artifactId":"Sugar","platform":"Windows","namespace":"ns","itemId":"item","dir":")" + escaped(game) + "\"}\n";
    write(journal, "[1]\n{\"installationId\":\"0\",\"deleted\":7,\"artifactId\":5}\n" + record + "{\"torn");
    check(!find({current, none, {}}), "an Epic record without the game's files is not used");
    install(game);
    check(find({current, none, {}}) && uri == epic_uri, "current Epic launcher, with damaged records around it");
    write(journal, record + R"({"installationId":"1","deleted":true})" + "\n");
    check(!find({current, none, {}}), "an uninstalled Epic game is not used");
    write(journal, record);

    const auto older = g_dir / L"older";
    const auto manifests = older / L"Epic" / L"EpicGamesLauncher" / L"Data" / L"Manifests";
    const auto item = [&](const std::filesystem::path& dir) {
        return R"({"AppName":"Sugar","CatalogNamespace":"ns","CatalogItemId":"item","InstallLocation":")" + escaped(dir) + "\"}";
    };
    write(manifests / L"a.item", "broken");
    write(manifests / L"b.item", item(g_dir / L"gone"));
    check(!find({none, older, {}}), "an old Epic record of a deleted game is not used");
    write(manifests / L"c.item", item(game));
    check(find({none, older, {}}) && uri == epic_uri, "older Epic launcher, after broken and old records");

    const auto steam = g_dir / L"Steam";
    const auto drive = g_dir / L"second drive";
    write(steam / L"steamapps" / L"libraryfolders.vdf", "\"libraryfolders\" { \"0\" { \"path\" \"" + escaped(steam) + "\" } \"1\" { \"path\" \"" + escaped(drive) + "\" } }");
    check(!find({none, none, steam}), "Steam without the game");
    write(drive / L"steamapps" / L"appmanifest_252950.acf", "x");
    check(find({none, none, steam}) && uri == steam_uri, "Steam game in a second library");
    check(!find({none, none, steam}, Store::epic) && error.find("installed through Steam") != std::string::npos, "Epic chosen but only Steam has it");
    check(!find({current, none, {}}, Store::steam) && error.find("installed through Epic Games") != std::string::npos, "Steam chosen but only Epic has it");

    const game_library::Folders both{current, none, steam};
    check(find(both) && uri == epic_uri, "both installed: automatic uses Epic");
    check(find(both, Store::steam) && uri == steam_uri, "both installed: Steam can be chosen");
    const std::wstring steam_game = L"D:\\SteamLibrary\\SteamApps\\common\\rocketleague\\Binaries\\Win64\\RocketLeague.exe";
    check(find(both, Store::automatic, {steam_game}) && uri == steam_uri, "a running Steam game restarts from Steam");
    check(find(both, Store::epic, {steam_game}) && uri == epic_uri, "a chosen store wins over the running one");
    check(find({none, none, {}}, Store::automatic, {L"E:\\Epic Games\\rocketleague\\Binaries\\Win64\\RocketLeague.exe"}) &&
          uri.starts_with(L"com.epicgames.launcher:"), "a running Epic game is enough");
    check(game_library::store_from_text("nonsense") == Store::automatic && game_library::store_from_text(game_library::store_text(Store::steam)) == Store::steam, "the saved choice is read back");
}

// Updates a pretend app in the test folder. Nothing is downloaded.
void test_update() {
    const auto write = [](const std::filesystem::path& path, const std::string& content) { std::ofstream(path, std::ios::binary) << content; };
    const auto zip_of = [&](const std::string& content) { // Made with the same Windows tool that unpacks it.
        std::filesystem::create_directories(g_dir / L"zip");
        write(g_dir / L"zip" / L"RLNameStudio.exe", content);
        write(g_dir / L"zip" / L"PORTABLE-README.txt", "x");
        const std::wstring command = L"%SystemRoot%\\System32\\tar.exe -a -cf \"" + (g_dir / L"zip.zip").wstring() + L"\" -C \"" + (g_dir / L"zip").wstring() + L"\" RLNameStudio.exe PORTABLE-README.txt";
        check(_wsystem(command.c_str()) == 0, "a test ZIP is made");
        return read_file(g_dir / L"zip.zip");
    };
    const auto hash_of = [](const std::string& data) {
        unsigned char hash[32]{};
        EVP_Digest(data.data(), data.size(), hash, nullptr, EVP_sha256(), nullptr);
        std::string out;
        char text[3];
        for (const unsigned char byte : hash) { std::snprintf(text, sizeof(text), "%02x", byte); out += text; }
        return out;
    };
    const auto folder = g_dir / L"J\u00f6rg (1)"; // The app may be renamed and sit in any folder.
    std::filesystem::create_directories(folder);
    const auto app = folder / L"my app.exe";
    const auto staging = g_dir / L"data" / L"update";
    const std::string old_version = "MZ old version";
    write(app, old_version);
    const auto file_id = [&] { // Stays the same only when the file itself is kept, and with it its place on the desktop.
        const HANDLE file = CreateFileW(app.c_str(), 0, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, 0, nullptr);
        BY_HANDLE_FILE_INFORMATION info{};
        GetFileInformationByHandle(file, &info);
        CloseHandle(file);
        return (static_cast<std::uint64_t>(info.nFileIndexHigh) << 32) | info.nFileIndexLow;
    };
    const auto only_file = [&] { return std::distance(std::filesystem::directory_iterator(folder), std::filesystem::directory_iterator()) == 1; };

    const std::string new_version = read_file(self_update::this_program());
    const std::string good_zip = zip_of(new_version);
    const std::string base = "https://github.com/pitxyqq/RLNameStudio/releases/download/v9.0.0/";
    update::ReleaseInfo release;
    release.latest_version = "9.0.0";
    release.asset_url = base + "RLNameStudio-Portable.zip";
    release.checksum_url = release.asset_url + ".sha256";
    release.asset_digest = "sha256:" + hash_of(good_zip);
    std::string zip = good_zip, checksum = hash_of(good_zip) + "  RLNameStudio-Portable.zip\n", error;
    bool online = true;
    int downloads = 0;
    const auto download = [&](const std::string& url, std::uint64_t, const self_update::Progress&, std::string& body, std::string& problem) {
        ++downloads;
        if (!online) { problem = "offline"; return false; }
        body = url.ends_with(".sha256") ? checksum : zip;
        return true;
    };
    const auto prepare = [&] { error.clear(); return self_update::prepare(release, app, staging, download, {}, error); };
    const auto refused = [&](const char* name) {
        check(!prepare() && !error.empty() && read_file(app) == old_version && !std::filesystem::exists(staging) && only_file(), name);
    };

    zip[zip.size() / 2] ^= 1;
    refused("a changed download is refused");
    zip = good_zip.substr(0, good_zip.size() / 2);
    refused("half a download is refused");
    zip = good_zip;
    checksum = "<html>not found</html>";
    refused("an invalid SHA-256 file is refused");
    checksum = std::string(64, '0');
    refused("a wrong SHA-256 file is refused");
    checksum = hash_of(good_zip);
    release.asset_digest = "sha256:" + std::string(64, '0');
    refused("a different SHA-256 from GitHub is refused");
    release.asset_digest.clear();
    online = false;
    refused("no internet is reported");
    online = true;
    zip = zip_of("not a program");
    checksum = hash_of(zip);
    refused("a file that is not a program is refused");
    zip = good_zip;
    checksum = hash_of(zip);

    downloads = 0;
    const auto good = release;
    release.asset_url = "https://example.com/RLNameStudio-Portable.zip";
    refused("another website is refused");
    release = good;
    release.checksum_url.clear();
    refused("a release without a SHA-256 file is refused");
    release = good;
    release.latest_version = "8.0.0";
    refused("a file from another release is refused");
    release = good;
    check(downloads == 0, "nothing was downloaded for those");
    check(!self_update::prepare(release, g_dir / L"missing folder" / L"app.exe", staging, download, {}, error) && downloads == 0, "an app that is not there is noticed first");
    SetFileAttributesW(app.c_str(), FILE_ATTRIBUTE_READONLY);
    check(!prepare() && downloads == 0, "a file that may not be changed is noticed first");
    SetFileAttributesW(app.c_str(), FILE_ATTRIBUTE_NORMAL);
    std::string body;
    check(!self_update::https_download("http://github.com/x", 10, {}, body, error) && !error.empty(), "an address without HTTPS is refused");

    const auto id = file_id();
    check(prepare() && read_file(app) == old_version && only_file(), "a good download changes nothing next to the app");
    {
        const HANDLE in_use = CreateFileW(app.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);
        check(!self_update::install(app, staging, 300, error) && !error.empty() && read_file(app) == old_version, "an app that stays open is not changed");
        CloseHandle(in_use);
    }
    check(self_update::install(app, staging, 300, error) && read_file(app) == new_version, "the new version is written");
    check(file_id() == id && only_file(), "it is still the same file, so its desktop icon stays in place");
    check(self_update::restore(app, staging) && read_file(app) == old_version && file_id() == id, "the old version can be put back");
    write(staging / L"new.exe", "");
    check(!self_update::install(app, staging, 300, error) && read_file(app) == old_version, "a missing new version leaves the old one in place");
    write(folder / L"my app.update-old", "x"); // From v2.7.0 or v2.7.1.
    check(self_update::clean_up(app, staging) && !std::filesystem::exists(staging) && only_file() && read_file(app) == old_version, "leftovers are deleted afterwards");
    check(self_update::clean_up(app, staging), "nothing left to delete is fine");
    check(!self_update::run_if_requested(L"app.exe") && !self_update::run_if_requested(L"app.exe --other 1 x"), "a normal start is not an update");
    check(!self_update::start(folder / L"none.exe", error) && !error.empty(), "a program that cannot start is reported");
}

// Runs from a copy of this program named RocketLeague.exe.
void test_game_inspection() {
    RunningProxy proxy;
    // The client disconnects before the TLS handshake, so nothing is sent to Epic.
    send_request(proxy.server.port(), "CONNECT api.epicgames.dev:443 HTTP/1.1\r\n\r\n");
    check(wait_for([&] { return proxy.server.diagnostics().intercepted_connections == 1; }), "the game's name lookup is inspected");
}
}

int main(int argc, char** argv) {
    const std::string group = argc > 1 ? argv[1] : "";
    if (group == "play-launcher") return play_launcher(argc > 2 ? argv[2] : "0");
    wchar_t shared[MAX_PATH]{};
    if (GetEnvironmentVariableW(L"RLNS_TEST_DIR", shared, MAX_PATH) != 0) { // Started by the guard test.
        g_dir = shared;
        if (proxy_guard::run_if_requested(GetCommandLineW())) return 0;
        if (group == "crash" || group == "no-crash") return crash_while_borrowing(group == "no-crash");
    }
    g_dir = std::filesystem::temp_directory_path() / ("rlns-tests-" + group + "-" + std::to_string(GetCurrentProcessId()));
    std::filesystem::create_directories(g_dir);
    if (group == "certificates") test_certificates();
    else if (group == "key-storage") test_key_storage();
    else if (group == "settings") test_settings();
    else if (group == "routing") test_routing();
    else if (group == "privacy") test_privacy();
    else if (group == "launcher") test_launcher();
    else if (group == "names") test_names();
    else if (group == "guard") test_guard();
    else if (group == "deadzones") test_deadzones();
    else if (group == "controllers") test_controllers();
    else if (group == "library") test_library();
    else if (group == "update") test_update();
    else if (group == "game-inspection") test_game_inspection();
    else check(false, "usage: rlns_tests certificates|key-storage|settings|routing|privacy|launcher|names|guard|deadzones|controllers|library|update|game-inspection");
    std::error_code ignored;
    std::filesystem::remove_all(g_dir, ignored); // Created above, unique to this process.
    std::printf("failures: %d\n", g_failures);
    return g_failures == 0 ? 0 : 1;
}
