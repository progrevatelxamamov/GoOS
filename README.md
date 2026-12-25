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

- Physical/virtual memory (bitmap PMM, 4-level / 2-level paging), SMP-safe dlmalloc heap (serialized under a spinlock)
- GDT/IDT, PIC+IOAPIC, LAPIC/x2APIC, PIT timer, SMP bring-up
- Preemptive round-robin scheduler: one spinlock-guarded run queue
  shared by all CPUs, per-CPU current/idle threads, real
  sleep/block/exit semantics with dead-thread reaping, quantum
  preemption from the tick (PIT on the BSP, periodic LAPIC timer on
  APs). SMP bring-up parks APs until the scheduler is ready, then
  registers each CPU's idle thread on its own stack; x87/SSE state
  swaps with the thread (FXSAVE/FXRSTOR around context switches)
- Framebuffer console (flanterm) with SSFN + stb_truetype fonts, COM1 serial
- ACPI via uACPI (kernel glue in `kernel/src/acpi.c`), PCI discovery
- Driver registry; **NVMe** block driver (admin queues, identify, up
  to 8 IO queue pairs with per-queue MSI-X vectors and per-queue
  bounce buffers) and **AHCI** SATA driver (ABAR MMIO, IDENTIFY, DMA EXT,
  plus NCQ/FPDMA with pipelined command tags and READ LOG EXT error
  recovery when the HBA and device report support)
  registered with the block layer as `nvmeN` / `ahciN`. Both probe
  polled, then switch to MSI-X/MSI interrupt completion (blocking
  waits on scheduler semaphores with a timed re-poll fallback)
- PS/2 (8042) keyboard on IRQ1: scancode set 1 translation with
  Shift/Caps/Ctrl/NumLock, feeding console stdin reads through the VFS
- On-disk filesystems mounted at boot from block devices: **FAT**
  (fatfs, incl. exFAT-capable GPT search) at `/mnt/fat<disk>` and
  **ext2/3/4** (lwext4, MBR/GPT partition scan, journal recovery) at
  `/mnt/ext<disk>[p<part>]`. Both are reachable through the VFS and the
  Linux syscall layer (open/read/write/lseek/stat). The exact call
  sequences were validated with host-side tests against RAM disks
  (partitioned MBR images, write/read-back across remounts).
- Panic backtraces symbolised with libelf + libdwarf: the boot images
  carry the kernel ELF as module `kernel.elf`; at boot its symbol table
  and DWARF line tables are parsed (libdwarf over the in-memory object
  interface), and `kernel_panic` prints `function+offset (file:line)`
  frames.
- USB **xHCI** host controller: bring-up (halt/reset, DCBAA,
  scratchpad; command/event rings polled during enumeration, then
  MSI-X/MSI interrupt-driven), full enumeration on
  root-hub ports (port reset, Enable Slot, Address Device, device +
  configuration descriptors, Configure Endpoint, Set Configuration),
  generic control/bulk/interrupt transfers matched by TRB pointer,
  **USB mass storage** (BOT/SCSI with CLEAR_FEATURE stall recovery,
  and UAS via the Command/Status IU state machine on the four bulk
  pipes — Command, Status, Data-In, Data-Out) registered as `usbN`
  block devices,
  a **HID boot keyboard** polling thread feeding console stdin, and
  **hub downstream enumeration** (per-port reset/power, slot-context
  route strings, TT fields behind high-speed hubs)
- **virtio** (legacy I/O BAR and modern MMIO virtio-pci): core ring/feature negotiation plus
  **virtio-blk** registered as `vblkN` block devices and **virtio-net**
  as an lwIP frontend (selectable automatically when no e1000 is
  present) and **virtio-input** keyboards feeding console stdin;
  per-queue MSI-X (modern) / INTx (legacy) interrupts with
  polled-threads fallback
- **AC'97 audio** (Intel ICH): codec bring-up over the NAM/NABM I/O
  windows, bus-master PCM-out playback through a 32-entry buffer
  descriptor ring (`ac97_play()` kernel API, INTx completion with a
  polled fallback, short startup blip when a codec is present)
- Networking: **lwIP 2.2.1** (threaded, NO_SYS=0) on a scheduler-backed
  `sys_arch` port (threads/semaphores/mutexes/mailboxes in
  `kernel/src/net/`), Intel **e1000** NIC driver (interrupt-driven RX thread,
  legacy descriptor rings), DHCP client, ICMP replies, sockets API and
  a demo UDP echo server on port 7001
- ~60 Linux syscalls in the dispatch table (including reboot/poweroff
  via ACPI FADT reset / S5), a **CMOS RTC wall clock** anchoring
  CLOCK_REALTIME, gettimeofday and time(), and **ring-3 user mode**:
  a per-thread user page table (CR3/TSS.rsp0 switched by the
  scheduler), an ELF32/ELF64 PT_LOAD loader, and an embedded
  freestanding shell (`user/shell.c`, built into the kernel as a
  binary blob) started at boot on the console stdin/stdout
- Vendored libraries pinned in `vendor/pins.txt`, fetched by
  `scripts/fetch-vendor.sh`; local vendor edits are kept in `patches/`
  (libdwarf is compiled
  freestanding and drives the DWARF line lookup above)

Not yet done: Realtek Ethernet (8168/8125), NVIDIA/Intel graphics,
Intel HDA audio, Intel WiFi AX201 / TP-Link TL-WN821N, USB device
enumeration and EHCI/UHCI, process creation (fork/execve), and a full
Linux syscall
surface. The kernel has not been boot-tested on hardware
or in QEMU yet — the development sandbox lacks QEMU/xorriso.
