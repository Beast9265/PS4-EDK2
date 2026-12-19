/*
 * Phase 4: PS4 (Belize) -> EDK2 Universal Payload loader.
 *
 * Booted by the Linux kexec loader as a bzImage. Copies the pre-relocated
 * UPL image and its FVs to fixed addresses, converts boot_params (e820) and
 * known platform facts into a HOB list, then jumps to the UPL entry point.
 */
#include <stdint.h>
#include "build/upl.h"
#include "icc.h"
#include "gpu.h"
#include "vram.h"
#include "display.h"
#include "../Ps4Pkg/Include/Ps4EarlyCon.h"
#include "../Ps4Pkg/Include/Guid/Ps4WarmReset.h"
#include "../Ps4Pkg/Include/Guid/Ps4HddKey.h"
#include "../Ps4Pkg/Include/Guid/Ps4GpuFw.h"

/* All symbols are local to this static image: avoid GOT indirection, which
 * would hold link-time (not load-time) addresses. */
#pragma GCC visibility push(hidden)

#include "sb.h"

/* ---------------- platform constants ---------------- */
uint64_t phase4_uart_base = 0xD0340000ULL; /* updated at kmain() for Baikal/Belize */
#define UART_BAUD   115200
#define ACPI_SCAN_LO 0xE0000UL
#define ACPI_SCAN_HI 0x100000UL

/* physical layout we choose (inside e820 RAM 0x700000-0x7efe7fff) */
#define UEFI_FV_ADDR 0x10100000ULL
#define BDS_FV_ADDR  0x10C00000ULL   /* uefi_fv may grow to 11 MiB (Setup font) */
#define HOB_ADDR     0x10D00000ULL
#define HOB_SIZE     0x00100000ULL

/* warm-reset area: pristine loader copy + boot_params, reserved for the OS */
#define WARM_BASE    0x0E000000ULL
#define WARM_SIZE    0x01000000ULL
#define WARM_BP_OFF  0x00F00000ULL
#define WARM_INFO_OFF 0x00F01000ULL
#define EfiReservedMemoryType 0
#define WARM_ECON_OFF 0x00F05000ULL   /* early display on/off from the cold boot's command line */
#define WARM_GPU_FW_OFF 0x00F10000ULL /* 8 GPU microcode blobs extracted by ps4-uefi.bin */
#define ECON_SAVE_MAGIC 0x314E4F4345345350ULL  /* "PS4ECON1" */
struct econ_save { uint64_t magic; uint32_t on; };

/* boot_params offsets */
#define BP_E820_ENTRIES 0x1e8
#define BP_E820_TABLE   0x2d0
#define BP_CMD_LINE_PTR 0x228
#define BP_EXT_CMD_LINE_PTR 0x0c8

#define rd8(p, o)  (*(volatile uint8_t  *)((uint8_t *)(p) + (o)))
#define rd32(p, o) (*(volatile uint32_t *)((uint8_t *)(p) + (o)))
#define rd64(p, o) (*(volatile uint64_t *)((uint8_t *)(p) + (o)))

extern const uint8_t upl_bin_start[], upl_bin_end[];
extern const uint8_t uefi_fv_start[], uefi_fv_end[];
extern const uint8_t bds_fv_start[], bds_fv_end[];
extern const uint8_t start32[];   /* start of our image */
extern const uint8_t _bss_end[];  /* end of our image incl. bss */

/* ---------------- paging: identity map 0..16GiB ---------------- */
#define MAP_GIB 16
static uint64_t pml4[512] __attribute__((aligned(4096)));
static uint64_t pdpt[512] __attribute__((aligned(4096)));
static uint64_t pd[MAP_GIB][512] __attribute__((aligned(4096)));

static void setup_paging(void)
{
	for (int i = 0; i < 512; i++)
		pml4[i] = pdpt[i] = 0;
	for (uint64_t g = 0; g < MAP_GIB; g++) {
		for (uint64_t j = 0; j < 512; j++) {
			uint64_t a = (g << 30) | (j << 21);
			uint64_t f = 0x83;
			if (a >= 0x80000000UL && a < 0x100000000UL)
				f |= 0x18; /* MMIO hole uncached */
			pd[g][j] = a | f;
		}
		pdpt[g] = (uint64_t)&pd[g][0] | 3;
	}
	pml4[0] = (uint64_t)&pdpt[0] | 3;
	__asm__ volatile("mov %0, %%cr3" : : "r"((uint64_t)&pml4[0]) : "memory");
}

/* ---------------- write-combining framebuffer ----------------
 * The kexec loader's MTRR makes the VRAM carve-out UC: drawing 1080p one
 * uncached store at a time takes seconds.  PAT entry 1 (PWT) becomes WC
 * (MTRR UC + PAT WC = WC) and the VRAM pages are mapped with PWT while phase4
 * runs; the PAT is put back before the UPL. */
static uint64_t pat_saved;

static void wrmsr64(uint32_t msr, uint64_t v)
{
	__asm__ volatile("wrmsr" : : "c"(msr), "a"((uint32_t)v), "d"((uint32_t)(v >> 32)));
}

static uint64_t rdmsr64(uint32_t msr)
{
	uint32_t lo, hi;
	__asm__ volatile("rdmsr" : "=a"(lo), "=d"(hi) : "c"(msr));
	return ((uint64_t)hi << 32) | lo;
}

static void pat_wc_setup(void)
{
	pat_saved = rdmsr64(0x277);
	__asm__ volatile("wbinvd" ::: "memory");
	wrmsr64(0x277, (pat_saved & ~0xFF00ULL) | 0x0100ULL);   /* PA1 = WC */
	/* the largest carve-out (4 GiB at 0x1_0000_0000): only the framebuffer is written through it */
	for (uint64_t a = 0x100000000ULL; a < 0x200000000ULL; a += 1ULL << 21)
		pd[a >> 30][(a >> 21) & 511] |= 0x08;              /* PWT -> PAT entry 1 */
	__asm__ volatile("mov %%cr3, %%rax; mov %%rax, %%cr3" ::: "rax", "memory");
}

static void pat_restore(void)
{
	__asm__ volatile("wbinvd" ::: "memory");
	wrmsr64(0x277, pat_saved);
}

/* ---------------- UART ---------------- */
static void uart_putc(char c)
{
	volatile uint32_t *u = (volatile uint32_t *)phase4_uart_base;
	for (int i = 0; i < 1000000; i++)
		if (u[5] & 0x20)
			break;
	u[0] = (uint8_t)c;
}

/* Early console: everything printed before the display is up waits in
 * econ_log and is drawn once it is (display.c); after that, straight to the
 * screen.  econ_on controls text only, independently of HDMI output. */
static char econ_log[48 * 1024];
static uint32_t econ_len;
static int econ_ready;
static int econ_on = 1; /* Buffer until the boot settings are available. */

static void econ_out(const char *s, unsigned long n)
{
	PS4_EARLY_CON *c = econ_ready ? Ps4EconActive() : 0;
	if (c) {
		Ps4EconWrite(c, s, n);
		return;
	}
	for (unsigned long i = 0; econ_on && i < n && econ_len < sizeof(econ_log); i++)
		econ_log[econ_len++] = s[i];
}

void puts_(const char *s)
{
	const char *b = s;
	for (; *s; s++) {
		if (*s == '\n')
			uart_putc('\r');
		uart_putc(*s);
	}
	econ_out(b, s - b);
}

static void hex(uint64_t v, int digits)
{
	char b[19];
	int n = 0;
	b[n++] = '0';
	b[n++] = 'x';
	for (int i = digits - 1; i >= 0 && n < 18; i--) {
		int d = (v >> (i * 4)) & 0xf;
		b[n++] = d < 10 ? '0' + d : 'a' + d - 10;
	}
	b[n] = 0;
	puts_(b);
}

void hexn(uint64_t v, int digits);
void kv(const char *k, uint64_t v)
{
	puts_(k);
	hex(v, 12);
	puts_("\n");
}

void hexn(uint64_t v, int digits)
{
	hex(v, digits);
}

static void copy(void *dst, const void *src, uint64_t n)
{
	uint8_t *d = dst;
	const uint8_t *s = src;
	if (d > s && d < s + n) {
		while (n--)
			d[n] = s[n];
	} else {
		for (uint64_t i = 0; i < n; i++)
			d[i] = s[i];
	}
}

static int kcmp(const char *s, const char *key)   /* 0 if s starts with key */
{
	for (; *key; s++, key++)
		if (*s != *key)
			return 1;
	return 0;
}

static void zero(void *dst, uint64_t n)
{
	uint8_t *d = dst;
	for (uint64_t i = 0; i < n; i++)
		d[i] = 0;
}

/* ---------------- HOB construction ---------------- */
#define HOB_HANDOFF        0x0001
#define HOB_MEM_ALLOC      0x0002
#define HOB_RESOURCE_DESC  0x0003
#define HOB_GUID_EXT       0x0004
#define HOB_CPU            0x0006
#define HOB_END            0xFFFF

#define RES_SYSTEM_MEMORY  0
#define RES_MMIO           1
#define RES_MEM_RESERVED   5

#define ATTR_PRESENT     0x00000001
#define ATTR_INITIALIZED 0x00000002
#define ATTR_TESTED      0x00000004
#define ATTR_UC          0x00000400
#define ATTR_WC          0x00000800
#define ATTR_WT          0x00001000
#define ATTR_WB          0x00002000

#define EfiBootServicesCode 3
#define EfiBootServicesData 4

static uint8_t *hob_cur;

static uint8_t *hob_new(uint16_t type, uint16_t len)
{
	uint8_t *h = hob_cur;
	len = (len + 7) & ~7;
	zero(h, len);
	*(uint16_t *)(h + 0) = type;
	*(uint16_t *)(h + 2) = len;
	hob_cur += len;
	return h;
}

static void hob_resource(uint32_t type, uint32_t attr, uint64_t base, uint64_t len)
{
	uint8_t *h = hob_new(HOB_RESOURCE_DESC, 48);
	*(uint32_t *)(h + 24) = type;
	*(uint32_t *)(h + 28) = attr;
	*(uint64_t *)(h + 32) = base;
	*(uint64_t *)(h + 40) = len;
}

static void hob_alloc(uint64_t base, uint64_t len, uint32_t memtype)
{
	uint8_t *h = hob_new(HOB_MEM_ALLOC, 48);
	/* Name GUID left zero */
	*(uint64_t *)(h + 24) = base;
	*(uint64_t *)(h + 32) = (len + 0xFFF) & ~0xFFFULL;
	*(uint32_t *)(h + 40) = memtype;
}

/* GUIDs as raw little-endian bytes (EFI_GUID in-memory layout) */
static const uint8_t guid_serial[16] = {
	0x0d, 0x19, 0x7e, 0xaa, 0x21, 0xbe, 0x09, 0x44,
	0x8e, 0x67, 0xa2, 0xcd, 0x0f, 0x61, 0xe1, 0x70 };
static const uint8_t guid_acpi[16] = {
	0x06, 0x95, 0x9a, 0x9f, 0x97, 0x55, 0x15, 0x45,
	0xba, 0xb6, 0x8b, 0xcd, 0xe7, 0x84, 0xba, 0x87 };
static const uint8_t guid_extra[16] = {
	0xf6, 0xba, 0xa5, 0x15, 0x91, 0x1c, 0x7d, 0x46,
	0x9d, 0xfb, 0x31, 0x9d, 0x17, 0x8d, 0x4b, 0xb4 };

static uint8_t *hob_guid(const uint8_t *guid, uint16_t datalen)
{
	uint8_t *h = hob_new(HOB_GUID_EXT, 24 + datalen);
	copy(h + 8, guid, 16);
	return h + 24;
}

static void put_upl_header(uint8_t *p, uint16_t len)
{
	p[0] = 1; /* Revision */
	p[1] = 0;
	*(uint16_t *)(p + 2) = len;
}

static uint64_t find_rsdp(void)
{
	for (uint64_t a = ACPI_SCAN_LO; a < ACPI_SCAN_HI; a += 16)
		if (rd32((void *)a, 0) == 0x20445352 && rd32((void *)a, 4) == 0x20525450)
			return a;
	return 0;
}

static uint8_t phys_addr_bits(void)
{
	uint32_t a, b, c, d;
	__asm__ volatile("cpuid" : "=a"(a), "=b"(b), "=c"(c), "=d"(d) : "a"(0x80000008));
	return a & 0xff;
}

typedef void (__attribute__((ms_abi)) *upl_entry_t)(void *hob_list);

/* Runtime (load-time) address of a symbol. The compiler may otherwise fold
 * "(uint64_t)&sym" into a link-time constant (this image is linked at 0 and
 * has no dynamic relocations), which silently breaks IDT/GDT pointers. */
#define RUNTIME_ADDR(sym) ({ uint64_t __a; \
	__asm__ volatile("lea %1, %0" : "=r"(__a) : "m"(*(const char *)(sym))); __a; })

/* ---------------- early exception catcher ---------------- */
extern void exc_stub_table_fill(uint64_t *out);
static uint64_t idt[256 * 2] __attribute__((aligned(16)));
extern void irq_drain_stub(void);
extern volatile uint32_t drained_irqs;

void exc_report(uint64_t *f)
{
	uint64_t cr2;
	__asm__ volatile("mov %%cr2, %0" : "=r"(cr2));
	puts_("\n!!!! CPU EXCEPTION (loader IDT) !!!!\n");
	kv("vector  = ", f[0]);
	kv("errcode = ", f[1]);
	kv("rip     = ", f[2]);
	kv("cs      = ", f[3]);
	kv("rflags  = ", f[4]);
	kv("rsp     = ", f[5]);
	kv("cr2     = ", cr2);
	if (f[2] >= UPL_BASE && f[2] < UPL_BASE + UPL_IMAGE_SIZE)
		kv("upl off = ", f[2] - UPL_BASE + 0x0);
	puts_("halting\n");
}

static void install_idt(void)
{
	uint64_t stubs[32];
	uint16_t cs;
	__asm__ volatile("mov %%cs, %0" : "=r"(cs));
	exc_stub_table_fill(stubs);
	for (int i = 0; i < 256; i++) {
		uint64_t drain = RUNTIME_ADDR(irq_drain_stub);
		uint64_t a = i < 32 ? stubs[i] : drain;
		idt[i * 2] = (a & 0xFFFF) | ((uint64_t)cs << 16) |
			     (0x8EULL << 40) | ((a >> 16 & 0xFFFF) << 48);
		idt[i * 2 + 1] = a >> 32;
	}
	struct __attribute__((packed)) { uint16_t lim; uint64_t base; } idtr = {
		sizeof(idt) - 1, RUNTIME_ADDR(idt) };
	__asm__ volatile("lidt %0" : : "m"(idtr));
}

/* Busy-wait heartbeat: if UPL hangs instead of faulting we can't tell, but a
 * fault at least shows up through the loader IDT installed above. */



/* one-shot: hex dump every ACPI table (for writing our own) */
static void dump_acpi_table(uint8_t *t)
{
	uint32_t len = rd32(t, 4);
	puts_("ACPIDUMP ");
	for (int i = 0; i < 4; i++) { char c[2] = { (char)t[i], 0 }; puts_(c); }
	puts_(" "); hex((uint64_t)t, 12); puts_(" "); hex(len, 8); puts_("\n");
	for (uint32_t o = 0; o < len; o += 32) {
		puts_("ACPIHEX "); hex(o, 4); puts_(" ");
		for (uint32_t i = o; i < o + 32 && i < len; i++)
			hex(t[i], 2);
		puts_("\n");
	}
}

static void dump_acpi(uint64_t rsdp)
{
	if (!rsdp || rd8((void *)rsdp, 15) < 2)
		return;
	uint8_t *xsdt = (uint8_t *)rd64((void *)rsdp, 24);
	uint32_t xlen = rd32(xsdt, 4);
	for (uint32_t off = 36; off + 8 <= xlen; off += 8) {
		uint8_t *t = (uint8_t *)rd64(xsdt, off);
		dump_acpi_table(t);
		if (rd32(t, 0) == 0x50434146) { /* FACP -> DSDT */
			uint64_t d = rd32(t, 40);
			if (rd32(t, 4) >= 148 && rd64(t, 140))
				d = rd64(t, 140);
			if (d)
				dump_acpi_table((uint8_t *)d);
		}
	}
}

/* Find IOAPICs via ACPI MADT and mask every redirection entry, printing
 * the unmasked ones (to learn which source owns the stale vector). */
static void mask_ioapics(void)
{
	uint64_t rsdp = 0;
	for (uint64_t a = ACPI_SCAN_LO; a < ACPI_SCAN_HI; a += 16)
		if (rd32((void *)a, 0) == 0x20445352 && rd32((void *)a, 4) == 0x20525450) {
			rsdp = a;
			break;
		}
	if (!rsdp || rd8((void *)rsdp, 15) < 2) {
		puts_("no XSDT, skip IOAPIC\n");
		return;
	}
	uint8_t *xsdt = (uint8_t *)rd64((void *)rsdp, 24);
	uint32_t xlen = rd32(xsdt, 4);
	for (uint32_t off = 36; off + 8 <= xlen; off += 8) {
		uint8_t *t = (uint8_t *)rd64(xsdt, off);
		if (rd32(t, 0) != 0x43495041) /* "APIC" */
			continue;
		uint32_t tlen = rd32(t, 4);
		for (uint32_t e = 44; e + 2 <= tlen; e += t[e + 1]) {
			if (t[e + 1] == 0)
				break;
			if (t[e] != 1) /* IOAPIC */
				continue;
			uint64_t base = rd32(t, e + 4);
			uint32_t gsi = rd32(t, e + 8);
			volatile uint32_t *sel = (volatile uint32_t *)base;
			volatile uint32_t *win = (volatile uint32_t *)(base + 0x10);
			*sel = 1;
			uint32_t n = ((*win >> 16) & 0xFF) + 1;
			kv("IOAPIC         = ", base);
			kv("  gsi base     = ", gsi);
			kv("  entries      = ", n);
			for (uint32_t i = 0; i < n; i++) {
				*sel = 0x10 + 2 * i;
				uint32_t lo = *win;
				if (!(lo & 0x10000)) {
					puts_("  pin "); hex(i, 2); puts_(" unmasked: ");
					hex(lo, 8);
					puts_((lo & 0x8000) ? " level" : " edge");
					puts_((lo & 0x4000) ? " remoteIRR\n" : "\n");
				}
				*sel = 0x10 + 2 * i;
				*win = lo | 0x10000;
			}
		}
	}
}

/* ---------------- quiesce interrupt sources left by the previous OS ---------------- */
static uint64_t rdmsr(uint32_t msr)
{
	uint32_t lo, hi;
	__asm__ volatile("rdmsr" : "=a"(lo), "=d"(hi) : "c"(msr));
	return ((uint64_t)hi << 32) | lo;
}

static inline void outb(uint16_t port, uint8_t v)
{
	__asm__ volatile("outb %0, %1" : : "a"(v), "Nd"(port));
}

static void quiesce_interrupts(void)
{
	/* 8259 PICs: remap to 0x20/0x28 (so any spurious hits a sane vector) and mask all */
	outb(0x20, 0x11); outb(0xA0, 0x11);
	outb(0x21, 0x20); outb(0xA1, 0x28);
	outb(0x21, 0x04); outb(0xA1, 0x02);
	outb(0x21, 0x01); outb(0xA1, 0x01);
	outb(0x21, 0xFF); outb(0xA1, 0xFF);

	mask_ioapics();

	/* Local APIC */
	uint64_t apic_base = rdmsr(0x1B);
	kv("IA32_APIC_BASE = ", apic_base);
	volatile uint32_t *lapic = (volatile uint32_t *)(apic_base & ~0xFFFULL);
	static const uint16_t lvt[] = { 0x320, 0x330, 0x340, 0x350, 0x360, 0x370 };
	static const char names[][8] = { "TIMER", "THERM", "PERF", "LINT0", "LINT1", "ERROR" };
	kv("LAPIC SVR      = ", lapic[0xF0 / 4]);
	kv("LAPIC TMR init = ", lapic[0x380 / 4]);
	kv("LAPIC TMR cur  = ", lapic[0x390 / 4]);
	for (int i = 0; i < 6; i++) {
		puts_("LVT "); puts_(names[i]); puts_(" = ");
		hex(lapic[lvt[i] / 4], 8); puts_("\n");
	}
	for (int i = 0; i < 8; i++) {
		uint32_t isr = lapic[(0x100 + i * 0x10) / 4], irr = lapic[(0x200 + i * 0x10) / 4];
		if (isr || irr) {
			puts_("ISR/IRR["); hex(i, 1); puts_("] = "); hex(isr, 8);
			puts_(" / "); hex(irr, 8); puts_("\n");
		}
	}
	lapic[0x380 / 4] = 0;                    /* stop timer */
	for (int i = 0; i < 6; i++)
		lapic[lvt[i] / 4] |= 0x10000;     /* mask every LVT */
	for (int i = 0; i < 64; i++)              /* retire anything in service */
		lapic[0xB0 / 4] = 0;
	/* Masking does not cancel what is already pending in IRR: let those
	 * arrive now on our IDT (EOI + iret) so UEFI's sti doesn't get them. */
	{
		uint64_t idtr[2] = {0, 0};
		__asm__ volatile("sidt %0" : "=m"(idtr));
		uint16_t cs;
		__asm__ volatile("mov %%cs, %0" : "=r"(cs));
		kv("idt base       = ", (idtr[0] >> 16) | (idtr[1] << 48));
		kv("idt limit      = ", idtr[0] & 0xFFFF);
		kv("cs             = ", cs);
		uint64_t *g = &idt[0x31 * 2];
		kv("idt[0x31].lo   = ", g[0]);
		kv("idt[0x31].hi   = ", g[1]);
		kv("irq_drain_stub = ", RUNTIME_ADDR(irq_drain_stub));
	}
	for (int round = 0; round < 4; round++) {
		puts_("S");
		__asm__ volatile("sti" ::: "memory");
		for (volatile int d = 0; d < 1000000; d++)
			;
		__asm__ volatile("cli" ::: "memory");
		puts_("C");
	}
	puts_("\n");
	kv("drained irqs   = ", drained_irqs);
	for (int i = 0; i < 8; i++) {
		uint32_t isr = lapic[(0x100 + i * 0x10) / 4], irr = lapic[(0x200 + i * 0x10) / 4];
		if (isr || irr) {
			puts_("still pending ISR/IRR["); hex(i, 1); puts_("] = "); hex(isr, 8);
			puts_(" / "); hex(irr, 8); puts_("\n");
		}
	}
	puts_("interrupts quiesced\n");
}

/* Warm re-entry: replace whatever the OS left on the screen with a notice.
 * The surface CRTC0 scans out is drawn on when it lies in the VRAM carve-out
 * (32 bpp); otherwise (e.g. an OS surface in GART memory) the CRTC is blanked. */
static uint32_t cfg_rd(int d, int f, int r);
static void warm_notice(uint64_t action)
{
	const uint64_t mmio = 0xE4800000ULL;
	volatile uint32_t *r = (volatile uint32_t *)mmio;
	static const char *const reboot[] = { "Warm rebooting...", "Restarting the PS4 UEFI. Please wait." };
	static const char *const off[] = { "Powering off...", "The PS4 turns off in a moment." };
	const char *const *lines = (action == PS4_WARM_ACTION_POWEROFF) ? off : reboot;

	if ((cfg_rd(1, 0, 0) & 0xFFFF) != 0x1002 || (cfg_rd(1, 0, 0x24) & ~0xFu) != mmio) {
		puts_("warm notice: GPU not at its usual BAR, skipped\n");
		return;
	}
	uint64_t fb_mc = (uint64_t)(r[0x0809] & 0xFFFF) << 24;          /* MC_VM_FB_LOCATION base */
	uint64_t fb_mc_top = ((uint64_t)(r[0x0809] >> 16) << 24) + (1ULL << 24);
	uint64_t fb_cpu = (uint64_t)r[0x081A] << 22;                      /* MC_VM_FB_OFFSET */
	uint64_t surf = ((uint64_t)r[0x1A07] << 32) | (r[0x1A04] & ~0xFFu);
	uint32_t w = r[0x1A0D], h = r[0x1A0E], pitch = r[0x1A06], ctl = r[0x1A01];
	int ok = fb_mc && fb_cpu && surf >= fb_mc && surf + (uint64_t)pitch * h * 4 <= fb_mc_top &&
		 (ctl & 3) == 2 && w >= 640 && w <= 4096 && h >= 480 && h <= 2160 && pitch >= w && pitch <= 8192;
	if (ok) {
		Ps4EconMessage(fb_cpu + (surf - fb_mc), w, h, pitch, lines, 2, 3);
		r[0x1B9D] = 0;                                            /* CRTC0_BLANK_CONTROL: show it */
		puts_("warm notice: drawn on the current surface\n");
	} else {
		r[0x1B9D] = 0x100;                                        /* CRTC_BLANK_DATA_EN: black */
		puts_("warm notice: OS surface outside VRAM, screen blanked\n");
	}
}

static const uint8_t guid_warm[16] = {
	0x8a, 0x2b, 0x1c, 0x6f, 0x3e, 0x4d, 0x9a, 0x4b,
	0x8e, 0x17, 0x2c, 0x5a, 0x91, 0x0d, 0x7e, 0x43 };


/* read-only dump of the AMD P-state configuration (family 16h / Jaguar) */
static void dump_pstates(void)
{
	uint64_t lim = rdmsr(0xC0010061), st = rdmsr(0xC0010063);

	kv("PstateCurLim   = ", lim);   /* [6:4] PstateMaxVal, [2:0] CurPstateLimit */
	kv("PstateStatus   = ", st);
	for (int i = 0; i < 8; i++) {
		uint64_t d = rdmsr(0xC0010064 + i);
		if (!(d >> 63))
			continue;                /* PstateEn */
		uint32_t fid = d & 0x3F, did = (d >> 6) & 0x7, vid = (d >> 9) & 0x7F;
		uint32_t mhz = (100 * (fid + 0x10)) >> did;
		puts_("P"); hexn(i, 1); puts_(": "); hexn(d, 16);
		puts_("  fid "); hexn(fid, 2); puts_(" did "); hexn(did, 1);
		puts_(" vid "); hexn(vid, 2); puts_(" -> ");
		hexn(mhz, 4); puts_(" MHz(hex)\n");
	}
}


/* ---- PCI BAR snapshot / restore across warm resets -------------------
 * UefiPayloadPkg trusts the BARs it finds (no re-enumeration).  An OS may
 * move them (Windows put one at 0xFDFFE00000, outside UEFI's mapping), so a
 * warm re-entry would fault.  Save bus 0's real functions on the cold boot
 * and put them back on every warm re-entry. */
#define WARM_PCI_OFF 0x00F02000ULL
struct pci_save { uint32_t magic, n; struct { uint8_t dev, fn, pad[2]; uint32_t r[10]; } f[64]; };
static inline void pci_outl(uint16_t p, uint32_t v) { __asm__ volatile("outl %0, %1" :: "a"(v), "Nd"(p)); }
static inline uint32_t pci_inl(uint16_t p) { uint32_t v; __asm__ volatile("inl %1, %0" : "=a"(v) : "Nd"(p)); return v; }
static uint32_t cfg_rd(int d, int f, int r) { pci_outl(0xCF8, 0x80000000u | (d << 11) | (f << 8) | r); return pci_inl(0xCFC); }
static void cfg_wr(int d, int f, int r, uint32_t v) { pci_outl(0xCF8, 0x80000000u | (d << 11) | (f << 8) | r); pci_outl(0xCFC, v); }
/* r[0] = command/status, r[1..6] = BAR0-5, r[7] = ROM, r[8] = cache/latency, r[9] = int line */
static const uint8_t pci_regs[10] = { 0x04, 0x10, 0x14, 0x18, 0x1c, 0x20, 0x24, 0x30, 0x0c, 0x3c };

static void pci_snapshot(struct pci_save *ps)
{
	ps->n = 0;
	for (int d = 0; d < 32; d++)
		for (int f = 0; f < 8 && ps->n < 64; f++) {
			uint32_t id = cfg_rd(d, f, 0);
			if ((id & 0xffff) == 0xffff || ((id & 0xffff) == 0x104d && d != 0x14))
				continue;
			ps->f[ps->n].dev = d; ps->f[ps->n].fn = f;
			for (int i = 0; i < 10; i++)
				ps->f[ps->n].r[i] = cfg_rd(d, f, pci_regs[i]);
			ps->n++;
		}
	ps->magic = 0x50434953; /* 'PCIS' */
	kv("pci snapshot   = ", ps->n);
}

static void pci_restore(struct pci_save *ps)
{
	if (ps->magic != 0x50434953)
		return;
	for (uint32_t k = 0; k < ps->n; k++) {
		int d = ps->f[k].dev, f = ps->f[k].fn;
		cfg_wr(d, f, 0x04, ps->f[k].r[0] & 0xfff8);   /* decode off while moving BARs */
		for (int i = 1; i < 10; i++)
			cfg_wr(d, f, pci_regs[i], ps->f[k].r[i]);
		cfg_wr(d, f, 0x04, ps->f[k].r[0] & 0xffff);
	}
	kv("pci restored   = ", ps->n);
}

/* Baikal: Windows can leave the shared USB/SATA function in a different
 * power state and leave command/ring DMA addresses pointing at the old OS.
 * Only run on an OS-requested warm reboot, not on a Setup reset or cold boot.
 * Standard PCI PM, xHCI and AHCI registers only; never issue disk commands.
 * Keep the old IOMMU mappings until the engines have stopped.
 */
static uint64_t warm_tsc(void)
{
	uint32_t lo, hi;
	__asm__ volatile("rdtsc" : "=a"(lo), "=d"(hi));
	return ((uint64_t)hi << 32) | lo;
}

static int warm_wait(volatile uint32_t *reg, uint32_t mask,
                     uint32_t wanted, uint32_t ms)
{
	uint64_t start = warm_tsc();
	do {
		uint32_t v = *reg;
		if (v == 0xffffffffu)
			return 0;
		if ((v & mask) == wanted)
			return 1;
		__asm__ volatile("pause");
	} while (warm_tsc() - start < (uint64_t)ms * 1600000ULL);
	return 0;
}

static void warm_delay(uint32_t ms)
{
	uint64_t start = warm_tsc();
	while (warm_tsc() - start < (uint64_t)ms * 1600000ULL)
		__asm__ volatile("pause");
}

static int baikal_warm_d0(void)
{
	if (cfg_rd(0x14, 7, 0) != 0x90de104du)
		return 0;
	if (!(cfg_rd(0x14, 7, 4) & (1u << 20)))
		return 1; /* no capability list */
	uint32_t cap = cfg_rd(0x14, 7, 0x34) & 0xfcu;
	for (unsigned i = 0; i < 48 && cap >= 0x40 && cap <= 0xf8; i++) {
		uint32_t head = cfg_rd(0x14, 7, cap);
		if (head == 0xffffffffu)
			return 0;
		if ((head & 0xffu) == 1) {
			uint32_t pm = cfg_rd(0x14, 7, cap + 4);
			if (pm == 0xffffffffu)
				return 0;
			kv("warm PMCSR before = ", pm & 0xffffu);
			/* Clear D-state and PME enable, do not write one to PME status. */
			pci_outl(0xcf8, 0x8000a700u | (cap + 4));
			uint16_t word = (uint16_t)(pm & ~0x8103u);
			__asm__ volatile("outw %0, %1" :: "a"(word), "Nd"((uint16_t)0xcfc));
			warm_delay(20);
			pm = cfg_rd(0x14, 7, cap + 4);
			kv("warm PMCSR after  = ", pm & 0xffffu);
			return pm != 0xffffffffu && (pm & 3) == 0;
		}
		uint32_t next = (head >> 8) & 0xfcu;
		if (!next)
			return 1;
		if (next == cap)
			return 0;
		cap = next;
	}
	return cap == 0;
}

static uint64_t baikal_warm_bar(unsigned reg)
{
	uint32_t lo = cfg_rd(0x14, 7, reg);
	if (lo == 0xffffffffu || (lo & 1))
		return 0;
	uint64_t base = lo & ~0xfULL;
	if ((lo & 6) == 4)
		base |= (uint64_t)cfg_rd(0x14, 7, reg + 4) << 32;
	/* Only the known low PCI MMIO aperture, with room for the controller. */
	return base >= 0x80000000ULL && base <= 0xffc00000ULL ? base : 0;
}

static int baikal_warm_xhci(uint64_t base)
{
	if (!base)
		return 0;
	uint32_t cap = *(volatile uint32_t *)(uintptr_t)base;
	unsigned len = cap & 0xff;
	unsigned version = cap >> 16;
	if (len < 0x20 || (len & 3) || version < 0x90 || version > 0x200)
		return 0;
	volatile uint32_t *op = (volatile uint32_t *)(uintptr_t)(base + len);
	if (op[0] == 0xffffffffu || op[1] == 0xffffffffu)
		return 0;
	/* Stop the old ring and interrupt generation, then reset only when halted. */
	op[0] &= ~0x0du; /* Run/Stop, INTE, HSEE */
	if (!warm_wait(op + 1, 1, 1, 1000))
		return 0;
	op[0] |= 2;
	return warm_wait(op, 2, 0, 2000) &&
	       warm_wait(op + 1, 0x800, 0, 2000);
}

static int baikal_warm_ahci(uint64_t base)
{
	if (!base)
		return 0;
	volatile uint32_t *h = (volatile uint32_t *)(uintptr_t)base;
	uint32_t cap = h[0], pi = h[3];
	if (cap == 0xffffffffu || pi == 0xffffffffu || !pi)
		return 0;
	h[1] &= ~2u; /* global interrupt enable off */
	for (unsigned p = 0; p < 32; p++) {
		if (!(pi & (1u << p)))
			continue;
		volatile uint32_t *port = h + (0x100 + p * 0x80) / 4;
		port[5] = 0; /* PxIE */
		/* Never abort an in-flight disk write. The OS should have drained
		 * its requests before reset. Fail closed if that did not happen. */
		if (!warm_wait(port + 0x38/4, 0xffffffffu, 0, 3000) ||
		    !warm_wait(port + 0x34/4, 0xffffffffu, 0, 3000))
			return 0;
		port[6] &= ~1u; /* ST */
		if (!warm_wait(port + 6, 1u << 15, 0, 1000))
			return 0;
		port[6] &= ~(1u << 4); /* FRE */
		if (!warm_wait(port + 6, 1u << 14, 0, 1000))
			return 0;
		port[4] = 0xffffffffu; /* PxIS W1C */
		port[0x30/4] = 0xffffffffu; /* PxSERR W1C */
	}
	h[2] = 0xffffffffu; /* global IS W1C */
	/* No HBA reset/COMRESET or ATA commands here. DXE owns link bring-up. */
	return 1;
}

static int baikal_warm_recover(void)
{
	if (cfg_rd(0x14, 7, 0) != 0x90de104du)
		return 0;
	uint64_t usb0 = baikal_warm_bar(0x10);
	uint64_t sata = baikal_warm_bar(0x18);
	uint64_t usb1 = baikal_warm_bar(0x20);
	kv("warm xHCI BAR0 = ", usb0);
	kv("warm AHCI BAR2 = ", sata);
	kv("warm xHCI BAR4 = ", usb1);
	/* Stop disk DMA first. If a second xHCI BAR is absent, skip it. */
	int disk_ok = baikal_warm_ahci(sata);
	int usb_ok = baikal_warm_xhci(usb0);
	int usb1_ok = !usb1 || baikal_warm_xhci(usb1);
	kv("warm AHCI stopped = ", disk_ok);
	kv("warm xHCI0 reset  = ", usb_ok);
	kv("warm xHCI1 reset  = ", usb1_ok);
	return disk_ok && usb_ok && usb1_ok;
}

/* ---- internal drive key ----------------------------------------------
 * The PS4 Linux loader appends a cpio (newc) archive with
 * key/eap_hdd_key.bin to the initramfs; PS4 Linux reads it as
 * /key/eap_hdd_key.bin.  Find that member in the ramdisk boot_params points
 * to.  The user's part of the ramdisk is usually compressed, so the archive
 * boundaries are unknown: look for a member header at every offset. */
#define BP_EXT_RAMDISK_IMAGE 0x0c0
#define BP_EXT_RAMDISK_SIZE  0x0c4
#define BP_RAMDISK_IMAGE     0x218
#define BP_RAMDISK_SIZE      0x21c
#define WARM_KEY_OFF 0x00F03000ULL
#define KEY_SAVE_MAGIC 0x59454b4444483453ULL   /* "S4HDDKEY" */
struct key_save { uint64_t magic; uint8_t key[PS4_HDD_KEY_SIZE]; };

static const uint8_t guid_hdd_key[16] = {
	0x41, 0x9c, 0x6d, 0x2f, 0x3a, 0x7b, 0x58, 0x4c,
	0x9e, 0x02, 0x6a, 0xd1, 0x45, 0xb8, 0x3c, 0x7f };

static int hex8(const uint8_t *p, uint32_t *out)
{
	uint32_t v = 0;
	for (int i = 0; i < 8; i++) {
		uint8_t c = p[i];
		if (c >= '0' && c <= '9') c -= '0';
		else if (c >= 'a' && c <= 'f') c -= 'a' - 10;
		else if (c >= 'A' && c <= 'F') c -= 'A' - 10;
		else return 0;
		v = (v << 4) | c;
	}
	*out = v;
	return 1;
}

static int find_hdd_key(void *bp, uint8_t *key)
{
	static const char want[16] = "eap_hdd_key.bin";   /* with its NUL */
	uint64_t rd = rd32(bp, BP_RAMDISK_IMAGE) | ((uint64_t)rd32(bp, BP_EXT_RAMDISK_IMAGE) << 32);
	uint64_t sz = rd32(bp, BP_RAMDISK_SIZE) | ((uint64_t)rd32(bp, BP_EXT_RAMDISK_SIZE) << 32);
	const uint8_t *p = (const uint8_t *)rd;

	kv("ramdisk        = ", rd);
	kv("ramdisk size   = ", sz);
	if (!rd || sz < 110 + 16 + PS4_HDD_KEY_SIZE || rd + sz > ((uint64_t)MAP_GIB << 30))
		return 0;
	for (uint64_t i = 0; i + 110 + 16 + PS4_HDD_KEY_SIZE <= sz; i++) {
		uint32_t fsz, nsz;
		if (p[i] != '0' || p[i + 1] != '7' || p[i + 2] != '0' || p[i + 3] != '7' ||
		    p[i + 4] != '0' || (p[i + 5] != '1' && p[i + 5] != '2'))
			continue;
		/* newc: magic, then 13 fields of 8 hex digits; 6 = file size, 11 = name size */
		if (!hex8(p + i + 6 + 6 * 8, &fsz) || !hex8(p + i + 6 + 11 * 8, &nsz))
			continue;
		if (fsz != PS4_HDD_KEY_SIZE || nsz < 16 || nsz > 64)
			continue;
		uint64_t data = i + ((110 + (uint64_t)nsz + 3) & ~3ULL);   /* name is padded to 4 from the header */
		if (data + PS4_HDD_KEY_SIZE > sz)
			continue;
		int same = 1;
		for (int k = 0; k < 16; k++)
			if (p[i + 110 + nsz - 16 + k] != (uint8_t)want[k])
				same = 0;
		if (!same)
			continue;
		copy(key, p + data, PS4_HDD_KEY_SIZE);
		kv("hdd key member = ", i);
		return 1;
	}
	return 0;
}

/* ---- GPU microcode blobs ----------------------------------------------
 * ps4-uefi.bin extracts the eight GPU microcode images (pfp, me, ce, mec,
 * mec2, rlc, sdma, sdma1) from Orbis into the initramfs cpio archive as
 * lib/firmware/amdgpu/{liverpool,gladius}_<name>.bin.  Copy them into the
 * warm-reset reserved area so they survive warm reboots and pass the store's
 * physical address to UEFI via PS4_GPU_FW_HOB. */
static const uint8_t guid_gpu_fw[16] = {
	0x52, 0x1f, 0x3a, 0x8d, 0x9e, 0x4c, 0xb1, 0x47,
	0xa3, 0x64, 0x19, 0x7e, 0x5c, 0x02, 0xb8, 0x41 };

static int memeq_ci(const uint8_t *a, const char *b, uint32_t n)
{
	for (uint32_t i = 0; i < n; i++)
		if (a[i] != (uint8_t)b[i])
			return 0;
	return 1;
}

static int extract_gpu_fw(void *bp, PS4_GPU_FW_STORE *store)
{
	static const char *const suffixes[PS4_GPU_FW_COUNT] = {
		"_pfp.bin", "_me.bin", "_ce.bin", "_mec.bin",
		"_mec2.bin", "_rlc.bin", "_sdma.bin", "_sdma1.bin"
	};
	static const uint32_t suffix_lens[PS4_GPU_FW_COUNT] = { 8, 7, 7, 8, 9, 8, 9, 10 };
	static const char prefix[20] = "lib/firmware/amdgpu/";
	uint64_t rd = rd32(bp, BP_RAMDISK_IMAGE) | ((uint64_t)rd32(bp, BP_EXT_RAMDISK_IMAGE) << 32);
	uint64_t sz = rd32(bp, BP_RAMDISK_SIZE) | ((uint64_t)rd32(bp, BP_EXT_RAMDISK_SIZE) << 32);
	const uint8_t *p = (const uint8_t *)rd;

	store->Magic = 0;
	store->Version = 0;
	store->TotalBytes = 0;
	for (uint32_t idx = 0; idx < PS4_GPU_FW_COUNT; idx++) {
		store->Entries[idx].Offset = 0;
		store->Entries[idx].Size = 0;
	}

	if (!rd || sz < 110 + 28 || rd + sz > ((uint64_t)MAP_GIB << 30))
		return 0;

	uint32_t cursor = (uint32_t)sizeof(PS4_GPU_FW_STORE);
	uint32_t found_mask = 0;

	for (uint64_t i = 0; i + 110 <= sz; i++) {
		uint32_t fsz, nsz;
		if (p[i] != '0' || p[i + 1] != '7' || p[i + 2] != '0' || p[i + 3] != '7' ||
		    p[i + 4] != '0' || (p[i + 5] != '1' && p[i + 5] != '2'))
			continue;
		if (!hex8(p + i + 6 + 6 * 8, &fsz) || !hex8(p + i + 6 + 11 * 8, &nsz))
			continue;
		if (nsz < 28 || nsz > 128 || fsz < 64 || fsz > 0x10000u)
			continue;
		uint64_t data = i + ((110 + (uint64_t)nsz + 3) & ~3ULL);
		if (data + fsz > sz)
			continue;
		const uint8_t *name = p + i + 110;
		if (name[nsz - 1] != 0 || !memeq_ci(name, prefix, 20))
			continue;
		for (uint32_t idx = 0; idx < PS4_GPU_FW_COUNT; idx++) {
			uint32_t sl = suffix_lens[idx];
			if (nsz < 20 + sl + 1)
				continue;
			if (!memeq_ci(name + nsz - 1 - sl, suffixes[idx], sl))
				continue;
			if (found_mask & (1u << idx))
				break;
			cursor = (cursor + 3u) & ~3u;
			if (cursor + fsz > PS4_GPU_FW_MAX_TOTAL)
				return 0;
			copy((uint8_t *)store + cursor, p + data, fsz);
			store->Entries[idx].Offset = cursor;
			store->Entries[idx].Size = fsz;
			cursor += fsz;
			found_mask |= (1u << idx);
			break;
		}
		if (found_mask == ((1u << PS4_GPU_FW_COUNT) - 1u))
			break;
	}

	if (found_mask != ((1u << PS4_GPU_FW_COUNT) - 1u))
		return 0;

	store->Magic = PS4_GPU_FW_MAGIC;
	store->Version = PS4_GPU_FW_VERSION;
	store->TotalBytes = cursor;
	return 1;
}

/* The image is linked at 0 and runs wherever the kexec thunk (or the warm
 * copy) put it: patch the pointers held in data (R_X86_64_RELATIVE, *P = B + A,
 * so doing it again after a warm copy is harmless). */
extern const uint8_t __rela_start[], __rela_end[];
static void self_relocate(void)
{
	uint64_t base = RUNTIME_ADDR(start32);
	const uint64_t *r = (const uint64_t *)RUNTIME_ADDR(__rela_start);
	const uint64_t *e = (const uint64_t *)RUNTIME_ADDR(__rela_end);
	for (; r + 3 <= e; r += 3)
		if ((r[1] & 0xffffffff) == 8 /* R_X86_64_RELATIVE */)
			*(uint64_t *)(base + r[0]) = base + r[2];
}

void kmain(void *bp, uint64_t magic, uint64_t action)
{
	self_relocate();
	int from_os = (action & PS4_WARM_FROM_OS) != 0;
	action &= 0xff;   /* upper bits: runtime flag and trampoline diagnostics */
	int warm = magic == PS4_WARM_MAGIC;
	setup_paging();
	phase4_uart_base = ps4_uart_base();
	install_idt();
	puts_("\n\n==== ps4-uefi phase4: UPL loader ====\n");
	if (ps4_is_baikal())
		puts_("southbridge: Baikal (UART/HPET/ICC via 00:14.4 BAR2)\n");
	pat_wc_setup();
	if (warm) {
		kv("warm re-entry, action = ", action);
		/* the OS's last picture would otherwise stay up until the display is set up again */
		int recover = from_os && action == PS4_WARM_ACTION_REBOOT && ps4_is_baikal();
		/* Return the shared function to D0 before restoring its BARs. */
		int d0_ok = !recover || baikal_warm_d0();
		pci_restore((struct pci_save *)(WARM_BASE + WARM_PCI_OFF));
		phase4_uart_base = ps4_uart_base();
		warm_notice(action);
		if (recover && (!d0_ok || !baikal_warm_recover())) {
			puts_("Baikal warm recovery failed; cold power cycle required\n");
			/* Do not reuse OS DMA memory after a failed engine stop. */
			for (;;)
				__asm__ volatile("cli; hlt");
		}
		if (action == PS4_WARM_ACTION_POWEROFF || action == PS4_WARM_ACTION_HARD_REBOOT) {
			icc_power(action == PS4_WARM_ACTION_HARD_REBOOT);
			for (;;)
				__asm__ volatile("cli; hlt");
		}
	}
	/* Warm: an OS ran.  Cold: Orbis' GPU state survives the kexec loader's
	 * partial reset (amdgpu then sees SDMA "illegal instruction" and fence
	 * timeouts).  Either way, bring the GPU / southbridge to a clean state;
	 * the display is reprogrammed from scratch by Ps4DisplayDxe (ATOM). */

	/* Save e820 before we start writing memory (boot_params lives low). */
	struct e820e e820[64];
	uint32_t n = rd8(bp, BP_E820_ENTRIES);
	if (n > 64)
		n = 64;
	for (uint32_t i = 0; i < n; i++) {
		uint8_t *e = (uint8_t *)bp + BP_E820_TABLE + i * 20;
		e820[i].a = rd64(e, 0);
		e820[i].s = rd64(e, 8);
		e820[i].t = rd32(e, 16);
	}

	uint64_t self_lo = (uint64_t)start32 & ~0xFFFULL;
	uint64_t self_hi = ((uint64_t)_bss_end + 0xFFF) & ~0xFFFULL;

	/* VRAM carve-out (vram.c): e820 hole, or ps4.vram= on the loader's
	 * command line.  Warm: the saved boot_params already hold the map this
	 * decision produced on the cold boot (the command line is gone). */
	uint64_t vram_mb;
	{
		char cl[256];
		cl[0] = 0;
		econ_on = 0; /* Only an explicit opt-in enables HDMI diagnostics. */
		if (!warm) {
			uint64_t cp = rd32(bp, BP_CMD_LINE_PTR) | ((uint64_t)rd32(bp, BP_EXT_CMD_LINE_PTR) << 32);
			if (cp && cp < ((uint64_t)MAP_GIB << 30)) {
				int i = 0;
				for (; i < 255 && ((const char *)cp)[i]; i++)
					cl[i] = ((const char *)cp)[i];
				cl[i] = 0;
			}
			puts_("cmdline        = "); puts_(cl); puts_("\n");
			/* 42EDK II early display setting */
			for (int i = 0; cl[i]; i++)
				if ((i == 0 || cl[i - 1] == ' ') && !kcmp(cl + i, "ps4.earlycon="))
					econ_on = cl[i + 13] == '1' && (!cl[i + 14] || cl[i + 14] == ' ');
		} else {
			struct econ_save *es = (struct econ_save *)(WARM_BASE + WARM_ECON_OFF);
			if (es->magic == ECON_SAVE_MAGIC)
				econ_on = es->on != 0;
		}
		if (!(self_lo < WARM_BASE + WARM_SIZE && self_hi > WARM_BASE)) {
			struct econ_save *es = (struct econ_save *)(WARM_BASE + WARM_ECON_OFF);
			es->magic = ECON_SAVE_MAGIC;
			es->on = econ_on;
		}
		/* UEFI Setup's "GPU memory": left in the warm area before the reset (Guid/Ps4WarmReset.h). */
		PS4_VRAM_REQUEST *vq = (PS4_VRAM_REQUEST *)(WARM_BASE + PS4_WARM_VRAM_OFF);
		uint64_t setup_mb = 0;
		if (warm && vq->Signature == PS4_VRAM_REQ_MAGIC)
			setup_mb = vq->RequestMb ? vq->RequestMb : vq->AutoMb;
		vram_mb = vram_decide(e820, &n, 64, cl, setup_mb, self_lo, self_hi);
		if (warm && vq->Signature == PS4_VRAM_REQ_MAGIC) {
			vq->AttemptMb = vq->RequestMb;
			vq->CurrentMb = (uint32_t)vram_mb;
		}
		/* the map the UPL / warm re-entry see is the adjusted one */
		*(volatile uint8_t *)((uint8_t *)bp + BP_E820_ENTRIES) = (uint8_t)n;
		for (uint32_t i = 0; i < n; i++) {
			uint8_t *e = (uint8_t *)bp + BP_E820_TABLE + i * 20;
			*(volatile uint64_t *)(e + 0) = e820[i].a;
			*(volatile uint64_t *)(e + 8) = e820[i].s;
			*(volatile uint32_t *)(e + 16) = e820[i].t;
		}
		for (uint32_t i = 0; i < n; i++) {
			puts_("e820 "); hex(e820[i].a, 10); puts_(" "); hex(e820[i].s, 10);
			puts_(" "); hex(e820[i].t, 1); puts_("\n");
		}
		if (vram_mb)
			vram_fix_mtrr(vram_mb, phys_addr_bits(), e820, n);
	}

	ps4_ioapic_probe();
	ps4_timer_probe();
	ps4_gpu_prepare(vram_mb);

	/* Early display: the whole HDMI bring-up here instead of in Ps4DisplayDxe,
	 * which takes the running output over (Ps4EarlyCon.h). */
	int display_page = !(PS4_EARLY_CON_PHYS + 4096 > self_lo && PS4_EARLY_CON_PHYS < self_hi);
	{
		PS4_EARLY_CON *con = (PS4_EARLY_CON *)PS4_EARLY_CON_PHYS;
		if (!display_page) {
			econ_on = 0;
			puts_("early display  = off (console page overlaps the loader)\n");
		} else {
			con->Signature = 0;
			con->Enabled = 0;
			const char *title = warm ? "ps4-uefi  -  phase4 early console (warm re-entry)"
						 : "ps4-uefi  -  phase4 early console";
			unsigned int up = ps4_display_early(con, econ_on ? title : 0);
			if (econ_on && con->Signature == PS4_EARLY_CON_SIGNATURE) {
				econ_ready = 1;
				/* the lines from before the display came up, then the rest live */
				uint32_t n = econ_len;
				econ_len = 0;
				Ps4EconWrite(con, "---- log from the start of phase4 ----\n", 40);
				Ps4EconWrite(con, econ_log, n);
				Ps4EconWrite(con, "---- (display up) ----\n", 23);
			}
			kv("early display  = ", up);
		}
	}

	{
		/* What did the previous owner program into the UART? */
		volatile uint32_t *u = (volatile uint32_t *)phase4_uart_base;
		uint32_t lcr = u[3] & 0xff, mcr = u[4] & 0xff, lsr = u[5] & 0xff;
		u[3] = lcr | 0x80;
		uint32_t dll = u[0] & 0xff, dlm = u[1] & 0xff;
		u[3] = lcr;
		kv("uart LCR       = ", lcr);
		kv("uart MCR       = ", mcr);
		kv("uart LSR       = ", lsr);
		kv("uart divisor   = ", (dlm << 8) | dll);
		puts_("(edk2 would program divisor 0x20 for 58.5MHz/115200)\n");
	}

	/* The same goes for the internal drive key in the ramdisk (never printed). */
	uint8_t hdd_key[PS4_HDD_KEY_SIZE];
	int have_key = warm ? 0 : find_hdd_key(bp, hdd_key);

	kv("loader image   = ", self_lo);
	kv("loader end     = ", self_hi);

	PS4_WARM_RESET_INFO *wi = (PS4_WARM_RESET_INFO *)(WARM_BASE + WARM_INFO_OFF);
	if (!warm) {
		if (self_hi - self_lo > WARM_BP_OFF || (self_lo < WARM_BASE + WARM_SIZE && self_hi > WARM_BASE)) {
			puts_("warm reset: loader does not fit / overlaps the warm area, disabled\n");
			wi = 0;
		} else {
			copy((void *)WARM_BASE, (void *)self_lo, self_hi - self_lo);
			copy((void *)(WARM_BASE + WARM_BP_OFF), bp, 4096);
			wi->Signature = PS4_WARM_MAGIC;
			wi->LoaderPhys = WARM_BASE;
			wi->LoaderSize = self_hi - self_lo;
			wi->EntryPhys = WARM_BASE + 0x200;
			wi->BootParamsPhys = WARM_BASE + WARM_BP_OFF;
			wi->AreaPhys = WARM_BASE;
			wi->AreaSize = WARM_SIZE;
			pci_snapshot((struct pci_save *)(WARM_BASE + WARM_PCI_OFF));
			kv("warm copy      = ", WARM_BASE);
		}
		/* GPU memory record for UEFI Setup: only with a warm path, and only when the MC is ours */
		PS4_VRAM_REQUEST *vq = (PS4_VRAM_REQUEST *)(WARM_BASE + PS4_WARM_VRAM_OFF);
		vq->Signature = (wi && vram_mb) ? PS4_VRAM_REQ_MAGIC : 0;
		vq->RequestMb = 0;
		vq->AttemptMb = 0;
		vq->CurrentMb = (uint32_t)vram_mb;
		vq->AutoMb = (uint32_t)vram_mb;
	}

	/* The ramdisk does not survive an OS: the key travels in the warm area. */
	if (wi) {
		struct key_save *ks = (struct key_save *)(WARM_BASE + WARM_KEY_OFF);
		if (warm) {
			if (ks->magic == KEY_SAVE_MAGIC) {
				copy(hdd_key, ks->key, PS4_HDD_KEY_SIZE);
				have_key = 1;
			}
		} else {
			ks->magic = have_key ? KEY_SAVE_MAGIC : 0;
			if (have_key)
				copy(ks->key, hdd_key, PS4_HDD_KEY_SIZE);
		}
	}
	puts_(have_key ? "hdd key        = from the loader\n" : "hdd key        = not provided by the loader\n");

	int have_gpu_fw = 0;
	PS4_GPU_FW_STORE *gpu_fw_store = wi ? (PS4_GPU_FW_STORE *)(WARM_BASE + WARM_GPU_FW_OFF) : 0;
	if (gpu_fw_store) {
		if (warm) {
			if (gpu_fw_store->Magic == PS4_GPU_FW_MAGIC &&
			    gpu_fw_store->Version == PS4_GPU_FW_VERSION &&
			    gpu_fw_store->TotalBytes >= sizeof(PS4_GPU_FW_STORE) &&
			    gpu_fw_store->TotalBytes <= PS4_GPU_FW_MAX_TOTAL)
				have_gpu_fw = 1;
		} else {
			have_gpu_fw = extract_gpu_fw(bp, gpu_fw_store);
		}
	}
	puts_(have_gpu_fw ? "gpu fw         = 8 blobs from loader\n" : "gpu fw         = not provided by the loader\n");

	uint64_t upl_sz = upl_bin_end - upl_bin_start;
	uint64_t ufv_sz = uefi_fv_end - uefi_fv_start;
	uint64_t bfv_sz = bds_fv_end - bds_fv_start;

	if (UEFI_FV_ADDR + ufv_sz > BDS_FV_ADDR || BDS_FV_ADDR + bfv_sz > HOB_ADDR ||
	    UPL_BASE + upl_sz > UEFI_FV_ADDR) {
		puts_("ERROR: UPL / FV larger than their slots, halting\n");
		kv("uefi_fv size   = ", ufv_sz);
		kv("bds_fv size    = ", bfv_sz);
		return;
	}

	if (self_hi > UPL_BASE && self_lo < HOB_ADDR + HOB_SIZE) {
		puts_("ERROR: loader overlaps UPL area, halting\n");
		return;
	}

	/* 1. place the payload pieces */
	copy((void *)UPL_BASE, upl_bin_start, upl_sz);
	copy((void *)UEFI_FV_ADDR, uefi_fv_start, ufv_sz);
	copy((void *)BDS_FV_ADDR, bds_fv_start, bfv_sz);
	kv("upl image      = ", UPL_BASE);
	kv("uefi_fv        = ", UEFI_FV_ADDR);
	kv("bds_fv         = ", BDS_FV_ADDR);
	kv("upl entry      = ", UPL_BASE + UPL_ENTRY_OFF);
	kv("upl_bin_start  = ", (uint64_t)upl_bin_start);
	{
		uint64_t sum = 0;
		const uint8_t *p = (const uint8_t *)UPL_BASE;
		for (uint64_t i = 0; i < upl_sz; i++)
			sum = sum * 31 + p[i];
		kv("upl checksum   = ", sum & 0xffffffffffffULL);
		kv("expected       = ", UPL_CHECKSUM & 0xffffffffffffULL);
		puts_("entry bytes    = ");
		for (int i = 0; i < 16; i++) {
			hex(p[UPL_ENTRY_OFF + i], 2);
			puts_(" ");
		}
		puts_("\n");
	}

	/* 2. build the HOB list */
	hob_cur = (uint8_t *)HOB_ADDR;
	uint8_t *phit = hob_new(HOB_HANDOFF, 56);
	*(uint32_t *)(phit + 8) = 9;  /* EFI_HOB_HANDOFF_TABLE_VERSION */
	*(uint32_t *)(phit + 12) = 0; /* BOOT_WITH_FULL_CONFIGURATION */
	*(uint64_t *)(phit + 16) = HOB_ADDR + HOB_SIZE; /* EfiMemoryTop */
	*(uint64_t *)(phit + 24) = HOB_ADDR;            /* EfiMemoryBottom */
	*(uint64_t *)(phit + 32) = HOB_ADDR + HOB_SIZE; /* EfiFreeMemoryTop */

	uint8_t *cpu = hob_new(HOB_CPU, 16);
	cpu[8] = phys_addr_bits();
	cpu[9] = 16;

	for (uint32_t i = 0; i < n; i++) {
		uint64_t a = e820[i].a, s = e820[i].s;
		if (e820[i].t == 1)
			hob_resource(RES_SYSTEM_MEMORY,
				     ATTR_PRESENT | ATTR_INITIALIZED | ATTR_TESTED |
				     ATTR_UC | ATTR_WC | ATTR_WT | ATTR_WB, a, s);
		else {
			/* as PSWloader: every non-RAM e820 range is reserved memory
			 * (PRESENT|UC, not INITIALIZED), so it shows up in the UEFI
			 * memory map as EfiReservedMemoryType instead of vanishing as
			 * GCD MMIO; the VRAM carve-out above 4 GiB also allows WC for
			 * the GOP framebuffer.  ACPI/NVS get exact allocation HOBs
			 * wherever they are. */
			if (a >= 0x80000000ULL && a < 0x100000000ULL)
				/* 2-4 GiB is the PCI host bridge aperture: must stay
				 * MMIO or PciHostBridgeDxe refuses the root bridge */
				hob_resource(RES_MMIO, ATTR_PRESENT | ATTR_INITIALIZED | ATTR_UC, a, s);
			else if (a >= 0x100000000ULL)
				/* VRAM carve-out (GOP framebuffer): keep it MMIO with
				 * UC|WC as before; as reserved memory the framebuffer
				 * shows stale-cache speckles (issue #11) */
				hob_resource(RES_MMIO, ATTR_PRESENT | ATTR_INITIALIZED | ATTR_UC | ATTR_WC, a, s);
			else
				hob_resource(RES_MEM_RESERVED,
					     ATTR_PRESENT | ATTR_UC | (a >= 0x100000000ULL ? ATTR_WC : 0), a, s);
			if (e820[i].t == 3 || e820[i].t == 4)
				hob_alloc(a, s, e820[i].t == 3 ? 9 /* EfiACPIReclaimMemory */
								: 10 /* EfiACPIMemoryNVS */);
		}
	}

	if (!warm)
		hob_alloc(self_lo, self_hi - self_lo, EfiBootServicesData);
	if (wi)
		hob_alloc(WARM_BASE, WARM_SIZE, EfiReservedMemoryType);
	if (display_page)
		hob_alloc(PS4_EARLY_CON_PHYS, 4096, EfiReservedMemoryType);
	hob_alloc(UPL_BASE, UPL_IMAGE_SIZE, EfiBootServicesCode);
	hob_alloc(UEFI_FV_ADDR, ufv_sz, EfiBootServicesData);
	hob_alloc(BDS_FV_ADDR, bfv_sz, EfiBootServicesData);

	/* serial port info: 18 bytes packed */
	uint8_t *sp = hob_guid(guid_serial, 18);
	put_upl_header(sp, 18);
	sp[4] = 1; /* UseMmio */
	sp[5] = 4; /* RegisterStride */
	*(uint32_t *)(sp + 6) = UART_BAUD;
	*(uint64_t *)(sp + 10) = phase4_uart_base;

	uint64_t rsdp = find_rsdp();
	kv("rsdp           = ", rsdp);
	if (rsdp && action == 0)
		dump_acpi(rsdp);
	if (rsdp) {
		uint8_t *ac = hob_guid(guid_acpi, 12);
		put_upl_header(ac, 12);
		*(uint64_t *)(ac + 4) = rsdp;
	}

	/* extra data: uefi_fv (must be entry 0), bds_fv */
	uint8_t *ex = hob_guid(guid_extra, 8 + 2 * 32);
	put_upl_header(ex, 8 + 2 * 32);
	*(uint32_t *)(ex + 4) = 2;
	copy(ex + 8, "uefi_fv", 8);
	*(uint64_t *)(ex + 8 + 16) = UEFI_FV_ADDR;
	*(uint64_t *)(ex + 8 + 24) = ufv_sz;
	copy(ex + 40, "bds_fv", 7);
	*(uint64_t *)(ex + 40 + 16) = BDS_FV_ADDR;
	*(uint64_t *)(ex + 40 + 24) = bfv_sz;

	if (wi) {
		uint8_t *wh = hob_guid(guid_warm, sizeof(PS4_WARM_RESET_INFO));
		copy(wh, wi, sizeof(PS4_WARM_RESET_INFO));
	}

	if (have_key) {
		uint8_t *kh = hob_guid(guid_hdd_key, sizeof(PS4_HDD_KEY_HOB));
		copy(kh, hdd_key, PS4_HDD_KEY_SIZE);
	}

	if (have_gpu_fw) {
		PS4_GPU_FW_HOB *gh = (PS4_GPU_FW_HOB *)hob_guid(guid_gpu_fw, sizeof(PS4_GPU_FW_HOB));
		gh->StorePhys = WARM_BASE + WARM_GPU_FW_OFF;
		gh->TotalBytes = gpu_fw_store->TotalBytes;
		gh->Reserved = 0;
	}

	uint8_t *end = hob_new(HOB_END, 8);
	*(uint64_t *)(phit + 40) = (uint64_t)hob_cur; /* EfiFreeMemoryBottom */
	*(uint64_t *)(phit + 48) = (uint64_t)end;     /* EfiEndOfHobList */
	kv("hob list       = ", HOB_ADDR);
	kv("hob end        = ", (uint64_t)hob_cur);

	/* The kexec stub leaves CR0.TS=1 (cr0=0x8004003b); the first SSE
	 * instruction in the payload (movaps in its prologue) would #NM.
	 * Clear TS/EM, set MP|NE so x87/SSE work like after a normal reset. */
	{
		uint64_t cr0;
		__asm__ volatile("mov %%cr0, %0" : "=r"(cr0));
		cr0 &= ~((1ULL << 3) | (1ULL << 2)); /* TS, EM */
		cr0 |= (1ULL << 1) | (1ULL << 5);    /* MP, NE */
		__asm__ volatile("mov %0, %%cr0" : : "r"(cr0));
		__asm__ volatile("fninit");
		kv("cr0 (fixed)    = ", cr0);
	}
	dump_pstates();
	quiesce_interrupts();
	__asm__ volatile("wbinvd" ::: "memory");
	puts_("jumping to Universal Payload...\n\n");
	pat_restore();

	upl_entry_t entry = (upl_entry_t)(UPL_BASE + UPL_ENTRY_OFF);
	entry((void *)HOB_ADDR);

	puts_("\nUPL returned?! halting\n");
}
