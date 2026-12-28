RL Name Studio portable executable
==================================

Copy RLNameStudio.exe to a 64-bit Windows PC and run it. The executable
contains the app, its HTML interface, and Microsoft's signed WebView2 Runtime
bootstrapper. If WebView2 is missing, the app offers to install it for the
current Windows user. Internet access is required for that first-time install;
administrator rights are normally not needed. Once installed, the runtime
updates itself through Microsoft Edge Update.

OpenSSL is statically linked. No separate app files are needed beside the EXE.

The app checks GitHub Releases for a newer version at launch. Use "Check for
updates" in the footer to check manually. The update banner shows the release
notes. "Update now" downloads the new version, checks its SHA-256, replaces the
EXE and reopens the app. Nothing is installed without pressing that button.

Names and saved configurations are stored in:
  %APPDATA%\RLNameStudioCpp\config.json

Use **Enable overlay** in the app header to hide the window and enable a global
toggle key (Home by default). The key can be changed from the header and is
saved in the config file. Press it to show/hide the app; the app comes forward
and accepts mouse input while shown. This is a topmost desktop window, not an
injected game overlay, and Rocket League borderless/windowed mode is
recommended.

The app's CA certificate and proxy settings are per-user Windows settings and
are not copied with the package. The app asks before installing its own CA.

The proxy listens on 127.0.0.1:18080 (or the next free port up to 18089). It
only decrypts Rocket League's own connections to api.epicgames.dev and
account-public-service-*.epicgames.com, the endpoints that carry your display
name. Friends, presence, party, the Epic launcher and all other traffic pass
through untouched; local and LAN addresses bypass the proxy entirely.

The Experiments tab shows a recent activity list for connections routed
through this app's proxy, including destination host, route, result, and time.
It does not capture unrelated PC traffic or HTTP request/response contents.
Proxy activity is appended to
  %APPDATA%\RLNameStudioCpp\network.log
Use **Export logs…** in Experiments to save the app and proxy logs together as
a text file. Resetting the on-screen counters does not delete saved logs.

The Controller tab shows live sticks, standard gamepad buttons, and trigger
travel. Its independent left/right visualizer deadzones are saved on this PC
and their radii are shown on the stick displays. These filters apply only to
the input preview inside RL Name Studio. Windows does not offer this
user-mode app a supported way to change controller input for every program;
system-wide filtering requires a separate virtual-controller/filter driver.
The tab uses Windows XInput for Xbox-compatible controllers and WebView2's
Gamepad API for other exposed devices. Its pairing button opens Windows
Bluetooth settings.

Windows proxy settings are changed only while Rocket League is started from
this app, and put back as soon as the game has your name (3 minutes at most).
Browsers and most other apps skip the proxy during that time.
Leave the app running while you play: the game keeps using its local listener.
After your name arrives the app moves to the tray, and it stops its proxy by
itself about 10 seconds after the game closes. Right-click the icon to quit.

Quitting the app automatically stops its proxy and restores the previous proxy
settings. If Windows forcibly terminates the app, it attempts to restore from
its saved recovery snapshot the next time it starts.

Use Restart Rocket League to close the game normally and start it again with
the proxy active, for example after changing the display name. Use Restore &
restart to restore proxy settings and restart Rocket League. Both restart
actions run without freezing the app window. Deactivate & restore restores
proxy settings without restarting the game.

This package is for 64-bit Windows.
