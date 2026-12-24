#include <arch/x86/cpu.h>
#include <string.h>
#include <stdio.h>

u8 cpu_phys_bits(void) {
    u32 eax, ebx, ecx, edx;
    cpu_detect(0);
    cpuid(0x80000008, 0, &eax, &ebx, &ecx, &edx);
    return (u8)(eax & 0xff);
}

void cpu_detect(cpu_info_t *out) {
    if (out == 0) {
        return;
    }
    memset(out, 0, sizeof(*out));

    u32 eax, ebx, ecx, edx;
    cpuid(0, 0, &eax, &ebx, &ecx, &edx);
    u32 max_leaf = eax;
    out->max_leaf = max_leaf;
    out->vendor[0] = ebx;
    out->vendor[1] = edx;
    out->vendor[2] = ecx;

    if (max_leaf >= 1) {
        cpuid(1, 0, &eax, &ebx, &ecx, &edx);
        out->stepping = eax & 0xf;
        out->model = (eax >> 4) & 0xf;
        out->family = (eax >> 8) & 0xf;
        if (out->family == 0xf) {
            out->family += (eax >> 20) & 0xff;
        }
        if (out->family == 0x6 || out->family == 0xf) {
            out->model += ((eax >> 16) & 0xf) << 4;
        }
        out->has_apic = (edx & (1u << 9)) != 0;
        out->has_msr = (edx & (1u << 5)) != 0;
        out->has_pat = (edx & (1u << 16)) != 0;
    }

    if (max_leaf >= 0x80000001) {
        cpuid(0x80000001, 0, &eax, &ebx, &ecx, &edx);
        out->has_x2apic = (ecx & (1u << 21)) != 0;
    }

    u32 brand[12];
    if (max_leaf >= 0x80000004) {
        for (u32 i = 0; i < 3; i++) {
            cpuid((u32)(0x80000002 + i), 0, &brand[i * 4 + 0], &brand[i * 4 + 1],
                  &brand[i * 4 + 2], &brand[i * 4 + 3]);
        }
        memcpy(out->brand, brand, 48);
        out->brand[48] = 0;
    } else {
        strcpy(out->brand, "unknown");
    }
}

const char *cpu_vendor_string(const cpu_info_t *info) {
    static char buf[16];
    if (info->vendor[0] == 0x756e6547 && info->vendor[2] == 0x49656e69
        && info->vendor[1] == 0x6c65746e) {
        return "GenuineIntel";
    }
    if (info->vendor[0] == 0x68747541 && info->vendor[2] == 0x69746e65
        && info->vendor[1] == 0x444d4163) {
        return "AuthenticAMD";
    }
    memcpy(buf, &info->vendor, 12);
    buf[12] = 0;
    return buf;
}

void tlb_flush_page(uintptr_t virt) {
    invlpg(virt);
}

GONORETURN void cpu_halt_forever(void) {
    for (;;) {
        cli();
        __asm__ __volatile__("hlt");
    }
    __builtin_unreachable();
}
