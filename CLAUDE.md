# Pero: notes for Claude Code

Pero = iPad app (`ipad/`, Swift/UIKit) + Windows engine (`windows/host.cpp`, C++) + Windows tray app (`windows/app/`, C# WPF)
+ Blender add-on (`blender/pero_link.py`). Protocol: `PROTOCOL.md`. Code comments and UI strings are in English.

## Task: "build and install the iPad app" (on a Mac)

The person wants Pero on their own iPad, signed with their own Apple ID. Work through these steps and tell them what you are
doing. Never put their team ID, bundle ID, certificate name or device UDID into tracked files: personal values go in
`ipad/local.env` (git-ignored) or are passed on the command line.

1. **Check tools**: `xcodebuild -version` (Xcode 16+ needed; if missing, ask them to install Xcode from the App Store and open
   it once). `xcode-select -p` should point into Xcode.app, not CommandLineTools. If it doesn't, ask them to run
   `sudo xcode-select -s /Applications/Xcode.app`.
2. **Find the iPad**: `xcrun devicectl list devices`. It must be connected by cable (or paired over the network) and unlocked.
   If it shows *unavailable* or not paired, ask them to unlock it and tap **Trust**. If *Developer Mode* is off, ask them to
   turn it on (*Settings → Privacy & Security → Developer Mode*, the iPad restarts). The option only appears after Xcode has
   seen the device once. Note the device identifier.
3. **Find a signing team**: `security find-identity -v -p codesigning` lists *Apple Development* identities. The team ID is
   the `OU` of that certificate:
   `security find-certificate -c "Apple Development" -p | openssl x509 -noout -subject`.
   If there is none, ask them to open Xcode → *Settings → Accounts*, add their Apple ID (a free one works), select the team
   and click *Manage Certificates → + → Apple Development*.
4. **Pick a unique bundle ID**, e.g. `com.<their-name>.pero`. `com.example.pero` cannot be registered.
5. **Build and install** with automatic signing (this registers the device and creates the profile):
   ```sh
   cd ipad
   xcodebuild -project Pero.xcodeproj -scheme Pero -configuration Release \
     -destination "id=<DEVICE_ID>" -allowProvisioningUpdates \
     DEVELOPMENT_TEAM=<TEAM_ID> PRODUCT_BUNDLE_IDENTIFIER=<BUNDLE_ID> \
     -derivedDataPath build/dd build
   xcrun devicectl device install app --device <DEVICE_ID> build/dd/Build/Products/Release-iphoneos/Pero.app
   xcrun devicectl device process launch --device <DEVICE_ID> <BUNDLE_ID>
   ```
   If there is no scheme, run `xcodebuild -list -project Pero.xcodeproj`. If the project is missing or broken, regenerate it
   with `brew install xcodegen && xcodegen generate` (spec: `project.yml`).
6. **First launch**: with a free Apple ID iOS blocks the app until the person trusts the developer (*Settings → General → VPN &
   Device Management → their Apple ID → Trust*). Launch fails with an "untrusted" or "invalid code signature" error until then.
   On first start Pero asks for *Local Network* access, which must be allowed for Wi‑Fi.
7. Tell them: free Apple ID builds expire after 7 days. Re-run step 5 to refresh. Then set up Windows: PeroSetup.exe from
   Releases, plus *Apple Devices* from the Microsoft Store for USB.

### Common failures

* `errSecInternalComponent` from codesign over SSH: the login keychain is locked in that session. Run
  `security unlock-keychain ~/Library/Keychains/login.keychain-db` (they type the password), or run the build from
  Terminal.app.
* "No profiles for '<bundle id>' were found": add `-allowProvisioningUpdates` and make sure the Apple ID is signed in to Xcode.
* "Failed to register bundle identifier": that ID is taken. Pick another.
* The app runs letterboxed or windowed: `Info.plist` was overwritten. It must keep `UILaunchScreen`,
  `UIRequiresFullScreen` and the scene manifest. Don't add an `info:` section to `project.yml` (XcodeGen would regenerate
  the plist).
* Bonjour error -65555 / NoAuth: `NSBonjourServices` (`_pero._tcp`) or `NSLocalNetworkUsageDescription` is missing from the
  built Info.plist.

### Without an Xcode project (scripted)

`ipad/build.sh` compiles with plain `swiftc` + `actool` into `ipad/build/Pero.app` (unsigned). `ipad/sign.sh` signs it with
an existing identity + provisioning profile and installs it. Both read `ipad/local.env`:

```sh
SIGN_IDENTITY="Apple Development: Name (XXXXXXXXXX)"
TEAM_ID=XXXXXXXXXX
PROFILE=/path/to/profile.mobileprovision   # covers BUNDLE_ID and the iPad's UDID
BUNDLE_ID=com.yourname.pero
DEVICE=<device id>
```

A profile is easiest to get by doing one Xcode build first (step 5). Profiles live in
`~/Library/Developer/Xcode/UserData/Provisioning Profiles/`.

## Windows side

* Build: `windows\build.cmd` (VS 2022+ C++ and .NET 10 SDK). `windows\build.cmd host` rebuilds only the engine.
* Tests: `windows\out\pero-host.exe --selftest`. `tools/fake_ipad.py` stands in for the iPad.
* Settings: `%APPDATA%\Pero\pero.ini` (UTF-16). The engine re-reads it on `reload` over the hub. Log:
  `%APPDATA%\Pero\pero-engine.log`.
* Synthetic pointer coordinates are relative to the **virtual desktop origin** (`SM_XVIRTUALSCREEN`/`SM_YVIRTUALSCREEN`),
  not the primary monitor. With a monitor left of the primary, injecting raw screen coordinates lands on the wrong screen.
* Pen hover injected as real pointer input moves the system cursor. That is why the default hover mode is a layered
  overlay (ghost) instead.
* A busy target window may reject a frame with `ERROR_INVALID_PARAMETER`. The engine retries briefly, and the `retry=`
  and `fail=` counters in the hub status line show how often this happens.
