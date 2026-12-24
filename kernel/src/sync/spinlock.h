/* Spinlocks. */
#ifndef GOOS_SYNC_SPINLOCK_H
#define GOOS_SYNC_SPINLOCK_H

#include <base.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct spinlock {
    volatile u32 locked;
    volatile u32 depth;
} spinlock_t;

void spinlock_init(spinlock_t *lock);
u32  spinlock_lock(spinlock_t *lock);      /* disables IRQs, returns flags */
void spinlock_unlock(spinlock_t *lock, u32 flags);
bool spinlock_try_lock(spinlock_t *lock);

#define SPINLOCK_INIT { 0, 0 }

#ifdef __cplusplus
}
#endif

#endif /* GOOS_SYNC_SPINLOCK_H */
