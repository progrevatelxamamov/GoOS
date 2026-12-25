/* Virtual memory manager / x86 page tables. */
#ifndef GOOS_MM_VMM_H
#define GOOS_MM_VMM_H

#include <base.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef u64 page_table_t;

#define VMM_WRITE 0x1
#define VMM_USER  0x2
#define VMM_EXEC  0x4
#define VMM_NX    0x8
#define VMM_HUGE  0x10
#define VMM_MMIO  0x20

void vmm_init(void *memmap_response, void *hhdm_response,
              void *exec_addr_response, void *fb_response);

u64  vmm_hhdm_offset(void);
void vmm_set_hhdm(u64 offset);
uintptr_t vmm_phys_to_virt(phys_addr_t phys);

uintptr_t vmm_map(page_table_t pt, uintptr_t virt, phys_addr_t phys,
                  size_t pages, u64 flags);
void vmm_unmap(page_table_t pt, uintptr_t virt, size_t pages);
uintptr_t vmm_get_phys(page_table_t pt, uintptr_t virt);
bool vmm_is_mapped(page_table_t pt, uintptr_t virt);

void vmm_switch(page_table_t pt);
page_table_t vmm_kernel_pt(void);
/* Root of the currently loaded address space (CR3). */
page_table_t vmm_current(void);
page_table_t vmm_create(void);
void vmm_destroy(page_table_t pt);

uintptr_t vmm_map_mmio(phys_addr_t phys, size_t size);
void vmm_unmap_mmio(uintptr_t virt, size_t size);

/* Map a virtual range backed by fresh physical pages. */
uintptr_t vmm_alloc_map(page_table_t pt, uintptr_t virt, size_t pages, u64 flags);

/* Kernel virtual addresses of the image bounds (from the linker script). */
extern char _kernel_start[];
extern char _kernel_end[];

#ifdef __cplusplus
}
#endif

#endif /* GOOS_MM_VMM_H */
