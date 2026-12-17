/*
 * VRAM carve-out decision for phase4 (loader-ae A/B, docs/loader/README.md).
 *
 * The kexec loader reserves VRAM at CPU 0x1_0000_0000 in its e820 (its own
 * vram.txt, default 2048 MiB) followed by the rest of high RAM, programs the
 * memory controller and sets a UC MTRR over the same range.  phase4 used to
 * assume 2048 MiB.  Now:
 *
 *   A. the size comes from the e820 hole the loader handed over;
 *   B. "ps4.vram=<MiB>" on the loader's command line (bootargs.txt, or the
 *      ps4-uefi payload's generated one) overrides it: the hole is shrunk or
 *      grown inside [hole + adjacent RAM] and the UC MTRR is rewritten, so OS
 *      RAM and VRAM never overlap;
 *   C. UEFI Setup's "GPU memory" (gpu.vram in \ps4setup.cfg) wins over both. UEFI
 *      cannot be read this early, so it leaves the size in the warm area and
 *      resets: the warm re-entry resizes the same way as B (main.c).
 *
 * Valid sizes: power of two, 256..4096 MiB (256 is the fixed floor chosen for
 * the UMA model; the loader's MTRR code also assumes a power of two).  Below
 * the floor is clamped to 256; anything else invalid falls back to the
 * e820 hole, then to 2048.  Every decision is logged on the UART ("vram:").
 */
#include <stdint.h>
#include "vram.h"

#pragma GCC visibility push(hidden)

void puts_(const char *s);
void kv(const char *k, uint64_t v);

#define MIB          (1ULL << 20)
#define MIN_OS_HIGH  (512 * MIB)     /* keep at least this much RAM above VRAM */

static int pow2(uint64_t v) { return v && !(v & (v - 1)); }
static int valid_mb(uint64_t mb) { return pow2(mb) && mb >= VRAM_MB_MIN && mb <= VRAM_MB_MAX; }

/* "ps4.vram=<decimal MiB>" anywhere in the command line, as its own token */
int vram_parse_cmdline(const char *cl, uint64_t *mb)
{
	static const char key[] = "ps4.vram=";
	if (!cl)
		return 0;
	for (const char *p = cl; *p; p++) {
		if (p != cl && p[-1] != ' ' && p[-1] != '\t')
			continue;
		int k = 0;
		while (key[k] && p[k] == key[k])
			k++;
		if (key[k])
			continue;
		const char *q = p + k;
		uint64_t v = 0;
		int digits = 0;
		while (*q >= '0' && *q <= '9' && digits < 6) {
			v = v * 10 + (uint64_t)(*q - '0');
			q++, digits++;
		}
		if (!digits || (*q && *q != ' ' && *q != '\t' && *q != '\n' && *q != '\r'))
			return -1;   /* present but malformed */
		*mb = v;
		return 1;
	}
	return 0;
}

static void sort_e820(struct e820e *e, uint32_t n)
{
	for (uint32_t i = 1; i < n; i++)
		for (uint32_t j = i; j > 0 && e[j - 1].a > e[j].a; j--) {
			struct e820e t = e[j]; e[j] = e[j - 1]; e[j - 1] = t;
		}
}

/* Make [VRAM_BASE, +size) reserved inside one RAM entry that covers it. */
static int carve_from_ram(struct e820e *e, uint32_t *n, uint32_t max, uint64_t size)
{
	uint64_t lo = VRAM_BASE, hi = VRAM_BASE + size;
	for (uint32_t k = 0; k < *n; k++) {
		if (e[k].t != 1 || e[k].a > lo || e[k].a + e[k].s < hi + MIN_OS_HIGH)
			continue;
		if (*n + 2 > max)
			return 0;
		uint64_t a = e[k].a, end = e[k].a + e[k].s;
		uint32_t m = *n;
		if (a < lo) {
			e[k].s = lo - a;
			e[m].a = lo; e[m].s = size; e[m].t = 2; m++;
		} else {
			e[k].a = lo; e[k].s = size; e[k].t = 2;
		}
		e[m].a = hi; e[m].s = end - hi; e[m].t = 1; m++;
		*n = m;
		sort_e820(e, *n);
		return 1;
	}
	return 0;
}

uint64_t vram_decide(struct e820e *e, uint32_t *n, uint32_t max, const char *cmdline, uint64_t setup_mb,
		     uint64_t self_lo, uint64_t self_hi)
{
	int hi = -1, ri = -1;
	uint64_t hole_mb = 0, want = 0;
	const char *src = "";

	for (uint32_t i = 0; i < *n; i++)
		if (e[i].a == VRAM_BASE && e[i].t != 1)
			hi = (int)i;
	if (hi >= 0) {
		hole_mb = (e[hi].s % MIB) ? 0 : e[hi].s / MIB;
		for (uint32_t i = 0; i < *n; i++)
			if (e[i].t == 1 && e[i].a == VRAM_BASE + e[hi].s)
				ri = (int)i;
	}
	kv("vram: e820 hole MiB  = ", hi >= 0 ? e[hi].s / MIB : 0);
	kv("vram: adjacent RAM   = ", ri >= 0 ? e[ri].s : 0);

	if (setup_mb) {
		kv("vram: Setup request  = ", setup_mb);
		if (setup_mb < VRAM_MB_MIN) {
			puts_("vram: Setup request below the 256 MiB floor, clamped to 256\n");
			setup_mb = VRAM_MB_MIN;
		}
		if (valid_mb(setup_mb)) {
			want = setup_mb;
			src = "UEFI Setup (GPU memory)";
		} else {
			puts_("vram: Setup request not a power of two in 256..4096, ignored\n");
		}
	}

	uint64_t c = 0;
	int pc = want ? 0 : vram_parse_cmdline(cmdline, &c);
	if (pc < 0)
		puts_("vram: ps4.vram= malformed, ignored\n");
	if (pc > 0) {
		kv("vram: ps4.vram=      = ", c);
		if (c && c < VRAM_MB_MIN) {
			puts_("vram: ps4.vram below the 256 MiB floor, clamped to 256\n");
			c = VRAM_MB_MIN;
		}
		if (valid_mb(c)) {
			want = c;
			src = "cmdline ps4.vram=";
		} else {
			puts_("vram: ps4.vram= not a power of two in 256..4096, ignored\n");
		}
	}
	if (!want && hi >= 0) {
		if (valid_mb(hole_mb) && hole_mb == VRAM_MB_LOADER) {
			/* The loader carves this much when nothing was asked for (no vram.txt), and a vram.txt of
			 * the same value looks the same from here: both mean "automatic". ps4.vram=2048 asks for it. */
			puts_("vram: e820 hole is the loader's own default: automatic size\n");
		} else if (valid_mb(hole_mb)) {
			want = hole_mb;
			src = "e820 (loader vram.txt)";
		} else if (pow2(hole_mb) && hole_mb < VRAM_MB_MIN) {
			puts_("vram: e820 hole below the 256 MiB floor, grown to 256\n");
			want = VRAM_MB_MIN;
			src = "e820 clamped to floor";
		} else {
			puts_("vram: e820 hole size invalid\n");
		}
	}
	if (!want) {
		want = VRAM_MB_DEFAULT;
		src = "automatic (256 MiB)";
	}

	if (hi >= 0 && want == hole_mb) {
		puts_("vram: using "); puts_(src); puts_(", e820 unchanged\n");
		kv("vram: size MiB       = ", want);
		return want;
	}

	/* Resize inside hole + adjacent RAM (the loader's layout). */
	if (hi >= 0 && ri >= 0 && e[hi].t == 2) {
		uint64_t total = e[hi].s + e[ri].s, old = e[hi].s;
		while (want > VRAM_MB_MIN && want * MIB + MIN_OS_HIGH > total) {
			puts_("vram: does not fit, halved\n");
			want >>= 1;
		}
		uint64_t nlo = VRAM_BASE + old, nhi = VRAM_BASE + want * MIB;
		if (want * MIB + MIN_OS_HIGH > total) {
			puts_("vram: no room to resize\n");
		} else if (nhi > nlo && self_lo < nhi && self_hi > nlo) {
			puts_("vram: loader image lies in the range to grow into, not resized\n");
		} else {
			e[hi].s = want * MIB;
			e[ri].a = VRAM_BASE + want * MIB;
			e[ri].s = total - want * MIB;
			puts_("vram: using "); puts_(src); puts_(", e820 hole resized\n");
			kv("vram: size MiB       = ", want);
			return want;
		}
	}

	/* Fallbacks that never let VRAM overlap RAM the OS is given. */
	if (hi >= 0 && want * MIB <= e[hi].s) {
		puts_("vram: using "); puts_(src); puts_(" inside the e820 hole (rest stays reserved)\n");
		kv("vram: size MiB       = ", want);
		return want;
	}
	if (hi >= 0) {
		uint64_t m = 1;
		while (m * 2 <= hole_mb && m * 2 <= VRAM_MB_MAX)
			m *= 2;
		if (hole_mb && m >= 32) {
			if (m < VRAM_MB_MIN)
				puts_("vram: WARNING below the 256 MiB floor (hole too small)\n");
			puts_("vram: fallback: largest power of two inside the e820 hole\n");
			kv("vram: size MiB       = ", m);
			return m;
		}
	} else if (carve_from_ram(e, n, max, want * MIB)) {
		puts_("vram: no hole in e820: carved from high RAM\n");
		kv("vram: size MiB       = ", want);
		return want;
	}
	puts_("vram: ERROR no usable carve-out, memory controller left as the loader set it\n");
	return 0;
}

/* See vram.h. A block is covered when a valid WB (type 6) entry contains its first byte; the walk then jumps to
 * that entry's end. UC entries are not looked at: the loader's UC entry over the carve-out is shrunk before this
 * runs, and nothing else puts UC over RAM. */
int vram_plan_wb(const struct vram_mtrr *m, uint32_t cnt, uint64_t physmask, uint64_t lo, uint64_t hi,
		 struct vram_mtrr *out, int max)
{
	int k = 0;
	uint64_t a = lo;

	while (a < hi) {
		uint64_t end = 0;
		for (uint32_t i = 0; i < cnt; i++) {
			uint64_t mk = m[i].mask & physmask, b = m[i].base & physmask;
			if (!(m[i].mask & 0x800) || (m[i].base & 0xFF) != 6 || (a & mk) != (b & mk))
				continue;
			/* contiguous masks only (what firmware and this file write): size = lowest set bit */
			uint64_t size = mk & (~mk + 1);
			if (b + size > end)
				end = b + size;
		}
		for (int i = 0; i < k; i++)
			if (a >= (out[i].base & physmask) &&
			    a < (out[i].base & physmask) + ((out[i].mask & physmask) & (~(out[i].mask & physmask) + 1)))
				end = (out[i].base & physmask) + ((out[i].mask & physmask) & (~(out[i].mask & physmask) + 1));
		if (end > a) {
			a = end;
			continue;
		}
		/* the largest block that starts at a, is aligned to its size and stays inside [a, hi) */
		uint64_t size = a & (~a + 1);
		if (!size)
			size = 1ULL << 62;
		while (size > hi - a)
			size >>= 1;
		if (size < 0x1000)
			break;
		if (k >= max)
			return -1;
		out[k].base = a | 6;
		out[k].mask = (~(size - 1) & physmask) | 0x800;
		k++;
		a += size;
	}
	return k;
}

#ifndef VRAM_HOST_TEST
static uint64_t rdmsr_(uint32_t m)
{
	uint32_t lo, hi;
	__asm__ volatile("rdmsr" : "=a"(lo), "=d"(hi) : "c"(m));
	return ((uint64_t)hi << 32) | lo;
}

static void wrmsr_(uint32_t m, uint64_t v)
{
	__asm__ volatile("wrmsr" :: "c"(m), "a"((uint32_t)v), "d"((uint32_t)(v >> 32)));
}

/* The MTRRs after the decision, BSP only (the APs are parked; MpInitLib gives them the BSP's MTRRs):
 *  1. a UC entry at the carve-out's base (some loaders set one over the whole hole) gets the new size;
 *  2. the RAM that follows the carve-out is made write-back where no WB entry covers it. On the console the
 *     default type is UC and the loader's WB entries start at the end of its own 2048 MiB hole, so RAM handed
 *     back by a smaller carve-out would otherwise run uncached.
 * Every step is logged; nothing is written when the tables already say it. */
void vram_fix_mtrr(uint64_t mb, uint8_t phys_bits, const struct e820e *e, uint32_t n)
{
	uint64_t physmask = ((1ULL << phys_bits) - 1) & ~0xFFFULL;
	uint32_t cnt = rdmsr_(0xFE) & 0xFF;
	struct vram_mtrr m[16], add[8];
	int uc = -1, nadd = 0, nfree = 0;
	uint64_t lo = VRAM_BASE + mb * MIB, hi = 0;

	if (cnt > 16)
		cnt = 16;
	for (uint32_t i = 0; i < cnt; i++) {
		m[i].base = rdmsr_(0x200 + 2 * i);
		m[i].mask = rdmsr_(0x201 + 2 * i);
		puts_("vram: mtrr "); kv("", i);
		kv("        base = ", m[i].base);
		kv("        mask = ", m[i].mask);
		if (!(m[i].mask & 0x800))
			nfree++;
		else if ((m[i].base & physmask) == VRAM_BASE && (m[i].base & 0xFF) == 0 &&
			 ((m[i].mask & physmask) & (~(m[i].mask & physmask) + 1)) >= 256 * MIB)
			uc = (int)i;            /* a UC entry over the hole (not the small framebuffer pads) */
	}
	uint64_t ucmask = (~(mb * MIB - 1) & physmask) | 0x800;
	int fix_uc = uc >= 0 && m[uc].mask != ucmask;
	if (fix_uc)
		m[uc].mask = ucmask;

	for (uint32_t i = 0; i < n; i++)
		if (e[i].t == 1 && e[i].a == lo)
			hi = e[i].a + e[i].s;
	if (hi > lo)
		nadd = vram_plan_wb(m, cnt, physmask, lo, hi, add, 8);
	kv("vram: RAM after VRAM = ", lo);
	kv("vram:        to      = ", hi);
	if (nadd < 0 || nadd > nfree) {
		puts_("vram: ERROR not enough free MTRRs for the RAM after the carve-out: it stays UNCACHED (slow). "
		      "Use ps4.vram=2048 until this is solved\n");
		kv("vram: MTRRs needed   = ", nadd < 0 ? 99 : (uint64_t)nadd);
		kv("vram: MTRRs free     = ", (uint64_t)nfree);
		nadd = 0;
	}
	if (!fix_uc && nadd == 0) {
		puts_("vram: MTRRs already describe this layout\n");
		return;
	}

	uint64_t cr0, def = rdmsr_(0x2FF);
	__asm__ volatile("mov %%cr0, %0" : "=r"(cr0));
	__asm__ volatile("mov %0, %%cr0" :: "r"((cr0 | (1ULL << 30)) & ~(1ULL << 29)) : "memory");
	__asm__ volatile("wbinvd" ::: "memory");
	wrmsr_(0x2FF, def & ~0x800ULL);
	if (fix_uc) {
		wrmsr_(0x200 + 2 * uc, VRAM_BASE);           /* type 0 = UC */
		wrmsr_(0x201 + 2 * uc, ucmask);
	}
	for (int k = 0, i = 0; k < nadd && i < (int)cnt; i++) {
		if (m[i].mask & 0x800)
			continue;
		wrmsr_(0x200 + 2 * i, add[k].base);
		wrmsr_(0x201 + 2 * i, add[k].mask);
		m[i] = add[k];
		k++;
	}
	__asm__ volatile("wbinvd" ::: "memory");
	wrmsr_(0x2FF, def);
	__asm__ volatile("mov %0, %%cr0" :: "r"(cr0) : "memory");
	if (fix_uc) {
		kv("vram: UC MTRR index  = ", (uint64_t)uc);
		kv("vram: UC MTRR mask   = ", ucmask);
	}
	for (int k = 0; k < nadd; k++) {
		kv("vram: WB MTRR base   = ", add[k].base);
		kv("vram:         mask   = ", add[k].mask);
	}
}
#endif
