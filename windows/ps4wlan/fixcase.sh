#!/bin/sh
# Rebuild until no "file not found" remains, linking each missing header
# name (as the includer spells it) to the real file, searched
# case-insensitively in the build's own include directories, in order.
cd "$(dirname "$0")"
WDK=${WDK:-$HOME/dev/wdk}
V=10.0.26100.0
W=$WDK/microsoft.windows.wdk.x64/c
I=$W/Include/$V
SH=$WDK/microsoft.windows.sdk.cpp/c/Include/$V/shared
DIRS="$I/km $SH $I/km/crt $W/Include/wdf/kmdf/1.33 $I/km/netcx/kmdf/adapter/2.1 $SH/netcx/shared/1.0 $I/km/wificx/1.1 $I/km/wlan/2.0"
mkdir -p out/inc
# clang rejects "enum _WDF_REQUEST_TYPE : int;" followed by a definition
# without the type: use a copy of wdfdevice.h with an MS-style forward declaration
rm -rf out/kmdf; mkdir -p out/kmdf
for f in "$W"/Include/wdf/kmdf/1.33/*; do ln -sf "$f" out/kmdf/; done
rm -f out/kmdf/wdfdevice.h
sed 's/^enum _WDF_REQUEST_TYPE : int;/enum _WDF_REQUEST_TYPE;/' "$W/Include/wdf/kmdf/1.33/wdfdevice.h" > out/kmdf/wdfdevice.h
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
