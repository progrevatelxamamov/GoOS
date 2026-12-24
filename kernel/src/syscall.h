/* Linux ABI syscall layer. */
#ifndef GOOS_SYSCALL_H
#define GOOS_SYSCALL_H

#include <base.h>

#ifdef __cplusplus
extern "C" {
#endif

void syscall_init(void);
void syscall_entry_from_int(void *frame);
s64  syscall_dispatch(u32 nr, u64 a1, u64 a2, u64 a3, u64 a4, u64 a5, u64 a6);

/* x86_64 'syscall' instruction entry (LSTAR). */
void syscall_entry_x64(void);

#ifdef __cplusplus
}
#endif

#endif /* GOOS_SYSCALL_H */
