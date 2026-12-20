#!/bin/sh
# Build the experimental Baikal TX-only PnP probe using the pinned WDK.
set -e
cd "$(dirname "$0")"
WDK=${WDK:-$HOME/dev/wdk}
V=10.0.26100.0
KM=$WDK/microsoft.windows.wdk.x64/c/Include/$V/km
SH=$WDK/microsoft.windows.sdk.cpp/c/Include/$V/shared
CRT=$WDK/microsoft.windows.wdk.x64/c/Include/$V/km/crt
LIB=$WDK/microsoft.windows.wdk.x64/c/Lib/$V/km/x64
mkdir -p out
clang-cl /nologo /c /O2 /W4 /GS /Gy /Zi /kernel /Zc:wchar_t- \
  /DNDIS_MINIPORT_DRIVER=1 /DNDIS630_MINIPORT=1 /D_AMD64_ /DAMD64 /D_WIN64 /DNTDDI_VERSION=0x0A000000 /D_WIN32_WINNT=0x0A00 /DPOOL_NX_OPTIN=1 \
  -Wno-microsoft-anon-tag -Wno-ignored-pragma-intrinsic -Wno-pragma-pack \
  /imsvc "$KM" /imsvc "$SH" /imsvc "$CRT" ps4mtsnet.c /Foout/ps4mtsnet.obj
# Reuse the miniport's CRT implementations: WDK memset function-override
# metadata is malformed by lld-link and caused bugcheck 1A/101B in 1.0.0.0.
# Keep /GS and GsDriverEntry for the WDM driver itself.
clang-cl /nologo /c /O2 /GS- /kernel -fno-builtin ../crt.c /Foout/crt.obj
lld-link /nologo /driver /subsystem:native,10.0 /entry:GsDriverEntry /machine:x64 \
  /nodefaultlib /release /tsaware:no /debug /pdb:out/ps4mtsnet.pdb \
  out/ps4mtsnet.obj out/crt.obj "$LIB/ndis.lib" "$LIB/ntoskrnl.lib" "$LIB/hal.lib" \
  "$LIB/bufferoverflowfastfailk.lib" \
  /out:out/ps4mtsnet.sys
ls -l out/ps4mtsnet.sys

