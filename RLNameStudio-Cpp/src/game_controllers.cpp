#include "game_controllers.h"
#include "app_util.h"

#include <winioctl.h>
#include <bluetoothapis.h>
#include <cfgmgr32.h>
#include <shellapi.h>
#include <algorithm>
#include <cwchar>
#include <cwctype>

namespace game_controllers {
namespace {
constexpr wchar_t kTurnOff[] = L"--controller-off";
constexpr wchar_t kTurnOn[] = L"--controller-on";
constexpr DWORD kDisconnectLink = 0x41000C; // IOCTL_BTH_DISCONNECT_DEVICE (bthioctl.h)
enum ExitCode : int { kDone = 0, kRefused = 5, kUnknownDevice = 6 };

std::wstring upper(std::wstring text) {
    std::transform(text.begin(), text.end(), text.begin(), [](wchar_t c) { return static_cast<wchar_t>(std::towupper(c)); });
    return text;
}

bool is_address(const std::wstring& text) {
    return text.size() == 12 && std::all_of(text.begin(), text.end(), [](wchar_t c) { return std::iswxdigit(c) != 0; });
}

std::wstring node_id(DEVINST node) {
    wchar_t id[MAX_DEVICE_ID_LEN]{};
    return CM_Get_Device_IDW(node, id, MAX_DEVICE_ID_LEN, 0) == CR_SUCCESS ? id : L"";
}

// All strings of a text property, separated by '\n'.
std::wstring property(DEVINST node, ULONG name) {
    ULONG type = 0, bytes = 0;
    if (CM_Get_DevNode_Registry_PropertyW(node, name, &type, nullptr, &bytes, 0) != CR_BUFFER_SMALL || bytes < sizeof(wchar_t)) return {};
    std::wstring value(bytes / sizeof(wchar_t), L'\0');
    if (CM_Get_DevNode_Registry_PropertyW(node, name, &type, value.data(), &bytes, 0) != CR_SUCCESS) return {};
    while (!value.empty() && value.back() == L'\0') value.pop_back();
    std::replace(value.begin(), value.end(), L'\0', L'\n');
    return value;
}

bool is_disabled(DEVINST node) {
    ULONG status = 0, problem = 0;
    return CM_Get_DevNode_Status(&status, &problem, node, 0) == CR_SUCCESS && (status & DN_HAS_PROBLEM) && problem == CM_PROB_DISABLED;
}

bool present(const std::wstring& id) {
    DEVINST node = 0;
    return CM_Locate_DevNodeW(&node, const_cast<DEVINSTID_W>(id.c_str()), CM_LOCATE_DEVNODE_NORMAL) == CR_SUCCESS;
}

std::string bluetooth_name(const std::wstring& address) {
    BLUETOOTH_DEVICE_INFO info{};
    info.dwSize = sizeof(info);
    info.Address.ullLong = std::wcstoull(address.c_str(), nullptr, 16);
    return BluetoothGetDeviceInfo(nullptr, &info) == ERROR_SUCCESS ? app::wide_to_utf8(info.szName) : std::string{};
}

std::vector<std::wstring> device_ids(const wchar_t* enumerator, ULONG filter) {
    for (int attempt = 0; attempt < 3; ++attempt) { // The list can grow between the two calls.
        ULONG length = 0;
        if (CM_Get_Device_ID_List_SizeW(&length, enumerator, filter) != CR_SUCCESS) return {};
        std::vector<wchar_t> buffer(length + 1024);
        if (CM_Get_Device_ID_ListW(enumerator, buffer.data(), static_cast<ULONG>(buffer.size()), filter) != CR_SUCCESS) continue;
        std::vector<std::wstring> ids;
        for (const wchar_t* id = buffer.data(); *id; id += std::wcslen(id) + 1) ids.emplace_back(id);
        return ids;
    }
    return {};
}

bool close_bluetooth_link(const std::wstring& address) {
    ULONGLONG target = std::wcstoull(address.c_str(), nullptr, 16);
    BLUETOOTH_FIND_RADIO_PARAMS params{sizeof(params)};
    HANDLE radio = nullptr;
    const HBLUETOOTH_RADIO_FIND search = BluetoothFindFirstRadio(&params, &radio);
    if (!search) return false;
    bool closed = false;
    do {
        DWORD returned = 0;
        if (DeviceIoControl(radio, kDisconnectLink, &target, sizeof(target), nullptr, 0, &returned, nullptr)) closed = true;
        CloseHandle(radio);
    } while (BluetoothFindNextRadio(search, &radio));
    BluetoothFindRadioClose(search);
    return closed;
}

bool find(const std::wstring& id, Controller& found) {
    for (auto& item : list()) {
        if (upper(item.id) == upper(id)) { found = std::move(item); return true; }
    }
    return false;
}

bool switch_with_permission(const wchar_t* action, const std::wstring& id, HWND owner, std::string& error) {
    std::wstring self(32768, L'\0');
    const DWORD length = GetModuleFileNameW(nullptr, self.data(), static_cast<DWORD>(self.size()));
    if (length == 0 || length >= self.size() || id.find(L'"') != std::wstring::npos) { error = "This controller cannot be changed."; return false; }
    self.resize(length);
    const std::wstring parameters = std::wstring(action) + L" \"" + id + L"\"";
    SHELLEXECUTEINFOW info{};
    info.cbSize = sizeof(info);
    info.fMask = SEE_MASK_NOCLOSEPROCESS | SEE_MASK_NOASYNC;
    info.hwnd = owner;
    info.lpVerb = L"runas";
    info.lpFile = self.c_str();
    info.lpParameters = parameters.c_str();
    info.nShow = SW_HIDE;
    if (!ShellExecuteExW(&info) || !info.hProcess) {
        const DWORD code = GetLastError();
        error = code == ERROR_CANCELLED ? "Windows permission was not given, so nothing changed."
                                        : "Windows could not ask for permission (error " + std::to_string(code) + ").";
        return false;
    }
    DWORD code = kRefused;
    if (WaitForSingleObject(info.hProcess, 30000) == WAIT_OBJECT_0) GetExitCodeProcess(info.hProcess, &code);
    CloseHandle(info.hProcess);
    if (code == kDone) return true;
    error = code == kUnknownDevice ? "The controller is no longer there." : "Windows refused to change this controller.";
    return false;
}
}

std::wstring bluetooth_address(const std::wstring& device_id) {
    const std::wstring id = upper(device_id);
    if (id.starts_with(L"BTHENUM\\DEV_")) { // BTHENUM\DEV_<address>\...
        const auto address = id.substr(12, 12);
        return is_address(address) ? address : L"";
    }
    if (id.starts_with(L"BTHENUM\\")) { // BTHENUM\{service}...\...&<address>_C00000000
        const auto end = id.rfind(L"_C");
        if (end == std::wstring::npos || end < 13 || id[end - 13] != L'&') return {};
        const auto address = id.substr(end - 12, 12);
        return is_address(address) ? address : L"";
    }
    if (id.starts_with(L"BTHLE")) { // BTHLE\DEV_<address>\... and BTHLEDEVICE\..._<address>\...
        const auto end = id.rfind(L'\\');
        if (end == std::wstring::npos || end < 13 || id[end - 13] != L'_') return {};
        const auto address = id.substr(end - 12, 12);
        return is_address(address) ? address : L"";
    }
    return {};
}

std::wstring device_id_from_path(const std::wstring& path) { // \\?\HID#a#b#{interface} -> HID\a\b
    const auto end = path.rfind(L"#{");
    if (!path.starts_with(L"\\\\?\\") || end == std::wstring::npos || end <= 4) return {};
    std::wstring id = path.substr(4, end - 4);
    std::replace(id.begin(), id.end(), L'#', L'\\');
    return id;
}

std::string controller_name(const std::wstring& device_id, const std::string& fallback) {
    const std::wstring id = upper(device_id);
    const auto has = [&id](const wchar_t* product) { return id.find(std::wstring(L"PID_") + product) != std::wstring::npos || id.find(std::wstring(L"PID&") + product) != std::wstring::npos; };
    if (id.find(L"054C") != std::wstring::npos) {
        if (has(L"05C4") || has(L"09CC")) return "PlayStation 4 controller";
        if (has(L"0CE6")) return "PlayStation 5 controller";
        if (has(L"0DF2")) return "PlayStation 5 Edge controller";
    }
    if (id.find(L"VID_045E") != std::wstring::npos || id.find(L"VID&0002045E") != std::wstring::npos) return "Xbox controller";
    return fallback.empty() ? "Game controller" : fallback;
}

std::vector<Controller> list() {
    std::vector<Controller> result;
    for (const auto& id : device_ids(nullptr, CM_GETIDLIST_FILTER_PRESENT)) {
        const bool hid = id.starts_with(L"HID\\");
        if (!hid && !id.starts_with(L"USB\\")) continue;
        DEVINST node = 0;
        if (CM_Locate_DevNodeW(&node, const_cast<DEVINSTID_W>(id.c_str()), CM_LOCATE_DEVNODE_NORMAL) != CR_SUCCESS) continue;
        const bool disabled = is_disabled(node);
        Controller item;
        item.id = item.input_id = id;
        if (hid) {
            if (property(node, CM_DRP_HARDWAREID).find(L"HID_DEVICE_SYSTEM_GAME") == std::wstring::npos) continue;
            DEVINST parent = node;
            for (int level = 0; level < 5 && item.address.empty() && CM_Get_Parent(&parent, parent, 0) == CR_SUCCESS; ++level) {
                const auto parent_id = node_id(parent);
                item.address = bluetooth_address(parent_id);
                // An Xbox controller's input does not go through this HID part, so act on the device above it.
                if (level == 0 && item.address.empty() && id.find(L"&IG_") != std::wstring::npos && parent_id.starts_with(L"USB\\")) item.id = parent_id;
            }
        } else {
            // A switched-off Xbox controller has no HID part left; its USB device is still listed.
            const auto device_class = property(node, CM_DRP_CLASS);
            if (!disabled || (device_class != L"XnaComposite" && device_class != L"XboxComposite")) continue;
        }
        item.state = disabled ? State::disabled : State::connected;
        item.name = controller_name(id, item.address.empty() ? app::wide_to_utf8(property(node, CM_DRP_DEVICEDESC)) : bluetooth_name(item.address));
        const bool known = std::any_of(result.begin(), result.end(), [&item](const Controller& other) {
            return other.id == item.id || (!item.address.empty() && other.address == item.address);
        });
        if (!known) result.push_back(std::move(item));
    }

    BLUETOOTH_DEVICE_SEARCH_PARAMS search{};
    search.dwSize = sizeof(search);
    search.fReturnAuthenticated = search.fReturnRemembered = search.fReturnConnected = TRUE; // Known devices only, no radio scan.
    BLUETOOTH_DEVICE_INFO info{};
    info.dwSize = sizeof(info);
    if (const HBLUETOOTH_DEVICE_FIND devices = BluetoothFindFirstDevice(&search, &info)) {
        do {
            const ULONG major = (info.ulClassofDevice >> 8) & 0x1F, minor = (info.ulClassofDevice >> 2) & 0x0F;
            if (major != 5 || (minor != 1 && minor != 2) || !info.fAuthenticated) continue; // Peripheral: joystick or gamepad.
            wchar_t address[13]{};
            swprintf_s(address, L"%012llX", info.Address.ullLong);
            if (std::any_of(result.begin(), result.end(), [&address](const Controller& other) { return other.address == address; })) continue;
            Controller item;
            item.id = std::wstring(L"bluetooth:") + address;
            item.name = controller_name(L"", app::wide_to_utf8(info.szName));
            for (const auto& known : device_ids(L"BTHENUM", CM_GETIDLIST_FILTER_ENUMERATOR)) { // Its earlier connection tells the model.
                if (known.find(L"_VID&") != std::wstring::npos && bluetooth_address(known) == address) item.name = controller_name(known, item.name);
            }
            item.address = address;
            item.state = State::off;
            result.push_back(std::move(item));
        } while (BluetoothFindNextDevice(devices, &info));
        BluetoothFindDeviceClose(devices);
    }
    return result;
}

bool disconnect(const std::wstring& id, HWND owner, std::string& error) {
    error.clear();
    Controller item;
    if (!find(id, item) || item.state == State::off) { error = "The controller is already off."; return false; }
    if (item.state == State::disabled) return true;
    if (item.address.empty()) return switch_with_permission(kTurnOff, item.id, owner, error);
    if (!close_bluetooth_link(item.address)) { error = "Windows could not close the Bluetooth connection."; return false; }
    for (int i = 0; i < 24; ++i) {
        if (!present(item.input_id)) return true;
        Sleep(250);
    }
    error = "The controller is still connected. Hold its PS or Xbox button to switch it off.";
    return false;
}

bool connect(const std::wstring& id, HWND owner, std::string& error) {
    error.clear();
    Controller item;
    if (!find(id, item)) { error = "The controller is no longer there."; return false; }
    if (item.state == State::connected) return true;
    if (item.state == State::off) { error = "Press the PS or Xbox button on the controller to connect it."; return false; }
    return switch_with_permission(kTurnOn, item.id, owner, error);
}

bool run_helper_if_requested(const wchar_t* command_line, int& exit_code) {
    int count = 0;
    LPWSTR* arguments = CommandLineToArgvW(command_line, &count);
    if (!arguments) return false;
    const std::wstring action = count == 3 ? arguments[1] : L"";
    const std::wstring id = count == 3 ? arguments[2] : L"";
    LocalFree(arguments);
    if (action != kTurnOff && action != kTurnOn) return false;
    // This copy has administrator rights, so it only touches devices that really are controllers.
    Controller item;
    DEVINST node = 0;
    if (!find(id, item) || CM_Locate_DevNodeW(&node, const_cast<DEVINSTID_W>(item.id.c_str()), CM_LOCATE_DEVNODE_NORMAL) != CR_SUCCESS) {
        exit_code = kUnknownDevice;
        return true;
    }
    // Without CM_DISABLE_PERSIST: after a restart of Windows the controller works again by itself.
    const CONFIGRET done = action == kTurnOff ? CM_Disable_DevNode(node, CM_DISABLE_UI_NOT_OK) : CM_Enable_DevNode(node, 0);
    exit_code = done == CR_SUCCESS ? kDone : kRefused;
    return true;
}
}
