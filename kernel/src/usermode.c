/*
 * Ring-3 bring-up for the embedded shell.
 *
 * Flow: vmm_create() -> elf_load_user() the blob linked in by the
 * build (bin-$(ARCH)/user_shell.elf via ld -b binary) -> map a stack
 * above the image and lay out argc/argv/envp/auxv -> spawn a kernel
 * thread whose entry adopts the user page table (CR3 switch by the
 * scheduler from then on) and irets into ring 3.
 *
 * The thread's syscall path runs with the user CR3 loaded (kernel
 * half is mapped in every space), and the scheduler keeps CR3 and
 * TSS.rsp0 aligned with the running thread (sched_apply_context).
 * Known v1 limits: the x86_64 SYSCALL entry executes kernel C code
 * on the user stack (no per-thread kernel-stack swap in the entry
 * stub yet), and bash-style job control / loading programs from
 * disk are future work.
 */

#include <usermode.h>
#include <elfload.h>
#include <sched.h>
#include <string.h>
#include <stdio.h>
#include <mm/pmm.h>
#include <mm/vmm.h>
#include <arch.h>
#include <arch/x86/gdt.h>

/* Blob produced by `ld -b binary` over bin-$(ARCH)/user_shell.elf. */
extern const unsigned char _binary_user_shell_elf_start[];
extern const unsigned char _binary_user_shell_elf_end[];

#define USER_STACK_PAGES 16u /* 64 KiB */
#define USER_STACK_GAP   0x10000u

struct shell_ctx {
    page_table_t pt;
    uintptr_t entry;
    uintptr_t user_rsp;
};

static uintptr_t align_up_page(uintptr_t v) {
    return (v + PAGE_SIZE_4K - 1u) & ~(uintptr_t)(PAGE_SIZE_4K - 1u);
}

/* Build the initial stack: strings at the top, then
 * [argc][argv0][NULL][env0][NULL][AT_PAGESZ][4096][AT_NULL][0]
 * with rsp 16-byte aligned (the _start convention). */
static uintptr_t build_user_stack(page_table_t pt, uintptr_t stack_top,
                                  const char *arg0, const char *env0) {
    uintptr_t sp = stack_top;
    size_t elen = strlen(env0) + 1;
    sp -= elen;
    if (!elf_write_user(pt, sp, env0, elen)) {
        return 0;
    }
    uintptr_t envp = sp;
    size_t alen = strlen(arg0) + 1;
    sp -= alen;
    if (!elf_write_user(pt, sp, arg0, alen)) {
        return 0;
    }
    uintptr_t argvp = sp;

    uintptr_t words[9];
    words[0] = 1;        /* argc */
    words[1] = argvp;    /* argv[0] */
    words[2] = 0;        /* argv NULL */
    words[3] = envp;     /* envp[0] */
    words[4] = 0;        /* envp NULL */
    words[5] = 16;       /* AT_PAGESZ */
    words[6] = PAGE_SIZE_4K;
    words[7] = 0;        /* AT_NULL */
    words[8] = 0;
    sp -= sizeof(words);
    sp &= ~(uintptr_t)0xfu;
    if (!elf_write_user(pt, sp, words, sizeof(words))) {
        return 0;
    }
    return sp;
}

#if defined(__x86_64__)
static void jump_to_user(uintptr_t entry, uintptr_t user_rsp)
    __attribute__((noreturn));
static void jump_to_user(uintptr_t entry, uintptr_t user_rsp) {
    u32 ucode = (u32)(GDT_UCODE64_SEL | 3u);
    u32 udata = (u32)(GDT_UDATA_SEL | 3u);
    __asm__ volatile(
        "movw %w[udata], %%ds\n\t"
        "movw %w[udata], %%es\n\t"
        "pushq %[udata]\n\t"
        "pushq %[rsp]\n\t"
        "pushfq\n\t"
        "pushq %[ucode]\n\t"
        "pushq %[rip]\n\t"
        "iretq\n\t"
        :
        : [udata] "r"((u64)udata), [ucode] "r"((u64)ucode),
          [rsp] "r"(user_rsp), [rip] "r"(entry)
        : "memory");
    __builtin_unreachable();
}
#else
static void jump_to_user(uintptr_t entry, uintptr_t user_rsp)
    __attribute__((noreturn));
static void jump_to_user(uintptr_t entry, uintptr_t user_rsp) {
    u32 ucode = (u32)(GDT_UCODE32_SEL | 3u);
    u32 udata = (u32)(GDT_UDATA_SEL | 3u);
    __asm__ volatile(
        "movw %w[udata], %%ds\n\t"
        "movw %w[udata], %%es\n\t"
        "pushl %[udata]\n\t"
        "pushl %[esp]\n\t"
        "pushfl\n\t"
        "pushl %[ucode]\n\t"
        "pushl %[eip]\n\t"
        "iretl\n\t"
        :
        : [udata] "r"(udata), [ucode] "r"(ucode), [esp] "r"(user_rsp),
          [eip] "r"(entry)
        : "memory");
    __builtin_unreachable();
}
#endif

static void shell_thread(void *arg) {
    struct shell_ctx *ctx = (struct shell_ctx *)arg;
    struct thread *t = thread_current();
    if (t != 0) {
        /* The scheduler keeps CR3 aligned with user_pt from now on;
         * switch once here so the very first ring-3 entry uses the
         * user table instead of the kernel one. */
        t->user_pt = (uintptr_t)ctx->pt;
    }
    vmm_switch(ctx->pt);
    printf("usermode: entering ring 3 at 0x%lx (rsp 0x%lx)\n",
           (unsigned long)ctx->entry, (unsigned long)ctx->user_rsp);
    jump_to_user(ctx->entry, ctx->user_rsp);
}

static struct shell_ctx shell_ctx_single; /* one-shot, never reused */

void usermode_start_shell(void) {
    const unsigned char *img = _binary_user_shell_elf_start;
    size_t len = (size_t)(_binary_user_shell_elf_end -
                          _binary_user_shell_elf_start);
    if (len == 0) {
        printf("usermode: embedded shell missing\n");
        return;
    }
    page_table_t pt = vmm_create();
    if (pt == 0) {
        printf("usermode: cannot allocate page table\n");
        return;
    }
    struct elf_image_info info;
    if (elf_load_user(pt, img, len, &info) != 0) {
        printf("usermode: shell load failed\n");
        vmm_destroy(pt);
        return;
    }

    uintptr_t stack_top = align_up_page(info.image_top + USER_STACK_GAP) +
                          (uintptr_t)USER_STACK_PAGES * PAGE_SIZE_4K;
    uintptr_t stack_base = stack_top -
                           (uintptr_t)USER_STACK_PAGES * PAGE_SIZE_4K;
    if (!elf_user_range_free(pt, stack_base, stack_top) ||
        vmm_alloc_map(pt, stack_base, USER_STACK_PAGES,
                      VMM_USER | VMM_WRITE) == 0) {
        printf("usermode: cannot map user stack at 0x%lx\n",
               (unsigned long)stack_base);
        vmm_destroy(pt);
        return;
    }
    uintptr_t rsp = build_user_stack(pt, stack_top, "shell", "GOOS=1");
    if (rsp == 0) {
        printf("usermode: stack layout failed\n");
        vmm_destroy(pt);
        return;
    }

    shell_ctx_single.pt = pt;
    shell_ctx_single.entry = info.entry;
    shell_ctx_single.user_rsp = rsp;
    struct thread *t = thread_create("ushell", shell_thread,
                                     &shell_ctx_single, KSTACK_SIZE, true);
    if (t == 0) {
        printf("usermode: cannot create shell thread\n");
        vmm_destroy(pt);
        return;
    }
    printf("usermode: shell spawned (entry 0x%lx, rsp 0x%lx)\n",
           (unsigned long)info.entry, (unsigned long)rsp);
}
