/* Physical page allocator. */
#ifndef GOOS_MM_PMM_H
#define GOOS_MM_PMM_H

#include <base.h>

#ifdef __cplusplus
extern "C" {
#endif

#define PAGE_SIZE_4K 4096

void     pmm_init(void *memmap_response);
uintptr_t pmm_alloc(void);
uintptr_t pmm_alloc_zeroed(void);
uintptr_t pmm_alloc_contig(size_t pages, size_t align_pages);
void     pmm_free(uintptr_t phys);
void     pmm_free_contig(uintptr_t phys, size_t pages);
u64      pmm_total_pages(void);
u64      pmm_used_pages(void);
u64      pmm_free_pages(void);
void     pmm_dump(void);

/* Mark a physical range as used (used for the kernel image and page tables). */
void     pmm_reserve(uintptr_t phys, size_t pages);

/* Release ACPI_RECLAIMABLE pages after the tables have been consumed. */
void     pmm_reclaim_acpi(void *memmap_response);

#ifdef __cplusplus
}
#endif

#endif /* GOOS_MM_PMM_H */
