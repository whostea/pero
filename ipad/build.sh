#!/bin/bash
# Command-line build without Xcode GUI: plain swiftc + actool. Produces an unsigned build/Pero.app.
# Most people should just open Pero.xcodeproj in Xcode instead (see README).
set -euo pipefail
cd "$(dirname "$0")"
[ -f local.env ] && source local.env
BUNDLE_ID="${BUNDLE_ID:-com.example.pero}"
OUT=build/Pero.app
rm -rf build; mkdir -p "$OUT"
SDKVER=$(xcrun --sdk iphoneos --show-sdk-version)
xcrun -sdk iphoneos swiftc -O -wmo -parse-as-library -module-name Pero -target arm64-apple-ios17.0 \
  Sources/*.swift -o "$OUT/Pero" -framework UIKit -framework Network -framework AVFoundation -framework CoreMedia
xcrun actool Assets.xcassets --compile "$OUT" --platform iphoneos --minimum-deployment-target 17.0 \
  --app-icon AppIcon --target-device ipad --output-partial-info-plist build/partial.plist >/dev/null
sed -e "s/\$(EXECUTABLE_NAME)/Pero/" -e "s/\$(PRODUCT_BUNDLE_IDENTIFIER)/$BUNDLE_ID/" \
    -e "s/\$(MARKETING_VERSION)/1.1.0/" -e "s/\$(CURRENT_PROJECT_VERSION)/1/" Info.plist > "$OUT/Info.plist"
/usr/libexec/PlistBuddy -c "Merge build/partial.plist" "$OUT/Info.plist"
/usr/libexec/PlistBuddy -c "Add :DTPlatformName string iphoneos" -c "Add :DTSDKName string iphoneos$SDKVER" -c "Add :DTPlatformVersion string $SDKVER" "$OUT/Info.plist"
plutil -convert binary1 "$OUT/Info.plist"
printf 'APPL????' > "$OUT/PkgInfo"
echo "BUILD OK $(du -sh "$OUT" | cut -f1)"
