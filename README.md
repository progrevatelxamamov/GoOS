# GoOS

A from-scratch x86 operating system kernel, built on the
[Limine](https://github.com/limine-bootloader/limine-c-template) C template.

Two build profiles:

| Target        | Command                              | Boot path                                  |
|---------------|--------------------------------------|--------------------------------------------|
| x86-64        | `make x64` (`ARCH=x86_64`)           | Limine boot protocol (higher-half kernel)  |
| 32-bit x86    | `make x86` (`ARCH=ia32`)             | Multiboot2 (the Limine protocol is 64-bit) |

`make all` builds both. Boot images (ISO/HDD) are produced on demand:

```
make iso ARCH=x86_64     # goos-x86_64.iso
make images ARCH=ia32    # .iso + .hdd
make run                 # QEMU with OVMF firmware (needs edk2-ovmf bins)
```

## Status

Working kernel core, both profiles compile and link:

- Physical/virtual memory (bitmap PMM, 4-level / 2-level paging), dlmalloc heap
- GDT/IDT, PIC+IOAPIC, LAPIC/x2APIC, PIT timer, SMP bring-up
- Cooperative round-robin scheduler, spinlocks, context switch
- Framebuffer console (flanterm) with SSFN + stb_truetype fonts, COM1 serial
- ACPI via uACPI (kernel glue in `kernel/src/acpi.c`), PCI discovery
- Driver registry; **NVMe** block driver (admin queues, identify, create
  IO queues, polled read/write) registered with the block layer
- VFS with fatfs glue, ~60 Linux syscalls in the dispatch table
- Vendored libraries pinned in `vendor/pins.txt`, fetched by
  `scripts/fetch-vendor.sh`; local vendor edits are kept in `patches/`

Not yet done: AHCI, Realtek Ethernet (8168/8125), NVIDIA/Intel graphics,
Intel HDA audio, Intel WiFi AX201 / TP-Link TL-WN821N, USB (xHCI/EHCI/
OHCI/UHCI), ext4 mounting, process creation (fork/execve), and a full
Linux syscall surface. The kernel has not been boot-tested on hardware
or in QEMU yet — the development sandbox lacks QEMU/xorriso.
