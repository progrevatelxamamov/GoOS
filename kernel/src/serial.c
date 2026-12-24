/* COM1 serial console (for early boot and panic messages). */
#include <serial.h>
#include <compiler.h>
#include <arch/x86/cpu.h>

#define COM1 0x3f8

void serial_init(void) {
    outb(COM1 + 1, 0x00); /* disable interrupts */
    outb(COM1 + 3, 0x80); /* enable DLAB */
    outb(COM1 + 0, 0x03); /* divisor low: 38400 baud */
    outb(COM1 + 1, 0x00); /* divisor high */
    outb(COM1 + 3, 0x03); /* 8N1 */
    outb(COM1 + 2, 0xc7); /* enable FIFO, clear, 14-byte threshold */
    outb(COM1 + 4, 0x0b); /* enable IRQs, RTS/DSR set */
}

static void serial_putc(char c) {
    while ((inb(COM1 + 5) & 0x20) == 0) {
        go_cpu_relax();
    }
    outb(COM1, c);
}

void serial_write(const char *s) {
    for (; *s; s++) {
        if (*s == '\n') {
            serial_putc('\r');
        }
        serial_putc(*s);
    }
}

void serial_write_n(const char *s, unsigned int n) {
    for (unsigned int i = 0; i < n; i++) {
        serial_putc(s[i]);
    }
}

bool serial_ready(void) {
    return (inb(COM1 + 5) & 0x20) != 0;
}
