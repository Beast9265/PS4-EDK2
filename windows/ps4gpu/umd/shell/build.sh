#!/bin/sh
# Cross-builds upstream amdgpu-wddm's D3D11.1 UMD shell (driver/umd/dxvk, amdgpu_wddm_d3d11.dll) for the PS4:
# clang-cl + lld-link against xwin and the WDK NuGet headers, the recipe of tools/build/build-umd-dxvk.ps1 with
# Jaguar flags (-march=btver2: no AVX2 on the PS4's CPU).
set -e
cd "$(dirname "$0")"
ARCH=${ARCH:-x64}
if [ "$ARCH" = x86 ]; then
  X=${XWIN32:-$HOME/dev/xwin-x86}; TRIPLE=i686-pc-windows-msvc; LA=x86; MACH=x86; SFX=32
else
  X=${XWIN:-$HOME/dev/xwin}; TRIPLE=x86_64-pc-windows-msvc; LA=x86_64; MACH=x64; SFX=
fi
W=${WDK:-$HOME/dev/wdk}/microsoft.windows.wdk.x64/c/Include/10.0.26100.0
# The shell is built from its own worktree (branch ps4-shell, upstream 2791b5991 + patches/): the kernel driver's
# checkout (~/dev/ref/amdgpu-wddm, branch ps4) has a newer driver/umd/dxvk that these sources do not link against.
R=${UPSTREAM:-$HOME/dev/ref/amdgpu-wddm-shell}
D=${DXVK:-$HOME/dev/ref/dxvk-engine/src}
OUT=${OUT:-$PWD/out$SFX}
mkdir -p "$OUT/obj"
FLAGS="/nologo /std:c++20 /EHsc /O2 /MT /DNDEBUG /DNOMINMAX /DWIN32_LEAN_AND_MEAN /DVK_USE_PLATFORM_WIN32_KHR --target=$TRIPLE
  -fms-compatibility-version=19.40 /clang:-march=btver2 /FI$R/tools/build/clang-windows.h -Wno-everything
  /imsvc$X/crt/include /imsvc$X/sdk/include/ucrt /imsvc$X/sdk/include/um /imsvc$X/sdk/include/shared /imsvc$X/sdk/include/winrt
  /imsvc$W/um /imsvc$W/shared /I$D/src /I$D/include/vulkan/include /I$D/include/spirv/include /I$D/subprojects/dxbc-spirv
  /I$R/driver/contract/third_party /I$R/driver/contract/uapi-shim"
SRCS="driver/umd/dxvk/engine-session.cpp driver/umd/dxvk/engine-modules.cpp driver/umd/dxvk/ddi-adapter.cpp driver/umd/dxvk/hosted-instance.cpp driver/umd/dxvk/runtime-bridge.cpp driver/umd/dxvk/device-owner.cpp driver/umd/dxvk/runtime-surface.cpp driver/umd/dxvk/runtime-surface-allocation.cpp driver/umd/dxvk/runtime-texture.cpp driver/umd/dxvk/runtime-image-memory.cpp driver/umd/dxvk/ddi-draw.cpp driver/umd/dxvk/ddi-raster.cpp driver/umd/dxvk/ddi-shader.cpp driver/umd/dxvk/ddi-sampler.cpp driver/umd/dxvk/ddi-fixed-state.cpp driver/umd/dxvk/ddi-blend.cpp driver/umd/dxvk/ddi-resource.cpp driver/umd/dxvk/ddi-buffer-binding.cpp driver/umd/dxvk/ddi-transfer.cpp driver/umd/dxvk/ddi-map.cpp driver/umd/dxvk/ddi-rtv.cpp driver/umd/dxvk/ddi-dsv.cpp driver/umd/dxvk/ddi-uav.cpp driver/umd/dxvk/ddi-output.cpp driver/umd/dxvk/ddi-srv.cpp driver/umd/dxvk/ddi-flush.cpp driver/umd/dxvk/ddi-table.cpp driver/umd/dxvk/ddi-wddm2.cpp driver/umd/dxvk/ddi-wddm22.cpp driver/umd/dxvk/ddi-present.cpp driver/umd/dxvk/ddi-dxgi-resources.cpp driver/umd/dxvk/ddi-blt.cpp driver/umd/dxvk/ddi-clear-view.cpp driver/umd/dxvk/ddi-video.cpp PS4:src/ddi-uvd.cpp driver/umd/dxvk/ddi-device-create.cpp driver/umd/dxvk/ddi-query.cpp driver/umd/dxvk/ddi-lifecycle.cpp driver/umd/dxvk/ddi-format.cpp driver/umd/dxvk/ddi-resource-status.cpp driver/umd/dxvk/ddi-input-layout.cpp driver/umd/dxvk/input-layout.cpp driver/umd/dxvk/engine-input-layout.cpp driver/umd/dxvk/umd-entry.cpp PS4:src/d3d9/device9.cpp PS4:src/d3d9/ddi9-adapter.cpp PS4:src/d3d9/ddi9-caps.cpp PS4:src/d3d9/ddi9-device.cpp "
objs=""
for s in $SRCS; do
  case "$s" in PS4:*) src="$PWD/${s#PS4:}";; *) src="$R/$s";; esac
  o="$OUT/obj/$(basename "$s" | sed 's/\.[a-z]*$//').obj"
  objs="$objs $o"
  if [ ! -f "$o" ] || [ "$src" -nt "$o" ] || [ -n "$FORCE" ]; then
    case "$s" in *.c) lang=/Tp;; *) lang=/Tp;; esac
    clang-cl $FLAGS /I$PWD/src /I$R/driver/umd/dxvk /c $lang"$src" "/Fo$o" &
  fi
done
wait
lld-link /nologo /dll /machine:$MACH "/libpath:$X/crt/lib/$LA" "/libpath:$X/sdk/lib/ucrt/$LA" "/libpath:$X/sdk/lib/um/$LA" \
  /def:$PWD/src/amdgpu_wddm_d3d11.def $objs kernel32.lib user32.lib gdi32.lib advapi32.lib ole32.lib dxgi.lib \
  "/out:$OUT/amdgpu_wddm_d3d11$SFX.dll"
echo "$OUT/amdgpu_wddm_d3d11$SFX.dll"
