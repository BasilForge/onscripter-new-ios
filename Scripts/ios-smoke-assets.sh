#!/bin/bash
# Builds the iOS smoke-test game from Tests/iOSSmoke/game: packs its script,
# generates the media with ffmpeg and adds the Amiri font from a pinned,
# checksummed release. Nothing in it comes from Umineko.
#
# Usage: ios-smoke-assets.sh <out-dir>
set -euo pipefail

if [ $# -ne 1 ]; then
  echo "Usage: $0 <out-dir>" >&2
  exit 2
fi

out="$1"
root="$(cd "$(dirname "$0")/.." && pwd)"
src="$root/Tests/iOSSmoke/game"
AMIRI_VERSION=1.003
AMIRI_SHA256=81af0aff7d2086d8af24cea7202f7546130997982534691373485cd96744d05e

rm -rf "$out"
mkdir -p "$out/smoke" "$out/fonts" "$out/language_ar/fonts_rtl" "$out/language_ar/fonts_sets/amiri"

cp "$src/default.cfg" "$out/"
# A --release-build engine reads only the compressed script.file.
python3 "$root/Scripts/ons-script-pack.py" pack "$src/script.txt" "$out/script.file"

ffmpeg -v error -y -f lavfi -i testsrc2=size=1920x1080 -frames:v 1 "$out/smoke/bg.png"
# ffmpeg's own vorbis encoder: Homebrew's ffmpeg no longer ships libvorbis.
ffmpeg -v error -y -f lavfi -i sine=frequency=440:duration=2 -ac 2 -c:a vorbis -strict experimental "$out/smoke/beep.ogg"
ffmpeg -v error -y -f lavfi -i testsrc=size=1280x720:rate=30:duration=4 \
  -f lavfi -i sine=frequency=660:duration=4 \
  -c:v libx264 -pix_fmt yuv420p -c:a aac -shortest "$out/smoke/clip.mp4"

tmp="$(mktemp -d)"
trap 'rm -rf "$tmp"' EXIT
curl -fsSL -o "$tmp/amiri.zip" "https://github.com/aliftype/amiri/releases/download/$AMIRI_VERSION/Amiri-$AMIRI_VERSION.zip"
echo "$AMIRI_SHA256  $tmp/amiri.zip" | shasum -a 256 -c -
unzip -q -j "$tmp/amiri.zip" '*Amiri-Regular.ttf' -d "$tmp"

cp "$tmp/Amiri-Regular.ttf" "$out/fonts/default.ttf"
# fonts_rtl holds the translation's own fonts, which store mirrored glyphs; here
# they only size the set. The script picks set 1, a normal font, the way the
# settings page does, so the text is drawn from fonts_sets/amiri.
for dir in "$out/language_ar/fonts_rtl" "$out/language_ar/fonts_sets/amiri"; do
  cp "$tmp/Amiri-Regular.ttf" "$dir/default.ttf"
  cp "$tmp/Amiri-Regular.ttf" "$dir/font1.ttf"
done
echo "amiri 1.0" > "$out/language_ar/fonts_sets/sets.cfg"

echo "Smoke-test game ready in $out"
