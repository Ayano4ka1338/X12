#ifndef X12_SEAT_H
#define X12_SEAT_H

#include <wlr/types/wlr_seat.h>
#include <wlr/types/wlr_keyboard.h>

static inline bool x12_pointer_grabbed(const struct wlr_seat *seat)
{
    return seat->pointer_state.grab != seat->pointer_state.default_grab;
}

/* XKB assigns indices per keymap. Translate the cached indices to the
 * eight core bits shared by X11 input events and compositor shortcuts. */
static inline uint32_t x12_modifier_mask(const struct wlr_keyboard *keyboard,
                                          xkb_mod_mask_t active)
{
    uint32_t mask = 0;
    for (unsigned i = 0; i < WLR_MODIFIER_COUNT; i++) {
        xkb_mod_index_t index = keyboard->mod_indexes[i];
        if (index < 32 && (active & (1u << index))) mask |= 1u << i;
    }
    return mask;
}

static inline uint32_t x12_active_modifiers(const struct wlr_keyboard *keyboard)
{
    return x12_modifier_mask(keyboard, keyboard->modifiers.depressed | keyboard->modifiers.latched);
}

#endif
