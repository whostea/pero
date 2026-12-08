# Pero: iPad + Apple Pencil as a Windows pen tablet

Pero turns an iPad into a real Windows pen tablet. Windows sees a genuine pen device (Windows Ink / pointer API), so
pressure, tilt, hover and eraser work in Photoshop, Krita, Clip Studio Paint, Blender, Affinity, OneNote and anything else
that supports a Surface pen.

* **Pressure, tilt, roll, eraser**, with a pressure curve editor, dead zone, min/max and smoothing
* **Hover ghost**: while the Pencil hovers over the iPad, a glass disc follows it on the PC **without moving your mouse
  cursor**. As the Pencil leans, the disc stretches into a rounded arrow pointing at the exact spot. It is smoothed
  adaptively (steady at rest, no lag in motion) and drawn at your monitor's refresh rate, gliding between the iPad's
  60 Hz hover samples. There is also a rich style with glow and arrows, or real pen hover if your app needs it
* **Your screen on the iPad**: the mapped monitor or region is streamed live to the iPad (hardware H.264), so you draw
  where you look
* **Wi‑Fi or USB**, found automatically. On Wi‑Fi pen data goes over UDP with 8× redundancy, so a lost packet never leaves the
  pen stuck. USB is preferred when both work: its latency is lower and steadier
* **Fingers**: gestures (pinch = zoom, two-finger drag = pan, 2/3/4-finger tap, long press), a 10-point touchscreen, or a
  trackpad
* **Express keys** on the iPad screen, Pencil double-tap and Pencil Pro squeeze. Each can be mapped to a shortcut, a mouse button,
  eraser, text, a program or a Blender operator
* **Screen mapping**: one monitor, all monitors or a custom region you drag out, with the aspect ratio kept
* **Blender Link**: Blender's own brush cursor follows the hovering Pencil, `F` resizes the brush by dragging the Pencil,
  the sidebar shows live pressure and tilt, and keys can run Blender operators
* A tray app with a settings UI. The heavy lifting is done by a small native engine (C++, about 400 KB)

| | |
|---|---|
| ![Hover ghost](docs/screenshots/ghost-natural.png) | ![Hover settings](docs/screenshots/02-hover.png) |
| ![Pen](docs/screenshots/01-pen.png) | ![Touch](docs/screenshots/04-touch.png) |
| ![Buttons](docs/screenshots/05-buttons.png) | ![Blender](docs/screenshots/06-blender.png) |

## Install

### Windows (10 1809+ / 11, x64)

1. Download **PeroSetup.exe** from [Releases](https://github.com/whostea/pero/releases) and run it. It installs for the
   current user, so no admin rights are needed.
2. **For USB** you also need Apple's driver service: install
   [Apple Devices](https://apps.microsoft.com/detail/9NP83LWLPZ9K) from the Microsoft Store (iTunes works too). Plug the
   iPad in and tap **Trust**. Wi‑Fi needs nothing extra.
3. Pero lives in the tray. Click the icon for settings.

Uninstall from *Settings → Apps*. Settings are kept in `%APPDATA%\Pero` unless you choose to remove them.

### iPad (iPadOS 17+)

Pero for iPad is not on the App Store: you build it yourself with a Mac and a free Apple ID. It takes about 5 minutes.

**The easy way: let [Claude Code](https://claude.com/claude-code) do it.** Clone this repo on your Mac, connect the iPad by
cable, run `claude` in the repo folder and say *"build and install the iPad app"*. [CLAUDE.md](CLAUDE.md) tells it how.

**By hand, in Xcode:**

1. Install Xcode 16+ and sign in to your Apple ID in *Xcode → Settings → Accounts*.
2. Open `ipad/Pero.xcodeproj`.
3. Select the *Pero* target, then *Signing & Capabilities*. Choose your team and change the bundle identifier to something
   unique, e.g. `com.yourname.pero`.
4. Connect the iPad, enable *Developer Mode* on it (*Settings → Privacy & Security*), select it as the run destination
   and press **Run**.
5. On the iPad, trust the developer certificate the first time (*Settings → General → VPN & Device Management*), and allow
   *Local Network* access when Pero asks.

With a free Apple ID the app has to be re-installed every 7 days. A paid developer account makes that one year.

## Use

Open Pero on the iPad. The PC connects by itself, over USB if plugged in, otherwise over Wi‑Fi on the same network. The
iPad shows the connection, the path and the round-trip time.

* The iPad's drawing area matches the aspect of the mapped monitor or region. Draw with the Pencil and use your fingers
  for gestures.
* Default express keys: Undo, Redo, Brush, Eraser, Pan (Space), Ctrl, Shift, Alt, Size −/+. Change them in
  *Buttons & keys*. The *Presets* menu has sets for Photoshop, Krita, Clip Studio and Blender sculpting.
* If Bonjour is blocked on your network (guest Wi‑Fi, some routers), type the IP shown on the iPad into *Connection →
  Manual address*.

### Blender Link

*Blender Link → Install add-on* finds your Blender versions and installs and enables the add-on in each. In Blender, the
brush cursor now follows the hovering Pencil (Blender's own one, even when Pero is in ghost mode). Press `F` or `Shift+F`,
touch the tablet and drag to change the brush size or strength; lift to confirm. Press `N` and open the **Pero** tab to
see live pressure, tilt and hover. A key with the action `blender:` + an operator id (e.g. `blender:sculpt.dynamic_topology_toggle`)
runs that operator.

## How it works

```
 iPad app (Swift, UIKit)                      Windows
 ┌───────────────────────┐   USB (usbmux)    ┌──────────────────────┐  hub 127.0.0.1:47830  ┌───────────────┐
 │ Pencil: coalesced +   │ ────── TCP ─────► │ pero-host.exe        │ ◄───────────────────► │ Pero.exe      │
 │ hover (zOffset, tilt) │   Wi-Fi: Bonjour  │ engine (C++)         │                       │ tray + UI (C#)│
 │ fingers, express keys │ ── UDP + TCP ───► │ synthetic pen/touch  │ ◄───────────────────► │ Blender add-on│
 └───────────────────────┘                   │ ghost overlay        │                       └───────────────┘
                                             └──────────────────────┘
```

* The engine injects input with `CreateSyntheticPointerDevice` / `InjectSyntheticPointerInput` (`PT_PEN`, `PT_TOUCH`),
  the same path Windows uses for real pens.
* The hover ghost is a click-through layered window, so the system cursor stays where your mouse left it.
* USB goes through Apple Mobile Device Service (usbmux on `127.0.0.1:27015`), the same channel Xcode and iTunes use.
* The wire protocol is in [PROTOCOL.md](PROTOCOL.md).

## Build from source

### Windows

Needs Visual Studio 2022+ with *Desktop development with C++* and the .NET 10 SDK.

```
windows\build.cmd
```

This produces `windows\out\pero-host.exe` (engine), `windows\out\app\Pero.exe` (tray app) and `windows\out\PeroSetup.exe`
(installer). Run `build.cmd host` to rebuild only the engine. `pero-host.exe --selftest` runs the built-in unit tests.

Useful for development:

* `pero-host.exe` on its own runs standalone with a minimal tray icon and no C# app.
* `tools/fake_ipad.py` pretends to be an iPad, so you can test the PC side without one. `pero-host.exe --dry` logs instead of
  injecting.
* `tools/hub_probe.py` prints the hub traffic.
* `Pero.exe --shot <dir>` renders every settings page to PNG.

### iPad

See [CLAUDE.md](CLAUDE.md). It has three options: Xcode, `xcodebuild`, or `ipad/build.sh` + `ipad/sign.sh` without an Xcode
project.

## Files

| Path | What |
|---|---|
| `ipad/` | iPad app (Swift). `project.yml` is the XcodeGen spec, `Pero.xcodeproj` is generated from it |
| `windows/host.cpp` | engine: iPad link, pen/touch injection, ghost overlay, actions, local hub |
| `windows/app/` | tray app and settings UI (C#, WPF) |
| `windows/setup.cpp` | installer and uninstaller |
| `blender/pero_link.py` | Blender add-on (also embedded in Pero.exe) |
| `tools/` | test helpers |

## Troubleshooting

* **Not connecting over Wi‑Fi**: both devices must be on the same network, and the iPad must have *Local Network* access
  (*Settings → Pero*). Try the manual IP. Some networks isolate clients from each other.
* **USB not found**: check that *Apple Devices* is installed and the iPad is trusted. *Connection* shows the service state.
  Right after installing Apple Devices its USB process is not running yet; Pero starts it for you (or sign out and in).
* **An app ignores pressure**: Pero is a Windows Ink pen, not WinTab. In Photoshop, Windows Ink is the default (remove
  `UseSystemStylus 0` from `PSUserConfig.txt` if you added it). In Krita, choose *Windows 8+ Pointer Input* under
  *Settings → Configure Krita → Tablet settings*.
* **Logs**: `%APPDATA%\Pero\pero-engine.log`.

## License

MIT, see [LICENSE](LICENSE). Not affiliated with Apple. Apple Pencil and iPad are trademarks of Apple Inc.
