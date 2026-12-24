#include <mm/heap.h>
#include <mm/pmm.h>
#include <mm/vmm.h>
#include <arch.h>
#include <stdio.h>

extern void *dlmalloc(size_t bytes);
extern void dlfree(void *mem);
extern void *dlcalloc(size_t n_elements, size_t elem_size);
extern void *dlrealloc(void *oldmem, size_t bytes);
extern size_t dlmalloc_usable_size(void *mem);

static uintptr_t heap_base = 0;
static uintptr_t heap_limit = 0;
static uintptr_t heap_break = 0;

void heap_init(void) {
#if defined(__x86_64__)
    heap_base = KHEAP_BASE;
    heap_limit = heap_base + KHEAP_SIZE;
#else
    /* Put the IA-32 heap below the higher-half direct map. */
    u64 hhdm = vmm_hhdm_offset();
    if (hhdm > KHEAP_SIZE + 0x40000000ULL) {
        heap_base = (uintptr_t)(hhdm - KHEAP_SIZE);
    } else {
        heap_base = 0x80000000UL;
    }
    heap_limit = heap_base + KHEAP_SIZE;
#endif
    heap_break = 0;
    printf("heap: virtual region 0x%lx - 0x%lx\n", (unsigned long)heap_base,
           (unsigned long)heap_limit);
}

void *mbed_sbrk(intptr_t increment) {
    if (heap_break == 0) {
        heap_break = heap_base;
    }
    if (increment == 0) {
        return (void *)heap_break;
    }
    if (increment < 0) {
        /* MORECORE_CANNOT_TRIM is set; we never release memory. */
        return (void *)(intptr_t)-1;
    }

    uintptr_t old = heap_break;
    uintptr_t new_break = old + (uintptr_t)increment;
    uintptr_t need_end = (new_break + PAGE_SIZE_4K - 1) & ~(uintptr_t)(PAGE_SIZE_4K - 1);
    size_t pages = (size_t)((need_end - old) / PAGE_SIZE_4K);

    if (need_end > heap_limit) {
        return (void *)(intptr_t)-1;
    }

    for (size_t i = 0; i < pages; i++) {
        uintptr_t virt = old + i * PAGE_SIZE_4K;
        uintptr_t phys = pmm_alloc_zeroed();
        if (phys == 0) {
            return (void *)(intptr_t)-1;
        }
        vmm_map(vmm_kernel_pt(), virt, (phys_addr_t)phys, 1, VMM_WRITE | VMM_NX);
    }

    heap_break = new_break;
    return (void *)old;
}

void *kmalloc(size_t size) {
    return dlmalloc(size);
}

void *kcalloc(size_t nmemb, size_t size) {
    return dlcalloc(nmemb, size);
}

void *krealloc(void *ptr, size_t size) {
    return dlrealloc(ptr, size);
}

void kfree(void *ptr) {
    dlfree(ptr);
}

size_t ksize(void *ptr) {
    if (ptr == 0) {
        return 0;
    }
    return dlmalloc_usable_size(ptr);
}

void *kmemalign(size_t align, size_t size) {
    extern void *dlmemalign(size_t alignment, size_t bytes);
    return dlmemalign(align, size);
}

void heap_dump(void) {
    printf("heap: break=0x%lx limit=0x%lx\n", (unsigned long)heap_break,
           (unsigned long)heap_limit);
}
