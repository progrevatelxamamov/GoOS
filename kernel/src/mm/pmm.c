#include <mm/pmm.h>
#include <mm/vmm.h>
#include <string.h>
#include <stdio.h>
#include <limine.h>

/* Physical memory bitmap.  Allocated from the top of the highest usable
 * region during init, and accessed through the higher-half direct map. */
static u8 *bitmap = 0;
static u64 bitmap_bits = 0;
static u64 bitmap_bytes = 0;
static u64 total_pages = 0;
static u64 used_pages = 0;
static u64 alloc_hint = 0;

static void bitmap_set(uint64_t page) {
    if (page >= bitmap_bits) {
        return;
    }
    if ((bitmap[page / 8] & (u8)(1u << (page % 8))) == 0) {
        bitmap[page / 8] |= (u8)(1u << (page % 8));
        used_pages++;
    }
}

static void bitmap_clear(uint64_t page) {
    if (page >= bitmap_bits) {
        return;
    }
    if ((bitmap[page / 8] & (u8)(1u << (page % 8))) != 0) {
        bitmap[page / 8] &= (u8)~(1u << (page % 8));
        used_pages--;
    }
}

static bool bitmap_test(uint64_t page) {
    if (page >= bitmap_bits) {
        return true;
    }
    return (bitmap[page / 8] & (u8)(1u << (page % 8))) != 0;
}

static void bitmap_set_range(uint64_t start, uint64_t count) {
    for (uint64_t i = 0; i < count; i++) {
        bitmap_set(start + i);
    }
}

static void bitmap_clear_range(uint64_t start, uint64_t count) {
    for (uint64_t i = 0; i < count; i++) {
        bitmap_clear(start + i);
    }
}

static uintptr_t carve_from_top(struct limine_memmap_response *map, u64 pages) {
    /* Find the highest usable region and take pages from its top. */
    int best = -1;
    uint64_t best_top = 0;
    for (uint64_t i = 0; i < map->entry_count; i++) {
        struct limine_memmap_entry *e = map->entries[i];
        if (e->type != LIMINE_MEMMAP_USABLE) {
            continue;
        }
        uint64_t top = e->base + e->length;
        if (top > best_top) {
            best_top = top;
            best = (int)i;
        }
    }
    if (best < 0) {
        return 0;
    }
    struct limine_memmap_entry *e = map->entries[best];
    uint64_t top = e->base + e->length;
    uint64_t start = (top - pages * PAGE_SIZE_4K) & ~(uint64_t)(PAGE_SIZE_4K - 1);
    if (start < e->base) {
        return 0;
    }
    /* Shrink the region in place so later passes do not hand it out. */
    uint64_t new_len = start - e->base;
    e->length = new_len;
    return (uintptr_t)start;
}

void pmm_init(void *memmap_response) {
    struct limine_memmap_response *map = memmap_response;

    uint64_t max_base = 0;
    for (uint64_t i = 0; i < map->entry_count; i++) {
        struct limine_memmap_entry *e = map->entries[i];
        uint64_t top = e->base + e->length;
        if (top > max_base) {
            max_base = top;
        }
    }
    bitmap_bits = max_base / PAGE_SIZE_4K;
    bitmap_bytes = (bitmap_bits + 7) / 8;

    u64 bitmap_pages = (bitmap_bytes + PAGE_SIZE_4K - 1) / PAGE_SIZE_4K;
    uintptr_t bitmap_phys = carve_from_top(map, bitmap_pages);
    if (bitmap_phys == 0) {
        extern void kernel_panic(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
        kernel_panic("pmm: out of memory while allocating the physical bitmap");
    }

    bitmap = (u8 *)(uintptr_t)vmm_phys_to_virt((phys_addr_t)bitmap_phys);
    memset(bitmap, 0, bitmap_bytes);

    total_pages = 0;
    used_pages = 0;

    for (uint64_t i = 0; i < map->entry_count; i++) {
        struct limine_memmap_entry *e = map->entries[i];
        uint64_t start = e->base / PAGE_SIZE_4K;
        uint64_t count = e->length / PAGE_SIZE_4K;
        switch (e->type) {
        case LIMINE_MEMMAP_USABLE:
            total_pages += count;
            break;
        case LIMINE_MEMMAP_ACPI_RECLAIMABLE:
            /* Keep the pages marked used (bitmap + counter) until ACPI
             * tables are parsed and pmm_reclaim_acpi() releases them. */
            total_pages += count;
            bitmap_set_range(start, count);
            break;
        case LIMINE_MEMMAP_BOOTLOADER_RECLAIMABLE:
        case LIMINE_MEMMAP_EXECUTABLE_AND_MODULES:
        case LIMINE_MEMMAP_FRAMEBUFFER:
        case LIMINE_MEMMAP_RESERVED:
        case LIMINE_MEMMAP_RESERVED_MAPPED:
        case LIMINE_MEMMAP_ACPI_NVS:
        case LIMINE_MEMMAP_BAD_MEMORY:
        default:
            bitmap_set_range(start, count);
            break;
        }
    }

    /* The bitmap itself is used. */
    bitmap_set_range(bitmap_phys / PAGE_SIZE_4K, bitmap_pages);

    printf("pmm: %llu MiB physical memory, bitmap at phys 0x%lx (%llu KiB)\n",
           (unsigned long long)(total_pages * PAGE_SIZE_4K / (1024 * 1024)),
           (unsigned long)bitmap_phys, (unsigned long long)(bitmap_bytes / 1024));
}

uintptr_t pmm_alloc(void) {
    for (uint64_t i = 0; i < bitmap_bits; i++) {
        uint64_t page = (alloc_hint + i) % bitmap_bits;
        if (!bitmap_test(page)) {
            bitmap_set(page);
            alloc_hint = page + 1;
            return (uintptr_t)(page * PAGE_SIZE_4K);
        }
    }
    extern void kernel_panic(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
    kernel_panic("pmm: out of physical memory");
    return 0;
}

uintptr_t pmm_alloc_zeroed(void) {
    uintptr_t pa = pmm_alloc();
    memset((void *)(uintptr_t)vmm_phys_to_virt((phys_addr_t)pa), 0, PAGE_SIZE_4K);
    return pa;
}

uintptr_t pmm_alloc_contig(size_t pages, size_t align_pages) {
    if (pages == 0) {
        return 0;
    }
    uint64_t align = align_pages ? align_pages : 1;
    for (uint64_t start = 0; start + pages <= bitmap_bits; start += align) {
        bool ok = true;
        for (uint64_t i = 0; i < pages; i++) {
            if (bitmap_test(start + i)) {
                ok = false;
                start = start + i;
                break;
            }
        }
        if (ok) {
            bitmap_set_range(start, pages);
            return (uintptr_t)(start * PAGE_SIZE_4K);
        }
    }
    extern void kernel_panic(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
    kernel_panic("pmm: out of contiguous physical memory (%llu pages)",
                 (unsigned long long)pages);
    return 0;
}

void pmm_free(uintptr_t phys) {
    bitmap_clear(phys / PAGE_SIZE_4K);
}

void pmm_free_contig(uintptr_t phys, size_t pages) {
    bitmap_clear_range(phys / PAGE_SIZE_4K, pages);
}

void pmm_reserve(uintptr_t phys, size_t pages) {
    bitmap_set_range(phys / PAGE_SIZE_4K, pages);
}

u64 pmm_total_pages(void) { return total_pages; }
u64 pmm_used_pages(void) { return used_pages; }
u64 pmm_free_pages(void) { return total_pages - used_pages; }

void pmm_dump(void) {
    printf("pmm: total=%llu used=%llu free=%llu pages\n",
           (unsigned long long)total_pages, (unsigned long long)used_pages,
           (unsigned long long)(total_pages - used_pages));
}

/* Release ACPI_RECLAIMABLE regions once the tables have been copied out. */
void pmm_reclaim_acpi(void *memmap_response) {
    struct limine_memmap_response *map = memmap_response;
    if (map == 0) {
        return;
    }
    for (uint64_t i = 0; i < map->entry_count; i++) {
        struct limine_memmap_entry *e = map->entries[i];
        if (e->type != LIMINE_MEMMAP_ACPI_RECLAIMABLE) {
            continue;
        }
        uint64_t start = e->base / PAGE_SIZE_4K;
        uint64_t count = e->length / PAGE_SIZE_4K;
        bitmap_clear_range(start, count);
    }
}
