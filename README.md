<img src="RLNameStudio-Cpp/assets/icon.png" alt="RL Name Studio icon: a name tag shaped like a rocket" width="112">

# RL Name Studio — Native C++ Edition

A Windows-native C++/Win32 app for setting a custom Rocket League display name through a local, opt-in HTTPS proxy, and for fixing stick drift with per-stick deadzones. It builds a single portable `RLNameStudio.exe`; no Python runtime is needed. The HTML/CSS interface is embedded in the executable and hosted by Microsoft Edge WebView2.

> **Unofficial project.** Not affiliated with Psyonix or Epic Games. Changing the name returned by game services may break the rules of Epic Games or Psyonix, and account penalties cannot be ruled out. Use at your own risk, and do not use it to pose as someone else.

## Features

- **One click:** **Play with this name** turns the proxy on and starts the game. The app then waits in the tray and stops by itself when Rocket League closes.
- Embedded WebView2 interface — no separate UI files are needed at runtime.
- Automatic local proxy on `127.0.0.1:18080` (or the next free port up to `18089`).
- Only the two Epic endpoints that carry the account `displayName` are inspected, and only for connections from `RocketLeague.exe`. All other traffic is tunnelled or forwarded untouched.
- Local, app-specific CA with a user-confirmed install into the current user's certificate store; the app can remove its own CA again. The CA is limited to Epic's domains, and its key is encrypted for your Windows account.
- Windows proxy settings are borrowed only while starting/restarting the game, then restored, even if the app crashes. An optional switch also stops the app's own proxy right after the name change.
- Only your own name is changed; friends and other players keep theirs.
- Saved name configurations, an optional name tag, and a live "last sent to the game" panel.
- Overlay hotkey, local logs, and an experiments/status tab.
- **Controllers:** set a separate deadzone for each stick that Rocket League really uses, fix stick drift with one button, see two controllers at the same time, and disconnect or connect them.
- **Update checks:** at every start, the app compares its built-in version with the latest GitHub Release, shows the result at the bottom of the window, and shows a banner with release notes when there is a newer one. **Update now** downloads it, checks its SHA-256, replaces the app and reopens it. The footer also has a manual **Check for updates** button. Nothing is installed without pressing the button.
- Builds as one portable EXE with statically linked OpenSSL.

## Download

Prebuilt portable builds are available on the [Releases](https://github.com/pitxyqq/RLNameStudio/releases/latest) page. Extract the ZIP and run `RLNameStudio.exe`. If WebView2 is missing, the app offers to install it for the current user.

From v2.3.0, each release includes a `.sha256` file. To check a download in PowerShell, compare its contents with:

```powershell
Get-FileHash RLNameStudio-Portable.zip
```

The executable is not code-signed, so Windows may show an "unknown publisher" warning.

## Build from source

Requirements:

- Windows 10/11 (64-bit)
- Visual Studio 2022 or 2026 with **Desktop development with C++**
- CMake 3.24+
- [vcpkg](https://github.com/microsoft/vcpkg), bootstrapped once, with `VCPKG_ROOT` set
- Internet access on the first build (downloads OpenSSL, nlohmann-json, the WebView2 SDK, and Microsoft's signed WebView2 bootstrapper)

From the repository root:

```bat
build.bat
```

The script builds `RLNameStudio-Cpp` and places the executable at:

```
RLNameStudio-Cpp\build\Release\RLNameStudio.exe
```

It also refreshes the optional portable ZIP in `RLNameStudio-Cpp\dist\`.

See [RLNameStudio-Cpp/README.md](RLNameStudio-Cpp/README.md) for detailed usage, security notes, troubleshooting, and the release process for updates.

## Repository layout

```
build.bat                  Root build wrapper
RLNameStudio-Cpp\          Application source, CMake project, and docs
  src\                     C++ sources and embedded ui.html
  assets\                  App icon and its source drawings
  tests\                   Tests, run by GitHub Actions
  CMakeLists.txt
  build.bat                Project-level build script
  package.ps1              Portable ZIP packaging
  prepare-runtime.ps1      Downloads/verifies the WebView2 bootstrapper
  README.md                Detailed documentation
```

## Privacy

Names, saved profiles, and logs are stored per Windows user under `%APPDATA%\RLNameStudioCpp\`. They are not part of this repository and are not copied with the executable or ZIP.

The update check sends a direct HTTPS request to `api.github.com` for this repository's latest release. Pressing **Update now** also downloads that release from GitHub. Neither request sends your name, profiles, logs, or any usage data.

## License

MIT — see [LICENSE](LICENSE). You are free to use, copy, modify, merge, publish, distribute, sublicense, and sell copies of the software, subject to the license notice.

This project is based on [borgox/RL-Name-Changer](https://github.com/borgox/RL-Name-Changer), also MIT licensed.
