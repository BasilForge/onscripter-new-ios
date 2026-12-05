#!/bin/bash
#
# ios-check-bundle.sh
# onscripter-new
#
# Checks an iOS app bundle's Info.plist and executable against what the iOS
# port needs: identity, iPhone-only landscape full screen, Files app access,
# the UIScene life cycle left to SDL, and an arm64 iOS 16 executable.
# Usage: ios-check-bundle.sh <Umineko.app> [ios|iossim]
#
# Consult LICENSE file for licensing terms and copyright holders.
#

app="$1"
platform="${2:-ios}"
plist="$app/Info.plist"
fails=0

pb() { /usr/libexec/PlistBuddy -c "Print :$1" "$plist" 2>/dev/null; }
expect() {
  local got
  got=$(pb "$1")
  if [ "$got" != "$2" ]; then
    echo "$1: '$got', want '$2'"
    fails=1
  fi
}
absent() {
  if pb "$1" >/dev/null; then
    echo "$1 must not be set"
    fails=1
  fi
}

if ! plutil -lint "$plist" >/dev/null 2>&1; then
  echo "$plist is missing or does not lint"
  exit 1
fi

expect CFBundleIdentifier io.github.basilforge.umineko
expect CFBundleDisplayName Umineko
expect CFBundleExecutable onscripter-new
expect MinimumOSVersion 16.0
expect UIDeviceFamily:0 1
absent UIDeviceFamily:1
expect UIFileSharingEnabled true
expect LSSupportsOpeningDocumentsInPlace true
expect UIRequiresFullScreen true
expect UIStatusBarHidden true
if ! pb UILaunchScreen >/dev/null; then
  echo "UILaunchScreen missing"
  fails=1
fi
orientations=$(pb UISupportedInterfaceOrientations | grep -o 'UIInterfaceOrientation[A-Za-z]*' | sort | tr '\n' ' ')
if [ "$orientations" != "UIInterfaceOrientationLandscapeLeft UIInterfaceOrientationLandscapeRight " ]; then
  echo "UISupportedInterfaceOrientations: '$orientations', want landscape left and right only"
  fails=1
fi
# SDL configures scenes itself (SDL docs/INTRO-xcode.md).
absent UIApplicationSceneManifest
absent UIMainStoryboardFile
# ProMotion phones draw up to 120 Hz (engine-perf design 2026-12-05).
expect CADisableMinimumFrameDurationOnPhone true

executable="$app/onscripter-new"
if [ -f "$executable" ]; then
  bash "$(dirname "$0")/ios-check-platform.sh" "$executable" "$platform" 16.0 || fails=1
else
  echo "executable $executable missing"
  fails=1
fi

if [ $fails -ne 0 ]; then
  exit 1
fi
echo "$app matches the iOS bundle requirements"
