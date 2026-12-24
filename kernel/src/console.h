/* Kernel console (flanterm framebuffer terminal). */
#ifndef GOOS_CONSOLE_H
#define GOOS_CONSOLE_H

#include <base.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

void console_init(void *fb_response);
void console_write(const char *buf, size_t len);
void console_putchar(char c);
void console_clear(void);
void console_set_fg(u32 colour);
bool console_ready(void);

/* Flanterm context, for drivers that want raw terminal access. */
struct flanterm_context *console_context(void);

#ifdef __cplusplus
}
#endif

#endif /* GOOS_CONSOLE_H */
