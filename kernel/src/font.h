/* Optional high-quality font rendering (SSFN 2.0 and stb_truetype). */
#ifndef GOOS_FONT_H
#define GOOS_FONT_H

#include <base.h>

#ifdef __cplusplus
extern "C" {
#endif

void font_init(void);
bool font_load_sfn(const void *data, size_t len);
bool font_load_ttf(const void *data, size_t len);
bool font_has_font(void);
int  font_text_width(const char *text, int size);
void font_draw(u32 *fb, int width, int height, int pitch, int x, int y,
               const char *text, u32 color);

#ifdef __cplusplus
}
#endif

#endif /* GOOS_FONT_H */
