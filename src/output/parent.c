#define _GNU_SOURCE
#include "parent.h"
#include "../core/pixels.h"
#include "../core/geometry.h"
#include <sys/mman.h>
#include <unistd.h>
#include "virtual.h"
#include "modes.h"
#include "../server/server.h"
#include <drm_fourcc.h>
#include <linux/input-event-codes.h>
#include <stdlib.h>
#include <time.h>
#include <wlr/interfaces/wlr_keyboard.h>
#include <wlr/interfaces/wlr_output.h>
#include "../input/pointer.h"
#include <wlr/types/wlr_buffer.h>
#include <wlr/types/wlr_output.h>

struct x12_pixels *x12_parent_page(int width, int height, int *fd, uint32_t **data)
{
    if (width <= 0 || height <= 0 || (uint64_t)width * height > INT32_MAX / 4) return NULL;
    int file = memfd_create("x12-display", MFD_CLOEXEC);
    if (file < 0) return NULL;
    struct x12_pixels *image = ftruncate(file, (off_t)width * height * 4) == 0 ?
        x12_pixels_map(width, height, file) : NULL;
    if (!image) {
        close(file);
        return NULL;
    }
    *fd = file;
    *data = image->data;
    return image;
}

void x12_parent_drop(struct x12_pixels *pixels)
{
    if (pixels) x12_pixels_unref(pixels);
}

bool x12_parent_available(struct x12_pixels *pixels)
{
    return !pixels || x12_pixels_writable(pixels);
}

struct nested {
    struct x12_parent parent;
    struct wlr_output *output;
    struct wlr_keyboard keyboard;
    bool buttons[KEY_CNT];
};

static struct nested *nested(struct x12_parent *parent)
{
    struct nested *n = wl_container_of(parent, n, parent);
    return n;
}

void x12_parent_quit(struct x12_parent *parent)
{
    wl_display_terminate(parent->server->display);
}

void x12_parent_repaint(struct x12_parent *parent)
{
    if (nested(parent)->output) x12_output_repaint(nested(parent)->output);
}

static void apply_size(struct x12_parent *parent)
{
    struct wlr_output *out = nested(parent)->output;
    if (!out || parent->waiting ||
        (out->width == parent->width && out->height == parent->height)) return;
    struct x12_mode mode = {parent->width, parent->height, out->refresh};
    if (!x12_commit_timing(out, mode)) x12_parent_quit(parent);
}

void x12_parent_resize(struct x12_parent *parent, int width, int height)
{
    if (width <= 0 || height <= 0 || (uint64_t)width * height > INT32_MAX / 4) return;
    parent->width = width;
    parent->height = height;
    apply_size(parent);
}

void x12_parent_frame(struct x12_parent *parent, bool presented)
{
    if (!parent->waiting) return;
    parent->waiting = false;
    struct wlr_output *out = nested(parent)->output;
    if (!out) return;
    x12_virtual_complete(out, presented);
    apply_size(parent);
    if (!parent->waiting) wlr_output_send_frame(out);
}

bool x12_parent_submit(struct x12_parent *parent, const struct wlr_output_state *state)
{
    if (parent->waiting) return false;
    struct wlr_buffer *buffer = state->buffer;
    void *data;
    uint32_t format;
    size_t stride;
    if (!wlr_buffer_begin_data_ptr_access(buffer, WLR_BUFFER_DATA_PTR_ACCESS_READ,
                                          &data, &format, &stride)) return false;
    pixman_region32_t changed;
    pixman_region32_init_rect(&changed, 0, 0, buffer->width, buffer->height);
    if (state->committed & WLR_OUTPUT_STATE_DAMAGE)
        pixman_region32_intersect(&changed, &changed, &state->damage);
    parent->request_timing = parent->timing && parent->server->presentation_requests;
    parent->host_timing = false;
    bool ok = (format == DRM_FORMAT_XRGB8888 || format == DRM_FORMAT_ARGB8888) &&
        parent->present(parent, data, stride, buffer->width, buffer->height, &changed);
    pixman_region32_fini(&changed);
    wlr_buffer_end_data_ptr_access(buffer);
    parent->waiting = ok;
    return ok;
}

void x12_parent_motion(struct x12_parent *parent, uint32_t time, double x, double y)
{
    /* Both host protocols report coordinates on the unrotated page. */
    struct wlr_output *out = nested(parent)->output;
    if (!out) return;
    struct x12_monitor *monitor = x12_layout_get(&parent->server->layout, out);
    if (!monitor) return;
    struct x12_axes axes = x12_buffer_axes(out->transform);
    if (axes.reverse_x) x = out->width - 1 - x;
    if (axes.reverse_y) y = out->height - 1 - y;
    x12_pointer_absolute(parent->server, parent, time,
                         monitor->x + (axes.swap ? y : x) / out->scale,
                         monitor->y + (axes.swap ? x : y) / out->scale);
    x12_pointer_frame(parent->server);
}

void x12_parent_button(struct x12_parent *parent, uint32_t time, uint32_t button, bool pressed)
{
    if (button >= KEY_CNT || nested(parent)->buttons[button] == pressed) return;
    nested(parent)->buttons[button] = pressed;
    x12_pointer_button(parent->server, time, button, pressed);
    x12_pointer_frame(parent->server);
}

void x12_parent_scroll(struct x12_parent *parent, uint32_t time, unsigned axis,
                       double delta, int discrete, unsigned source)
{
    x12_pointer_axis(parent->server, time, axis, delta, discrete, source, 0);
    x12_pointer_frame(parent->server);
}

static void publish_modifiers(struct wlr_keyboard *kb)
{
    struct xkb_state *state = kb->xkb_state;
    struct wlr_keyboard_modifiers next = {
        .depressed = xkb_state_serialize_mods(state, XKB_STATE_MODS_DEPRESSED),
        .latched = xkb_state_serialize_mods(state, XKB_STATE_MODS_LATCHED),
        .locked = xkb_state_serialize_mods(state, XKB_STATE_MODS_LOCKED),
        .group = xkb_state_serialize_layout(state, XKB_STATE_LAYOUT_EFFECTIVE),
    };
    struct wlr_keyboard_modifiers *old = &kb->modifiers;
    if (next.depressed == old->depressed && next.latched == old->latched &&
        next.locked == old->locked && next.group == old->group) return;
    *old = next;
    wl_signal_emit_mutable(&kb->events.modifiers, kb);
}

void x12_parent_key(struct x12_parent *parent, uint32_t time, uint32_t key, bool pressed)
{
    struct wlr_keyboard *kb = &nested(parent)->keyboard;
    if (key >= KEY_CNT || !kb->xkb_state) return;
    size_t i = 0;
    while (i < kb->num_keycodes && kb->keycodes[i] != key) ++i;
    if (pressed) {
        if (i != kb->num_keycodes || i == WLR_KEYBOARD_KEYS_CAP) return;
        kb->keycodes[kb->num_keycodes++] = key;
    } else {
        if (i == kb->num_keycodes) return;
        kb->keycodes[i] = kb->keycodes[--kb->num_keycodes];
    }

    /* Deliver the key with the previous modifier mask. Wayland hosts send
     * their own mask after the key. A guest keymap owns its XKB state. */
    bool local = !parent->wayland || parent->local_keymap;
    struct wlr_keyboard_key_event event = {
        .time_msec = time, .keycode = key, .state = pressed, .update_state = local,
    };
    wl_signal_emit_mutable(&kb->events.key, &event);
    if (local && xkb_state_update_key(kb->xkb_state, key + 8, pressed ? XKB_KEY_DOWN : XKB_KEY_UP))
        publish_modifiers(kb);
}

void x12_parent_keymap(struct x12_parent *parent, struct xkb_keymap *map)
{
    if (map && !parent->local_keymap) wlr_keyboard_set_keymap(&nested(parent)->keyboard, map);
}

void x12_parent_repeat(struct x12_parent *parent, int32_t rate, int32_t delay)
{
    if (rate >= 0 && delay >= 0)
        wlr_keyboard_set_repeat_info(&nested(parent)->keyboard, rate, delay);
}

void x12_parent_modifiers(struct x12_parent *parent, uint32_t depressed, uint32_t latched,
                          uint32_t locked, uint32_t group)
{
    struct wlr_keyboard *kb = &nested(parent)->keyboard;
    if (parent->local_keymap || !kb->xkb_state) return;
    xkb_state_update_mask(kb->xkb_state, depressed, latched, locked, 0, 0, group);
    publish_modifiers(kb);
}

void x12_parent_release(struct x12_parent *parent, bool keyboard)
{
    struct nested *n = nested(parent);
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    uint32_t time = now.tv_sec * 1000ULL + now.tv_nsec / 1000000;
    if (keyboard) {
        struct wlr_keyboard *kb = &n->keyboard;
        while (kb->num_keycodes)
            x12_parent_key(parent, time, kb->keycodes[kb->num_keycodes - 1], false);
        if (parent->wayland)
            x12_parent_modifiers(parent, 0, 0, kb->modifiers.locked, kb->modifiers.group);
    } else {
        for (unsigned i = 0; i < KEY_CNT; i++)
            if (n->buttons[i]) x12_parent_button(parent, time, i, false);
    }
}

bool x12_parent_start(struct x12_server *server, bool wayland)
{
    static const struct wlr_keyboard_impl keyboard = {.name = "X12 nested keyboard"};
    struct nested *n = calloc(1, sizeof(*n));
    if (!n) return false;
    server->parent = &n->parent;
    n->parent = (struct x12_parent){.server = server, .wayland = wayland,
                                    .width = 1024, .height = 768};
    wlr_keyboard_init(&n->keyboard, &keyboard, keyboard.name);
    x12_parent_repeat(server->parent, 25, 600);
    struct wl_event_loop *loop = wl_display_get_event_loop(server->display);
    if (!(wayland ? x12_parent_open_wayland(server->parent, loop) :
                    x12_parent_open_x11(server->parent, loop))) return false;
    wl_signal_emit_mutable(&server->backend->events.new_input, &n->keyboard.base);
    n->output = x12_virtual_nested(server->backend, server->parent);
    return n->output != NULL;
}

void x12_parent_stop(struct x12_server *server)
{
    if (!server->parent) return;
    struct nested *n = nested(server->parent);
    if (n->parent.source) wl_event_source_remove(n->parent.source);
    if (n->parent.close) n->parent.close(server->parent);
    wlr_keyboard_finish(&n->keyboard);
    if (n->output) wlr_output_destroy(n->output);
    free(n);
    server->parent = NULL;
}
