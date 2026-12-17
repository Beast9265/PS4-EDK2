/*
 * Minimal polling ICC client for the bare-metal loader (Belize southbridge).
 * Same protocol as Ps4Pkg/Library/Ps4IccLib (see its header for details).
 * Used for power-off / hard restart requested through the warm-reset path.
 */
#include <stdint.h>
#include "icc.h"

#pragma GCC visibility push(hidden)

void puts_(const char *s);
void kv(const char *k, uint64_t v);

#define ICC_REGS_OFF  0x184000
#define ICC_SPM_OFF   0x2c000
#define REG_DOORBELL  0x804
#define REG_STATUS    0x814
#define ST_MSG        0x01
#define ST_ACK        0x02
#define BUF_REQ       0x000
#define BUF_REP       0x800
#define BUF_FULL      0x7f0
#define BUF_EMPTY     0x7f4
#define HDR           12

static uint64_t regs, spm;

static inline void outl_(uint16_t p, uint32_t v) { __asm__ volatile("outl %0, %1" : : "a"(v), "Nd"(p)); }
static inline uint32_t inl_(uint16_t p) { uint32_t v; __asm__ volatile("inl %1, %0" : "=a"(v) : "Nd"(p)); return v; }
static uint32_t cfg(uint32_t dev, uint32_t fn, uint32_t off)
{
	outl_(0xCF8, 0x80000000u | (dev << 11) | (fn << 8) | (off & 0xFC));
	return inl_(0xCFC);
}
static inline uint32_t r32(uint64_t a) { return *(volatile uint32_t *)a; }
static inline void w32(uint64_t a, uint32_t v) { *(volatile uint32_t *)a = v; }
static inline void w8(uint64_t a, uint8_t v) { *(volatile uint8_t *)a = v; }

int icc_init(void)
{
	uint32_t glue = cfg(0x14, 4, 0x20) & ~0xFu, mem = cfg(0x14, 6, 0x24) & ~0xFu;
	if (!glue || !mem)
		return -1;
	regs = (uint64_t)glue + ICC_REGS_OFF;
	spm = (uint64_t)mem + ICC_SPM_OFF;
	return 0;
}

/* Send a request; give the controller up to ~1 s (it may power us off). */
int icc_send(uint8_t major, uint16_t minor, const uint8_t *data, uint16_t len)
{
	uint8_t h[HDR];
	uint16_t total = HDR + len < 0x20 ? 0x20 : HDR + len, sum = 0;
	static uint16_t cookie = 0x4000;

	if (!regs && icc_init())
		return -1;

	/* drop whatever the OS left in the reply buffer */
	if (r32(regs + REG_STATUS) & ST_MSG) {
		w32(regs + REG_STATUS, ST_MSG);
		w32(spm + BUF_REP + BUF_FULL, 0);
		w32(spm + BUF_REP + BUF_EMPTY, 1);
		w32(regs + REG_DOORBELL, ST_ACK);
	}
	for (int i = 0; i < 1000000 && !(r32(spm + BUF_REQ + BUF_EMPTY) == 1 && r32(spm + BUF_REQ + BUF_FULL) == 0); i++)
		;

	cookie++;
	h[0] = 0x42; h[1] = major; h[2] = minor & 0xff; h[3] = minor >> 8;
	h[4] = 0; h[5] = 0; h[6] = cookie & 0xff; h[7] = cookie >> 8;
	h[8] = total & 0xff; h[9] = total >> 8; h[10] = 0; h[11] = 0;
	for (int i = 0; i < HDR; i++) sum += h[i];
	for (int i = 0; i < len; i++) sum += data[i];
	h[10] = sum & 0xff; h[11] = sum >> 8;

	w32(spm + BUF_REQ + BUF_EMPTY, 0);
	for (int i = 0; i < HDR; i++) w8(spm + BUF_REQ + i, h[i]);
	for (int i = 0; i < len; i++) w8(spm + BUF_REQ + HDR + i, data[i]);
	for (int i = HDR + len; i < 0x20; i++) w8(spm + BUF_REQ + i, 0);
	w32(spm + BUF_REQ + BUF_FULL, 1);
	w32(regs + REG_DOORBELL, ST_MSG);
	return 0;
}

void icc_power(int restart)
{
	const uint8_t cmd[6] = { 0, (uint8_t)(restart ? 1 : 0), 2, 0, 1, 0 };

	puts_(restart ? "ICC: hard restart\n" : "ICC: power off\n");
	icc_send(0x04, 0x0001, cmd, sizeof(cmd));
}

void icc_led(uint8_t blue, uint8_t white, uint8_t orange)
{
	const uint8_t cmd[25] = {
		0x03, 0x01, 0x00, 0x00,
		0x10, 0x01, 0x02, blue,   0x05, 0x03, 0x00,
		0x11, 0x01, 0x02, white,  0x05, 0x03, 0x00,
		0x12, 0x01, 0x02, orange, 0x05, 0x03, 0x00
	};

	icc_send(0x09, 0x0020, cmd, sizeof(cmd));
}
