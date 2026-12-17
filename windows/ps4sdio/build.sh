#!/bin/sh
# Build ps4sdio.sys with clang-cl + lld-link against the WDK NuGet packages.
#   WDK=~/dev/wdk ./build.sh
#   PS4SDIO_DEBUG=1  debug build (verbose traces, logs copied to the registry)
#   FW=path          firmware to pin (default ./sd8897_uapsta.bin, the file
#                    install.ps1 copies): its SHA-256 is compiled in and the
#                    driver refuses any other firmware.  No file: not pinned.
#   REQUIRE_FW_PIN=1 fail the build when there is no firmware to pin (release)
set -e
cd "$(dirname "$0")"
WDK=${WDK:-$HOME/dev/wdk}
V=10.0.26100.0
KM=$WDK/microsoft.windows.wdk.x64/c/Include/$V/km
SH=$WDK/microsoft.windows.sdk.cpp/c/Include/$V/shared
CRT=$WDK/microsoft.windows.wdk.x64/c/Include/$V/km/crt
LIB=$WDK/microsoft.windows.wdk.x64/c/Lib/$V/km/x64
mkdir -p out
FW=${FW:-sd8897_uapsta.bin}
FWDEF=
if [ -f "$FW" ]; then
  if command -v sha256sum >/dev/null 2>&1; then H=$(sha256sum "$FW" | cut -d' ' -f1)
  else H=$(shasum -a 256 "$FW" | cut -d' ' -f1); fi
  case "$H" in
    [0-9a-f]*) [ ${#H} -eq 64 ] || { echo "bad SHA-256 of $FW" >&2; exit 1; } ;;
    *) echo "bad SHA-256 of $FW" >&2; exit 1 ;;
  esac
  FWDEF="/DPS4SDIO_FW_SHA256_HEX=\"$H\""
  echo "firmware $FW pinned: SHA-256 $H"
elif [ -n "$REQUIRE_FW_PIN" ]; then
  echo "no firmware file $FW to pin" >&2; exit 1
else
  echo "WARNING: no firmware file $FW: the firmware hash is NOT pinned in this build" >&2
fi
clang-cl /nologo /c /O2 /W4 /WX- /GS- /Gy /Zi /kernel /Zc:wchar_t- \
  ${PS4SDIO_DEBUG:+/DPS4SDIO_DEBUG=$PS4SDIO_DEBUG} ${FWDEF:+"$FWDEF"} /D_AMD64_ /DAMD64 /D_WIN64 \
  /DNTDDI_VERSION=0x0A000000 /D_WIN32_WINNT=0x0A00 /DPOOL_NX_OPTIN=1 \
  -Wno-unused-parameter -Wno-microsoft-anon-tag -Wno-ignored-pragma-intrinsic -Wno-pragma-pack \
  /imsvc "$KM" /imsvc "$SH" /imsvc "$CRT" \
  ps4sdio.c /Foout/ps4sdio.obj
clang-cl /nologo /c /O2 /GS- /kernel -fno-builtin crt.c /Foout/crt.obj
lld-link /nologo /driver /subsystem:native,10.0 /entry:DriverEntry /machine:x64 \
  /nodefaultlib /release /merge:.rdata=.text /tsaware:no /section:.text,ERP /section:.data,RWP /section:.pdata,RP /debug /pdb:out/ps4sdio.pdb \
  out/ps4sdio.obj out/crt.obj "$LIB/ntoskrnl.lib" "$LIB/hal.lib" "$LIB/wdmsec.lib" "$LIB/ksecdd.lib" "$LIB/BufferOverflowFastFailK.lib" \
  /out:out/ps4sdio.sys
ls -l out/ps4sdio.sys
