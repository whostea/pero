#!/bin/bash
# Sign build/Pero.app with a development identity + provisioning profile and install it on an iPad.
# Configure via environment or ipad/local.env (not committed):
#   SIGN_IDENTITY="Apple Development: Your Name (XXXXXXXXXX)"
#   TEAM_ID=XXXXXXXXXX
#   PROFILE=/path/to/profile.mobileprovision   (must cover BUNDLE_ID and the iPad's UDID)
#   BUNDLE_ID=com.yourname.pero
#   DEVICE=<iPad UDID from `xcrun devicectl list devices`>
# If codesign fails over ssh with errSecInternalComponent, run it from Terminal.app (open deploy.command).
set -uo pipefail
cd "$(dirname "$0")"
[ -f local.env ] && source local.env
: "${SIGN_IDENTITY:?set SIGN_IDENTITY}" "${TEAM_ID:?set TEAM_ID}" "${PROFILE:?set PROFILE}" "${BUNDLE_ID:?set BUNDLE_ID}"
APP=build/Pero.app
cat > build/ent.plist <<P
<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0"><dict>
<key>application-identifier</key><string>$TEAM_ID.$BUNDLE_ID</string>
<key>com.apple.developer.team-identifier</key><string>$TEAM_ID</string>
<key>get-task-allow</key><true/>
</dict></plist>
P
cp "$PROFILE" "$APP/embedded.mobileprovision"
codesign -f -s "$SIGN_IDENTITY" --timestamp=none --entitlements build/ent.plist "$APP" || { echo "SIGN FAILED"; exit 1; }
codesign -v --strict "$APP" && echo "SIGN OK"
[ "${NOINSTALL:-0}" = 1 ] && exit 0
: "${DEVICE:?set DEVICE (iPad UDID)}"
xcrun devicectl device install app --device "$DEVICE" "$APP" && echo "INSTALL OK" || { echo "INSTALL FAILED"; exit 2; }
xcrun devicectl device process launch --device "$DEVICE" --terminate-existing "$BUNDLE_ID" && echo "LAUNCH OK"
