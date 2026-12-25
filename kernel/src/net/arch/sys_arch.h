/*
 * lwIP arch/sys_arch.h for GoOS: opaque handle types.  sys_sem_t /
 * sys_mutex_t / sys_mbox_t are pointers to heap structs defined in
 * sys_arch.c; sys_thread_t is the scheduler's thread handle.
 */
#ifndef LWIP_ARCH_SYS_ARCH_H
#define LWIP_ARCH_SYS_ARCH_H

#include <base.h>
#include <sched.h>

typedef u32 sys_prot_t;

struct goos_sem;
typedef struct goos_sem *sys_sem_t;

struct goos_mutex;
typedef struct goos_mutex *sys_mutex_t;

struct goos_mbox;
typedef struct goos_mbox *sys_mbox_t;

typedef struct thread *sys_thread_t;

#endif /* LWIP_ARCH_SYS_ARCH_H */
