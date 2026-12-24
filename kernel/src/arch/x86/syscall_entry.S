/* x86-64 SYSCALL instruction entry point (installed in IA32_LSTAR). */

#ifdef __x86_64__
.code64

/*
 * Layout of the argument block passed to syscall_dispatch_frame():
 *   [0] padding, [1] a6, [2] a5, [3] a4, [4] a3, [5] a2, [6] a1, [7] nr
 */
.global syscall_entry_x64
syscall_entry_x64:
    movq %rcx, %r12          /* return RIP (sysret uses RCX) */
    movq %r11, %r13          /* saved RFLAGS (sysret uses R11) */
    pushq %rax               /* nr   */
    pushq %rdi               /* a1   */
    pushq %rsi               /* a2   */
    pushq %rdx               /* a3   */
    pushq %r10               /* a4   */
    pushq %r8                /* a5   */
    pushq %r9                /* a6   */
    pushq $0                 /* pad  */
    movq %rsp, %rdi
    call syscall_dispatch_frame
    movq %rax, %r14
    addq $64, %rsp
    movq %r14, %rax
    movq %r12, %rcx
    movq %r13, %r11
    sysretq

#else
.code32
/* IA-32 uses the int 0x80 path only. */
#endif
