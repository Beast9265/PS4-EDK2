/*
 * Runtime Southbridge detection (Aeolia / Belize / Baikal) for phase4.
 * Register layout verified against rmuxnet/linux ps4-southbridge-baikal.c
 * and ps4-southbridge.h.
 */
#ifndef PHASE4_SB_H
#define PHASE4_SB_H

#include <stdint.h>

#define PS4_PCI_DID_BAIKAL_PCIE   0x90DBu

#define PS4_BELIZE_UART_OFF       0x140000ULL
#define PS4_BELIZE_HPET_OFF       0x182000ULL
#define PS4_BELIZE_ICC_OFF        0x184000ULL

#define PS4_BAIKAL_UART_OFF       0x10E000ULL
#define PS4_BAIKAL_HPET_OFF       0x109000ULL
#define PS4_BAIKAL_ICC_OFF        0x107800ULL

#define PS4_ICC_SPM_OFF           0x02C000ULL

static inline uint32_t ps4_sb_cf8(uint32_t dev, uint32_t fn, uint32_t off)
{
	uint32_t v;
	uint32_t addr = 0x80000000u | (dev << 11) | (fn << 8) | (off & 0xFCu);
	__asm__ volatile("outl %0, %1" : : "a"(addr), "Nd"((uint16_t)0xCF8));
	__asm__ volatile("inl %1, %0" : "=a"(v) : "Nd"((uint16_t)0xCFC));
	return v;
}

static inline int ps4_is_baikal(void)
{
	uint32_t id = ps4_sb_cf8(0x14, 4, 0x00);
	return ((id & 0xFFFFu) == 0x104Du) && (((id >> 16) & 0xFFFFu) == PS4_PCI_DID_BAIKAL_PCIE);
}

static inline uint64_t ps4_sb_mmio_base(void)
{
	if (ps4_is_baikal()) {
		uint32_t b = ps4_sb_cf8(0x14, 4, 0x18) & ~0xFu; /* BAR2 */
		return b ? (uint64_t)b : 0xC8800000ULL;
	} else {
		uint32_t b = ps4_sb_cf8(0x14, 4, 0x20) & ~0xFu; /* BAR4 */
		return b ? (uint64_t)b : 0xD0200000ULL;
	}
}

static inline uint64_t ps4_uart_base(void)
{
	return ps4_sb_mmio_base() + (ps4_is_baikal() ? PS4_BAIKAL_UART_OFF : PS4_BELIZE_UART_OFF);
}

static inline uint64_t ps4_hpet_base(void)
{
	return ps4_sb_mmio_base() + (ps4_is_baikal() ? PS4_BAIKAL_HPET_OFF : PS4_BELIZE_HPET_OFF);
}

static inline uint64_t ps4_icc_regs_base(void)
{
	return ps4_sb_mmio_base() + (ps4_is_baikal() ? PS4_BAIKAL_ICC_OFF : PS4_BELIZE_ICC_OFF);
}

static inline uint64_t ps4_icc_spm_base(void)
{
	uint32_t mem = ps4_sb_cf8(0x14, 6, 0x24) & ~0xFu; /* BAR5 */
	return mem ? ((uint64_t)mem + PS4_ICC_SPM_OFF) : 0ULL;
}

#endif
