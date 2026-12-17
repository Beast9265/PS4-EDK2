#pragma once
#include <stdint.h>

#define VRAM_BASE        0x100000000ULL   /* CPU address of the carve-out */
#define VRAM_MB_MIN      256ULL           /* fixed floor (UMA model target) */
#define VRAM_MB_MAX      4096ULL
#define VRAM_MB_DEFAULT  256ULL           /* automatic: the GPU drivers use shared memory beyond it (2026-12-02) */
#define VRAM_MB_LOADER   2048ULL          /* what the kexec loader carves with no vram.txt: "not specified" */

struct e820e { uint64_t a, s; uint32_t t; };

int vram_parse_cmdline(const char *cl, uint64_t *mb);
/* Returns the carve-out size in MiB (0: leave the memory controller alone);
 * may rewrite e[] / *n so the e820 hole at VRAM_BASE matches it.
 * setup_mb: the size asked for by UEFI Setup on a warm re-entry (0: none); it wins over the rest. */
uint64_t vram_decide(struct e820e *e, uint32_t *n, uint32_t max, const char *cmdline, uint64_t setup_mb,
		     uint64_t self_lo, uint64_t self_hi);
void vram_fix_mtrr(uint64_t mb, uint8_t phys_bits, const struct e820e *e, uint32_t n);

/* One variable MTRR as read from the MSRs. */
struct vram_mtrr { uint64_t base, mask; };
/* The write-back MTRRs still needed so that the RAM range [lo, hi) is cached: power-of-two blocks, each aligned
 * to its size, for the parts no valid WB entry of m[] covers yet. Returns the number of blocks (written to
 * out[], at most max) or -1 when max is too small. Pure: no MSR access. */
int vram_plan_wb(const struct vram_mtrr *m, uint32_t cnt, uint64_t physmask, uint64_t lo, uint64_t hi,
		 struct vram_mtrr *out, int max);
