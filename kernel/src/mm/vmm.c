#include <arch/x86/cpu.h>
#include <mm/vmm.h>
#include <mm/pmm.h>
#include <string.h>
#include <stdio.h>
#include <limine.h>

#if defined(__x86_64__)
#   define PT_LEVELS 4
#   define MMIO_BASE 0xffff888000000000ULL
#elif defined(__i386__)
#   define PT_LEVELS 2
#   define MMIO_BASE 0xE0000000UL
#else
#   error "Unsupported architecture"
#endif

#define ENTRIES_PER_TABLE 512

#define PTE_PRESENT  0x001
#define PTE_WRITE    0x002
#define PTE_USER     0x004
#define PTE_PWT      0x008
#define PTE_PCD      0x010
#define PTE_ACCESSED 0x020
#define PTE_DIRTY    0x040
#define PTE_PS       0x080
#define PTE_GLOBAL   0x100
#define PTE_NX       (1ULL << 63)

static u64 hhdm_offset_val = 0;
static page_table_t kernel_pt = 0;   /* the one kernel root (immutable) */
static page_table_t current_pt = 0;  /* root loaded in CR3 right now */

u64 vmm_hhdm_offset(void) {
    return hhdm_offset_val;
}

void vmm_set_hhdm(u64 offset) {
    hhdm_offset_val = offset;
}

uintptr_t vmm_phys_to_virt(phys_addr_t phys) {
    if (hhdm_offset_val == 0) {
        return (uintptr_t)phys;
    }
    return (uintptr_t)(hhdm_offset_val + phys);
}

/* ------------------------------------------------------------------------- */
/* Table walk                                                                */
/* ------------------------------------------------------------------------- */

#if defined(__x86_64__)
GOINLINE u64 *table_entry(u64 *table, uintptr_t virt, int level) {
    static const int shifts[4] = { 39, 30, 21, 12 };
    (void)level;
    int index = (int)((virt >> shifts[level]) & 0x1ff);
    return &table[index];
}

static u64 *walk(u64 *root, uintptr_t virt, bool create) {
    u64 *table = root;
    for (int level = 0; level < 3; level++) {
        u64 *entry = table_entry(table, virt, level);
        if (!(*entry & PTE_PRESENT)) {
            if (!create) {
                return 0;
            }
            uintptr_t pa = pmm_alloc_zeroed();
            if (pa == 0) {
                return 0;
            }
            *entry = pa | PTE_PRESENT | PTE_WRITE | PTE_USER;
        }
        uintptr_t next = *entry & 0x000ffffffffff000ULL;
        table = (u64 *)(uintptr_t)vmm_phys_to_virt((phys_addr_t)next);
    }
    return table_entry(table, virt, 3);
}
#else
GOINLINE u64 *table_entry(u64 *table, uintptr_t virt, int level) {
    static const int shifts[2] = { 22, 12 };
    int index = (int)((virt >> shifts[level]) & 0x3ff);
    (void)level;
    return &table[index];
}

static u64 *walk(u64 *root, uintptr_t virt, bool create) {
    u64 *entry = table_entry(root, virt, 0);
    if (!(*entry & PTE_PRESENT)) {
        if (!create) {
            return 0;
        }
        uintptr_t pa = pmm_alloc_zeroed();
        if (pa == 0) {
            return 0;
        }
        *entry = pa | PTE_PRESENT | PTE_WRITE | PTE_USER;
    }
    uintptr_t pt = *entry & 0xfffff000ULL;
    return table_entry((u64 *)(uintptr_t)vmm_phys_to_virt((phys_addr_t)pt), virt, 1);
}
#endif

static u64 make_pte(phys_addr_t phys, u64 flags, bool huge) {
    u64 pte = (u64)phys;
    pte |= PTE_PRESENT | PTE_ACCESSED;
    if (flags & VMM_WRITE) {
        pte |= PTE_WRITE;
    }
    if (flags & VMM_USER) {
        pte |= PTE_USER;
    }
    if (flags & VMM_HUGE) {
        pte |= PTE_PS;
    }
    if (flags & VMM_MMIO) {
        pte |= PTE_PCD | PTE_PWT;
    }
    if (flags & VMM_NX) {
        pte |= PTE_NX;
    }
    if (!(flags & VMM_EXEC) && !(flags & VMM_MMIO)) {
        /* Default to NX for mappings that did not ask for execution. */
        pte |= PTE_NX;
    }
    return pte;
}

uintptr_t vmm_map(page_table_t pt, uintptr_t virt, phys_addr_t phys,
                  size_t pages, u64 flags) {
    u64 *root = (u64 *)(uintptr_t)vmm_phys_to_virt((phys_addr_t)pt);
    for (size_t i = 0; i < pages; i++) {
        uintptr_t v = virt + i * PAGE_SIZE_4K;
        u64 *pte = walk(root, v, true);
        if (pte == 0) {
            return 0;
        }
        *pte = make_pte(phys + i * PAGE_SIZE_4K, flags, false);
    }
    return virt;
}

void vmm_unmap(page_table_t pt, uintptr_t virt, size_t pages) {
    u64 *root = (u64 *)(uintptr_t)vmm_phys_to_virt((phys_addr_t)pt);
    for (size_t i = 0; i < pages; i++) {
        uintptr_t v = virt + i * PAGE_SIZE_4K;
        u64 *pte = walk(root, v, false);
        if (pte != 0 && (*pte & PTE_PRESENT)) {
            uintptr_t pa = *pte & 0x000ffffffffff000ULL;
            *pte = 0;
            pmm_free((uintptr_t)pa);
        }
        invlpg(v);
    }
}

uintptr_t vmm_get_phys(page_table_t pt, uintptr_t virt) {
    u64 *root = (u64 *)(uintptr_t)vmm_phys_to_virt((phys_addr_t)pt);
    u64 *pte = walk(root, virt, false);
    if (pte == 0 || !(*pte & PTE_PRESENT)) {
        return 0;
    }
    return (uintptr_t)(*pte & 0x000ffffffffff000ULL);
}

bool vmm_is_mapped(page_table_t pt, uintptr_t virt) {
    return vmm_get_phys(pt, virt) != 0;
}

void vmm_switch(page_table_t pt) {
    if (pt == 0) {
        return;
    }
    write_cr3((uintptr_t)pt);
    /* NOTE: kernel_pt (the kernel root returned by vmm_kernel_pt())
     * must never be overwritten here — user address spaces switch
     * CR3 too, and kernel-half copies/MMIO mapping anchor on the
     * true kernel root. */
    current_pt = pt;
}

page_table_t vmm_current(void) {
    return current_pt;
}

page_table_t vmm_kernel_pt(void) {
    return kernel_pt;
}

page_table_t vmm_create(void) {
    uintptr_t pa = pmm_alloc_zeroed();
    if (pa == 0) {
        return 0;
    }
    u64 *root = (u64 *)(uintptr_t)vmm_phys_to_virt((phys_addr_t)pa);
    /* Copy the kernel half so user address spaces can reach the kernel. */
#if defined(__x86_64__)
    u64 *kroot = (u64 *)(uintptr_t)vmm_phys_to_virt((phys_addr_t)vmm_kernel_pt());
    for (int i = 256; i < ENTRIES_PER_TABLE; i++) {
        root[i] = kroot[i];
    }
#else
    /* IA-32: share every populated kernel PD entry (identity map,
     * kernel image, HHDM): ring 0 must reach kernel code, stacks and
     * direct-map pages from any address space, and the int 0x80 entry
     * lands on the TSS kernel stack.  User mappings must therefore
     * live in PD slots the kernel does not occupy — elfload verifies
     * that (elf_user_range_free) before mapping anything. */
    u64 *kroot = (u64 *)(uintptr_t)vmm_phys_to_virt((phys_addr_t)vmm_kernel_pt());
    for (int i = 0; i < ENTRIES_PER_TABLE; i++) {
        if (kroot[i] & PTE_PRESENT) {
            root[i] = kroot[i];
        }
    }
#endif
    return (page_table_t)pa;
}

void vmm_destroy(page_table_t pt) {
    if (pt == 0) {
        return;
    }
    pmm_free((uintptr_t)pt);
}

uintptr_t vmm_map_mmio(phys_addr_t phys, size_t size) {
    size_t pages = (size + PAGE_SIZE_4K - 1) / PAGE_SIZE_4K;
    uintptr_t virt = (uintptr_t)(MMIO_BASE + phys);
    vmm_map(vmm_kernel_pt(), virt, phys, pages, VMM_WRITE | VMM_MMIO | VMM_NX);
    return virt;
}

void vmm_unmap_mmio(uintptr_t virt, size_t size) {
    size_t pages = (size + PAGE_SIZE_4K - 1) / PAGE_SIZE_4K;
    vmm_unmap(vmm_kernel_pt(), virt, pages);
}

uintptr_t vmm_alloc_map(page_table_t pt, uintptr_t virt, size_t pages, u64 flags) {
    for (size_t i = 0; i < pages; i++) {
        uintptr_t pa = pmm_alloc_zeroed();
        if (pa == 0) {
            return 0;
        }
        vmm_map(pt, virt + i * PAGE_SIZE_4K, (phys_addr_t)pa, 1, flags);
    }
    return virt;
}

/* ------------------------------------------------------------------------- */
/* Init                                                                      */
/* ------------------------------------------------------------------------- */

void vmm_init(void *memmap_response, void *hhdm_response,
              void *exec_addr_response, void *fb_response) {
    struct limine_memmap_response *map = memmap_response;
    struct limine_hhdm_response *hhdm = hhdm_response;
    struct limine_executable_address_response *exec = exec_addr_response;

    hhdm_offset_val = hhdm ? hhdm->offset : 0;

    /* Build the kernel page table. */
    uintptr_t root_pa = pmm_alloc_zeroed();
    if (root_pa == 0) {
        extern void kernel_panic(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
        kernel_panic("vmm: failed to allocate the kernel page directory");
    }
    kernel_pt = (page_table_t)root_pa;
    u64 *root = (u64 *)(uintptr_t)vmm_phys_to_virt((phys_addr_t)root_pa);
    memset(root, 0, PAGE_SIZE_4K);

    /* Map the kernel image. */
    if (exec != 0) {
        uint64_t slide = exec->virtual_base - exec->physical_base;
        for (uint64_t i = 0; i < map->entry_count; i++) {
            struct limine_memmap_entry *e = map->entries[i];
            if (e->type != LIMINE_MEMMAP_EXECUTABLE_AND_MODULES) {
                continue;
            }
            uintptr_t virt = (uintptr_t)(e->base + slide);
            vmm_map(kernel_pt, virt, (phys_addr_t)e->base,
                    (size_t)((e->length + PAGE_SIZE_4K - 1) / PAGE_SIZE_4K),
                    VMM_WRITE | VMM_EXEC);
        }
    }

    /* Map all RAM into the higher-half direct map. */
    for (uint64_t i = 0; i < map->entry_count; i++) {
        struct limine_memmap_entry *e = map->entries[i];
        switch (e->type) {
        case LIMINE_MEMMAP_USABLE:
        case LIMINE_MEMMAP_ACPI_RECLAIMABLE:
        case LIMINE_MEMMAP_BOOTLOADER_RECLAIMABLE:
            break;
        default:
            continue;
        }
        uintptr_t virt = (uintptr_t)(hhdm_offset_val + e->base);
        size_t pages = (size_t)((e->length + PAGE_SIZE_4K - 1) / PAGE_SIZE_4K);
        vmm_map(kernel_pt, virt, (phys_addr_t)e->base, pages,
                VMM_WRITE | VMM_NX);
    }

    /* Map framebuffers. */
    if (fb_response != 0) {
        struct limine_framebuffer_response *fb = fb_response;
        for (uint64_t i = 0; i < fb->framebuffer_count; i++) {
            struct limine_framebuffer *f = fb->framebuffers[i];
            uintptr_t virt = (uintptr_t)(hhdm_offset_val + (phys_addr_t)(uintptr_t)f->address);
            size_t pages = (size_t)(((f->pitch * f->height) + PAGE_SIZE_4K - 1) / PAGE_SIZE_4K);
            vmm_map(kernel_pt, virt, (phys_addr_t)(uintptr_t)f->address, pages,
                    VMM_WRITE | VMM_NX);
            /* Remember the direct mapping for the console. */
            f->address = (void *)virt;
        }
    }

    vmm_switch(kernel_pt);
    printf("vmm: kernel page table at phys 0x%llx, HHDM at 0x%llx\n",
           (unsigned long long)root_pa, (unsigned long long)hhdm_offset_val);
}
