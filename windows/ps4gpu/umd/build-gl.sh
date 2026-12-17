#!/bin/sh
# Cross-builds the OpenGL driver ps4gpu_gl.dll (ARCH=x86: ps4gpu_gl32.dll) on Linux: Mesa's WGL frontend
# (the ICD opengl32.dll loads through OpenGLDriverName) on radeonsi with the WDDM winsys, no LLVM (ACO), no Zink.
# Frames reach the window through the D3D driver's window bridge (targets/wgl/wgl.c).
#
#   MESA   the mesa-wddm fork checked out on branch radeonsi-wddm (default ~/dev/mesa-wddm/mesa).
#          Built in place (the Liverpool patches 0001-0003 are already commits on that branch);
#          the script only adds two untracked subproject symlinks, excluded via .git/info/exclude.
#   VENV XWIN WDK SUBP  as build-radv.sh (run build-radv.sh once first: it fetches the subprojects)
#   OUT    build root (default ~/dev/mesa-wddm/radeonsi)
#   ARCH   x64 (default) or x86: the UMD of 32-bit processes, bc250d3d_radeonsi32.dll, in ~/dev/mesa-wddm/radeonsi32
#          (XWIN32 = an xwin splat of --arch x86, default ~/dev/xwin-x86)
#
# Usage: build-gl.sh          incremental
#        build-gl.sh clean    delete $OUT/build and reconfigure
set -eu
HERE=$(cd "$(dirname "$0")" && pwd)
MESA=${MESA:-$HOME/dev/mesa-wddm/mesa}
VENV=${VENV:-$HOME/dev/mesa-wddm/venv}
ARCH=${ARCH:-x64}
if [ "$ARCH" = x86 ]; then
    XWIN=${XWIN32:-$HOME/dev/xwin-x86}; TRIPLE=i686-pc-windows-msvc; LA=x86; FAMILY=x86; CPU=i686; SFX=32
else
    XWIN=${XWIN:-$HOME/dev/xwin}; TRIPLE=x86_64-pc-windows-msvc; LA=x86_64; FAMILY=x86_64; CPU=x86_64; SFX=
fi
WDK=${WDK:-$HOME/dev/wdk}
SUBP=${SUBP:-$HOME/dev/mesa-wddm/subprojects}
OUT=${OUT:-$HOME/dev/mesa-wddm/gl$SFX}
NAME=ps4gpu_gl$SFX
V=10.0.26100.0
die() { echo "build-gl.sh: $*" >&2; exit 1; }

[ "${1:-}" = clean ] && rm -rf "$OUT/build"
[ -d "$MESA/src/gallium/winsys/amdgpu/wddm" ] || die "$MESA is not on branch radeonsi-wddm"
[ -x "$VENV/bin/meson" ] || die "no meson in $VENV"
for t in clang-cl lld-link llvm-lib llvm-rc llvm-readobj; do command -v $t >/dev/null || die "$t not on PATH"; done
[ -f "$XWIN/crt/include/vcruntime.h" ] || die "no MSVC CRT at $XWIN (xwin splat is the user's own step)"
WDKI=$WDK/microsoft.windows.wdk.x64/c/Include/$V
[ -d "$WDKI/um" ] || die "no WDK $V under $WDK"
[ -d "$SUBP/zlib/subprojects/zlib-1.3.1" ] || die "no zlib wrap in $SUBP (run build-radv.sh once)"
PATH="$VENV/bin:$PATH"; export PATH

for s in zlib/zlib-1.3.1 DirectX-Headers/DirectX-Headers-1.0; do
    d=$(basename $s)
    [ -e "$MESA/subprojects/$d" ] || ln -s "$SUBP/${s%%/*}/subprojects/$d" "$MESA/subprojects/$d"
    grep -qx "/subprojects/$d" "$MESA/.git/info/exclude" 2>/dev/null || echo "/subprojects/$d" >> "$MESA/.git/info/exclude"
done

mkdir -p "$OUT"
INC="$XWIN/crt/include $XWIN/sdk/include/ucrt $XWIN/sdk/include/um $XWIN/sdk/include/shared $XWIN/sdk/include/winrt $WDKI/um $WDKI/shared"
LIB="$XWIN/crt/lib/$LA $XWIN/sdk/lib/ucrt/$LA $XWIN/sdk/lib/um/$LA"
cargs() { printf "'--target=$TRIPLE', '-fms-compatibility-version=19.40', '/FI%s', '/FI%s', " "$HERE/compat/clangcl-msvc-intrin.h" "$HERE/compat/flex-isatty.h"; for d in $INC; do printf "'/imsvc', '%s', " "$d"; done; }
largs() { printf "'/ignore:4099', "; for d in $LIB; do printf "'/libpath:%s', " "$d"; done; }
cat > "$OUT/cross.ini" <<INI
[binaries]
c = ['clang-cl', '--target=$TRIPLE']
cpp = ['clang-cl', '--target=$TRIPLE']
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
cpu_family = '$FAMILY'
cpu = '$CPU'
endian = 'little'
INI

[ -f "$OUT/build/build.ninja" ] || meson setup "$OUT/build" "$MESA" --cross-file "$OUT/cross.ini" \
    --wrap-mode=nodownload \
    -Dbuildtype=debugoptimized -Db_ndebug=true -Dforce_fallback_for=zlib -Dllvm=disabled -Damd-use-llvm=false \
    -Db_vscrt=mt -Ddefault_library=static -Dplatforms=windows -Dvideo-codecs= -Degl=disabled -Dglx=disabled \
    -Dzstd=disabled -Dbuild-tests=false -Dopengl=true -Dgles1=disabled -Dgles2=disabled \
    -Dvulkan-drivers= -Dgallium-drivers=radeonsi -Dgallium-radeonsi-wddm=true -Dgallium-va=disabled \
    -Dgallium-mediafoundation=disabled -Dgallium-d3d10umd=false -Dgallium-wgl-dll-name=$NAME
INCLUDE=$(echo $INC | tr ' ' ';'); export INCLUDE
ninja -C "$OUT/build" src/gallium/targets/wgl/$NAME.dll

PKG=$OUT/package
mkdir -p "$PKG"
cp "$OUT/build/src/gallium/targets/wgl/$NAME.dll" "$PKG/"
cp "$OUT/build/src/gallium/targets/wgl/$NAME.pdb" "$PKG/" 2>/dev/null || true
for e in DrvCreateContext DrvSetPixelFormat DrvSwapBuffers DrvValidateVersion; do
    llvm-readobj --coff-exports "$PKG/$NAME.dll" | grep -q "Name: $e\$" || die "DLL does not export $e"
done
if llvm-readobj --coff-imports "$PKG/$NAME.dll" | grep -iE "Name: (vcruntime|msvcp|ucrtbase|api-ms-win-crt)"; then
    die "$NAME.dll imports a C runtime DLL"
fi
ls -l "$PKG"
