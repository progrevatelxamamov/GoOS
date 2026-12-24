#include <sched.h>
#include <mm/heap.h>
#include <string.h>
#include <stdio.h>
#include <compiler.h>
#include <arch.h>
#include <arch/x86/timer.h>
#include <arch/x86/smp.h>

static struct thread threads[THREAD_MAX];
static struct thread *current;
static struct thread *run_queue;
static u32 thread_count_val;
static u64 tick_ns;
static bool need_reschedule;

void sched_init(void) {
    memset(threads, 0, sizeof(threads));
    current = 0;
    run_queue = 0;
    thread_count_val = 0;
    tick_ns = 0;
    need_reschedule = false;
    printf("sched: ready\n");
}

static u32 next_thread_id(void) {
    static u32 id = 1;
    return id++;
}

static struct thread *alloc_thread(void) {
    for (u32 i = 0; i < THREAD_MAX; i++) {
        if (threads[i].state == THREAD_UNUSED) {
            return &threads[i];
        }
    }
    return 0;
}

static void push_runnable(struct thread *t) {
    t->next = 0;
    if (run_queue == 0) {
        run_queue = t;
        return;
    }
    struct thread *p = run_queue;
    while (p->next != 0) {
        p = p->next;
    }
    p->next = t;
}

static struct thread *pop_runnable(void) {
    struct thread *t = run_queue;
    if (t != 0) {
        run_queue = t->next;
        t->next = 0;
    }
    return t;
}

static void thread_trampoline(void) {
    struct thread *t = thread_current();
    if (t == 0) {
        return;
    }
    t->entry(t->arg);
    thread_exit();
}

struct thread *thread_create(const char *name, void (*entry)(void *arg), void *arg,
                             size_t stack_size, bool kernel) {
    struct thread *t = alloc_thread();
    if (t == 0) {
        return 0;
    }
    memset(t, 0, sizeof(*t));
    t->id = next_thread_id();
    t->state = THREAD_READY;
    t->entry = entry;
    t->arg = arg;
    t->kernel = kernel;
    t->stack_size = stack_size ? stack_size : KSTACK_SIZE;
    t->stack_top = (uintptr_t)kmalloc(t->stack_size);
    if (t->stack_top == 0) {
        t->state = THREAD_UNUSED;
        return 0;
    }
    snprintf(t->name, sizeof(t->name), "%s", name ? name : "thread");
    t->cpu = cpu_id();
    t->wake_ns = 0;

    /* Build an initial stack for the thread, matching context.S. */
    uintptr_t sp = t->stack_top + t->stack_size;
#if defined(__x86_64__)
    /* context_switch pops r15,r14,r13,r12,rbx,rbp then ret. */
    sp -= sizeof(uintptr_t); *(uintptr_t *)sp = (uintptr_t)thread_trampoline;
    for (int i = 0; i < 6; i++) {
        sp -= sizeof(uintptr_t); *(uintptr_t *)sp = 0;
    }
#else
    /* context_switch pops edi,esi,ebx,ebp then ret. */
    sp -= sizeof(uintptr_t); *(uintptr_t *)sp = (uintptr_t)thread_trampoline;
    for (int i = 0; i < 4; i++) {
        sp -= sizeof(uintptr_t); *(uintptr_t *)sp = 0;
    }
#endif
    t->saved_sp = sp;

    push_runnable(t);
    thread_count_val++;
    return t;
}

struct thread *thread_current(void) {
    if (current == 0) {
        return 0;
    }
    return current;
}

struct thread *thread_by_id(u32 id) {
    for (u32 i = 0; i < THREAD_MAX; i++) {
        if (threads[i].state != THREAD_UNUSED && threads[i].id == id) {
            return &threads[i];
        }
    }
    return 0;
}

void thread_yield(void) {
    if (current == 0) {
        return;
    }
    current->state = THREAD_READY;
    push_runnable(current);
    struct thread *next = pop_runnable();
    if (next == 0) {
        next = current;
    }
    if (next == current) {
        current->state = THREAD_RUNNING;
        return;
    }
    struct thread *prev = current;
    current = next;
    next->state = THREAD_RUNNING;
    context_switch(&prev->saved_sp, next->saved_sp);
}

void thread_exit(void) {
    struct thread *t = thread_current();
    if (t == 0) {
        return;
    }
    t->state = THREAD_DEAD;
    thread_count_val--;
    struct thread *next = pop_runnable();
    if (next == 0) {
        extern void sched_idle_loop(void);
        current = 0;
        sched_idle_loop();
        return;
    }
    current = next;
    next->state = THREAD_RUNNING;
    context_switch(0, next->saved_sp);
    __builtin_unreachable();
}

void thread_sleep(u64 ms) {
    struct thread *t = thread_current();
    if (t == 0) {
        timer_sleep_ms(ms);
        return;
    }
    t->state = THREAD_SLEEPING;
    t->wake_ns = timer_monotonic_ns() + ms * 1000000ULL;
    thread_yield();
}

void thread_block(struct thread *t) {
    if (t == 0) {
        return;
    }
    t->state = THREAD_BLOCKED;
    if (t == current) {
        thread_yield();
    }
}

void thread_wake(struct thread *t) {
    if (t == 0) {
        return;
    }
    if (t->state == THREAD_BLOCKED || t->state == THREAD_SLEEPING) {
        t->state = THREAD_READY;
        push_runnable(t);
    }
}

void sched_tick(u64 now_ns) {
    tick_ns = now_ns;
    if (current != 0) {
        current->ticks++;
    }
    /* Wake sleeping threads. */
    for (u32 i = 0; i < THREAD_MAX; i++) {
        if (threads[i].state == THREAD_SLEEPING && threads[i].wake_ns <= now_ns) {
            threads[i].state = THREAD_READY;
            push_runnable(&threads[i]);
            need_reschedule = true;
        }
    }
    if (need_reschedule) {
        need_reschedule = false;
        thread_yield();
    }
}

void sched_idle_loop(void) {
    for (;;) {
        if (run_queue != 0) {
            struct thread *t = pop_runnable();
            current = t;
            t->state = THREAD_RUNNING;
            context_switch(&(uintptr_t){0}, t->saved_sp);
        }
        go_cpu_wait_interrupt();
    }
}

u32 thread_count(void) {
    return thread_count_val;
}
