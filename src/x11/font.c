#include "font.h"

#include <stdlib.h>
#include <zlib.h>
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

/* Directory entries are little endian, tables have their
 * own byte order, and bitmap scan units can have a separate bit order. */
struct pcf_table {
    const uint8_t *data;
    size_t size;
    uint32_t format;
};

static uint16_t pcf16(const uint8_t *p, unsigned format)
{
    return format & 4 ? p[0] * 256u + p[1] : p[1] * 256u + p[0];
}

static uint32_t pcf32(const uint8_t *p, unsigned format)
{
    uint32_t a = pcf16(p, format), b = pcf16(p + 2, format);
    return format & 4 ? (a << 16) | b : (b << 16) | a;
}

static bool glyph_metrics(const struct pcf_table *table, unsigned glyph, struct x11_cursor_glyph *g)
{
    bool compressed = table->format & 0x100;
    unsigned header = compressed ? 6 : 8, stride = compressed ? 5 : 12;
    if (table->size < header || glyph >= (table->size - header) / stride) return false;
    unsigned count = compressed ? pcf16(table->data + 4, table->format) :
                                  pcf32(table->data + 4, table->format);
    if (glyph >= count) return false;
    const uint8_t *p = table->data + header + glyph * stride;
    int m[5];
    for (unsigned i = 0; i < 5; i++)
        m[i] = compressed ? (int)p[i] - 128 : (int16_t)pcf16(p + 2 * i, table->format);
    g->left = m[0];
    g->top = -m[3];
    g->width = m[1] - m[0];
    g->height = m[3] + m[4];
    return g->width > 0 && g->width <= 32 && g->height > 0 && g->height <= X11_FONT_ROWS;
}

static bool decode_pcf(struct x11_bitmap_font *font, struct x11_cursor_font *cursor,
                       const uint8_t *data, size_t size)
{
    if (size < 8 || memcmp(data, "\1fcp", 4)) return false;
    uint32_t tables = pcf32(data + 4, 0);
    if (tables > (size - 8) / 16) return false;
    struct pcf_table metrics = {0}, glyphs = {0}, bits = {0}, encoding = {0};
    for (uint32_t i = 0; i < tables; i++) {
        const uint8_t *entry = data + 8 + 16 * i;
        uint32_t type = pcf32(entry, 0), offset = pcf32(entry + 12, 0);
        if (offset > size || size - offset < 4) return false;
        size_t length = pcf32(entry + 8, 0);
        /* Some PCF writers omit trailing padding from the last table. */
        if (length > size - offset) length = size - offset;
        struct pcf_table t = {data + offset, length, pcf32(data + offset, 0)};
        if (type == 2 || type == 256) metrics = t;
        if (type == 4) glyphs = t;
        if (type == 8) bits = t;
        if (type == 32) encoding = t;
    }
    if (metrics.size < 48 || bits.size < 24 || encoding.size < 14) return false;
    const uint8_t *m = metrics.data;
    unsigned width = pcf16(m + 28, metrics.format);
    unsigned ascent = pcf32(m + 12, metrics.format), descent = pcf32(m + 16, metrics.format);
    if (font && (!m[6] || !m[7] || !width || width > 32 || ascent > X11_FONT_ROWS ||
        descent > X11_FONT_ROWS - ascent || !(ascent + descent))) return false;

    const uint8_t *e = encoding.data;
    unsigned first = pcf16(e + 4, encoding.format), last = pcf16(e + 6, encoding.format);
    if (first > '?' || last < '?' || last > 255 || pcf16(e + 8, encoding.format) ||
        (last - first + 1) * 2 > encoding.size - 14) return false;
    uint16_t missing = pcf16(e + 14 + ('?' - first) * 2, encoding.format);
    unsigned format = bits.format;
    uint32_t count = pcf32(bits.data + 4, format);
    if (count > (bits.size - 24) / 4) return false;
    size_t start = 24 + count * 4;
    unsigned pad = 1u << (format & 3), unit = 1u << ((format >> 4) & 3);
    bool reverse = !!(format & 4) != !!(format & 8);
    for (unsigned ch = 0; ch < 256; ch++) {
        uint16_t glyph = ch < first || ch > last ? missing :
            pcf16(e + 14 + (ch - first) * 2, encoding.format);
        if (cursor && (ch < first || ch > last || glyph == UINT16_MAX)) continue;
        if (glyph == UINT16_MAX) glyph = missing;
        if (glyph >= count) return false;
        uint32_t *rows;
        unsigned height = ascent + descent;
        if (cursor) {
            struct x11_cursor_glyph *g = &cursor->glyphs[ch];
            if (!glyph_metrics(&glyphs, glyph, g)) return false;
            width = g->width;
            height = g->height;
            rows = g->rows;
        } else rows = font->rows[ch];
        unsigned stride = ((width + 7) / 8 + pad - 1) & ~(pad - 1);
        if (reverse && stride % unit) return false;
        size_t offset = pcf32(bits.data + 8 + glyph * 4, format);
        if (offset > bits.size - start ||
            stride * height > bits.size - start - offset) return false;
        const uint8_t *row = bits.data + start + offset;
        for (unsigned y = 0; y < height; y++, row += stride) {
            uint32_t mask = 0;
            for (unsigned x = 0; x < width; x++) {
                unsigned byte = (x / 8) ^ (reverse ? unit - 1 : 0);
                unsigned bit = (x & 7) ^ (format & 8 ? 7 : 0);
                if (row[byte] & (1u << bit)) mask |= 1u << x;
            }
            rows[y] = mask;
        }
    }
    if (!font) return true;
    font->width = width;
    font->ascent = ascent;
    font->descent = descent;
    return true;
}

static bool load_pcf(const char *file_name, struct x11_bitmap_font *font, struct x11_cursor_font *cursor)
{
    char path[128];
    snprintf(path, sizeof(path), "/usr/share/fonts/X11/misc/%s.pcf.gz", file_name);
    gzFile file = gzopen(path, "rb");
    if (!file) return false;
    enum { max_size = 2 * 1024 * 1024 };
    uint8_t *data = malloc(max_size);
    int size = data ? gzread(file, data, max_size) : -1;
    bool ok = gzclose(file) == Z_OK && size > 0 && size < max_size &&
              decode_pcf(font, cursor, data, (size_t)size);
    free(data);
    return ok;
}

bool x11_bitmap_font_load(struct x11_bitmap_font *font, unsigned index)
{
    return font->width || (index < X11_FONT_COUNT && load_pcf(font_files[index], font, NULL));
}

struct x11_cursor_font *x11_cursor_font_load(void)
{
    struct x11_cursor_font *cursor = calloc(1, sizeof(*cursor));
    if (cursor && load_pcf("cursor", NULL, cursor)) return cursor;
    free(cursor);
    return NULL;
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
