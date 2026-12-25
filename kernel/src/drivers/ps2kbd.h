/* PS/2 (i8042) keyboard driver: IRQ1 input for the console stdin. */
#ifndef GOOS_DRIVERS_PS2KBD_H
#define GOOS_DRIVERS_PS2KBD_H

#include <base.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

void ps2kbd_init(void);
bool ps2kbd_present(void);

/* Copy any queued characters into buf (non-blocking).
 * Returns the number of bytes copied, 0 when no input is pending. */
int ps2kbd_read(void *buf, size_t count);

/* Inject one already-translated character into the stdin queue
 * (used by the USB HID keyboard driver). */
void ps2kbd_push_char(char c);

#ifdef __cplusplus
}
#endif

#endif /* GOOS_DRIVERS_PS2KBD_H */
