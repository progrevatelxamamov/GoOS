/*
 * lwIP sys_arch port for GoOS (NO_SYS=0).
 *
 *   - sys_thread_new  -> scheduler threads (trampoline wrapper)
 *   - sys_sem_*       -> scheduler semaphores (sched.c sem_down/up)
 *   - sys_mutex_*     -> binary semaphore + owner/depth (recursive)
 *   - sys_mbox_*      -> fixed ring guarded by a mutex, two semaphores
 *   - sys_now         -> monotonic timer in milliseconds
 *   - sys_arch_protect-> per-CPU nested spinlock sections (IRQs off)
 *
 * Timed waits (sem/mbox fetch) poll with 1 ms sleeps between try
 * attempts; indefinite waits block on the scheduler semaphore.
 * Sleeping with the boot/idle thread (or before sched_init) falls
 * back to the timer busy-wait so early boot code paths stay safe.
 */

#include <lwip/sys.h>
#include <lwip/err.h>
#include <arch/sys_arch.h>

#include <sched.h>
#include <mm/heap.h>
#include <sync/spinlock.h>
#include <compiler.h>
#include <arch.h>
#include <arch/x86/cpu.h>
#include <arch/x86/timer.h>
#include <arch/x86/smp.h> /* MAX_CPUS_GO */
#include <string.h>
#include <stdio.h>

u32_t sys_now_offset;

/* ------------------------------------------------------------------ */
/* Small utilities                                                     */
/* ------------------------------------------------------------------ */

static void goos_sleep_ms(u32_t ms) {
    struct thread *t = thread_current();
    if (t != 0 && !t->idle && sched_ready()) {
        thread_sleep(ms);
    } else {
        timer_sleep_ms(ms);
    }
}

u32_t sys_jiffies(void) {
    return (u32_t)(timer_monotonic_ns() / 1000000ULL);
}

u32_t sys_now(void) {
    return sys_jiffies();
}

void sys_init(void) {
    /* Scheduler semaphores need no global setup. */
}

/* ------------------------------------------------------------------ */
/* sys_arch_protect: nestable per-CPU critical sections                */
/* ------------------------------------------------------------------ */

static spinlock_t arch_lock = SPINLOCK_INIT;
static u32 arch_depth[MAX_CPUS_GO];
static u32 arch_saved_flags[MAX_CPUS_GO];

static u32 arch_cpu_index(void) {
    u32 cpu = cpu_id();
    return (cpu < MAX_CPUS_GO) ? cpu : 0;
}

sys_prot_t sys_arch_protect(void) {
    u32 cpu = arch_cpu_index();
    if (arch_depth[cpu] != 0) {
        arch_depth[cpu]++;
        return arch_saved_flags[cpu];
    }
    u32 flags = spinlock_lock(&arch_lock);
    arch_saved_flags[cpu] = flags;
    arch_depth[cpu] = 1;
    return flags;
}

void sys_arch_unprotect(sys_prot_t pval) {
    u32 cpu = arch_cpu_index();
    (void)pval;
    if (arch_depth[cpu] > 1) {
        arch_depth[cpu]--;
        return;
    }
    arch_depth[cpu] = 0;
    spinlock_unlock(&arch_lock, arch_saved_flags[cpu]);
}

/* ------------------------------------------------------------------ */
/* Semaphores                                                          */
/* ------------------------------------------------------------------ */

struct goos_sem {
    struct semaphore sem;
};

err_t sys_sem_new(sys_sem_t *sem, u8_t count) {
    struct goos_sem *s = (struct goos_sem *)kmalloc(sizeof(*s));
    if (s == 0) {
        return ERR_MEM;
    }
    sem_init(&s->sem, count);
    *sem = s;
    return ERR_OK;
}

void sys_sem_free(sys_sem_t *sem) {
    if (sem != 0 && *sem != 0) {
        kfree(*sem);
        *sem = 0;
    }
}

void sys_sem_signal(sys_sem_t *sem) {
    if (sem != 0 && *sem != 0) {
        sem_up(&(*sem)->sem);
    }
}

int sys_sem_valid(sys_sem_t *sem) {
    return (sem != 0 && *sem != 0) ? 1 : 0;
}

void sys_sem_set_invalid(sys_sem_t *sem) {
    if (sem != 0) {
        *sem = 0;
    }
}

u32_t sys_arch_sem_wait(sys_sem_t *sem, u32_t timeout) {
    u32_t start = sys_now();
    if (timeout == 0) {
        sem_down(&(*sem)->sem);
        return sys_now() - start;
    }
    for (;;) {
        if (sem_try_down(&(*sem)->sem)) {
            return sys_now() - start;
        }
        u32_t elapsed = sys_now() - start;
        if (elapsed >= timeout) {
            return SYS_ARCH_TIMEOUT;
        }
        goos_sleep_ms(1);
    }
}

/* ------------------------------------------------------------------ */
/* Mutexes: binary semaphore with owner tracking (recursive)           */
/* ------------------------------------------------------------------ */

struct goos_mutex {
    struct semaphore sem;
    struct thread *owner;
    u32 depth;
};

static void goos_mutex_init(struct goos_mutex *m) {
    sem_init(&m->sem, 1);
    m->owner = 0;
    m->depth = 0;
}

static void goos_mutex_lock_impl(struct goos_mutex *m) {
    struct thread *t = thread_current();
    if (m->owner != 0 && m->owner == t) {
        m->depth++;
        return;
    }
    sem_down(&m->sem);
    m->owner = t;
    m->depth = 1;
}

static void goos_mutex_unlock_impl(struct goos_mutex *m) {
    if (m->depth > 1) {
        m->depth--;
        return;
    }
    m->depth = 0;
    m->owner = 0;
    sem_up(&m->sem);
}

err_t sys_mutex_new(sys_mutex_t *mutex) {
    struct goos_mutex *m = (struct goos_mutex *)kmalloc(sizeof(*m));
    if (m == 0) {
        return ERR_MEM;
    }
    goos_mutex_init(m);
    *mutex = m;
    return ERR_OK;
}

void sys_mutex_free(sys_mutex_t *mutex) {
    if (mutex != 0 && *mutex != 0) {
        kfree(*mutex);
        *mutex = 0;
    }
}

void sys_mutex_lock(sys_mutex_t *mutex) {
    goos_mutex_lock_impl(*mutex);
}

void sys_mutex_unlock(sys_mutex_t *mutex) {
    goos_mutex_unlock_impl(*mutex);
}

int sys_mutex_valid(sys_mutex_t *mutex) {
    return (mutex != 0 && *mutex != 0) ? 1 : 0;
}

void sys_mutex_set_invalid(sys_mutex_t *mutex) {
    if (mutex != 0) {
        *mutex = 0;
    }
}

/* ------------------------------------------------------------------ */
/* Mailboxes: bounded ring, blocking post when full, timed fetch     */
/* ------------------------------------------------------------------ */

struct goos_mbox {
    struct goos_mutex lock;
    struct semaphore not_empty;
    struct semaphore not_full;
    void **msgs;
    int cap;
    u32 head;
    u32 tail;
    u32 count;
};

err_t sys_mbox_new(sys_mbox_t *mbox, int size) {
    struct goos_mbox *b = (struct goos_mbox *)kmalloc(sizeof(*b));
    if (b == 0) {
        return ERR_MEM;
    }
    memset(b, 0, sizeof(*b));
    b->cap = (size > 2) ? size : 16;
    b->msgs = (void **)kmalloc((size_t)b->cap * sizeof(void *));
    if (b->msgs == 0) {
        kfree(b);
        return ERR_MEM;
    }
    goos_mutex_init(&b->lock);
    sem_init(&b->not_empty, 0);
    sem_init(&b->not_full, 0);
    *mbox = b;
    return ERR_OK;
}

void sys_mbox_free(sys_mbox_t *mbox) {
    if (mbox != 0 && *mbox != 0) {
        kfree((*mbox)->msgs);
        kfree(*mbox);
        *mbox = 0;
    }
}

int sys_mbox_valid(sys_mbox_t *mbox) {
    return (mbox != 0 && *mbox != 0) ? 1 : 0;
}

void sys_mbox_set_invalid(sys_mbox_t *mbox) {
    if (mbox != 0) {
        *mbox = 0;
    }
}

/* Enqueue without blocking; caller thread context, returns ERR_OK. */
static err_t mbox_try_post_locked(struct goos_mbox *b, void *msg) {
    if (b->count >= (u32)b->cap) {
        return ERR_MEM;
    }
    b->msgs[b->tail] = msg;
    b->tail = (b->tail + 1) % (u32)b->cap;
    b->count++;
    return ERR_OK;
}

void sys_mbox_post(sys_mbox_t *mbox, void *msg) {
    struct goos_mbox *b = *mbox;
    for (;;) {
        goos_mutex_lock_impl(&b->lock);
        if (mbox_try_post_locked(b, msg) == ERR_OK) {
            goos_mutex_unlock_impl(&b->lock);
            sem_up(&b->not_empty);
            return;
        }
        goos_mutex_unlock_impl(&b->lock);
        sem_down(&b->not_full);
    }
}

err_t sys_mbox_trypost(sys_mbox_t *mbox, void *msg) {
    struct goos_mbox *b = *mbox;
    goos_mutex_lock_impl(&b->lock);
    err_t err = mbox_try_post_locked(b, msg);
    goos_mutex_unlock_impl(&b->lock);
    if (err == ERR_OK) {
        sem_up(&b->not_empty);
    }
    return err;
}

err_t sys_mbox_trypost_fromisr(sys_mbox_t *mbox, void *msg) {
    return sys_mbox_trypost(mbox, msg);
}

/* Pop one message if present.  Caller must not hold b->lock. */
static int mbox_try_fetch(struct goos_mbox *b, void **msg) {
    goos_mutex_lock_impl(&b->lock);
    if (b->count == 0) {
        goos_mutex_unlock_impl(&b->lock);
        return 0;
    }
    *msg = b->msgs[b->head];
    b->head = (b->head + 1) % (u32)b->cap;
    b->count--;
    goos_mutex_unlock_impl(&b->lock);
    sem_up(&b->not_full);
    return 1;
}

u32_t sys_arch_mbox_fetch(sys_mbox_t *mbox, void **msg, u32_t timeout) {
    struct goos_mbox *b = *mbox;
    u32_t start = sys_now();
    for (;;) {
        if (mbox_try_fetch(b, msg)) {
            return sys_now() - start;
        }
        if (timeout == 0) {
            sem_down(&b->not_empty);
            continue;
        }
        u32_t elapsed = sys_now() - start;
        if (elapsed >= timeout) {
            return SYS_ARCH_TIMEOUT;
        }
        goos_sleep_ms(1);
    }
}

u32_t sys_arch_mbox_tryfetch(sys_mbox_t *mbox, void **msg) {
    return mbox_try_fetch(*mbox, msg) ? 0 : SYS_ARCH_TIMEOUT;
}

/* ------------------------------------------------------------------ */
/* Threads                                                             */
/* ------------------------------------------------------------------ */

struct goos_thread_wrap {
    lwip_thread_fn fn;
    void *arg;
};

static void goos_thread_trampoline(void *arg) {
    struct goos_thread_wrap *w = (struct goos_thread_wrap *)arg;
    w->fn(w->arg);
    thread_exit();
    for (;;) {
        go_cpu_relax();
    }
}

sys_thread_t sys_thread_new(const char *name, lwip_thread_fn thread, void *arg,
                            int stacksize, int prio) {
    (void)prio;
    struct goos_thread_wrap *w =
        (struct goos_thread_wrap *)kmalloc(sizeof(*w));
    if (w == 0) {
        return 0;
    }
    w->fn = thread;
    w->arg = arg;
    size_t st = (stacksize > 0) ? (size_t)stacksize : (size_t)KSTACK_SIZE;
    if (st < (size_t)KSTACK_SIZE) {
        st = KSTACK_SIZE;
    }
    struct thread *t = thread_create(name != 0 ? name : "lwip",
                                     goos_thread_trampoline, w, st, true);
    if (t == 0) {
        kfree(w);
        return 0;
    }
    return (sys_thread_t)t;
}
