#!/usr/bin/env bash
# Build only Ps4TpmCore (quick iteration); the full image is ./build-upl.sh.
set -e
ROOT=$(cd "$(dirname "$0")/../../.." && pwd)
cd "$ROOT/edk2"
export WORKSPACE=$PWD PACKAGES_PATH="$PWD:$ROOT"
mkdir -p "$PWD/Build/tmp"; export TMPDIR="$PWD/Build/tmp"   # /tmp has a per-user quota
source edksetup.sh BaseTools >/dev/null
build -p UefiPayloadPkg/UefiPayloadPkg.dsc -b DEBUG -a X64 -t GCC -D BUILD_ARCH=X64 -D UNIVERSAL_PAYLOAD=TRUE \
  -D SECURE_BOOT_ENABLE=TRUE -D TIMER_SUPPORT=LAPIC -m Ps4Pkg/Library/Ps4TpmCore/Ps4TpmCore.inf "$@"
