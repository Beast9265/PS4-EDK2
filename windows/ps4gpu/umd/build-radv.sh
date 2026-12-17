#!/bin/sh
# Cross-build the RADV Vulkan ICD (Mesa fork with the WDDM2 winsys) for Windows x64 on Linux,
# with clang-cl + lld-link, an xwin "splat" (MSVC CRT + Windows SDK) and the WDK NuGet package.
#
#   MESA   Mesa source: github.com/D-Ogi/mesa-amdgpu-wddm, branch amdgpu-wddm/radv-wddm2, commit 3def864
#          (default ~/dev/mesa-wddm/mesa). Never modified: our changes live in patches/ next to this
#          script and are applied to a build copy ($OUT/src).
#   VENV   Python venv with meson, mako, MarkupSafe, PyYAML, packaging (default ~/dev/mesa-wddm/venv)
#   XWIN   output of `xwin --accept-license splat --output ~/dev/xwin` (default ~/dev/xwin).
#          Accepting Microsoft's licence for the CRT/SDK is the user's own act: this script never
#          downloads it and stops if the directory is not there.
#   WDK    unpacked WDK NuGet package (default ~/dev/wdk): d3dkmddi.h and friends (km-shared headers)
#   SUBP   where Mesa's configure-time subprojects (zlib 1.3.1, DirectX-Headers v1.619.1) are
#          downloaded once, each into its own directory (default ~/dev/mesa-wddm/subprojects)
#   OUT    build root (default ~/dev/mesa-wddm/build)
#
# Meson options are upstream's "radv" set (amdgpu-wddm docs/build.md): RADV only, ACO, no LLVM.
# Usage: build-radv.sh            incremental (configure once, then ninja)
#        build-radv.sh clean      delete $OUT and rebuild from scratch
set -eu
HERE=$(cd "$(dirname "$0")" && pwd)
MESA=${MESA:-$HOME/dev/mesa-wddm/mesa}
VENV=${VENV:-$HOME/dev/mesa-wddm/venv}
XWIN=${XWIN:-$HOME/dev/xwin}
WDK=${WDK:-$HOME/dev/wdk}
SUBP=${SUBP:-$HOME/dev/mesa-wddm/subprojects}
OUT=${OUT:-$HOME/dev/mesa-wddm/build}
MESA_COMMIT=3def864
if [ "${HOSTED:-0}" = 1 ]; then
    MESA_COMMIT=757ef976b1447208be4638c9ea485e5bdd1648f5
fi
# ARCH=x86: the ICD of 32-bit processes (vulkan_radeon32.dll + radeon_icd32.json, VulkanDriverNameWow), built from
# the same source copy into $OUT/build32; XWIN32 = an xwin splat of --arch x86 (default ~/dev/xwin-x86).
ARCH=${ARCH:-x64}
if [ "$ARCH" = x86 ]; then
    XWIN=${XWIN32:-$HOME/dev/xwin-x86}; TRIPLE=i686-pc-windows-msvc; LA=x86; FAMILY=x86; CPU=i686; SFX=32; JSON=radeon_icd.i686.json
else
    TRIPLE=x86_64-pc-windows-msvc; LA=x86_64; FAMILY=x86_64; CPU=x86_64; SFX=; JSON=radeon_icd.x86_64.json
fi
B=build$SFX
V=10.0.26100.0
die() { echo "build-radv.sh: $*" >&2; exit 1; }

[ "${1:-}" = clean ] && rm -rf "$OUT"
[ -f "$MESA/src/amd/vulkan/radv_device.c" ] || die "no Mesa source at $MESA"
[ -x "$VENV/bin/meson" ] || die "no meson in $VENV"
for t in clang-cl lld-link llvm-lib llvm-rc; do command -v $t >/dev/null || die "$t not on PATH"; done
[ -f "$XWIN/crt/include/vcruntime.h" ] && [ -f "$XWIN/crt/lib/$LA/msvcrt.lib" ] ||
    die "no MSVC CRT at $XWIN: run 'xwin --accept-license splat --output $XWIN' yourself (it asks you to accept Microsoft's licence)"
[ -f "$XWIN/sdk/include/shared/d3dkmthk.h" ] && [ -f "$XWIN/sdk/lib/um/$LA/kernel32.lib" ] || die "no Windows SDK in $XWIN/sdk"
WDKI=$WDK/microsoft.windows.wdk.x64/c/Include/$V
[ -d "$WDKI/um" ] || die "no WDK $V under $WDK"
PATH="$VENV/bin:$PATH"; export PATH

# 1. Subprojects, downloaded once, outside the build tree.
fetch_wrap() { # name directory
    [ -d "$SUBP/$1/subprojects/$2" ] && return
    mkdir -p "$SUBP/$1/subprojects"
    cp "$MESA/subprojects/$1.wrap" "$SUBP/$1/subprojects/"
    echo "project('fetch-$1')" > "$SUBP/$1/meson.build"
    [ -d "$MESA/subprojects/packagefiles/$1" ] && cp -r "$MESA/subprojects/packagefiles" "$SUBP/$1/subprojects/"
    (cd "$SUBP/$1" && meson subprojects download "$1")
}
fetch_wrap zlib zlib-1.3.1
fetch_wrap DirectX-Headers DirectX-Headers-1.0

# 2. Cross file. Order: CRT, SDK (ucrt/um/shared/winrt), then WDK um/shared (d3dkmddi.h etc.).
mkdir -p "$OUT"
INC="$XWIN/crt/include $XWIN/sdk/include/ucrt $XWIN/sdk/include/um $XWIN/sdk/include/shared $XWIN/sdk/include/winrt $WDKI/um $WDKI/shared"
LIB="$XWIN/crt/lib/$LA $XWIN/sdk/lib/ucrt/$LA $XWIN/sdk/lib/um/$LA"
cargs() { printf "'--target=$TRIPLE', '-fms-compatibility-version=19.40', '/FI%s', " "${INTRIN:-$HERE/compat/clangcl-msvc-intrin.h}"; for d in $INC; do printf "'/imsvc', '%s', " "$d"; done; }
largs() { for d in $LIB; do printf "'/libpath:%s', " "$d"; done; }
cat > "$OUT/cross$SFX.ini" <<INI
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

# 3. Build copy of the fork with our patches.
SRC=$OUT/src
# A copy made from other patches (or another base) is rebuilt from scratch, with its build directories.
STAMP=$(cat "$HERE"/patches/*.patch "$HERE"/patches-hosted/*.patch 2>/dev/null | { echo "$MESA_COMMIT ${HOSTED:-0}"; cat; } | sha256sum | cut -c1-16)
if [ -d "$SRC" ] && [ "$(cat "$SRC/.ps4-stamp" 2>/dev/null)" != "$STAMP" ]; then
    echo "patches changed: rebuilding $OUT"
    rm -rf "$SRC" "$OUT/build" "$OUT/build32"
fi
if [ ! -d "$SRC" ]; then
    git clone -q --no-local --no-checkout "$MESA" "$SRC"
    git -C "$SRC" checkout -q "$MESA_COMMIT"
    for p in "$HERE"/patches/*.patch; do
        [ -f "$p" ] || continue
        if [ "${HOSTED:-0}" = 1 ]; then
            # v5 already passes the host binding and has a different queue wait.
            # Omit only the older device fix and the optional fence timing log.
            awk '/^diff --git / {skip=0} /^@@ / {skip=($2=="-1043,8" && $3=="+1076,15")} !skip' "$p" > "$OUT/hosted.patch"
            git -C "$SRC" apply --index --exclude=src/amd/vulkan/radv_device.c "$OUT/hosted.patch"
        else
            git -C "$SRC" apply --index "$p" || die "patch $(basename "$p") does not apply"
        fi
        echo "applied $(basename "$p")"
    done
    if [ "${HOSTED:-0}" = 1 ]; then
        # what the 3def864 patches leave unresolved on the hosted base (patches-hosted/*.patch)
        for p in "$HERE"/patches-hosted/*.patch; do
            git -C "$SRC" apply --index "$p" || die "patch $(basename "$p") does not apply"
            echo "applied $(basename "$p")"
        done
    fi
    ln -s "$SUBP/zlib/subprojects/zlib-1.3.1" "$SRC/subprojects/zlib-1.3.1"
    ln -s "$SUBP/DirectX-Headers/subprojects/DirectX-Headers-1.0" "$SRC/subprojects/DirectX-Headers-1.0"
    echo "$STAMP" > "$SRC/.ps4-stamp"
fi

# 4. Configure + build.
[ -f "$OUT/$B/build.ninja" ] || meson setup "$OUT/$B" "$SRC" --cross-file "$OUT/cross$SFX.ini" \
    --wrap-mode=nodownload \
    -Dbuildtype=debugoptimized -Db_ndebug=true -Dforce_fallback_for=zlib -Dllvm=disabled -Damd-use-llvm=false \
    -Dvulkan-drivers=amd -Dgallium-drivers= -Db_vscrt=mt -Ddefault_library=static -Dplatforms=windows \
    -Dvideo-codecs= -Degl=disabled -Dglx=disabled -Dzstd=disabled -Dshared-glapi=disabled -Dopengl=false \
    -Dgles1=disabled -Dgles2=disabled -Dbuild-tests=false
# llvm-rc preprocesses .rc files through clang-cl /EP without the cross-file args: give it INCLUDE.
INCLUDE=$(echo $INC | tr ' ' ';'); export INCLUDE
ninja -C "$OUT/$B" src/amd/vulkan/vulkan_radeon.dll src/amd/vulkan/$JSON

# 5. Package: the DLL, its PDB and an ICD manifest whose library_path is next to it (Mesa's
#    generated radeon_icd.x86_64.json points at ..\..\..\bin for an install tree).
PKG=$OUT/package$SFX
mkdir -p "$PKG"
cp "$OUT/$B/src/amd/vulkan/vulkan_radeon.dll" "$PKG/vulkan_radeon$SFX.dll"
cp "$OUT/$B/src/amd/vulkan/vulkan_radeon.pdb" "$PKG/vulkan_radeon$SFX.pdb"
MANIFEST=radeon_icd.x86_64.json; [ "$ARCH" = x86 ] && MANIFEST=radeon_icd32.json
python3 -I - "$OUT/$B/src/amd/vulkan/$JSON" "$PKG/$MANIFEST" ".\\vulkan_radeon$SFX.dll" <<'PY'
import json, sys
m = json.load(open(sys.argv[1]))
m["ICD"]["library_path"] = sys.argv[3]
json.dump(m, open(sys.argv[2], "w"), indent=4)
PY
for e in vk_icdGetInstanceProcAddr vk_icdNegotiateLoaderICDInterfaceVersion vk_icdGetPhysicalDeviceProcAddr; do
    llvm-readobj --coff-exports "$PKG/vulkan_radeon$SFX.dll" | grep -q "Name: $e\$" || die "DLL does not export $e"
done
ls -l "$PKG"
