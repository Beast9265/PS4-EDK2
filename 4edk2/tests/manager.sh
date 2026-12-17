#!/usr/bin/env bash
set -eu
out="$(cd "$1" && pwd)"
cd "$(dirname "$0")/.."
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
mkdir "$tmp/orbis"
echo 'int sceSystemServiceLoadExec(const char *, const char **);' > "$tmp/orbis/SystemService.h"
for src in src/vendor/sha256.c src/vendor/ed25519/{fe,ge,sc,sha512,verify}.c; do
  cc -O2 -c "$src" -o "$tmp/$(basename "$src").o"
done
flags=(-DREPEAT_UPDATE=0)
if [[ "$2" != stable ]]; then flags=(-DREPEAT_UPDATE=1 "-DTEST_TAG=\"$2\""); fi
c++ -std=c++17 -O2 -I"$tmp" -Ibuild  '-DLOADER_VERSION="0.01"' "-DAPP_VERSION=\"$(awk 'NR==1 {print $3}' "$out/42edk2-update-v2.txt")\"" "${flags[@]}" \
  tests/manager.cpp src/app/manager.cpp src/app/update.cpp "$tmp"/*.o -o "$tmp/test"
cd "$tmp"
./test "$out/42edk2-app-v1.bin" "$out/42edk2.self"
