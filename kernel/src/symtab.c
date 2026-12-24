/*
 * Kernel symbol table for panic backtraces.
 *
 * The ISO/HDD boot images carry a copy of the kernel ELF as the boot
 * module "kernel.elf".  At boot we locate that module, and use libelf
 * (vendor/libelf + vendor/libbele) to pull its .symtab/.strtab sections
 * into memory.  sym_lookup() then resolves an address to the nearest
 * STT_FUNC symbol below it.
 *
 * libdwarf is vendored too, but wiring a full DWARF reader into the
 * panic path is a separate step; the ELF symbol table already gives
 * function-level traces, which is most of the value.
 */

#include <symtab.h>
#include <mm/heap.h>
#include <string.h>
#include <stdio.h>
#include <limine.h>

/* libelf's public header follows the same conventions as our libc. */
#include "elf.h"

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
