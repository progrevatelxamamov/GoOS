/*
 * Kernel symbol table for panic backtraces.
 *
 * The ISO/HDD boot images carry a copy of the kernel ELF as the boot
 * module "kernel.elf".  At boot we locate that module, and use libelf
 * (vendor/libelf + vendor/libbele) to pull its .symtab/.strtab sections
 * into memory.  sym_lookup() then resolves an address to the nearest
 * STT_FUNC symbol below it.
 *
 * On top of that, libdwarf (vendor/libdwarf) is driven through its
 * in-memory object interface (dwarf_object_init_b) fed with the ELF
 * .debug_* sections.  All line-table rows from all compile units are
 * materialised once at boot into a flat array, so sym_dwarf_lookup()
 * is a plain scan that stays safe to call from the panic path after
 * interrupts are off.  Everything degrades quietly to raw addresses
 * when the module or its debug sections are absent.
 */

#include <symtab.h>
#include <mm/heap.h>
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <limine.h>

/* libelf's public header follows the same conventions as our libc. */
#include "elf.h"

/* libdwarf consumes the ELF sections through callback methods; the
 * freestanding build never touches fd/mmap paths (see
 * patches/libdwarf-freestanding-config.patch). */
#include "dwarf.h"
#include "libdwarf.h"

#ifndef ELFCLASS64
#define ELFCLASS64 2 /* ELFCLASS64 from the ELF spec; libelf keeps it in dat.h */
#endif

struct elf64_sym {
    u32 name;
    u8 info;
    u8 other;
    u16 shndx;
    u64 value;
    u64 size;
};

struct elf32_sym {
    u32 name;
    u32 value;
    u32 size;
    u8 info;
    u8 other;
    u16 shndx;
};

static u8 *symtab_data;
static u64 symtab_size;
static u8 *strtab_data;
static u64 strtab_size;
static bool is64;

bool symtab_ready(void) {
    return symtab_data != 0 && strtab_data != 0;
}

/* ------------------------------------------------------------------------- */
/* DWARF line rows via libdwarf's object interface                           */
/* ------------------------------------------------------------------------- */

struct dwarf_section_desc {
    const char *name;
    u8 *data;
    u64 size;
};

struct dwarf_object {
    struct dwarf_section_desc sections[16];
    u32 count;
    u64 filesize;
};

static struct dwarf_object dwarf_obj;

struct dwarf_line_row {
    u64 addr;
    u32 line;
    char *file;
};

static struct dwarf_line_row *line_rows;
static u64 line_row_count;
static u64 line_row_capacity;

static bool dwarf_line_row_add(u64 addr, u32 line, const char *file) {
    if (file == 0) {
        return false;
    }
    if (line_row_count == line_row_capacity) {
        u64 newcap = line_row_capacity ? line_row_capacity * 2 : 8192;
        struct dwarf_line_row *grown =
            (struct dwarf_line_row *)realloc(line_rows, (size_t)newcap * sizeof(*grown));
        if (grown == 0) {
            return false;
        }
        line_rows = grown;
        line_row_capacity = newcap;
    }
    /* Rows arrive grouped by compile unit, so the same source path
     * repeats in long runs: keep a one-entry cache instead of copying
     * the string for every row. */
    static char *cached_key;
    static char *cached_copy;
    char *copy;
    if (cached_key != 0 && strcmp(file, cached_key) == 0) {
        copy = cached_copy;
    } else {
        copy = strdup(file);
        if (copy == 0) {
            return false;
        }
        char *key = strdup(file);
        if (key != 0) {
            free(cached_key);
            cached_key = key;
            cached_copy = copy;
        }
    }
    line_rows[line_row_count].addr = addr;
    line_rows[line_row_count].line = line;
    line_rows[line_row_count].file = copy;
    line_row_count++;
    return true;
}

static int dwarf_obj_section_info(void *obj, Dwarf_Unsigned section_index,
                                  Dwarf_Obj_Access_Section_a *return_section,
                                  int *error) {
    struct dwarf_object *o = (struct dwarf_object *)obj;
    *error = 0;
    if (section_index >= o->count) {
        return DW_DLV_NO_ENTRY;
    }
    const struct dwarf_section_desc *s = &o->sections[section_index];
    return_section->as_name = s->name;
    return_section->as_type = 0;
    return_section->as_flags = 0;
    return_section->as_addr = 0;
    return_section->as_offset = 0;
    return_section->as_size = s->size;
    return_section->as_link = 0;
    return_section->as_info = 0;
    return_section->as_addralign = 1;
    return_section->as_entrysize = 1;
    return DW_DLV_OK;
}

static Dwarf_Small dwarf_obj_byte_order(void *obj) {
    (void)obj;
    return DW_END_little;
}

static Dwarf_Small dwarf_obj_length_size(void *obj) {
    (void)obj;
    return 4; /* DWARF32 offsets in both kernel profiles */
}

static Dwarf_Small dwarf_obj_pointer_size(void *obj) {
    (void)obj;
    return is64 ? 8 : 4;
}

static Dwarf_Unsigned dwarf_obj_filesize(void *obj) {
    struct dwarf_object *o = (struct dwarf_object *)obj;
    return o->filesize;
}

static Dwarf_Unsigned dwarf_obj_section_count(void *obj) {
    struct dwarf_object *o = (struct dwarf_object *)obj;
    return o->count;
}

static int dwarf_obj_load_section(void *obj, Dwarf_Unsigned section_index,
                              Dwarf_Small **return_data, int *error) {
    struct dwarf_object *o = (struct dwarf_object *)obj;
    *error = 0;
    if (section_index >= o->count) {
        return DW_DLV_NO_ENTRY;
    }
    *return_data = o->sections[section_index].data;
    return DW_DLV_OK;
}

static const Dwarf_Obj_Access_Methods_a dwarf_methods = {
    dwarf_obj_section_info,
    dwarf_obj_byte_order,
    dwarf_obj_length_size,
    dwarf_obj_pointer_size,
    dwarf_obj_filesize,
    dwarf_obj_section_count,
    dwarf_obj_load_section,
    0, /* no relocations: the module is a linked executable image */
    0, /* no load_section_a: malloc copies only */
    0, /* no finish hook */
};

static Dwarf_Obj_Access_Interface_a dwarf_interface;

/* The fd-based libdwarf entry points are not compiled into the kernel
 * (dwarf_seekr.c needs open/read/lseek).  Generic init still references
 * the closer on finish paths, so provide inert stubs: the object
 * interface used above never calls them. */
int _dwarf_readr(int fd, char *buf, Dwarf_Unsigned size,
                 Dwarf_Unsigned *sizeread_out) {
    (void)fd; (void)buf; (void)size; (void)sizeread_out;
    return DW_DLV_ERROR;
}

int _dwarf_seekr(int fd, Dwarf_Unsigned loc, int seektype,
                 Dwarf_Unsigned *out_loc) {
    (void)fd; (void)loc; (void)seektype; (void)out_loc;
    return DW_DLV_ERROR;
}

void _dwarf_closer(int fd) {
    (void)fd;
}

int _dwarf_openr(const char *name) {
    (void)name;
    return -1;
}

static void dwarf_drop_error(Dwarf_Debug dbg, Dwarf_Error *errp) {
    if (errp != 0 && *errp != 0) {
        dwarf_dealloc(dbg, *errp, DW_DLA_ERROR);
        *errp = 0;
    }
}

static void dwarf_load_lines(void) {
    if (dwarf_obj.count == 0) {
        return;
    }
    dwarf_interface.ai_object = &dwarf_obj;
    dwarf_interface.ai_methods = &dwarf_methods;

    Dwarf_Debug dbg = 0;
    Dwarf_Error err = 0;
    int res = dwarf_object_init_b(&dwarf_interface, 0, 0, DW_GROUPNUMBER_ANY,
                                  &dbg, &err);
    if (res != DW_DLV_OK || dbg == 0) {
        printf("symtab: libdwarf could not parse DWARF (res=%d)\n", res);
        dwarf_drop_error(dbg, &err);
        return;
    }

    for (;;) {
        Dwarf_Die cu_die = 0;
        Dwarf_Unsigned cu_header_length = 0;
        Dwarf_Half version_stamp = 0;
        Dwarf_Off abbrev_offset = 0;
        Dwarf_Half address_size = 0;
        Dwarf_Half length_size = 0;
        Dwarf_Half extension_size = 0;
        Dwarf_Sig8 type_signature;
        Dwarf_Unsigned typeoffset = 0;
        Dwarf_Unsigned next_cu_offset = 0;
        Dwarf_Half header_cu_type = 0;
        Dwarf_Error cu_err = 0;
        memset(&type_signature, 0, sizeof(type_signature));

        res = dwarf_next_cu_header_e(dbg, 1, &cu_die, &cu_header_length,
                                     &version_stamp, &abbrev_offset,
                                     &address_size, &length_size,
                                     &extension_size, &type_signature,
                                     &typeoffset, &next_cu_offset,
                                     &header_cu_type, &cu_err);
        if (res == DW_DLV_NO_ENTRY) {
            break;
        }
        if (res != DW_DLV_OK) {
            dwarf_drop_error(dbg, &cu_err);
            break;
        }

        Dwarf_Unsigned line_version = 0;
        Dwarf_Small table_count = 0;
        Dwarf_Line_Context ctx = 0;
        Dwarf_Error line_err = 0;
        res = dwarf_srclines_b(cu_die, &line_version, &table_count, &ctx,
                               &line_err);
        if (res == DW_DLV_OK && table_count == 1 && ctx != 0) {
            Dwarf_Line *linebuf = 0;
            Dwarf_Signed linecount = 0;
            Dwarf_Error buf_err = 0;
            res = dwarf_srclines_from_linecontext(ctx, &linebuf, &linecount,
                                                  &buf_err);
            if (res == DW_DLV_OK) {
                for (Dwarf_Signed i = 0; i < linecount; i++) {
                    Dwarf_Addr addr = 0;
                    Dwarf_Unsigned lineno = 0;
                    char *filename = 0;
                    Dwarf_Error row_err = 0;
                    if (dwarf_lineaddr(linebuf[i], &addr, &row_err) != DW_DLV_OK) {
                        dwarf_drop_error(dbg, &row_err);
                        continue;
                    }
                    if (dwarf_lineno(linebuf[i], &lineno, &row_err) != DW_DLV_OK) {
                        dwarf_drop_error(dbg, &row_err);
                        continue;
                    }
                    if (dwarf_linesrc(linebuf[i], &filename, &row_err) != DW_DLV_OK) {
                        dwarf_drop_error(dbg, &row_err);
                        continue;
                    }
                    if (addr != 0 && filename != 0) {
                        (void)dwarf_line_row_add((u64)addr, (u32)lineno, filename);
                    }
                    dwarf_dealloc(dbg, filename, DW_DLA_STRING);
                }
            } else {
                dwarf_drop_error(dbg, &buf_err);
            }
        } else {
            dwarf_drop_error(dbg, &line_err);
        }
        if (ctx != 0) {
            dwarf_srclines_dealloc_b(ctx);
        }
        dwarf_dealloc(dbg, cu_die, DW_DLA_DIE);
    }

    dwarf_object_finish(dbg);
    if (line_row_count != 0) {
        printf("symtab: %llu DWARF line rows loaded\n",
               (unsigned long long)line_row_count);
    } else {
        printf("symtab: no DWARF line rows found\n");
    }
}

bool sym_dwarf_lookup(uintptr_t addr, const char **file_out, u32 *line_out) {
    if (line_rows == 0 || line_row_count == 0) {
        return false;
    }
    const struct dwarf_line_row *best = 0;
    u64 best_addr = 0;
    for (u64 i = 0; i < line_row_count; i++) {
        u64 a = line_rows[i].addr;
        if (a == 0 || a > (u64)addr) {
            continue;
        }
        if (best == 0 || a >= best_addr) {
            best = &line_rows[i];
            best_addr = a;
        }
    }
    if (best == 0) {
        return false;
    }
    *file_out = best->file;
    *line_out = best->line;
    return true;
}

/* ------------------------------------------------------------------------- */
/* ELF symbol table                                                          */
/* ------------------------------------------------------------------------- */

void symtab_init(void *module_response) {
    struct limine_module_response *modules = module_response;
    if (modules == 0) {
        return;
    }

    const void *image = 0;
    u64 image_size = 0;
    for (uint64_t i = 0; i < modules->module_count; i++) {
        struct limine_file *f = modules->modules[i];
        if (f == 0 || f->path == 0 || f->address == 0) {
            continue;
        }
        if (strstr(f->path, "kernel.elf") != 0) {
            image = f->address;
            image_size = f->size;
            break;
        }
    }
    if (image == 0) {
        printf("symtab: no kernel.elf module, backtraces will be raw addresses\n");
        return;
    }

    FILE *fp = fmemopen((void *)image, (size_t)image_size, "rb");
    if (fp == 0) {
        return;
    }
    Fhdr hdr;
    memset(&hdr, 0, sizeof(hdr));
    if (readelf(fp, &hdr) != 0) {
        printf("symtab: libelf could not parse kernel.elf\n");
        fclose(fp);
        return;
    }
    is64 = hdr.class == ELFCLASS64;

    symtab_data = readelfsection(fp, ".symtab", &symtab_size, &hdr);
    strtab_data = readelfsection(fp, ".strtab", &strtab_size, &hdr);

    /* Feed libdwarf's object interface with the .debug_* sections of the
     * same image (index 0 is the conventional empty section). */
    static const char *const debug_sections[] = {
        ".debug_info",
        ".debug_abbrev",
        ".debug_str",
        ".debug_line",
        ".debug_line_str",
        ".debug_rnglists",
        ".debug_loclists",
        ".debug_aranges",
    };
    memset(&dwarf_obj, 0, sizeof(dwarf_obj));
    dwarf_obj.filesize = image_size;
    dwarf_obj.sections[0].name = "";
    dwarf_obj.sections[0].data = 0;
    dwarf_obj.sections[0].size = 0;
    dwarf_obj.count = 1;
    for (unsigned i = 0; i < sizeof(debug_sections) / sizeof(debug_sections[0]); i++) {
        if (dwarf_obj.count >= sizeof(dwarf_obj.sections) / sizeof(dwarf_obj.sections[0])) {
            break;
        }
        u64 size = 0;
        u8 *data = readelfsection(fp, (char *)debug_sections[i], &size, &hdr);
        if (data == 0 || size == 0) {
            continue;
        }
        dwarf_obj.sections[dwarf_obj.count].name = debug_sections[i];
        dwarf_obj.sections[dwarf_obj.count].data = data;
        dwarf_obj.sections[dwarf_obj.count].size = size;
        dwarf_obj.count++;
    }
    fclose(fp);

    if (symtab_data == 0 || strtab_data == 0) {
        printf("symtab: kernel.elf has no symbol table\n");
        symtab_data = 0;
        strtab_data = 0;
        return;
    }
    printf("symtab: %llu symbols from kernel.elf (%s)\n",
           (unsigned long long)(is64 ? symtab_size / 24 : symtab_size / 16),
           is64 ? "ELF64" : "ELF32");
    dwarf_load_lines();
}

bool sym_lookup(uintptr_t addr, const char **name_out, u64 *off_out) {
    if (!symtab_ready()) {
        return false;
    }
    u64 best_value = 0;
    u32 best_name = 0;
    u64 best_size = 0;
    bool found = false;

    if (is64) {
        u64 count = symtab_size / sizeof(struct elf64_sym);
        for (u64 i = 0; i < count; i++) {
            const struct elf64_sym *s =
                (const struct elf64_sym *)(symtab_data + i * sizeof(*s));
            if ((s->info & 0xf) != 2 /* STT_FUNC */ || s->value == 0) {
                continue;
            }
            if ((u64)addr < s->value) {
                continue;
            }
            if (s->size != 0 && (u64)addr >= s->value + s->size) {
                continue;
            }
            if (!found || s->value > best_value) {
                found = true;
                best_value = s->value;
                best_size = s->size;
                best_name = s->name;
            }
        }
    } else {
        u64 count = symtab_size / sizeof(struct elf32_sym);
        for (u64 i = 0; i < count; i++) {
            const struct elf32_sym *s =
                (const struct elf32_sym *)(symtab_data + i * sizeof(*s));
            if ((s->info & 0xf) != 2 || s->value == 0) {
                continue;
            }
            if ((u64)addr < (u64)s->value) {
                continue;
            }
            if (s->size != 0 && (u64)addr >= (u64)s->value + s->size) {
                continue;
            }
            if (!found || (u64)s->value > best_value) {
                found = true;
                best_value = s->value;
                best_size = s->size;
                best_name = s->name;
            }
        }
    }
    (void)best_size;
    if (!found || best_name >= strtab_size) {
        return false;
    }
    *name_out = (const char *)(strtab_data + best_name);
    *off_out = (u64)addr - best_value;
    return true;
}
