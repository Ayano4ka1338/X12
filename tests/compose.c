#include "../src/output/compose.h"
#include <stdio.h>
#include <stdlib.h>

enum { W = 67, H = 43, STRIDE = W + 5, N = 14 };

static uint32_t blend(uint32_t src, uint32_t dst)
{
    uint32_t result = 0;
    for (unsigned shift = 0; shift < 24; shift += 8) {
        unsigned a = (src >> shift) & 255, b = (dst >> shift) & 255;
        result |= (a + (b * (255 - (src >> 24)) + 127) / 255) << shift;
    }
    return result;
}

static unsigned maps;
static bool active;

static bool map_layer(struct x12_layer_image *layer)
{
    if (active || !layer->source) return false;
    active = true;
    maps++;
    layer->pixels = layer->source;
    return true;
}

static void unmap_layer(struct x12_layer_image *layer)
{
    active = false;
    layer->pixels = NULL;
}

static bool check_mapping(void)
{
    uint32_t src[] = {0, 0x112233, 0x445566}, dst[2] = {0};
    struct x12_layer_image layers[] = {
        /* Mapping the covered layer would fail. */
        {.map = map_layer, .unmap = unmap_layer, .width = 2, .height = 1, .stride = 8},
        {.map = map_layer, .unmap = unmap_layer, .width = 1, .height = 1,
         .stride = 12, .source = src, .offset = 1},
        {.map = map_layer, .unmap = unmap_layer, .width = 1, .height = 1,
         .stride = 12, .source = src, .offset = 2, .x = 1},
    };
    pixman_region32_t damage;
    pixman_region32_init_rect(&damage, 0, 0, 2, 1);
    bool ok = x12_compose(dst, 8, 2, 1, &damage, layers, 3);
    pixman_region32_fini(&damage);
    return ok && !active && maps == 2 && dst[0] == src[1] && dst[1] == src[2];
}

int main(void)
{
    if (!check_mapping()) return 1;
    static uint32_t pixels[H][STRIDE], images[N][H][STRIDE];
    struct x12_layer_image layers[N];
    srand(123);
    for (int step = 0; step < 100; step++) {
        for (int i = 0; i < N; i++) {
            layers[i] = (struct x12_layer_image){
                .x = rand() % (W * 2) - W, .y = rand() % (H * 2) - H,
                .width = rand() % W + 1, .height = rand() % H + 1,
                .stride = STRIDE * 4, .color = rand() & 0xffffff,
                .pixels = i % 3 ? &images[i][0][0] : NULL, .alpha = i % 3 == 2,
            };
            for (int y = 0; y < H; y++)
                for (int x = 0; x < W; x++) {
                    unsigned a = rand() % 256;
                    images[i][y][x] = a << 24 | (rand() % (a+1)) << 16 |
                        (rand() % (a+1)) << 8 | (rand() % (a+1));
                }
        }
        pixman_region32_t damage;
        pixman_region32_init_rect(&damage, -10, -5, 59, 23);
        pixman_region32_union_rect(&damage, &damage, 21, 10, W, H);
        for (int y = 0; y < H; y++)
            for (int x = 0; x < STRIDE; x++) pixels[y][x] = 0xabcdef;
        if (!x12_compose(&pixels[0][0], STRIDE * 4, W, H, &damage, layers, N)) return 1;
        for (int y = 0; y < H; y++) {
            for (int x = 0; x < STRIDE; x++) {
                uint32_t expected = 0xabcdef;
                if (x < W && pixman_region32_contains_point(&damage, x, y, NULL)) {
                    expected = 0;
                    for (int i = 0; i < N; i++) {
                        struct x12_layer_image *l = &layers[i];
                        int u = x - l->x, v = y - l->y;
                        if (u < 0 || v < 0 || u >= l->width || v >= l->height) continue;
                        uint32_t src = l->pixels ? images[i][v][u] : l->color;
                        expected = l->alpha ? blend(src, expected) : src & 0xffffff;
                    }
                }
                if ((pixels[y][x] & 0xffffff) != expected) {
                    fprintf(stderr, "Frame %d at %d,%d: %x != %x\n", step, x, y, pixels[y][x], expected);
                    return 1;
                }
            }
        }
        pixman_region32_fini(&damage);
    }
    return 0;
}
