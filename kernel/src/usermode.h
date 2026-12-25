/* Ring-3 process bring-up: loads the embedded shell ELF into its
 * own page table and drops a kernel thread into ring 3. */
#ifndef GOOS_USERMODE_H
#define GOOS_USERMODE_H

#ifdef __cplusplus
extern "C" {
#endif

/* Spawn the embedded /bin/sh-style shell (user/shell.c, linked into
 * the kernel as a binary blob).  Call after sched_init + vfs_init.
 * Failure is reported on the console; the kernel keeps running. */
void usermode_start_shell(void);

#ifdef __cplusplus
}
#endif

#endif /* GOOS_USERMODE_H */
