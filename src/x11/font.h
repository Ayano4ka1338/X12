#ifndef X12_X11_FONT_H
#define X12_X11_FONT_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

enum { X11_FONT_COUNT = 4, X11_FONT_ROWS = 32 };

struct x11_bitmap_font {
    unsigned width, ascent, descent;
    uint32_t rows[256][X11_FONT_ROWS];
};

int x11_font_index(const char *name, size_t length);
bool x11_bitmap_font_load(struct x11_bitmap_font *font, unsigned index);

struct x11_cursor_glyph {
    int left, top, width, height;
    uint32_t rows[X11_FONT_ROWS];
};

struct x11_cursor_font {
    struct x11_cursor_glyph glyphs[256];
};

struct x11_cursor_font *x11_cursor_font_load(void);
const char *x11_cursor_glyph_name(unsigned glyph);

#endif
