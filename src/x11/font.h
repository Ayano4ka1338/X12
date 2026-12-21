#ifndef X12_X11_FONT_H
#define X12_X11_FONT_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

enum { X11_FONT_WIDTH = 6, X11_FONT_ASCENT = 11, X11_FONT_DESCENT = 2,
       X11_FONT_HEIGHT = X11_FONT_ASCENT + X11_FONT_DESCENT };

struct x11_bitmap_font {
    bool loaded;
    uint8_t rows[256][X11_FONT_HEIGHT];
};

bool x11_bitmap_font_load(struct x11_bitmap_font *font);
bool x11_fixed_font_name(const char *name, size_t length);

const char *x11_cursor_glyph_name(unsigned glyph);

#endif
