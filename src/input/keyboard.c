#define _GNU_SOURCE
#include "keyboard.h"
#include "seat.h"
#include "../server/server.h"
#include <linux/input-event-codes.h>
#include <wlr/types/wlr_compositor.h>
#include <time.h>
#include <errno.h>
#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>
#include <wlr/interfaces/wlr_keyboard.h>
#include <xkbcommon/xkbcommon-names.h>

/* The seat consumes a keyboard device. Virtual devices have no hardware
 * callbacks and their lifetime belongs to the X12 output transport. */
bool x12_virtual_keyboard_init(struct wlr_keyboard *kb, const char *name)
{
    static const struct wlr_keyboard_impl impl = {.name = "X12 virtual keyboard"};
    char *label = strdup(name);
    if (!label) return false;
    *kb = (struct wlr_keyboard){
        .base = {.type = WLR_INPUT_DEVICE_KEYBOARD, .name = label},
        .impl = &impl, .keymap_fd = -1, .repeat_info = {.rate = 25, .delay = 600},
    };
    wl_signal_init(&kb->base.events.destroy);
    wl_signal_init(&kb->events.key);
    wl_signal_init(&kb->events.modifiers);
    wl_signal_init(&kb->events.keymap);
    wl_signal_init(&kb->events.repeat_info);
    return true;
}

static void release_map(struct wlr_keyboard *kb)
{
    xkb_state_unref(kb->xkb_state);
    xkb_keymap_unref(kb->keymap);
    free(kb->keymap_string);
    if (kb->keymap_fd >= 0) close(kb->keymap_fd);
}

void x12_virtual_keyboard_finish(struct wlr_keyboard *kb)
{
    if (!kb->impl) return;
    wl_signal_emit_mutable(&kb->base.events.destroy, &kb->base);
    release_map(kb);
    free(kb->base.name);
    *kb = (struct wlr_keyboard){0};
}

void x12_keyboard_repeat(struct wlr_keyboard *kb, int32_t rate, int32_t delay)
{
    if (rate < 0 || delay < 0 ||
        (kb->repeat_info.rate == rate && kb->repeat_info.delay == delay)) return;
    kb->repeat_info.rate = rate;
    kb->repeat_info.delay = delay;
    wl_signal_emit_mutable(&kb->events.repeat_info, kb);
}

/* New bindings read the current keyboard from the seat. Existing ones
 * need only the properties that changed since their previous device. */
static void publish_keyboard(struct wlr_seat_keyboard_state *state, bool map, bool repeat)
{
    struct wlr_keyboard *kb = state->keyboard;
    struct wlr_seat_client *client;
    wl_list_for_each(client, &state->seat->clients, link) {
        struct wl_resource *res;
        wl_resource_for_each(res, &client->keyboards) {
            if (!wl_resource_get_user_data(res)) continue;
            if (map)
                wl_keyboard_send_keymap(res, WL_KEYBOARD_KEYMAP_FORMAT_XKB_V1,
                                        kb->keymap_fd, kb->keymap_size);
            if (repeat && wl_resource_get_version(res) >= WL_KEYBOARD_REPEAT_INFO_SINCE_VERSION)
                wl_keyboard_send_repeat_info(res, kb->repeat_info.rate, kb->repeat_info.delay);
        }
    }
}

static void keymap_changed(struct wl_listener *listener, void *data)
{
    (void)data;
    struct wlr_seat_keyboard_state *state = wl_container_of(listener, state, keyboard_keymap);
    publish_keyboard(state, true, false);
}

static void repeat_changed(struct wl_listener *listener, void *data)
{
    (void)data;
    struct wlr_seat_keyboard_state *state = wl_container_of(listener, state, keyboard_repeat_info);
    publish_keyboard(state, false, true);
}

void x12_seat_select_keyboard(struct wlr_seat *seat, struct wlr_keyboard *kb)
{
    struct wlr_seat_keyboard_state *state = &seat->keyboard_state;
    struct wlr_keyboard *old = state->keyboard;
    if (old == kb) return;
    if (old) {
        wl_list_remove(&state->keyboard_keymap.link);
        wl_list_remove(&state->keyboard_repeat_info.link);
    }
    state->keyboard = kb;
    if (!kb) return;
    state->keyboard_keymap.notify = keymap_changed;
    state->keyboard_repeat_info.notify = repeat_changed;
    wl_signal_add(&kb->events.keymap, &state->keyboard_keymap);
    wl_signal_add(&kb->events.repeat_info, &state->keyboard_repeat_info);
    bool map = !old || (old->keymap != kb->keymap &&
        (old->keymap_size != kb->keymap_size ||
         memcmp(old->keymap_string, kb->keymap_string, kb->keymap_size) != 0));
    bool repeat = !old || old->repeat_info.rate != kb->repeat_info.rate ||
        old->repeat_info.delay != kb->repeat_info.delay;
    if (map || repeat) publish_keyboard(state, map, repeat);
}

void x12_seat_key(struct wlr_seat *seat, uint32_t time, uint32_t code, uint32_t state)
{
    struct wlr_seat_keyboard_state *keyboard = &seat->keyboard_state;
    clock_gettime(CLOCK_MONOTONIC, &seat->last_event);
    if (keyboard->grab != keyboard->default_grab) {
        keyboard->grab->interface->key(keyboard->grab, time, code, state);
        return;
    }
    struct wlr_seat_client *client = keyboard->focused_client;
    if (!client) return;
    /* All bindings of one client receive the same serial. Register it
     * with the seat so selection and popup requests can use it. */
    uint32_t serial = x12_seat_next_serial(client);
    struct wl_resource *res;
    wl_resource_for_each(res, &client->keyboards)
        if (wl_resource_get_user_data(res)) wl_keyboard_send_key(res, serial, time, code, state);
}

static void send_modifiers(struct wlr_seat_client *client, const struct wlr_keyboard_modifiers *mods)
{
    if (!client || wl_list_empty(&client->keyboards)) return;
    uint32_t serial = x12_seat_next_serial(client);
    struct wl_resource *res;
    wl_resource_for_each(res, &client->keyboards) {
        if (wl_resource_get_user_data(res))
            wl_keyboard_send_modifiers(res, serial, mods->depressed, mods->latched,
                                       mods->locked, mods->group);
    }
}

static void keyboard_surface_destroyed(struct wl_listener *listener, void *data)
{
    (void)data;
    struct wlr_seat_keyboard_state *k = wl_container_of(listener, k, surface_destroy);
    wl_list_remove(&listener->link);
    wl_list_init(&listener->link);
    struct wlr_seat_keyboard_focus_change_event event = {
        .seat = k->seat, .old_surface = k->focused_surface,
    };
    k->focused_surface = NULL;
    k->focused_client = NULL;
    wl_signal_emit_mutable(&k->events.focus_change, &event);
}

void x12_seat_keyboard_focus(struct x12_server *server, struct wlr_surface *surface)
{
    struct wlr_seat *seat = server->seat;
    struct wlr_seat_keyboard_state *k = &seat->keyboard_state;
    if (k->grab == k->default_grab && surface == k->focused_surface) return;
    uint32_t held[KEY_CNT];
    size_t count = surface ? x12_pressed_keys(server, held, KEY_CNT) : 0;
    struct wl_array keys = {.data = held, .size = count * sizeof(*held)};
    if (k->grab != k->default_grab) {
        if (surface)
            k->grab->interface->enter(k->grab, surface, held, count, &server->modifiers);
        else
            k->grab->interface->clear_focus(k->grab);
        return;
    }
    struct wlr_seat_keyboard_focus_change_event event = {
        .seat = seat, .old_surface = k->focused_surface, .new_surface = surface,
    };
    struct wl_resource *res;
    if (k->focused_client) {
        uint32_t serial = x12_seat_next_serial(k->focused_client);
        wl_resource_for_each(res, &k->focused_client->keyboards)
            if (wl_resource_get_user_data(res))
                wl_keyboard_send_leave(res, serial, k->focused_surface->resource);
    }
    if (k->focused_surface) wl_list_remove(&k->surface_destroy.link);
    wl_list_init(&k->surface_destroy.link);
    k->focused_surface = surface;
    k->focused_client = NULL;
    if (surface) {
        k->surface_destroy.notify = keyboard_surface_destroyed;
        wl_signal_add(&surface->events.destroy, &k->surface_destroy);
        k->focused_client = x12_seat_binding(seat, wl_resource_get_client(surface->resource));
    }
    if (k->focused_client) {
        uint32_t serial = x12_seat_next_serial(k->focused_client);
        wl_resource_for_each(res, &k->focused_client->keyboards)
            if (wl_resource_get_user_data(res))
                wl_keyboard_send_enter(res, serial, surface->resource, &keys);
        send_modifiers(k->focused_client, &server->modifiers);
    }
    wl_signal_emit_mutable(&k->events.focus_change, &event);
}

void x12_seat_modifiers(struct wlr_seat *seat, const struct wlr_keyboard_modifiers *mods)
{
    struct wlr_seat_keyboard_state *keyboard = &seat->keyboard_state;
    clock_gettime(CLOCK_MONOTONIC, &seat->last_event);
    if (keyboard->grab != keyboard->default_grab) {
        keyboard->grab->interface->modifiers(keyboard->grab, mods);
        return;
    }
    send_modifiers(keyboard->focused_client, mods);
    /* A pointer shortcut can target a different client from keyboard input. */
    if (seat->pointer_state.focused_client != keyboard->focused_client)
        send_modifiers(seat->pointer_state.focused_client, mods);
}

struct wlr_keyboard_modifiers x12_keyboard_modifiers(struct xkb_state *state)
{
    return (struct wlr_keyboard_modifiers){
        .depressed = xkb_state_serialize_mods(state, XKB_STATE_MODS_DEPRESSED),
        .latched = xkb_state_serialize_mods(state, XKB_STATE_MODS_LATCHED),
        .locked = xkb_state_serialize_mods(state, XKB_STATE_MODS_LOCKED),
        .group = xkb_state_serialize_layout(state, XKB_STATE_LAYOUT_EFFECTIVE),
    };
}

/* Wayland includes the terminating NUL. All clients and keyboards can
 * share the immutable file, even across a subsequent layout change. */
static int map_file(const char *text, size_t size)
{
    int fd = memfd_create("x12-keymap", MFD_CLOEXEC | MFD_ALLOW_SEALING);
    if (fd < 0) return -1;
    size_t off = 0;
    while (off < size) {
        ssize_t n = pwrite(fd, text + off, size - off, off);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) break;
        off += n;
    }
    if (off == size && fcntl(fd, F_ADD_SEALS,
            F_SEAL_SHRINK | F_SEAL_GROW | F_SEAL_WRITE | F_SEAL_SEAL) == 0) return fd;
    close(fd);
    return -1;
}

xkb_mod_mask_t x12_remap_modifiers(struct xkb_keymap *from, struct xkb_keymap *to, xkb_mod_mask_t mask)
{
    xkb_mod_mask_t result = 0;
    for (unsigned i = 0; mask; ++i, mask >>= 1) {
        if (!(mask & 1)) continue;
        const char *name = xkb_keymap_mod_get_name(from, i);
        if (!name) continue;
        xkb_mod_index_t index = xkb_keymap_mod_get_index(to, name);
        if (index < 32) result |= 1u << index;
    }
    return result;
}

static struct xkb_state *device_state(struct wlr_keyboard *kb, struct xkb_keymap *map)
{
    struct xkb_state *state = xkb_state_new(map);
    if (!state) return NULL;
    for (size_t i = 0; i < kb->num_keycodes; ++i)
        xkb_state_update_key(state, kb->keycodes[i] + 8, XKB_KEY_DOWN);
    if (kb->keymap) {
        /* Held keys may have new meanings. Preserve locks by modifier
         * name and keep the active layout if it still exists. */
        const struct wlr_keyboard_modifiers *old = &kb->modifiers;
        const char *name = xkb_keymap_layout_get_name(kb->keymap, old->group);
        xkb_layout_index_t group = name ? xkb_keymap_layout_get_index(map, name) : XKB_LAYOUT_INVALID;
        xkb_state_update_mask(state, xkb_state_serialize_mods(state, XKB_STATE_MODS_DEPRESSED),
            x12_remap_modifiers(kb->keymap, map, old->latched), x12_remap_modifiers(kb->keymap, map, old->locked),
            0, 0, group == XKB_LAYOUT_INVALID ? 0 : group);
    }
    return state;
}

struct pending_map {
    struct xkb_state *state;
    char *text;
    int fd;
};

static void sync_leds(struct wlr_keyboard *kb)
{
    uint32_t leds = 0;
    for (unsigned j = 0; j < WLR_LED_COUNT; ++j) {
        xkb_led_index_t index = kb->led_indexes[j];
        if (index != XKB_LED_INVALID && xkb_state_led_index_is_active(kb->xkb_state, index) > 0)
            leds |= 1u << j;
    }
    if (leds == kb->leds) return;
    kb->leds = leds;
    if (kb->impl->led_update) kb->impl->led_update(kb, leds);
}

bool x12_keyboard_map(struct wlr_keyboard *const *devices, size_t count, struct xkb_keymap *map)
{
    if (!count) return true;
    struct pending_map *pending = calloc(count, sizeof(*pending));
    if (!pending) return false;
    char *text = xkb_keymap_get_as_string(map, XKB_KEYMAP_FORMAT_TEXT_V1);
    size_t size = text ? strlen(text) + 1 : 0;
    int fd = size && size <= UINT32_MAX ? map_file(text, size) : -1;
    if (fd < 0) {
        free(text);
        free(pending);
        return false;
    }

    /* Prepare every device before replacing any live state. Each keyboard
     * owns its string and descriptor independently of the others. */
    for (size_t i = 0; i < count; ++i) {
        struct pending_map *p = &pending[i];
        p->fd = i ? fcntl(fd, F_DUPFD_CLOEXEC, 0) : fd;
        p->text = i ? strdup(text) : text;
        p->state = device_state(devices[i], map);
        if (p->fd < 0 || !p->text || !p->state) {
            for (size_t j = 0; j <= i; ++j) {
                if (pending[j].fd >= 0) close(pending[j].fd);
                xkb_state_unref(pending[j].state);
                free(pending[j].text);
            }
            free(pending);
            return false;
        }
    }

    static const char *const mods[WLR_MODIFIER_COUNT] = {
        XKB_MOD_NAME_SHIFT, XKB_MOD_NAME_CAPS, XKB_MOD_NAME_CTRL, XKB_MOD_NAME_ALT,
        XKB_MOD_NAME_NUM, "Mod3", XKB_MOD_NAME_LOGO, "Mod5",
    };
    static const char *const leds[WLR_LED_COUNT] = {
        XKB_LED_NAME_NUM, XKB_LED_NAME_CAPS, XKB_LED_NAME_SCROLL,
    };
    for (size_t i = 0; i < count; ++i) {
        struct wlr_keyboard *kb = devices[i];
        release_map(kb);
        kb->keymap = xkb_keymap_ref(map);
        kb->keymap_fd = pending[i].fd;
        kb->keymap_string = pending[i].text;
        kb->keymap_size = size;
        kb->xkb_state = pending[i].state;
        kb->modifiers = x12_keyboard_modifiers(kb->xkb_state);
        for (unsigned j = 0; j < WLR_MODIFIER_COUNT; ++j)
            kb->mod_indexes[j] = xkb_keymap_mod_get_index(map, mods[j]);
        for (unsigned j = 0; j < WLR_LED_COUNT; ++j)
            kb->led_indexes[j] = xkb_keymap_led_get_index(map, leds[j]);
    }
    free(pending);
    for (size_t i = 0; i < count; ++i) {
        sync_leds(devices[i]);
        wl_signal_emit_mutable(&devices[i]->events.keymap, devices[i]);
    }
    return true;
}
