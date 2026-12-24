/* COM-port serial console. */
#ifndef GOOS_SERIAL_H
#define GOOS_SERIAL_H

#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

void serial_init(void);
void serial_write(const char *s);
void serial_write_n(const char *s, unsigned int n);
bool serial_ready(void);

#ifdef __cplusplus
}
#endif

#endif /* GOOS_SERIAL_H */
