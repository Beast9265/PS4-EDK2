#!/usr/bin/env bash
# Run only after accepting the Microsoft SDK and CRT terms.
set -euo pipefail
cd "$(dirname "$0")"
root="$HOME/.cache/ps4-gpu"
mkdir -p "$root"
exec 9>"$root/build.lock"
flock 9
export WDK="$HOME/dev/wdk"
export HOME="$root"
mkdir -p "$HOME/dev/ref" "$HOME/dev/mesa-wddm"
df -h "$root"
if ! test -x "$root/xwin"; then
  curl -fsSL --retry 3 https://github.com/Jake-Shadle/xwin/releases/download/0.10.0/xwin-0.10.0-x86_64-unknown-linux-musl.tar.gz -o "$root/xwin.tar.gz"
  (cd "$root"; echo 'd870eb4b2f390878af6da1ccd3cf321d22fcb72720984853b4be732ae597fc88  xwin.tar.gz' | sha256sum -c -
   tar -xzf xwin.tar.gz --strip-components=1 --wildcards '*/xwin')
fi
for arch in x86_64 x86; do
  dest="$HOME/dev/xwin"
  if [[ $arch == x86 ]]; then dest+=-x86; fi
  if ! test -f "$dest/.ready"; then
    "$root/xwin" --accept-license --arch "$arch" splat --output "$dest"
    touch "$dest/.ready"
  fi
done
pkgs="python3-venv ninja-build bison flex pkg-config llvm lld clang g++-mingw-w64-x86-64-posix g++-mingw-w64-i686-posix mingw-w64-tools glslang-tools"
dpkg -s $pkgs >/dev/null 2>&1 || (sudo apt-get update && sudo apt-get install -y $pkgs)
mesa="$HOME/dev/mesa-wddm"
python3 -m venv "$mesa/venv"
"$mesa/venv/bin/pip" install -q 'meson<2' mako MarkupSafe PyYAML packaging
# dxvk (ABI 1.5) and amdgpu-wddm (kernel d58af2be + ps4-shell 155cbde6) carry commits that are not on the
# D-Ogi originals, so they are fetched from the NarYuki mirrors; everything else still comes from D-Ogi.
checkout() {
  local dir="$HOME/dev/$1" repo=$2 sha=$3 org=D-Ogi
  case "$repo" in amdgpu-wddm|dxvk|mesa-amdgpu-wddm) org=NarYuki;; esac
  if ! test -d "$dir/.git"; then git init -q "$dir"; fi
  if ! git -C "$dir" cat-file -e "$sha^{commit}" 2>/dev/null; then
    git -C "$dir" fetch --depth=1 "https://github.com/$org/$repo.git" "$sha"
  fi
  # Check out the target unless it is already an ancestor of HEAD: the kernel repo keeps its patched ps4
  # branch (whose HEAD has the pinned base as an ancestor), while a changed pin on a warm cache (an old
  # checkout still at the previous sha) is forced to the new commit instead of failing the ancestor test.
  if ! git -C "$dir" rev-parse --verify HEAD >/dev/null 2>&1 || ! git -C "$dir" merge-base --is-ancestor "$sha" HEAD 2>/dev/null; then
    git -C "$dir" checkout -qf --detach "$sha"
  fi
}
checkout ref/amdgpu-wddm amdgpu-wddm d58af2be9cc84e4f09ebdc28d1f7a3573ba4ae9e
if ! git -C "$HOME/dev/ref/amdgpu-wddm" show-ref --quiet --verify refs/heads/ps4; then ./build.sh --apply; fi
./build.sh --kernel-only
for arch in x64 x86; do ARCH=$arch ./umd/build-router.sh; done
checkout mesa-wddm/mesa mesa-amdgpu-wddm 111d2238eb769932759cdaa30bd2829f10f076d5
checkout mesa-wddm/desk/src mesa-amdgpu-wddm 4d1e35a14fe68541bf9a266cbafc41171efa3a49
checkout ref/amdgpu-wddm-shell amdgpu-wddm 8e638741ace48d00d5ab3b15025b721a62e9a179
checkout ref/dxvk-engine/src dxvk 9a9a8872d6136193f49dcd06fce79323759aa022
checkout ref/vkd3d-engine/src vkd3d-proton 6e3e7afa004a374984b583746fe4d1f243ac5cde
for arch in x64 x86; do ARCH=$arch ./umd/build-radv.sh; done
./umd/build-desktop.sh cpu
checkout mesa-wddm/radv5 mesa-amdgpu-wddm 757ef976b1447208be4638c9ea485e5bdd1648f5
for arch in x64 x86; do
  HOSTED=1 ARCH=$arch MESA="$mesa/radv5" OUT="$mesa/build5" ./umd/build-radv.sh
done
export PATH="$mesa/venv/bin:$PATH"
for engine in dxvk vkd3d; do
  base="$HOME/dev/ref/$engine-engine"
  git -C "$base/src" submodule update --init --recursive --depth=1
  # our fixes for the MinGW build (umd/engine-patches/<engine>/*.patch), on a clean tree each run
  git -C "$base/src" restore --source=HEAD --staged --worktree -- .
  for p in "$PWD"/umd/engine-patches/$engine/*.patch; do
    [[ -f $p ]] || continue
    git -C "$base/src" apply --index "$p"
    echo "applied $engine/$(basename "$p")"
  done
  for bits in 64 32; do
    if [[ $engine == vkd3d && $bits == 32 ]]; then continue; fi
    build="$base/build"
    if [[ $bits == 32 ]]; then build+=32; fi
    target=src/ddi/amdgpu_wddm_dxvk.dll
    if [[ $engine == vkd3d ]]; then target=libs/ddi/amdgpu_wddm_vkd3d.dll; fi
    if ! test -f "$build/build.ninja"; then
      meson setup "$build" "$base/src" --cross-file "$base/src/build-win$bits.txt" \
        --buildtype=release -Denable_ddi_engine=true
    fi
    ninja -C "$build" "$target"
  done
done
# The shell is pinned to ps4-shell (155cbde6), which already carries the video DDIs and engine_contexts that
# umd/shell/patches used to add on top of 2791b59, so there is nothing to patch here any more.
shell="$HOME/dev/ref/amdgpu-wddm-shell"
git -C "$shell" restore --source=HEAD --staged --worktree -- .
for arch in x64 x86; do ARCH=$arch ./umd/shell/build.sh; done
# the d3d12 UMD needs the hosted-RADV bootstrap header (bc250_host_contract, patched into $OUT/src by
# build-radv.sh); build5/src is that patched tree, while radv5 itself is the pristine checkout.
MESA="$mesa/build5/src" ./umd/d3d12/build.sh
if ! test -d "$mesa/mesa/src/gallium/winsys/amdgpu/wddm"; then
  echo "::error::Missing PS4 radeonsi-wddm winsys sources for Gallium and OpenGL"
  exit 1
fi
for arch in x64 x86; do
  ARCH=$arch ./umd/build-radeonsi.sh
  ARCH=$arch ./umd/build-gl.sh
done
./build.sh
