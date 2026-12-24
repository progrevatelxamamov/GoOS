/* Context switch: save callee-saved registers and switch stacks. */

#ifdef __x86_64__
.code64

/* void context_switch(uintptr_t *old_sp, uintptr_t new_sp) */
.global context_switch
context_switch:
    testq %rdi, %rdi
    jz 1f
    movq %rsp, (%rdi)
1:
    movq %rsi, %rsp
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
