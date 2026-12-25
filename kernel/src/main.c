/*
 * GoOS kernel entry point.
 *
 * Built on the Limine C template; see vendor/limine-c-template.
 */

#include <base.h>
#include <compiler.h>
#include <stdio.h>
#include <string.h>
#include <limine.h>

#include <arch.h>
#include <arch/x86/cpu.h>
#include <arch/x86/gdt.h>

#include <arch/x86/interrupt.h>
#include <arch/x86/ioapic.h>
#include <arch/x86/apic.h>
#include <arch/x86/timer.h>
#include <arch/x86/smp.h>

#include <mm/pmm.h>
#include <mm/vmm.h>
#include <mm/heap.h>

#include <console.h>
#include <serial.h>
#include <font.h>
#include <panic.h>
#include <sched.h>
#include <drivers/xhci.h>
#include <drivers/virtio_input.h>
#include <drivers/ac97.h>
#include <net/goos_net.h>

#include <acpi.h>
#include <pci.h>
#include <driver.h>
#include <vfs.h>
#include <drivers/rtc.h>
#include <usermode.h>
#include <disk.h>
#include <fs.h>
#include <symtab.h>
#include <drivers/ps2kbd.h>
#include <syscall.h>

/* ---------------------------------------------------------------------------
 * Limine requests
 * ------------------------------------------------------------------------- */

__attribute__((used, section(".limine_requests")))
static volatile u64 limine_base_revision[] = LIMINE_BASE_REVISION(6);

__attribute__((used, section(".limine_requests")))
static volatile struct limine_framebuffer_request framebuffer_request = {
    .id = LIMINE_FRAMEBUFFER_REQUEST_ID, .revision = 0
};

__attribute__((used, section(".limine_requests")))
static volatile struct limine_memmap_request memmap_request = {
    .id = LIMINE_MEMMAP_REQUEST_ID, .revision = 0
};

__attribute__((used, section(".limine_requests")))
static volatile struct limine_hhdm_request hhdm_request = {
    .id = LIMINE_HHDM_REQUEST_ID, .revision = 0
};

__attribute__((used, section(".limine_requests")))
static volatile struct limine_rsdp_request rsdp_request = {
    .id = LIMINE_RSDP_REQUEST_ID, .revision = 0
};

__attribute__((used, section(".limine_requests")))
static volatile struct limine_mp_request mp_request = {
    .id = LIMINE_MP_REQUEST_ID, .revision = 0
};

__attribute__((used, section(".limine_requests")))
static volatile struct limine_module_request module_request = {
    .id = LIMINE_MODULE_REQUEST_ID, .revision = 0
};

__attribute__((used, section(".limine_requests")))
static volatile struct limine_executable_address_request exec_addr_request = {
    .id = LIMINE_EXECUTABLE_ADDRESS_REQUEST_ID, .revision = 0
};

__attribute__((used, section(".limine_requests")))
static volatile struct limine_tsc_frequency_request tsc_request = {
    .id = LIMINE_TSC_FREQUENCY_REQUEST_ID, .revision = 0
};

__attribute__((used, section(".limine_requests")))
static volatile struct limine_bootloader_info_request bootloader_info_request = {
    .id = LIMINE_BOOTLOADER_INFO_REQUEST_ID, .revision = 0
};

__attribute__((used, section(".limine_requests")))
static volatile struct limine_date_at_boot_request date_request = {
    .id = LIMINE_DATE_AT_BOOT_REQUEST_ID, .revision = 0
};

__attribute__((used, section(".limine_requests_start")))
static volatile u64 limine_requests_start_marker[] = LIMINE_REQUESTS_START_MARKER;

__attribute__((used, section(".limine_requests_end")))
static volatile u64 limine_requests_end_marker[] = LIMINE_REQUESTS_END_MARKER;

/* Globals referenced by other modules. */
struct limine_tsc_frequency_response *go_tsc_response = 0;
void *go_module_response = 0;
struct limine_framebuffer_response *go_fb_response = 0;
struct limine_memmap_response *go_memmap_response = 0;
struct limine_hhdm_response *go_hhdm_response = 0;
struct limine_mp_response *go_mp_response = 0;
struct limine_rsdp_response *go_rsdp_response = 0;
struct limine_executable_address_response *go_exec_response = 0;

/* ---------------------------------------------------------------------------
 * Boot
 * ------------------------------------------------------------------------- */

static void print_banner(void) {
    printf("\n");
    printf("   _____ _____  _____  _____ \n");
    printf("  / ____|  __ \\/ ____|/ ____|\n");
    printf(" | |  __| |  | | (___ | (___  \n");
    printf(" | | |_ | |  | |\\___ \\ \\___ \\ \n");
    printf(" | |__| | |__| |____) |____) |\n");
    printf("  \\_____|_____/|_____/|_____/ \n");
    printf("  x86_64 operating system kernel\n\n");
}

static void cpu_print_info(void) {
    cpu_info_t info;
    cpu_detect(&info);
    printf("cpu: %s %s\n", cpu_vendor_string(&info), info.brand);
    printf("cpu: family %u model %u stepping %u, APIC=%d x2APIC=%d PAT=%d\n",
           info.family, info.model, info.stepping, info.has_apic, info.has_x2apic,
           info.has_pat);
}

#if defined(__i386__)
/* ---------------------------------------------------------------------------
 * Multiboot2 boot information (IA-32 profile)
 *
 * The Limine protocol cannot load a 32-bit kernel, so the IA-32 image is
 * loaded through Limine's multiboot2 support.  The tags are translated
 * into the same response structures the rest of the kernel consumes, so
 * the Limine boot path below stays identical for both profiles.
 * ------------------------------------------------------------------------- */

extern char _kernel_start[];
extern char _kernel_end[];

#define MB2_MAX_ENTRIES 128
#define MB2_MAX_MODULES 16

static struct limine_memmap_entry mb2_entries[MB2_MAX_ENTRIES];
static struct limine_memmap_entry *mb2_entry_ptrs[MB2_MAX_ENTRIES];
static u64 mb2_entry_count;
static struct limine_memmap_response mb2_memmap_response;
static struct limine_framebuffer mb2_framebuffer;
static struct limine_framebuffer *mb2_fb_ptrs[1];
static struct limine_framebuffer_response mb2_fb_response;
static struct limine_rsdp_response mb2_rsdp_response;
static u8 mb2_rsdp_copy[36];
static struct limine_executable_address_response mb2_exec_response;
static struct limine_file mb2_files[MB2_MAX_MODULES];
static struct limine_file *mb2_file_ptrs[MB2_MAX_MODULES];
static struct limine_module_response mb2_module_response;
static char mb2_module_paths[MB2_MAX_MODULES][32];

struct mb2_tag_hdr {
    u32 type;
    u32 size;
};

struct mb2_mmap_entry {
    u64 addr;
    u64 len;
    u32 type;
    u32 reserved;
};

static void mb2_add_memmap(u64 base, u64 length, u64 type) {
    if (mb2_entry_count >= MB2_MAX_ENTRIES) {
        return;
    }
    struct limine_memmap_entry *e = &mb2_entries[mb2_entry_count];
    e->base = base;
    e->length = length;
    e->type = type;
    mb2_entry_ptrs[mb2_entry_count] = e;
    mb2_entry_count++;
}

static u64 mb2_map_type(u32 type) {
    switch (type) {
    case 1: return LIMINE_MEMMAP_USABLE;
    case 3: return LIMINE_MEMMAP_ACPI_RECLAIMABLE;
    case 4: return LIMINE_MEMMAP_ACPI_NVS;
    case 5: return LIMINE_MEMMAP_BAD_MEMORY;
    default: return LIMINE_MEMMAP_RESERVED;
    }
}

static void mb2_setup_boot_info(u32 magic, void *info_ptr) {
    mb2_exec_response.physical_base = (u64)(uintptr_t)_kernel_start;
    mb2_exec_response.virtual_base = (u64)(uintptr_t)_kernel_start;
    go_exec_response = &mb2_exec_response;

    if (magic != 0x36d76289u || info_ptr == 0) {
        return;
    }

    u32 total = *(u32 *)info_ptr;
    u8 *p = (u8 *)info_ptr + 8;
    u8 *end = (u8 *)info_ptr + total;
    u64 fb_count = 0;
    u64 mod_count = 0;

    while (p + 8 <= end) {
        struct mb2_tag_hdr *tag = (struct mb2_tag_hdr *)p;
        if (tag->type == 0 || tag->size < 8) {
            break;
        }
        switch (tag->type) {
        case 6: { /* memory map */
            u32 entry_size = *(u32 *)(p + 8);
            u8 *e = p + 16;
            u8 *tag_end = p + tag->size;
            while (entry_size >= 20 && e + 20 <= tag_end) {
                struct mb2_mmap_entry *me = (struct mb2_mmap_entry *)e;
                if (me->len != 0) {
                    mb2_add_memmap(me->addr, me->len, mb2_map_type(me->type));
                }
                e += entry_size;
            }
            break;
        }
        case 8: { /* framebuffer */
            u8 fb_type = p[29];
            mb2_framebuffer.address = (void *)(uintptr_t)*(u64 *)(p + 8);
            mb2_framebuffer.pitch = *(u32 *)(p + 16);
            mb2_framebuffer.width = *(u32 *)(p + 20);
            mb2_framebuffer.height = *(u32 *)(p + 24);
            mb2_framebuffer.bpp = p[28];
            mb2_framebuffer.memory_model = fb_type;
            if (fb_type == 2) { /* RGB */
                mb2_framebuffer.red_mask_shift = p[32];
                mb2_framebuffer.red_mask_size = p[33];
                mb2_framebuffer.green_mask_shift = p[34];
                mb2_framebuffer.green_mask_size = p[35];
                mb2_framebuffer.blue_mask_shift = p[36];
                mb2_framebuffer.blue_mask_size = p[37];
            } else if (mb2_framebuffer.bpp == 32) {
                mb2_framebuffer.red_mask_size = 8;
                mb2_framebuffer.red_mask_shift = 16;
                mb2_framebuffer.green_mask_size = 8;
                mb2_framebuffer.green_mask_shift = 8;
                mb2_framebuffer.blue_mask_size = 8;
                mb2_framebuffer.blue_mask_shift = 0;
            }
            mb2_fb_ptrs[0] = &mb2_framebuffer;
            fb_count = 1;
            break;
        }
        case 3: { /* module */
            u32 mod_start = *(u32 *)(p + 8);
            u32 mod_end = *(u32 *)(p + 12);
            char *cmd = (char *)(p + 16);
            if (mod_count < MB2_MAX_MODULES) {
                struct limine_file *f = &mb2_files[mod_count];
                memset(f, 0, sizeof(*f));
                f->address = (void *)(uintptr_t)mod_start;
                f->size = mod_end - mod_start;
                if (cmd[0] != '\0') {
                    f->path = cmd;
                } else {
                    snprintf(mb2_module_paths[mod_count],
                             sizeof(mb2_module_paths[mod_count]),
                             "module%llu", (unsigned long long)mod_count);
                    f->path = mb2_module_paths[mod_count];
                }
                mb2_file_ptrs[mod_count] = f;
                mod_count++;
            }
            if (mod_end > mod_start) {
                mb2_add_memmap(mod_start, mod_end - mod_start,
                               LIMINE_MEMMAP_EXECUTABLE_AND_MODULES);
            }
            break;
        }
        case 14: /* ACPI old RSDP */
        case 15: { /* ACPI new RSDP */
            u32 copy = tag->type == 15 ? 36 : 20;
            if (tag->size >= 8 + copy) {
                memcpy(mb2_rsdp_copy, p + 8, copy);
                mb2_rsdp_response.address = mb2_rsdp_copy;
                go_rsdp_response = &mb2_rsdp_response;
            }
            break;
        }
        default:
            break;
        }
        p += (tag->size + 7) & ~(u32)7;
    }

    /* The kernel image itself becomes an executable/modules region so it
     * is reserved by the PMM and identity mapped by the VMM. */
    mb2_add_memmap((u64)(uintptr_t)_kernel_start,
                   (u64)(uintptr_t)_kernel_end - (u64)(uintptr_t)_kernel_start,
                   LIMINE_MEMMAP_EXECUTABLE_AND_MODULES);

    mb2_memmap_response.entry_count = mb2_entry_count;
    mb2_memmap_response.entries = mb2_entry_ptrs;
    go_memmap_response = &mb2_memmap_response;

    if (fb_count != 0) {
        mb2_fb_response.framebuffer_count = 1;
        mb2_fb_response.framebuffers = mb2_fb_ptrs;
        go_fb_response = &mb2_fb_response;
    }
    if (mod_count != 0) {
        mb2_module_response.module_count = mod_count;
        mb2_module_response.modules = mb2_file_ptrs;
        go_module_response = &mb2_module_response;
    }
}

void kmain(u32 mb_magic, void *mb_info)
#else
void kmain(void)
#endif
{
#if defined(__i386__)
    mb2_setup_boot_info(mb_magic, mb_info);
    if (go_memmap_response == 0) {
        for (;;) {
            go_cpu_wait_interrupt();
        }
    }
#else
    if (LIMINE_BASE_REVISION_SUPPORTED(limine_base_revision) == false) {
        for (;;) {
            go_cpu_wait_interrupt();
        }
    }

    go_fb_response = framebuffer_request.response;
    go_memmap_response = memmap_request.response;
    go_hhdm_response = hhdm_request.response;
    go_mp_response = mp_request.response;
    go_module_response = module_request.response;
    go_tsc_response = tsc_request.response;
    go_rsdp_response = rsdp_request.response;
    go_exec_response = exec_addr_request.response;
#endif

    /* Minimal early console: serial (COM1) so panics are visible even without
     * a framebuffer. */
    serial_init();
    serial_write("GoOS: serial console up\n");

    if (bootloader_info_request.response != 0) {
        printf("bootloader: %s %s\n", bootloader_info_request.response->name,
               bootloader_info_request.response->version);
    }

    cpu_print_info();

    /* Descriptors and interrupts. */
    gdt_init();
    idt_init();
    idt_load();

    /* Physical memory, then virtual memory, then the kernel heap. */
    vmm_set_hhdm(go_hhdm_response ? go_hhdm_response->offset : 0);
    if (go_memmap_response != 0) {
        pmm_init(go_memmap_response);
        vmm_init(go_memmap_response, go_hhdm_response, go_exec_response,
                 go_fb_response);
    }
    heap_init();
    pmm_dump();

    /* Console and fonts. */
    console_init(go_fb_response);
    font_init();
    symtab_init(go_module_response);
    print_banner();

    /* Timers and SMP. */
    pic_init();
    ioapic_init(IOAPIC_BASE);
    timer_init();
    apic_init(0);
    smp_init(go_mp_response);

    /* ACPI / PCI / drivers. */
    acpi_init(go_rsdp_response);
    pmm_reclaim_acpi(go_memmap_response);
    pci_init();
    disk_init();
    driver_init_all();
    ps2kbd_init();

    /* Syscalls, scheduler, filesystems. */
    rtc_init(); /* wall clock anchor (CMOS RTC + monotonic offset) */
    syscall_init();
    sched_init();
    xhci_after_sched_init(); /* USB HID poll threads (needs scheduler) */
    virtio_input_after_sched_init(); /* virtio-input event threads */
    ac97_after_sched_init();     /* AC'97 startup blip (if present) */
    net_after_sched_init();    /* lwIP netinit thread (needs scheduler) */
    vfs_init();
    vfs_mount_initramfs(go_module_response);
    usermode_start_shell();    /* embedded ring-3 shell thread */
    disk_list();
    fs_mount_all();

    printf("\nGoOS is up. %u CPU(s), %u threads.\n", cpu_count(), thread_count());

    /* Idle loop; the timer tick drives scheduling. */
    sched_idle_loop();

    /* Not reached. */
    for (;;) {
        go_cpu_wait_interrupt();
    }
}
