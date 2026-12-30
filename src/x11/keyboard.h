#ifndef X12_X11_KEYBOARD_H
#define X12_X11_KEYBOARD_H

#include <stdint.h>
#include <xkbcommon/xkbcommon.h>

enum {
    X11_MIN_KEYCODE = 8,
    X11_MAX_KEYCODE = 255,
    X11_KEYCODE_COUNT = X11_MAX_KEYCODE - X11_MIN_KEYCODE + 1,
    X11_KEYSYMS_PER_KEY = 4,
    X11_MODIFIER_COUNT = 8,
};

struct x11_modifier_map {
    uint8_t keys[X11_MODIFIER_COUNT][X11_KEYCODE_COUNT];
    unsigned counts[X11_MODIFIER_COUNT];
    unsigned width;
};

struct xkb_keymap *x11_compile_components(const uint8_t *data, size_t size);
void x11_keysyms(struct xkb_keymap *keymap, uint8_t keycode,
                 uint32_t symbols[X11_KEYSYMS_PER_KEY]);
int x11_modifier_map(struct xkb_keymap *keymap, struct x11_modifier_map *map);

#endif
