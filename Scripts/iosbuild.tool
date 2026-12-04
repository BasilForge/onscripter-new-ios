#!/bin/bash
#
# iosbuild.tool
# onscripter-new
#
# Packages a configure-built iOS engine as Umineko.app, then as an unsigned
# Umineko.ipa for devices (the sideloading tool signs it) or as an ad-hoc
# signed Umineko-simulator.zip for the simulator.
# Usage: iosbuild.tool <build-dir> <out-dir> <device|simulator>
#
# Consult LICENSE file for licensing terms and copyright holders.
#

set -euo pipefail

usage="Usage: iosbuild.tool build-dir out-dir device|simulator"
project_dir="$(cd "$(dirname "$0")/.." && pwd)"
build_dir="$(cd "${1:?$usage}" && pwd)"
out_dir="${2:?$usage}"
target="${3:?$usage}"

case "$target" in
  device)    sdk=iphoneos;        supported=iPhoneOS ;;
  simulator) sdk=iphonesimulator; supported=iPhoneSimulator ;;
  *) echo "$usage" >&2; exit 2 ;;
esac

mkdir -p "$out_dir"
out_dir="$(cd "$out_dir" && pwd)"
work="$(mktemp -d "$build_dir/ios-package.XXXXXX")"
trap 'rm -rf "$work"' EXIT

app="$out_dir/Umineko.app"
rm -rf "$app"
mkdir -p "$app"
cp "$build_dir/onscripter-new" "$app/onscripter-new"
chmod 755 "$app/onscripter-new"
cp "$project_dir/LICENSE" "$project_dir/LICENSE-BSD" "$project_dir/LICENSE-GPLv2" "$app/"

cp "$project_dir/Resources/Bundle/Info-ios.plist" "$app/Info.plist"
/usr/libexec/PlistBuddy \
  -c "Add :CFBundleSupportedPlatforms array" \
  -c "Add :CFBundleSupportedPlatforms:0 string $supported" \
  -c "Add :DTPlatformName string $sdk" \
  "$app/Info.plist"

# Asset catalog: the app icon and the black launch screen colour.
catalog="$work/Assets.xcassets"
mkdir -p "$catalog/LaunchBackground.colorset"
printf '{ "info": { "author": "xcode", "version": 1 } }\n' > "$catalog/Contents.json"
cp -R "$project_dir/Resources/Bundle/Images.xcassets/AppIcon-ios.appiconset" "$catalog/AppIcon.appiconset"
cat > "$catalog/LaunchBackground.colorset/Contents.json" <<'EOF'
{
  "colors": [ { "idiom": "universal", "color": { "color-space": "srgb",
    "components": { "red": "0.000", "green": "0.000", "blue": "0.000", "alpha": "1.000" } } } ],
  "info": { "author": "xcode", "version": 1 }
}
EOF
xcrun actool "$catalog" --compile "$app" --platform "$sdk" --target-device iphone \
  --minimum-deployment-target 16.0 --app-icon AppIcon \
  --output-partial-info-plist "$work/assets.plist" --output-format human-readable-text
/usr/libexec/PlistBuddy -c "Merge $work/assets.plist" "$app/Info.plist"
plutil -lint "$app/Info.plist"

# The app must not depend on anything outside the iOS system.
otool -L "$app/onscripter-new"
if otool -L "$app/onscripter-new" | tail -n +2 | awk '{print $1}' | grep -Ev '^(/System/Library/|/usr/lib/)'; then
  echo 'Unexpected non-system dynamic library dependency' >&2
  exit 1
fi

if [ "$target" == "device" ]; then
  mkdir "$work/Payload"
  cp -R "$app" "$work/Payload/"
  rm -f "$out_dir/Umineko.ipa"
  (cd "$work" && zip -qry "$out_dir/Umineko.ipa" Payload)
  echo "Packaged $out_dir/Umineko.ipa (unsigned)"
else
  # The simulator on Apple silicon refuses unsigned apps.
  codesign --force --sign - "$app"
  rm -f "$out_dir/Umineko-simulator.zip"
  (cd "$out_dir" && ditto -c -k --keepParent Umineko.app Umineko-simulator.zip)
  echo "Packaged $out_dir/Umineko-simulator.zip (ad-hoc signed)"
fi
