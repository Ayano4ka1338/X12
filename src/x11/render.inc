/* RENDER wire formats. The two TrueColor visuals share the RGB24 format. */
enum { RGB24 = 0x120, ARGB32, A8, A1 };

static void render_formats(struct x11_client *client)
{
    uint8_t *out = packet(client, 1);
    const uint8_t depths[] = {24, 32, 8, 1};
    put32(client, out + 8, 4);
    put32(client, out + 12, 1);
    put32(client, out + 16, 4);
    put32(client, out + 20, 2);
    uint8_t *p = out + 32;
    memset(p, 0, 4 * 28 + 8 + 4 * 8 + 16);
    for (unsigned i = 0; i < 4; i++, p += 28) {
        put32(client, p, RGB24 + i);
        p[4] = PictTypeDirect;
        p[5] = depths[i];
        if (depths[i] >= 24) {
            for (unsigned j = 0; j < 3; j++) {
                put16(client, p + 8 + 4*j, 16 - 8*j);
                put16(client, p + 10 + 4*j, 255);
            }
        }
        if (depths[i] != 24) {
            put16(client, p + 20, depths[i] == 32 ? 24 : 0);
            put16(client, p + 22, depths[i] == 1 ? 1 : 255);
        }
    }
    put32(client, p, 4);
    put32(client, p + 4, RGB24);
    p += 8;
    for (unsigned i = 0; i < 4; i++) {
        p[0] = depths[i];
        p += 8;
        if (depths[i] == 24) {
            put16(client, p - 6, 2);
            put32(client, p, X11_VISUAL);
            put32(client, p + 4, RGB24);
            put32(client, p + 8, X11_SINGLE_VISUAL);
            put32(client, p + 12, RGB24);
            p += 16;
        }
    }
    client->output_size = p - out;
    put32(client, out + 4, (client->output_size - 32) / 4);
}

enum { GLYPH_LIMIT = 32 * 1024 * 1024 };

struct render_glyph {
    struct render_glyph *next;
    uint32_t id;
    int16_t x, y, dx, dy;
    pixman_image_t *image;
    size_t bytes;
};

struct render_resource {
    struct render_resource *next;
    uint32_t id, drawable, format;
    struct x11_pixmap *pixmap;
    struct render_glyph **glyphs;
    pixman_region32_t clip;
    int16_t clip_x, clip_y;
    bool clipped, repeat, component;
};

static struct render_resource *render_find(struct x11_client *c, uint32_t id)
{
    for (struct render_resource *r = c->render; r; r = r->next)
        if (r->id == id) return r;
    return NULL;
}

static struct render_glyph **glyph_slot(struct render_resource *r, uint32_t id)
{
    struct render_glyph **g = &r->glyphs[id % 256];
    while (*g && (*g)->id != id) g = &(*g)->next;
    return g;
}

static void glyph_drop(struct x11_client *c, struct render_glyph **slot)
{
    struct render_glyph *g = *slot;
    *slot = g->next;
    if (g->image) pixman_image_unref(g->image);
    c->render_bytes -= g->bytes;
    free(g);
}

static void render_free(struct x11_client *c, struct render_resource **slot)
{
    struct render_resource *r = *slot;
    *slot = r->next;
    if (r->glyphs) {
        for (int i = 0; i < 256; i++)
            while (r->glyphs[i]) glyph_drop(c, &r->glyphs[i]);
        free(r->glyphs);
    }
    pixmap_unref(r->pixmap);
    pixman_region32_fini(&r->clip);
    free(r);
}

static void render_cleanup(struct x11_client *c, uint32_t window)
{
    struct render_resource **slot = &c->render;
    while (*slot) {
        if (!window || (!(*slot)->pixmap && (*slot)->drawable == window))
            render_free(c, slot);
        else slot = &(*slot)->next;
    }
}

static int render_depth(uint32_t format)
{
    switch (format) {
    case A1: return 1;
    case A8: return 8;
    case RGB24: return 24;
    case ARGB32: return 32;
    default: return 0;
    }
}

static int render_add_glyphs(struct x11_client *c, struct render_resource *r, size_t size)
{
    const uint8_t *in = c->input;
    uint32_t count = get32(c, in + 8);
    if (count > (size - 12) / 16) return BadLength;
    const uint8_t *info = in + 12 + count * 4;
    size_t pos = 12 + count * 16;
    for (unsigned i = 0; i < count; i++, info += 12) {
        unsigned w = get16(c, info), h = get16(c, info + 2);
        size_t stride = r->format == A1 ? padded((w + 7) / 8) :
                        r->format == A8 ? padded(w) : w * 4;
        if (stride * h > size - pos) return BadLength;
        size_t bytes = sizeof(struct render_glyph) + padded(w) * (size_t)h *
                       (r->format == ARGB32 ? 4 : 1);
        if (bytes > GLYPH_LIMIT - c->render_bytes) return BadAlloc;
        struct render_glyph *g = calloc(1, sizeof(*g));
        if (!g) return BadAlloc;
        g->id = get32(c, in + 12 + i * 4);
        g->x = get16(c, info + 4);
        g->y = get16(c, info + 6);
        g->dx = get16(c, info + 8);
        g->dy = get16(c, info + 10);
        if (w && h) {
            g->image = pixman_image_create_bits(r->format == ARGB32 ? PIXMAN_a8r8g8b8 :
                                                 PIXMAN_a8, w, h, NULL, 0);
            if (!g->image) { free(g); return BadAlloc; }
            uint8_t *data = (uint8_t *)pixman_image_get_data(g->image);
            if (r->format == A1) {
                for (unsigned y = 0; y < h; y++)
                    for (unsigned x = 0; x < w; x++)
                        data[y * padded(w) + x] = in[pos + y * stride + x / 8] &
                                                   (1u << (x % 8)) ? 255 : 0;
            } else memcpy(data, in + pos, stride * h);
            pixman_image_set_component_alpha(g->image, r->format == ARGB32);
        }
        pos += stride * h;
        struct render_glyph **slot = glyph_slot(r, g->id);
        if (*slot) glyph_drop(c, slot);
        *slot = g;
        g->bytes = bytes;
        c->render_bytes += bytes;
    }
    return pos == size ? 0 : BadLength;
}

struct render_surface {
    struct x11_raster_target target;
    struct x12_pixels *pixels;
    pixman_image_t *image;
    uint32_t *write;
};

static int render_open(struct x11_client *c, struct render_surface *s, uint32_t id, bool dest)
{
    struct render_resource *r = render_find(c, id);
    if (!r || r->glyphs) return X11_RENDER_ERROR + BadPicture;
    struct x11_pixmap *p = r->pixmap;
    s->target = p ? (struct x11_raster_target){.pixmap = p, .width = p->width,
                    .height = p->height, .depth = p->depth} : raster_target(c->server, r->drawable);
    int w = s->target.width, h = s->target.height;
    if (!s->target.depth) return BadDrawable;
    if (dest && !(s->write = target_begin(s->target, &s->pixels, true))) return BadAlloc;
    const uint32_t *data = dest ? s->write : target_data(s->target);
    if (s->target.depth <= 8) {
        /* Core drawables use a word per pixel, including alpha-only pixmaps. */
        s->image = pixman_image_create_bits(PIXMAN_a8, w, h, NULL, 0);
        if (!s->image) return BadAlloc;
        uint8_t *alpha = (uint8_t *)pixman_image_get_data(s->image);
        for (int y = 0; y < h; y++)
            for (int x = 0; x < w; x++)
                alpha[y * padded(w) + x] = data[y * w + x] * (r->format == A1 ? 255 : 1);
    } else {
        s->image = pixman_image_create_bits(r->format == RGB24 ? PIXMAN_x8r8g8b8 :
                    PIXMAN_a8r8g8b8, w, h, (uint32_t *)data, w * 4);
        if (!s->image) return BadAlloc;
    }
    if (r->repeat) pixman_image_set_repeat(s->image, PIXMAN_REPEAT_NORMAL);
    pixman_image_set_component_alpha(s->image, r->component);
    if (r->clipped) {
        pixman_region32_translate(&r->clip, r->clip_x, r->clip_y);
        bool ok = pixman_image_set_clip_region32(s->image, &r->clip);
        pixman_region32_translate(&r->clip, -r->clip_x, -r->clip_y);
        if (!ok) return BadAlloc;
    }
    return 0;
}

static void render_close(struct x11_client *c, struct render_surface *s)
{
    if (s->image && s->write && s->target.depth <= 8) {
        uint8_t *alpha = (uint8_t *)pixman_image_get_data(s->image);
        int w = s->target.width;
        for (int y = 0; y < s->target.height; y++)
            for (int x = 0; x < w; x++)
                s->write[y * w + x] = alpha[y * padded(w) + x] >> (s->target.depth == 1 ? 7 : 0);
    }
    if (s->image) pixman_image_unref(s->image);
    if (s->pixels) target_finish(c, X11_RENDER, s->target, s->pixels);
}
static int render_text(struct x11_client *c, size_t size, pixman_image_t *src, pixman_image_t *dst)
{
    const uint8_t *in = c->input;
    unsigned unit = 1u << (in[1] - X_RenderCompositeGlyphs8);
    struct render_resource *set = render_find(c, get32(c, in + 20));
    int x = 0, y = 0, sx = (int16_t)get16(c, in + 24), sy = (int16_t)get16(c, in + 26);
    for (size_t pos = 28; pos < size;) {
        if (size - pos < 8) return BadLength;
        unsigned n = in[pos];
        if (n == 255) {
            if (size - pos < 12) return BadLength;
            set = render_find(c, get32(c, in + pos + 8));
            pos += 12;
            continue;
        }
        if (!set || !set->glyphs) return X11_RENDER_ERROR + BadGlyphSet;
        x = (int16_t)(x + (int16_t)get16(c, in + pos + 4));
        y = (int16_t)(y + (int16_t)get16(c, in + pos + 6));
        if (pos == 28) { sx -= x; sy -= y; }
        pos += 8;
        if (padded(n * unit) > size - pos) return BadLength;
        for (unsigned i = 0; i < n; i++) {
            const uint8_t *p = in + pos + i * unit;
            uint32_t id = unit == 1 ? *p : unit == 2 ? get16(c, p) : get32(c, p);
            struct render_glyph *g = *glyph_slot(set, id);
            if (!g) return X11_RENDER_ERROR + BadGlyph;
            if (g->image)
                pixman_image_composite32(in[4], src, g->image, dst, sx + x - g->x, sy + y - g->y,
                    0, 0, x - g->x, y - g->y, pixman_image_get_width(g->image),
                    pixman_image_get_height(g->image));
            x = (int16_t)(x + g->dx);
            y = (int16_t)(y + g->dy);
        }
        pos += padded(n * unit);
    }
    return 0;
}

static int render_draw(struct x11_client *c, size_t size)
{
    const uint8_t *in = c->input;
    bool fill = in[1] == X_RenderFillRectangles, composite = in[1] == X_RenderComposite;
    if (fill ? (size < 20 || (size - 20) % 8) : composite ? size != 36 : size < 28)
        return BadLength;
    if (in[4] > PictOpSaturate) return X11_RENDER_ERROR + BadPictOp;
    struct render_surface src = {0}, mask = {0}, dst = {0};
    int error = 0;
    if (fill) {
        pixman_color_t color = {get16(c, in + 12), get16(c, in + 14),
                                get16(c, in + 16), get16(c, in + 18)};
        src.image = pixman_image_create_solid_fill(&color);
        if (!src.image) return BadAlloc;
    } else error = render_open(c, &src, get32(c, in + 8), false);
    if (!error && composite && get32(c, in + 12))
        error = render_open(c, &mask, get32(c, in + 12), false);
    if (!error) error = render_open(c, &dst, get32(c, in + (fill ? 8 : composite ? 16 : 12)), true);
    if (!error && fill) {
        for (size_t i = 20; i < size; i += 8)
            pixman_image_composite32(in[4], src.image, NULL, dst.image, 0, 0, 0, 0,
                (int16_t)get16(c, in + i), (int16_t)get16(c, in + i + 2),
                get16(c, in + i + 4), get16(c, in + i + 6));
    } else if (!error && composite) {
        pixman_image_composite32(in[4], src.image, mask.image, dst.image,
            (int16_t)get16(c, in + 20), (int16_t)get16(c, in + 22),
            (int16_t)get16(c, in + 24), (int16_t)get16(c, in + 26),
            (int16_t)get16(c, in + 28), (int16_t)get16(c, in + 30),
            get16(c, in + 32), get16(c, in + 34));
    } else if (!error) error = render_text(c, size, src.image, dst.image);
    render_close(c, &src);
    render_close(c, &mask);
    render_close(c, &dst);
    return error;
}

static int render_attributes(struct x11_client *c, struct render_resource *r, size_t pos, size_t size)
{
    uint32_t mask = get32(c, c->input + pos - 4);
    if (mask >> (CPLastBit + 1)) return BadValue;
    if (size != pos + 4 * __builtin_popcount(mask)) return BadLength;
    for (unsigned bit = 1; bit <= mask; bit <<= 1) {
        if (!(mask & bit)) continue;
        uint32_t value = get32(c, c->input + pos);
        pos += 4;
        switch (bit) {
        case CPRepeat: r->repeat = value; break;
        case CPComponentAlpha: r->component = value; break;
        case CPClipXOrigin: r->clip_x = value; break;
        case CPClipYOrigin: r->clip_y = value; break;
        case CPAlphaMap: if (value) return BadMatch; break;
        case CPClipMask:
            if (value) return BadMatch;
            r->clipped = false;
            break;
        }
    }
    return 0;
}

static int render_dispatch(struct x11_client *c, size_t size)
{
    const uint8_t *in = c->input;
    switch (in[1]) {
    case X_RenderQueryVersion:
        if (size != 12) return BadLength;
        put32(c, packet(c, 1) + 12, 4);
        return 0;
    case X_RenderQueryPictFormats:
        if (size != 4) return BadLength;
        render_formats(c);
        return 0;
    case X_RenderComposite:
    case X_RenderFillRectangles:
    case X_RenderCompositeGlyphs8:
    case X_RenderCompositeGlyphs16:
    case X_RenderCompositeGlyphs32:
        return render_draw(c, size);
    }
    if (size < 8) return BadLength;
    uint32_t id = get32(c, in + 4);
    bool set = in[1] == X_RenderCreateGlyphSet;
    if (set || in[1] == X_RenderCreatePicture) {
        if (set ? size != 12 : size < 20) return BadLength;
        if (!resource_id_available(c, id)) return BadIDChoice;
        uint32_t format = get32(c, in + (set ? 8 : 12));
        if (!render_depth(format) || (set && format == RGB24)) return X11_RENDER_ERROR + BadPictFormat;
        unsigned count = 0;
        for (struct render_resource *p = c->render; p; p = p->next)
            if (++count >= 4096) return BadAlloc;
        struct render_resource *r = calloc(1, sizeof(*r));
        if (!r) return BadAlloc;
        r->id = id;
        r->format = format;
        pixman_region32_init(&r->clip);
        r->next = c->render;
        c->render = r;
        int error = 0;
        if (set) {
            r->glyphs = calloc(256, sizeof(*r->glyphs));
            if (!r->glyphs) error = BadAlloc;
        } else {
            r->drawable = get32(c, in + 8);
            struct x11_raster_target t = raster_target(c->server, r->drawable);
            if (!t.depth) error = BadDrawable;
            else if (t.depth != render_depth(format)) error = BadMatch;
            else {
                r->pixmap = t.pixmap;
                if (r->pixmap) r->pixmap->references++;
                error = render_attributes(c, r, 20, size);
            }
        }
        if (error) render_free(c, &c->render);
        return error;
    }
    struct render_resource **slot = &c->render;
    while (*slot && (*slot)->id != id) slot = &(*slot)->next;
    struct render_resource *r = *slot;
    if (in[1] == X_RenderFreeGlyphSet || in[1] == X_RenderAddGlyphs || in[1] == X_RenderFreeGlyphs) {
        if (!r || !r->glyphs) return X11_RENDER_ERROR + BadGlyphSet;
    } else if (!r || r->glyphs) return X11_RENDER_ERROR + BadPicture;
    switch (in[1]) {
    case X_RenderFreeGlyphSet:
    case X_RenderFreePicture:
        if (size != 8) return BadLength;
        render_free(c, slot);
        return 0;
    case X_RenderAddGlyphs:
        return size < 12 ? BadLength : render_add_glyphs(c, r, size);
    case X_RenderFreeGlyphs:
        for (size_t i = 8; i < size; i += 4) {
            struct render_glyph **g = glyph_slot(r, get32(c, in + i));
            if (!*g) return X11_RENDER_ERROR + BadGlyph;
            glyph_drop(c, g);
        }
        return 0;
    case X_RenderChangePicture:
        return size < 12 ? BadLength : render_attributes(c, r, 12, size);
    case X_RenderSetPictureClipRectangles:
        if (size < 12 || (size - 12) % 8) return BadLength;
        r->clipped = true;
        r->clip_x = get16(c, in + 8);
        r->clip_y = get16(c, in + 10);
        pixman_region32_clear(&r->clip);
        for (size_t i = 12; i < size; i += 8)
            if (!pixman_region32_union_rect(&r->clip, &r->clip, (int16_t)get16(c, in + i),
                (int16_t)get16(c, in + i + 2), get16(c, in + i + 4), get16(c, in + i + 6)))
                return BadAlloc;
        return 0;
    default: return BadRequest;
    }
}

static void render_request(struct x11_client *client, size_t size)
{
    int error = render_dispatch(client, size);
    if (error) {
        request_error(client, X11_RENDER, error, size >= 8 ? get32(client, client->input + 4) : 0);
        put16(client, client->output + 8, client->input[1]);
    }
}
