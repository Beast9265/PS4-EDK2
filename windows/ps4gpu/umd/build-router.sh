#!/bin/sh
# Builds upstream's D3D10/11 UMD router (driver/umd/router, bc250d3d_router.dll) for x64 - or, with ARCH=x86, the
# router of 32-bit processes (bc250d3d_router32.dll, UserModeDriverNameWow; XWIN32 = an xwin splat of --arch x86) -
# with clang-cl and lld-link
# against xwin and the WDK headers, as tools/build/build-umd-router.ps1 does on Windows (/MT, no C runtime DLL).
# The source is the upstream checkout on branch ps4 (AMDGPU_WDDM); nothing of it is copied here.
set -e
HERE=$(cd "$(dirname "$0")" && pwd)
R=${AMDGPU_WDDM:-$HOME/dev/ref/amdgpu-wddm}
ARCH=${ARCH:-x64}
if [ "$ARCH" = x86 ]; then
  X=${XWIN32:-$HOME/dev/xwin-x86}; TRIPLE=i686-pc-windows-msvc; MARCH=pentium4; LA=x86; MACHINE=x86; SFX=32
else
  X=${XWIN:-$HOME/dev/xwin}; TRIPLE=x86_64-pc-windows-msvc; MARCH=x86-64-v2; LA=x86_64; MACHINE=x64; SFX=
fi
WDKI=${WDK:-$HOME/dev/wdk}/microsoft.windows.wdk.x64/c/Include/10.0.26100.0
OUT=${OUT:-$HOME/dev/mesa-wddm/desk/router$SFX}
mkdir -p "$OUT/obj"
INC="/imsvc $X/crt/include /imsvc $X/sdk/include/ucrt /imsvc $WDKI/um /imsvc $WDKI/shared /imsvc $X/sdk/include/um /imsvc $X/sdk/include/shared"
CF="--target=$TRIPLE /nologo /O2 /MT /DNDEBUG /Zi -march=$MARCH -Wno-everything -Werror=cast-calling-convention ${ROUTER_EXTRA:-/DBC250_ROUTER_TEST_LOADER_OVERRIDES}"
CF="$CF /FI $HERE/compat/clangcl-msvc-intrin.h"
for s in state transfer windows_lock windows client; do
  clang-cl $CF $INC /TC /c "$R/driver/state/$s.c" "/Fo$OUT/obj/$s.obj"
done
for s in router front-adapter front-device front-dxgi; do
  clang-cl $CF $INC /TP /std:c++17 /c "$R/driver/umd/router/$s.cpp" "/Fo$OUT/obj/$s.obj"
done
lld-link /nologo /dll /machine:$MACHINE /debug /ignore:4099 /opt:ref /opt:icf "/libpath:$X/crt/lib/$LA" \
  "/libpath:$X/sdk/lib/ucrt/$LA" "/libpath:$X/sdk/lib/um/$LA" "$OUT"/obj/*.obj \
  onecore.lib uuid.lib setupapi.lib advapi32.lib "/out:$OUT/bc250d3d_router$SFX.dll" "/pdb:$OUT/bc250d3d_router$SFX.pdb"
llvm-objdump -p "$OUT/bc250d3d_router$SFX.dll" | grep -i "DLL Name" | sort -u
llvm-objdump -p "$OUT/bc250d3d_router$SFX.dll" | sed -n '/Export Table/,/^$/p' | head -20
