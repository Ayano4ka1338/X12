#ifndef X12_SEAT_H
#define X12_SEAT_H

#include <wlr/types/wlr_seat.h>
#include <wlr/types/wlr_keyboard.h>

struct x12_server;
size_t x12_pressed_keys(struct x12_server *server, uint32_t *keys, size_t capacity);

uint32_t x12_seat_next_serial(struct wlr_seat_client *client);
bool x12_seat_valid_serial(const struct wlr_seat_client *client, uint32_t serial);
void x12_seat_keyboard_focus(struct x12_server *server, struct wlr_surface *surface);
void x12_seat_cancel_pointer_grab(struct wlr_seat *seat);
void x12_seat_pointer_focus(struct wlr_seat *seat, struct wlr_surface *surface, double x, double y);

static inline struct wlr_seat_client *x12_seat_binding(struct wlr_seat *seat, struct wl_client *client)
{
    struct wlr_seat_client *binding;
    wl_list_for_each(binding, &seat->clients, link)
        if (binding->client == client) return binding;
    return NULL;
}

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

static inline uint32_t x12_event_modifiers(const struct wlr_keyboard_modifiers *mods)
{
    return mods->depressed | mods->latched | mods->locked;
}

#endif
