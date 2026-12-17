#!/usr/bin/env python3
"""Reference caps blob (driver/contract/bc250_umd_private.h, version 3) for the PS4 GPU
"Liverpool" (PCI 1002:9923, GFX7, FAMILY_KV), and the GB_TILE_MODE / GB_MACROTILE_MODE tables.

Sources (see ../CAPS.md for the field-by-field spec):
  ps4-linux (crashniels/linux, branch ps4-linux-6.15.y) drivers/gpu/drm/amd/amdgpu/
    gfx_v7_0.c  gfx_v7_0_tiling_mode_table_init, case CHIP_LIVERPOOL (tile[] / macrotile[])
    gfx_v7_0.c  gfx_v7_0_gpu_init, case CHIP_LIVERPOOL (2 SE, 1 SH/SE, 9 CU/SH, 2 RB/SE,
                8 tile pipes, 4 TCC, HAWAII_GB_ADDR_CONFIG_GOLDEN)
    gfx_v7_0.c  gfx_v7_0_get_csb_buffer, CHIP_LIVERPOOL: PA_SC_RASTER_CONFIG 0x2a00161a / 0
    cik.c       external_rev_id = rev_id + 0x61 for CHIP_LIVERPOOL
  Field encodings: Mesa src/amd/registers/gfx7.json (GB_TILE_MODE0, GB_MACROTILE_MODE0).

Usage:
  liverpool_caps.py tables             print the 32 + 16 register values
  liverpool_caps.py blob OUT.bin       write the 1472-byte reference blob
  liverpool_caps.py header OUT.h       write it as a C array (for the host test)
  liverpool_caps.py [--row-kb N] ...   GB_ADDR_CONFIG.ROW_SIZE (1, 2 or 4 KiB; default 2,
                                       the value the golden constant carries)
"""
import struct
import sys

# --- GB_TILE_MODE / GB_MACROTILE_MODE field encodings (gfx7.json) ---
ARRAY = dict(LINEAR_ALIGNED=1, TILED_1D_THIN1=2, TILED_2D_THIN1=4, PRT_TILED_THIN1=5, PRT_2D_TILED_THIN1=6)
PIPE = dict(P8_32x32_8x16=10, P8_32x32_16x16=12)
SPLIT = {'64B': 0, '128B': 1, '256B': 2, '512B': 3, '1KB': 4, '2KB': 5, '4KB': 6}
MICRO = dict(DISPLAY=0, THIN=1, DEPTH=2, ROTATED=3)


def tile(array, pipe, micro=None, split=None, sample_split=None):
    v = ARRAY[array] << 2 | PIPE[pipe] << 6
    if split is not None:
        v |= SPLIT[split] << 11
    if micro is not None:
        v |= MICRO[micro] << 22
    if sample_split is not None:  # ADDR_SURF_SAMPLE_SPLIT_n: 1->0, 2->1, 4->2, 8->3
        v |= {1: 0, 2: 1, 4: 2, 8: 3}[sample_split] << 25
    return v


def macro(bw, bh, aspect, banks):
    enc = {1: 0, 2: 1, 4: 2, 8: 3}
    return enc[bw] | enc[bh] << 2 | enc[aspect] << 4 | {2: 0, 4: 1, 8: 2, 16: 3}[banks] << 6


def tables(row_kb=2):
    row = {1: '1KB', 2: '2KB', 4: '4KB'}[row_kb]  # split_equal_to_row_size
    P, P8 = 'P8_32x32_16x16', 'P8_32x32_8x16'
    t = [0] * 32
    t[0] = tile('TILED_2D_THIN1', P, 'DEPTH', '64B')
    t[1] = tile('TILED_2D_THIN1', P, 'DEPTH', '128B')
    t[2] = tile('TILED_2D_THIN1', P, 'DEPTH', '256B')
    t[3] = tile('TILED_2D_THIN1', P, 'DEPTH', '512B')
    t[4] = tile('TILED_2D_THIN1', P, 'DEPTH', row)
    t[5] = tile('TILED_1D_THIN1', P, 'DEPTH')
    t[6] = tile('PRT_2D_TILED_THIN1', P, 'DEPTH', '256B')
    t[7] = tile('PRT_2D_TILED_THIN1', P, 'DEPTH', row)
    t[8] = tile('LINEAR_ALIGNED', P)
    t[9] = tile('TILED_1D_THIN1', P, 'DISPLAY')
    t[10] = tile('TILED_2D_THIN1', P, 'DISPLAY', sample_split=2)
    t[11] = tile('PRT_TILED_THIN1', P8, 'DISPLAY', sample_split=2)
    t[12] = tile('PRT_2D_TILED_THIN1', P, 'DISPLAY', sample_split=2)
    t[13] = tile('TILED_1D_THIN1', P, 'THIN')
    t[14] = tile('TILED_2D_THIN1', P, 'THIN', sample_split=2)
    t[16] = tile('PRT_TILED_THIN1', P8, 'THIN', sample_split=2)
    t[17] = tile('PRT_2D_TILED_THIN1', P, 'THIN', sample_split=2)
    # Entries 15 and 18..26 (3D/thick/PRT modes) of the PS4 kernel tree's table (gfx_v7_0.c, CHIP_LIVERPOOL),
    # as numbers computed from its macros; they do not depend on the row size. Mainline has them 0.
    for i, v in {15: 0x024002B0, 18: 0x0240032C, 19: 0x0100030C, 20: 0x0100031C, 21: 0x010002B4,
                 22: 0x010002A4, 23: 0x01000328, 24: 0x010002BC, 25: 0x01000320, 26: 0x010002B8}.items():
        t[i] = v
    t[27] = tile('TILED_1D_THIN1', P, 'ROTATED')
    t[28] = tile('TILED_2D_THIN1', P, 'ROTATED', sample_split=2)
    t[29] = tile('PRT_TILED_THIN1', P8, 'ROTATED', sample_split=2)
    t[30] = tile('PRT_2D_TILED_THIN1', P, 'ROTATED', sample_split=2)
    m = [0] * 16  # index 7 is never written by Linux and stays 0
    m[0] = macro(1, 4, 4, 16)
    m[1] = macro(1, 2, 2, 16)
    m[2] = macro(1, 1, 2, 16)
    m[3] = macro(1, 1, 2, 16)
    m[4] = macro(1, 1, 1, 8)
    m[5] = macro(1, 1, 1, 4)
    m[6] = macro(1, 1, 1, 2)
    m[8] = macro(1, 8, 4, 16)
    m[9] = macro(1, 4, 4, 16)
    m[10] = macro(1, 2, 2, 16)
    m[11] = macro(1, 1, 2, 16)
    m[12] = macro(1, 1, 1, 8)
    m[13] = macro(1, 1, 1, 4)
    m[14] = macro(1, 1, 1, 2)
    return t, m


HAWAII_GB_ADDR_CONFIG_GOLDEN = 0x12011003


def gb_addr_config(row_kb=2):
    return (HAWAII_GB_ADDR_CONFIG_GOLDEN & ~(3 << 28)) | ({1: 0, 2: 1, 4: 2}[row_kb] << 28)


# --- the blob ---------------------------------------------------------------------------------
SIZE_V3 = 1472
OFF = dict(device=16, memory=464, hw_ip=560, hw_ip_mask=960, hw_ip_inst=964, gb_addr=1008,
           mc_arb=1012, tile=1016, macro=1144, fw=1208, kernel=1272, max_ibs=1344, node_mask=1408)

# drm_amdgpu_info_device (kernel uapi, 448 bytes): (name, struct fmt), in order.
DEV_FIELDS = [
    ('device_id', 'I'), ('chip_rev', 'I'), ('external_rev', 'I'), ('pci_rev', 'I'), ('family', 'I'),
    ('num_shader_engines', 'I'), ('num_shader_arrays_per_engine', 'I'), ('gpu_counter_freq', 'I'),
    ('max_engine_clock', 'Q'), ('max_memory_clock', 'Q'), ('cu_active_number', 'I'), ('cu_ao_mask', 'I'),
    ('cu_bitmap', '16I'), ('enabled_rb_pipes_mask', 'I'), ('num_rb_pipes', 'I'), ('num_hw_gfx_contexts', 'I'),
    ('pcie_gen', 'I'), ('ids_flags', 'Q'), ('virtual_address_offset', 'Q'), ('virtual_address_max', 'Q'),
    ('virtual_address_alignment', 'I'), ('pte_fragment_size', 'I'), ('gart_page_size', 'I'),
    ('ce_ram_size', 'I'), ('vram_type', 'I'), ('vram_bit_width', 'I'), ('vce_harvest_config', 'I'),
    ('gc_double_offchip_lds_buf', 'I'), ('prim_buf_gpu_addr', 'Q'), ('pos_buf_gpu_addr', 'Q'),
    ('cntl_sb_buf_gpu_addr', 'Q'), ('param_buf_gpu_addr', 'Q'), ('prim_buf_size', 'I'), ('pos_buf_size', 'I'),
    ('cntl_sb_buf_size', 'I'), ('param_buf_size', 'I'), ('wave_front_size', 'I'),
    ('num_shader_visible_vgprs', 'I'), ('num_cu_per_sh', 'I'), ('num_tcc_blocks', 'I'),
    ('gs_vgt_table_depth', 'I'), ('gs_prim_buffer_depth', 'I'), ('max_gs_waves_per_vgt', 'I'),
    ('pcie_num_lanes', 'I'), ('cu_ao_bitmap', '16I'), ('high_va_offset', 'Q'), ('high_va_max', 'Q'),
    ('pa_sc_tile_steering_override', 'I'), ('tcc_disabled_mask', 'Q'), ('min_engine_clock', 'Q'),
    ('min_memory_clock', 'Q'), ('tcp_cache_size', 'I'), ('num_sqc_per_wgp', 'I'), ('sqc_data_cache_size', 'I'),
    ('sqc_inst_cache_size', 'I'), ('gl1c_cache_size', 'I'), ('gl2c_cache_size', 'I'), ('mall_size', 'Q'),
    ('enabled_rb_pipes_mask_hi', 'I'), ('shadow_size', 'I'), ('shadow_alignment', 'I'), ('csa_size', 'I'),
    ('csa_alignment', 'I'), ('userq_ip_mask', 'I'), ('pad', 'I'),
]

PCI_REV = 0  # the KMD reports the real one; external_rev follows it


def device():
    cu_bitmap = [0] * 16
    cu_bitmap[0 * 4 + 0] = 0x1ff  # SE0 SH0: 9 CUs
    cu_bitmap[1 * 4 + 0] = 0x1ff  # SE1 SH0: 9 CUs
    return dict(
        device_id=0x9923, chip_rev=PCI_REV, external_rev=PCI_REV + 0x61, pci_rev=PCI_REV,
        family=125,                         # AMDGPU_FAMILY_KV
        num_shader_engines=2, num_shader_arrays_per_engine=1,
        gpu_counter_freq=100000,            # kHz; RLC GPU clock counter measured at 99.7 MHz
        max_engine_clock=800000,            # kHz; 800 MHz, the PS4 GPU's published clock
        max_memory_clock=1375000,           # kHz; GDDR5 5.5 Gbps = 1375 MHz x4
        cu_active_number=18, cu_ao_mask=0x01ff01ff, cu_bitmap=cu_bitmap,
        enabled_rb_pipes_mask=0xf, num_rb_pipes=4, num_hw_gfx_contexts=8,
        pcie_gen=0, ids_flags=0x1,          # AMDGPU_IDS_FLAGS_FUSION: APU, no dedicated VRAM
        virtual_address_offset=0x200000000, virtual_address_max=1 << 40,
        virtual_address_alignment=4096, pte_fragment_size=65536, gart_page_size=4096,
        ce_ram_size=32768, vram_type=5, vram_bit_width=256,  # AMDGPU_VRAM_TYPE_GDDR5
        num_shader_visible_vgprs=256, num_cu_per_sh=9, num_tcc_blocks=4,
        gs_vgt_table_depth=32, gs_prim_buffer_depth=1792, max_gs_waves_per_vgt=32,
        cu_ao_bitmap=list(cu_bitmap),
    )


def pack_device(d):
    out = b''
    offs = {}
    for name, fmt in DEV_FIELDS:
        if fmt.endswith('Q') and len(out) % 8:  # natural alignment, as the C struct has
            out += bytes(8 - len(out) % 8)
        offs[name] = len(out)
        v = d.get(name, 0)
        out += struct.pack('<' + fmt, *(v if isinstance(v, list) else [v]))
    out += bytes(-len(out) % 8)  # tail padding of the 8-byte-aligned struct
    # The contract's own layout asserts (bc250_umd_private.h).
    assert len(out) == 448 and offs['cu_bitmap'] == 56 and offs['ids_flags'] == 136, len(out)
    assert offs['tcc_disabled_mask'] == 360 and offs['userq_ip_mask'] == 436
    return out


def blob(row_kb=2, compute_node=False):
    b = bytearray(SIZE_V3)
    struct.pack_into('<4I', b, 0, 0x35324342, 3, SIZE_V3, 0x1 | 0x8)  # magic BC25, v3, APU|UNMEASURED
    b[OFF['device']:OFF['device'] + 448] = pack_device(device())
    # drm_amdgpu_memory_info: vram, cpu_accessible_vram, gtt; 32-byte heaps, total_heap_size first.
    for i, size in enumerate([1 << 30, 1 << 30, 4 << 30]):
        struct.pack_into('<4Q', b, OFF['memory'] + i * 32, size, size, 0, size)
    # drm_amdgpu_info_hw_ip, 40 bytes: major, minor, capabilities_flags(u64), ib_start_align,
    # ib_size_align, available_rings, ip_discovery_version, userq_num_slots, pad
    hw = {0: (7, 1, 32, 32, 0x1),                       # GFX: gfx_v7_1_ip_block
          1: (7, 1, 32, 32, 0x1 if compute_node else 0),  # COMPUTE: one MEC queue on node 2
          2: (2, 0, 256, 4, 0x1)}                      # DMA: cik_sdma (not a UMD queue)
    mask = 0
    for ip, (ma, mi, sa, za, rings) in hw.items():
        struct.pack_into('<IIQIIIIII', b, OFF['hw_ip'] + ip * 40, ma, mi, 0, sa, za, rings, 0, 0, 0)
        struct.pack_into('<I', b, OFF['hw_ip_inst'] + ip * 4, 1)
        mask |= 1 << ip
    struct.pack_into('<I', b, OFF['hw_ip_mask'], mask)
    t, m = tables(row_kb)
    struct.pack_into('<I', b, OFF['gb_addr'], gb_addr_config(row_kb))
    struct.pack_into('<I', b, OFF['mc_arb'], 0x2)  # NOOFBANK=2 (16 banks), NOOFRANKS=0 (1 rank)
    struct.pack_into('<32I', b, OFF['tile'], *t)
    struct.pack_into('<16I', b, OFF['macro'], *m)
    # firmware me, pfp, ce, mec (version, feature): from the liverpool_*.bin headers at runtime
    struct.pack_into('<3I', b, OFF['kernel'], 3, 57, 0)          # drm 3.57.0
    struct.pack_into('<I', b, OFF['kernel'] + 12, 1)             # address32_hi (UMD overrides)
    struct.pack_into('<I', b, OFF['max_ibs'] + 0 * 4, 192)       # GFX (Mesa's GFX7 default)
    struct.pack_into('<I', b, OFF['node_mask'], 0x1 | (0x4 if compute_node else 0))
    return bytes(b)


def main(argv):
    row_kb = 2
    if argv[:1] == ['--row-kb']:
        row_kb = int(argv[1])
        argv = argv[2:]
    cmd = argv[0] if argv else 'tables'
    if cmd == 'tables':
        t, m = tables(row_kb)
        print(f'GB_ADDR_CONFIG (0x263E) = 0x{gb_addr_config(row_kb):08x}')
        for i, v in enumerate(t):
            print(f'GB_TILE_MODE{i:<2} (0x{0x2644 + i:04X}) = 0x{v:08x}')
        for i, v in enumerate(m):
            print(f'GB_MACROTILE_MODE{i:<2} (0x{0x2664 + i:04X}) = 0x{v:08x}')
    elif cmd == 'blob':
        open(argv[1], 'wb').write(blob(row_kb))
    elif cmd == 'header':
        with open(argv[1], 'w') as f:
            f.write('/* Generated by tools/liverpool_caps.py. Do not edit. */\n')
            for name, data in (('liverpool_caps_gfx_only', blob(row_kb, False)),
                               ('liverpool_caps_with_compute', blob(row_kb, True))):
                f.write(f'static const unsigned char {name}[{len(data)}] = {{\n')
                for i in range(0, len(data), 16):
                    f.write('   ' + ''.join(f' 0x{x:02x},' for x in data[i:i + 16]) + '\n')
                f.write('};\n')
    else:
        sys.exit(__doc__)


if __name__ == '__main__':
    main(sys.argv[1:])
