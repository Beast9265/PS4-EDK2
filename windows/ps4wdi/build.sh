#!/bin/sh
# Build ps4wdi.sys (NDIS 6.50 WDI miniport, Windows 10) with clang-cl + lld-link.
#   WDK=~/dev/wdk ./build.sh
# Header case links: ./fixcase.sh once.
# PS4WDI_DEBUG=1 ./build.sh: trace buffer persisted to the device key ("Trace"); never ship it.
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
clang-cl /nologo /c /O2 /W3 /GS /Gy /Zi /kernel /GR- /EHs-c- /Zc:wchar_t- /Zc:threadSafeInit- /std:c++17 \
  /D_AMD64_ /DAMD64 /D_WIN64 /DNTDDI_VERSION=0x0A000008 /D_WIN32_WINNT=0x0A00 /DPOOL_NX_OPTIN=1 /D_KERNEL_MODE=1 \
  /DNDIS_MINIPORT_DRIVER=1 /DNDIS650_MINIPORT=1 /DNDIS_WDM=1 \
  -Wno-unused-parameter -Wno-microsoft-anon-tag -Wno-ignored-pragma-intrinsic -Wno-pragma-pack -Wno-nonportable-include-path \
  -Wno-microsoft-template -Wno-ignored-attributes -Wno-unknown-pragmas -Wno-missing-braces -Wno-invalid-offsetof -Wno-microsoft-cast \
  -Wno-microsoft-exception-spec -Wno-dangling-else -Wno-unused-value \
  ${PS4WDI_DEBUG:+/DPS4WDI_DEBUG} \
  /imsvc out/inc /imsvc "$I/km" /imsvc "$SH" /imsvc "$I/km/crt" /imsvc "$I/km/wlan/1.0" \
  ps4wdi.cpp /Foout/ps4wdi.obj
# /GS: __security_cookie, __security_check_cookie and GsDriverEntry (cookie init, then DriverEntry)
# come from bufferoverflowfastfailk.lib.  CFG stays off: see the note at _guard_dispatch_icall in ps4wdi.cpp.
lld-link /nologo /driver /guard:no /tsaware:no /subsystem:native,10.0 /entry:GsDriverEntry /machine:x64 \
  /nodefaultlib /release /debug /pdb:out/ps4wdi.pdb \
  out/ps4wdi.obj "$L/wlan/1.0/TLVGeneratorParser.lib" \
  "$L/ndis.lib" "$L/ntoskrnl.lib" "$L/hal.lib" "$L/bufferoverflowfastfailk.lib" "$L/libcntpr.lib" "$L/ntstrsafe.lib" "$L/ksecdd.lib" \
  /section:.data,RW /map:out/ps4wdi.map /out:out/ps4wdi.sys
ls -l out/ps4wdi.sys
