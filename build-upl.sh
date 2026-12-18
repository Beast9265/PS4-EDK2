#!/usr/bin/env bash
# Build the EDK2 Universal Payload for PS4 (Ps4Pkg lives next to edk2/).
set -e
ROOT=$(cd "$(dirname "$0")" && pwd)
[ -f "$ROOT/Ps4Pkg/TpmCa/private/issuing.key" ] || "$ROOT/tools/mk-tpm-ca.sh"   # firmware TPM EK CA, made once
metadata=$(python3 "$ROOT/tools/fw-version.py" "${PS4_VERSION:-dev-local}")
version_args=()
while IFS= read -r macro; do version_args+=(-D "$macro"); done <<< "$metadata"
echo "$metadata"
cd "$ROOT/edk2"
export WORKSPACE=$PWD PACKAGES_PATH="$PWD:$ROOT"
mkdir -p "$PWD/Build/tmp"; export TMPDIR="$PWD/Build/tmp"   # /tmp has a per-user quota
source edksetup.sh BaseTools >/dev/null
python3 UefiPayloadPkg/UniversalPayloadBuild.py -t GCC -b RELEASE "${version_args[@]}" \
  -D TIMER_SUPPORT=LAPIC -D SERIAL_CLOCK_RATE=58500000 \
  -D SECURE_BOOT_ENABLE=TRUE -D PS2_MOUSE_ENABLE=FALSE -D NETWORK_DRIVER_ENABLE=FALSE -D BOOTSPLASH_IMAGE=TRUE -D BOOT_MANAGER_ESCAPE=TRUE \
  -p gEfiMdeModulePkgTokenSpaceGuid.PcdSerialRegisterAccessWidth=32 \
  > "$ROOT/upl-build.log" 2>&1 || { grep -E ': error|error:|error [0-9A-F]{4}' "$ROOT/upl-build.log" | head -20; exit 1; }
echo "UPL build ok"
