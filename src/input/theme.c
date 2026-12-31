#define _GNU_SOURCE
#include "theme.h"
#include "../x11/font.h"
#include "../core/pixels.h"
#include <drm_fourcc.h>
#include <endian.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

static const uint32_t IMAGE = 0xfffd0002u;
enum { MAX_THEMES = 32, MAX_DIRS = 128 };

struct x12_theme {
    unsigned size, count, visited;
    char *dirs[MAX_DIRS], *names[MAX_THEMES];
    struct x12_shape *shapes, *builtins;
    struct x11_cursor_font *core;
    size_t remaining;
};

static void free_shape(struct x12_shape *shape)
{
    for (unsigned i = 0; i < shape->count; i++)
        x12_pixels_unref(shape->frames[i].image);
    free(shape);
}

static bool words(FILE *file, uint32_t *dst, size_t count)
{
    if (fread(dst, sizeof(*dst), count, file) != count) return false;
#if __BYTE_ORDER == __BIG_ENDIAN
    for (size_t i = 0; i < count; i++) dst[i] = le32toh(dst[i]);
#endif
    return true;
}

/* Xcursor stores one table entry per animation frame and nominal size.
 * Select one size first, then read all its frames in table order. */
static struct x12_shape *decode(struct x12_theme *theme, FILE *file)
{
    uint32_t header[4];
    if (!words(file, header, 4) || header[0] != 0x72756358 || header[1] < 16 ||
        !header[3] || header[3] > 4096 || fseeko(file, header[1], SEEK_SET)) return NULL;
    uint32_t (*toc)[3] = calloc(header[3], sizeof(*toc));
    if (!toc) return NULL;
    unsigned best = 0, distance = UINT_MAX, count = 0;
    for (unsigned i = 0; i < header[3]; i++) {
        if (!words(file, toc[i], 3)) goto fail;
        unsigned size = toc[i][1];
        if (toc[i][0] != IMAGE || !size) continue;
        unsigned diff = size > theme->size ? size - theme->size : theme->size - size;
        if (diff < distance) {
            best = size;
            distance = diff;
            count = 0;
        }
        if (size == best) count++;
    }
    if (!count) goto fail;
    struct x12_shape *shape = calloc(1, sizeof(*shape) + count * sizeof(*shape->frames));
    if (!shape) goto fail;
    size_t budget = theme->remaining;
    for (unsigned i = 0; i < header[3]; i++) {
        if (toc[i][0] != IMAGE || toc[i][1] != best) continue;
        uint32_t chunk[9];
        if (fseeko(file, toc[i][2], SEEK_SET) || !words(file, chunk, 9) ||
            chunk[0] < sizeof(chunk) || chunk[1] != IMAGE || chunk[2] != best ||
            chunk[3] != 1 || fseeko(file, chunk[0] - sizeof(chunk), SEEK_CUR)) goto invalid;
        unsigned w = chunk[4], h = chunk[5];
        if (!w || !h || w > 1024 || h > 1024 || chunk[6] >= w || chunk[7] >= h ||
            chunk[8] > INT_MAX || w * h * 4 > budget) goto invalid;
        struct x12_pixels *image = x12_pixels_create(w, h);
        if (!image) goto invalid;
        image->format = DRM_FORMAT_ARGB8888;
        shape->frames[shape->count++] = (struct x12_cursor_frame){image, chunk[6], chunk[7], chunk[8]};
        if (!words(file, image->data, w * h)) goto invalid;
        budget -= w * h * 4;
    }
    theme->remaining = budget;
    free(toc);
    return shape;
invalid:
    free_shape(shape);
fail:
    free(toc);
    return NULL;
}

static void add_theme(struct x12_theme *theme, const char *paths, const char *name)
{
    if (!name || !*name || strchr(name, '/') || !strcmp(name, "..") ||
        theme->visited == MAX_THEMES) return;
    for (unsigned i = 0; i < theme->visited; i++)
        if (!strcmp(theme->names[i], name)) return;
    char *copy = strdup(name);
    if (!copy) return;
    theme->names[theme->visited++] = copy;
    char *list = strdup(paths), *rest = list, *dir;
    char parents[1024] = {0};
    while ((dir = strsep(&rest, ":")) && theme->count < MAX_DIRS) {
        if (!*dir) continue;
        const char *home = "";
        if (!strncmp(dir, "~/", 2)) {
            home = getenv("HOME");
            if (!home) continue;
            dir++;
        }
        char path[PATH_MAX];
        int n = snprintf(path, sizeof(path), "%s%s/%s/", home, dir, name);
        if (n < 0 || (size_t)n + sizeof("index.theme") > sizeof(path)) continue;
        strcpy(path + n, "cursors");
        struct stat st;
        if (!stat(path, &st) && S_ISDIR(st.st_mode)) {
            char *entry = strdup(path);
            if (entry) theme->dirs[theme->count++] = entry;
        }
        if (*parents) continue;
        strcpy(path + n, "index.theme");
        FILE *file = fopen(path, "re");
        if (!file) continue;
        char line[1024];
        while (fgets(line, sizeof(line), file)) {
            if (sscanf(line, " Inherits = %1023[^\r\n]", parents) == 1) break;
        }
        fclose(file);
    }
    free(list);
    rest = parents;
    while ((dir = strsep(&rest, ",; \t"))) add_theme(theme, paths, dir);
}

struct x12_theme *x12_theme_create(void)
{
    struct x12_theme *theme = calloc(1, sizeof(*theme));
    if (!theme) return NULL;
    theme->remaining = 32u << 20;
    const char *size = getenv("XCURSOR_SIZE");
    long value = size ? strtol(size, NULL, 10) : 0;
    theme->size = value > 0 && value <= 1024 ? value : 24;
    const char *paths = getenv("XCURSOR_PATH");
    if (!paths || !*paths) paths = "~/.icons:~/.local/share/icons:/usr/local/share/icons:/usr/share/icons:/usr/share/pixmaps";
    const char *name = getenv("XCURSOR_THEME");
    if (!name || strcmp(name, "core")) {
        add_theme(theme, paths, name);
        add_theme(theme, paths, "default");
    }
    if (!theme->count) theme->core = x11_cursor_font_load();
    return theme;
}

static bool glyph_pixel(const struct x11_cursor_glyph *g, int x, int y)
{
    x -= g->left;
    y -= g->top;
    return x >= 0 && x < g->width && y >= 0 && y < g->height &&
           (g->rows[y] & (1u << x));
}

/* The core font stores a source and mask for each shape. Bearings are
 * offsets from the hotspot, which is shared by the two glyphs. */
static struct x12_shape *core_shape(const struct x11_cursor_font *font, const char *name)
{
    static const struct { const char *name, *glyph; } aliases[] = {
        {"default", "left_ptr"}, {"pointer", "hand2"}, {"move", "fleur"},
        {"text", "xterm"}, {"wait", "watch"}, {"ew-resize", "sb_h_double_arrow"},
        {"ns-resize", "sb_v_double_arrow"}, {"nwse-resize", "bottom_right_corner"},
        {"nesw-resize", "bottom_left_corner"},
    };
    for (size_t i = 0; i < sizeof(aliases) / sizeof(*aliases); i++)
        if (!strcmp(name, aliases[i].name)) name = aliases[i].glyph;
    for (unsigned i = 0; i < 256; i += 2) {
        const char *glyph = x11_cursor_glyph_name(i);
        if (!glyph || strcmp(glyph, name)) continue;
        const struct x11_cursor_glyph *src = &font->glyphs[i], *mask = &font->glyphs[i + 1];
        if (!mask->width || !mask->height) return NULL;
        struct x12_shape *s = calloc(1, sizeof(*s) + sizeof(*s->frames));
        if (!s) return NULL;
        struct x12_pixels *image = x12_pixels_create(mask->width, mask->height);
        if (!image) {
            free(s);
            return NULL;
        }
        image->format = DRM_FORMAT_ARGB8888;
        for (int y = 0; y < mask->height; y++)
            for (int x = 0; x < mask->width; x++)
                if (mask->rows[y] & (1u << x))
                    image->data[y * mask->width + x] =
                        glyph_pixel(src, x + mask->left, y + mask->top) ? 0xff000000 : 0xffffffff;
        s->count = 1;
        s->frames[0] = (struct x12_cursor_frame){image, -mask->left, -mask->top, 0};
        return s;
    }
    return NULL;
}

const struct x12_shape *x12_theme_lookup(struct x12_theme *theme, const char *name)
{
    if (!theme || !name || strchr(name, '/')) return NULL;
    for (struct x12_shape *s = theme->shapes; s; s = s->next)
        if (!strcmp(s->name, name)) return s->count ? s : NULL;
    struct x12_shape *shape = theme->core ? core_shape(theme->core, name) : NULL;
    for (unsigned i = 0; !shape && i < theme->count; i++) {
        char path[PATH_MAX];
        int n = snprintf(path, sizeof(path), "%s/%s", theme->dirs[i], name);
        if (n < 0 || (size_t)n >= sizeof(path)) continue;
        FILE *file = fopen(path, "re");
        if (!file) continue;
        shape = decode(theme, file);
        fclose(file);
    }
    if (!shape) shape = calloc(1, sizeof(*shape));
    if (!shape) return NULL;
    shape->name = name;
    shape->next = theme->shapes;
    theme->shapes = shape;
    return shape->count ? shape : NULL;
}

/* Monochrome silhouettes with a one-pixel contrasting outline. */
static bool inside(const char *name, int x, int y)
{
    int dx = abs(x - 12), dy = abs(y - 12);
    if (!strcmp(name, "text")) return dy <= 9 && (dx == 0 || (dy == 9 && dx <= 4));
    if (!strcmp(name, "wait")) {
        int r = dx * dx + dy * dy;
        return (r >= 64 && r <= 90) || (x == 12 && y >= 6 && y <= 12) ||
               (x >= 12 && x <= 16 && y == x);
    }
    if (!strcmp(name, "move"))
        return (dx <= 9 && (dy <= 1 || (dx >= 6 && dx + dy <= 9))) ||
               (dy <= 9 && (dx <= 1 || (dy >= 6 && dx + dy <= 9)));
    if (!strcmp(name, "pointer"))
        return (x >= 9 && x <= 11 && y >= 3 && y <= 16) ||
               (x >= 10 && x <= 19 && y >= 9 + (x - 10) / 4 && y <= 20 - (x == 19)) ||
               (x >= 5 && x <= 10 && y >= x + 5 && y <= x + 9);
    x -= 4;
    y -= 3;
    return x >= 0 && y >= 0 && ((y <= 16 && x <= y && (x <= 16 - y || y <= 11)) ||
           (y >= 10 && y <= 18 && 2*x >= y - 2 && 2*x <= y + 3));
}

const struct x12_shape *x12_theme_builtin(struct x12_theme *theme, const char *name)
{
    if (!theme) return NULL;
    for (struct x12_shape *s = theme->builtins; s; s = s->next)
        if (!strcmp(s->name, name)) return s;
    int ax = 0, ay = 0;
    if (!strcmp(name, "ew-resize")) ax = 1;
    else if (!strcmp(name, "ns-resize")) ay = 1;
    else if (!strcmp(name, "nwse-resize")) ax = ay = 1;
    else if (!strcmp(name, "nesw-resize")) { ax = 1; ay = -1; }
    bool cross = !strcmp(name, "crosshair");
    bool arrow = !strcmp(name, "default");
    bool hand = !strcmp(name, "pointer");
    if (!ax && !ay && !cross && !arrow && !hand && strcmp(name, "move") &&
        strcmp(name, "text") && strcmp(name, "wait")) return NULL;

    struct x12_pixels *pixels = x12_pixels_create(25, 25);
    if (!pixels)
        return NULL;
    pixels->format = DRM_FORMAT_ARGB8888;
    for (int y = 0; y < 25; ++y) {
        for (int x = 0; x < 25; ++x) {
            if (ax || ay) {
                /* Project onto the arrow and its perpendicular. */
                int u = abs((x - 12) * ax + (y - 12) * ay);
                int v = abs((y - 12) * ax - (x - 12) * ay);
                int tip = ax && ay ? 14 : 10;
                int base = tip / 2;
                bool fill = (v <= 1 && u <= base) || (u >= base && u + v <= tip);
                bool outline = (v <= 2 && u <= base) || (u >= base - 1 && u + v <= tip + 2);
                pixels->data[y * 25 + x] = fill ? 0xffffffff : outline ? 0xff000000 : 0;
                continue;
            }
            if (!cross) {
                bool fill = inside(name, x, y), outline = false;
                for (int j = -1; !fill && !outline && j <= 1; ++j)
                    for (int i = -1; i <= 1; ++i)
                        if (inside(name, x+i, y+j)) { outline = true; break; }
                pixels->data[y * 25 + x] = fill ? 0xff000000 : outline ? 0xffffffff : 0;
                continue;
            }
            int dx = abs(x - 12), dy = abs(y - 12);
            int distance = dx < dy ? dx : dy;
            pixels->data[y * 25 + x] = distance > 1 ? 0 :
                distance == 0 && dx < 12 && dy < 12 ? 0xffffffff : 0xff000000;
        }
    }
    struct x12_shape *shape = calloc(1, sizeof(*shape) + sizeof(*shape->frames));
    if (!shape) {
        x12_pixels_unref(pixels);
        return NULL;
    }
    shape->frames[0] = (struct x12_cursor_frame){
        .image = pixels, .x = arrow ? 4 : hand ? 10 : 12, .y = arrow || hand ? 3 : 12,
    };
    shape->count = 1;
    shape->name = name;
    shape->next = theme->builtins;
    theme->builtins = shape;
    return shape;
}

static void free_shapes(struct x12_shape *shape)
{
    while (shape) {
        struct x12_shape *next = shape->next;
        free_shape(shape);
        shape = next;
    }
}

void x12_theme_destroy(struct x12_theme *theme)
{
    if (!theme) return;
    free(theme->core);
    free_shapes(theme->shapes);
    free_shapes(theme->builtins);
    for (unsigned i = 0; i < theme->count; i++) free(theme->dirs[i]);
    for (unsigned i = 0; i < theme->visited; i++) free(theme->names[i]);
    free(theme);
}
