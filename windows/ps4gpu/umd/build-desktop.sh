#!/bin/sh
# Cross-builds upstream's desktop D3D UMD set for Windows x64 on Linux (clang-cl + lld-link + xwin + WDK), from the
# Mesa fork commits that upstream's package ships (amdgpu-wddm tools/release/release-sources.json), with our
# Liverpool patches (patches-desktop/<part>/*.patch) applied to a build copy:
#
#   radv   amdgpu_wddm_radv.dll   the hosted RADV that the Zink UMD loads into dwm.exe     fork e155ebe5, config "radv"
#   zink   bc250d3d_zink.dll      the Gallium d3d10umd frontend on Zink (DWM's GPU UMD)    fork 64c082d3, "zink-umd"
#   cpu    bc250d3d.dll           the CPU fallback UMD (d3d10umd on softpipe)              fork 4d1e35a1, "llvmpipe-umd"
#                                 minus LLVM: llvmpipe needs a static LLVM for Windows, softpipe does not
#
#   MESA_GIT  a clone of github.com/D-Ogi/mesa-amdgpu-wddm that has the three commits (default
#             ~/dev/mesa-wddm/desk/src; `git fetch --depth 60 origin <commit>` for each). Never modified.
#   VENV XWIN WDK SUBP  as build-radv.sh
#   LAB=1     upstream's lab flavour (-Damdgpu-wddm-lab-flavour=true: diagnostics from the registry/environment)
#   OUT       build root (default ~/dev/mesa-wddm/desk/build/<part>)
#
# Usage: build-desktop.sh radv|zink|cpu [clean]
set -eu
HERE=$(cd "$(dirname "$0")" && pwd)
PART=${1:?radv, zink or cpu}
MESA_GIT=${MESA_GIT:-$HOME/dev/mesa-wddm/desk/src}
VENV=${VENV:-$HOME/dev/mesa-wddm/venv}
XWIN=${XWIN:-$HOME/dev/xwin}
WDK=${WDK:-$HOME/dev/wdk}
SUBP=${SUBP:-$HOME/dev/mesa-wddm/subprojects}
OUT=${OUT:-$HOME/dev/mesa-wddm/desk/build/$PART}
V=10.0.26100.0
die() { echo "build-desktop.sh: $*" >&2; exit 1; }

COMMON="-Dbuildtype=debugoptimized -Db_ndebug=true -Dforce_fallback_for=zlib -Dllvm=disabled -Damd-use-llvm=false
 -Db_vscrt=mt -Ddefault_library=static -Dplatforms=windows -Dvideo-codecs= -Degl=disabled -Dglx=disabled
 -Dzstd=disabled -Dbuild-tests=false"
case $PART in
radv) COMMIT=e155ebe52baa2bea23d0398bbce39fdd88e688a3
      OPTS="-Dvulkan-drivers=amd -Dgallium-drivers= -Dopengl=false -Dgles1=disabled -Dgles2=disabled"
      TARGET=src/amd/vulkan/vulkan_radeon.dll; SHIP=amdgpu_wddm_radv.dll ;;
zink) COMMIT=64c082d37c48de149cd90a1e9e308ee3250ee26f
      OPTS="-Dvulkan-drivers= -Dgallium-drivers=zink -Dgallium-d3d10umd=true -Dgallium-d3d10-dll-name=bc250d3d_zink"
      TARGET=src/gallium/targets/d3d10umd/bc250d3d_zink.dll; SHIP=bc250d3d_zink.dll ;;
cpu)  COMMIT=4d1e35a14fe68541bf9a266cbafc41171efa3a49
      OPTS="-Dvulkan-drivers= -Dgallium-drivers=softpipe -Dgallium-d3d10umd=true -Dopengl=false -Dgallium-d3d10-dll-name=bc250d3d"
      TARGET=src/gallium/targets/d3d10umd/bc250d3d.dll; SHIP=bc250d3d.dll ;;
*) die "unknown part $PART" ;;
esac

[ "${2:-}" = clean ] && rm -rf "$OUT"
[ "${LAB:-0}" = 1 ] && OPTS="$OPTS -Damdgpu-wddm-lab-flavour=true"
git -C "$MESA_GIT" cat-file -e "$COMMIT^{commit}" 2>/dev/null || die "$MESA_GIT lacks $COMMIT: git fetch --depth 60 origin $COMMIT"
[ -x "$VENV/bin/meson" ] || die "no meson in $VENV"
WDKI=$WDK/microsoft.windows.wdk.x64/c/Include/$V
[ -d "$WDKI/um" ] || die "no WDK $V under $WDK"
[ -d "$SUBP/zlib/subprojects/zlib-1.3.1" ] || die "no zlib wrap in $SUBP (run build-radv.sh once)"
PATH="$VENV/bin:$PATH"; export PATH

mkdir -p "$OUT"
INC="$XWIN/crt/include $XWIN/sdk/include/ucrt $XWIN/sdk/include/um $XWIN/sdk/include/shared $XWIN/sdk/include/winrt $WDKI/um $WDKI/shared"
LIB="$XWIN/crt/lib/x86_64 $XWIN/sdk/lib/ucrt/x86_64 $XWIN/sdk/lib/um/x86_64"
# No /FI compat/clangcl-msvc-intrin.h: these commits map the _interlocked forms themselves (util/u_atomic.h).
cargs() { printf "'--target=x86_64-pc-windows-msvc', '-fms-compatibility-version=19.40', "; for d in $INC; do printf "'/imsvc', '%s', " "$d"; done; }
largs() { printf "'/ignore:4099', "; for d in $LIB; do printf "'/libpath:%s', " "$d"; done; }
cat > "$OUT/cross.ini" <<INI
[binaries]
c = 'clang-cl'
cpp = 'clang-cl'
ar = 'llvm-lib'
c_ld = 'lld-link'
cpp_ld = 'lld-link'
windres = 'llvm-rc'
strip = 'llvm-strip'
pkg-config = '/bin/false'
cmake = '/bin/false'

[built-in options]
c_args = [$(cargs)]
cpp_args = [$(cargs)]
c_link_args = [$(largs)]
cpp_link_args = [$(largs)]

[host_machine]
system = 'windows'
cpu_family = 'x86_64'
cpu = 'x86_64'
endian = 'little'
INI

SRC=$OUT/src
if [ ! -d "$SRC" ]; then
    git -C "$MESA_GIT" worktree prune
    git -C "$MESA_GIT" worktree add -q --detach "$SRC" "$COMMIT"
    for p in "$HERE"/patches-desktop/$PART/*.patch; do
        [ -f "$p" ] || continue
        git -C "$SRC" apply --index "$p" || die "patch $(basename "$p") does not apply"
        echo "applied $PART/$(basename "$p")"
    done
    ln -s "$SUBP/zlib/subprojects/zlib-1.3.1" "$SRC/subprojects/zlib-1.3.1"
    ln -s "$SUBP/DirectX-Headers/subprojects/DirectX-Headers-1.0" "$SRC/subprojects/DirectX-Headers-1.0"
fi

# shellcheck disable=SC2086
[ -f "$OUT/build/build.ninja" ] || meson setup "$OUT/build" "$SRC" --cross-file "$OUT/cross.ini" \
    --wrap-mode=nodownload $COMMON $OPTS
INCLUDE=$(echo $INC | tr ' ' ';'); export INCLUDE
ninja -C "$OUT/build" "$TARGET"

PKG=$OUT/package
mkdir -p "$PKG"
cp "$OUT/build/$TARGET" "$PKG/$SHIP"
cp "$OUT/build/${TARGET%.dll}.pdb" "$PKG/${SHIP%.dll}.pdb" 2>/dev/null || true
# No C runtime DLL: the router loads these into dwm.exe, and a clean Windows has none (upstream BD-389).
if llvm-readobj --coff-imports "$PKG/$SHIP" | grep -iE "Name: (vcruntime|msvcp|ucrtbase|api-ms-win-crt)"; then
    die "$SHIP imports a C runtime DLL"
fi
ls -l "$PKG"
