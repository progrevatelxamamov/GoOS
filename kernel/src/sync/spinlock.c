#include <sync/spinlock.h>
#include <compiler.h>

void spinlock_init(spinlock_t *lock) {
    lock->locked = 0;
    lock->depth = 0;
}

u32 spinlock_lock(spinlock_t *lock) {
    uintptr_t flags;
#if defined(__x86_64__)
    __asm__ __volatile__("pushfq; popq %0; cli" : "=r"(flags) :: "memory");
#elif defined(__i386__)
    __asm__ __volatile__("pushfl; popl %0; cli" : "=r"(flags) :: "memory");
#else
    flags = 0;
#endif
    while (__atomic_test_and_set(&lock->locked, __ATOMIC_ACQUIRE)) {
        go_cpu_relax();
    }
    lock->depth = (flags & 0x200) ? 1 : 0;
    return (u32)flags;
}

void spinlock_unlock(spinlock_t *lock, u32 flags) {
    __atomic_clear(&lock->locked, __ATOMIC_RELEASE);
    if (lock->depth) {
#if defined(__x86_64__) || defined(__i386__)
        __asm__ __volatile__("sti" ::: "memory");
#else
        (void)flags;
#endif
    }
}

bool spinlock_try_lock(spinlock_t *lock) {
    if (lock->locked) {
        return false;
    }
    return !__atomic_test_and_set(&lock->locked, __ATOMIC_ACQUIRE);
}
