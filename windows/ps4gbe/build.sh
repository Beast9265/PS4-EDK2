#!/bin/sh
# Build ps4gbe.sys with clang-cl + lld-link against the WDK NuGet packages.
#   WDK=~/dev/wdk ./build.sh            (release: no UART log, no addresses, no OptTrial)
#   PS4GBE_DEBUG=1 WDK=~/dev/wdk ./build.sh   (debug build)
set -e
cd "$(dirname "$0")"
WDK=${WDK:-$HOME/dev/wdk}
V=10.0.26100.0
KM=$WDK/microsoft.windows.wdk.x64/c/Include/$V/km
SH=$WDK/microsoft.windows.sdk.cpp/c/Include/$V/shared
CRT=$WDK/microsoft.windows.wdk.x64/c/Include/$V/km/crt
LIB=$WDK/microsoft.windows.wdk.x64/c/Lib/$V/km/x64
mkdir -p out
clang-cl /nologo /c /O2 /W4 /WX- /GS- /Gy /Zi /kernel /Zc:wchar_t- \
  ${PS4GBE_DEBUG:+/DPS4GBE_DEBUG=$PS4GBE_DEBUG} /D_AMD64_ /DAMD64 /D_WIN64 /DNDIS_MINIPORT_DRIVER=1 /DNDIS630_MINIPORT=1 \
  /DNTDDI_VERSION=0x0A000000 /D_WIN32_WINNT=0x0A00 /DPOOL_NX_OPTIN=1 \
  -Wno-unused-parameter -Wno-microsoft-anon-tag -Wno-ignored-pragma-intrinsic -Wno-pragma-pack \
  /imsvc "$KM" /imsvc "$SH" /imsvc "$CRT" \
  ps4gbe.c /Foout/ps4gbe.obj
clang-cl /nologo /c /O2 /GS- /kernel -fno-builtin crt.c /Foout/crt.obj
lld-link /nologo /driver /subsystem:native,10.0 /entry:DriverEntry /machine:x64 \
  /nodefaultlib /release /merge:.rdata=.text /tsaware:no /section:.text,ERP /section:.data,RWP /section:.pdata,RP /debug /pdb:out/ps4gbe.pdb \
  out/ps4gbe.obj out/crt.obj "$LIB/ndis.lib" "$LIB/ntoskrnl.lib" "$LIB/hal.lib" \
  /out:out/ps4gbe.sys
ls -l out/ps4gbe.sys
