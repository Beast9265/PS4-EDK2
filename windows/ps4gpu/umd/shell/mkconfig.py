#!/usr/bin/env python3
# Writes amdgpu_wddm_d3d11.config (upstream adapter-config.h, AdapterConfigRecord2 version 2: plain file SHA-256
# pins) for the engine and the hosted ICD that sit next to the shell.
#   mkconfig.py out.config amdgpu_wddm_dxvk.dll amdgpu_wddm_radv_d3d11.dll [feature-level hex, default b000]
import hashlib, struct, sys
out, engine, icd = sys.argv[1:4]
fl = int(sys.argv[4], 16) if len(sys.argv) > 4 else 0xB000
h = lambda p: hashlib.sha256(open(p, 'rb').read()).digest()
# magic, version, size, reserved, maximum, doubles, compute, logic_op, tile_based, pixel_precision, other_precision,
# tiled_tier, typed_uav_loads, rovs, stencil_ref, conservative_tier, vp_rt_index, engine_sha256, icd_sha256
rec = struct.pack('<4I7I6I32s32s', 0x4334314D, 2, 132, 0, fl, 0, 1, 1, 0, 0, 0, 0, 0, 0, 0, 0, 0, h(engine), h(icd))
assert len(rec) == 132
open(out, 'wb').write(rec)
print(out, hex(fl))
