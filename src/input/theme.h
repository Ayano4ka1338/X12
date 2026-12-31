#ifndef X12_THEME_H
#define X12_THEME_H

struct x12_cursor_frame {
    struct x12_pixels *image;
    int x, y, delay;
};

struct x12_shape {
    struct x12_shape *next;
    const char *name;
    unsigned count;
    struct x12_cursor_frame frames[];
};

struct x12_theme;
struct x12_theme *x12_theme_create(void);
void x12_theme_destroy(struct x12_theme *theme);
/* Names are static strings from the server's cursor tables. */
const struct x12_shape *x12_theme_lookup(struct x12_theme *theme, const char *name);
const struct x12_shape *x12_theme_builtin(struct x12_theme *theme, const char *name);

#endif
