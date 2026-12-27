# THE WRLD OS build (Linux or WSL; see README "Building on Windows")
CC      ?= gcc
ifeq ($(origin CC),default)
CC      := gcc
endif
NASM    ?= nasm
# ARCH=x86_64 (default): the 64-bit edition, wrldos64.iso, with The WRLD Browser on WebKit
#                        (runs x64 Win32 programs and the Linux userland)
# ARCH=i686:             the 32-bit edition, wrldos32.iso (the browser's classic engine)
# make dual (or both):    wrldos.iso, one CD with both editions: the 64-bit one on processors
#                        that can run it (WebKit browser), else the 32-bit one
ARCH    ?= x86_64
ifeq ($(ARCH),x86_64)
ARCHFLAGS := -m64 -march=x86-64 -mno-red-zone -mcmodel=small
NASMFMT := elf64
BUILD   := build64
ISO     := wrldos64.iso
else ifeq ($(ARCH),i686)
ARCHFLAGS := -m32 -march=i586 -mtune=i686 -mno-sse -mno-mmx
NASMFMT := elf32
BUILD   := build
ISO     := wrldos32.iso
else
$(error ARCH must be i686 or x86_64)
endif
CFLAGS  := $(ARCHFLAGS) -ffreestanding -fno-pic -fno-pie -fno-stack-protector \
           -fno-asynchronous-unwind-tables -fno-builtin -O2 -g0 \
           -Wall -Wextra -Wno-unused-parameter -Wno-unused-function -Wno-missing-field-initializers \
           -Wno-sign-compare -Wno-misleading-indentation -std=gnu11 -Isrc/include $(EXTRA_CFLAGS)
LDFLAGS := $(firstword $(ARCHFLAGS)) -nostdlib -no-pie -static -T src/arch/$(ARCH)/linker.ld -Wl,--build-id=none -Wl,-z,noexecstack
# --no-warn-rwx-segments only exists in binutils 2.39+ (Ubuntu 22.04 ships 2.38)
LDFLAGS += $(shell $(CC) -Wl,--help 2>/dev/null | grep -q -- --no-warn-rwx-segments && echo -Wl,--no-warn-rwx-segments)

CSRC    := $(wildcard src/kernel/*.c src/gui/*.c src/wrldstyle/*.c src/wrldlogon/*.c src/apps/*.c src/apps/accessories/*.c src/apps/games/*.c src/apps/admin/*.c src/apps/moviemaker/*.c src/win32/*.c src/shell/*.c src/net/*.c src/linux/*.c src/usb/*.c)
# Mbed TLS 4.1 (TLS 1.3/1.2 for XplorerLite, wget and curl): the TLS library and
# TF-PSA-Crypto, built freestanding against the same C library shim as QuickJS,
# configured by third_party/mbedtls-config. src/tls/*.c is the glue.
MBED    := third_party/mbedtls
MBED_SRC := $(wildcard $(MBED)/library/*.c $(MBED)/tf-psa-crypto/core/*.c $(MBED)/tf-psa-crypto/drivers/builtin/src/*.c \
            $(MBED)/tf-psa-crypto/platform/*.c $(MBED)/tf-psa-crypto/utilities/*.c $(MBED)/tf-psa-crypto/extras/*.c)
# a TLS client only: no certificate/CSR writing, CRLs, PKCS#7, server side, session caches or sockets
MBED_UNUSED := x509_create x509_csr x509_crl x509write x509write_crt x509write_csr pkcs7 \
            ssl_cache ssl_cookie ssl_ticket ssl_tls12_server ssl_tls13_server net_sockets
MBED_SRC := $(filter-out $(patsubst %,$(MBED)/library/%.c,$(MBED_UNUSED)),$(MBED_SRC))
MBED_OBJ := $(patsubst $(MBED)/%.c,$(BUILD)/mbedtls/%.o,$(MBED_SRC)) $(patsubst src/tls/%.c,$(BUILD)/tls/%.o,$(wildcard src/tls/*.c))
MBED_CFLAGS = $(ARCHFLAGS) -ffreestanding -fno-pic -fno-pie -fno-stack-protector -fno-asynchronous-unwind-tables \
           -fno-builtin -O2 -g0 -nostdinc -isystem $(shell $(CC) $(firstword $(ARCHFLAGS)) -print-file-name=include) \
           -I$(QSHIM)/include -Ithird_party/mbedtls-config -I$(MBED)/include -I$(MBED)/library \
           -I$(MBED)/tf-psa-crypto/include -I$(MBED)/tf-psa-crypto/drivers/builtin/include -I$(MBED)/tf-psa-crypto/core \
           -I$(MBED)/tf-psa-crypto/dispatch -I$(MBED)/tf-psa-crypto/platform -I$(MBED)/tf-psa-crypto/utilities \
           -I$(MBED)/tf-psa-crypto/extras -I$(MBED)/tf-psa-crypto/drivers/builtin/src \
           -DMBEDTLS_CONFIG_FILE='"wrld_mbedtls_config.h"' -DTF_PSA_CRYPTO_CONFIG_FILE='"wrld_crypto_config.h"' -DNDEBUG \
           -U__unix__ -U__unix -Uunix -U__linux__ -U__linux -Ulinux -U__gnu_linux__
MBED_HDRS = $(wildcard third_party/mbedtls-config/*.h) $(QSHIM)/include/qjs_libc.h
# QuickJS (JavaScript for XplorerLite and the "js" command), built against
# a small C library shim; src/js/*.c is the glue and sees only the shim headers
QJS     := third_party/quickjs
QSHIM   := third_party/quickjs-shim
QJS_SRC := $(QJS)/quickjs.c $(QJS)/libregexp.c $(QJS)/libunicode.c $(QJS)/dtoa.c $(QSHIM)/libc.c $(QSHIM)/libm.c
QJS_OBJ := $(patsubst %.c,$(BUILD)/qjs/%.o,$(notdir $(QJS_SRC))) $(patsubst src/js/%.c,$(BUILD)/qjs/js_%.o,$(wildcard src/js/*.c))
QJS_CFLAGS := $(ARCHFLAGS) -ffreestanding -fno-pic -fno-pie -fno-stack-protector -fno-asynchronous-unwind-tables \
           -fno-builtin -O2 -g0 -nostdinc -isystem $(shell $(CC) $(firstword $(ARCHFLAGS)) -print-file-name=include) \
           -I$(QSHIM)/include -I$(QJS) -Isrc/js -D__DJGPP=1 -D__STDC_NO_ATOMICS__=1 -DNDEBUG -D_GNU_SOURCE -w
# Lexbor 3.0 (HTML5 parser and CSS selector parser for XplorerLite), built against
# the same C library shim; src/lexbor/*.c is the glue and sees only plain C types
LXB     := third_party/lexbor
LXB_SRC := $(shell find $(LXB)/source -name '*.c')
LXB_OBJ := $(patsubst $(LXB)/source/%.c,$(BUILD)/lexbor/%.o,$(LXB_SRC)) $(patsubst src/lexbor/%.c,$(BUILD)/lexglue/%.o,$(wildcard src/lexbor/*.c))
LXB_CFLAGS = $(ARCHFLAGS) -ffreestanding -fno-pic -fno-pie -fno-stack-protector -fno-asynchronous-unwind-tables \
           -fno-builtin -O2 -g0 -nostdinc -isystem $(shell $(CC) $(firstword $(ARCHFLAGS)) -print-file-name=include) \
           -I$(QSHIM)/include -I$(LXB)/source -DLEXBOR_STATIC -DNDEBUG
# Media codecs. Movie Maker uses MiniH264/MiniMP4, Shine MP3 and Xiph
# libogg/libvorbis for real exports. Media Player additionally uses h264bsd
# and Helix AAC for native MP4 (H.264/AAC) playback.
MP3_OBJ := $(patsubst src/media/%.c,$(BUILD)/media/%.o,$(wildcard src/media/*.c))
CODEC_SHIM_CFLAGS = $(filter-out -DLEXBOR_STATIC,$(LXB_CFLAGS)) -U__unix__ -U__unix -Uunix -U__linux__ -U__linux -Ulinux -U__gnu_linux__ -DSHINE_NO_ENVIRONMENT -Ithird_party/oggvorbis/include -Ithird_party/oggvorbis/lib -Ithird_party/shine
SHINE_SRC := $(wildcard third_party/shine/*.c)
VORBIS_SRC := third_party/oggvorbis/lib/bitwise.c third_party/oggvorbis/lib/framing.c \
              third_party/oggvorbis/lib/mdct.c third_party/oggvorbis/lib/smallft.c \
              third_party/oggvorbis/lib/block.c third_party/oggvorbis/lib/envelope.c \
              third_party/oggvorbis/lib/window.c third_party/oggvorbis/lib/lsp.c \
              third_party/oggvorbis/lib/lpc.c third_party/oggvorbis/lib/analysis.c \
              third_party/oggvorbis/lib/synthesis.c third_party/oggvorbis/lib/psy.c \
              third_party/oggvorbis/lib/info.c third_party/oggvorbis/lib/floor1.c \
              third_party/oggvorbis/lib/floor0.c third_party/oggvorbis/lib/res0.c \
              third_party/oggvorbis/lib/mapping0.c third_party/oggvorbis/lib/registry.c \
              third_party/oggvorbis/lib/codebook.c third_party/oggvorbis/lib/sharedbook.c \
              third_party/oggvorbis/lib/lookup.c third_party/oggvorbis/lib/bitrate.c \
              third_party/oggvorbis/lib/vorbisenc.c
H264BSD_SRC := $(wildcard third_party/h264bsd/*.c)
HELIXAAC_SRC := $(wildcard third_party/helix-aac/*.c)
CODEC_OBJ := $(patsubst third_party/shine/%.c,$(BUILD)/shine/%.o,$(SHINE_SRC)) \
             $(patsubst third_party/oggvorbis/lib/%.c,$(BUILD)/vorbis/%.o,$(VORBIS_SRC)) \
             $(patsubst third_party/h264bsd/%.c,$(BUILD)/h264bsd/%.o,$(H264BSD_SRC)) \
             $(patsubst third_party/helix-aac/%.c,$(BUILD)/helix-aac/%.o,$(HELIXAAC_SRC))
# Decompression for Linux software packages (.deb, .rpm): XZ Embedded (xz) and the zstd
# reference decoder, built against the same C library shim; src/pkg/*.c is the glue
XZE     := third_party/xz-embedded
ZSTDD   := third_party/zstd-dec
PKG_OBJ := $(patsubst src/pkg/%.c,$(BUILD)/pkg/%.o,$(wildcard src/pkg/*.c)) \
           $(patsubst $(XZE)/%.c,$(BUILD)/xz/%.o,$(wildcard $(XZE)/xz_*.c)) $(BUILD)/zstd/zstd_decompress.o
PKG_CFLAGS = $(filter-out -DLEXBOR_STATIC,$(LXB_CFLAGS)) -I$(XZE) -I$(ZSTDD) -DXZ_USE_CRC64 -DXZ_DEC_X86 -DXZ_DEC_CONCATENATED
ASRC    := $(wildcard src/kernel/*.asm src/arch/$(ARCH)/*.asm)
OBJS    := $(patsubst src/%.c,$(BUILD)/%.o,$(CSRC)) $(patsubst src/%.asm,$(BUILD)/%.o,$(ASRC)) $(MBED_OBJ) $(QJS_OBJ) $(LXB_OBJ) $(MP3_OBJ) $(PKG_OBJ) $(CODEC_OBJ)
KERNEL  := $(BUILD)/wrld.elf
# the kernel that ships (ISO, Setup): without symbols and debug information, which GRUB would
# otherwise load into memory too (build/wrld.elf keeps them for debugging)
KERNEL_SHIP := $(BUILD)/wrld-ship.elf
# The kernel's Rust part (rust/, README "Rust in the kernel"): a no_std static library from
# cargo, for the edition's target. The 32-bit edition uses i586-unknown-linux-gnu only for its
# prebuilt core/alloc (Pentium code, x87); install both with `rustup target add`.
CARGO   ?= cargo
ifeq ($(ARCH),x86_64)
RUST_TARGET := x86_64-unknown-none
else
RUST_TARGET := i586-unknown-linux-gnu
endif
RUST_LIB := $(BUILD)/rust/$(RUST_TARGET)/release/libwrldrs.a
RUST_SRC := rust/Cargo.toml $(wildcard rust/src/*.rs rust/src/*/*.rs rust/src/*/*/*.rs)
MINGW   := i686-w64-mingw32-gcc
# The 32-bit kernel enables x87, not SSE. Use an x87-compatible MinGW CRT too;
# per-source flags cannot remove SSE2 already built into a toolchain's startup.
MINGW32_SHADER_FLAGS ?= -march=i686 -mno-sse -mno-mmx -mfpmath=387
SAMPLES := $(filter-out samples/mathlib.c,$(wildcard samples/*.c))
SAMPLE_EXES := $(patsubst samples/%.c,rootfs/Samples/%.exe,$(SAMPLES))
MINGW64 := x86_64-w64-mingw32-gcc
SAMPLE_EXES64 := $(patsubst samples/%.c,rootfs64/Samples/%.exe,$(SAMPLES))

# GRUB is retained only as an optional fallback image (wrldos-grub.iso) and
# for NTFS installations (Limine reads FAT12/16/32 and ISO9660 only). The
# default build does not require any GRUB packages.
GRUBDIR ?= $(firstword $(wildcard /usr/lib/grub/i386-pc /usr/lib/grub2/i386-pc /usr/share/grub/i386-pc) /usr/lib/grub/i386-pc)
GRUBEFIDIR ?= $(firstword $(wildcard /usr/lib/grub/x86_64-efi /usr/lib/grub2/x86_64-efi /usr/share/grub/x86_64-efi) /usr/lib/grub/x86_64-efi)
# 32-bit UEFI (Bay Trail tablets and 2-in-1s, early Intel Macs): optional, used when installed
GRUBIA32DIR ?= $(firstword $(wildcard /usr/lib/grub/i386-efi /usr/lib/grub2/i386-efi /usr/share/grub/i386-efi))
SYS     := $(BUILD)/sys
EFI_IA32 = $(if $(wildcard $(GRUBIA32DIR)/kernel.img),$(SYS)/boot/grub/BOOTIA32.EFI)
GRUB_MKRESCUE ?= $(firstword $(shell command -v grub-mkrescue grub2-mkrescue 2>/dev/null) grub-mkrescue)
GRUB_MKIMAGE  ?= $(firstword $(shell command -v grub-mkimage grub2-mkimage 2>/dev/null) grub-mkimage)
GRUB_MODS := biosdisk part_msdos part_gpt fat ntfs multiboot multiboot2 normal configfile boot vbe vga video_bochs video_cirrus echo test
# Modules carried inside the ISO's BIOS and EFI core images, so the menu can
# use them before it has read anything from the disc.
GRUB_ISO_MODS := all_video part_msdos part_gpt fat ntfs iso9660 multiboot multiboot2 normal configfile search echo test gfxterm
# A standalone UEFI loader for installed systems: it carries the commands it
# needs, so Setup only has to copy one file to the EFI System Partition.
GRUB_EFI_MODS := part_msdos part_gpt fat ntfs multiboot2 normal configfile boot \
                 all_video acpi echo test search search_fs_file search_label
CORES   := $(foreach n,1 2 3 4,$(SYS)/boot/grub/core$(n).img)
# Stage the GRUB fallback files only when the GRUB tools are installed. This
# keeps `make` (Limine) independent of GRUB while release builds still carry
# the NTFS fallback.
GRUB_HAVE := $(if $(and $(wildcard $(GRUBDIR)/boot.img),$(wildcard $(GRUBEFIDIR)/kernel.img),$(shell command -v $(GRUB_MKIMAGE) >/dev/null 2>&1 && echo y)),y,)
GRUB_STAGE := $(if $(GRUB_HAVE),$(SYS)/boot/grub/boot.img $(SYS)/boot/grub/BOOTX64.EFI $(EFI_IA32) $(CORES),)
DISK    := $(if $(filter x86_64,$(ARCH)),disk64.img,disk.img)
DISK_MB := 512
# Host sound output: PulseAudio/PipeWire when a server is running (desktop Linux, WSLg),
# otherwise silent. Override with e.g. "make run AUDIO=alsa" or "AUDIO=sdl".
AUDIO   ?= $(shell if command -v pactl >/dev/null 2>&1 && pactl info >/dev/null 2>&1; then echo pa; \
             elif [ -n "$$PULSE_SERVER" ] || [ -S "$${XDG_RUNTIME_DIR:-/nonexistent}/pulse/native" ]; then echo pa; else echo none; fi)
# Emulated hardware: SOUND=hda (Intel HD Audio), ich9, ac97, es1370 or sb16; VGA=std (Bochs/BGA), vmware (SVGA II) or virtio (VirtIO GPU 2D)
SOUND   ?= hda
VGA     ?= std
SOUND_DEV_hda  := -device intel-hda -device hda-output,audiodev=snd0
SOUND_DEV_ac97 := -device AC97,audiodev=snd0
SOUND_DEV_es1370 := -device ES1370,audiodev=snd0
SOUND_DEV_sb16 := -device sb16,audiodev=snd0
SOUND_DEV_ich9 := -device ich9-intel-hda -device hda-output,audiodev=snd0
QEMU_BIN := $(if $(filter x86_64,$(ARCH)),qemu-system-x86_64,qemu-system-i386)
QEMU    := $(QEMU_BIN) -m 256 -vga $(VGA) -serial stdio -nic user,model=e1000 \
           -audiodev $(AUDIO),id=snd0 $(SOUND_DEV_$(SOUND)) -machine pcspk-audiodev=snd0

.PHONY: all both classic dual limine-test iso run run-headless run-install run-disk disk clean samples dmg assets check-tools check-all check-hid check-wmm check-audio check-hda check-acpi check-animations check-composite check-shaders check-intel check-nouveau check-amd check-gsp check-modeset check-disk check-storage check-rtl8169 check-basic-display bench-shaders check-display bench-display shader-fixtures validate FORCE rust-test

# ---- toolchain check: fail early with a useful message ----
UNAME := $(shell uname -s 2>/dev/null)
GOALS := $(if $(MAKECMDGOALS),$(MAKECMDGOALS),all)
ifneq ($(filter-out clean check-tools check-all check-hid check-wmm check-audio check-hda check-acpi check-animations check-composite check-shaders check-intel check-nouveau check-amd check-gsp check-modeset check-disk check-storage check-rtl8169 check-basic-display bench-shaders check-display bench-display shader-fixtures validate,$(GOALS)),)
ifneq ($(findstring MINGW,$(UNAME))$(findstring MSYS,$(UNAME))$(findstring CYGWIN,$(UNAME)),)
$(error This is $(UNAME) (MSYS2/Cygwin). Its gcc makes Windows PE files, not the ELF kernels THE WRLD OS needs. Build inside WSL instead - see README.md, section "Building on Windows")
endif
MISSING := $(strip $(foreach t,$(NASM) $(CC) xorriso python3 curl sha256sum,$(if $(shell command -v $(t) 2>/dev/null),,$(t))))
ifneq ($(MISSING),)
$(error Missing build tools: $(MISSING). On Debian/Ubuntu/WSL run: sudo apt install build-essential gcc-multilib nasm xorriso mtools python3 curl qemu-system-x86)
endif
endif

all: $(ISO)

# the 64-bit edition with the browser's classic engine instead of WPE/WebKit (smaller)
classic:
	$(MAKE) ARCH=x86_64 CLASSIC=1

# both editions (single-edition Limine images and the dual-edition Limine ISO)
both:
	$(MAKE) ARCH=i686
	$(MAKE) ARCH=x86_64
	$(MAKE) ARCH=i686 limine-test

# Limine: the default boot loader for both single-edition ISOs, the dual ISO
# and the installed system. Pin the release and verify the official archive so
# the bootloader download is reproducible.
LIMINE_VERSION := 12.11.3
LIMINE_SHA256 := 1bd3116e73f58024abd4b288e6045aa5b2b74a3be5326820c7b06a0a9a6d30e6
LIMINE_ARCHIVE := $(BUILD)/limine-binary.tar.gz
LIMINE_DIR := $(BUILD)/limine-binary
LIMINE_READY := $(LIMINE_DIR)/.ready
LIMINE_ISO_DIR := $(BUILD)/limineiso
LIMINE_ISO_CONF := $(if $(filter x86_64,$(ARCH)),limine/limine-64.conf,limine/limine-32.conf)
LIMINE_STAGE := $(SYS)/boot/limine/limine-bios.sys $(SYS)/boot/limine/limine-hdd.bin \
                $(SYS)/boot/limine/BOOTX64.EFI $(SYS)/boot/limine/BOOTIA32.EFI
$(LIMINE_ARCHIVE):
	@mkdir -p $(dir $@)
	rm -f $@.tmp
	curl -fL --retry 3 -o $@.tmp https://github.com/Limine-Bootloader/Limine/releases/download/v$(LIMINE_VERSION)/limine-binary.tar.gz
	echo "$(LIMINE_SHA256)  $@.tmp" | sha256sum -c -
	mv $@.tmp $@
$(LIMINE_READY): $(LIMINE_ARCHIVE)
	rm -rf $(LIMINE_DIR)
	gunzip < $< | tar -xf - -C $(BUILD)
	$(MAKE) -C $(LIMINE_DIR) CC="$(CC)"
	touch $@

# Build the dual-edition staging folder used by wrldos.iso (Limine) and the
# optional wrldos-grub.iso fallback. The 32-bit edition is built here; the
# 64-bit one must already exist (make ARCH=x86_64), so this also works without
# WebKitGTK.
DUALDIR := build/dualiso
dual:
	$(MAKE) ARCH=i686
	@test -f build64/wrld-ship.elf -a -f build64/initrd.tar -a -f build64/initrd-core.tar || { echo "make dual: build the 64-bit edition first (make ARCH=x86_64)"; exit 1; }
	@mkdir -p $(DUALDIR)/boot
	cp build/wrld-ship.elf $(DUALDIR)/boot/wrld.elf
	cp build/initrd.tar $(DUALDIR)/boot/initrd.tar
	cp build64/wrld-ship.elf $(DUALDIR)/boot/wrld64.elf
	cp build64/initrd.tar $(DUALDIR)/boot/initrd64.tar
	cp build/initrd-core.tar $(DUALDIR)/boot/initrd-core.tar
	cp build64/initrd-core.tar $(DUALDIR)/boot/initrd-core64.tar

# Optional GRUB fallback image (kept for firmware that needs it and for the
# NTFS installed-system fallback files staged into the initrd).
wrldos-grub.iso: dual
	@command -v $(GRUB_MKRESCUE) >/dev/null 2>&1 || { echo "wrldos-grub.iso needs grub-mkrescue (Debian/Ubuntu: grub-pc-bin grub-efi-amd64-bin grub-common)"; exit 1; }
	@mkdir -p $(DUALDIR)/boot/grub
	cp grub/grub-dual.cfg $(DUALDIR)/boot/grub/grub.cfg
	$(GRUB_MKRESCUE) --modules="$(GRUB_ISO_MODS) cpuid" -o $@ $(DUALDIR) -- -volid THE_WRLD_OS

# Main dual-edition image: the same Multiboot 2 kernels through Limine, with
# wrldos-grub.iso retained as the explicit fallback.
limine-test: dual $(LIMINE_READY) limine/limine.conf
	rm -rf $(LIMINE_ISO_DIR)
	mkdir -p $(LIMINE_ISO_DIR)/boot/limine $(LIMINE_ISO_DIR)/EFI/BOOT
	cp $(DUALDIR)/boot/wrld.elf $(DUALDIR)/boot/wrld64.elf \
		$(DUALDIR)/boot/initrd.tar $(DUALDIR)/boot/initrd64.tar \
		$(DUALDIR)/boot/initrd-core.tar $(DUALDIR)/boot/initrd-core64.tar $(LIMINE_ISO_DIR)/boot/
	cp limine/limine.conf $(LIMINE_DIR)/limine-bios.sys $(LIMINE_DIR)/limine-bios-cd.bin \
		$(LIMINE_DIR)/limine-uefi-cd.bin $(LIMINE_DIR)/LICENSE $(LIMINE_DIR)/3RDPARTY.md $(LIMINE_ISO_DIR)/boot/limine/
	cp $(LIMINE_DIR)/BOOTX64.EFI $(LIMINE_DIR)/BOOTIA32.EFI $(LIMINE_ISO_DIR)/EFI/BOOT/
	xorriso -as mkisofs -R -r -J -V THE_WRLD_OS \
		-b boot/limine/limine-bios-cd.bin -no-emul-boot -boot-load-size 4 -boot-info-table \
		-hfsplus -apm-block-size 2048 --efi-boot boot/limine/limine-uefi-cd.bin \
		-efi-boot-part --efi-boot-image --protective-msdos-label \
		-o wrldos.iso $(LIMINE_ISO_DIR)
	$(LIMINE_DIR)/limine bios-install wrldos.iso
	cp wrldos.iso wrldos-limine.iso

$(filter $(BUILD)/apps/games/%.o,$(patsubst src/%.c,$(BUILD)/%.o,$(CSRC))): $(wildcard src/apps/games/*.h)
$(BUILD)/%.o: src/%.c $(wildcard src/include/*.h src/win32/*.h src/win32/*.inc src/apps/*.h src/apps/admin/*.h)
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) -c $< -o $@

# WoW64 (64-bit edition, src/win32/wow64.c): the signature of every built-in Win32 API
# function, read from the preprocessed sources (tools/gen_wow_sigs.py), so 32-bit programs'
# calls can be translated. Each file includes its table at the end.
ifeq ($(ARCH),x86_64)
WOWSIG  := $(BUILD)/wowsig
WOW_TUS := bcrypt compat d3d10 d3d11 d3d9 dinput dsound gl kernel32 msvcp60 msvcrt shell_va user32 vulkan ws2_32
CFLAGS  += -I$(WOWSIG)
$(WOWSIG)/%.sig.inc: src/win32/%.c $(wildcard src/win32/*.inc src/win32/*.h src/include/*.h) tools/gen_wow_sigs.py
	@mkdir -p $(WOWSIG)
	$(CC) $(CFLAGS) -DWOW_SCAN -E -P $< -o $(WOWSIG)/$*.i
	python3 tools/gen_wow_sigs.py c $* $(WOWSIG)/$*.i $@
$(WOWSIG)/rust.sig.inc: $(wildcard rust/src/kernel/*.rs) tools/gen_wow_sigs.py
	@mkdir -p $(WOWSIG)
	python3 tools/gen_wow_sigs.py rust $@ rust/src/kernel/w32k32.rs rust/src/kernel/w32misc.rs rust/src/kernel/w32shell.rs rust/src/kernel/winreg.rs
$(foreach t,$(WOW_TUS),$(BUILD)/win32/$(t).o): $(BUILD)/win32/%.o: $(WOWSIG)/%.sig.inc
$(BUILD)/win32/wow64.o: $(WOWSIG)/rust.sig.inc
endif

$(BUILD)/apps/moviemaker/wmm_export.o: src/apps/moviemaker/wmm_export.c src/apps/moviemaker/wmm.h
	@mkdir -p $(dir $@)
	$(CC) $(CODEC_SHIM_CFLAGS) -Ithird_party/minih264 -Ithird_party/minimp4 -iquote src/include -Wall -Wextra -Wno-unused-parameter -Wno-unused-function -c $< -o $@
$(BUILD)/shine/%.o: third_party/shine/%.c
	@mkdir -p $(dir $@)
	@$(CC) $(CODEC_SHIM_CFLAGS) -w -c $< -o $@
$(BUILD)/vorbis/%.o: third_party/oggvorbis/lib/%.c
	@mkdir -p $(dir $@)
	@$(CC) $(CODEC_SHIM_CFLAGS) -w -c $< -o $@
$(BUILD)/h264bsd/%.o: third_party/h264bsd/%.c
	@mkdir -p $(dir $@)
	@$(CC) $(CODEC_SHIM_CFLAGS) -Ithird_party/h264bsd -w -c $< -o $@
$(BUILD)/helix-aac/%.o: third_party/helix-aac/%.c
	@mkdir -p $(dir $@)
	@$(CC) $(CODEC_SHIM_CFLAGS) -Ithird_party/helix-aac -w -c $< -o $@
$(BUILD)/media/%.o: src/media/%.c src/include/mp3glue.h src/include/mediadec.h third_party/minimp3/minimp3.h
	@mkdir -p $(dir $@)
	$(CC) $(CODEC_SHIM_CFLAGS) -Ithird_party/minimp4 -Ithird_party/h264bsd -Ithird_party/helix-aac -iquote src/include -Wall -Wno-unused-function -c $< -o $@
$(BUILD)/pkg/%.o: src/pkg/%.c src/include/unpack.h $(wildcard $(XZE)/*.h $(ZSTDD)/*.h)
	@mkdir -p $(dir $@)
	$(CC) $(PKG_CFLAGS) -iquote src/include -Wall -Wextra -Wno-unused-parameter -c $< -o $@
$(BUILD)/xz/%.o: $(XZE)/%.c $(wildcard $(XZE)/*.h)
	@mkdir -p $(dir $@)
	@$(CC) $(PKG_CFLAGS) -w -c $< -o $@
$(BUILD)/zstd/%.o: $(ZSTDD)/%.c $(ZSTDD)/zstd_decompress.h src/include/unpack.h
	@mkdir -p $(dir $@)
	@$(CC) $(PKG_CFLAGS) -Dexit=zstd_dec_fail -DZSTD_BLOCK_HOOK=unpack_yield -include src/include/unpack.h -w -c $< -o $@
$(BUILD)/lexbor/%.o: $(LXB)/source/%.c $(QSHIM)/include/qjs_libc.h
	@mkdir -p $(dir $@)
	@$(CC) $(LXB_CFLAGS) -w -c $< -o $@
$(BUILD)/lexglue/%.o: src/lexbor/%.c src/include/lexglue.h
	@mkdir -p $(dir $@)
	$(CC) $(LXB_CFLAGS) -iquote src/include -Wall -Wextra -Wno-unused-parameter -c $< -o $@
$(BUILD)/mbedtls/%.o: $(MBED)/%.c $(MBED_HDRS)
	@mkdir -p $(dir $@)
	@echo "  CC (mbedtls) $<"
	@$(CC) $(MBED_CFLAGS) -w -c $< -o $@
$(BUILD)/tls/%.o: src/tls/%.c $(wildcard src/tls/*.h) $(MBED_HDRS)
	@mkdir -p $(dir $@)
	$(CC) $(MBED_CFLAGS) -iquote src/include -Wall -Wextra -Wno-unused-parameter -c $< -o $@

$(BUILD)/qjs/%.o: $(QJS)/%.c $(wildcard $(QJS)/*.h) $(QSHIM)/include/qjs_libc.h
	@mkdir -p $(dir $@)
	@echo "  CC (quickjs) $<"
	@$(CC) $(QJS_CFLAGS) -c $< -o $@
$(BUILD)/qjs/%.o: $(QSHIM)/%.c $(QSHIM)/include/qjs_libc.h
	@mkdir -p $(dir $@)
	$(CC) $(QJS_CFLAGS) -c $< -o $@
$(BUILD)/qjs/js_%.o: src/js/%.c $(wildcard src/js/*.h) $(QJS)/quickjs.h $(QSHIM)/include/qjs_libc.h
	@mkdir -p $(dir $@)
	$(CC) $(filter-out -w,$(QJS_CFLAGS)) -iquote src/include -Wall -Wno-unused-parameter -Wno-unused-function -c $< -o $@

$(BUILD)/kernel/jsprelude.o: src/kernel/jsprelude.asm src/js/prelude.js
	@mkdir -p $(dir $@)
	$(NASM) -f $(NASMFMT) $< -o $@

$(BUILD)/kernel/assets.o: src/kernel/assets.asm assets/fonts.bin assets/icons.bin assets/icons-mac.bin assets/icons-xp.bin assets/globe.bin assets/security-banner.bin
	@mkdir -p $(dir $@)
	$(NASM) -f $(NASMFMT) $< -o $@

$(BUILD)/%.o: src/%.asm
	@mkdir -p $(dir $@)
	$(NASM) -f $(NASMFMT) $< -o $@

$(RUST_LIB): $(RUST_SRC)
	@command -v $(CARGO) >/dev/null 2>&1 || { echo "The kernel has a Rust part: install Rust (https://rustup.rs), then: rustup target add $(RUST_TARGET)"; exit 1; }
	+CARGO_TARGET_DIR=$(abspath $(BUILD)/rust) RUSTFLAGS="-C relocation-model=static" \
	    $(CARGO) build --manifest-path rust/Cargo.toml --release --features kernel --target $(RUST_TARGET) --quiet
	@touch $@

$(KERNEL_SHIP): $(KERNEL)
	strip --strip-all -o $@ $<

$(KERNEL): $(OBJS) $(RUST_LIB) src/arch/$(ARCH)/linker.ld
	$(CC) $(LDFLAGS) -o $@ $(OBJS) $(RUST_LIB)

# the Rust part's tests, on the build machine
rust-test:
	$(CARGO) test --manifest-path rust/Cargo.toml --release

assets:
	python3 tools/gen_assets.py

# Win32 sample programs (needs mingw-w64). Prebuilt copies are committed:
# rootfs/Samples (x86, 32-bit edition) and rootfs64/Samples (x64, 64-bit edition).
samples: $(SAMPLE_EXES) $(SAMPLE_EXES64)
rootfs64/Samples/winhello.exe: samples/winhello.c
	@mkdir -p $(dir $@)
	$(MINGW64) -O2 -s -mwindows -o $@ $< -lgdi32
rootfs64/Samples/glcube.exe: samples/glcube.c
	@mkdir -p $(dir $@)
	$(MINGW64) -O2 -s -mwindows -o $@ $< -lopengl32 -lglu32 -lgdi32
rootfs64/Samples/d3dcube.exe: samples/d3dcube.c
	@mkdir -p $(dir $@)
	$(MINGW64) -O2 -s -mwindows -o $@ $< -ld3d9
rootfs64/Samples/d3d10cube.exe: samples/d3d10cube.c samples/d3d10cube_shaders.h samples/d3d10cube_modern_shaders.h
	@mkdir -p $(dir $@)
	$(MINGW64) -O2 -s -mwindows -o $@ $< -ld3d10 -ldxguid
rootfs64/Samples/d3d11cube.exe: samples/d3d11cube.c samples/d3d10cube_shaders.h samples/d3d10cube_modern_shaders.h
	@mkdir -p $(dir $@)
	$(MINGW64) -O2 -s -mwindows -o $@ $< -ld3d11 -ldxguid
rootfs64/Samples/shaderprobe.exe: samples/shaderprobe.c samples/d3d10cube_shaders.h samples/d3d10cube_modern_shaders.h samples/shaderprobe_shaders.h
	@mkdir -p $(dir $@)
	$(MINGW64) -O2 -s -o $@ $< -ld3d10
rootfs64/Samples/gpuverify.exe: samples/gpuverify.c samples/d3d10cube.c samples/d3d10cube_shaders.h samples/d3d10cube_modern_shaders.h
	@mkdir -p $(dir $@)
	$(MINGW64) -O2 -s -mwindows -o $@ $< -ld3d10 -ldxguid
rootfs64/Samples/wsget.exe: samples/wsget.c
	@mkdir -p $(dir $@)
	$(MINGW64) -O2 -s -o $@ $< -lws2_32
rootfs64/Samples/mathlib.dll: samples/mathlib.c
	@mkdir -p $(dir $@)
	$(MINGW64) -O2 -s -shared -o $@ $< -Wl,--out-implib,build64/libmathlib.a
rootfs64/Samples/dlldemo.exe: samples/dlldemo.c rootfs64/Samples/mathlib.dll
	$(MINGW64) -O2 -s -o $@ $< build64/libmathlib.a
rootfs/Samples/mathlib.dll: samples/mathlib.c
	@mkdir -p build
	$(MINGW) -O2 -s -shared -o $@ $< -Wl,--out-implib,build/libmathlib.a
rootfs/Samples/dlldemo.exe: samples/dlldemo.c rootfs/Samples/mathlib.dll
	$(MINGW) -O2 -s -o $@ $< build/libmathlib.a
rootfs64/Samples/ccdemo.exe: samples/ccdemo.c
	@mkdir -p $(dir $@)
	$(MINGW64) -O2 -s -mwindows -o $@ $< -lcomctl32
rootfs/Samples/ccdemo.exe: samples/ccdemo.c
	$(MINGW) -O2 -s -mwindows -o $@ $< -lcomctl32
rootfs64/Samples/dxdemo.exe: samples/dxdemo.c
	@mkdir -p $(dir $@)
	$(MINGW64) -O2 -s -mwindows -o $@ $< -ldinput8 -ldsound -ldxguid
rootfs/Samples/dxdemo.exe: samples/dxdemo.c
	$(MINGW) -O2 -s -mwindows -o $@ $< -ldinput8 -ldsound -ldxguid
rootfs64/Samples/%.exe: samples/%.c
	@mkdir -p $(dir $@)
	$(MINGW64) -O2 -s -o $@ $<
rootfs/Samples/winhello.exe: samples/winhello.c
	$(MINGW) -O2 -s -mwindows -o $@ $< -lgdi32
rootfs/Samples/glcube.exe: samples/glcube.c
	$(MINGW) -O2 -s -mwindows -o $@ $< -lopengl32 -lglu32 -lgdi32
rootfs/Samples/d3dcube.exe: samples/d3dcube.c
	$(MINGW) -O2 -s -mwindows -o $@ $< -ld3d9
rootfs/Samples/d3d10cube.exe: samples/d3d10cube.c samples/d3d10cube_shaders.h samples/d3d10cube_modern_shaders.h
	$(MINGW) $(MINGW32_SHADER_FLAGS) -O2 -s -mwindows -o $@ $< -ld3d10 -ldxguid
rootfs/Samples/d3d11cube.exe: samples/d3d11cube.c samples/d3d10cube_shaders.h samples/d3d10cube_modern_shaders.h
	$(MINGW) $(MINGW32_SHADER_FLAGS) -O2 -s -mwindows -o $@ $< -ld3d11 -ldxguid
rootfs/Samples/shaderprobe.exe: samples/shaderprobe.c samples/d3d10cube_shaders.h samples/d3d10cube_modern_shaders.h samples/shaderprobe_shaders.h
	$(MINGW) $(MINGW32_SHADER_FLAGS) -O2 -s -o $@ $< -ld3d10
rootfs/Samples/gpuverify.exe: samples/gpuverify.c samples/d3d10cube.c samples/d3d10cube_shaders.h samples/d3d10cube_modern_shaders.h
	$(MINGW) $(MINGW32_SHADER_FLAGS) -O2 -s -mwindows -o $@ $< -ld3d10 -ldxguid
samples/d3d10cube_shaders.h: samples/d3d10cube.sm4 tools/dxbc_asm.py
	python3 tools/dxbc_asm.py $< $@
rootfs/Samples/wsget.exe: samples/wsget.c
	$(MINGW) -O2 -s -o $@ $< -lws2_32
rootfs/Samples/%.exe: samples/%.c
	$(MINGW) -O2 -s -o $@ $<

dmg: rootfs/Samples/Sample.dmg
rootfs/Samples/Sample.dmg: tools/mkdmg.py FORCE
	python3 tools/mkdmg.py dmgroot $@ "WRLD Sample"

# Limine boot files that Setup installs to the system partition, and which
# live on the CD/initrd under C:\boot\limine.
$(SYS)/boot/limine/limine-bios.sys: $(LIMINE_READY)
	@mkdir -p $(dir $@)
	cp $(LIMINE_DIR)/limine-bios.sys $@
$(SYS)/boot/limine/limine-hdd.bin: $(LIMINE_READY) tools/limine_hdd.py
	@mkdir -p $(dir $@)
	python3 tools/limine_hdd.py $(LIMINE_DIR)/limine-bios-hdd.h $@
$(SYS)/boot/limine/BOOTX64.EFI: $(LIMINE_READY)
	@mkdir -p $(dir $@)
	cp $(LIMINE_DIR)/BOOTX64.EFI $@
$(SYS)/boot/limine/BOOTIA32.EFI: $(LIMINE_READY)
	@mkdir -p $(dir $@)
	cp $(LIMINE_DIR)/BOOTIA32.EFI $@

# Optional GRUB fallback boot images: Setup uses these only for NTFS system
# partitions (Limine reads FAT12/16/32 and ISO9660, not NTFS). Builds without
# the GRUB packages simply omit them.
$(SYS)/boot/grub/boot.img: $(GRUBDIR)/boot.img
	@mkdir -p $(dir $@)
	cp $< $@
$(SYS)/boot/grub/core%.img: Makefile
	@mkdir -p $(dir $@)
	$(GRUB_MKIMAGE) -O i386-pc -d $(GRUBDIR) -o $@ -p '(,msdos$*)/boot/grub' $(GRUB_MODS)
$(SYS)/boot/grub/BOOTX64.EFI: grub/efi.cfg Makefile
	@mkdir -p $(dir $@)
	$(GRUB_MKIMAGE) -O x86_64-efi -d $(GRUBEFIDIR) -o $@ -p /boot/grub -c grub/efi.cfg $(GRUB_EFI_MODS)
$(SYS)/boot/grub/BOOTIA32.EFI: grub/efi.cfg Makefile
	@mkdir -p $(dir $@)
	$(GRUB_MKIMAGE) -O i386-efi -d $(GRUBIA32DIR) -o $@ -p /boot/grub -c grub/efi.cfg $(GRUB_EFI_MODS)
# the kernel Setup installs, as a parts file: its code and constants come from the running
# kernel's memory (tools/kparts.py), so the live CD does not hold a second 8 MB copy in RAM
$(SYS)/boot/wrld.kpt: $(KERNEL_SHIP) tools/kparts.py
	@mkdir -p $(dir $@)
	rm -f $(SYS)/boot/wrld.elf
	python3 tools/kparts.py $< $@

# Linux userland for the 64-bit edition (C:\Linux): the test programs in
# samples/linux. With musl-gcc installed they are static PIE built against
# musl, so the image carries no C library at all (milestone 6). Without it the
# host's gcc is used and the glibc they need (the dynamic loader and libc.so.6)
# is copied from the build machine, as before.
MUSLCC  := $(shell command -v musl-gcc 2>/dev/null)
LXROOT  := $(BUILD)/linuxroot
LXBINS  := $(patsubst samples/linux/%.c,$(LXROOT)/Linux/usr/local/bin/%,$(wildcard samples/linux/*.c))
$(LXROOT)/Linux/usr/local/bin/%: samples/linux/%.c
	@mkdir -p $(dir $@)
ifneq ($(MUSLCC),)
	$(MUSLCC) -O2 -Wall -static-pie -o $@ $< -lpthread
else
	gcc -O2 -Wall -o $@ $< -lpthread
	gcc -O2 -Wall -static-pie -o $@-static $< -lpthread
endif
# C++ programs (samples/linux-cxx) are built against the build machine's glibc and libstdc++,
# as a distribution's packages are, and every shared library they load is copied in
LXCXX   := $(patsubst samples/linux-cxx/%.cpp,$(LXROOT)/Linux/usr/local/bin/%,$(wildcard samples/linux-cxx/*.cpp))
$(LXROOT)/Linux/usr/local/bin/%: samples/linux-cxx/%.cpp
	@mkdir -p $(dir $@) $(LXROOT)/Linux/usr/lib/x86_64-linux-gnu $(LXROOT)/Linux/usr/lib64
	g++ -O2 -Wall -std=c++17 -pthread -o $@ $<
	@for lib in $$(ldd $@ | awk '/=> \// { print $$3 }'); do cp -L $$lib $(LXROOT)/Linux/usr/lib/x86_64-linux-gnu/; done
	@cp -L /lib64/ld-linux-x86-64.so.2 $(LXROOT)/Linux/usr/lib64/
# programs on the GNOME platform layer WPE WebKit is built on (GLib, GIO, Cairo, Fontconfig,
# FreeType), linked against the build machine's libraries, which are copied in the same way
GNOME_PKGS := glib-2.0 gio-2.0 cairo cairo-ft fontconfig freetype2
LXGNOME := $(if $(shell pkg-config --exists $(GNOME_PKGS) 2>/dev/null && echo y),$(patsubst samples/linux-gnome/%.c,$(LXROOT)/Linux/usr/local/bin/%,$(wildcard samples/linux-gnome/*.c)))
$(LXROOT)/Linux/usr/local/bin/%: samples/linux-gnome/%.c
	@mkdir -p $(dir $@) $(LXROOT)/Linux/usr/lib/x86_64-linux-gnu $(LXROOT)/Linux/usr/lib64
	gcc -O2 -Wall -o $@ $< $$(pkg-config --cflags --libs $(GNOME_PKGS)) -lm
	@for lib in $$(ldd $@ | awk '/=> \// { print $$3 }'); do cp -L $$lib $(LXROOT)/Linux/usr/lib/x86_64-linux-gnu/; done
	@cp -L /lib64/ld-linux-x86-64.so.2 $(LXROOT)/Linux/usr/lib64/
# media and storage libraries (samples/linux-media): libjpeg-turbo, libpng and SQLite, the same way
MEDIA_PKGS := libjpeg libpng sqlite3
LXMEDIA := $(if $(shell pkg-config --exists $(MEDIA_PKGS) 2>/dev/null && echo y),$(patsubst samples/linux-media/%.c,$(LXROOT)/Linux/usr/local/bin/%,$(wildcard samples/linux-media/*.c)))
$(LXROOT)/Linux/usr/local/bin/%: samples/linux-media/%.c
	@mkdir -p $(dir $@) $(LXROOT)/Linux/usr/lib/x86_64-linux-gnu $(LXROOT)/Linux/usr/lib64
	gcc -O2 -Wall -Wno-unused-result -o $@ $< $$(pkg-config --cflags --libs $(MEDIA_PKGS))
	@for lib in $$(ldd $@ | awk '/=> \// { print $$3 }'); do cp -L $$lib $(LXROOT)/Linux/usr/lib/x86_64-linux-gnu/; done
	@cp -L /lib64/ld-linux-x86-64.so.2 $(LXROOT)/Linux/usr/lib64/
# fontconfig settings for those programs: the OS's fonts, with the generic names mapped onto them
LXFONTCONF := $(if $(LXGNOME)$(LXGTK)$(LXWEBKITGTK)$(LXWPE),$(LXROOT)/Linux/etc/fonts/fonts.conf)
$(LXROOT)/Linux/etc/fonts/fonts.conf: Makefile
	@mkdir -p $(dir $@)
	@printf '<?xml version="1.0"?>\n<!DOCTYPE fontconfig SYSTEM "fonts.dtd">\n<fontconfig>\n  <dir>/mnt/c/WRLD/Fonts</dir>\n  <cachedir>/tmp/fontconfig</cachedir>\n  <alias><family>sans-serif</family><prefer><family>Liberation Sans</family></prefer></alias>\n  <alias><family>serif</family><prefer><family>Liberation Sans</family></prefer></alias>\n  <alias><family>monospace</family><prefer><family>Liberation Mono</family></prefer></alias>\n  <alias><family>Cantarell</family><prefer><family>Liberation Sans</family></prefer></alias>\n  <config></config>\n</fontconfig>\n' > $(LXROOT)/Linux/etc/fonts/fonts.conf
# Pieces of WebKit itself (samples/linux-webkit), from the build machine's WebKitGTK packages:
# about 70 MB with ICU, so only with  make ARCH=x86_64 LX_WEBKIT=1
WEBKIT_PKGS := javascriptcoregtk-4.1
LXWEBKIT := $(if $(LX_WEBKIT),$(if $(shell pkg-config --exists $(WEBKIT_PKGS) 2>/dev/null && echo y),$(patsubst samples/linux-webkit/%.c,$(LXROOT)/Linux/usr/local/bin/%,$(wildcard samples/linux-webkit/*.c)),$(warning LX_WEBKIT=1 needs libjavascriptcoregtk-4.1-dev)))
$(LXROOT)/Linux/usr/local/bin/%: samples/linux-webkit/%.c
	@mkdir -p $(dir $@) $(LXROOT)/Linux/usr/lib/x86_64-linux-gnu $(LXROOT)/Linux/usr/lib64
	gcc -O2 -Wall -o $@ $< $$(pkg-config --cflags --libs $(WEBKIT_PKGS))
	@for lib in $$(ldd $@ | awk '/=> \// { print $$3 }'); do cp -L $$lib $(LXROOT)/Linux/usr/lib/x86_64-linux-gnu/; done
	@cp -L /lib64/ld-linux-x86-64.so.2 $(LXROOT)/Linux/usr/lib64/
# A Wayland compositor on /dev/wrld/window and a test client (samples/linux-wayland), on the build
# machine's libwayland; the xdg-shell glue comes from wayland-scanner and the keyboard map from
# xkbcommon, compiled here (tools/gen_keymap.c) so the OS needs no XKB data
WAYLAND_PKGS := wayland-server wayland-client xkbcommon
XDG_SHELL_XML := $(firstword $(wildcard /usr/share/wayland-protocols/stable/xdg-shell/xdg-shell.xml))
WLGEN := $(BUILD)/wayland
LXWAYLAND := $(if $(and $(XDG_SHELL_XML),$(shell command -v wayland-scanner >/dev/null && pkg-config --exists $(WAYLAND_PKGS) 2>/dev/null && echo y)),\
             $(LXROOT)/Linux/usr/local/bin/wrldcomp $(LXROOT)/Linux/usr/local/bin/wlhello $(LXROOT)/Linux/usr/share/wrld/keymap.xkb)
$(WLGEN)/xdg-shell-protocol.c $(WLGEN)/xdg-shell-server-protocol.h $(WLGEN)/xdg-shell-client-protocol.h &: $(XDG_SHELL_XML)
	@mkdir -p $(WLGEN)
	wayland-scanner private-code $< $(WLGEN)/xdg-shell-protocol.c
	wayland-scanner server-header $< $(WLGEN)/xdg-shell-server-protocol.h
	wayland-scanner client-header $< $(WLGEN)/xdg-shell-client-protocol.h
$(LXROOT)/Linux/usr/local/bin/wrldcomp: samples/linux-wayland/wrldcomp.c samples/linux-gnome/wrldwin.h samples/linux-wayland/wrldcomp-data.h $(WLGEN)/xdg-shell-protocol.c $(WLGEN)/xdg-shell-server-protocol.h
	@mkdir -p $(dir $@) $(LXROOT)/Linux/usr/lib/x86_64-linux-gnu $(LXROOT)/Linux/usr/lib64
	gcc -O2 -Wall -Wno-unused-parameter -I$(WLGEN) -o $@ $< $(WLGEN)/xdg-shell-protocol.c $$(pkg-config --cflags --libs wayland-server)
	@for lib in $$(ldd $@ | awk '/=> \// { print $$3 }'); do cp -L $$lib $(LXROOT)/Linux/usr/lib/x86_64-linux-gnu/; done
	@cp -L /lib64/ld-linux-x86-64.so.2 $(LXROOT)/Linux/usr/lib64/
$(LXROOT)/Linux/usr/local/bin/wlhello: samples/linux-wayland/wlhello.c $(WLGEN)/xdg-shell-protocol.c $(WLGEN)/xdg-shell-client-protocol.h
	@mkdir -p $(dir $@) $(LXROOT)/Linux/usr/lib/x86_64-linux-gnu
	gcc -O2 -Wall -Wno-unused-parameter -I$(WLGEN) -o $@ $< $(WLGEN)/xdg-shell-protocol.c $$(pkg-config --cflags --libs wayland-client)
	@for lib in $$(ldd $@ | awk '/=> \// { print $$3 }'); do cp -L $$lib $(LXROOT)/Linux/usr/lib/x86_64-linux-gnu/; done
$(LXROOT)/Linux/usr/share/wrld/keymap.xkb: tools/gen_keymap.c
	@mkdir -p $(dir $@) $(WLGEN)
	gcc -O2 -Wall -o $(WLGEN)/gen_keymap $< $$(pkg-config --cflags --libs xkbcommon)
	$(WLGEN)/gen_keymap > $@
# GTK 4 programs (samples/linux-gtk) through wrldcomp: optional, about 35 MB of libraries.
# The default browser is the native WPE WebKit frontend below. The old WebKitGTK frontend
# remains available with LX_WEBKITGTK=1 LX_WPE=0. CLASSIC=1 leaves out both WebKit engines.
ifneq ($(CLASSIC),)
LX_WPE := 0
LX_WEBKITGTK := 0
endif
LX_WPE = $(if $(filter x86_64,$(ARCH)),1)
LX_WPE_ON := $(filter-out 0,$(LX_WPE))
LX_WEBKITGTK ?= 0
LX_WEBKITGTK_ON := $(filter-out 0,$(LX_WEBKITGTK))
ifneq ($(LX_WEBKITGTK_ON),)
ifneq ($(filter-out clean check-% bench-% shader-fixtures assets,$(or $(MAKECMDGOALS),all)),)
ifeq ($(shell pkg-config --exists webkitgtk-6.0 gtk4 2>/dev/null && echo y),)
$(error LX_WEBKITGTK=1 needs WebKitGTK 6.0 and GTK 4 (Ubuntu 24.04 or newer), or use the default WPE frontend, or build with CLASSIC=1)
endif
endif
endif
LXGTK := $(if $(LX_GTK)$(LX_WEBKITGTK_ON),$(if $(shell pkg-config --exists gtk4 2>/dev/null && echo y),$(patsubst samples/linux-gtk/%.c,$(LXROOT)/Linux/usr/local/bin/%,$(wildcard samples/linux-gtk/*.c)),$(warning LX_GTK=1 needs libgtk-4-dev)))
$(LXROOT)/Linux/usr/local/bin/%: samples/linux-gtk/%.c
	@mkdir -p $(dir $@) $(LXROOT)/Linux/usr/lib/x86_64-linux-gnu $(LXROOT)/Linux/usr/lib64 $(LXROOT)/Linux/usr/share/glib-2.0/schemas
	gcc -O2 -Wall -o $@ $< $$(pkg-config --cflags --libs gtk4)
	@for lib in $$(ldd $@ | awk '/=> \// { print $$3 }'); do cp -L $$lib $(LXROOT)/Linux/usr/lib/x86_64-linux-gnu/; done
	@cp -L /lib64/ld-linux-x86-64.so.2 $(LXROOT)/Linux/usr/lib64/
	@if [ -f /usr/share/glib-2.0/schemas/gschemas.compiled ]; then cp /usr/share/glib-2.0/schemas/gschemas.compiled $(LXROOT)/Linux/usr/share/glib-2.0/schemas/; fi
	@# GTK compiles a default keymap before the compositor's arrives: the XKB data it reads (no geometry)
	@if [ -d /usr/share/X11/xkb ]; then mkdir -p $(LXROOT)/Linux/usr/share/X11/xkb/rules && \
	  cp -r /usr/share/X11/xkb/types /usr/share/X11/xkb/compat /usr/share/X11/xkb/keycodes /usr/share/X11/xkb/symbols $(LXROOT)/Linux/usr/share/X11/xkb/ && \
	  cp /usr/share/X11/xkb/rules/evdev $(LXROOT)/Linux/usr/share/X11/xkb/rules/; fi
# WebKitGTK 6 (samples/linux-webkitgtk) through wrldcomp: WebKit's web and network processes and
# about 210 MB of libraries, so only with  make ARCH=x86_64 LX_WEBKITGTK=1  (needs libwebkitgtk-6.0-dev;
# implies LX_GTK=1). HTTPS goes through GIO's GnuTLS module and the Mozilla CA list.
WKGTK_DIR := /usr/lib/x86_64-linux-gnu/webkitgtk-6.0
# Optional previous frontend: enable with LX_WEBKITGTK=1 LX_WPE=0.
# LX_WEBKITGTK=0 leaves it out (the native WPE frontend is the default).
LXWEBKITGTK := $(if $(LX_WEBKITGTK_ON),$(if $(shell pkg-config --exists webkitgtk-6.0 2>/dev/null && echo y),$(patsubst samples/linux-webkitgtk/%.c,$(LXROOT)/Linux/usr/local/bin/%,$(wildcard samples/linux-webkitgtk/*.c)),$(warning LX_WEBKITGTK=1 needs libwebkitgtk-6.0-dev)))
$(LXROOT)/Linux/usr/local/bin/wrldweb: samples/linux-webkitgtk/wrldweb-adblock.h samples/linux-webkitgtk/wrldweb-download.h samples/linux-webkitgtk/wrldweb-search.h tools/gen_adblock_rules.py rust/src/adblock.rs
$(LXROOT)/Linux/usr/local/bin/%: samples/linux-webkitgtk/%.c
	@mkdir -p $(dir $@) $(LXROOT)/Linux/usr/lib/x86_64-linux-gnu/gio/modules $(LXROOT)/Linux$(WKGTK_DIR)/injected-bundle $(LXROOT)/Linux/usr/lib64 $(LXROOT)/Linux/etc/ssl/certs
	gcc -O2 -Wall -rdynamic -o $@ $< $$(pkg-config --cflags --libs webkitgtk-6.0 libsoup-3.0) -lm
	@mkdir -p $(LXROOT)/Linux/usr/share/wrld && python3 tools/gen_adblock_rules.py rust/src/adblock.rs $(LXROOT)/Linux/usr/share/wrld/adblock.json $(LXROOT)/Linux/usr/share/wrld/adblock-hosts.txt
	cp -L $(WKGTK_DIR)/WebKitWebProcess $(WKGTK_DIR)/WebKitNetworkProcess $(LXROOT)/Linux$(WKGTK_DIR)/
	cp -L $(WKGTK_DIR)/injected-bundle/*.so $(LXROOT)/Linux$(WKGTK_DIR)/injected-bundle/
	cp -L /usr/lib/x86_64-linux-gnu/gio/modules/libgiognutls.so $(LXROOT)/Linux/usr/lib/x86_64-linux-gnu/gio/modules/
	@for lib in $$(ldd $@ $(WKGTK_DIR)/WebKitWebProcess $(WKGTK_DIR)/WebKitNetworkProcess $(WKGTK_DIR)/injected-bundle/*.so \
	    /usr/lib/x86_64-linux-gnu/gio/modules/libgiognutls.so | awk '/=> \// { print $$3 }' | sort -u); do \
	  cp -L $$lib $(LXROOT)/Linux/usr/lib/x86_64-linux-gnu/; done
	@cp -L /lib64/ld-linux-x86-64.so.2 $(LXROOT)/Linux/usr/lib64/
	@# the distribution's Mozilla set, not the machine's own list, which may hold local or inspection CAs
	@if ls /usr/share/ca-certificates/mozilla/*.crt >/dev/null 2>&1; then \
	  cat /usr/share/ca-certificates/mozilla/*.crt > $(LXROOT)/Linux/etc/ssl/certs/ca-certificates.crt; \
	elif [ -f /etc/ssl/certs/ca-certificates.crt ]; then cp -L /etc/ssl/certs/ca-certificates.crt $(LXROOT)/Linux/etc/ssl/certs/; fi
	@# testing only: LX_CA_BUNDLE=file adds certificates (say, a TLS-inspecting proxy's) to that list
	@if [ -n "$(LX_CA_BUNDLE)" ]; then cat "$(LX_CA_BUNDLE)" >> $(LXROOT)/Linux/etc/ssl/certs/ca-certificates.crt; echo "added $(LX_CA_BUNDLE) to the CA list"; fi

# Native WPE WebKit 2.54 browser. WPEPlatform's headless backend gives the frontend
# shared-memory page frames; the OS draws native controls (src/apps/wpechrome.c) and
# /dev/wrld/window provides the display. No GTK, Wayland compositor or Mesa is needed
# for this frontend. WPE_PREFIX contains a relocatable WPE SDK (include/ and lib/);
# tools/build-iso.sh installs or downloads it when necessary.
WPE_PREFIX ?= $(CURDIR)/.wpe-sdk
WPE_PKG_CONFIG = PKG_CONFIG_PATH=$(WPE_PREFIX)/lib/pkgconfig:/usr/lib/x86_64-linux-gnu/pkgconfig:/usr/share/pkgconfig pkg-config
WPE_PKGS = wpe-webkit-2.0 wpe-platform-headless-2.0 libsoup-3.0 fontconfig freetype2
WPE_HELPERS = $(WPE_PREFIX)/lib/wpe/wpe-webkit-2.0
LXWPE := $(if $(LX_WPE_ON),$(if $(shell $(WPE_PKG_CONFIG) --exists $(WPE_PKGS) 2>/dev/null && echo y),$(LXROOT)/Linux/usr/local/bin/wrldweb),$(warning LX_WPE=1 needs a WPE WebKit 2.54 SDK with the headless platform))
ifneq ($(LX_WPE_ON),)
ifneq ($(filter-out clean check-% bench-% shader-fixtures assets,$(or $(MAKECMDGOALS),all)),)
ifeq ($(shell $(WPE_PKG_CONFIG) --exists $(WPE_PKGS) 2>/dev/null && echo y),)
$(error The default WPE browser needs wpe-webkit-2.0 and wpe-platform-headless-2.0 in WPE_PREFIX ($(WPE_PREFIX)). Run tools/build-iso.sh to set it up, or build with CLASSIC=1)
endif
endif
endif
$(LXROOT)/Linux/usr/local/bin/wrldweb: samples/linux-wpe/wrldweb.c samples/linux-wpe/wrldweb-home.h samples/linux-wpe/wrldweb-download.h samples/linux-webkitgtk/wrldweb-adblock.h samples/linux-webkitgtk/wrldweb-search.h samples/linux-webkitgtk/wrldweb-logo.h tools/gen_adblock_rules.py rust/src/adblock.rs
	@mkdir -p $(dir $@) $(LXROOT)/Linux/opt/wpe $(LXROOT)/Linux/usr/lib/x86_64-linux-gnu/gio/modules $(LXROOT)/Linux/usr/lib64 $(LXROOT)/Linux/etc/ssl/certs
	gcc -O2 -Wall -Wno-unused-function -Wl,-rpath,/opt/wpe/lib -o $@ samples/linux-wpe/wrldweb.c \
	  $$($(WPE_PKG_CONFIG) --cflags --libs-only-other $(WPE_PKGS)) $(WPE_PREFIX)/lib/libWPEWebKit-2.0.so \
	  $$($(WPE_PKG_CONFIG) --libs-only-l $(WPE_PKGS) | sed 's/-lWPEWebKit-2.0//;s/-lwpe-1.0//') -lm
	@mkdir -p $(LXROOT)/Linux/usr/share/wrld && python3 tools/gen_adblock_rules.py rust/src/adblock.rs $(LXROOT)/Linux/usr/share/wrld/adblock.json $(LXROOT)/Linux/usr/share/wrld/adblock-hosts.txt
	@# The SDK is relocatable: its libraries and helper processes use $$ORIGIN RPATHs.
	@# Stage only what runs: libWPEWebKit-2.0.so and .so.1.11.5 are identical copies of
	@# .so.1, and pkgconfig/ and share/doc are build-time only. Copying the whole lib
	@# directory shipped ~220 MB of duplicates in the initrd and RAM-backed VFS.
	@rm -rf $(LXROOT)/Linux/opt/wpe/lib $(LXROOT)/Linux/opt/wpe/share
	@mkdir -p $(LXROOT)/Linux/opt/wpe/lib $(LXROOT)/Linux/opt/wpe/share
	cp -L $(WPE_PREFIX)/lib/libWPEWebKit-2.0.so.1 $(LXROOT)/Linux/opt/wpe/lib/
	@if [ -d $(WPE_PREFIX)/lib/wpe ]; then cp -a $(WPE_PREFIX)/lib/wpe $(LXROOT)/Linux/opt/wpe/lib/; fi
	@if [ -d $(WPE_PREFIX)/lib/wpe-webkit-2.0 ]; then cp -a $(WPE_PREFIX)/lib/wpe-webkit-2.0 $(LXROOT)/Linux/opt/wpe/lib/; fi
	@if [ -d $(WPE_PREFIX)/share/wpe-webkit-2.0 ]; then cp -a $(WPE_PREFIX)/share/wpe-webkit-2.0 $(LXROOT)/Linux/opt/wpe/share/; fi
	@if [ -f /usr/share/mime/mime.cache ]; then mkdir -p $(LXROOT)/Linux/usr/share/mime && cp /usr/share/mime/mime.cache $(LXROOT)/Linux/usr/share/mime/; fi
	cp -L /usr/lib/x86_64-linux-gnu/gio/modules/libgiognutls.so $(LXROOT)/Linux/usr/lib/x86_64-linux-gnu/gio/modules/
	@for lib in $$(ldd $@ $(WPE_PREFIX)/lib/libWPEWebKit-2.0.so.1 $(WPE_HELPERS)/WPE*Process $(WPE_PREFIX)/lib/wpe-webkit-2.0/injected-bundle/*.so \
	    /usr/lib/x86_64-linux-gnu/gio/modules/libgiognutls.so 2>/dev/null | awk '/=> \// { print $$3 }' | sort -u); do \
	  case "$$lib" in "$(WPE_PREFIX)"/*) ;; *) cp -L $$lib $(LXROOT)/Linux/usr/lib/x86_64-linux-gnu/ ;; esac; done
	@cp -L /lib64/ld-linux-x86-64.so.2 $(LXROOT)/Linux/usr/lib64/
	@# the distribution's Mozilla set, not the machine's own list, which may hold local or inspection CAs
	@if ls /usr/share/ca-certificates/mozilla/*.crt >/dev/null 2>&1; then \
	  cat /usr/share/ca-certificates/mozilla/*.crt > $(LXROOT)/Linux/etc/ssl/certs/ca-certificates.crt; \
	elif [ -f /etc/ssl/certs/ca-certificates.crt ]; then cp -L /etc/ssl/certs/ca-certificates.crt $(LXROOT)/Linux/etc/ssl/certs/; fi
	@# testing only: LX_CA_BUNDLE=file adds certificates (say, a TLS-inspecting proxy's) to that list
	@if [ -n "$(LX_CA_BUNDLE)" ]; then cat "$(LX_CA_BUNDLE)" >> $(LXROOT)/Linux/etc/ssl/certs/ca-certificates.crt; echo "added $(LX_CA_BUNDLE) to the CA list"; fi
	@# video and audio: GStreamer plugins for WebM/MP4 with VP8, VP9, H.264 (baseline), Opus, AAC, Vorbis, FLAC
	@# and MP3. No AV1: libaom decodes it far too slowly in software, and YouTube picks AV1 when it is
	@# offered, so leaving it out makes YouTube send VP9. The Opus parser is what MSE needs for Opus.
	@# About 15 MB; FFmpeg (gst-libav) is left out, at 200 MB. Sound goes to /dev/dsp (ossaudio).
	@# subenc/subparse: WebKit's subtitle tracks; debugutilsbad: the fakevideosink it uses for hidden video.
	@# A machine id, which D-Bus and GLib look for (fixed: one per image, not per computer).
	@[ -s $(LXROOT)/Linux/etc/machine-id ] || echo 57524c444f53505245414c5048413031 > $(LXROOT)/Linux/etc/machine-id
	@mkdir -p $(LXROOT)/Linux$(GST_DIR) $(LXROOT)/Linux$(GST_SCANNER_DIR)
	@for p in $(GST_PLUGINS); do [ -f $(GST_DIR)/libgst$$p.so ] && cp -L $(GST_DIR)/libgst$$p.so $(LXROOT)/Linux$(GST_DIR)/ || echo "GStreamer plugin $$p not on this machine (gstreamer1.0-plugins-base/good/bad)"; done
	@if [ -x $(GST_SCANNER_DIR)/gst-plugin-scanner ]; then cp -L $(GST_SCANNER_DIR)/gst-plugin-scanner $(LXROOT)/Linux$(GST_SCANNER_DIR)/; fi
	@for lib in $$(ldd $(LXROOT)/Linux$(GST_DIR)/*.so $(GST_SCANNER_DIR)/gst-plugin-scanner 2>/dev/null | awk '/=> \// { print $$3 }' | sort -u); do \
	  cp -L $$lib $(LXROOT)/Linux/usr/lib/x86_64-linux-gnu/; done
GST_DIR := /usr/lib/x86_64-linux-gnu/gstreamer-1.0
GST_SCANNER_DIR := /usr/lib/x86_64-linux-gnu/gstreamer1.0/gstreamer-1.0
GST_PLUGINS := coreelements typefindfunctions playback app audioconvert audioresample videoconvertscale volume autodetect \
               audiofx isomp4 matroska vpx opus opusparse openh264 faad videoparsersbad audioparsers codecalpha ossaudio \
               vorbis flac mpg123 ogg subenc subparse debugutilsbad deinterlace videofilter
# OpenGL ES for Linux programs, drawn on the CPU (the OS has no GPU driver for them): Mesa's llvmpipe
# behind glvnd's libEGL/libGLESv2, from the build machine's libegl-mesa0, mesa-libgallium and libgles2.
# WebKit paints pages on the CPU either way, but some pages switch it to its composited mode, whose
# compositor (ThreadedCompositor) needs a GL context for every frame; without one such a page stops
# updating (it happened on YouTube). About 190 MB with LLVM.
# Without Mesa on the build machine: a stand-in libEGL.so.1 (samples/linux-webkitgtk/stub) that opens
# displays and refuses contexts, so WebKit at least starts and draws ordinary pages.
MESA_EGL := /usr/lib/x86_64-linux-gnu/libEGL_mesa.so.0
LXMESA := $(if $(LXWEBKITGTK),$(if $(wildcard $(MESA_EGL)),y))
LXEGL := $(if $(or $(LXWEBKITGTK)$(LXWPE)),$(LXROOT)/Linux/usr/lib/x86_64-linux-gnu/$(if $(LXMESA),.egl-mesa,.egl-stub))
$(LXROOT)/Linux/usr/lib/x86_64-linux-gnu/.egl-mesa: $(LXGTK) $(LXWEBKITGTK)
	@mkdir -p $(dir $@) $(LXROOT)/Linux/usr/share/glvnd/egl_vendor.d
	@for l in libEGL.so.1 libGLESv2.so.2 libGLdispatch.so.0 libEGL_mesa.so.0; do cp -L /usr/lib/x86_64-linux-gnu/$$l $(dir $@); done
	@for lib in $$(ldd $(MESA_EGL) /usr/lib/x86_64-linux-gnu/libGLESv2.so.2 | awk '/=> \// { print $$3 }' | sort -u); do cp -L $$lib $(dir $@); done
	cp /usr/share/glvnd/egl_vendor.d/50_mesa.json $(LXROOT)/Linux/usr/share/glvnd/egl_vendor.d/
	@touch $@
$(LXROOT)/Linux/usr/lib/x86_64-linux-gnu/.egl-stub: samples/linux-webkitgtk/stub/libEGL.c $(LXGTK) $(LXWEBKITGTK) $(LXWPE)
	gcc -shared -fPIC -O2 -Wall -fvisibility=hidden -Wl,-soname,libEGL.so.1 -o $(dir $@)libEGL.so.1 $< -ldl
	@touch $@
# Emulator frontends (samples/linux-emu): WRLD NES on Agnes and WRLD mGBA on the
# mGBA 0.10.5 core.  Both talk directly to /dev/wrld/window and /dev/dsp and are
# static PIE with musl when musl-gcc is available.
EMUCC := $(if $(MUSLCC),$(MUSLCC),gcc)
EMU_LDFLAGS := $(if $(MUSLCC),-static-pie,)
EMU_CFLAGS := -O3 -DNDEBUG -fomit-frame-pointer -Wall -Wextra -Wno-unused-parameter -Wno-sign-compare -Wno-unused-function -std=gnu11
MGBA := samples/linux-emu/mgba
MGBA_SRC := $(addprefix $(MGBA)/src/core/,bitmap-cache.c cache-set.c cheats.c config.c core.c directories.c input.c interface.c library.c lockstep.c log.c map-cache.c mem-search.c rewind.c serialize.c sync.c thread.c tile-cache.c timing.c) \
            $(addprefix $(MGBA)/src/gba/,audio.c bios.c cart/ereader.c cart/gpio.c cart/matrix.c cart/vfame.c cheats.c cheats/codebreaker.c cheats/gameshark.c cheats/parv3.c core.c dma.c gba.c hle-bios.c input.c io.c memory.c overrides.c renderers/cache-set.c renderers/common.c renderers/gl.c renderers/software-bg.c renderers/software-mode0.c renderers/software-obj.c renderers/video-software.c savedata.c serialize.c sharkport.c sio.c sio/gbp.c sio/joybus.c timer.c video.c) \
            $(addprefix $(MGBA)/src/gb/,audio.c cheats.c core.c gb.c input.c io.c mbc.c memory.c overrides.c serialize.c renderers/cache-set.c renderers/software.c sio.c timer.c video.c) \
            $(addprefix $(MGBA)/src/sm83/,decoder.c isa-sm83.c sm83.c) \
            $(addprefix $(MGBA)/src/arm/,arm.c decoder-arm.c decoder.c decoder-thumb.c isa-arm.c isa-thumb.c) \
            $(addprefix $(MGBA)/src/util/,circle-buffer.c configuration.c convolve.c crc32.c elf-read.c export.c formatting.c gbk-table.c hash.c patch.c patch-fast.c patch-ips.c patch-ups.c png-io.c ring-fifo.c string.c table.c text-codec.c vfs.c) \
            $(addprefix $(MGBA)/src/util/vfs/,vfs-dirent.c vfs-fd.c vfs-fifo.c vfs-mem.c) \
            $(MGBA)/src/platform/posix/memory.c $(MGBA)/src/third-party/inih/ini.c \
            $(MGBA)/src/third-party/blip_buf/blip_buf.c $(MGBA)/version.c
MGBA_OBJDIR := $(BUILD)/linux-emu/mgba
MGBA_OBJ := $(patsubst $(MGBA)/%.c,$(MGBA_OBJDIR)/%.o,$(MGBA_SRC))
MGBA_CFLAGS := $(EMU_CFLAGS) -w -D_GNU_SOURCE -DMINIMAL_CORE=2 -DM_CORE_GBA -DM_CORE_GB -DCOLOR_16_BIT -DCOLOR_5_6_5 \
               -DDISABLE_THREADING -DMGBA_STANDALONE -DHAVE_STRDUP=1 -DHAVE_STRNDUP=1 -DHAVE_LOCALE=1 -DHAVE_USELOCALE=1 \
               -DHAVE_STRTOF_L=1 -DHAVE_LOCALTIME_R=1 -I$(MGBA)/include -I$(MGBA)/src
$(MGBA_OBJDIR)/%.o: $(MGBA)/%.c
	@mkdir -p $(dir $@)
	$(EMUCC) $(MGBA_CFLAGS) -c -o $@ $<
# WRLD Atari (Stella 2014 / Atari800 / ProSystem) and WRLD ColecoVision
# (JollyCV).  The Atari frontend is a small dispatcher plus one static
# binary per core; the core sources are vendored under samples/linux-emu.
EMU_CORE_CFLAGS := $(EMU_CFLAGS) -w -D_GNU_SOURCE
STELLA_DIR := samples/linux-emu/stella2014
ATARI800_DIR := samples/linux-emu/atari800
PROSYSTEM_DIR := samples/linux-emu/prosystem
JOLLYCV_DIR := samples/linux-emu/jollycv
include $(STELLA_DIR)/sources.mk
include $(ATARI800_DIR)/sources.mk
include $(PROSYSTEM_DIR)/sources.mk
include $(JOLLYCV_DIR)/sources.mk
STELLA_OBJDIR := $(BUILD)/linux-emu/stella
STELLA_CXX_OBJ := $(patsubst $(STELLA_DIR)/%.cxx,$(STELLA_OBJDIR)/%.o,$(STELLA_CXX_SOURCES))
STELLA_C_OBJ := $(patsubst $(STELLA_DIR)/%.c,$(STELLA_OBJDIR)/%.o,$(STELLA_C_SOURCES))
STELLA_INC := -I$(STELLA_DIR) -I$(STELLA_DIR)/stella/src -I$(STELLA_DIR)/stella/stubs \
              -I$(STELLA_DIR)/stella/src/emucore -I$(STELLA_DIR)/stella/src/common \
              -I$(STELLA_DIR)/stella/src/gui -I$(STELLA_DIR)/libretro-common/include
STELLA_COMMON := -O3 -D__LIBRETRO__ -DINLINE=inline -DHAVE_STDINT_H -DNDEBUG -fomit-frame-pointer -w $(STELLA_INC)
$(STELLA_OBJDIR)/%.o: $(STELLA_DIR)/%.cxx
	@mkdir -p $(dir $@)
	g++ -std=gnu++11 -fexceptions -fno-rtti $(STELLA_COMMON) -c -o $@ $<
$(STELLA_OBJDIR)/%.o: $(STELLA_DIR)/%.c
	@mkdir -p $(dir $@)
	gcc -std=gnu11 $(STELLA_COMMON) -c -o $@ $<

ATARI800_OBJDIR := $(BUILD)/linux-emu/atari800
ATARI800_OBJ := $(patsubst $(ATARI800_DIR)/%.c,$(ATARI800_OBJDIR)/%.o,$(ATARI800_SOURCES))
ATARI800_CFLAGS := $(EMU_CORE_CFLAGS) -D__LIBRETRO__ -DINLINE=inline -DHAVE_CONFIG_H \
                   -I$(ATARI800_DIR) -I$(ATARI800_DIR)/atari800/src -I$(ATARI800_DIR)/libretro \
                   -I$(ATARI800_DIR)/libretro/libretro-common/include \
                   -I$(ATARI800_DIR)/libretro/libretro-common/include/compat/zlib \
                   -I$(ATARI800_DIR)/deps/zlib
$(ATARI800_OBJDIR)/%.o: $(ATARI800_DIR)/%.c
	@mkdir -p $(dir $@)
	$(EMUCC) $(ATARI800_CFLAGS) -c -o $@ $<

PROSYSTEM_OBJDIR := $(BUILD)/linux-emu/prosystem
PROSYSTEM_OBJ := $(patsubst $(PROSYSTEM_DIR)/%.c,$(PROSYSTEM_OBJDIR)/%.o,$(PROSYSTEM_SOURCES))
PROSYSTEM_CFLAGS := $(EMU_CORE_CFLAGS) -D__LIBRETRO__ -I$(PROSYSTEM_DIR)/core -I$(PROSYSTEM_DIR)/libretro-common/include
$(PROSYSTEM_OBJDIR)/%.o: $(PROSYSTEM_DIR)/%.c
	@mkdir -p $(dir $@)
	$(EMUCC) $(PROSYSTEM_CFLAGS) -c -o $@ $<

JOLLYCV_OBJDIR := $(BUILD)/linux-emu/jollycv
JOLLYCV_OBJ := $(patsubst $(JOLLYCV_DIR)/%.c,$(JOLLYCV_OBJDIR)/%.o,$(JOLLYCV_SOURCES))
JOLLYCV_CFLAGS := $(EMU_CORE_CFLAGS) -fsigned-char -D__LIBRETRO__ -I$(JOLLYCV_DIR)/deps \
                  -I$(JOLLYCV_DIR)/src -I$(JOLLYCV_DIR)/libretro -I$(JOLLYCV_DIR)/src/m6502 -I$(JOLLYCV_DIR)/src/z80
$(JOLLYCV_OBJDIR)/%.o: $(JOLLYCV_DIR)/%.c
	@mkdir -p $(dir $@)
	$(EMUCC) $(JOLLYCV_CFLAGS) -c -o $@ $<

# WRLD Snes9x: Super Nintendo libretro core (Snes9x license).  Built static with
# the system g++ like the Stella 2014 frontend.
SNES_DIR := samples/linux-emu/snes9x
SNES_COMM := $(SNES_DIR)/libretro/libretro-common
SNES_OBJDIR := $(BUILD)/linux-emu/snes9x
SNES_CORE_C_SRC := $(addprefix $(SNES_DIR)/,c4emu.c msu1.c zipfile.c srtc.c obc1.c bsflash.c tile.c bsx.c \
                   spc7110.c fxemu.c sdd1.c seta.c sa1hw.c dsp.c filter/snes_ntsc.c)
SNES_COMM_C_SRC := $(addprefix $(SNES_COMM)/,compat/compat_posix_string.c compat/compat_strcasestr.c compat/compat_snprintf.c \
                   compat/compat_strl.c compat/fopen_utf8.c encodings/encoding_utf.c encodings/encoding_crc32.c \
                   encodings/encoding_deflate.c features/features_cpu.c file/file_path.c file/file_path_io.c \
                   streams/file_stream.c streams/file_stream_transforms.c string/rstrtod.c string/stdstring.c \
                   time/rtime.c vfs/vfs_implementation.c vfs/vfs_hybrid.c file/retro_dirent.c)
SNES_CXX_SRC := $(addprefix $(SNES_DIR)/,apu/apu.cpp apu/bapu/dsp/sdsp.cpp apu/bapu/smp/smp.cpp \
                apu/bapu/smp/smp_state.cpp cheats2.cpp clip.cpp controls.cpp cpu.cpp cpuexec.cpp cpuops.cpp \
                crosshairs.cpp dma.cpp gfx.cpp globals.cpp loadzip.cpp memmap.cpp ppu.cpp sa1.cpp sa1cpu.cpp \
                snapshot.cpp sha256.cpp bml.cpp fscompat.cpp libretro/libretro.cpp)
SNES_C_OBJ := $(patsubst $(SNES_DIR)/%.c,$(SNES_OBJDIR)/%.o,$(SNES_CORE_C_SRC)) \
              $(patsubst $(SNES_COMM)/%.c,$(SNES_OBJDIR)/common/%.o,$(SNES_COMM_C_SRC))
SNES_CXX_OBJ := $(patsubst $(SNES_DIR)/%.cpp,$(SNES_OBJDIR)/%.o,$(SNES_CXX_SRC))
SNES_INC := -I$(SNES_DIR) -I$(SNES_DIR)/apu -I$(SNES_DIR)/apu/bapu -I$(SNES_DIR)/libretro -I$(SNES_COMM)/include
SNES_CFLAGS := $(EMU_CORE_CFLAGS) -D__LIBRETRO__ -DALLOW_CPU_OVERCLOCK -DSKIP_STDIO_REDEFINES $(SNES_INC)
SNES_CXXFLAGS := -O3 -DNDEBUG -fomit-frame-pointer -fno-rtti -fno-exceptions -fno-strict-aliasing \
                 -w -D_GNU_SOURCE -D__LIBRETRO__ -DALLOW_CPU_OVERCLOCK -DSKIP_STDIO_REDEFINES -DHAVE_STRINGS_H $(SNES_INC)
$(SNES_OBJDIR)/%.o: $(SNES_DIR)/%.c
	@mkdir -p $(dir $@)
	gcc $(SNES_CFLAGS) -c -o $@ $<
$(SNES_OBJDIR)/common/%.o: $(SNES_COMM)/%.c
	@mkdir -p $(dir $@)
	gcc $(SNES_CFLAGS) -c -o $@ $<
$(SNES_OBJDIR)/%.o: $(SNES_DIR)/%.cpp
	@mkdir -p $(dir $@)
	g++ $(SNES_CXXFLAGS) -c -o $@ $<

LXEMU := $(LXROOT)/Linux/usr/local/bin/wrldnes $(LXROOT)/Linux/usr/local/bin/wrldmgba \
         $(LXROOT)/Linux/usr/local/bin/wrldatari $(LXROOT)/Linux/usr/local/bin/wrldatari2600 \
         $(LXROOT)/Linux/usr/local/bin/wrldatari800 $(LXROOT)/Linux/usr/local/bin/wrldatari7800 \
         $(LXROOT)/Linux/usr/local/bin/wrldcoleco $(LXROOT)/Linux/usr/local/bin/wrldsnes
$(LXROOT)/Linux/usr/local/bin/wrldnes: samples/linux-emu/wrldnes.c samples/linux-emu/emu_common.h samples/linux-emu/agnes/agnes.c samples/linux-emu/agnes/agnes.h samples/linux-gnome/wrldwin.h
	@mkdir -p $(dir $@)
	$(EMUCC) $(EMU_CFLAGS) -Wno-type-limits -Isamples/linux-emu -o $@ samples/linux-emu/wrldnes.c $(EMU_LDFLAGS) -lm
ifeq ($(MUSLCC),)
	@for lib in $$(ldd $@ | awk '/=> \// { print $$3 }'); do cp -L $$lib $(LXROOT)/Linux/usr/lib/x86_64-linux-gnu/; done
	@mkdir -p $(LXROOT)/Linux/usr/lib64 && cp -L /lib64/ld-linux-x86-64.so.2 $(LXROOT)/Linux/usr/lib64/
endif
$(LXROOT)/Linux/usr/local/bin/wrldmgba: samples/linux-emu/wrldmgba.c samples/linux-emu/emu_common.h $(MGBA_OBJ) samples/linux-gnome/wrldwin.h
	@mkdir -p $(dir $@)
	$(EMUCC) $(MGBA_CFLAGS) -Isamples/linux-emu -o $@ samples/linux-emu/wrldmgba.c $(MGBA_OBJ) $(EMU_LDFLAGS) -lm
ifeq ($(MUSLCC),)
	@for lib in $$(ldd $@ | awk '/=> \// { print $$3 }'); do cp -L $$lib $(LXROOT)/Linux/usr/lib/x86_64-linux-gnu/; done
	@mkdir -p $(LXROOT)/Linux/usr/lib64 && cp -L /lib64/ld-linux-x86-64.so.2 $(LXROOT)/Linux/usr/lib64/
endif
$(LXROOT)/Linux/usr/local/bin/wrldatari: samples/linux-emu/wrldatari.c
	@mkdir -p $(dir $@)
	$(EMUCC) $(EMU_CFLAGS) -o $@ samples/linux-emu/wrldatari.c $(EMU_LDFLAGS)
ifeq ($(MUSLCC),)
	@for lib in $$(ldd $@ | awk '/=> \// { print $$3 }'); do cp -L $$lib $(LXROOT)/Linux/usr/lib/x86_64-linux-gnu/; done
	@mkdir -p $(LXROOT)/Linux/usr/lib64 && cp -L /lib64/ld-linux-x86-64.so.2 $(LXROOT)/Linux/usr/lib64/
endif
$(LXROOT)/Linux/usr/local/bin/wrldatari2600: samples/linux-emu/wrldatari2600.c samples/linux-emu/emu_libretro.h samples/linux-emu/emu_common.h $(STELLA_CXX_OBJ) $(STELLA_C_OBJ) samples/linux-gnome/wrldwin.h
	@mkdir -p $(dir $@) $(BUILD)/linux-emu
	gcc -O2 -std=gnu11 -D_GNU_SOURCE -w -I$(STELLA_DIR)/libretro-common/include -c samples/linux-emu/wrldatari2600.c -o $(BUILD)/linux-emu/wrldatari2600.o
	g++ -static-pie -o $@ $(BUILD)/linux-emu/wrldatari2600.o $(STELLA_CXX_OBJ) $(STELLA_C_OBJ) -lm -pthread
$(LXROOT)/Linux/usr/local/bin/wrldatari800: samples/linux-emu/wrldatari800.c samples/linux-emu/emu_libretro.h samples/linux-emu/emu_common.h $(ATARI800_OBJ) samples/linux-gnome/wrldwin.h
	@mkdir -p $(dir $@) $(BUILD)/linux-emu
	$(EMUCC) $(EMU_CFLAGS) -w -I$(ATARI800_DIR)/libretro/libretro-common/include -c samples/linux-emu/wrldatari800.c -o $(BUILD)/linux-emu/wrldatari800.o
	$(EMUCC) $(EMU_LDFLAGS) -o $@ $(BUILD)/linux-emu/wrldatari800.o $(ATARI800_OBJ) -lm
ifeq ($(MUSLCC),)
	@for lib in $$(ldd $@ | awk '/=> \// { print $$3 }'); do cp -L $$lib $(LXROOT)/Linux/usr/lib/x86_64-linux-gnu/; done
	@mkdir -p $(LXROOT)/Linux/usr/lib64 && cp -L /lib64/ld-linux-x86-64.so.2 $(LXROOT)/Linux/usr/lib64/
endif
$(LXROOT)/Linux/usr/local/bin/wrldatari7800: samples/linux-emu/wrldatari7800.c samples/linux-emu/emu_libretro.h samples/linux-emu/emu_common.h $(PROSYSTEM_OBJ) samples/linux-gnome/wrldwin.h
	@mkdir -p $(dir $@) $(BUILD)/linux-emu
	$(EMUCC) $(EMU_CFLAGS) -w -I$(PROSYSTEM_DIR)/libretro-common/include -c samples/linux-emu/wrldatari7800.c -o $(BUILD)/linux-emu/wrldatari7800.o
	$(EMUCC) $(EMU_LDFLAGS) -o $@ $(BUILD)/linux-emu/wrldatari7800.o $(PROSYSTEM_OBJ) -lm
ifeq ($(MUSLCC),)
	@for lib in $$(ldd $@ | awk '/=> \// { print $$3 }'); do cp -L $$lib $(LXROOT)/Linux/usr/lib/x86_64-linux-gnu/; done
	@mkdir -p $(LXROOT)/Linux/usr/lib64 && cp -L /lib64/ld-linux-x86-64.so.2 $(LXROOT)/Linux/usr/lib64/
endif
$(LXROOT)/Linux/usr/local/bin/wrldcoleco: samples/linux-emu/wrldcoleco.c samples/linux-emu/emu_libretro.h samples/linux-emu/emu_common.h $(JOLLYCV_OBJ) samples/linux-gnome/wrldwin.h
	@mkdir -p $(dir $@) $(BUILD)/linux-emu
	$(EMUCC) $(EMU_CFLAGS) -w -I$(JOLLYCV_DIR)/libretro -c samples/linux-emu/wrldcoleco.c -o $(BUILD)/linux-emu/wrldcoleco.o
	$(EMUCC) $(EMU_LDFLAGS) -o $@ $(BUILD)/linux-emu/wrldcoleco.o $(JOLLYCV_OBJ) -lm
ifeq ($(MUSLCC),)
	@for lib in $$(ldd $@ | awk '/=> \// { print $$3 }'); do cp -L $$lib $(LXROOT)/Linux/usr/lib/x86_64-linux-gnu/; done
	@mkdir -p $(LXROOT)/Linux/usr/lib64 && cp -L /lib64/ld-linux-x86-64.so.2 $(LXROOT)/Linux/usr/lib64/
endif
$(LXROOT)/Linux/usr/local/bin/wrldsnes: samples/linux-emu/wrldsnes.c samples/linux-emu/emu_libretro.h samples/linux-emu/emu_common.h $(SNES_C_OBJ) $(SNES_CXX_OBJ) samples/linux-gnome/wrldwin.h
	@mkdir -p $(dir $@) $(BUILD)/linux-emu
	gcc -O3 -DNDEBUG -std=gnu11 -D_GNU_SOURCE -w $(SNES_INC) -c samples/linux-emu/wrldsnes.c -o $(BUILD)/linux-emu/wrldsnes.o
	g++ -static-pie -pthread -o $@ $(BUILD)/linux-emu/wrldsnes.o $(SNES_C_OBJ) $(SNES_CXX_OBJ) -lm
# the build machine's BusyBox, when it is position-independent (Debian/Ubuntu's "busybox" package; their
# "busybox-static" is linked at a fixed address in the low 4 GiB, which the kernel keeps for itself)
LXBUSYBOX := $(firstword $(foreach b,/usr/bin/busybox /bin/busybox,$(if $(wildcard $(b)),$(if $(shell readelf -h $(b) 2>/dev/null | grep -q DYN && echo pie),$(b)))))
$(LXROOT)/.stamp: $(LXBUSYBOX) tools/gen_busybox_links.py $(LXBINS) $(LXCXX) $(LXGNOME) $(LXMEDIA) $(LXFONTCONF) $(LXWEBKIT) $(LXWAYLAND) $(LXGTK) $(LXWEBKITGTK) $(LXWPE) $(LXEGL) $(LXEMU)
	@mkdir -p $(LXROOT)/Linux/usr/lib/x86_64-linux-gnu $(LXROOT)/Linux/usr/lib64 $(LXROOT)/Linux/tmp $(LXROOT)/Linux/var/tmp $(LXROOT)/Linux/home/user $(LXROOT)/Linux/etc
ifneq ($(MUSLCC),)
	@echo "  linux userland: musl static PIE ($(MUSLCC)); no libc is shipped"
else
	cp -L /lib/x86_64-linux-gnu/libc.so.6 $(LXROOT)/Linux/usr/lib/x86_64-linux-gnu/
	cp -L /lib64/ld-linux-x86-64.so.2 $(LXROOT)/Linux/usr/lib64/
	@echo "  linux userland: glibc from this machine (install musl-tools for a self-contained build)"
endif
	printf 'root:x:0:0:root:/root:/bin/sh\nuser:x:1000:1000:User:/home/user:/bin/sh\n' > $(LXROOT)/Linux/etc/passwd
	printf 'root:x:0:\nuser:x:1000:\n' > $(LXROOT)/Linux/etc/group
	printf 'wrld\n' > $(LXROOT)/Linux/etc/hostname
	@# /bin/sh for Linux programs: the build machine's BusyBox (Debian/Ubuntu: busybox) as /usr/bin/busybox,
	@# with the libraries it loads, and a stub script for each of its commands (sh, ls, sed, grep, awk...):
	@# the file system has no symbolic links, and "#!/usr/bin/busybox" runs the command the path names
	@if [ -n "$(LXBUSYBOX)" ]; then mkdir -p $(LXROOT)/Linux/usr/bin $(LXROOT)/Linux/usr/lib/x86_64-linux-gnu $(LXROOT)/Linux/usr/lib64 && \
	  cp -L $(LXBUSYBOX) $(LXROOT)/Linux/usr/bin/busybox && \
	  for lib in $$(ldd $(LXBUSYBOX) | awk '/=> \// { print $$3 }'); do cp -L $$lib $(LXROOT)/Linux/usr/lib/x86_64-linux-gnu/; done && \
	  cp -L /lib64/ld-linux-x86-64.so.2 $(LXROOT)/Linux/usr/lib64/ && \
	  python3 tools/gen_busybox_links.py $(LXBUSYBOX) $(LXROOT)/Linux; \
	else echo "  linux userland: no BusyBox on this machine (apt install busybox): Linux programs get no /bin/sh"; fi
	@# the Debian packages those files come from, for the package installer's dependency checks
	python3 tools/gen_lx_packages.py $(LXROOT)/Linux
	@touch $@

# initrd = rootfs/ plus the boot files Setup copies to the disk. The core archive
# omits the large Linux userland and gives low-memory/recovery boots a real root.
$(BUILD)/initrd-core.tar: $(SYS)/boot/wrld.kpt $(LIMINE_STAGE) $(GRUB_STAGE) FORCE
	@mkdir -p $(BUILD)
	@if [ -z "$(GRUB_STAGE)" ]; then rm -rf $(SYS)/boot/grub; fi
	tar --format=ustar -cf $@ -C rootfs . -C $(CURDIR)/$(SYS) boot $(if $(and $(filter x86_64,$(ARCH)),$(wildcard rootfs64)),-C $(CURDIR)/rootfs64 .)

$(BUILD)/initrd.tar: $(SYS)/boot/wrld.kpt $(LIMINE_STAGE) $(GRUB_STAGE) $(if $(filter x86_64,$(ARCH)),$(LXROOT)/.stamp) FORCE
	@mkdir -p $(BUILD)
	@if [ -z "$(GRUB_STAGE)" ]; then rm -rf $(SYS)/boot/grub; fi
	tar --format=ustar -cf $@ -C rootfs . -C $(CURDIR)/$(SYS) boot $(if $(and $(filter x86_64,$(ARCH)),$(wildcard rootfs64)),-C $(CURDIR)/rootfs64 .) $(if $(filter x86_64,$(ARCH)),-C $(CURDIR)/$(LXROOT) Linux)

# Single-edition ISO (wrldos64.iso or wrldos32.iso), booted by Limine.
$(ISO): $(KERNEL_SHIP) $(BUILD)/initrd.tar $(BUILD)/initrd-core.tar $(LIMINE_READY) $(LIMINE_ISO_CONF) $(LIMINE_STAGE)
	rm -rf $(BUILD)/iso
	mkdir -p $(BUILD)/iso/boot/limine $(BUILD)/iso/EFI/BOOT
	cp $(KERNEL_SHIP) $(BUILD)/iso/boot/wrld.elf
	cp $(BUILD)/initrd.tar $(BUILD)/iso/boot/initrd.tar
	cp $(BUILD)/initrd-core.tar $(BUILD)/iso/boot/initrd-core.tar
	cp $(LIMINE_ISO_CONF) $(BUILD)/iso/boot/limine/limine.conf
	cp $(LIMINE_DIR)/limine-bios.sys $(LIMINE_DIR)/limine-bios-cd.bin $(LIMINE_DIR)/limine-uefi-cd.bin \
		$(LIMINE_DIR)/LICENSE $(LIMINE_DIR)/3RDPARTY.md $(BUILD)/iso/boot/limine/
	cp $(LIMINE_DIR)/BOOTX64.EFI $(LIMINE_DIR)/BOOTIA32.EFI $(BUILD)/iso/EFI/BOOT/
	xorriso -as mkisofs -R -r -J -V THE_WRLD_OS \
		-b boot/limine/limine-bios-cd.bin -no-emul-boot -boot-load-size 4 -boot-info-table \
		-hfsplus -apm-block-size 2048 --efi-boot boot/limine/limine-uefi-cd.bin \
		-efi-boot-part --efi-boot-image --protective-msdos-label \
		-o $@ $(BUILD)/iso
	$(LIMINE_DIR)/limine bios-install $@

# live session from the CD (nothing is saved)
run: $(ISO)
	$(QEMU) -cdrom $(ISO)

run-headless: $(ISO)
	$(QEMU) -cdrom $(ISO) -display none

# a blank hard disk for installing to
disk: $(DISK)
$(DISK):
	truncate -s $(DISK_MB)M $@

# CD + hard disk: choose "Install THE WRLD OS" in the boot menu (or use the
# desktop icon). Once installed, the CD menu boots the hard disk by default.
run-install: $(ISO) $(DISK)
	$(QEMU) -cdrom $(ISO) -drive file=$(DISK),format=raw,if=ide,index=0 -boot d

# boot the installed system from the hard disk alone
run-disk: $(DISK)
	$(QEMU) -drive file=$(DISK),format=raw,if=ide,index=0 -boot c

check-tools:
	@for t in $(NASM) $(CC) xorriso python3 curl sha256sum qemu-system-i386; do \
	  if command -v $$t >/dev/null 2>&1; then echo "  ok       $$t"; else echo "  MISSING  $$t"; fi; done
	@echo "  ok       Limine $(LIMINE_VERSION) (downloaded and built on demand)"
	@if command -v $(GRUB_MKRESCUE) >/dev/null 2>&1; then echo "  ok       optional GRUB fallback ($(GRUB_MKRESCUE))"; else echo "  optional GRUB fallback not installed (grub-mkrescue: wrldos-grub.iso and NTFS fallback)"; fi
	@if command -v $(CARGO) >/dev/null 2>&1; then echo "  ok       $(CARGO)"; else echo "  MISSING  $(CARGO) (Rust: https://rustup.rs)"; fi
	@for t in x86_64-unknown-none i586-unknown-linux-gnu; do \
	  if rustup target list --installed 2>/dev/null | grep -qx $$t; then echo "  ok       Rust target $$t"; else echo "  MISSING  Rust target $$t (rustup target add $$t)"; fi; done

# the HID report-format code (rust/src/usbdesc.rs) touches no hardware: check it on this machine
check-hid:
	@mkdir -p build64
	cd rust && cargo build --release --quiet
	$(CC) -std=gnu11 -O1 -Wall -Wextra -D__x86_64__ -Isrc/include -Wl,--gc-sections -o build64/hidtest tools/hidtest.c rust/target/release/libwrldrs.a -lpthread -ldl -lm
	./build64/hidtest

# Movie Maker's project model and renderer have host-side tests with no OS or hardware dependency.
check-wmm:
	@mkdir -p build64
	$(CC) -std=gnu11 -O1 -Wall -Wextra -DWMM_HOST_TEST -Isrc/apps/moviemaker -Ithird_party/oggvorbis/include -Ithird_party/oggvorbis/lib -Ithird_party/shine -Ithird_party/minih264 -Ithird_party/minimp4 -o build64/wmmtest tools/wmmtest.c src/apps/moviemaker/wmm_fx.c src/apps/moviemaker/wmm_proj.c src/apps/moviemaker/wmm_export.c src/media/mp4mux.c $(SHINE_SRC) $(VORBIS_SRC) -lm
	./build64/wmmtest

# the USB audio descriptor parser touches no hardware either
check-audio:
	@mkdir -p build64
	cd rust && cargo build --release --quiet
	$(CC) -std=gnu11 -O1 -Wall -Wextra -D__x86_64__ -Isrc/include -Wl,--gc-sections -o build64/uactest tools/uactest.c rust/target/release/libwrldrs.a -lpthread -ldl -lm
	./build64/uactest

# HDA routing/verb helpers are pure and touch no hardware
check-hda: build64/hdatest
	./build64/hdatest

# ACPI MADT/SRAT processor topology parsing (64/128 processors, x2APIC, SRAT)
build64/acpitest: tools/acpitest.c src/kernel/acpi_tables.c src/include/acpi_tables.h $(wildcard src/include/*.h)
	@mkdir -p build64
	$(HOSTCC) $(SHADER_HOST_FLAGS) -o $@ tools/acpitest.c src/kernel/acpi_tables.c
check-acpi: build64/acpitest
	./build64/acpitest

# Timing/easing code is shared by all shell effects and has no hardware access.
check-animations:
	@mkdir -p build64
	$(CC) -std=gnu11 -O2 -Wall -Wextra -Isrc/include -o build64/animationtest tools/animationtest.c
	./build64/animationtest

check-composite:
	@mkdir -p build64
	$(CC) -std=gnu11 -O2 -Wall -Wextra -Isrc/include -o build64/compositetest tools/compositetest.c src/gui/composite.c
	./build64/compositetest

# Native CPU/GPU shader, framebuffer and SVGA transport tests; fixtures are checked in,
# so normal tests need only a host C compiler and libm, not FXC/DXC/LLVM.
HOSTCC ?= cc
SHADER_HOST_FLAGS := -std=gnu11 -O2 -fno-builtin -Wall -Wextra -Wno-unused-function \
                     -Wno-unused-parameter -Wno-sign-compare -Wno-missing-field-initializers -Wno-misleading-indentation \
                     -Isrc/include -Isrc/win32
# the DXBC/DXIL loaders and the interpreter are Rust (rust/src/dxbc.rs, dxil.rs): the host
# build of the library provides them, allocating with the test programs' kmalloc
SHADER_CORE := src/win32/shader_gpu.c src/win32/shader_abi.c rust/target/release/libwrldrs.a
SHADER_HEADERS := src/win32/dxbc.h src/win32/shader_priv.h src/win32/shader_gpu.h src/include/gpu3d.h samples/d3d10cube_shaders.h samples/d3d10cube_modern_shaders.h
$(BUILD)/win32/d3d10.o $(BUILD)/win32/d3d11.o: src/win32/dxbc.h src/win32/d3d11_methods.h
rust/target/release/libwrldrs.a: FORCE
	cd rust && cargo build --release --quiet
build64/shadertest: tools/shadertest.c $(SHADER_CORE) $(SHADER_HEADERS) $(wildcard tools/shaders/*)
	@mkdir -p build64
	$(HOSTCC) $(SHADER_HOST_FLAGS) -Wl,--gc-sections -o $@ tools/shadertest.c $(SHADER_CORE) -lpthread -ldl -lm
build64/d3d10test: tools/d3d10test.c tools/shadertest.c src/win32/d3d10.c $(SHADER_CORE) $(SHADER_HEADERS) $(wildcard tools/shaders/*)
	@mkdir -p build64
	$(HOSTCC) $(SHADER_HOST_FLAGS) -Wl,--gc-sections -o $@ tools/d3d10test.c $(SHADER_CORE) -lpthread -ldl -lm
build64/shadergputest: tools/shadergputest.c tools/shadertest.c $(SHADER_CORE) $(SHADER_HEADERS) $(wildcard tools/shaders/*)
	@mkdir -p build64
	$(HOSTCC) $(SHADER_HOST_FLAGS) -Wl,--gc-sections -o $@ tools/shadergputest.c $(SHADER_CORE) -lpthread -ldl -lm
build64/virgltest: tools/virgltest.c src/kernel/gpu3d_virgl.c src/include/gpu3d.h src/include/virtgpu.h $(wildcard src/include/*.h)
	@mkdir -p build64
	$(HOSTCC) $(SHADER_HOST_FLAGS) -DVIRGL_HOST_TEST -o $@ tools/virgltest.c src/kernel/gpu3d_virgl.c
build64/svgatest: tools/svgatest.c src/kernel/video.c src/kernel/pci_resource.c src/gui/basicfb.c $(wildcard src/include/*.h)
	@mkdir -p build64
	$(HOSTCC) $(SHADER_HOST_FLAGS) -o $@ tools/svgatest.c src/kernel/pci_resource.c src/gui/basicfb.c
build64/hdatest: tools/hdatest.c src/kernel/hda_route.c src/include/hda_route.h src/include/hda_verbs.h $(wildcard src/include/*.h)
	@mkdir -p build64
	$(HOSTCC) $(SHADER_HOST_FLAGS) -o $@ tools/hdatest.c src/kernel/hda_route.c
# Intel Gen9 bring-up driver: PCI matching, BAR mapping, forcewake sequencing,
# bounded timeouts and the "MMIO only below the GTT half" rule, all mocked.
build64/intelgputest: tools/intelgputest.c src/kernel/intelgpu.c src/kernel/intelgpu_gtt.c src/kernel/intelgpu_cmd.c src/kernel/intelgpu_display.c src/kernel/intelgpu_modeset.c src/kernel/modeset.c src/kernel/intelgpu_3d.c src/kernel/intelgpu_3d_backend.c src/kernel/intelgpu_3d_eu.c src/include/intelgpu.h src/include/intelgpu_internal.h src/include/modeset.h $(wildcard src/include/*.h)
	@mkdir -p build64
	$(HOSTCC) $(SHADER_HOST_FLAGS) -DINTELGPU_HOST_TEST -o $@ tools/intelgputest.c src/kernel/intelgpu.c src/kernel/intelgpu_gtt.c src/kernel/intelgpu_cmd.c src/kernel/intelgpu_display.c src/kernel/intelgpu_modeset.c src/kernel/modeset.c src/kernel/intelgpu_3d.c src/kernel/intelgpu_3d_backend.c src/kernel/intelgpu_3d_eu.c
build64/intelgpu_eutest: tools/intelgpu_eutest.c src/kernel/intelgpu_3d_eu.c src/include/intelgpu_3d_eu.h $(wildcard src/include/*.h)
	@mkdir -p build64
	$(HOSTCC) $(SHADER_HOST_FLAGS) -o $@ tools/intelgpu_eutest.c src/kernel/intelgpu_3d_eu.c
build64/intelgpu_3dtest: tools/intelgpu_3dtest.c src/kernel/intelgpu_3d_backend.c src/kernel/intelgpu_3d_eu.c src/include/intelgpu_3d_backend.h src/include/intelgpu_3d_eu.h $(wildcard src/include/*.h)
	@mkdir -p build64
	$(HOSTCC) $(SHADER_HOST_FLAGS) -o $@ tools/intelgpu_3dtest.c src/kernel/intelgpu_3d_backend.c src/kernel/intelgpu_3d_eu.c
build64/modesettest: tools/modesettest.c src/kernel/modeset.c src/include/modeset.h $(wildcard src/include/*.h)
	@mkdir -p build64
	$(HOSTCC) $(SHADER_HOST_FLAGS) -o $@ tools/modesettest.c src/kernel/modeset.c
build64/gpudetecttest: tools/gpudetecttest.c src/kernel/gpudetect.c src/include/gpudetect.h $(wildcard src/include/*.h)
	@mkdir -p build64
	$(HOSTCC) $(SHADER_HOST_FLAGS) -o $@ tools/gpudetecttest.c src/kernel/gpudetect.c
build64/gpuvaltest: tools/gpuvaltest.c src/kernel/gpuval.c $(wildcard src/include/*.h)
	@mkdir -p build64
	$(HOSTCC) $(SHADER_HOST_FLAGS) -o $@ tools/gpuvaltest.c src/kernel/gpuval.c
# AMD GCN/DCE bring-up driver: read-only BAR5 Poisson probe and DCE timing/plane
# commit with snapshot/rollback, exercised on the host with mocked MMIO.
build64/amdgputest: tools/amdgputest.c src/kernel/amdgpu.c $(wildcard src/include/*.h)
	@mkdir -p build64
	$(HOSTCC) $(SHADER_HOST_FLAGS) -DAMDGPU_HOST_TEST -o $@ tools/amdgputest.c src/kernel/amdgpu.c
build64/amdgpu_dcetest: tools/amdgpu_dcetest.c src/kernel/amdgpu_dce.c src/kernel/modeset.c $(wildcard src/include/*.h)
	@mkdir -p build64
	$(HOSTCC) $(SHADER_HOST_FLAGS) -DAMDGPU_HOST_TEST -o $@ tools/amdgpu_dcetest.c src/kernel/amdgpu_dce.c src/kernel/modeset.c
build64/amdgpu_coretest: tools/amdgpu_coretest.c src/kernel/amdgpu_mem.c src/kernel/amdgpu_cmd.c $(wildcard src/include/*.h)
	@mkdir -p build64
	$(HOSTCC) $(SHADER_HOST_FLAGS) -no-pie -DAMDGPU_HOST_TEST -o $@ tools/amdgpu_coretest.c src/kernel/amdgpu_mem.c src/kernel/amdgpu_cmd.c
# AMD GCN shader compiler/3D state+PM4 builder/backend front end, host mock only.
build64/amdgpu_3dtest: tools/amdgpu_3dtest.c src/kernel/amdgpu_3d_isa.c src/kernel/amdgpu_3d_backend.c $(wildcard src/include/*.h)
	@mkdir -p build64
	$(HOSTCC) $(SHADER_HOST_FLAGS) -DAMDGPU_HOST_TEST -o $@ tools/amdgpu_3dtest.c src/kernel/amdgpu_3d_isa.c src/kernel/amdgpu_3d_backend.c
# NVIDIA Nouveau-style bring-up: read-only PCI/BAR0 BOOT0/BOOT1 probe and
# diagnostics, exercised on the host with mocked PCI/MMIO.
build64/nouveautest: tools/nouveautest.c src/kernel/nouveau.c src/include/nouveau.h src/include/nouveau_internal.h $(wildcard src/include/*.h)
	@mkdir -p build64
	$(HOSTCC) $(SHADER_HOST_FLAGS) -DNOUVEAU_HOST_TEST -o $@ tools/nouveautest.c src/kernel/nouveau.c
# Pre-GSP Pascal VRAM/VMM/PFIFO foundation with mocked MMIO/VRAM and a mocked
# channel processor (GET advances only when the mock CP is online).
build64/nouveaucoretest: tools/nouveaucoretest.c src/kernel/nouveau_mem.c src/kernel/nouveau_cmd.c src/include/nouveau.h src/include/nouveau_internal.h $(wildcard src/include/*.h)
	@mkdir -p build64
	$(HOSTCC) $(SHADER_HOST_FLAGS) -DNOUVEAU_HOST_TEST -o $@ tools/nouveaucoretest.c src/kernel/nouveau_mem.c src/kernel/nouveau_cmd.c
check-nouveau: build64/nouveautest build64/nouveaucoretest
	./build64/nouveautest
	./build64/nouveaucoretest
# GSP firmware loader/layout/RPC/boot-stage host tests (mock DMA/MMIO/files).
build64/gsptest: tools/gsptest.c src/kernel/gsp.c src/kernel/gsp_fw.c src/kernel/gsp_hw.c src/include/gsp.h src/include/gsp_hw.h $(wildcard src/include/*.h)
	@mkdir -p build64
	$(HOSTCC) $(SHADER_HOST_FLAGS) -DGSP_HOST_TEST -o $@ tools/gsptest.c src/kernel/gsp.c src/kernel/gsp_fw.c src/kernel/gsp_hw.c
check-gsp: build64/gsptest
	./build64/gsptest
check-modeset: build64/modesettest
	./build64/modesettest
# Realtek RTL8169/8111/8125/8126 polled driver: host checks with mocked PCI,
# MMIO/I/O registers, DMA rings and net_rx (RTL8126 init, descriptors, fail-closed).
build64/rtl8169test: tools/rtl8169test.c src/net/rtl8169.c $(wildcard src/include/*.h)
	@mkdir -p build64
	$(HOSTCC) $(SHADER_HOST_FLAGS) -DRTL8169_HOST_TEST -o $@ tools/rtl8169test.c src/net/rtl8169.c
check-rtl8169: build64/rtl8169test
	./build64/rtl8169test
check-amd: build64/amdgputest build64/amdgpu_dcetest build64/amdgpu_coretest build64/amdgpu_3dtest
	./build64/amdgputest
	./build64/amdgpu_dcetest
	./build64/amdgpu_coretest
	./build64/amdgpu_3dtest
check-intel: build64/intelgputest build64/intelgpu_eutest build64/intelgpu_3dtest build64/modesettest build64/gpudetecttest build64/gpuvaltest build64/amdgputest build64/amdgpu_dcetest build64/amdgpu_coretest build64/amdgpu_3dtest build64/nouveautest build64/nouveaucoretest build64/gsptest
	./build64/intelgputest
	./build64/intelgpu_eutest
	./build64/intelgpu_3dtest
	./build64/modesettest
	./build64/gpudetecttest
	./build64/gpuvaltest
	./build64/amdgputest
	./build64/amdgpu_dcetest
	./build64/amdgpu_coretest
	./build64/amdgpu_3dtest
	./build64/nouveautest
	./build64/nouveaucoretest
	./build64/gsptest
check-all: check-intel check-amd check-storage check-rtl8169 check-basic-display
# Full host validation report (quick mode; requires python3)
validate:
	python3 tools/validate.py --mode quick
build64/parttest: tools/parttest.c src/kernel/part.c src/include/part.h src/include/disk.h $(wildcard src/include/*.h)
	@mkdir -p build64
	$(HOSTCC) $(SHADER_HOST_FLAGS) -o $@ tools/parttest.c src/kernel/part.c
check-disk: build64/parttest
	./build64/parttest
# Block layer / storage-matrix host checks: 4Kn RMW, range overflow, flush
# failure propagation, discard/zero translation, capabilities and unplugging.
build64/storagetest: tools/storagetest.c src/kernel/blk.c src/include/disk.h $(wildcard src/include/*.h)
	@mkdir -p build64
	$(HOSTCC) $(SHADER_HOST_FLAGS) -DSTORAGE_HOST_TEST -o $@ tools/storagetest.c src/kernel/blk.c
check-storage: build64/storagetest
	./build64/storagetest
check-shaders: build64/shadertest build64/d3d10test build64/shadergputest build64/virgltest build64/svgatest build64/hdatest build64/acpitest build64/intelgputest build64/intelgpu_eutest build64/intelgpu_3dtest build64/parttest build64/gpuvaltest build64/amdgputest build64/amdgpu_dcetest build64/amdgpu_coretest build64/amdgpu_3dtest
	./build64/shadertest
	./build64/d3d10test
	./build64/shadergputest
	./build64/virgltest
	./build64/svgatest
	./build64/hdatest
	./build64/acpitest
	./build64/intelgputest
	./build64/intelgpu_eutest
	./build64/intelgpu_3dtest
	./build64/parttest
	./build64/gpuvaltest
	./build64/amdgputest
	./build64/amdgpu_dcetest
	./build64/amdgpu_coretest
	./build64/amdgpu_3dtest
bench-shaders: build64/shadertest
	./build64/shadertest --bench
build64/basicfbtest: tools/basicfbtest.c src/gui/basicfb.c src/kernel/bootinfo.c src/include/basicfb.h src/include/fbmap.h src/include/bootinfo.h
	@mkdir -p build64
	$(HOSTCC) $(SHADER_HOST_FLAGS) -o $@ tools/basicfbtest.c src/gui/basicfb.c
# the font engine is Rust (rust/src/ttf.rs): the host build of the library provides it
build64/gfxpresenttest: tools/gfxpresenttest.c tools/gfxpresent_assets.c src/gui/gfx.c src/gui/basicfb.c src/gui/text.c rust/src/ttf.rs $(wildcard src/include/*.h)
	@mkdir -p build64
	cd rust && cargo build --release --quiet
	$(HOSTCC) $(SHADER_HOST_FLAGS) -ffunction-sections -fdata-sections -Wl,--gc-sections -o $@ tools/gfxpresenttest.c tools/gfxpresent_assets.c src/gui/basicfb.c src/gui/text.c rust/target/release/libwrldrs.a -lpthread -ldl -lm
check-basic-display: build64/basicfbtest build64/svgatest
	./build64/basicfbtest
	./build64/svgatest
check-display: build64/basicfbtest build64/gfxpresenttest
	./build64/basicfbtest
	./build64/gfxpresenttest
bench-display: build64/basicfbtest
	./build64/basicfbtest --bench
# Windows-only regeneration. DXC is a host build tool, not an OS dependency.
shader-fixtures:
	python3 tools/build_shader_fixtures.py $(if $(DXC),--dxc "$(DXC)")

clean:
	rm -rf build build64 wrldos.iso wrldos32.iso wrldos64.iso wrldos-grub.iso wrldos-limine.iso

FORCE:
