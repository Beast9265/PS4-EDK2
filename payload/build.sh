#!/bin/sh
# Build the ps4-uefi boot payload (fork of ps4boot/ps4-linux-loader @9acef9f).
# Host gcc + nasm (upstream used yasm; nasm assembles lib/*.asm unchanged).
#   ./build.sh            -> linux/payloads/ps4-uefi.bin (phase4 embedded if built)
#   ./build.sh noembed    -> without the embedded phase4 (reads phase4.bin from disk)
set -e
cd "$(dirname "$0")"
P4=../phase4/build/payload.bin
EMB=
if [ "$1" != noembed ] && [ -f "$P4" ]; then EMB="PHASE4_BIN=$(cd ..; pwd)/phase4/build/payload.bin"; fi
rm -f linux/payloads/ps4-uefi.elf linux/payloads/ps4-uefi.bin
make -C linux -j"$(nproc)" uefi $EMB
ls -l linux/payloads/ps4-uefi.bin
