#include "../src/x11/font.h"
#include <stdio.h>
#include <unistd.h>

int main(void)
{
    static const unsigned cells[X11_FONT_COUNT][3] = {
        {6, 11, 2}, {5, 6, 1}, {10, 16, 4}, {1, 2, 0}
    };
    if (access("/usr/share/fonts/X11/misc/6x13-ISO8859-1.pcf.gz", R_OK))
        return 77; /* Optional X11 bitmap fonts unavailable. */
    for (unsigned i = 0; i < X11_FONT_COUNT; ++i) {
        struct x11_bitmap_font font = {0};
        if (!x11_bitmap_font_load(&font, i) || font.width != cells[i][0] ||
            font.ascent != cells[i][1] || font.descent != cells[i][2]) {
            fprintf(stderr, "Unexpected font metrics at index %u\n", i);
            return 1;
        }
        unsigned ink = 0;
        for (unsigned y = 0; y < font.ascent + font.descent; ++y) {
            if (font.rows[' '][y]) return 1;
            ink |= font.rows['A'][y];
            for (unsigned ch = 0; ch < 256; ++ch)
                if (font.rows[ch][y] >> font.width) return 1;
        }
        if (!ink) return 1;
    }
    return 0;
}
