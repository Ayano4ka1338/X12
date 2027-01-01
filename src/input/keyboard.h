#ifndef X12_KEYBOARD_H
#define X12_KEYBOARD_H

#include <wlr/types/wlr_keyboard.h>

struct wlr_seat;
xkb_mod_mask_t x12_remap_modifiers(struct xkb_keymap *from, struct xkb_keymap *to, xkb_mod_mask_t mask);
void x12_seat_select_keyboard(struct wlr_seat *seat, struct wlr_keyboard *kb);
void x12_seat_key(struct wlr_seat *seat, uint32_t time, uint32_t code, uint32_t state);
void x12_seat_modifiers(struct wlr_seat *seat, const struct wlr_keyboard_modifiers *mods);
bool x12_virtual_keyboard_init(struct wlr_keyboard *kb, const char *name);
void x12_virtual_keyboard_finish(struct wlr_keyboard *kb);
void x12_keyboard_repeat(struct wlr_keyboard *kb, int32_t rate, int32_t delay);
bool x12_keyboard_map(struct wlr_keyboard *const *devices, size_t count, struct xkb_keymap *map);
struct wlr_keyboard_modifiers x12_keyboard_modifiers(struct xkb_state *state);

#endif
