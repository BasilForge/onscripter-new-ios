#!/bin/bash
#
# ios-check-platform.sh
# onscripter-new
#
# Checks that every static library in a directory (or one given binary) was
# built for arm64 iOS (device or simulator) with the given minimum version, so
# a dependency that silently configured a macOS build is caught before the
# engine links it.
# Usage: ios-check-platform.sh <lib-dir|binary> <ios|iossim> <minos>
#
# Consult LICENSE file for licensing terms and copyright holders.
#

dir="$1"
want="$2"
minos="$3"

case "$want" in
  ios)    platforms="2 IOS" ;;
  iossim) platforms="7 IOSSIMULATOR" ;;
  *) echo "usage: $0 <lib-dir> <ios|iossim> <minos>"; exit 2 ;;
esac

shopt -s nullglob
if [ -f "$dir" ]; then
  libs=("$dir")
else
  libs=("$dir"/*.a)
fi
if [ ${#libs[@]} -eq 0 ]; then
  echo "no static libraries in $dir"
  exit 1
fi

bad=0
for lib in "${libs[@]}"; do
  name=$(basename "$lib")
  archs=$(lipo -archs "$lib" 2>/dev/null)
  if [ "$archs" != "arm64" ]; then
    echo "$name: architectures '$archs', want arm64"
    bad=1
    continue
  fi
  # otool prints each object's LC_BUILD_VERSION as "platform N" and "minos X.Y".
  found=$(otool -l "$lib" | awk '/cmd LC_BUILD_VERSION/ { b = 1 } b && $1 == "platform" { p = $2 } b && $1 == "minos" { print p, $2; b = 0 }' | sort -u)
  if [ -z "$found" ]; then
    echo "$name: no LC_BUILD_VERSION records"
    bad=1
    continue
  fi
  while read -r platform version; do
    if [[ " $platforms " != *" $platform "* ]] || [ "$version" != "$minos" ]; then
      echo "$name: platform $platform minos $version, want $want minos $minos"
      bad=1
    fi
  done <<< "$found"
done

if [ $bad -ne 0 ]; then
  exit 1
fi
echo "all ${#libs[@]} libraries in $dir are arm64 $want minos $minos"
