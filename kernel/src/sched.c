/*
 * GoOS scheduler: one global run queue (implicit load balancing — any
 * idle CPU takes the head thread), per-CPU current/idle threads, and
 * preemption by quantum from the timer tick.
 *
 * Synchronization: every queue/state transition happens under
 * sched_lock (IRQ-safe spinlock).  The actual context switch happens
 * after unlocking, with interrupts re-enabled so the incoming thread
 * never inherits a cleared IF from an interrupt gate.
 *
 * Sleep/block are real states: a sleeping or blocked thread is *not*
 * put back on the run queue (the previous cooperative implementation
 * routed both through thread_yield(), which set them READY again).
 * Sleeping threads are woken by sched_tick(); blocked threads by
 * thread_wake().  Dead threads are reaped (stack freed, slot reused)
 * by the next schedule pass on any CPU.
 *
 * Per-CPU timers: the BSP ticks from the PIT (IRQ0, timer.c); APs get
 * a periodic LAPIC timer (vector 0xe0) started in sched_ap_enter(),
 * which also calls sched_tick().  Scheduling from tick context sends
 * an explicit EOI before switching so the LAPIC can take the next
 * tick even while the preempted thread is off-CPU (the dispatcher
 * EOIs again on return; a second EOI is harmless).
 *
 * APs are released by smp_init() long before sched_init() runs, so
 * sched_ap_enter() parks until scheduler_ready is published, then
 * registers that CPU's idle thread on the stack ap_entry() picked.
 */

#include <sched.h>
#include <mm/heap.h>
#include <sync/spinlock.h>
#include <string.h>
#include <stdio.h>
#include <compiler.h>
#include <arch.h>
#include <arch/x86/timer.h>
#include <arch/x86/smp.h>
#include <arch/x86/apic.h>
#include <arch/x86/cpu.h>
#include <arch/x86/interrupt.h>
#include <arch/x86/gdt.h>
#include <mm/vmm.h>
#include <syscall.h>

#define SCHED_QUANTUM_TICKS 10u /* 100 ms at the 100 Hz tick */
#define AP_TIMER_VECTOR 0xe0u
#define AP_TIMER_IRQ (AP_TIMER_VECTOR - IRQ_BASE)

static struct thread threads[THREAD_MAX];
static struct thread boot_thread;
static struct thread idle_threads[MAX_CPUS_GO];
static struct thread *percpu_current[MAX_CPUS_GO];
static struct thread *run_queue;
static struct thread *dead_list;
static spinlock_t sched_lock = SPINLOCK_INIT;

#if defined(__x86_64__)
#   define THREAD_FX(t_) ((t_) ? (void *)(t_)->fxsave : (void *)0)
#else
#   define THREAD_FX(t_) ((void *)0)
#endif
static u32 thread_count_val;
static u64 tick_ns_val;
static volatile bool scheduler_ready;
static u32 next_id_val = 1;
static uintptr_t discard_sp; /* sink for a switch with no previous thread */

static void sched_schedule_ex(enum thread_state prev_state, u64 wake_ns);
static void idle_entry(void *arg);

static void sched_schedule(enum thread_state prev_state) {
    sched_schedule_ex(prev_state, 0);
}

/* ------------------------------------------------------------------------- */
/* Run queue helpers (sched_lock held by caller)                             */
/* ------------------------------------------------------------------------- */

static void queue_push(struct thread *t) {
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

static struct thread *queue_pop(void) {
    struct thread *t = run_queue;
    if (t != 0) {
        run_queue = t->next;
        t->next = 0;
    }
    return t;
}

static void queue_remove(struct thread *t) {
    struct thread **pp = &run_queue;
    while (*pp != 0) {
        if (*pp == t) {
            *pp = t->next;
            t->next = 0;
            return;
        }
        pp = &(*pp)->next;
    }
}

/* Free stacks of dead threads (bounded batch per call) and recycle
 * their slots.  Safe from any CPU: the dead thread was switched away
 * from before it landed on dead_list. */
static void sched_reap_dead(void) {
    uintptr_t stacks[32];
    uintptr_t pts[32];
    u32 n = 0;
    u32 flags = spinlock_lock(&sched_lock);
    while (dead_list != 0 && n < 32) {
        struct thread *t = dead_list;
        dead_list = t->next;
        t->next = 0;
        stacks[n] = t->stack_top;
        pts[n] = t->user_pt;
        n++;
        t->stack_top = 0;
        t->user_pt = 0;
        t->stack_size = 0;
        t->state = THREAD_UNUSED;
        t->idle = false;
        t->entry = 0;
        t->arg = 0;
    }
    spinlock_unlock(&sched_lock, flags);
    for (u32 i = 0; i < n; i++) {
        if (stacks[i] != 0) {
            kfree((void *)stacks[i]);
        }
        if (pts[i] != 0) {
            /* Frees the root page (leaf pages leak with the current
             * vmm_destroy — one-shot user processes, acceptable). */
            vmm_destroy((page_table_t)pts[i]);
        }
    }
}

static bool sched_has_runnable(void) {
    u32 flags = spinlock_lock(&sched_lock);
    bool any = run_queue != 0;
    spinlock_unlock(&sched_lock, flags);
    return any;
}

/* ------------------------------------------------------------------------- */
/* Core switch                                                               */
/* ------------------------------------------------------------------------- */

/* Advance the schedule on cpu: transition prev per prev_state and
 * pop the next runnable thread (or this CPU's idle thread).
 * Caller holds sched_lock.  Returns the chosen next thread; when it
 * equals prev (or is NULL) the caller must not switch. */
static struct thread *sched_pick_locked(u32 cpu, struct thread *prev,
                                        enum thread_state prev_state,
                                        u64 wake_ns) {
    if (prev != 0) {
        if (prev_state == THREAD_DEAD) {
            prev->state = THREAD_DEAD;
            prev->next = dead_list;
            dead_list = prev;
            if (thread_count_val != 0) {
                thread_count_val--;
            }
        } else if (prev->idle) {
            /* Boot/idle threads are pinned to their CPU and never queued. */
            prev->state = THREAD_RUNNING;
        } else {
            prev->state = prev_state;
            prev->wake_ns = (prev_state == THREAD_SLEEPING || wake_ns != 0) ? wake_ns : 0;
            if (prev_state == THREAD_READY) {
                queue_push(prev);
            }
        }
    }

    struct thread *next = queue_pop();
    if (next == 0) {
        struct thread *idle = &idle_threads[cpu];
        next = (idle->state != THREAD_UNUSED) ? idle : prev;
    }
    if (next == 0 || next == prev) {
        if (prev != 0 && !prev->idle && prev_state != THREAD_DEAD) {
            prev->state = THREAD_RUNNING;
            prev->slice = 0;
        }
        return prev;
    }

    next->state = THREAD_RUNNING;
    next->cpu = cpu;
    next->slice = 0;
    percpu_current[cpu] = next;
    return next;
}

/* Load the incoming thread's address space (CR3) and ring-0 stack
 * pointer (TSS.rsp0, consulted on ring 3->0 transitions through the
 * int gates).  Called right before context_switch at every switch
 * site; a no-op for plain kernel threads. */
static void sched_apply_context(u32 cpu, struct thread *to) {
    if (to == 0) {
        return;
    }
    page_table_t want = to->user_pt ? (page_table_t)to->user_pt
                                    : vmm_kernel_pt();
    if (want != vmm_current()) {
        vmm_switch(want);
    }
    if (to->stack_top != 0) {
        tss_set_rsp0(cpu, to->stack_top + to->stack_size);
    }
}

static void sched_schedule_ex(enum thread_state prev_state, u64 wake_ns) {
    sched_reap_dead();

    u32 cpu = cpu_id();
    if (cpu >= MAX_CPUS_GO) {
        cpu = 0;
    }
    u32 flags = spinlock_lock(&sched_lock);
    struct thread *prev = percpu_current[cpu];
    struct thread *next = sched_pick_locked(cpu, prev, prev_state, wake_ns);
    if (next == 0 || next == prev) {
        spinlock_unlock(&sched_lock, flags);
        return;
    }
    uintptr_t *prev_sp = (prev != 0) ? &prev->saved_sp : &discard_sp;
    uintptr_t next_sp = next->saved_sp;
    spinlock_unlock(&sched_lock, flags);

    sched_apply_context(cpu, next);
    sti(); /* never hand the next thread a cleared IF from an IRQ gate */
    context_switch(prev_sp, next_sp, THREAD_FX(prev), THREAD_FX(next));
    /* Resumed here when this thread is scheduled again.  A DEAD thread
     * never resumes (its stack is reaped separately). */
}

void sem_init(struct semaphore *s, u32 count) {
    s->count = count;
    s->wait_head = 0;
    s->wait_tail = 0;
}

bool sem_try_down(struct semaphore *s) {
    u32 flags = spinlock_lock(&sched_lock);
    bool ok = false;
    if (s->count != 0) {
        s->count--;
        ok = true;
    }
    spinlock_unlock(&sched_lock, flags);
    return ok;
}

void sem_down(struct semaphore *s) {
    struct thread *cur = thread_current();
    if (cur == 0 || cur->idle || !sched_ready()) {
        while (!sem_try_down(s)) {
            go_cpu_relax();
        }
        return;
    }
    sched_reap_dead();
    u32 cpu = cpu_id();
    if (cpu >= MAX_CPUS_GO) {
        cpu = 0;
    }
    u32 flags = spinlock_lock(&sched_lock);
    if (s->count != 0) {
        s->count--;
        spinlock_unlock(&sched_lock, flags);
        return;
    }
    struct thread *prev = percpu_current[cpu];
    if (prev == 0 || prev != cur) {
        /* percpu_current disagrees (should not happen): spin path. */
        spinlock_unlock(&sched_lock, flags);
        while (!sem_try_down(s)) {
            go_cpu_relax();
        }
        return;
    }
    /* Link + BLOCKED transition happen in this same sched_lock hold
     * (via sched_pick_locked below), so sem_up cannot slip between
     * them and lose the wakeup. */
    prev->wait_next = 0;
    prev->wait_sem = 0;
    if (s->wait_tail != 0) {
        s->wait_tail->wait_next = prev;
    } else {
        s->wait_head = prev;
    }
    s->wait_tail = prev;
    struct thread *next = sched_pick_locked(cpu, prev, THREAD_BLOCKED, 0);
    if (next == 0 || next == prev) {
        /* No idle thread to switch to (impossible after sched_init):
         * unlink ourselves and keep running. */
        if (s->wait_tail == prev) {
            s->wait_tail = 0;
            s->wait_head = 0;
        }
        prev->wait_next = 0;
        spinlock_unlock(&sched_lock, flags);
        while (!sem_try_down(s)) {
            go_cpu_relax();
        }
        return;
    }
    uintptr_t *prev_sp = &prev->saved_sp;
    uintptr_t next_sp = next->saved_sp;
    spinlock_unlock(&sched_lock, flags);
    sched_apply_context(cpu, next);
    sti();
    context_switch(prev_sp, next_sp, THREAD_FX(prev), THREAD_FX(next));
    /* Resumed with the token owned by this thread. */
}

/* Remove t from s's wait queue.  Caller holds sched_lock. */
static void sem_unlink_waiter(struct semaphore *s, struct thread *t) {
    struct thread *w = s->wait_head;
    struct thread *pw = 0;
    while (w != 0) {
        if (w == t) {
            if (pw != 0) {
                pw->wait_next = w->wait_next;
            } else {
                s->wait_head = w->wait_next;
            }
            if (s->wait_tail == t) {
                s->wait_tail = pw;
            }
            t->wait_next = 0;
            return;
        }
        pw = w;
        w = w->wait_next;
    }
}

bool sem_down_timeout(struct semaphore *s, u32 ms) {
    if (ms == 0) {
        return sem_try_down(s);
    }
    const u64 deadline = timer_monotonic_ns() + (u64)ms * 1000000ull;
    struct thread *cur = thread_current();
    if (cur == 0 || cur->idle || !sched_ready()) {
        while (!sem_try_down(s)) {
            if (timer_monotonic_ns() >= deadline) {
                return false;
            }
            go_cpu_relax();
        }
        return true;
    }
    sched_reap_dead();
    u32 cpu = cpu_id();
    if (cpu >= MAX_CPUS_GO) {
        cpu = 0;
    }
    u32 flags = spinlock_lock(&sched_lock);
    if (s->count != 0) {
        s->count--;
        spinlock_unlock(&sched_lock, flags);
        return true;
    }
    struct thread *prev = percpu_current[cpu];
    if (prev == 0 || prev != cur) {
        spinlock_unlock(&sched_lock, flags);
        while (!sem_try_down(s)) {
            if (timer_monotonic_ns() >= deadline) {
                return false;
            }
            go_cpu_relax();
        }
        return true;
    }
    /* Link + BLOCKED + deadline atomically under sched_lock, exactly
     * like sem_down; sem_up or sched_tick unlinks us from the queue. */
    prev->wait_next = 0;
    if (s->wait_tail != 0) {
        s->wait_tail->wait_next = prev;
    } else {
        s->wait_head = prev;
    }
    s->wait_tail = prev;
    prev->wait_sem = s;
    prev->wait_result = 0;
    struct thread *next = sched_pick_locked(cpu, prev, THREAD_BLOCKED, deadline);
    if (next == 0 || next == prev) {
        sem_unlink_waiter(s, prev);
        prev->wait_sem = 0;
        prev->wake_ns = 0;
        spinlock_unlock(&sched_lock, flags);
        while (!sem_try_down(s)) {
            if (timer_monotonic_ns() >= deadline) {
                return false;
            }
            go_cpu_relax();
        }
        return true;
    }
    uintptr_t *prev_sp = &prev->saved_sp;
    uintptr_t next_sp = next->saved_sp;
    spinlock_unlock(&sched_lock, flags);
    sched_apply_context(cpu, next);
    sti();
    context_switch(prev_sp, next_sp, THREAD_FX(prev), THREAD_FX(next));
    /* sem_up set wait_result=1 (token owned); sched_tick set it to 2
     * when the deadline expired and unlinked us. */
    return prev->wait_result == 1;
}

void sem_up(struct semaphore *s) {
    u32 flags = spinlock_lock(&sched_lock);
    struct thread *t = s->wait_head;
    if (t != 0) {
        s->wait_head = t->wait_next;
        if (s->wait_head == 0) {
            s->wait_tail = 0;
        }
        t->wait_next = 0;
        t->wait_sem = 0;
        t->wait_result = 1;
        t->wake_ns = 0;
        if (t->state == THREAD_BLOCKED) {
            t->state = THREAD_READY;
            queue_push(t);
        }
        /* else: token still transferred — sem_down marked it BLOCKED
         * atomically with linking, so this is only belt-and-braces. */
    } else if (s->count != 0xffffffffu) {
        s->count++;
    }
    spinlock_unlock(&sched_lock, flags);
}

static void idle_entry(void *arg) {
    (void)arg;
    for (;;) {
        if (sched_has_runnable()) {
            sched_schedule(THREAD_READY);
        }
        go_cpu_wait_interrupt();
    }
}

static void thread_trampoline(void) {
    struct thread *t = thread_current();
    if (t == 0) {
        for (;;) {
            go_cpu_wait_interrupt();
        }
    }
    t->entry(t->arg);
    thread_exit();
}

#if defined(__x86_64__)

/* Seed a thread's FXSAVE image with a snapshot of the creator's
 * current FPU/SSE environment.  Register *contents* are don't-care
 * for a newborn thread (ABI), but the control words/MXCSR must be
 * valid before the first fxrstor.  fxsave does not modify the live
 * FPU state, so the creator is unaffected. */
static void thread_fx_seed(struct thread *t) {
    __asm__ volatile("fxsaveq %0" : "=m"(t->fxsave[0]) : : "memory");
}
#else
static void thread_fx_seed(struct thread *t) {
    (void)t;
}
#endif

static void thread_build_initial_stack(struct thread *t) {
    thread_fx_seed(t);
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
}

/* ------------------------------------------------------------------------- */
/* Public API                                                                */
/* ------------------------------------------------------------------------- */

static void ap_timer_irq(u32 irq, struct interrupt_frame *frame, void *arg) {
    (void)irq;
    (void)frame;
    (void)arg;
    sched_tick(timer_monotonic_ns());
}

void sched_init(void) {
    memset(threads, 0, sizeof(threads));
    memset(idle_threads, 0, sizeof(idle_threads));
    memset(percpu_current, 0, sizeof(percpu_current));
    memset(&boot_thread, 0, sizeof(boot_thread));
    run_queue = 0;
    dead_list = 0;
    thread_count_val = 0;
    tick_ns_val = 0;
    next_id_val = 1;

    irq_install(AP_TIMER_IRQ, ap_timer_irq, 0);

    u32 cpu = cpu_id();
    if (cpu >= MAX_CPUS_GO) {
        cpu = 0;
    }

    boot_thread.id = 0;
    boot_thread.state = THREAD_RUNNING;
    boot_thread.name[0] = '\0';
    snprintf(boot_thread.name, sizeof(boot_thread.name), "boot");
    boot_thread.cpu = cpu;
    boot_thread.kernel = true;
    boot_thread.idle = true;
    percpu_current[cpu] = &boot_thread;
    thread_fx_seed(&boot_thread);

    /* The BSP also gets a real idle thread: once kmain parks in
     * sched_idle_loop() it switches here and never comes back. */
    struct thread *idle = &idle_threads[cpu];
    idle->state = THREAD_READY;
    idle->entry = idle_entry;
    idle->kernel = true;
    idle->idle = true;
    idle->cpu = cpu;
    snprintf(idle->name, sizeof(idle->name), "idle%u", cpu);
    idle->stack_size = KSTACK_SIZE;
    idle->stack_top = (uintptr_t)kmalloc(idle->stack_size);
    if (idle->stack_top != 0) {
        u32 flags = spinlock_lock(&sched_lock);
        idle->id = next_id_val++;
        spinlock_unlock(&sched_lock, flags);
        thread_build_initial_stack(idle);
    } else {
        idle->state = THREAD_UNUSED;
    }

    __atomic_store_n(&scheduler_ready, true, __ATOMIC_RELEASE);
    printf("sched: ready (%u CPUs, quantum %u ticks)\n", cpu_count(),
           SCHED_QUANTUM_TICKS);
}

bool sched_ready(void) {
    return __atomic_load_n(&scheduler_ready, __ATOMIC_ACQUIRE);
}

/* AP entry tail (called from go_ap_enter on the AP's own stack). */
void sched_ap_enter(u32 cpu) {
    while (!sched_ready()) {
        go_cpu_relax();
    }
    syscall_init(); /* per-CPU SYSCALL MSRs (x86_64; no-op on ia32) */
    if (cpu == 0 || cpu >= MAX_CPUS_GO) {
        cpu = cpu_id();
    }

    struct thread *idle = &idle_threads[cpu];
    struct cpu *pc = cpu_get(cpu);
    memset(idle, 0, sizeof(*idle));
    idle->state = THREAD_RUNNING;
    idle->entry = idle_entry;
    idle->kernel = true;
    idle->idle = true;
    idle->cpu = cpu;
    snprintf(idle->name, sizeof(idle->name), "idle%u", cpu);
    idle->stack_size = KSTACK_SIZE;
    idle->stack_top = pc ? (uintptr_t)pc->sched_stack : 0;
    {
        u32 flags = spinlock_lock(&sched_lock);
        idle->id = next_id_val++;
        spinlock_unlock(&sched_lock, flags);
    }
    percpu_current[cpu] = idle;
    thread_fx_seed(idle);

    /* Periodic LAPIC timer so this CPU preempts and wakes on its own. */
    u32 hz = 0;
    u64 tsc = timer_tsc_hz();
    if (tsc != 0) {
        u32 freq = apic_timer_calibrate(tsc);
        if (freq != 0) {
            hz = freq / 100;
            apic_timer_set_periodic(AP_TIMER_VECTOR, 0xb, hz ? hz : 1);
        }
    }
    printf("sched: cpu%u idle online (lapic timer %u Hz)\n", cpu, hz);

    idle_entry(0);
    for (;;) {
        go_cpu_wait_interrupt();
    }
}

struct thread *thread_create(const char *name, void (*entry)(void *arg), void *arg,
                             size_t stack_size, bool kernel) {
    if (!sched_ready() || entry == 0) {
        return 0;
    }
    u32 flags = spinlock_lock(&sched_lock);
    struct thread *t = 0;
    for (u32 i = 0; i < THREAD_MAX; i++) {
        if (threads[i].state == THREAD_UNUSED) {
            t = &threads[i];
            break;
        }
    }
    if (t == 0) {
        spinlock_unlock(&sched_lock, flags);
        return 0;
    }
    memset(t, 0, sizeof(*t));
    t->id = next_id_val++;
    t->state = THREAD_READY; /* reserve the slot before dropping the lock */
    spinlock_unlock(&sched_lock, flags);

    t->entry = entry;
    t->arg = arg;
    t->kernel = kernel;
    t->stack_size = stack_size ? stack_size : KSTACK_SIZE;
    t->stack_top = (uintptr_t)kmalloc(t->stack_size);
    if (t->stack_top == 0 || ((t->stack_top & 0xfu) != 0)) {
        /* dlmalloc returns 16-byte aligned blocks; treat anything else
         * as allocation failure rather than building a bad frame. */
        if (t->stack_top != 0) {
            kfree((void *)t->stack_top);
        }
        flags = spinlock_lock(&sched_lock);
        t->state = THREAD_UNUSED;
        spinlock_unlock(&sched_lock, flags);
        return 0;
    }
    snprintf(t->name, sizeof(t->name), "%s", name ? name : "thread");
    t->cpu = cpu_id();
    thread_build_initial_stack(t);

    flags = spinlock_lock(&sched_lock);
    queue_push(t);
    thread_count_val++;
    spinlock_unlock(&sched_lock, flags);
    return t;
}

struct thread *thread_current(void) {
    u32 cpu = cpu_id();
    if (cpu >= MAX_CPUS_GO) {
        return 0;
    }
    return percpu_current[cpu];
}

struct thread *thread_by_id(u32 id) {
    u32 flags = spinlock_lock(&sched_lock);
    struct thread *found = 0;
    if (boot_thread.id == id && boot_thread.state != THREAD_UNUSED) {
        found = &boot_thread;
    }
    for (u32 i = 0; i < THREAD_MAX && found == 0; i++) {
        if (threads[i].state != THREAD_UNUSED && threads[i].id == id) {
            found = &threads[i];
        }
    }
    for (u32 i = 0; i < MAX_CPUS_GO && found == 0; i++) {
        if (idle_threads[i].state != THREAD_UNUSED && idle_threads[i].id == id) {
            found = &idle_threads[i];
        }
    }
    spinlock_unlock(&sched_lock, flags);
    return found;
}

void thread_yield(void) {
    if (!sched_ready()) {
        return;
    }
    sched_schedule(THREAD_READY);
}

void thread_exit(void) {
    struct thread *t = thread_current();
    if (t == 0 || t->idle) {
        for (;;) {
            go_cpu_wait_interrupt();
        }
    }
    sched_schedule_ex(THREAD_DEAD, 0);
    __builtin_unreachable();
}

void thread_sleep(u64 ms) {
    struct thread *t = thread_current();
    if (t == 0 || t->idle || !sched_ready()) {
        timer_sleep_ms(ms);
        return;
    }
    u64 wake = timer_monotonic_ns() + ms * 1000000ULL;
    sched_schedule_ex(THREAD_SLEEPING, wake);
}

void thread_block(struct thread *t) {
    if (t == 0 || !sched_ready()) {
        return;
    }
    if (t == thread_current()) {
        if (!t->idle) {
            sched_schedule(THREAD_BLOCKED);
        }
        return;
    }
    u32 flags = spinlock_lock(&sched_lock);
    if (t->state == THREAD_READY) {
        queue_remove(t);
    }
    if (t->state != THREAD_DEAD && t->state != THREAD_UNUSED) {
        t->state = THREAD_BLOCKED;
    }
    spinlock_unlock(&sched_lock, flags);
}

void thread_wake(struct thread *t) {
    if (t == 0 || !sched_ready()) {
        return;
    }
    u32 flags = spinlock_lock(&sched_lock);
    if ((t->state == THREAD_BLOCKED || t->state == THREAD_SLEEPING) && !t->idle) {
        t->state = THREAD_READY;
        t->wake_ns = 0;
        queue_push(t);
    }
    spinlock_unlock(&sched_lock, flags);
}

void sched_tick(u64 now_ns) {
    tick_ns_val = now_ns;
    if (!sched_ready()) {
        return;
    }
    u32 cpu = cpu_id();
    if (cpu >= MAX_CPUS_GO) {
        cpu = 0;
    }

    bool preempt = false;
    u32 flags = spinlock_lock(&sched_lock);
    struct thread *cur = percpu_current[cpu];
    if (cur != 0 && !cur->idle) {
        cur->ticks++;
        cur->slice++;
        if (cur->slice >= SCHED_QUANTUM_TICKS) {
            preempt = true;
        }
    }
    for (u32 i = 0; i < THREAD_MAX; i++) {
        struct thread *t = &threads[i];
        if (t->state == THREAD_SLEEPING && t->wake_ns <= now_ns) {
            t->state = THREAD_READY;
            t->wake_ns = 0;
            queue_push(t);
        }
        if (t->state == THREAD_BLOCKED && t->wait_sem != 0 &&
            t->wake_ns != 0 && t->wake_ns <= now_ns) {
            sem_unlink_waiter(t->wait_sem, t);
            t->wait_sem = 0;
            t->wait_result = 2;
            t->wake_ns = 0;
            t->state = THREAD_READY;
            queue_push(t);
        }
    }
    spinlock_unlock(&sched_lock, flags);

    if (preempt && cur != 0 && !cur->idle) {
        apic_eoi(); /* let the next tick land while cur is off-CPU */
        sti();
        sched_schedule(THREAD_READY);
    }
    /* Woke sleeping threads while spinning an idle thread are picked
     * up by idle_entry() as soon as the tick interrupt wakes its hlt. */
}

void sched_idle_loop(void) {
    /* BSP parking spot: the first schedule switches the boot thread
     * into this CPU's idle thread (or straight into queued work) and
     * the boot thread never resumes from here. */
    for (;;) {
        sched_schedule(THREAD_READY);
        go_cpu_wait_interrupt();
    }
}

u32 thread_count(void) {
    u32 flags = spinlock_lock(&sched_lock);
    u32 n = thread_count_val;
    spinlock_unlock(&sched_lock, flags);
    return n;
}
