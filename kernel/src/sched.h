/* GoOS scheduler: preemptive round-robin over one global run queue,
 * per-CPU current/idle threads, quantum from the timer tick. */
#ifndef GOOS_SCHED_H
#define GOOS_SCHED_H

#include <base.h>

#ifdef __cplusplus
extern "C" {
#endif

#define THREAD_MAX 256
#define THREAD_NAME_LEN 32

struct semaphore;

enum thread_state {
    THREAD_UNUSED = 0,
    THREAD_READY,
    THREAD_RUNNING,
    THREAD_BLOCKED,
    THREAD_SLEEPING,
    THREAD_DEAD,
};

struct thread {
    u32 id;
    enum thread_state state;
    char name[THREAD_NAME_LEN];
    void (*entry)(void *arg);
    void *arg;
    uintptr_t stack_top;
    uintptr_t stack_size;
    uintptr_t saved_sp;
    u64 wake_ns;
    u64 ticks;
    u32 slice;   /* ticks used in the current quantum */
    u32 cpu;     /* last CPU this thread ran on */
    bool kernel;
    bool idle;   /* pinned per-CPU idle/boot thread, never queued */
    uintptr_t user_pt; /* phys root of the user page table, 0 = kernel */
    struct thread *next;
    struct thread *wait_next; /* semaphore wait-queue link */
    struct semaphore *wait_sem; /* sem blocked on by sem_down_timeout */
    u32 wait_result;            /* 0 none, 1 token granted, 2 timed out */
#if defined(__x86_64__)
    /* FXSAVE image (512 B, 16 B aligned): swapped around every
     * context switch so threads may use x87/SSE state safely. */
    u8 fxsave[512] __attribute__((aligned(16)));
#endif
};

void sched_init(void);
struct thread *thread_create(const char *name, void (*entry)(void *arg), void *arg,
                             size_t stack_size, bool kernel);
void thread_exit(void);
void thread_yield(void);
void thread_sleep(u64 ms);
void thread_block(struct thread *t);
void thread_wake(struct thread *t);
struct thread *thread_current(void);
struct thread *thread_by_id(u32 id);

/* Counting semaphore integrated with the scheduler: sem_down links
 * the caller and marks it BLOCKED under sched_lock atomically, so a
 * concurrent sem_up can never lose the wakeup.  The token is handed
 * directly to the woken waiter (count stays 0).  sem_down from the
 * boot/idle thread (or before sched_init) degrades to a spin on
 * sem_try_down — callers must not rely on it sleeping. */
struct semaphore {
    u32 count;
    struct thread *wait_head;
    struct thread *wait_tail;
};
void sem_init(struct semaphore *s, u32 count);
void sem_down(struct semaphore *s);
/* sem_down with a deadline: returns false on timeout (no token
 * consumed).  Wakes immediately when sem_up grants the token;
 * otherwise the timer tick expires the wait at the deadline.
 * Pre-scheduler/idle callers spin on sem_try_down until the
 * deadline (bounded). */
bool sem_down_timeout(struct semaphore *s, u32 ms);
bool sem_try_down(struct semaphore *s);
void sem_up(struct semaphore *s);

void sched_tick(u64 now_ns);
void sched_idle_loop(void);
bool sched_ready(void);
/* Called on an AP (from go_ap_enter) once its stack is live: parks
 * until sched_init() ran, registers the CPU idle thread, starts the
 * LAPIC timer, and runs the idle loop.  Never returns. */
void sched_ap_enter(u32 cpu);
u32  thread_count(void);

/* Architecture context switch: save the current stack pointer into
 * *old_sp and continue on new_sp.  old_fx/new_fx (x86_64 only, NULL
 * on ia32) are FXSAVE areas swapped around the stack switch. */
void context_switch(uintptr_t *old_sp, uintptr_t new_sp, void *old_fx,
                    void *new_fx);

#ifdef __cplusplus
}
#endif

#endif /* GOOS_SCHED_H */
