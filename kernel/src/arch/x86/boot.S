/* GoOS kernel entry point (x86_64 and IA-32). */

#ifdef __x86_64__
.code64
#else
.code32

/*
 * Multiboot2 header (IA-32 profile).
 *
 * The Limine protocol loader only accepts 64-bit ELF kernels, so the
 * 32-bit image is booted through Limine's multiboot2 support instead.
 * Request a framebuffer of any size, plus the information tags the boot
 * information parser in main.c consumes.
 */
.section .mb2header
.align 8
.global go_mb2_header
go_mb2_header:
    .long 0xe85250d6        /* magic */
    .long 0                 /* i386 protected mode */
    .long 88                /* total header length */
    .long 0x17adaed2        /* checksum: -(magic + arch + length) */
    /* Framebuffer request tag: any width/height/depth. */
    .long 5                 /* type: framebuffer */
    .long 20                /* size */
    .long 0                 /* width (any) */
    .long 0                 /* height (any) */
    .long 0                 /* depth (any) */
    .long 0                 /* padding to 8-byte tag alignment */
    /* Information request tag. */
    .long 1                 /* type: information request */
    .long 36                /* size */
    .long 1                 /* cmdline */
    .long 2                 /* bootloader name */
    .long 3                 /* modules */
    .long 6                 /* memory map */
    .long 8                 /* framebuffer */
    .long 14                /* ACPI old RSDP */
    .long 15                /* ACPI new RSDP */
    .long 0                 /* padding */
    /* End tag. */
    .long 0                 /* type: end */
    .long 8                 /* size */

.section .text
#endif

/* A early boot stack, replaced by per-CPU stacks during smp bring-up. */
.section .bss
.align 16
.global go_boot_stack_bottom
go_boot_stack_bottom:
    .space 65536
go_boot_stack_top:

.section .text
.global _start
_start:
#ifdef __x86_64__
    movq $go_boot_stack_top, %rsp
    xorq %rbp, %rbp
    cld
    call kmain
#else
    movl $go_boot_stack_top, %esp
    xorl %ebp, %ebp
    cld
    /* Multiboot2: EAX = 0x36d76289, EBX = info structure pointer. */
    pushl %ebx
    pushl %eax
    call kmain
    addl $8, %esp
#endif
.Lhalt:
    hlt
    jmp .Lhalt

/* Panic halt. */
.global go_halt_forever
go_halt_forever:
    cli
.Lhalt2:
    hlt
    jmp .Lhalt2

/* AP trampoline target: entered in 32-bit protected mode with a GDT. */
#ifdef __x86_64__
.global go_ap_trampoline
go_ap_trampoline:
    /* Switch to the CPU's own stack, then enter C. */
    movq $go_boot_stack_top, %rsp
    xorq %rbp, %rbp
    call go_ap_enter
.Lap_halt:
    hlt
    jmp .Lap_halt
#else
.global go_ap_trampoline
go_ap_trampoline:
    movl $go_boot_stack_top, %esp
    xorl %ebp, %ebp
    call go_ap_enter
.Lap_halt:
    hlt
    jmp .Lap_halt
#endif
