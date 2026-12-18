/*
 * Bring the PS4 GPU / southbridge back to the state the PS4 Linux kexec
 * loader leaves them in, for warm re-entry after an OS ran (Linux's amdgpu
 * otherwise finds SDMA/CP still configured and its ring tests time out).
 *
 * Steps (Aeolia/Belize, register facts as used by the PS4 kexec loader):
 *   - IOMMU off, southbridge MSIs off, HPET comparators stopped
 *   - VRAM carve-out: GPU 0xF_0000_0000 <-> CPU 0x1_0000_0000, size chosen
 *     by main.c (vram.c: e820 hole / ps4.vram=, default 2 GiB)
 *   - soft reset: halt CP/MEC/SDMA0/SDMA1/RLC, pulse GRBM_SOFT_RESET
 *     (GFX/CP/RLC) and SRBM_SOFT_RESET (SDMA/GRBM)
 *   - re-enable the HDMI audio endpoints
 * 64-bit accesses are kept exactly as the known-good loader does them.
 */
#include <stdint.h>
#include "gpu.h"
#include "sb.h"

#pragma GCC visibility push(hidden)

void puts_(const char *s);

#define MMIO       0xE4800000ULL

static inline void w32(uint64_t a, uint32_t v) { *(volatile uint32_t *)a = v; }
static inline uint64_t r64(uint64_t a) { return *(volatile uint64_t *)a; }
static inline void w64(uint64_t a, uint64_t v) { *(volatile uint64_t *)a = v; }

static void configure_vram(uint64_t vram_mb)
{
	uint64_t fb_base = 0x0F00000000ULL, fb_top = fb_base + (vram_mb << 20) - 1;

	w32(MMIO + 0x2024, 0);                                   /* MC_VM_FB_LOCATION */
	w32(MMIO + 0x2C04, 0);                                   /* HDP_NONSURFACE_BASE */
	w32(MMIO + 0x2024, (uint32_t)(((fb_top >> 24) << 16) | (fb_base >> 24)));
	w32(MMIO + 0x2068, (uint32_t)(0x100000000ULL >> 22));   /* MC_VM_FB_OFFSET */
	w32(MMIO + 0x2C04, (uint32_t)(fb_base >> 8));
	w32(MMIO + 0x5428, (uint32_t)vram_mb);                   /* CONFIG_MEMSIZE (MiB) */
}

void hexn(uint64_t v, int digits);

static inline uint32_t r32(uint64_t a) { return *(volatile uint32_t *)a; }
static inline void outl_(uint16_t p, uint32_t v) { __asm__ volatile("outl %0, %1" :: "a"(v), "Nd"(p)); }
static inline uint32_t inl_(uint16_t p) { uint32_t v; __asm__ volatile("inl %1, %0" : "=a"(v) : "Nd"(p)); return v; }

static void dump_range(const char *tag, uint64_t base, uint32_t from, uint32_t to)
{
	for (uint32_t o = from; o < to; o += 16) {
		puts_("GPUDUMP "); puts_(tag); puts_(" "); hexn(o, 5); puts_(":");
		for (uint32_t i = 0; i < 16; i += 4) { puts_(" "); hexn(r32(base + o + i), 8); }
		puts_("\n");
	}
}

/* one-shot diagnostics: interrupt-path state of the GPU (cold vs warm) */
void ps4_gpu_dump(void)
{
	for (uint32_t o = 0; o < 256; o += 16) {
		puts_("GPUDUMP cfg "); hexn(o, 5); puts_(":");
		for (uint32_t i = 0; i < 16; i += 4) {
			outl_(0xCF8, 0x80000000u | (1u << 11) | (o + i));
			puts_(" "); hexn(inl_(0xCFC), 8);
		}
		puts_("\n");
	}
	dump_range("ih", MMIO, 0x3E00, 0x3F00);
	dump_range("bif", MMIO, 0x5400, 0x5500);
	dump_range("srbm", MMIO, 0x0E00, 0x0F00);
	dump_range("iommu", 0xFC000000ULL, 0x0, 0x40);
}

/* Probe the GNB IOAPIC of the Liverpool root complex (00:00.0), as on AMD
 * Family 16h: D0F0xF8 index / D0F0xFC data, x00 FEATURES_ENABLE (bit 0),
 * x01/x02 base address lo/hi.  Windows will not boot without an IOAPIC. */
static uint32_t gnb_ioapic_rd(uint32_t idx)
{
	outl_(0xCF8, 0x80000000u | 0xF8); outl_(0xCFC, idx);
	outl_(0xCF8, 0x80000000u | 0xFC); return inl_(0xCFC);
}

static void gnb_ioapic_wr(uint32_t idx, uint32_t v)
{
	outl_(0xCF8, 0x80000000u | 0xF8); outl_(0xCFC, idx);
	outl_(0xCF8, 0x80000000u | 0xFC); outl_(0xCFC, v);
}

void ps4_ioapic_probe(void)
{
	for (uint32_t i = 0; i < 4; i++) {
		puts_("IOAPICPROBE gnb x"); hexn(i, 2); puts_(" = "); hexn(gnb_ioapic_rd(i), 8); puts_("\n");
	}
	if ((gnb_ioapic_rd(1) & ~0xFFu) == 0) {
		gnb_ioapic_wr(2, 0);
		gnb_ioapic_wr(1, 0xFEC00000u);
		gnb_ioapic_wr(0, gnb_ioapic_rd(0) | 1);
		puts_("IOAPICPROBE set base FEC00000 + enable\n");
		for (uint32_t i = 0; i < 4; i++) {
			puts_("IOAPICPROBE gnb x"); hexn(i, 2); puts_(" = "); hexn(gnb_ioapic_rd(i), 8); puts_("\n");
		}
	}
	uint64_t base = gnb_ioapic_rd(1) & ~0xFFu;
	if (base) {
		for (uint32_t r = 0; r < 3; r++) {
			*(volatile uint32_t *)base = r;
			puts_("IOAPICPROBE reg "); hexn(r, 2); puts_(" = "); hexn(*(volatile uint32_t *)(base + 0x10), 8); puts_("\n");
		}
	}
}

static inline uint8_t inb_(uint16_t p) { uint8_t v; __asm__ volatile("inb %1, %0" : "=a"(v) : "Nd"(p)); return v; }
static inline void outb_(uint16_t p, uint8_t v) { __asm__ volatile("outb %0, %1" :: "a"(v), "Nd"(p)); }

/* What timers does Windows have on this box?  HPET capabilities, whether its
 * counter runs, and whether an 8254 PIT answers at I/O 0x40. */
void ps4_timer_probe(void)
{
	volatile uint32_t *h = (volatile uint32_t *)ps4_hpet_base();
	puts_("TIMERPROBE hpet gcap "); hexn(h[0], 8); puts_(" period "); hexn(h[1], 8);
	puts_(" cfg "); hexn(h[4], 8); puts_("\n");
	for (int t = 0; t < 4; t++) {
		puts_("TIMERPROBE hpet t"); hexn(t, 1); puts_(" conf "); hexn(h[(0x100 + t * 0x20) / 4], 8);
		puts_(" routecap "); hexn(h[(0x104 + t * 0x20) / 4], 8); puts_("\n");
	}
	h[4] = h[4] | 1;
	uint32_t c0 = h[0xF0 / 4];
	for (volatile int i = 0; i < 1000000; i++) ;
	uint32_t c1 = h[0xF0 / 4];
	h[4] = h[4] & ~1u;
	puts_("TIMERPROBE hpet counter "); hexn(c0, 8); puts_(" -> "); hexn(c1, 8); puts_("\n");
	/* PIT: latch counter 0 twice */
	uint16_t p[2];
	for (int k = 0; k < 2; k++) {
		outb_(0x43, 0x00);
		p[k] = inb_(0x40); p[k] |= (uint16_t)inb_(0x40) << 8;
		for (volatile int i = 0; i < 100000; i++) ;
	}
	/* ACPI PM timer at I/O 0x1008 (Orbis FADT; Belize 00:14.0 BAR2), measured against HPET */
	{
		uint32_t pm0, pm1, hc0, hc1;
		h[4] = h[4] | 1;
		__asm__ volatile("inl %1, %0" : "=a"(pm0) : "Nd"((uint16_t)0x1008));
		hc0 = h[0xF0 / 4];
		for (volatile int i = 0; i < 3000000; i++) ;
		__asm__ volatile("inl %1, %0" : "=a"(pm1) : "Nd"((uint16_t)0x1008));
		hc1 = h[0xF0 / 4];
		h[4] = h[4] & ~1u;
		puts_("TIMERPROBE pmtmr "); hexn(pm0, 8); puts_(" -> "); hexn(pm1, 8);
		puts_(" hpet "); hexn(hc0, 8); puts_(" -> "); hexn(hc1, 8);
		uint32_t pmc0 = 0, pm1c = 0;
		__asm__ volatile("inl %1, %0" : "=a"(pmc0) : "Nd"((uint16_t)0x1000));
		__asm__ volatile("inl %1, %0" : "=a"(pm1c) : "Nd"((uint16_t)0x1004));
		puts_(" pm1evt "); hexn(pmc0, 8); puts_(" pm1cnt "); hexn(pm1c, 8); puts_("\n");
	}
	puts_("TIMERPROBE pit ch0 "); hexn(p[0], 4); puts_(" -> "); hexn(p[1], 4);
	puts_(" port61 "); hexn(inb_(0x61), 2); puts_("\n");
}

void ps4_gpu_prepare(uint64_t vram_mb)
{
	puts_("gpu: IOMMU/MSI/HPET off, VRAM, soft reset\n");

	w64(0xFC000018ULL, r64(0xFC000018ULL) & ~1ULL);         /* IOMMU disable */
	/* Orbis also leaves the IOMMU command buffer, event log and their
	 * interrupts enabled (control 0x1c0c, tables in Orbis memory); after
	 * an OS ran it is 0xc80.  Turn everything off so the OS starts from
	 * a quiet IOMMU (cold boots otherwise lose GPU interrupts). */
	w64(0xFC000018ULL, 0);                                   /* control: all off */
	/* GPU interrupt handler: Orbis' IH ring is still enabled */
	w32(MMIO + 0x3E00, 0);                                   /* IH_RB_CNTL: ring off */
	w32(MMIO + 0x3E18, 0);                                   /* IH_CNTL: off */
	if (ps4_is_baikal()) {
		/* Baikal (00:14.0..7): disable PCI config MSIs via ECAM, matching ps4-kexec-common */
		for (int i = 0; i < 8; i++) {
			volatile uint16_t *mc = (volatile uint16_t *)(0xF80A00E0ULL + (uint64_t)i * 0x1000ULL + 2ULL);
			*mc &= (uint16_t)~1u;
		}
	} else {
		for (int i = 0; i < 8; i++)
			w32(0xD03C844CULL + i * 4, 0);           /* Belize/Aeolia southbridge MSIs off */
	}
	{
		uint64_t hb = ps4_hpet_base();
		w64(hb + 0x010ULL, 0);                           /* HPET config */
		w64(hb + 0x100ULL, 0);                           /* HPET timers 0..3 */
		w64(hb + 0x120ULL, 0);
		w64(hb + 0x140ULL, 0);
		w64(hb + 0x160ULL, 0);
	}

	if (vram_mb)                                             /* 0: keep the loader's */
		configure_vram(vram_mb);

	w64(MMIO + 0x86D8, 0x15000000);                          /* CP_ME_CNTL: halt CP */
	w64(MMIO + 0x8234, 0x50000000);                          /* CP_MEC_CNTL: halt MEC */
	w64(MMIO + 0xD048, 1);                                   /* SDMA0_F32_CNTL: halt */
	w64(MMIO + 0xD848, 1);                                   /* SDMA1_F32_CNTL: halt */
	w64(MMIO + 0xC300, 0);                                   /* RLC_CNTL: halt */
	w64(MMIO + 0xC1A8, r64(MMIO + 0xC1A8) & ~0x180000ULL);   /* CP_INT_CNTL_RING0 */
	w64(MMIO + 0x8020, r64(MMIO + 0x8020) | 0x30005);        /* GRBM_SOFT_RESET */
	w64(MMIO + 0x8020, r64(MMIO + 0x8020) & ~0x30005ULL);
	w64(MMIO + 0x0E60, r64(MMIO + 0x0E60) | 0x00100140);     /* SRBM_SOFT_RESET */
	w64(MMIO + 0x0E60, r64(MMIO + 0x0E60) & ~0x00100140ULL);

	/* HDMI audio endpoints on */
	w64(MMIO + 0x5E00, 0x154);  w64(MMIO + 0x5E04, 0x80000000);
	w64(MMIO + 0x5E18, 0x154);  w64(MMIO + 0x5E1C, 0x80000000);
	w64(MMIO + 0x5E30, 0x154);  w64(MMIO + 0x5E34, 0x80000000);
	w64(MMIO + 0x13404, 1);
	w64(MMIO + 0x1340C, 1);
	/* HDMI audio pin configuration defaults */
	w64(MMIO + 0x5E00, 0x156);  w64(MMIO + 0x5E04, 0x185600F0);
	w64(MMIO + 0x5E18, 0x156);  w64(MMIO + 0x5E1C, 0x500000F0);
	w64(MMIO + 0x5E30, 0x156);  w64(MMIO + 0x5E34, 0x014510F0);
}
