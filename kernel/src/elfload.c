/*
 * ELF32/ELF64 PT_LOAD loader (see elfload.h).
 *
 * Layout rules that keep this safe on both architectures:
 *  - the whole image range is checked against populated top-level
 *    slots first (elf_user_range_free); on ia32 the user PD shares
 *    populated kernel entries, and descending into one of those
 *    would corrupt the kernel identity map;
 *  - pages already mapped by an earlier segment of the same image
 *    are reused (adjacent R-X/RW segments), but BSS is zeroed only
 *    in [vaddr+filesz, vaddr+memsz) so a shared page never loses the
 *    previous segment's bytes;
 *  - string/word writes go through physical pages because the user
 *    table is not loaded while we build the image.
 */

#include <elfload.h>
#include <mm/pmm.h>
#include <string.h>
#include <stdio.h>

#define ELF_PT_LOAD 1u
#define ELF_PF_X    1u
#define ELF_PF_W    2u
#define ELF_PF_R    4u

static u16 rd16(const u8 *p) {
    u16 v;
    memcpy(&v, p, sizeof(v));
    return v;
}

static u32 rd32(const u8 *p) {
    u32 v;
    memcpy(&v, p, sizeof(v));
    return v;
}

static u64 rd64(const u8 *p) {
    u64 v;
    memcpy(&v, p, sizeof(v));
    return v;
}

static uintptr_t align_down(uintptr_t v) {
    return v & ~(uintptr_t)(PAGE_SIZE_4K - 1u);
}

static uintptr_t align_up(uintptr_t v) {
    return (v + PAGE_SIZE_4K - 1u) & ~(uintptr_t)(PAGE_SIZE_4K - 1u);
}

bool elf_user_range_free(page_table_t pt, uintptr_t base, uintptr_t end) {
    if (end <= base) {
        return true;
    }
    u64 *root = (u64 *)(uintptr_t)vmm_phys_to_virt((phys_addr_t)pt);
#if defined(__x86_64__)
    const uintptr_t step = (uintptr_t)1 << 39;
    for (uintptr_t va = base; va < end; va += step) {
        if ((root[(va >> 39) & 0x1ffu] & 1u) != 0) {
            return false;
        }
    }
#else
    const uintptr_t step = (uintptr_t)1 << 22;
    for (uintptr_t va = base; va < end; va += step) {
        if ((root[(va >> 22) & 0x1ffu] & 1u) != 0) {
            return false;
        }
    }
#endif
    return true;
}

bool elf_write_user(page_table_t pt, uintptr_t va, const void *src,
                    size_t len) {
    const u8 *s = (const u8 *)src;
    while (len != 0) {
        uintptr_t phys = vmm_get_phys(pt, va);
        if (phys == 0) {
            return false;
        }
        size_t off = (size_t)(va & (PAGE_SIZE_4K - 1u));
        size_t chunk = PAGE_SIZE_4K - off;
        if (chunk > len) {
            chunk = len;
        }
        memcpy((void *)(uintptr_t)(vmm_phys_to_virt((phys_addr_t)phys) + off),
               s, chunk);
        va += chunk;
        s += chunk;
        len -= chunk;
    }
    return true;
}

static bool elf_zero_user(page_table_t pt, uintptr_t va, size_t len) {
    static const u8 zeros[64] = {0};
    while (len != 0) {
        size_t chunk = len < sizeof(zeros) ? len : sizeof(zeros);
        if (!elf_write_user(pt, va, zeros, chunk)) {
            return false;
        }
        va += chunk;
        len -= chunk;
    }
    return true;
}

struct seg {
    u64 vaddr;
    u64 offset;
    u64 filesz;
    u64 memsz;
    u32 flags;
};

static bool seg_at(const u8 *d, bool is64, u32 phentsize,
                   struct seg *out) {
    if (is64) {
        if (phentsize < 56) {
            return false;
        }
        out->flags = rd32(d + 4);
        out->offset = rd64(d + 8);
        out->vaddr = rd64(d + 16);
        out->filesz = rd64(d + 32);
        out->memsz = rd64(d + 40);
    } else {
        if (phentsize < 32) {
            return false;
        }
        out->offset = rd32(d + 4);
        out->vaddr = rd32(d + 8);
        out->filesz = rd32(d + 16);
        out->memsz = rd32(d + 20);
        out->flags = rd32(d + 24);
    }
    return true;
}

int elf_load_user(page_table_t pt, const void *data, size_t size,
                  struct elf_image_info *info) {
    memset(info, 0, sizeof(*info));
    const u8 *d = (const u8 *)data;
    if (size < 52 || d[0] != 0x7f || d[1] != 'E' || d[2] != 'L' ||
        d[3] != 'F') {
        printf("elfload: bad magic or truncated header\n");
        return -1;
    }
    bool is64;
    if (d[4] == 2) {
        is64 = true;
    } else if (d[4] == 1) {
        is64 = false;
    } else {
        printf("elfload: unknown ELF class %u\n", d[4]);
        return -1;
    }
    u64 entry = is64 ? rd64(d + 0x18) : rd32(d + 0x18);
    u64 phoff = is64 ? rd64(d + 0x20) : rd32(d + 0x1c);
    u32 phentsize = is64 ? rd16(d + 0x36) : rd16(d + 0x2a);
    u32 phnum = is64 ? rd16(d + 0x38) : rd16(d + 0x2c);
    if (entry == 0 || phnum == 0 || phoff > size ||
        phentsize == 0 || (u64)phnum * phentsize > size - phoff) {
        printf("elfload: bogus program header table\n");
        return -1;
    }

    /* Pass 1: bounds + overall range clash check. */
    uintptr_t base = ~(uintptr_t)0;
    uintptr_t top = 0;
    for (u32 i = 0; i < phnum; i++) {
        struct seg sg;
        if (!seg_at(d + phoff + (u64)i * phentsize, is64, phentsize, &sg)) {
            return -1;
        }
        if (rd32(d + phoff + (u64)i * phentsize) != ELF_PT_LOAD) {
            continue;
        }
        if (sg.memsz == 0 || sg.filesz > sg.memsz ||
            sg.offset > size || sg.filesz > size - sg.offset) {
            printf("elfload: segment %u out of bounds\n", i);
            return -1;
        }
        uintptr_t lo = align_down((uintptr_t)sg.vaddr);
        uintptr_t hi = align_up((uintptr_t)(sg.vaddr + sg.memsz));
        if (lo < base) {
            base = lo;
        }
        if (hi > top) {
            top = hi;
        }
    }
    if (top == 0) {
        printf("elfload: no PT_LOAD segments\n");
        return -1;
    }
    if (!elf_user_range_free(pt, base, top)) {
        printf("elfload: image range 0x%lx..0x%lx collides with kernel "
               "page-table slots\n",
               (unsigned long)base, (unsigned long)top);
        return -1;
    }

    /* Pass 2: map, zero BSS, copy file bytes. */
    for (u32 i = 0; i < phnum; i++) {
        const u8 *phd = d + phoff + (u64)i * phentsize;
        if (rd32(phd) != ELF_PT_LOAD) {
            continue;
        }
        struct seg sg;
        if (!seg_at(phd, is64, phentsize, &sg)) {
            return -1;
        }
        uintptr_t lo = align_down((uintptr_t)sg.vaddr);
        uintptr_t hi = align_up((uintptr_t)(sg.vaddr + sg.memsz));
        u64 flags = VMM_USER;
        if ((sg.flags & ELF_PF_W) != 0) {
            flags |= VMM_WRITE;
        }
        if ((sg.flags & ELF_PF_X) != 0) {
            flags |= VMM_EXEC;
        }
        for (uintptr_t va = lo; va < hi; va += PAGE_SIZE_4K) {
            if (vmm_is_mapped(pt, va)) {
                continue; /* shared page of an earlier segment */
            }
            if (vmm_alloc_map(pt, va, 1, flags) == 0) {
                printf("elfload: cannot map page at 0x%lx\n",
                       (unsigned long)va);
                return -1;
            }
        }
        if (sg.memsz > sg.filesz &&
            !elf_zero_user(pt, (uintptr_t)(sg.vaddr + sg.filesz),
                           (size_t)(sg.memsz - sg.filesz))) {
            return -1;
        }
        if (sg.filesz != 0 &&
            !elf_write_user(pt, (uintptr_t)sg.vaddr, d + sg.offset,
                            (size_t)sg.filesz)) {
            return -1;
        }
    }

    info->entry = (uintptr_t)entry;
    info->image_base = base;
    info->image_top = top;
    printf("elfload: loaded %s image base=0x%lx top=0x%lx entry=0x%lx\n",
           is64 ? "ELF64" : "ELF32", (unsigned long)base,
           (unsigned long)top, (unsigned long)entry);
    return 0;
}
