/* Context switch: save callee-saved registers and switch stacks. */

#ifdef __x86_64__
.code64

/* void context_switch(uintptr_t *old_sp, uintptr_t new_sp,
 *                     void *old_fx, void *new_fx) */
.global context_switch
context_switch:
    testq %rdi, %rdi
    jz 1f
    movq %rsp, (%rdi)
    testq %rdx, %rdx
    jz 1f
    fxsaveq (%rdx)          /* save outgoing x87/SSE state */
1:
    movq %rsi, %rsp
    testq %rcx, %rcx
    jz 2f
    fxrstorq (%rcx)         /* restore incoming x87/SSE state */
2:
    popq %r15
    popq %r14
    popq %r13
    popq %r12
    popq %rbx
    popq %rbp
    ret

#else
.code32

/* void context_switch(uintptr_t *old_sp, uintptr_t new_sp) */
.global context_switch
context_switch:
    movl 4(%esp), %eax      /* old_sp */
    movl 8(%esp), %ecx      /* new_sp */
    testl %eax, %eax
    jz 1f
    movl %esp, (%eax)
1:
    movl %ecx, %esp
    popl %edi
    popl %esi
    popl %ebx
    popl %ebp
    ret
#endif
