# RL Name Studio — Native C++ Edition (v2.7.2)

This is a Windows-native C++/Win32 rewrite of the RL Name Studio custom source project. It builds a GUI executable named `RLNameStudio.exe`; it does not need Python at runtime. Its embedded HTML/CSS interface is hosted by Microsoft Edge WebView2. OpenSSL and nlohmann/json support TLS and JSON response parsing.

## Features

- Embedded HTML/CSS interface; the page is packaged inside the executable, so no separate UI files are needed.
- **Update checks.** At every start, the app asks GitHub for the latest release and compares its tag with the built-in version. The result is shown at the bottom of the window, and a failed check is repeated up to three times, 30 seconds apart. If a newer release exists, a banner shows the version, release notes, an **Update now** button, and a link to the release page. **Update now** downloads the ZIP from this repository, compares its SHA-256 with the attached `.sha256` file and with the value GitHub reports, writes the new version into the same file, so a desktop icon keeps its place, and reopens the app. If any step fails, the old version stays or is put back. The SHA-256 protects against a damaged or swapped download, not against someone who controls the GitHub account. The footer also has a manual **Check for updates** button. The check uses a direct HTTPS request to `api.github.com` and sends no name, profile, or usage data. Nothing is installed without pressing the button.
- The header's **Enable overlay** button hides the app and registers a configurable global keyboard hotkey (default **Home**). Press the key to bring RL Name Studio to the foreground over other windows, release the cursor clip, and toggle it back to hidden; the key binding is saved locally. Disable the overlay from the header to release the hotkey and turn off always-on-top behavior.
- **Play with this name** does everything in one click: it turns the proxy on, borrows the Windows proxy setting and starts Rocket League. If the game is already open, the button reads **Restart game with this name** instead.
- **Tray mode and automatic stop.** Once your name arrives, the window moves to the notification area. Closing the window while the game is using the proxy also hides it there instead of cutting the game off; right-click the icon to quit. About 10 seconds after Rocket League closes, the proxy stops by itself. Opening the app a second time brings the hidden window back.
- Automatically saves a valid display name as it is edited.
- Name changes reach the proxy instantly. Rocket League asks for its profile when it logs in to Epic (at startup, and sometimes later in a session), and each answer carries the current name. The **Last sent to the game** panel shows the name and time of the last answer and flags a new name still waiting for the game's next request. Its **Find your refresh trigger** list records every name request (time, endpoint path with IDs masked, name sent), so you can find which in-game action makes the game fetch the name again without a restart. Name responses are sent with `Cache-Control: no-store` and without `ETag`/`Last-Modified`, so no HTTP cache can hand the game an old name. **Restart Rocket League** is the reliable way to apply a new name: it asks the game to close normally (it is never force-closed; if it is still open after 20 seconds the app asks you to close it), relaunches it, and reports how many seconds passed until the game received the name. If the game asks again but the screen keeps the old name, it is drawing its own stored copy and only a restart changes it.
- The Name Studio page includes an optional name tag saved in `%APPDATA%\RLNameStudioCpp\config.json`. Its preview is always visible; enabling the tag prepends it to the display name returned in supported proxied profile responses, up to the 32-character display-name limit. This does not change Rocket League's club tag or account data on Epic/Psyonix servers.
- Save, select, and delete named configurations from the **Name configs** tab. The current name and profiles persist under `%APPDATA%\RLNameStudioCpp\config.json`.
- The **Experiments** tab provides local proxy connection/interception/tunnel/error counters, the last observed host and error, a loopback-only listener check, and a bounded recent-activity timeline showing destination host, proxy route, outcome, and duration. Inspected connections, and plain-HTTP or failed connections from Rocket League, are appended to `%APPDATA%\RLNameStudioCpp\network.log` (connections from unrelated apps are counted and shown only as "Another app", and not written to disk); **Export logs…** combines that history with the app operational log into a user-selected text file. Logs include connection metadata, not HTTP headers/bodies, and only cover traffic routed through this app.
- The **Controller** tab lists your controllers and can **Disconnect** them: over Bluetooth the controller switches off but stays paired (press its PS or Xbox button to connect it again), and over USB Windows asks for permission and **Connect** turns it back on. A restart of Windows also turns it back on. Press a button on a controller to highlight it in the list. Two controllers can be shown at the same time and share the same deadzones.
- The tab also shows live stick positions, mapped button presses, trigger travel, and separate adjustable deadzones for the left and right stick. The deadzones are used by Rocket League from its next start: the app writes them as `GamepadDeadzones` lines in the game's own `TAInput.ini` (in `Documents\My Games\Rocket League\TAGame\Config`) and checks them before each start. **Fix stick drift** measures both sticks for 3 seconds and raises their deadzones to just above the drift. **Deadzones: On/Off** switches both off without losing the values, and the game then goes back to its own setting. A stick at 0.00 uses the deadzone set inside the game. The first time, the original file is copied to `%APPDATA%\RLNameStudioCpp\TAInput-original.ini`. Windows XInput supports Xbox-compatible controllers, and WebView2's Gamepad API can expose other devices. The tab includes a shortcut to Windows Bluetooth settings.
- Local proxy binds only to loopback, preferring `127.0.0.1:18080` (8080 is avoided because local tools run their own servers there). If another program owns it, it takes the first free port up to 18089 and writes that exact port into the Windows proxy setting; the Experiments tab shows the live port. The bind is exclusive, so no other process can share the port.
- Only two endpoints are inspected: `api.epicgames.dev` and `account-public-service-*.epicgames.com` (the hosts that returned the account `displayName` in captured logs), and only when the connection comes from `RocketLeague.exe` (identified by its loopback TCP connection). The Epic Games Launcher and any other app reaching those hosts get a plain tunnel, logged as **Epic passthrough**. Friends, presence, party, store, telemetry and voice hosts are never inspected. Upstream TLS is verified. The proxy changes a root `displayName` property, or the entry of a one-element array, and only for your own account; other accounts and multi-entry arrays (batch lookups of friends or party members) are never touched.
- For other HTTPS CONNECT destinations, opens a byte-for-byte TCP tunnel without terminating their TLS; tunnels idle for 10 minutes are closed. Ordinary HTTP proxy requests are forwarded one request per connection with bodies streamed.
- **Windows proxy settings are borrowed, not kept.** Activating only starts the local listener. The per-user Windows proxy is set when you click **Launch** or **Restart Rocket League** and put back as soon as the game has asked for your name, or after 3 minutes. Rocket League reads the setting once at startup and keeps using the listener, so keep the app open while you play. A game started outside the app does not use the proxy.
- **Stop the proxy right after the name change** is an optional switch, off by default. With it on, the listener stops about 10 seconds after the game's last name request at login. The game keeps the name, but it remembers the proxy address until it closes, so its Epic features (friends status, voice chat, achievements, cloud saves) may not work until you restart it.
- Only your own name is changed. The app recognises your account from the game's login response (it keeps the account id in memory only) and passes on every other player's name as it is.
- While the Windows setting is borrowed, a second, windowless copy of the app waits beside it and puts the setting back if the app crashes or is ended. After a power cut, opening the app puts it back.
- If Epic Games Launcher (or Steam) is closed when you press Play, the app opens it first and waits until it is online. A launcher that starts while the proxy is borrowed would keep using it after the app stops, and lose its connection to some Epic services until you restart it.
- If another program changes the Windows proxy while it is borrowed, the app leaves that newer setting alone instead of overwriting it. The setting is also put back when you sign out or shut down.
- Loopback, link-local and private LAN addresses (`localhost`, `127.*`, `10.*`, `172.16-31.*`, `192.168.*`, `169.254.*`) bypass the proxy entirely.
- Only JSON responses up to 8 MiB from inspected connections are buffered for the display-name check; every other response is streamed through without being held in memory.
- The upstream TLS context (with the Windows trust store) is built once per activation, and per-host TLS contexts are cached, so inspected connections no longer reload certificates each time. At most 512 connections are handled at once; extra connections get `503`.
- `app.log` and `network.log` rotate to `.1` at 4 MiB.
- Uses an explicit, app-specific local CA. Installation is a separate user-confirmed action and only targets the current user's Windows `ROOT` certificate store. It does not silently install to `Local Machine`. Its private key is encrypted for your Windows account (DPAPI) in `%APPDATA%\RLNameStudioCpp\ca_bundle.dat`; a plain-text key from a version before 2.3 is converted on first start and keeps working without reinstalling the certificate. Going back to an older version creates a new certificate. The CA is name-constrained to `api.epicgames.dev` and `epicgames.com` and limited to server authentication, so software that enforces these restrictions rejects it for any other site. A CA from an earlier version is replaced, after a prompt, the next time you activate.
- Snapshots the current user's proxy values before editing them and provides deactivation, restoration, an immediate **Restore & restart** action, and a separate **Restart Rocket League** action that keeps the local listener running.
- Finds Rocket League through the install lists of Epic Games and Steam, on any drive. If both have it, **Start Rocket League from** lets you choose; Automatic uses Epic Games unless the Steam version is already running.
- Detects whether `RocketLeague.exe` is running and shows **Launch Rocket League** only when process detection confirms it is stopped. It checks every two seconds, so the button returns shortly after Rocket League closes. The button starts the detected Steam or Epic installation; when the proxy is armed it also borrows the Windows proxy setting for the start.
- Writes operational logs under `%APPDATA%\RLNameStudioCpp\app.log` and proxy connection metadata under `%APPDATA%\RLNameStudioCpp\network.log`. Resetting visible counters does not delete either log file.

## Important limitations

- Tested with the Epic Games version of Rocket League; the Steam version has not been tested. A game or Epic update can change the requests this app relies on.
- This is a normal topmost desktop window, not an injected in-game overlay. It can take focus and provide a usable mouse cursor while shown, but Rocket League's exclusive fullscreen mode may cover it or behave differently; borderless/windowed mode is recommended. The hotkey only toggles this app and does not alter game input or game files.
- The UI is embedded, and the executable also contains Microsoft's signed WebView2 Runtime bootstrapper. If the runtime is missing on a target PC, the app offers to install it for the current user; this first install requires internet access. The Evergreen runtime updates itself through Microsoft Edge Update.
- The implementation handles HTTP/1.1 inside CONNECT. It advertises only HTTP/1.1 to the inspected endpoint. It is not a general-purpose proxy and may not work if the game uses certificate pinning, a different protocol, or changed API response shapes.
- The name tag changes only the display name returned in supported proxied profile responses. It does not change Rocket League's club tag or account data on Epic/Psyonix servers. Real in-game cosmetic swaps require a separate compatible local mod/plugin or game-file modification; this app does not install or automate those methods.
- Controller detection is not a universal Bluetooth/HID enumerator: XInput covers compatible devices, while other controllers must be exposed to WebView2 through the browser Gamepad API. Pairing is performed by Windows, opened from the Controller tab; press a controller button if WebView2 only reveals it after user interaction. The visualizer is not a hardware polling-rate benchmark. The deadzones apply to Rocket League only, not to other applications. The preview uses a round deadzone, while the game checks each direction by itself, so the two can differ slightly near the edge. Windows does not expose a supported user-mode API for system-wide controller-axis filtering; that requires a separate virtual-controller/filter driver. For other apps, use their built-in controller settings or the controller manufacturer's software.
- The project intentionally doesn't disable upstream TLS verification. Upstream server certificates are verified against the Windows Current User and Local Machine ROOT/CA stores loaded into OpenSSL.
- Installing a local CA is security-sensitive: trusted local software could use it to sign certificates. Install only after understanding the risk. The GUI names and removes only the CA generated by this app; it does not delete other certificates.
- Windows proxy settings are per-user, so while they are borrowed (during a game start) a routing rule (PAC, served by the listener) sends only the two Epic name hosts to this app and everything else direct, or to your own `host:port` proxy if you use one. The static proxy value is set as well, for programs that ignore routing rules. Those still pass through: their HTTPS is tunnelled without being decrypted, their plain HTTP is forwarded, and the sites they visit are not shown or logged. If you use your own routing script (`AutoConfigURL`), it is not applied during a game start. A program that first starts in that moment, such as the Epic Games Launcher, may keep using the listener until it restarts, so open the launcher beforehand. Quitting the app automatically stops its proxy and restores the saved settings; if restoration fails, the app stays open and asks you to retry. If Windows forcibly terminates the app, it attempts recovery from the saved snapshot the next time it starts.
- This project is unaffiliated with Psyonix/Epic. Use within the game and service rules.

## Build on Windows 11

1. Install **Visual Studio 2022 or 2026** and select the **Desktop development with C++** workload. Ensure CMake tools and a Windows 10/11 SDK are included.
2. Install [vcpkg](https://github.com/microsoft/vcpkg) and bootstrap it once. For example, in PowerShell:

   ```powershell
   git clone https://github.com/microsoft/vcpkg C:\dev\vcpkg
   & C:\dev\vcpkg\bootstrap-vcpkg.bat
   ```
3. Set `VCPKG_ROOT` to that folder. Example in PowerShell:

   ```powershell
   setx VCPKG_ROOT C:\dev\vcpkg
   ```

   Close and reopen the terminal after using `setx`.
4. From the repository's outer folder, double-click `build.bat`. It runs this project's build, refreshes the optional portable ZIP, and prints the exact executable path. You can also run this folder's `build.bat` directly.
5. The first build downloads OpenSSL, nlohmann-json, the WebView2 SDK, and Microsoft's WebView2 bootstrapper. The signed bootstrapper is verified before it is embedded in the release executable, which is placed at:

   `build\Release\RLNameStudio.exe`

The build script prefers Visual Studio 2026 and falls back to Visual Studio 2022. It uses vcpkg's CMake toolchain with the `x64-windows-static` triplet, so OpenSSL DLLs do not need to sit next to the EXE. Builds are incremental, including when the embedded HTML changes. The build output is a single portable EXE; the optional ZIP contains that EXE and this portable guide.

## First run

1. Start `RLNameStudio.exe` normally (administrator privileges aren't requested).
2. Edit the display name; valid changes are saved automatically.
3. Open **Name configs** and choose **Save current name** to add a reusable profile. Select or delete saved profiles there.
4. Click **Play with this name**. The app will explain and ask before installing its local CA if that certificate is not installed yet.
5. Wait for the game to start. The app moves to the tray when your name has arrived; leave it there while you play.
6. Close Rocket League when finished; the proxy stops by itself. **Stop** does the same at any time.
7. The UI can remove only its own CA certificate. Do this when you no longer need interception.
8. **Manual controls** offers the same steps one at a time. If Rocket League is not running, use **Launch Rocket League** to open its detected Epic Games or Steam installation. **Restart Rocket League** asks the game to close and relaunches it through that installation while the listener keeps running; use it after changing the display name to apply the new name. **Restore & restart** does the same after restoring the saved Windows proxy settings.

## Moving the executable

Copy `build\Release\RLNameStudio.exe` to another 64-bit Windows PC and run it; no companion files are needed. The EXE contains its HTML interface, statically linked OpenSSL, and Microsoft's signed WebView2 bootstrapper. If WebView2 is missing, the app asks permission and installs the runtime for the current Windows user. Internet access is needed only for this first-time runtime installation. The Evergreen runtime then updates itself through Microsoft Edge Update. No Visual Studio, CMake, vcpkg, or OpenSSL installation is needed on the target.

Name settings and saved profiles are per-Windows-user files in `%APPDATA%\RLNameStudioCpp`; the app-specific certificate and proxy settings are also per-user Windows state. They are not copied with the EXE or optional ZIP. The local CA remains a separately confirmed, per-user installation.

## Recovery / troubleshooting

- If another app uses port 18080 the proxy moves to the next free port (up to 18089) automatically. Requests addressed to the proxy's own port are refused with `508 Loop Detected` instead of looping. To change the range, edit `kDefaultProxyPort` / `kProxyPortAttempts` in `src/proxy_server.h` and rebuild.
- If activation fails, use **Restore & restart** to retry restoring the saved proxy settings, then inspect `%APPDATA%\RLNameStudioCpp\app.log`.
- If the app was forcibly closed after the proxy settings changed, launch it again; it attempts to restore a leftover recovery snapshot. If that fails, keep the app open and use **Restore & restart** to retry.
- If upstream TLS validation fails, don't disable verification. Review the log, Windows trust stores, and endpoint compatibility.
- **Restore & restart** requires Rocket League to be installed through Epic Games or Steam. It restores proxy settings before attempting to restart the game; if it cannot locate the game or launcher, the proxy remains restored and the app reports the problem.

## Tests

```powershell
cmake -S . -B build -DRLNS_BUILD_TESTS=ON
cmake --build build --config Release
ctest --test-dir build -C Release -j 4 --output-on-failure
```

They cover the certificate limits, key encryption, saving and restoring the Windows proxy, routing, and keeping other apps' traffic private. They use a separate registry key and temporary folders, so they do not touch your proxy settings, certificates or app data. GitHub Actions runs them on every pull request.

## Publishing an update

The update checker reads GitHub's **latest release**, not the latest commit. Pushing source changes alone does not create an update prompt.

1. Bump the version in `CMakeLists.txt` and `vcpkg.json`, and merge the change into `main`.
2. Push a matching tag, for example `git tag v2.7.2` and `git push origin v2.7.2`.
3. GitHub Actions builds the app, runs the tests and prepares a **draft** release with the portable ZIP and its SHA-256 file. It stops if the tag and the version differ.
4. Try the ZIP from the draft, edit the notes, then publish it. Nobody sees the update until then.

Installed v2.2.0 or newer builds will show the update banner on their next launch. Release notes come from the GitHub release body. The update check is unauthenticated and may be rate-limited by GitHub if it is run very frequently.

## Dependencies

- Visual Studio 2022 or 2026, C++20, Windows 10/11 SDK
- CMake 3.24+
- vcpkg packages specified in `vcpkg.json`: `openssl`, `nlohmann-json`, `webview2-sdk`
- A network connection during the first build to download the Microsoft-signed WebView2 Runtime bootstrapper

Original project: https://github.com/borgox/RL-Name-Changer
