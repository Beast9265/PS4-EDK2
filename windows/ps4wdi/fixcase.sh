#!/bin/sh
# Rebuild until no "file not found" remains, linking each missing header
# name (as the includer spells it) to the real file, searched
# case-insensitively in the build's include directories, in order.
cd "$(dirname "$0")"
WDK=${WDK:-$HOME/dev/wdk}
V=10.0.26100.0
W=$WDK/microsoft.windows.wdk.x64/c
I=$W/Include/$V
SH=$WDK/microsoft.windows.sdk.cpp/c/Include/$V/shared
DIRS="$I/km $SH $I/km/crt $I/km/wlan/1.0"
mkdir -p out/inc
for i in $(seq 1 80); do
  miss=$(./build.sh 2>&1 | sed -n "s/.*fatal error: '\(.*\)' file not found.*/\1/p" | head -1)
  [ -z "$miss" ] && break
  real=""
  for d in $DIRS; do
    real=$(find "$d" -maxdepth 3 -ipath "$d/$miss" 2>/dev/null | head -1)
    [ -n "$real" ] && break
  done
  [ -z "$real" ] && { echo "not found: $miss"; exit 1; }
  mkdir -p "out/inc/$(dirname "$miss")"
  ln -sf "$real" "out/inc/$miss"
  echo "linked $miss -> $real"
done
