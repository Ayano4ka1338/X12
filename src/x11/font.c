#include "font.h"

#include <ft2build.h>
#include FT_FREETYPE_H
#include <stdio.h>
#include <string.h>
#include <strings.h>

static const char *const font_files[X11_FONT_COUNT] = {
    "6x13-ISO8859-1", "5x7", "10x20", "nil2",
};

int x11_font_index(const char *name, size_t length)
{
    static const struct { const char *name; int index; } aliases[] = {
        {"fixed", 0}, {"6x13", 0}, {"5x7", 1}, {"10x20", 2}, {"nil2", 3},
        {"-misc-fixed-medium-r-semicondensed--13-120-75-75-c-60-iso8859-1", 0},
        {"-misc-fixed-medium-r-semicondensed--13-120-75-75-c-60-iso10646-1", 0},
        {"-misc-fixed-medium-r-normal--20-200-75-75-c-100-iso10646-1", 2},
    };
    for (size_t i = 0; i < sizeof(aliases) / sizeof(*aliases); ++i) {
        if (strlen(aliases[i].name) == length && !strncasecmp(name, aliases[i].name, length))
            return aliases[i].index;
    }
    return -1;
}

bool x11_bitmap_font_load(struct x11_bitmap_font *font, unsigned index)
{
    if (font->width)
        return true;
    if (index >= X11_FONT_COUNT)
        return false;
    FT_Library library;
    if (FT_Init_FreeType(&library))
        return false;
    FT_Face face;
    char path[128];
    snprintf(path, sizeof(path), "/usr/share/fonts/X11/misc/%s.pcf.gz", font_files[index]);
    if (FT_New_Face(library, path, 0, &face)) {
        FT_Done_FreeType(library);
        return false;
    }
    if (FT_Select_Size(face, 0)) {
        FT_Done_Face(face);
        FT_Done_FreeType(library);
        return false;
    }

    const FT_Size_Metrics metrics = face->size->metrics;
    int width = metrics.max_advance / 64;
    int ascent = metrics.ascender / 64, descent = -metrics.descender / 64;
    if (width < 1 || width > 32 || ascent < 0 || descent < 0 ||
        ascent + descent < 1 || ascent + descent > X11_FONT_ROWS) {
        FT_Done_Face(face);
        FT_Done_FreeType(library);
        return false;
    }
    font->width = width;
    font->ascent = ascent;
    font->descent = descent;
    for (unsigned ch = 0; ch < 256; ++ch) {
        unsigned code = FT_Get_Char_Index(face, ch) ? ch : '?';
        if (FT_Load_Char(face, code, FT_LOAD_RENDER | FT_LOAD_MONOCHROME))
            continue;
        FT_GlyphSlot glyph = face->glyph;
        if (glyph->bitmap.pixel_mode != FT_PIXEL_MODE_MONO)
            continue;
        for (unsigned row = 0; row < glyph->bitmap.rows; ++row) {
            int y = ascent - glyph->bitmap_top + (int)row;
            if (y < 0 || y >= (ascent + descent))
                continue;
            const uint8_t *bits = glyph->bitmap.buffer + (ptrdiff_t)row * glyph->bitmap.pitch;
            for (unsigned col = 0; col < glyph->bitmap.width; ++col) {
                int x = glyph->bitmap_left + (int)col;
                if (x >= 0 && x < width && (bits[col / 8] & (0x80 >> (col % 8))))
                    font->rows[ch][y] |= 1u << x;
            }
        }
    }
    FT_Done_Face(face);
    FT_Done_FreeType(library);
    return true;
}

const char *x11_cursor_glyph_name(unsigned glyph)
{
    static const char *const names[] = {
        [0 / 2] = "X_cursor",
        [2 / 2] = "arrow",
        [4 / 2] = "based_arrow_down",
        [6 / 2] = "based_arrow_up",
        [8 / 2] = "boat",
        [10 / 2] = "bogosity",
        [12 / 2] = "bottom_left_corner",
        [14 / 2] = "bottom_right_corner",
        [16 / 2] = "bottom_side",
        [18 / 2] = "bottom_tee",
        [20 / 2] = "box_spiral",
        [22 / 2] = "center_ptr",
        [24 / 2] = "circle",
        [26 / 2] = "clock",
        [28 / 2] = "coffee_mug",
        [30 / 2] = "cross",
        [32 / 2] = "cross_reverse",
        [34 / 2] = "crosshair",
        [36 / 2] = "diamond_cross",
        [38 / 2] = "dot",
        [40 / 2] = "dotbox",
        [42 / 2] = "double_arrow",
        [44 / 2] = "draft_large",
        [46 / 2] = "draft_small",
        [48 / 2] = "draped_box",
        [50 / 2] = "exchange",
        [52 / 2] = "fleur",
        [54 / 2] = "gobbler",
        [56 / 2] = "gumby",
        [58 / 2] = "hand1",
        [60 / 2] = "hand2",
        [62 / 2] = "heart",
        [64 / 2] = "icon",
        [66 / 2] = "iron_cross",
        [68 / 2] = "left_ptr",
        [70 / 2] = "left_side",
        [72 / 2] = "left_tee",
        [74 / 2] = "leftbutton",
        [76 / 2] = "ll_angle",
        [78 / 2] = "lr_angle",
        [80 / 2] = "man",
        [82 / 2] = "middlebutton",
        [84 / 2] = "mouse",
        [86 / 2] = "pencil",
        [88 / 2] = "pirate",
        [90 / 2] = "plus",
        [92 / 2] = "question_arrow",
        [94 / 2] = "right_ptr",
        [96 / 2] = "right_side",
        [98 / 2] = "right_tee",
        [100 / 2] = "rightbutton",
        [102 / 2] = "rtl_logo",
        [104 / 2] = "sailboat",
        [106 / 2] = "sb_down_arrow",
        [108 / 2] = "sb_h_double_arrow",
        [110 / 2] = "sb_left_arrow",
        [112 / 2] = "sb_right_arrow",
        [114 / 2] = "sb_up_arrow",
        [116 / 2] = "sb_v_double_arrow",
        [118 / 2] = "shuttle",
        [120 / 2] = "sizing",
        [122 / 2] = "spider",
        [124 / 2] = "spraycan",
        [126 / 2] = "star",
        [128 / 2] = "target",
        [130 / 2] = "tcross",
        [132 / 2] = "top_left_arrow",
        [134 / 2] = "top_left_corner",
        [136 / 2] = "top_right_corner",
        [138 / 2] = "top_side",
        [140 / 2] = "top_tee",
        [142 / 2] = "trek",
        [144 / 2] = "ul_angle",
        [146 / 2] = "umbrella",
        [148 / 2] = "ur_angle",
        [150 / 2] = "watch",
        [152 / 2] = "xterm",
    };
    if (glyph % 2 || glyph / 2 >= sizeof(names) / sizeof(*names))
        return NULL;
    return names[glyph / 2];
}
