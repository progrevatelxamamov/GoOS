/*
 * Font rendering support.
 *
 * Two libraries are used:
 *   - SSFN 2.0 (vendor/ssfn/ssfn.h) for scalable screen fonts;
 *   - stb_truetype (vendor/stb/stb_truetype.h) for TrueType/OpenType fonts.
 *
 * A font is loaded from a Limine module named "font.sfn" or "font.ttf" (see
 * font_init).  The flanterm console uses its built-in font for the terminal;
 * this module is used by the boot splash and by future graphical shells.
 */

#include <font.h>
#include <mm/heap.h>
#include <string.h>
#include <stdio.h>
#include <limine.h>

#define SSFN_IMPLEMENTATION
#include <math.h>
#include <ssfn.h>

#define STB_TRUETYPE_IMPLEMENTATION
#define STBTT_malloc(sz, u) kmalloc(sz)
#define STBTT_free(p, u) kfree(p)
#include <stb_truetype.h>

static ssfn_t ssfn_ctx;
static bool ssfn_ready = false;
static int ssfn_size = 16;

static stbtt_fontinfo ttf_info;
static bool ttf_ready = false;
static const u8 *ttf_data = 0;
static int ttf_size = 16;
static void *ttf_user = 0;

bool font_has_font(void) {
    return ssfn_ready || ttf_ready;
}

bool font_load_sfn(const void *data, size_t len) {
    (void)len;
    if (data == 0) {
        return false;
    }
    memset(&ssfn_ctx, 0, sizeof(ssfn_ctx));
    if (ssfn_load(&ssfn_ctx, data) != 0) {
        return false;
    }
    if (ssfn_select(&ssfn_ctx, SSFN_FAMILY_ANY, 0, 0, ssfn_size) != 0) {
        return false;
    }
    ssfn_ready = true;
    return true;
}

bool font_load_ttf(const void *data, size_t len) {
    (void)len;
    if (data == 0) {
        return false;
    }
    memset(&ttf_info, 0, sizeof(ttf_info));
    if (stbtt_InitFont(&ttf_info, (const unsigned char *)data, 0) == 0) {
        return false;
    }
    ttf_data = data;
    ttf_ready = true;
    return true;
}

int font_text_width(const char *text, int size) {
    if (ttf_ready && text != 0) {
        float scale = stbtt_ScaleForPixelHeight(&ttf_info, (float)size);
        int width = 0;
        for (const char *p = text; *p; p++) {
            int advance, lsb;
            stbtt_GetCodepointHMetrics(&ttf_info, *p, &advance, &lsb);
            width += (int)(advance * scale);
        }
        return width;
    }
    return (int)(strlen(text) * size);
}

static void blit_glyph(u32 *fb, int width, int height, int pitch, int x, int y,
                       const u8 *bitmap, int gw, int gh, u32 color) {
    for (int row = 0; row < gh; row++) {
        int py = y + row;
        if (py < 0 || py >= height) {
            continue;
        }
        for (int col = 0; col < gw; col++) {
            int px = x + col;
            if (px < 0 || px >= width) {
                continue;
            }
            u8 a = bitmap[row * gw + col];
            if (a == 0) {
                continue;
            }
            u32 *pixel = &fb[py * (pitch / 4) + px];
            u32 old = *pixel;
            u8 or_ = (old >> 16) & 0xff, og = (old >> 8) & 0xff, ob = old & 0xff;
            u8 sr = (color >> 16) & 0xff, sg = (color >> 8) & 0xff, sb = color & 0xff;
            u8 r = (u8)((sr * a + or_ * (255 - a)) / 255);
            u8 g = (u8)((sg * a + og * (255 - a)) / 255);
            u8 b = (u8)((sb * a + ob * (255 - a)) / 255);
            *pixel = (u32)0xff000000 | ((u32)r << 16) | ((u32)g << 8) | b;
        }
    }
}

void font_draw(u32 *fb, int width, int height, int pitch, int x, int y,
               const char *text, u32 color) {
    if (text == 0 || fb == 0) {
        return;
    }
    if (ssfn_ready) {
        ssfn_buf_t *buf = ssfn_text(&ssfn_ctx, text, color);
        if (buf != 0 && buf->ptr != 0) {
            for (int row = 0; row < buf->h; row++) {
                int py = y + row;
                if (py < 0 || py >= height) {
                    continue;
                }
                for (int col = 0; col < buf->w; col++) {
                    int px = x + col;
                    if (px < 0 || px >= width) {
                        continue;
                    }
                    u32 p = ((u32 *)buf->ptr)[row * buf->w + col];
                    if ((p >> 24) == 0) {
                        continue;
                    }
                    fb[py * (pitch / 4) + px] = p;
                }
            }
            SSFN_free(buf->ptr);
            SSFN_free(buf);
        }
        return;
    }
    if (ttf_ready) {
        float scale = stbtt_ScaleForPixelHeight(&ttf_info, (float)ttf_size);
        int ascent, descent, linegap;
        stbtt_GetFontVMetrics(&ttf_info, &ascent, &descent, &linegap);
        int pen = x;
        int baseline = y + (int)(ascent * scale);
        for (const char *p = text; *p; p++) {
            int gw, gh, gx, gy;
            u8 *glyph = stbtt_GetCodepointBitmap(&ttf_info, 0, scale, *p,
                                                  &gw, &gh, &gx, &gy);
            if (glyph != 0) {
                blit_glyph(fb, width, height, pitch, pen + gx, baseline + gy,
                           glyph, gw, gh, color);
                STBTT_free(glyph, ttf_user);
            }
            int advance, lsb;
            stbtt_GetCodepointHMetrics(&ttf_info, *p, &advance, &lsb);
            pen += (int)(advance * scale);
        }
    }
}

/* Load fonts from Limine modules (font.sfn / font.ttf). */
void font_init(void) {
    extern void *go_module_response;
    struct limine_module_response *modules = (struct limine_module_response *)go_module_response;
    if (modules == 0) {
        return;
    }
    for (uint64_t i = 0; i < modules->module_count; i++) {
        struct limine_file *f = modules->modules[i];
        if (f == 0 || f->path == 0) {
            continue;
        }
        if (strcmp(f->path, "font.sfn") == 0 || strstr(f->path, ".sfn") != 0) {
            if (font_load_sfn(f->address, f->size)) {
                printf("font: loaded SSFN font from %s\n", f->path);
                return;
            }
        }
        if (strcmp(f->path, "font.ttf") == 0 || strstr(f->path, ".ttf") != 0) {
            if (font_load_ttf(f->address, f->size)) {
                printf("font: loaded TrueType font from %s\n", f->path);
                return;
            }
        }
    }
}
