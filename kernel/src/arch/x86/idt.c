#include <arch/x86/interrupt.h>
#include <arch/x86/gdt.h>
#include <arch/x86/cpu.h>
#include <arch/x86/ioapic.h>
#include <panic.h>
#include <stdio.h>
#include <string.h>

extern const void (*const isr_table[IDT_VECTORS])(void);

#if defined(__x86_64__)
struct idt_entry {
    u16 offset_low;
    u16 selector;
    u8 ist;
    u8 type_attr;
    u16 offset_mid;
    u32 offset_high;
    u32 reserved;
} GOPACKED;
#define IDT_PRESENT 0x80
#define IDT_GATE32  0x8
#else
struct idt_entry {
    u16 offset_low;
    u16 selector;
    u8 reserved;
    u8 type_attr;
    u16 offset_high;
} GOPACKED;
#define IDT_PRESENT 0x80
#define IDT_GATE32  0x8
#endif

struct idt_ptr {
    u16 limit;
    uintptr_t base;
} GOPACKED;

static struct idt_entry idt[IDT_VECTORS] GOALIGN(16);
static struct idt_ptr idtr;

static void idt_set(u8 vector, void (*handler)(void), u8 dpl, u8 ist) {
    uintptr_t addr = (uintptr_t)handler;
    u8 type = (u8)(IDT_PRESENT | IDT_GATE32 | (dpl << 5) | 0x6);
    memset(&idt[vector], 0, sizeof(idt[vector]));
#if defined(__x86_64__)
    idt[vector].offset_low = (u16)(addr & 0xffff);
    idt[vector].selector = (u16)GDT_KCODE_SEL;
    idt[vector].ist = ist & 0x7;
    idt[vector].type_attr = type;
    idt[vector].offset_mid = (u16)((addr >> 16) & 0xffff);
    idt[vector].offset_high = (u32)((addr >> 32) & 0xffffffff);
#else
    idt[vector].offset_low = (u16)(addr & 0xffff);
    idt[vector].selector = (u16)GDT_KCODE_SEL;
    idt[vector].type_attr = type;
    idt[vector].offset_high = (u16)((addr >> 16) & 0xffff);
#endif
}

void idt_set_vector(u8 vector, void (*handler)(void), u8 dpl, u8 ist) {
    idt_set(vector, handler, dpl, ist);
}

void idt_init(void) {
    for (int i = 0; i < IDT_VECTORS; i++) {
        idt_set((u8)i, (void (*)(void))isr_table[i], 0, 0);
    }
    /* The 0x80 vector is used by 32-bit programs for int 0x80 syscalls. */
    idt_set(SYSCALL_INT_VECTOR, (void (*)(void))isr_table[SYSCALL_INT_VECTOR], 3, 0);
    idtr.limit = (u16)(sizeof(idt) - 1);
    idtr.base = (uintptr_t)idt;
}

void idt_load(void) {
    __asm__ __volatile__("lidt %0" : : "m"(idtr));
}

const char *exception_name(u64 vector) {
    static const char *names[] = {
        "Divide Error", "Debug", "NMI", "Breakpoint", "Overflow",
        "Bound Range Exceeded", "Invalid Opcode", "Device Not Available",
        "Double Fault", "Coprocessor Segment Overrun", "Invalid TSS",
        "Segment Not Present", "Stack-Segment Fault", "General Protection Fault",
        "Page Fault", "Reserved", "x87 FPU Error", "Alignment Check",
        "Machine Check", "SIMD Floating-Point Exception", "Virtualization Exception",
        "Control Protection Exception", "Reserved", "Reserved", "Reserved",
        "Reserved", "Reserved", "Reserved", "Hypervisor Injection Exception",
        "VMM Communication Exception", "Security Exception", "Reserved"
    };
    if (vector < sizeof(names) / sizeof(names[0])) {
        return names[vector];
    }
    return "Unknown";
}

void interrupt_dispatch(struct interrupt_frame *frame) {
    u64 vector = frame->vector;

    if (vector < 32) {
        printf("\n*** EXCEPTION: %s (#%llu) ***\n", exception_name(vector),
               (unsigned long long)vector);
        printf("  error code: 0x%llx\n", (unsigned long long)frame->error_code);
#if defined(__x86_64__)
        printf("  rip=%p cs=0x%llx rflags=0x%llx rsp=%p\n", (void *)frame->rip,
               (unsigned long long)frame->cs, (unsigned long long)frame->rflags,
               (void *)frame->rsp);
        printf("  rax=%llx rbx=%llx rcx=%llx rdx=%llx\n",
               (unsigned long long)frame->rax, (unsigned long long)frame->rbx,
               (unsigned long long)frame->rcx, (unsigned long long)frame->rdx);
        if (vector == 14) {
            printf("  cr2=%p\n", (void *)read_cr2());
        }
#else
        printf("  eip=%p cs=0x%x eflags=0x%x\n", (void *)frame->eip, frame->cs,
               frame->eflags);
        printf("  eax=%x ebx=%x ecx=%x edx=%x\n", frame->eax, frame->ebx,
               frame->ecx, frame->edx);
#endif
        kernel_panic("unhandled exception");
    }

    if (vector == SYSCALL_INT_VECTOR) {
        extern void syscall_entry_from_int(struct interrupt_frame * frame);
        syscall_entry_from_int(frame);
        return;
    }

    if (vector >= IRQ_BASE) {
        u32 irq = (u32)(vector - IRQ_BASE);
        irq_dispatch(irq, frame);
        irq_ack(irq);
        return;
    }

    /* Spurious or unhandled. */
}

void irq_mask(u32 irq) {
    ioapic_mask(irq);
}

void irq_unmask(u32 irq) {
    ioapic_unmask(irq);
}
