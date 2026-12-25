/* x86 interrupt / IDT handling. */
#ifndef GOOS_ARCH_X86_INTERRUPT_H
#define GOOS_ARCH_X86_INTERRUPT_H

#include <base.h>

#ifdef __cplusplus
extern "C" {
#endif

#define IDT_VECTORS 256
#define IRQ_BASE    32
#define IRQ_COUNT   (IDT_VECTORS - IRQ_BASE)
#define SYSCALL_INT_VECTOR 0x80

/* Layout matches the pushes in idt_stub.S (lowest address first). */
struct interrupt_frame {
#if defined(__x86_64__)
    u64 r15, r14, r13, r12, r11, r10, r9, r8;
    u64 rbp, rdi, rsi, rdx, rcx, rbx, rax;
    u64 vector;
    u64 error_code;
    u64 rip, cs, rflags, rsp, ss;
#else
    u32 ebp, edi, esi, edx, ecx, ebx, eax;
    u32 vector;
    u32 error_code;
    u32 eip, cs, eflags, esp, ss;
#endif
};

typedef void (*irq_handler_t)(u32 irq, struct interrupt_frame *frame, void *arg);

void idt_init(void);
void idt_load(void);
void idt_set_vector(u8 vector, void (*handler)(void), u8 dpl, u8 ist);
void interrupt_dispatch(struct interrupt_frame *frame);

int  irq_install(u32 irq, irq_handler_t handler, void *arg);
/* Allocate an IDT vector for MSI/MSI-X delivery (0x40..0x7f).
 * Returns the vector, or -1 when exhausted. */
int  irq_alloc_vector(void);
void irq_uninstall(u32 irq);
void irq_ack(u32 irq);
void irq_mask(u32 irq);
void irq_unmask(u32 irq);

const char *exception_name(u64 vector);

void syscall_int(void);

#ifdef __cplusplus
}
#endif

#endif /* GOOS_ARCH_X86_INTERRUPT_H */
