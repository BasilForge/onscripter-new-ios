#!/bin/bash
# Runs the simulator build with the smoke-test game and checks what the
# simulator can show. SDL_GPU does not support the iOS Simulator (its Metal
# device is Apple2-class, SDL needs Apple3), so drawing is checked on the phone.
# Here:
#   - the app starts, finds the game in Documents and loads the packed script,
#   - the renderer gets as far as Metal and stops only on SDL's simulator limit,
#   - the app survives a trip to the background and logs it,
#   - no new crash report for onscripter-new.
# A screenshot (shot-resumed.png), engine.log (console) and engine-out.txt,
# engine-err.txt (the log files) go to <out-dir>.
#
# Usage: ios-smoke.sh <simulator-zip> <game-dir> <out-dir>
set -uo pipefail

if [ $# -ne 3 ]; then
  echo "Usage: $0 <simulator-zip> <game-dir> <out-dir>" >&2
  exit 2
fi

zip="$1"
game="$2"
mkdir -p "$3"
out="$(cd "$3" && pwd)"
BUNDLE=io.github.basilforge.umineko
EXE=onscripter-new
REPORTS="$HOME/Library/Logs/DiagnosticReports"
failed=0

fail() {
  echo "::error::smoke: $*"
  failed=1
}

work="$(mktemp -d)"
unzip -q "$zip" -d "$work"
app="$(find "$work" -maxdepth 2 -name '*.app' -type d | head -1)"
[ -n "$app" ] || { echo "::error::smoke: no .app in $zip"; exit 1; }

# An iPhone Pro Max on the newest iOS runtime.
runtime="$(xcrun simctl list runtimes -j | python3 -c '
import json, sys
r = [x for x in json.load(sys.stdin)["runtimes"] if x["platform"] == "iOS" and x["isAvailable"]]
print(r[-1]["identifier"])')"
devtype="$(xcrun simctl list runtimes -j | python3 -c '
import json, sys
r = [x for x in json.load(sys.stdin)["runtimes"] if x["identifier"] == sys.argv[1]][0]
t = [d["identifier"] for d in r["supportedDeviceTypes"] if d["name"].startswith("iPhone") and d["name"].endswith("Pro Max")]
print(t[-1])' "$runtime")"
echo "Simulator: $devtype on $runtime"

udid="$(xcrun simctl create umineko-smoke "$devtype" "$runtime")"
cleanup() {
  xcrun simctl shutdown "$udid" >/dev/null 2>&1
  xcrun simctl delete "$udid" >/dev/null 2>&1
  rm -rf "$work"
}
trap cleanup EXIT

xcrun simctl boot "$udid"
xcrun simctl bootstatus "$udid" -b >/dev/null
xcrun simctl install "$udid" "$app"
data="$(xcrun simctl get_app_container "$udid" "$BUNDLE" data)"
mkdir -p "$data/Documents/SmokeGame"
cp -R "$game/." "$data/Documents/SmokeGame/"

mkdir -p "$REPORTS"
ls "$REPORTS" > "$work/reports-before"

running() {
  pgrep -x "$EXE" >/dev/null
}
# The launcher passes --use-logfile: after the first lines on the console, the
# engine logs to Documents/SaveData/out.txt and err.txt.
logtext() {
  cat "$out/engine.log" "$data/Documents/SaveData/out.txt" "$data/Documents/SaveData/err.txt" 2>/dev/null
}
logged() { # wait up to $2 seconds for the line $1 in the log
  local end=$(( $(date +%s) + $2 ))
  until logtext | grep -qF "$1"; do
    [ "$(date +%s)" -ge "$end" ] && return 1
    sleep 1
  done
}

xcrun simctl launch --console-pty "$udid" "$BUNDLE" > "$out/engine.log" 2>&1 &
# A fresh CI simulator took about 5 minutes to start the first app.
if ! logged "Trying to initialise Metal renderer" 600; then
  fail "the engine did not reach the renderer within 10 minutes"
fi
sleep 5 # let the renderer finish starting, or show its error, before the background trip

# Background and foreground: Settings takes the screen, then the app is
# brought back (simctl launch activates a running app).
xcrun simctl launch "$udid" com.apple.Preferences >/dev/null
logged "lifecycle watch: did enter background" 30 || fail "the log has no 'lifecycle watch: did enter background'"
sleep 3
xcrun simctl launch "$udid" "$BUNDLE" >/dev/null
sleep 3
running || fail "the app did not survive going to the background"
xcrun simctl io "$udid" screenshot "$out/shot-resumed.png" >/dev/null
xcrun simctl terminate "$udid" "$BUNDLE" >/dev/null 2>&1

# The engine logs to files under Documents/SaveData on iOS.
for f in out.txt err.txt; do
  [ -f "$data/Documents/SaveData/$f" ] && cp "$data/Documents/SaveData/$f" "$out/engine-$f"
done

ls "$REPORTS" > "$work/reports-after"
new_reports="$(comm -13 <(sort "$work/reports-before") <(sort "$work/reports-after") | grep "^$EXE" || true)"
if [ -n "$new_reports" ]; then
  for r in $new_reports; do cp "$REPORTS/$r" "$out/"; done
  fail "new crash report(s): $new_reports"
fi

logs="$(cat "$out"/engine*.log "$out"/engine-*.txt 2>/dev/null)"
expect() {
  grep -qF "$1" <<<"$logs" || fail "the log has no '$1'"
}
expect "/Documents/SmokeGame, "
expect "backup exclusion 1/1" # the game folder, and nothing else, is kept out of iCloud backup
expect "/SmokeGame/language_ar/:" # default.cfg read (lang-dir)
expect "/SaveData/iOSSmokeTest/:" # script.file read (its ;gameid names the save folder)
expect "lifecycle watch registered: 1"
expect "lifecycle watch: will enter foreground"

# The only renderer failure allowed is SDL's own simulator limit.
if grep -qF "Init Error" <<<"$logs" &&
   ! grep -qF "Device does not meet the hardware requirements for SDL_GPU Metal" <<<"$logs"; then
  fail "the renderer failed for another reason than the simulator's Metal limit"
fi
grep -qF "iOS window:" <<<"$logs" ||
  echo "::notice::smoke: SDL_GPU has no Metal on the iOS Simulator; drawing, Arabic text and video are checked on the phone"

if [ "$failed" -ne 0 ]; then
  echo "Smoke test FAILED; see $out"
  exit 1
fi
echo "Smoke test passed; log and screenshot in $out"
