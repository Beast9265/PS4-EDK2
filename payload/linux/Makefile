# ─────────────────────────────────────────────────────────────────────────────
# linux/Makefile — AIO-only PS4 Linux payload build system
#
# All legacy per-firmware targets (FIRMWARES / fwXXX/) have been removed.
# The sole shipped build product is the payload family in the payloads/
# directory. Shared kexec sources are built into kexec-build/.
#
# Supported VRAM sizes (MB):
#   SIZES_MB = 32 64 128 256 512 1024 2048 3072 4096
# ─────────────────────────────────────────────────────────────────────────────

SIZES_MB = 32 64 128 256 512 1024 2048 3072 4096

FIRMWARES = 505 672 700 750 800 850 900 903 960 \
            1000 1050 1100 1102 1150 1200 1250 1300 1302 1350 1352 1400 1402 1404

FW_DEFINE_505  = PS4_5_05
FW_DEFINE_672  = PS4_6_72
FW_DEFINE_700  = PS4_7_00
FW_DEFINE_750  = PS4_7_50
FW_DEFINE_800  = PS4_8_00
FW_DEFINE_850  = PS4_8_50
FW_DEFINE_900  = PS4_9_00
FW_DEFINE_903  = PS4_9_03
FW_DEFINE_960  = PS4_9_60
FW_DEFINE_1000 = PS4_10_00
FW_DEFINE_1050 = PS4_10_50
FW_DEFINE_1100 = PS4_11_00
FW_DEFINE_1102 = PS4_11_02
FW_DEFINE_1150 = PS4_11_50
FW_DEFINE_1200 = PS4_12_00
FW_DEFINE_1250 = PS4_12_50
FW_DEFINE_1300 = PS4_13_00
FW_DEFINE_1302 = PS4_13_02
FW_DEFINE_1350 = PS4_13_50
FW_DEFINE_1352 = PS4_13_52
FW_DEFINE_1400 = PS4_14_00
FW_DEFINE_1402 = PS4_14_02
FW_DEFINE_1404 = PS4_14_04

KEXEC_BUILD_DIR = kexec-build
KEXEC_COMMON_DIR = ps4-kexec-common
# KEXEC_HASH_MANIFEST = kexec-bin.sha256

fw_define = $(FW_DEFINE_$(1))

CC      = gcc
CFLAGS  = -isystem ../freebsd-headers \
          -nostdinc -nostdlib \
          -fno-stack-protector \
          -static -fPIE -ffreestanding
LDFLAGS = -Wl,-gc-sections

# ── kexec blob lists ──────────────────────────────────────────────────────────

KEXEC_BINS = $(foreach fw,$(FIRMWARES),$(KEXEC_BUILD_DIR)/$(fw)/kexec.bin)
# ── AIO target list ───────────────────────────────────────────────────────────

AIO_TARGETS = $(foreach sz,$(SIZES_MB), payloads/linux-$(sz)mb.bin)

# ── Top-level phony targets ───────────────────────────────────────────────────

.PHONY: all aio kexec-bins kexec-diff-check clean

all: aio

aio: $(AIO_TARGETS)

kexec-bins: $(KEXEC_BINS)

# ── Library ───────────────────────────────────────────────────────────────────

../lib/lib.a:
	cd ../lib && $(MAKE)

# ── Shared kexec builds ───────────────────────────────────────────────────────

$(KEXEC_BUILD_DIR)/%/kexec.bin:
	@mkdir -p $(dir $@)
	$(MAKE) -C $(KEXEC_COMMON_DIR) \
	    FW_DEFINE=$(call fw_define,$*) \
	    BUILD_DIR=$(abspath $(dir $@))

# ── ELF → BIN conversion ─────────────────────────────────────────────────────

%.bin: %.elf
	objcopy $< \
	    --only-section .text \
	    --only-section .data \
	    --only-section .bss \
	    --only-section .rodata \
	    -O binary $@

define make-aio-rules
payloads/linux-$(1)mb.elf: ../lib/lib.a main-aio.c fw_detect.c fw_offsets.h fw_detect.h sb_detect.h $(KEXEC_BINS)
	@mkdir -p payloads
	$(CC) $(CFLAGS) ../lib/lib.a \
	    -DVRAM_MB_DEFAULT=$(1) \
	    -DVRAM_MB_MIN=32 \
	    -DVRAM_MB_MAX=4096 \
	    main-aio.c fw_detect.c \
		sb_detect.h \
	    $(LDFLAGS) -o $$@
endef

$(foreach sz,$(SIZES_MB),$(eval $(call make-aio-rules,$(sz))))

# kexec-diff-check: kexec-bins
# 	@sha256sum -c $(KEXEC_HASH_MANIFEST)

# ── Clean ─────────────────────────────────────────────────────────────────────

clean:
	rm -rf payloads/ $(KEXEC_BUILD_DIR)/ $(KEXEC_UEFI_DIR)/
	cd ../lib/ && $(MAKE) clean

# ── ps4-uefi payload (see ../README.md) ──────────────────────────────────────
# kexec blobs built with -DPS4UEFI (no "PS4KEXEC" IVRS); phase4 embedded when
# PHASE4_BIN points at phase4/build/payload.bin.

KEXEC_UEFI_DIR  = kexec-build-uefi
KEXEC_UEFI_BINS = $(foreach fw,$(FIRMWARES),$(KEXEC_UEFI_DIR)/$(fw)/kexec.bin)
PHASE4_BIN     ?=
UEFI_EMBED      = $(if $(PHASE4_BIN),-DEMBED_PHASE4='"$(abspath $(PHASE4_BIN))"')

$(KEXEC_UEFI_DIR)/%/kexec.bin:
	@mkdir -p $(dir $@)
	$(MAKE) -C $(KEXEC_COMMON_DIR) \
	    FW_DEFINE=$(call fw_define,$*) EXTRA_CFLAGS=-DPS4UEFI \
	    BUILD_DIR=$(abspath $(dir $@))

payloads/ps4-uefi.elf: ../lib/lib.a main-uefi.c fw_detect.c fw_offsets.h fw_detect.h sb_detect.h $(KEXEC_UEFI_BINS) $(PHASE4_BIN)
	@mkdir -p payloads
	$(CC) $(CFLAGS) ../lib/lib.a -DVRAM_MB_DEFAULT=256 $(UEFI_EMBED) \
	    main-uefi.c fw_detect.c $(LDFLAGS) -o $@

uefi: payloads/ps4-uefi.bin
.PHONY: uefi
