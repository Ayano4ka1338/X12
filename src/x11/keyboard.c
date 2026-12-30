#include "keyboard.h"

#include <string.h>
#include <stdio.h>

void x11_keysyms(struct xkb_keymap *keymap, uint8_t keycode,
                 uint32_t symbols[X11_KEYSYMS_PER_KEY])
{
    memset(symbols, 0, X11_KEYSYMS_PER_KEY * sizeof(*symbols));
    if (keycode < xkb_keymap_min_keycode(keymap) ||
        keycode > xkb_keymap_max_keycode(keymap))
        return;

    /* Core X11 represents two levels from each of its first two groups. */
    xkb_layout_index_t layouts = xkb_keymap_num_layouts_for_key(keymap, keycode);
    for (xkb_layout_index_t layout = 0; layout < layouts && layout < 2; ++layout) {
        for (xkb_level_index_t level = 0; level < 2; ++level) {
            const xkb_keysym_t *syms;
            int count = xkb_keymap_key_get_syms_by_level(keymap, keycode, layout, level, &syms);
            if (count > 0)
                symbols[2 * layout + level] = syms[0];
        }
    }
}

int x11_modifier_map(struct xkb_keymap *keymap, struct x11_modifier_map *map)
{
    static const char *const names[X11_MODIFIER_COUNT] = {
        "Shift", "Lock", "Control", "Mod1", "Mod2", "Mod3", "Mod4", "Mod5",
    };
    memset(map, 0, sizeof(*map));
    struct xkb_state *state = xkb_state_new(keymap);
    if (!state)
        return -1;

    for (unsigned key = X11_MIN_KEYCODE; key <= X11_MAX_KEYCODE; ++key) {
        if (key < xkb_keymap_min_keycode(keymap) || key > xkb_keymap_max_keycode(keymap))
            continue;
        xkb_state_update_key(state, key, XKB_KEY_DOWN);
        for (unsigned modifier = 0; modifier < X11_MODIFIER_COUNT; ++modifier) {
            if (xkb_state_mod_name_is_active(state, names[modifier],
                    XKB_STATE_MODS_DEPRESSED | XKB_STATE_MODS_LOCKED) > 0) {
                unsigned count = map->counts[modifier]++;
                map->keys[modifier][count] = key;
                if (map->counts[modifier] > map->width)
                    map->width = map->counts[modifier];
            }
        }
        xkb_state_update_key(state, key, XKB_KEY_UP);
        xkb_state_update_mask(state, 0, 0, 0, 0, 0, 0);
    }
    xkb_state_unref(state);
    return 0;
}

/* GetKbdByName contains six counted strings, not a keymap source file.
 * Accept component expressions only, never raw XKB syntax or file paths. */
struct xkb_keymap *x11_compile_components(const uint8_t *data, size_t size)
{
    char parts[6][256];
    const char *allowed = "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ"
        "0123456789_+-().:|";
    for (unsigned i = 0; i < 6; i++) {
        if (!size || data[0] >= size) return NULL;
        unsigned n = *data++;
        memcpy(parts[i], data, n);
        parts[i][n] = 0;
        if (strspn(parts[i], allowed) != n) return NULL;
        data += n;
        size -= n + 1;
    }
    if (size > 3 || parts[0][0] || !parts[1][0] || !parts[2][0] ||
        !parts[3][0] || !parts[4][0]) return NULL;
    char source[1280];
    int length = snprintf(source, sizeof(source),
        "xkb_keymap { xkb_keycodes { include \"%s\" }; "
        "xkb_types { include \"%s\" }; xkb_compatibility { include \"%s\" }; "
        "xkb_symbols { include \"%s\" }; };",
        parts[1], parts[2], parts[3], parts[4]);
    if (length < 0 || (size_t)length >= sizeof(source)) return NULL;
    struct xkb_context *ctx = xkb_context_new(XKB_CONTEXT_NO_FLAGS);
    if (!ctx) return NULL;
    struct xkb_keymap *map = xkb_keymap_new_from_string(ctx, source,
        XKB_KEYMAP_FORMAT_TEXT_V1, XKB_KEYMAP_COMPILE_NO_FLAGS);
    xkb_context_unref(ctx);
    return map;
}
