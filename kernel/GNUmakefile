# =============================================================================
# GoOS kernel build.  Supports ARCH=x86_64 and ARCH=ia32.
# Derived from the Limine C template kernel makefile.
# =============================================================================

.SUFFIXES:
.DELETE_ON_ERROR:

override OUTPUT := kernel
ARCH := x86_64
ifneq ($(ARCH),)
    ifeq ($(filter $(ARCH),x86_64 ia32),)
        $(error Architecture $(ARCH) not supported)
    endif
endif

TOOLCHAIN :=
TOOLCHAIN_PREFIX :=
ifneq ($(TOOLCHAIN),)
    ifeq ($(TOOLCHAIN_PREFIX),)
        TOOLCHAIN_PREFIX := $(TOOLCHAIN)-
    endif
endif
ifneq ($(TOOLCHAIN_PREFIX),)
    CC := $(TOOLCHAIN_PREFIX)gcc
else
    CC := cc
endif

CFLAGS := -g -O2 -pipe
CPPFLAGS :=
LDFLAGS :=

# --- source discovery -------------------------------------------------------
SRC_DIR := src
C_SOURCES := $(shell find $(SRC_DIR) -name '*.c' | sort)
ASM_SOURCES := $(shell find $(SRC_DIR) -name '*.S' | sort)

# Vendor sources that are compiled into the kernel (paths relative to kernel/).
VENDOR_C := \
    ../vendor/dlmalloc/source/dlmalloc.c \
    ../vendor/flanterm/src/flanterm.c \
    ../vendor/flanterm/src/flanterm_backends/fb.c \
    ../vendor/uACPI/source/default_handlers.c \
    ../vendor/uACPI/source/event.c \
    ../vendor/uACPI/source/interpreter.c \
    ../vendor/uACPI/source/io.c \
    ../vendor/uACPI/source/mutex.c \
    ../vendor/uACPI/source/namespace.c \
    ../vendor/uACPI/source/notify.c \
    ../vendor/uACPI/source/opcodes.c \
    ../vendor/uACPI/source/opregion.c \
    ../vendor/uACPI/source/osi.c \
    ../vendor/uACPI/source/registers.c \
    ../vendor/uACPI/source/resources.c \
    ../vendor/uACPI/source/sleep.c \
    ../vendor/uACPI/source/stdlib.c \
    ../vendor/uACPI/source/tables.c \
    ../vendor/uACPI/source/types.c \
    ../vendor/uACPI/source/utilities.c \
    ../vendor/uACPI/source/uacpi.c \
    ../vendor/libelf/elf.c \
    ../vendor/libelf/str.c \
    ../vendor/libbele/leget.c \
    ../vendor/libbele/beget.c \
    ../vendor/dtc/libfdt/fdt.c \
    ../vendor/dtc/libfdt/fdt_addresses.c \
    ../vendor/dtc/libfdt/fdt_empty_tree.c \
    ../vendor/dtc/libfdt/fdt_ro.c \
    ../vendor/dtc/libfdt/fdt_rw.c \
    ../vendor/dtc/libfdt/fdt_strerror.c \
    ../vendor/dtc/libfdt/fdt_sw.c \
    ../vendor/dtc/libfdt/fdt_wip.c \
    ../vendor/fatfs/source/ff.c \
    ../vendor/fatfs/source/ffsystem.c \
    ../vendor/fatfs/source/ffunicode.c

# lwext4: pull in every translation unit from the vendored tree.
VENDOR_C += $(wildcard ../vendor/lwext4/src/*.c)

# libdwarf: used only through its in-memory object interface for DWARF
# line tables in panic backtraces.  The fd/mmap loaders are excluded:
# they need open/read/lseek and generated headers the kernel lacks.
VENDOR_C += $(filter-out \
    ../vendor/libdwarf/src/lib/libdwarf/dwarf_seekr.c \
    ../vendor/libdwarf/src/lib/libdwarf/dwarf_elf_load_headers.c \
    ../vendor/libdwarf/src/lib/libdwarf/dwarf_print_lines.c,\
    $(wildcard ../vendor/libdwarf/src/lib/libdwarf/*.c))

# lwIP 2.2.1: core + IPv4 + API (sockets/netconn/tcpip) + ethernet netif.
# The GoOS port (arch/cc.h, sys_arch) lives in src/net/.
VENDOR_C += $(wildcard ../vendor/lwip/src/core/*.c) \
            $(wildcard ../vendor/lwip/src/core/ipv4/*.c) \
            $(wildcard ../vendor/lwip/src/api/*.c) \
            ../vendor/lwip/src/netif/ethernet.c

ALL_C := $(C_SOURCES) $(VENDOR_C)
# Map every source to an object inside obj-$(ARCH)/.  Vendor sources live
# in ../vendor/..., which must be rewritten (not just prefixed) or both
# architectures would share the same .o files through the ".." component.
SRC_OBJ    := $(addprefix obj-$(ARCH)/,$(C_SOURCES:.c=.c.o))
VENDOR_OBJ := $(patsubst ../%.c,obj-$(ARCH)/%.c.o,$(VENDOR_C))
OBJ := $(SRC_OBJ) $(VENDOR_OBJ)
OBJ += $(addprefix obj-$(ARCH)/,$(ASM_SOURCES:.S=.S.o))

# --- embedded ring-3 shell --------------------------------------------------
# user/shell.c is built as a standalone static ELF (raw syscalls, no
# libc) and linked into the kernel as a binary blob; elfload.c maps
# it into a user address space at spawn time.  The ia32 image sits at
# 1 GiB: above the kernel identity map (PDEs shared from the kernel
# table) and below the kernel half, so its PD slots are free.
USER_SHELL_ELF := bin-$(ARCH)/user_shell.elf
USER_SHELL_BLOB := obj-$(ARCH)/user_shell_blob.o
OBJ += $(USER_SHELL_BLOB)
ifeq ($(ARCH),ia32)
    USER_SHELL_ADDR := 0x40000000
    USER_SHELL_BITS := 32
    USER_BLOB_EMU := -m elf_i386
else
    USER_SHELL_ADDR := 0x400000
    USER_SHELL_BITS := 64
    USER_BLOB_EMU := -m elf_x86_64
endif

$(USER_SHELL_ELF): ../user/shell.c
	mkdir -p bin-$(ARCH)
	$(CC) -m$(USER_SHELL_BITS) -nostdlib -ffreestanding -fno-builtin \
	    -fno-stack-protector -fno-pic -mno-red-zone -static \
	    -Wl,-e,_start -Wl,--build-id=none -Wl,-Ttext=$(USER_SHELL_ADDR) -Os -o $@ $<

$(USER_SHELL_BLOB): $(USER_SHELL_ELF)
	mkdir -p obj-$(ARCH)
	cd bin-$(ARCH) && $(LD) -r -b binary $(USER_BLOB_EMU) -o ../obj-$(ARCH)/user_shell_blob.o user_shell.elf

# --- include paths ----------------------------------------------------------
INCLUDES := \
    -I $(SRC_DIR) \
    -I $(SRC_DIR)/libc \
    -I $(SRC_DIR)/net \
    -I ../vendor/lwip/src/include \
    -I ../vendor/limine-protocol/include \
    -isystem ../vendor/freestanding-c-hdrs/include \
    -I ../vendor/flanterm/src \
    -I ../vendor/flanterm/src/flanterm_backends \
    -I ../vendor/uACPI/include \
    -I ../vendor/libelf -I ../vendor/libbele \
    -I ../vendor/libdwarf -I ../vendor/libdwarf/src/lib/libdwarf \
    -I ../vendor/dtc/libfdt \
    -I ../vendor/fatfs/source \
    -I ../vendor/lwext4/include \
    -I ../vendor/ssfn \
    -I ../vendor/stb \
    -I ../vendor/dr_libs \
    -I ../vendor/libdisplay-info/include \
    -I ../vendor/libpci/include \
    -I ../vendor/libmetal/lib/include \
    -I ../vendor/btstack/src \
    -I ../vendor/speexdsp/include \
    -I ../vendor/ec/src \
    $(CPPFLAGS)

override CPPFLAGS := -nostdinc $(INCLUDES) -MD -MP

# --- compiler flags ---------------------------------------------------------
override CFLAGS += \
    -Wall \
    -Wextra \
    -Wno-unused-parameter \
    -Wno-attributes \
    -std=gnu11 \
    -ffreestanding \
    -fno-builtin \
    -fno-exceptions \
    -fno-asynchronous-unwind-tables \
    -fno-unwind-tables \
    -fno-common \
    -fno-strict-aliasing \
    -fno-stack-protector \
    -fno-stack-check \
    -ffunction-sections \
    -fdata-sections \
    -fno-omit-frame-pointer

# dlmalloc is configured for a freestanding kernel: it calls mbed_sbrk().
override CFLAGS += -DUSE_DL_PREFIX -DHAVE_MORECORE=1 -DMORECORE=mbed_sbrk \
    -DMORECORE_CONTIGUOUS=1 -DMORECORE_CANNOT_TRIM=1 -DHAVE_MMAP=0 \
    -DHAVE_MREMAP=0 -DNO_MALLINFO=1 -DNO_MALLOC_STATS=1 -DLACKS_UNISTD_H \
    -DLACKS_FCNTL_H -DLACKS_SYS_PARAM_H -DLACKS_TIME_H -DLACKS_SYS_TYPES_H \
    -DDEFAULT_GRANULARITY=64

# libdwarf is freestanding-configured by vendor/libdwarf/config.h
# (patches/libdwarf-freestanding-config.patch); static linkage only.
override CFLAGS += -DLIBDWARF_STATIC=1

# fatfs is configured through vendor/fatfs/source/ffconf.h.

# lwext4 configuration: use the in-tree defaults (no generated header),
# silence its printf/assert debug hooks (they would spin on failure),
# and allow a few mount points / block devices.
override CFLAGS += -DCONFIG_USE_DEFAULT_CFG=1 -DCONFIG_DEBUG_PRINTF=0 \
    -DCONFIG_DEBUG_ASSERT=0 -DCONFIG_EXT4_MOUNTPOINTS_COUNT=4 \
    -DCONFIG_EXT4_BLOCKDEVS_COUNT=8

# --- arch specific ----------------------------------------------------------
override ARCH_MACRO :=
override ARCH_FLAGS :=
ifeq ($(ARCH),x86_64)
    # SSE/SSE2 are enabled: the x86-64 ABI returns floats in XMM registers and
    # the compiler relies on that.  cpu_init enables CR4.OSFXSR / CR0.EM=0.
    override CFLAGS += -m64 -march=x86-64 -mno-80387 -mno-mmx -mno-avx \
        -mno-red-zone -mcmodel=kernel -fno-PIC
    override LDFLAGS += -Wl,-m,elf_x86_64
    override ARCH_MACRO := __x86_64__
    override ARCH_FLAGS := -m64
endif
ifeq ($(ARCH),ia32)
    # IA32 kernels must be relocatable: Limine slides them to 0x80000000.
    override CFLAGS += -m32 -march=i686 -mno-80387 -mno-mmx -mno-sse \
        -msoft-float -fno-PIC -fno-pic
    override LDFLAGS += -Wl,-m,elf_i386
    override ARCH_MACRO := __i386__
    override ARCH_FLAGS := -m32
endif

override LDFLAGS := -Wl,--build-id=sha1 $(LDFLAGS)
override LDFLAGS += \
    -nostdlib \
    -static \
    -Wl,-z,max-page-size=0x1000 \
    -Wl,-z,noexecstack \
    -Wl,--gc-sections \
    -Wl,-T,../linker-scripts/$(ARCH).lds

.DEFAULT_GOAL := all

.PHONY: all clean distclean install uninstall
all: bin-$(ARCH)/$(OUTPUT)

-include $(OBJ:.o=.d)

bin-$(ARCH)/$(OUTPUT): $(OBJ) ../linker-scripts/$(ARCH).lds
	mkdir -p "$(dir $@)"
	$(CC) $(CFLAGS) $(LDFLAGS) $(OBJ) -o $@

obj-$(ARCH)/%.c.o: %.c
	mkdir -p "$(dir $@)"
	$(CC) $(CFLAGS) $(CPPFLAGS) -c $< -o $@

obj-$(ARCH)/vendor/%.c.o: ../vendor/%.c
	mkdir -p "$(dir $@)"
	$(CC) $(CFLAGS) $(CPPFLAGS) -c $< -o $@

obj-$(ARCH)/%.S.o: %.S
	mkdir -p "$(dir $@)"
	$(CC) $(CFLAGS) $(CPPFLAGS) -c $< -o $@

clean:
	rm -rf bin-$(ARCH) obj-$(ARCH)

distclean: clean

install: all
	mkdir -p "$(DESTDIR)$(PREFIX)/share/$(OUTPUT)"
	cp bin-$(ARCH)/$(OUTPUT) "$(DESTDIR)$(PREFIX)/share/$(OUTPUT)/$(OUTPUT)-$(ARCH)"
	chmod 644 "$(DESTDIR)$(PREFIX)/share/$(OUTPUT)/$(OUTPUT)-$(ARCH)"

uninstall:
	rm -f "$(DESTDIR)$(PREFIX)/share/$(OUTPUT)/$(OUTPUT)-$(OUTPUT)-$(ARCH)"
	rmdir "$(DESTDIR)$(PREFIX)/share/$(OUTPUT)" 2>/dev/null || :
