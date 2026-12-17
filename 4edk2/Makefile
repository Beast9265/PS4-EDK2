# 4EDK2 - PS4 UEFI manager.  make -> IV0000-UEFI00004_00-4EDK2MANAGER0000.pkg
TITLE       := 42EDK II
VERSION     := 1.00
TITLE_ID    := UEFI00004
CONTENT_ID  := IV0000-UEFI00004_00-4EDK2MANAGER0000

TOOLCHAIN   ?= $(abspath ../tools/oo/OpenOrbis/PS4Toolchain)
BIN         := $(TOOLCHAIN)/bin/linux
COMMONDIR   := $(TOOLCHAIN)/samples/_common
INTDIR      := build
LIBS        := -lc -lkernel -lc++ -lSceVideoOut -lScePad -lSceUserService -lSceSysmodule -lSceNet -lSceSsl -lSceHttp -lSceKeyboard -lSceMouse -lSceAppContent -lSceSystemService -lSceCommonDialog -lSceMsgDialog
ASSETS      := assets/ps4-uefi.bin assets/fonts/NotoSansJP-Regular.otf assets/fonts/NotoSansJP-Medium.otf assets/fonts/LICENSE-OFL.txt assets/fonts/FluentIcons.ttf assets/fonts/LICENSE-FluentIcons.txt
LIBMODULES  := $(wildcard sce_module/*)
# PkgTool.Core (.NET) needs OpenSSL 1.1 and no ICU
export LD_LIBRARY_PATH := $(abspath ../tools/oo/ssl11)
export DOTNET_SYSTEM_GLOBALIZATION_INVARIANT := 1
export OO_PS4_TOOLCHAIN := $(TOOLCHAIN)

CFLAGS      := --target=x86_64-pc-freebsd12-elf -fPIC -funwind-tables -O2 -c -DAPP_VERSION='"$(VERSION)"' -isysroot $(TOOLCHAIN) -isystem $(TOOLCHAIN)/include
ifeq ($(REPEAT_UPDATE),1)
TEST_TAG    ?= update-test-1
CFLAGS      += -DREPEAT_UPDATE=1 -DTEST_TAG='"$(TEST_TAG)"'
endif
CXXFLAGS    := $(CFLAGS) -I$(INTDIR) -isystem $(TOOLCHAIN)/include/c++/v1
LDFLAGS     := -m elf_x86_64 -pie --script $(TOOLCHAIN)/link.x --eh-frame-hdr -L$(TOOLCHAIN)/lib $(LIBS) $(TOOLCHAIN)/lib/crt1.o
OBJS        := $(INTDIR)/manager.o $(addprefix $(INTDIR)/ed-,fe.o ge.o sc.o sha512.o verify.o) $(INTDIR)/app.o $(INTDIR)/core_common.o $(INTDIR)/core_orbis.o $(INTDIR)/update.o $(INTDIR)/sha256.o $(INTDIR)/ui.o $(INTDIR)/gfx.o
HEADERS     := $(wildcard src/*/*.h)

all: $(CONTENT_ID).pkg $(INTDIR)/42edk2.self

$(CONTENT_ID).pkg: pkg.gp4
	$(BIN)/PkgTool.Core pkg_build $< .

pkg.gp4: eboot.bin sce_sys/about/right.sprx sce_sys/param.sfo sce_sys/icon0.png $(LIBMODULES) $(ASSETS)
	$(BIN)/create-gp4 -out $@ --content-id=$(CONTENT_ID) --files "$^"

sce_sys/param.sfo: Makefile
	$(BIN)/PkgTool.Core sfo_new $@
	$(BIN)/PkgTool.Core sfo_setentry $@ APP_TYPE --type Integer --maxsize 4 --value 1
	$(BIN)/PkgTool.Core sfo_setentry $@ APP_VER --type Utf8 --maxsize 8 --value '$(VERSION)'
	$(BIN)/PkgTool.Core sfo_setentry $@ ATTRIBUTE --type Integer --maxsize 4 --value 0
	$(BIN)/PkgTool.Core sfo_setentry $@ CATEGORY --type Utf8 --maxsize 4 --value 'gd'
	$(BIN)/PkgTool.Core sfo_setentry $@ CONTENT_ID --type Utf8 --maxsize 48 --value '$(CONTENT_ID)'
	$(BIN)/PkgTool.Core sfo_setentry $@ DOWNLOAD_DATA_SIZE --type Integer --maxsize 4 --value 0
	$(BIN)/PkgTool.Core sfo_setentry $@ SYSTEM_VER --type Integer --maxsize 4 --value 0
	$(BIN)/PkgTool.Core sfo_setentry $@ TITLE --type Utf8 --maxsize 128 --value '$(TITLE)'
	$(BIN)/PkgTool.Core sfo_setentry $@ TITLE_ID --type Utf8 --maxsize 12 --value '$(TITLE_ID)'
	$(BIN)/PkgTool.Core sfo_setentry $@ VERSION --type Utf8 --maxsize 8 --value '$(VERSION)'

eboot.bin: $(INTDIR)/main.o $(OBJS)
	ld.lld $^ -o $(INTDIR)/4edk2.elf $(LDFLAGS)
	$(BIN)/create-fself -in=$(INTDIR)/4edk2.elf -out=$(INTDIR)/4edk2.oelf --eboot "eboot.bin" --paid 0x3800000000000011

$(INTDIR)/42edk2.self: $(INTDIR)/updated.o $(OBJS)
	ld.lld $^ -o $(INTDIR)/manager.elf $(LDFLAGS)
	$(BIN)/create-fself -in=$(INTDIR)/manager.elf -out=$(INTDIR)/manager.oelf --eboot "$@" --paid 0x3800000000000011

$(INTDIR)/updated.o: src/main.cpp $(HEADERS)
	@mkdir -p $(INTDIR)
	clang++ $(CXXFLAGS) -DUPDATED_MANAGER=1 -o $@ $<

$(INTDIR)/ed-%.o: src/vendor/ed25519/%.c
	@mkdir -p $(INTDIR)
	clang $(CFLAGS) -o $@ $<

$(INTDIR)/manager.o: $(INTDIR)/release_key.h
$(INTDIR)/release_key.h:
	@mkdir -p $(INTDIR)
	@umask 077; openssl genpkey -algorithm ED25519 -out $(INTDIR)/local.pem
	python3 tools/app_index.py public $(INTDIR)/local.pem $@

$(INTDIR)/sha256.o: src/vendor/sha256.c src/vendor/sha256.h
	@mkdir -p $(INTDIR)
	clang $(CFLAGS) -o $@ $<

$(INTDIR)/%.o: src/%.cpp $(HEADERS)
	@mkdir -p $(INTDIR)
	clang++ $(CXXFLAGS) -o $@ $<

$(INTDIR)/%.o: src/app/%.cpp $(HEADERS)
	@mkdir -p $(INTDIR)
	clang++ $(CXXFLAGS) -o $@ $<

$(INTDIR)/%.o: src/ui/%.cpp $(HEADERS)
	@mkdir -p $(INTDIR)
	clang++ $(CXXFLAGS) -o $@ $<

# fonts: Noto Sans CJK JP subset (SIL OFL 1.1), see tools/mkfont.sh
assets/fonts/%.otf:
	tools/mkfont.sh

preview:
	$(MAKE) -C host run

clean:
	rm -rf $(INTDIR) host/build *.pkg pkg.gp4 sce_sys/param.sfo eboot.bin
