#!/bin/sh
# Build ps4cks.sys (the CKS keeper for Windows 10) with clang-cl + lld-link against the WDK NuGet packages.
#   WDK=~/dev/wdk ./build.sh
set -e
cd "$(dirname "$0")"
WDK=${WDK:-$HOME/dev/wdk}
V=10.0.26100.0
KM=$WDK/microsoft.windows.wdk.x64/c/Include/$V/km
SH=$WDK/microsoft.windows.sdk.cpp/c/Include/$V/shared
CRT=$WDK/microsoft.windows.wdk.x64/c/Include/$V/km/crt
LIB=$WDK/microsoft.windows.wdk.x64/c/Lib/$V/km/x64
mkdir -p out
clang-cl /nologo /c /O2 /W4 /GS- /Gy /Zi /kernel /Zc:wchar_t- -fno-builtin \
  /D_AMD64_ /DAMD64 /D_WIN64 /DNTDDI_VERSION=0x0A000000 /D_WIN32_WINNT=0x0A00 /DPOOL_NX_OPTIN=1 \
  -Wno-unused-parameter -Wno-microsoft-anon-tag -Wno-ignored-pragma-intrinsic -Wno-pragma-pack -Wno-sizeof-array-div \
  /imsvc "$KM" /imsvc "$SH" /imsvc "$CRT" \
  ps4cks.c /Foout/ps4cks.obj
# memset / memcpy without the MSVC "function override" metadata lld-link cannot place (see ps4gbe/crt.c)
clang-cl /nologo /c /O2 /GS- /kernel -fno-builtin ../ps4gbe/crt.c /Foout/crt.obj
lld-link /nologo /driver /subsystem:native,10.0 /entry:DriverEntry /machine:x64 \
  /nodefaultlib /release /merge:.rdata=.text /tsaware:no /section:.text,ERP /section:.data,RWP /section:.pdata,RP \
  /debug /pdb:out/ps4cks.pdb \
  out/ps4cks.obj out/crt.obj "$LIB/ntoskrnl.lib" \
  /out:out/ps4cks.sys
ls -l out/ps4cks.sys
