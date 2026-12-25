/*
 * PS/2 keyboard driver (Intel 8042 controller, port 1, IRQ1).
 *
 * The controller is configured for scancode set 1 with translation on,
 * Shift/Caps/Ctrl/NumLock state is tracked in the IRQ handler, and
 * translated characters land in a small ring buffer that stdin reads
 * drain via ps2kbd_read().  Every controller handshake is bounded by
 * a timeout, so a machine without a PS/2 keyboard boots normally with
 * the driver simply reporting "not present".
 */

#include <drivers/ps2kbd.h>
#include <arch/x86/cpu.h>
#include <arch/x86/interrupt.h>
#include <compiler.h>
#include <string.h>
#include <stdio.h>

#define PS2_DATA   0x60
#define PS2_STATUS 0x64
#define PS2_CMD    0x64

#define PS2_ST_OUTPUT_FULL 0x01
#define PS2_ST_INPUT_FULL  0x02
#define PS2_ST_MOUSE_DATA  0x20

#define PS2_CC_KBD_INT   0x01
#define PS2_CC_MOUSE_INT 0x02
#define PS2_CC_KBD_CLK   0x10
#define PS2_CC_MOUSE_CLK 0x20
#define PS2_CC_TRANSLATE 0x40

#define PS2_TIMEOUT 100000u
#define PS2_RING_SIZE 256u /* power of two */

static char ring[PS2_RING_SIZE];
static volatile u32 ring_head; /* written by the IRQ handler only */
static volatile u32 ring_tail; /* written by the reader only */

static bool kbd_present;
static bool shift_held;
static bool ctrl_held;
static bool caps_on;
static bool numlock_on = true;
static bool extended_prefix;

bool ps2kbd_present(void) {
    return kbd_present;
}

static void ring_push(char c) {
    u32 head = ring_head;
    if (head - ring_tail >= PS2_RING_SIZE) {
        return; /* drop on overflow */
    }
    ring[head & (PS2_RING_SIZE - 1)] = c;
    go_compiler_barrier();
    ring_head = head + 1;
}

void ps2kbd_push_char(char c) {
    ring_push(c);
}

int ps2kbd_read(void *buf, size_t count) {
    if (buf == 0) {
        return 0;
    }
    char *out = (char *)buf;
    u32 n = 0;
    while (n < count) {
        u32 tail = ring_tail;
        if (tail >= ring_head) {
            break;
        }
        out[n++] = ring[tail & (PS2_RING_SIZE - 1)];
        go_compiler_barrier();
        ring_tail = tail + 1;
    }
    return (int)n;
}

static char keypad_char(u8 code, bool shifted) {
    if (shifted) {
        switch (code) {
        case 0x47: return 0;
        case 0x48: return 0;
        case 0x49: return 0;
        case 0x4a: return '-';
        case 0x4b: return 0;
        case 0x4c: return 0;
        case 0x4d: return '+';
        case 0x4e: return 0;
        case 0x4f: return 0;
        case 0x50: return 0;
        case 0x51: return 0;
        case 0x52: return 0;
        case 0x53: return '.';
        default: return 0;
        }
    }
    switch (code) {
    case 0x47: return '7';
    case 0x48: return '8';
    case 0x49: return '9';
    case 0x4a: return '-';
    case 0x4b: return '4';
    case 0x4c: return '5';
    case 0x4d: return '+';
    case 0x4e: return '6';
    case 0x4f: return '1';
    case 0x50: return '2';
    case 0x51: return '3';
    case 0x52: return '0';
    case 0x53: return '.';
    default: return 0;
    }
}

static char translate_code(u8 code, bool shifted, bool caps, bool ctrl) {
    static const char digits[] = "1234567890";
    static const char digits_shifted[] = "!@#$%^&*()";
    static const char row_q[] = "qwertyuiop";
    static const char row_a[] = "asdfghjkl";
    static const char row_z[] = "zxcvbnm";

    char c = 0;
    if (code >= 0x02 && code <= 0x0b) {
        c = shifted ? digits_shifted[code - 0x02] : digits[code - 0x02];
    } else if (code >= 0x10 && code <= 0x19) {
        c = row_q[code - 0x10];
        if (shifted ^ caps) {
            c = (char)(c - 'a' + 'A');
        }
    } else if (code >= 0x1e && code <= 0x26) {
        c = row_a[code - 0x1e];
        if (shifted ^ caps) {
            c = (char)(c - 'a' + 'A');
        }
    } else if (code >= 0x2c && code <= 0x32) {
        c = row_z[code - 0x2c];
        if (shifted ^ caps) {
            c = (char)(c - 'a' + 'A');
        }
    } else {
        switch (code) {
        case 0x01: return '\033';
        case 0x0c: c = shifted ? '_' : '-'; break;
        case 0x0d: c = shifted ? '+' : '='; break;
        case 0x0e: return '\b';
        case 0x0f: return '\t';
        case 0x1a: c = shifted ? '{' : '['; break;
        case 0x1b: c = shifted ? '}' : ']'; break;
        case 0x1c: return '\n';
        case 0x27: c = shifted ? '"' : '\''; break;
        case 0x28: c = shifted ? '~' : '`'; break;
        case 0x2b: c = shifted ? '|' : '\\'; break;
        case 0x33: c = shifted ? '<' : ','; break;
        case 0x34: c = shifted ? '>' : '.'; break;
        case 0x35: c = shifted ? '?' : '/'; break;
        case 0x37: return '*';
        case 0x39: return ' ';
        case 0x53:
            if (!numlock_on) {
                return 0;
            }
            c = keypad_char(code, shifted);
            break;
        default:
            if (numlock_on) {
                c = keypad_char(code, shifted);
            }
            break;
        }
    }
    if (c != 0 && ctrl && !shifted) {
        /* Ctrl+letter -> control code.  Caps does not affect this. */
        char lower = c;
        if (lower >= 'A' && lower <= 'Z') {
            lower = (char)(lower - 'A' + 'a');
        }
        if (lower >= 'a' && lower <= 'z') {
            return (char)(lower - 'a' + 1);
        }
        if (c == '[') return 0x1b;
        if (c == '\\') return 0x1c;
        if (c == ']') return 0x1d;
        if (c == '^') return 0x1e;
        if (c == '_') return 0x1f;
    }
    return c;
}

static void push_escape(const char *seq) {
    ring_push('\033');
    ring_push('[');
    for (const char *p = seq; *p; p++) {
        ring_push(*p);
    }
}

static void handle_scancode(u8 scancode) {
    if (scancode == 0xe0) {
        extended_prefix = true;
        return;
    }
    if (scancode == 0xe1) { /* Pause/Break prefix: swallow the sequence */
        extended_prefix = false;
        return;
    }

    bool release = (scancode & 0x80u) != 0;
    u8 code = (u8)(scancode & 0x7fu);

    if (extended_prefix) {
        extended_prefix = false;
        if (code == 0x1d) { /* right Ctrl */
            ctrl_held = !release;
            return;
        }
        if (release) {
            return;
        }
        switch (code) {
        case 0x48: push_escape("A"); break;  /* up */
        case 0x50: push_escape("B"); break;  /* down */
        case 0x4d: push_escape("C"); break;  /* right */
        case 0x4b: push_escape("D"); break;  /* left */
        case 0x47: push_escape("H"); break;  /* home */
        case 0x4f: push_escape("F"); break;  /* end */
        case 0x52: push_escape("2~"); break; /* insert */
        case 0x53: push_escape("3~"); break; /* delete */
        default: break;
        }
        return;
    }

    if (code == 0x2a || code == 0x36) { /* both shifts */
        shift_held = !release;
        return;
    }
    if (code == 0x1d) { /* left Ctrl */
        ctrl_held = !release;
        return;
    }
    if (release) {
        return;
    }
    if (code == 0x3a) { /* Caps Lock */
        caps_on = !caps_on;
        return;
    }
    if (code == 0x45) { /* Num Lock */
        numlock_on = !numlock_on;
        return;
    }

    char c = translate_code(code, shift_held, caps_on, ctrl_held);
    if (c != 0) {
        ring_push(c);
    }
}

static void ps2_irq_handler(u32 irq, struct interrupt_frame *frame, void *arg) {
    (void)irq;
    (void)frame;
    (void)arg;
    u8 status = inb(PS2_STATUS);
    if ((status & PS2_ST_OUTPUT_FULL) == 0) {
        return;
    }
    u8 data = inb(PS2_DATA);
    if ((status & PS2_ST_MOUSE_DATA) != 0) {
        return; /* mouse byte, not ours */
    }
    handle_scancode(data);
}

static bool ps2_wait_write(void) {
    for (u32 i = 0; i < PS2_TIMEOUT; i++) {
        if ((inb(PS2_STATUS) & PS2_ST_INPUT_FULL) == 0) {
            return true;
        }
        go_cpu_relax();
    }
    return false;
}

static bool ps2_wait_read(void) {
    for (u32 i = 0; i < PS2_TIMEOUT; i++) {
        if ((inb(PS2_STATUS) & PS2_ST_OUTPUT_FULL) != 0) {
            return true;
        }
        go_cpu_relax();
    }
    return false;
}

static void ps2_flush(void) {
    for (u32 i = 0; i < 16; i++) {
        if ((inb(PS2_STATUS) & PS2_ST_OUTPUT_FULL) == 0) {
            return;
        }
        (void)inb(PS2_DATA);
        go_cpu_relax();
    }
}

static bool ps2_command(u8 cmd) {
    if (!ps2_wait_write()) {
        return false;
    }
    outb(PS2_CMD, cmd);
    return true;
}

static bool ps2_write_byte(u8 value) {
    if (!ps2_wait_write()) {
        return false;
    }
    outb(PS2_DATA, value);
    return true;
}

static bool ps2_read_byte(u8 *out) {
    if (!ps2_wait_read()) {
        return false;
    }
    *out = inb(PS2_DATA);
    return true;
}

static bool ps2_keyboard_command(u8 cmd, u8 *response) {
    ps2_flush();
    if (!ps2_command(0xd4)) { /* write to port 1 */
        return false;
    }
    if (!ps2_write_byte(cmd)) {
        return false;
    }
    u8 ack;
    if (!ps2_read_byte(&ack) || ack != 0xfa) {
        return false;
    }
    if (response != 0) {
        return ps2_read_byte(response);
    }
    return true;
}

void ps2kbd_init(void) {
    if (irq_install(1, ps2_irq_handler, 0) != 0) {
        printf("ps2kbd: could not install IRQ1 handler\n");
        return;
    }

    /* No controller at all: status reads as all-ones and the input
     * buffer never drains. */
    if (!ps2_wait_write()) {
        printf("ps2kbd: no 8042 controller found\n");
        return;
    }

    /* Disable both ports while reconfiguring, then set the config:
     * keyboard IRQ on, mouse IRQ off, port clocks on for port 1 only,
     * translation on (scancode set 1). */
    (void)ps2_command(0xad); /* disable first port */
    (void)ps2_command(0xa7); /* disable second port */
    ps2_flush();

    u8 config = 0;
    bool have_config = false;
    if (ps2_command(0x20) && ps2_read_byte(&config)) {
        have_config = true;
    } else {
        config = PS2_CC_TRANSLATE | PS2_CC_KBD_CLK;
    }
    config |= PS2_CC_KBD_INT | PS2_CC_TRANSLATE | PS2_CC_MOUSE_CLK;
    config &= ~(u8)(PS2_CC_MOUSE_INT | PS2_CC_KBD_CLK);

    /* IRQ1 stays masked in the IOAPIC until init is done, so ACK bytes
     * cannot be stolen by the handler below. */
    if (!ps2_command(0x60) || !ps2_write_byte(config)) {
        printf("ps2kbd: could not program controller config\n");
        return;
    }
    (void)ps2_command(0xae); /* enable first port */
    ps2_flush();

    /* Reset the keyboard: expect ACK 0xFA then self-test OK 0xAA. */
    u8 selftest = 0;
    bool reset_ok = ps2_keyboard_command(0xff, &selftest) && selftest == 0xaa;
    kbd_present = reset_ok;
    if (reset_ok) {
        (void)ps2_keyboard_command(0xf6, 0); /* set defaults */
        (void)ps2_keyboard_command(0xf4, 0); /* enable scanning */
    }

    printf("ps2kbd: %s (config 0x%02x%s)\n",
           kbd_present ? "keyboard present, IRQ1 enabled" : "no keyboard responding",
           config, have_config ? "" : ", defaulted");

    /* Even without a responding keyboard the handler is safe to arm:
     * stray output bytes are translated and buffered. */
    irq_unmask(1);
}
