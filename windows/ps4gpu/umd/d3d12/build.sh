#!/bin/sh
# Cross-builds upstream amdgpu-wddm's native D3D12 UMD (driver/umd/d3d12, amdgpu_wddm_d3d12.dll: the system d3d12.dll's
# OpenAdapter12 on an inline vkd3d-proton engine and hosted RADV) for the PS4: clang-cl + lld-link against xwin and the
# WDK NuGet headers, the recipe of tools/build/build-umd-d3d12.ps1 + build-engine-ddi.ps1 without their host gates,
# with Jaguar flags (-march=btver2: upstream builds AVX2).
#   UPSTREAM  the amdgpu-wddm checkout (branch ps4)            default ~/dev/ref/amdgpu-wddm
#   VKD3D     the vkd3d-proton fork, amdgpu-wddm/linear-mips-v15 (engine ABI 1.11, engine-ddi/engine-abi.json)
#   MESA      the Mesa tree of the hosted RADV (bc250_host_bootstrap.h)
#   ARCH      x64 (default) or x86
set -e
cd "$(dirname "$0")"
ARCH=${ARCH:-x64}
if [ "$ARCH" = x86 ]; then
  X=${XWIN32:-$HOME/dev/xwin-x86}; TRIPLE=i686-pc-windows-msvc; LA=x86; MACH=x86; SFX=32
else
  X=${XWIN:-$HOME/dev/xwin}; TRIPLE=x86_64-pc-windows-msvc; LA=x86_64; MACH=x64; SFX=
fi
W=${WDK:-$HOME/dev/wdk}/microsoft.windows.wdk.x64/c/Include/10.0.26100.0
R=${UPSTREAM:-$HOME/dev/ref/amdgpu-wddm}
V=${VKD3D:-$HOME/dev/ref/vkd3d-engine/src}
M=${MESA:-$HOME/dev/mesa-wddm/radv5}
# d3d12.h newer than the SDK's (the byte-offset buffer views of DDI 0121): DirectX-Headers, as upstream's -ApiInclude
A=${D3D12API:-$HOME/dev/mesa-wddm/subprojects/DirectX-Headers/subprojects/DirectX-Headers-1.0/include/directx}
S=$R/driver/umd/d3d12
OUT=${OUT:-$PWD/out$SFX}
mkdir -p "$OUT/obj/engine" "$OUT/obj/shell"
FLAGS="/nologo /std:c++20 /EHsc /O2 /MT /DNDEBUG /DNOMINMAX --target=$TRIPLE -fms-compatibility-version=19.40
  /clang:-march=btver2 -Wno-everything
  /imsvc$A /imsvc$X/crt/include /imsvc$X/sdk/include/ucrt /imsvc$X/sdk/include/um /imsvc$X/sdk/include/shared /imsvc$X/sdk/include/winrt
  /imsvc$W/um /imsvc$W/shared /imsvc$V/khronos/Vulkan-Headers/include /imsvc$V/libs/ddi /imsvc$M/src/util
  /I$R/driver/contract/third_party /I$R/driver/contract/uapi-shim ${EXTRA:-}"
ENGINE="context caps queue commands resources descriptors root-signature pipelines graphics queries tiles state-objects
  state-object-shell generic-programs work-graphs replay pso-async entry shader-container/shader-container
  shader-container/dxil-metadata shared-resource"
SHELL_SRCS="adapter adapter-caps device-engine hosted-dispatch queue-engine hosted-queue heap-import native-queue-ddi
  native-residency-ddi native-tables"
objs=""
build() {   # dir source-stem object-dir extra-include
  src="$1/$2.cpp"; o="$OUT/obj/$3/$(basename "$2").obj"; objs="$objs $o"
  if [ ! -f "$o" ] || [ "$src" -nt "$o" ] || [ -n "$FORCE" ]; then clang-cl $FLAGS $4 /c /Tp"$src" "/Fo$o" & fi
}
for s in $ENGINE; do build "$S/engine-ddi" "$s" engine "/I$S/engine-ddi"; done
for s in $SHELL_SRCS; do build "$S" "$s" shell ""; done
wait
lld-link /nologo /dll /machine:$MACH "/libpath:$X/crt/lib/$LA" "/libpath:$X/sdk/lib/ucrt/$LA" "/libpath:$X/sdk/lib/um/$LA" \
  "/def:$S/amdgpu_wddm_d3d12.def" $objs kernel32.lib user32.lib gdi32.lib advapi32.lib ole32.lib dxgi.lib \
  "/out:$OUT/amdgpu_wddm_d3d12$SFX.dll"
echo "$OUT/amdgpu_wddm_d3d12$SFX.dll"
