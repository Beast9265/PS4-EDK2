#!/bin/sh
# Build ps4gpu.sys: the amdgpu-wddm kernel driver with the PS4 "Liverpool" port
# (branch ps4 = base commit + patches/ps4-liverpool.patch), compiled with
# clang-cl and linked with lld-link against the WDK NuGet packages.
#
#   ./build.sh            build out/ps4gpu.sys and the package in out/package/
#   ./build.sh --kernel-only   compile and check ps4gpu.sys without packaging
#   ./build.sh --apply    create branch ps4 in the upstream checkout from the
#                         base commit and patches/ps4-liverpool.patch
#   ./build.sh --patch    regenerate patches/ps4-liverpool.patch from the branch
#
#   AMDGPU_WDDM  upstream checkout (default ~/dev/ref/amdgpu-wddm)
#   WDK          unpacked NuGet packages (default ~/dev/wdk)
#
# Upstream sources are never copied into this repository: only the patch is.
set -eu
HERE=$(cd "$(dirname "$0")" && pwd)
AMDGPU_WDDM=${AMDGPU_WDDM:-$HOME/dev/ref/amdgpu-wddm}
WDK=${WDK:-$HOME/dev/wdk}
BASE=d58af2be
BRANCH=ps4
PATCH=$HERE/patches/ps4-liverpool.patch
V=10.0.26100.0
KI=$WDK/microsoft.windows.wdk.x64/c/Include/$V
SI=$WDK/microsoft.windows.sdk.cpp/c/Include/$V
LIB=$WDK/microsoft.windows.wdk.x64/c/Lib/$V/km/x64
OUT=$HERE/out
OBJ=$OUT/obj
PKG=$OUT/package

die() { echo "build.sh: $*" >&2; exit 1; }
up() { git -C "$AMDGPU_WDDM" "$@"; }

[ -d "$AMDGPU_WDDM/.git" ] || die "no upstream checkout at $AMDGPU_WDDM (set AMDGPU_WDDM)"
up cat-file -e "$BASE^{commit}" 2>/dev/null || die "$AMDGPU_WDDM does not contain the base commit $BASE"

case "${1:-}" in
--apply)
    up rev-parse -q --verify "refs/heads/$BRANCH" >/dev/null && die "branch $BRANCH exists already"
    [ -z "$(up status --porcelain)" ] || die "the upstream checkout has uncommitted changes"
    up checkout -q -b "$BRANCH" "$BASE"
    up apply --index "$PATCH"
    up -c user.name=ps4-uefi -c user.email=ps4-uefi@localhost commit -q -m "ps4: Liverpool (PCI 1002:9923) stage 0"
    echo "branch $BRANCH created at $(up rev-parse --short HEAD)"
    exit 0 ;;
--patch)
    up rev-parse -q --verify "refs/heads/$BRANCH" >/dev/null || die "no branch $BRANCH in $AMDGPU_WDDM"
    up diff --binary "$BASE..$BRANCH" > "$PATCH"
    echo "$PATCH: $(up diff --shortstat "$BASE..$BRANCH")"
    exit 0 ;;
""|--kernel-only) ;;
*) die "unknown option $1" ;;
esac

# The checkout must be the branch, the branch must sit on the base, and what is compiled
# must be what the patch in this repository describes.
[ "$(up rev-parse --abbrev-ref HEAD)" = "$BRANCH" ] ||
    die "$AMDGPU_WDDM is on '$(up rev-parse --abbrev-ref HEAD)', not on '$BRANCH' (./build.sh --apply creates it)"
up merge-base --is-ancestor "$BASE" HEAD || die "branch $BRANCH is not based on $BASE"
[ -z "$(up status --porcelain --untracked-files=no)" ] || die "the upstream checkout has uncommitted changes"
# Compare trees so differences in Git diff formatting across hosts do not invalidate the patch.
index_dir=$(mktemp -d)
trap 'rm -rf "$index_dir"' EXIT
expected=$(
    export GIT_INDEX_FILE="$index_dir/index"
    up read-tree "$BASE" && up apply --cached "$PATCH" && up write-tree
) || die "cannot reconstruct the patched tree"
[ "$expected" = "$(up rev-parse 'HEAD^{tree}')" ] ||
    die "branch $BRANCH differs from $PATCH (./build.sh --patch regenerates the patch)"
[ -f "$KI/km/dispmprt.h" ] || die "no WDK $V under $WDK (set WDK)"
rm -rf "$OBJ"
if [ "${1:-}" != --kernel-only ]; then rm -rf "$PKG"; fi
mkdir -p "$OBJ" "$PKG"
cd "$AMDGPU_WDDM"

# The four source groups of upstream driver/kmd/build.ps1, with its flags where clang-cl has
# them.  /DPS4_LIVERPOOL=1 makes this a Liverpool image (driver/kmd/liverpool.h); prefix.h is
# force-included for the one construct clang rejects (see there).
FLAGS="/nologo /c /kernel /GS- /W3 /O2 /Zi /Zp8 /GF /Gy -fms-compatibility -Wno-everything
  /D_AMD64_ /DAMD64 /D_WIN64 /DWINNT=1 /DNTDDI_VERSION=0x0A00000C /D_WIN32_WINNT=0x0A00 /DNDEBUG
  /DPS4_LIVERPOOL=1 /FI$HERE/prefix.h
  /I$KI/km /I$KI/km/crt /I$KI/shared /I$SI/shared /I$SI/um
  /Idriver/shim/include /Idriver/common/board /Idriver/amdgpu-import
  /Ithird_party/linux-amdgpu /Ithird_party/libdrm /Idriver/contract/uapi-shim /Idriver/contract/third_party /DBC250_SHIM_KERNEL"

SHIM="shim bc250_gmc bc250_gart bc250_pte bc250_psp bc250_uma bc250_ddc bc250_dual_mode
  bc250_hdmi_audio bc250_atom_image bc250_atom_preflight bc250_atom bc250_atom_firmware
  bc250_hdmi_link bc250_hpd bc250_dp_train bc250_dp_phy bc250_sink bc250_optc bc250_link_atom
  bc250_dp_stream bc250_scaler_buffer bc250_scaler_geometry bc250_scaler_filter bc250_scaler_plan
  bc250_link_regs bc250_dml201 bc250_dcn201_pipe"
SHIMGFX="bc250_ring bc250_gfx bc250_wave bc250_sdma bc250_sdma_copy bc250_sdma_paging
  bc250_sdma_virtual_ptes bc250_nbio bc250_irq bc250_ih bc250_dispatch bc250_clock bc250_smu
  bc250_cu_mode bc250_dpm bc250_hwmon bc250_fan bc250_cpu bc250_smu_metrics bc250_oc"
IMPORT="gfxhub_v2_0 mmhub_v2_0 cyan_skillfish_reg_init psp_v11_0_8"

LIST=$OBJ/sources.txt
: > "$LIST"
for f in driver/kmd/*.c driver/common/board/board_identity.c; do echo "A $f" >> "$LIST"; done
for n in $SHIM; do echo "A driver/shim/$n.c" >> "$LIST"; done
for n in $SHIMGFX; do echo "G driver/shim/$n.c" >> "$LIST"; done
for n in $IMPORT; do echo "I driver/amdgpu-import/$n.c" >> "$LIST"; done
for f in $(cut -d' ' -f2 "$LIST"); do [ -f "$f" ] || die "upstream source $f is missing"; done
[ "$(cut -d' ' -f2 "$LIST" | xargs -n1 basename | sort | uniq -d | wc -l)" = 0 ] || die "two sources share a name"

echo "compile: $(wc -l < "$LIST") files from $AMDGPU_WDDM ($(up rev-parse --short HEAD))"
export FLAGS OBJ
xargs -P "$(nproc)" -L 1 sh -c '
    case $1 in G) extra="/Idriver/shim /TC" ;; I) extra="/TC" ;; *) extra="" ;; esac
    exec clang-cl $FLAGS $extra "$2" "/Fo$OBJ/$(basename "$2" .c).obj"' sh < "$LIST" ||
    die "compilation failed"
clang-cl /nologo /c /O2 /GS- /kernel -fno-builtin "$HERE/crt.c" "/Fo$OBJ/ps4gpu_crt.obj"

echo link
# The flags that Windows needs from an lld-link driver image on this target are those of
# ../ps4gbe/build.sh: our own mem* (crt.c) in place of ntoskrnl.lib's, read-only data merged
# into .text, explicit section attributes, /tsaware:no.
# shellcheck disable=SC2046
lld-link /nologo /driver /subsystem:native,10.00 /entry:DriverEntry /machine:x64 \
    /nodefaultlib /release /opt:ref /merge:.rdata=.text /tsaware:no \
    /section:.text,ERP /section:.data,RWP /section:.pdata,RP \
    /debug "/pdb:$OUT/ps4gpu.pdb" "/map:$OUT/ps4gpu.map" \
    $(ls "$OBJ"/*.obj | LC_ALL=C sort) \
    "$LIB/aux_klib.lib" "$LIB/displib.lib" "$LIB/ntoskrnl.lib" "$LIB/hal.lib" \
    "$LIB/bufferoverflowfastfailk.lib" "$LIB/libcntpr.lib" "$LIB/ntstrsafe.lib" "$LIB/cng.lib" \
    "/out:$OUT/ps4gpu.sys"

python3 "$HERE/checkpe.py" "$OUT/ps4gpu.sys"

if [ "${1:-}" = --kernel-only ]; then exit 0; fi

# The user-mode driver name the full table needs (umdstub.c): no header, no import, no CRT.
clang-cl /nologo /c /O2 /GS- /Zl "$HERE/umdstub.c" "/Fo$OBJ/ps4gpu_umdstub.obj"
lld-link /nologo /dll /machine:x64 /nodefaultlib /entry:DllEntry /subsystem:windows \
    "/out:$OUT/ps4gpuumd.dll" "$OBJ/ps4gpu_umdstub.obj"

# The package: everything that goes onto the PS4, in one folder.
DEFAULTS=driver/state/defaults.generated.inf
grep -q '^\[AmdgpuStateDefaults\]' "$DEFAULTS" || die "$DEFAULTS has no [AmdgpuStateDefaults] section"
awk -v defaults="$DEFAULTS" '
    $0 == "@STATE_DEFAULTS@" { while ((getline line < defaults) > 0) { sub(/\r$/, "", line); print line } n++; next }
    { print }
    END { if (n != 1) exit 1 }' "$HERE/ps4gpu.inf" | sed 's/$/\r/' > "$PKG/ps4gpu.inf" ||
    die "ps4gpu.inf has no @STATE_DEFAULTS@ line"
sed 's/$/\r/' "$HERE/ps4hda.inf" > "$PKG/ps4hda.inf"
cp "$OUT/ps4gpu.sys" "$PKG/"
cp "$OUT/ps4gpuumd.dll" "$PKG/"
# RADV (umd/build-radv.sh): the Vulkan driver the INF registers.
RADV=${RADV:-$HOME/dev/mesa-wddm/build/package}
[ -f "$RADV/vulkan_radeon.dll" ] && [ -f "$RADV/radeon_icd.x86_64.json" ] ||
    die "RADV package missing in $RADV (run umd/build-radv.sh, or set RADV)"
cp "$RADV/vulkan_radeon.dll" "$RADV/radeon_icd.x86_64.json" "$PKG/"
# The D3D10/11 UMD set (umd/build-router.sh, umd/build-desktop.sh cpu, umd/build-radeonsi.sh; no Zink).
DESK=${DESK:-$HOME/dev/mesa-wddm/desk}
RSI=${RSI:-$HOME/dev/mesa-wddm/radeonsi}
for f in "$DESK/router/bc250d3d_router.dll" \
         "$DESK/build/cpu/package/bc250d3d.dll" \
         "$RSI/package/bc250d3d_radeonsi.dll"; do
    [ -f "$f" ] || die "D3D UMD missing: $f (run umd/build-router.sh, umd/build-desktop.sh cpu, umd/build-radeonsi.sh)"
    cp "$f" "$PKG/"
done
# The applications' D3D11.1 UMD (umd/shell/build.sh): the shell, the DXVK engine (D-Ogi/dxvk amdgpu-wddm/ddi-engine,
# meson -Denable_ddi_engine=true), the hosted RADV of contract v5 (umd/build-radv.sh with OUT=build5) under the
# shell's ICD name, and the config that pins both by SHA-256 (umd/shell/mkconfig.py).
SHELLD=${SHELLD:-$HERE/umd/shell/out}
ENGINE=${ENGINE:-$HOME/dev/ref/dxvk-engine/build/src/ddi/amdgpu_wddm_dxvk.dll}
RADV5=${RADV5:-$HOME/dev/mesa-wddm/build5/package/vulkan_radeon.dll}
for f in "$SHELLD/amdgpu_wddm_d3d11.dll" "$ENGINE" "$RADV5"; do
    [ -f "$f" ] || die "D3D11.1 UMD part missing: $f"
done
cp "$SHELLD/amdgpu_wddm_d3d11.dll" "$ENGINE" "$PKG/"
cp "$RADV5" "$PKG/amdgpu_wddm_radv_d3d11.dll"
python3 "$HERE/umd/shell/mkconfig.py" "$PKG/amdgpu_wddm_d3d11.config" "$PKG/amdgpu_wddm_dxvk.dll" \
    "$PKG/amdgpu_wddm_radv_d3d11.dll" b000 >/dev/null
# The same for 32-bit processes (umd/shell/build.sh, the engine's build32 and build-radv.sh with ARCH=x86 OUT=build5).
ENGINE32=${ENGINE32:-$HOME/dev/ref/dxvk-engine/build32/src/ddi/amdgpu_wddm_dxvk.dll}
RADV532=${RADV532:-$HOME/dev/mesa-wddm/build5/package32/vulkan_radeon32.dll}
for f in "${SHELLD}32/amdgpu_wddm_d3d1132.dll" "$ENGINE32" "$RADV532"; do
    [ -f "$f" ] || die "32-bit D3D11.1 UMD part missing: $f"
done
cp "${SHELLD}32/amdgpu_wddm_d3d1132.dll" "$PKG/"
cp "$ENGINE32" "$PKG/amdgpu_wddm_dxvk32.dll"
cp "$RADV532" "$PKG/amdgpu_wddm_radv_d3d1132.dll"
python3 "$HERE/umd/shell/mkconfig.py" "$PKG/amdgpu_wddm_d3d1132.config" "$PKG/amdgpu_wddm_dxvk32.dll" \
    "$PKG/amdgpu_wddm_radv_d3d1132.dll" b000 >/dev/null
# The same for 32-bit processes (ARCH=x86 of umd/build-router.sh, build-radeonsi.sh, build-radv.sh).
for f in "$DESK/router32/bc250d3d_router32.dll" "${RSI}32/package/bc250d3d_radeonsi32.dll" \
         "${RADV}32/vulkan_radeon32.dll" "${RADV}32/radeon_icd32.json"; do
    [ -f "$f" ] || die "32-bit UMD missing: $f (run the umd/ build scripts with ARCH=x86)"
    cp "$f" "$PKG/"
done
# D3D12 (umd/d3d12/build.sh): the native D3D12 UMD, the vkd3d-proton engine (D-Ogi/vkd3d-proton
# amdgpu-wddm/linear-mips-v15, meson -Denable_ddi_engine=true) and the hosted RADV of contract v5 under its ICD name.
D3D12D=${D3D12D:-$HERE/umd/d3d12/out}
VKD3D=${VKD3D_DLL:-$HOME/dev/ref/vkd3d-engine/build/libs/ddi/amdgpu_wddm_vkd3d.dll}
for f in "$D3D12D/amdgpu_wddm_d3d12.dll" "$VKD3D"; do
    [ -f "$f" ] || die "D3D12 UMD part missing: $f"
    cp "$f" "$PKG/"
done
cp "$RADV5" "$PKG/amdgpu_wddm_radv_d3d12.dll"
# OpenGL (umd/build-gl.sh, both architectures).
GL=${GL:-$HOME/dev/mesa-wddm/gl}
for f in "$GL/package/ps4gpu_gl.dll" "${GL}32/package/ps4gpu_gl32.dll"; do
    [ -f "$f" ] || die "OpenGL driver missing: $f (run umd/build-gl.sh, and with ARCH=x86)"
    cp "$f" "$PKG/"
done
cp "$HERE/install.ps1" "$HERE/install.cmd" "$HERE/uninstall.ps1" "$HERE/uninstall.cmd" "$PKG/"
cp "$HERE/set-stage.ps1" "$HERE/set-stage.cmd" "$PKG/"
{
    echo "ps4gpu.sys is built from amdgpu-wddm (https://github.com/D-Ogi/amdgpu-wddm), commit"
    echo "$(up rev-parse "$BASE"), with the changes of ps4-liverpool.patch."
    echo
    grep '^Required Notice:' NOTICE
    echo
    echo "License terms: https://polyformproject.org/licenses/noncommercial/1.0.0"
    echo "Third-party code in that project keeps its own licenses (its THIRD-PARTY.md)."
    echo
} | sed 's/$/\r/' > "$PKG/NOTICE.txt"
cp "$PATCH" "$PKG/"
ls -l "$OUT/ps4gpu.sys"
echo "package: $PKG"
