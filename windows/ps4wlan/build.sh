#!/bin/sh
# Build ps4wlan.sys (KMDF 1.33 + NetAdapterCx 2.5 + WiFiCx 1.2) with clang-cl + lld-link.
#   WDK=~/dev/wdk ./build.sh
#   PS4WLAN_DEBUG=1 ./build.sh   debug build: verbose trace kept in the device registry key (never ship)
set -e
cd "$(dirname "$0")"
WDK=${WDK:-$HOME/dev/wdk}
V=10.0.26100.0
W=$WDK/microsoft.windows.wdk.x64/c
I=$W/Include/$V
SH=$WDK/microsoft.windows.sdk.cpp/c/Include/$V/shared
L=$W/Lib/$V/km/x64
mkdir -p out out/inc
# (/tsaware:no: the kernel refuses images marked terminal-server aware, error 487)
# Windows headers include each other with mixed case; out/inc holds
# symlinks under the spellings they ask for (made by fixcase.sh).
# /GS: stack cookies; __security_cookie / __security_check_cookie come from
# bufferoverflowfastfailk.lib and the kernel seeds the cookie through our load config.
# /guard:cf stays off: see the load config comment in ps4wlan.cpp.
DBG=
[ -n "$PS4WLAN_DEBUG" ] && DBG=/DPS4WLAN_DEBUG
clang-cl /nologo /c /O2 /W3 /GS /Gy $DBG /Zi /kernel /GR- /EHs-c- /Zc:wchar_t- /std:c++17 \
  /D_AMD64_ /DAMD64 /D_WIN64 /DNTDDI_VERSION=0x0A000010 /D_WIN32_WINNT=0x0A00 /DPOOL_NX_OPTIN=1 /D_KERNEL_MODE=1 \
  /DKMDF_VERSION_MAJOR=1 /DKMDF_VERSION_MINOR=33 /DKMDF_MINIMUM_VERSION_REQUIRED=33 \
  /DNETADAPTER_VERSION_MAJOR=2 /DNETADAPTER_VERSION_MINOR=1 /DNETADAPTER_MINIMUM_VERSION_REQUIRED=1 \
  /DWIFI_VERSION_MAJOR=1 /DWIFI_VERSION_MINOR=1 /DNET_VERSION_MAJOR=2 /DNET_VERSION_MINOR=1 /DNET_MINIMUM_VERSION_REQUIRED=1 \
  -Wno-unused-parameter -Wno-microsoft-anon-tag -Wno-ignored-pragma-intrinsic -Wno-pragma-pack -Wno-nonportable-include-path \
  -Wno-microsoft-template -Wno-ignored-attributes -Wno-unknown-pragmas -Wno-missing-braces -Wno-invalid-offsetof -Wno-microsoft-cast \
  -Wno-microsoft-exception-spec -Wno-dangling-else -Wno-unused-value \
  /imsvc out/inc /imsvc "$I/km" /imsvc "$SH" /imsvc "$I/km/crt" /imsvc out/kmdf \
  /imsvc "$I/km/netcx/kmdf/adapter/2.1" /imsvc "$SH/netcx/shared/1.0" /imsvc "$I/km/wificx/1.1" /imsvc "$I/km/wlan/2.0" \
  ps4wlan.cpp /Foout/ps4wlan.obj
lld-link /nologo /driver /guard:no /tsaware:no /subsystem:native,10.0 /entry:FxDriverEntry /machine:x64 \
  /nodefaultlib /release /debug /pdb:out/ps4wlan.pdb \
  out/ps4wlan.obj "$W/Lib/wdf/kmdf/x64/1.33/wdfdriverentry.lib" "$W/Lib/wdf/kmdf/x64/1.33/wdfldr.lib" \
  "$L/netcx/kmdf/adapter/2.1/netadaptercxstub.lib" "$L/wificx/1.1/wificxstub.lib" "$L/wlan/2.0/WificxTLVGenParse.lib" \
  "$L/ntoskrnl.lib" "$L/hal.lib" "$L/bufferoverflowfastfailk.lib" "$L/libcntpr.lib" "$L/ntstrsafe.lib" \
  /section:.data,RW /map:out/ps4wlan.map /out:out/ps4wlan.sys
ls -l out/ps4wlan.sys
