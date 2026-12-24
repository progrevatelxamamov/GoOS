/* Kernel symbol table, parsed from the kernel ELF image itself when it
 * is handed to us as a boot module named "kernel.elf" (see limine.conf).
 * Used to symbolise the panic backtrace.  Everything degrades quietly
 * to plain addresses when no module is present. */
#ifndef GOOS_SYMTAB_H
#define GOOS_SYMTAB_H

#include <base.h>

#ifdef __cplusplus
extern "C" {
#endif

void symtab_init(void *module_response);
bool symtab_ready(void);

/* Resolve an instruction address to "function+offset".
 * Returns true and fills name_out/off_out on success. */
bool sym_lookup(uintptr_t addr, const char **name_out, u64 *off_out);

/* Resolve an instruction address to a DWARF source position
 * (file + line) via libdwarf line tables.  Returns false when no line
 * row covers the address. */
bool sym_dwarf_lookup(uintptr_t addr, const char **file_out, u32 *line_out);

#ifdef __cplusplus
}
#endif

#endif /* GOOS_SYMTAB_H */
