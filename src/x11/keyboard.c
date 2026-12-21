#include "keyboard.h"

#include <string.h>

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
