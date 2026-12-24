#include <console.h>
#include <mm/heap.h>
#include <stdio.h>
#include <string.h>
#include <flanterm.h>
#include <fb.h>
#include <limine.h>

static struct flanterm_context *ctx = 0;

void *console_malloc(size_t size) {
    return kmalloc(size);
}

void console_free(void *ptr, size_t size) {
    (void)size;
    kfree(ptr);
}

bool console_ready(void) {
    return ctx != 0;
}

struct flanterm_context *console_context(void) {
    return ctx;
}

void console_init(void *fb_response) {
    struct limine_framebuffer_response *fb = fb_response;
    if (fb == 0 || fb->framebuffer_count < 1) {
        return;
    }
    struct limine_framebuffer *f = fb->framebuffers[0];
    if (f == 0 || f->address == 0) {
        return;
    }

    ctx = flanterm_fb_init(
        console_malloc, console_free,
        (uint32_t *)f->address, f->width, f->height, f->pitch,
        f->red_mask_size, f->red_mask_shift,
        f->green_mask_size, f->green_mask_shift,
        f->blue_mask_size, f->blue_mask_shift,
        /* canvas */ 0,
        /* ansi_colours */ 0, /* ansi_bright_colours */ 0,
        /* default_bg */ 0, /* default_fg */ 0,
        /* default_bg_bright */ 0, /* default_fg_bright */ 0,
        /* font */ 0, /* font_width */ 0, /* font_height */ 0, /* font_spacing */ 0,
        /* font_scale_x */ 0, /* font_scale_y */ 0,
        /* margin */ 0, /* rotation */ 0, /* autoflush */ true);

    if (ctx != 0) {
        printf("console: %ux%u, %u bpp, pitch %u\n", (unsigned)f->width,
               (unsigned)f->height, (unsigned)f->bpp, (unsigned)f->pitch);
    }
}

void console_write(const char *buf, size_t len) {
    if (ctx != 0) {
        flanterm_write(ctx, buf, len);
    }
}

void console_putchar(char c) {
    if (ctx != 0) {
        flanterm_write(ctx, &c, 1);
    }
}

void console_clear(void) {
    if (ctx != 0) {
        flanterm_clear(ctx, true);
    }
}

void console_set_fg(u32 colour) {
    if (ctx != 0) {
        flanterm_set_text_fg(ctx, colour, false);
    }
}
