#!/bin/bash
# Runs the simulator build with the smoke-test game and checks it:
#   - the app is still running 10 s after launch and then reaches `end` by itself,
#   - the screenshots are not a single colour,
#   - no new crash report for onscripter-new.
# Screenshots (shot-*.png), engine.log and the engine's own log files go to <out-dir>.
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

# The newest iPhone Pro Max the newest iOS runtime offers.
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

xcrun simctl launch --console-pty "$udid" "$BUNDLE" > "$out/engine.log" 2>&1 &
started=$(date +%s)
at() { # wait until $1 seconds after launch
  local now=$(( $(date +%s) - started ))
  [ "$now" -lt "$1" ] && sleep $(( $1 - now ))
}
running() {
  pgrep -x "$EXE" >/dev/null
}

at 4
xcrun simctl io "$udid" screenshot "$out/shot-text.png" >/dev/null
at 10
running || fail "the app is not running 10 s after launch"
xcrun simctl io "$udid" screenshot "$out/shot-video.png" >/dev/null

# The script ends at about 13 s; give it a generous margin to quit by itself.
while running && [ $(( $(date +%s) - started )) -lt 45 ]; do
  sleep 1
done
running && fail "the app did not reach 'end' within 45 s"
xcrun simctl io "$udid" screenshot "$out/shot-end.png" >/dev/null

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

# A single-coloured screenshot means nothing was drawn. The CI simulator may
# lack Metal, so this is a warning: the visual check then moves to the phone.
python3 -m venv "$work/venv" && "$work/venv/bin/pip" -q install pillow
for shot in shot-text.png shot-video.png; do
  if ! "$work/venv/bin/python" - "$out/$shot" <<'EOF'
import sys
from PIL import Image, ImageStat
stddev = max(ImageStat.Stat(Image.open(sys.argv[1]).convert("RGB")).stddev)
print(f"{sys.argv[1]}: pixel stddev {stddev:.1f}")
sys.exit(0 if stddev > 5 else 1)
EOF
  then
    echo "::warning::smoke: $shot is a single colour; Metal may be unavailable in the CI simulator, check rendering on the phone"
  fi
done

if [ "$failed" -ne 0 ]; then
  echo "Smoke test FAILED; see $out"
  exit 1
fi
echo "Smoke test passed; screenshots in $out"
