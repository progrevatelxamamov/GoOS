# =============================================================================
# GoOS -- root build orchestrator
#
# Two build profiles are supported:
#   make x64   (ARCH=x86_64, primary target, higher-half kernel)
#   make x86   (ARCH=ia32,   32-bit x86 target)
#   make all   (both profiles)
#
# The project is built on top of the Limine C template (see vendor/limine-c-template).
# =============================================================================

.SUFFIXES:
.DELETE_ON_ERROR:

# Profile selection.  Accept both the user-facing names (x86/x64) and the
# internal Limine architecture names (ia32/x86_64).
ARCH ?= x86_64
ifeq ($(ARCH),x86)
    override ARCH := ia32
else ifeq ($(ARCH),x64)
    override ARCH := x86_64
endif

SUPPORTED_ARCH := x86_64 ia32
ifneq ($(filter $(ARCH),$(SUPPORTED_ARCH)),)
    # ok
else
    $(error Architecture $(ARCH) not supported (use x86 or x64))
endif

IMAGE_NAME := goos-$(ARCH)
LIMINE_CONF := limine.conf

# Toolchain for building the 'limine' deploy utility on the host.
HOST_CC := cc
HOST_CFLAGS := -g -O2 -pipe

QEMUFLAGS := -m 2G
QEMU_MACHINE := -M q35
QEMU_DEVICES := -device qemu-xhci -device usb-kbd -device usb-mouse
QEMU_UEFI_FW := -drive if=pflash,unit=0,format=raw,file=edk2-ovmf-bins/ovmf-code-$(ARCH).fd,readonly=on

HDD_SIZE := 128

.PHONY: all x86 x64 all-arch kernel iso images hdd run run-hdd clean distclean vendor

all: x86 x64

x86:
	$(MAKE) ARCH=ia32 all-arch

x64:
	$(MAKE) ARCH=x86_64 all-arch

# Default per-profile target: build the kernel only.  Boot images need
# xorriso plus the Limine binary release and are built on demand.
all-arch: kernel

iso: $(IMAGE_NAME).iso

images: $(IMAGE_NAME).iso $(IMAGE_NAME).hdd

kernel:
	$(MAKE) -C kernel ARCH=$(ARCH)

# ---------------------------------------------------------------------------
# Limine bootloader utility (built from the official binary release tarball)
# ---------------------------------------------------------------------------
.INTERMEDIATE: limine-binary.tar.gz
limine-binary.tar.gz:
	curl -fL -o $@ https://github.com/Limine-Bootloader/Limine/releases/latest/download/limine-binary.tar.gz

limine-binary/limine.c: limine-binary.tar.gz
	rm -rf limine-binary
	gunzip < limine-binary.tar.gz | tar -xf -
	touch -r limine-binary.tar.gz $@

limine-binary/limine: limine-binary/limine.c
	rm -f $@
	$(MAKE) -C limine-binary CC="$(HOST_CC)" CFLAGS="$(HOST_CFLAGS)"

.INTERMEDIATE: edk2-ovmf-bins.tar.gz
edk2-ovmf-bins.tar.gz:
	curl -fL -o $@ https://github.com/osdev0/edk2-ovmf-stable-bins/releases/latest/download/edk2-ovmf-bins.tar.gz

edk2-ovmf-bins: edk2-ovmf-bins.tar.gz
	rm -rf edk2-ovmf-bins
	gunzip < edk2-ovmf-bins.tar.gz | tar -xf -

# ---------------------------------------------------------------------------
# ISO / HDD images
# ---------------------------------------------------------------------------
LIMINE_EFI := BOOTX64.EFI BOOTIA32.EFI
ifeq ($(ARCH),ia32)
    LIMINE_EFI := BOOTIA32.EFI
endif

$(IMAGE_NAME).iso: limine-binary/limine kernel
	rm -rf iso_root
	mkdir -p iso_root/boot/limine iso_root/EFI/BOOT
	cp kernel/bin-$(ARCH)/kernel iso_root/boot/
	cp kernel/bin-$(ARCH)/kernel iso_root/boot/kernel.elf
	cp $(LIMINE_CONF) iso_root/boot/limine/
	cp limine-binary/limine-uefi-cd.bin iso_root/boot/limine/
	cp limine-binary/limine-bios.sys limine-binary/limine-bios-cd.bin iso_root/boot/limine/
	cp $(addprefix limine-binary/,$(LIMINE_EFI)) iso_root/EFI/BOOT/
	xorriso -as mkisofs -R -r -J \
		-b boot/limine/limine-bios-cd.bin -no-emul-boot -boot-load-size 4 -boot-info-table \
		-hfsplus -apm-block-size 2048 \
		--efi-boot boot/limine/limine-uefi-cd.bin \
		-efi-boot-part --efi-boot-image --protective-msdos-label \
		iso_root -o $(IMAGE_NAME).iso
ifeq ($(ARCH),x86_64)
	./limine-binary/limine bios-install $(IMAGE_NAME).iso
endif
	rm -rf iso_root

$(IMAGE_NAME).hdd: limine-binary/limine kernel
	rm -f $(IMAGE_NAME).hdd
	dd if=/dev/null bs=1024k seek=$(HDD_SIZE) of=$(IMAGE_NAME).hdd
	PATH=$$PATH:/usr/sbin:/sbin sgdisk $(IMAGE_NAME).hdd -n 1:2048:$$(( $(HDD_SIZE) * 2048 - 1 )) -t 1:ef00
ifeq ($(ARCH),x86_64)
	./limine-binary/limine bios-install $(IMAGE_NAME).hdd
endif
	mformat -i $(IMAGE_NAME).hdd@@1M -T $$(( $(HDD_SIZE) * 2048 )) -h 64 -s 32 ::
	mmd -i $(IMAGE_NAME).hdd@@1M ::/EFI ::/EFI/BOOT ::/boot ::/boot/limine
	mcopy -i $(IMAGE_NAME).hdd@@1M kernel/bin-$(ARCH)/kernel ::/boot
	mcopy -i $(IMAGE_NAME).hdd@@1M kernel/bin-$(ARCH)/kernel ::/boot/kernel.elf
	mcopy -i $(IMAGE_NAME).hdd@@1M $(LIMINE_CONF) ::/boot/limine
	cp limine-binary/limine-bios.sys limine-binary/limine-bios-cd.bin /tmp/ 2>/dev/null || true
	mcopy -i $(IMAGE_NAME).hdd@@1M limine-binary/limine-bios.sys ::/boot/limine 2>/dev/null || true
	mcopy -i $(IMAGE_NAME).hdd@@1M $(addprefix limine-binary/,$(LIMINE_EFI)) ::/EFI/BOOT

run: edk2-ovmf-bins $(IMAGE_NAME).iso
	qemu-system-x86_64 -cdrom $(IMAGE_NAME).iso $(QEMUFLAGS) $(QEMU_MACHINE) $(QEMU_DEVICES) $(QEMU_UEFI_FW)

run-hdd: edk2-ovmf-bins $(IMAGE_NAME).hdd
	qemu-system-x86_64 -hda $(IMAGE_NAME).hdd $(QEMUFLAGS) $(QEMU_MACHINE) $(QEMU_DEVICES) $(QEMU_UEFI_FW)

clean:
	$(MAKE) -C kernel clean
	rm -rf iso_root $(IMAGE_NAME).iso $(IMAGE_NAME).hdd

distclean: clean
	$(MAKE) -C kernel distclean
	rm -rf limine-binary limine-binary.tar.gz edk2-ovmf-bins edk2-ovmf-bins.tar.gz

vendor:
	./scripts/fetch-vendor.sh
