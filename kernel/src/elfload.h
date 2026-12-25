/* Minimal ELF32/ELF64 loader for ring-3 images: parses PT_LOAD
 * segments from an in-memory buffer and maps them into a fresh user
 * page table (no interpreter, no relocations — static PIE-less
 * executables only). */
#ifndef GOOS_ELFLOAD_H
#define GOOS_ELFLOAD_H

#include <base.h>
#include <mm/vmm.h>

#ifdef __cplusplus
extern "C" {
#endif

struct elf_image_info {
    uintptr_t entry;
    uintptr_t image_base; /* lowest mapped page of any PT_LOAD */
    uintptr_t image_top;  /* one past the highest PT_LOAD byte */
};

/* Load the ELF image at data[0..size) into pt.  Returns 0 on success.
 * Fails if any user range would collide with a top-level page-table
 * entry copied from the kernel (shared kernel PD slots on ia32 must
 * never gain user leaf mappings). */
int elf_load_user(page_table_t pt, const void *data, size_t size,
                  struct elf_image_info *info);

/* True when [base,end) does not touch any populated top-level slot
 * of pt (i.e. the range is exclusively ours to map). */
bool elf_user_range_free(page_table_t pt, uintptr_t base, uintptr_t end);

/* Write len bytes to a user VA through its physical pages (the user
 * table is not the active CR3 while loading). */
bool elf_write_user(page_table_t pt, uintptr_t va, const void *src,
                    size_t len);

#ifdef __cplusplus
}
#endif

#endif /* GOOS_ELFLOAD_H */
