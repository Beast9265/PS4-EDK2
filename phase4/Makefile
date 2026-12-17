CC      := clang
LD      := ld.lld
OBJCOPY := llvm-objcopy
NM      := llvm-nm

UPL_ELF ?= ../edk2/Build/UefiPayloadPkgX64/UniversalPayload.elf
UPL_BASE := 0x10000000

CFLAGS  := --target=x86_64-unknown-none -ffreestanding -fno-builtin -nostdlib \
           -fPIE -fvisibility=hidden -mno-red-zone -mgeneral-regs-only \
           -fno-stack-protector -fno-asynchronous-unwind-tables \
           -O2 -Wall -Wextra

B := build

.DEFAULT_GOAL := all

# Display bring-up built from the EDK2 sources themselves (MdePkg headers, edk2shim.c for the libraries)
E   := ../edk2
P   := ../Ps4Pkg
EINC := -I$(E)/MdePkg/Include -I$(E)/MdePkg/Include/X64 -I$(E)/MdeModulePkg/Include \
        -I$(P)/Include -I$(P)/Include/AtomBios -I$(P)/Drivers/Ps4DisplayDxe -I.
ECFLAGS := $(CFLAGS) $(EINC) -DNO_MSABI_VA_FUNCS -fshort-wchar -Wno-unused-parameter -Wno-sign-compare \
           -Wno-unused-variable -Wno-unused-but-set-variable -Wno-unused-function -Wno-implicit-fallthrough \
           -Wno-missing-field-initializers -Wno-pointer-sign -Wno-incompatible-library-redeclaration
EDK_SRCS := $(P)/Drivers/Ps4DisplayDxe/AtomDisplay.c $(P)/Drivers/Ps4DisplayDxe/Dce8.c \
            $(P)/Drivers/Ps4DisplayDxe/Bridge.c $(P)/Drivers/Ps4DisplayDxe/Mn864729.c \
            $(P)/Library/AtomBiosLib/atom.c $(P)/Library/AtomBiosLib/AtomGlue.c \
            $(P)/Library/Mn864729Lib/Mn864729Lib.c $(P)/Library/Ps4IccLib/Ps4IccLib.c \
            display.c edk2shim.c
EDK_OBJS := $(patsubst %.c,$(B)/edk/%.o,$(notdir $(EDK_SRCS)))
vpath %.c $(sort $(dir $(EDK_SRCS)))

$(B)/edk/%.o: %.c display.h $(P)/Include/Ps4EarlyCon.h $(P)/Drivers/Ps4DisplayDxe/Ps4Display.h | $(B)
	@mkdir -p $(B)/edk
	$(CC) $(ECFLAGS) -c $< -o $@

$(B)/earlycon.o: $(P)/Library/Ps4EarlyConLib/EarlyCon.c $(P)/Include/Ps4EarlyCon.h $(P)/Include/Ps4EarlyConFont.h | $(B)
	$(CC) $(CFLAGS) -I$(P)/Include -c $< -o $@

all: $(B)/bzImage

$(B)/upl.h $(B)/upl.bin $(B)/uefi_fv.bin $(B)/bds_fv.bin: $(UPL_ELF) prep_upl.py
	python3 -I prep_upl.py $(UPL_ELF) $(UPL_BASE) $(B)

$(B)/main.o: main.c icc.h gpu.h vram.h display.h ../Ps4Pkg/Include/Ps4EarlyCon.h ../Ps4Pkg/Include/Guid/Ps4WarmReset.h $(B)/upl.h
	$(CC) $(CFLAGS) -c $< -o $@

$(B)/gpu.o: gpu.c gpu.h | $(B)
	$(CC) $(CFLAGS) -c $< -o $@

$(B)/vram.o: vram.c vram.h | $(B)
	$(CC) $(CFLAGS) -c $< -o $@

$(B)/icc.o: icc.c icc.h | $(B)
	$(CC) $(CFLAGS) -c $< -o $@

$(B)/entry.o: entry.S | $(B)
	$(CC) $(CFLAGS) -c $< -o $@

$(B)/blobs.o: blobs.S $(B)/upl.bin $(B)/uefi_fv.bin $(B)/bds_fv.bin
	$(CC) $(CFLAGS) -c $< -o $@

OBJS := $(B)/entry.o $(B)/main.o $(B)/blobs.o $(B)/icc.o $(B)/gpu.o $(B)/vram.o $(B)/earlycon.o $(EDK_OBJS)

$(B)/payload.elf: $(OBJS) link.ld
	$(LD) -T link.ld -nostdlib -pie --no-dynamic-linker -z notext -z norelro --hash-style=sysv -o $@ $(OBJS)

$(B)/payload.bin: $(B)/payload.elf
	$(OBJCOPY) -O binary $< $@

$(B)/bzImage: $(B)/payload.bin mkbzimage.py
	python3 -I mkbzimage.py $< 0x$$($(NM) $(B)/payload.elf | awk '$$3=="_bss_end"{print $$1}') $@

$(B):
	mkdir -p $@

clean:
	rm -rf $(B)

.PHONY: all clean
