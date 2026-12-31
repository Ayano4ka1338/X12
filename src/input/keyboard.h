#ifndef X12_KEYBOARD_H
#define X12_KEYBOARD_H

#include <wlr/types/wlr_keyboard.h>

bool x12_virtual_keyboard_init(struct wlr_keyboard *kb, const char *name);
void x12_virtual_keyboard_finish(struct wlr_keyboard *kb);
void x12_keyboard_repeat(struct wlr_keyboard *kb, int32_t rate, int32_t delay);
bool x12_keyboard_map(struct wlr_keyboard *const *devices, size_t count, struct xkb_keymap *map);
struct wlr_keyboard_modifiers x12_keyboard_modifiers(struct xkb_state *state);

#endif
