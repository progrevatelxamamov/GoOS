/* GoOS compiler / architecture barriers and helpers. */
#ifndef GOOS_COMPILER_H
#define GOOS_COMPILER_H

#include <base.h>

#define go_barrier()        __atomic_thread_fence(__ATOMIC_SEQ_CST)
#define go_compiler_barrier() __asm__ __volatile__("" ::: "memory")

#define go_atomic_load(p)   __atomic_load_n((p), __ATOMIC_SEQ_CST)
#define go_atomic_store(p, v) __atomic_store_n((p), (v), __ATOMIC_SEQ_CST)

/* Spin-wait hint. */
GOINLINE void go_cpu_relax(void) {
#if defined(__x86_64__) || defined(__i386__)
    __asm__ __volatile__("pause" ::: "memory");
#else
    go_compiler_barrier();
#endif
}

/* Halt the CPU until the next interrupt. */
GOINLINE void go_cpu_wait_interrupt(void) {
#if defined(__x86_64__) || defined(__i386__)
    __asm__ __volatile__("hlt" ::: "memory");
#elif defined(__aarch64__)
    __asm__ __volatile__("wfi" ::: "memory");
#else
    go_compiler_barrier();
#endif
}

/* Panic marker that is easy to spot in disassembly. */
GONORETURN void go_halt_forever(void);

#define GO_STRINGIFY_(x) #x
#define GO_STRINGIFY(x)  GO_STRINGIFY_(x)

#endif /* GOOS_COMPILER_H */
