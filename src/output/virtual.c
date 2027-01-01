#define _POSIX_C_SOURCE 200809L
#include "frame.h"
#include "virtual.h"
#include "modes.h"
#include "parent.h"
#include <stdlib.h>
#include <string.h>
#include "../core/pixels.h"
#include <sys/timerfd.h>
#include <time.h>
#include <unistd.h>
#include <wlr/backend/interface.h>
#include <wlr/interfaces/wlr_output.h>
#include <wlr/types/wlr_buffer.h>

/* Expose the X12 frame clock and memory output through the same interface
 * as a physical connector. Exactly one timer owns the presentation cadence. */
struct memory_backend {
    struct wlr_backend base;
    struct wl_event_loop *loop;
    struct wlr_output *output;
};

struct memory_output {
    struct wlr_output base;
    struct x12_parent *parent;
    struct wl_event_source *timer, *reconfigure;
    int fd;
    uint64_t deadline;
    uint32_t sequence;
    bool pending;
    struct x12_pixels *pages[X12_OUTPUT_PAGES];
    pixman_region32_t stale[X12_OUTPUT_PAGES];
    unsigned latest;
};

/* A fallback render can change pixels without writing either X12 page. */
void x12_virtual_invalidate(struct wlr_output *output)
{
    struct memory_output *out = wl_container_of(output, out, base);
    for (unsigned i = 0; i < X12_OUTPUT_PAGES; ++i) {
        if (!out->pages[i]) continue;
        pixman_region32_reset(&out->stale[i],
            &(pixman_box32_t){0, 0, output->width, output->height});
    }
}

/* A reader may retain a page across a mode change. Drop only the producer
 * reference in that case and let the last reader release the allocation. */
struct x12_pixels *x12_virtual_acquire(struct wlr_output *output,
        const pixman_region32_t *changed, pixman_region32_t *repaint)
{
    struct memory_output *out = wl_container_of(output, out, base);
    int w = output->width, h = output->height;
    if (out->parent && out->parent->acquire) {
        if (out->parent->waiting) return NULL;
        struct x12_pixels *shared = out->parent->acquire(out->parent, w, h, changed, repaint);
        if (shared) {
            x12_virtual_invalidate(output);
            return shared;
        }
    }
    /* The latest page needs only this frame's damage. Prefer any idle
     * page over allocating another one, including after a mode change. */
    unsigned index = X12_OUTPUT_PAGES, vacant = X12_OUTPUT_PAGES;
    for (unsigned i = 0; i < X12_OUTPUT_PAGES; ++i) {
        unsigned slot = (out->latest + X12_OUTPUT_PAGES - i) % X12_OUTPUT_PAGES;
        struct x12_pixels *page = out->pages[slot];
        if (page && (page->buffer.width != w || page->buffer.height != h)) {
            x12_pixels_unref(page);
            out->pages[slot] = NULL;
            page = NULL;
        }
        if (!page) {
            if (vacant == X12_OUTPUT_PAGES) vacant = slot;
        } else if (index == X12_OUTPUT_PAGES && x12_pixels_writable(page)) {
            index = slot;
        }
    }
    if (index == X12_OUTPUT_PAGES) {
        if (vacant == X12_OUTPUT_PAGES) return NULL;
        index = vacant;
        out->pages[index] = x12_pixels_create(w, h);
        if (!out->pages[index]) return NULL;
        pixman_region32_reset(&out->stale[index], &(pixman_box32_t){0, 0, w, h});
    }
    if (!pixman_region32_union(repaint, &out->stale[index], changed)) return NULL;
    for (unsigned i = 0; i < X12_OUTPUT_PAGES; ++i) {
        if (i == index || !out->pages[i]) continue;
        if (!pixman_region32_union(&out->stale[i], &out->stale[i], changed) ||
            pixman_region32_n_rects(&out->stale[i]) > 64)
            pixman_region32_reset(&out->stale[i], &(pixman_box32_t){0, 0, w, h});
    }
    pixman_region32_clear(&out->stale[index]);
    out->latest = index;
    return out->pages[index];
}

static uint64_t now_ns(void)
{
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    return (uint64_t)now.tv_sec * 1000000000 + now.tv_nsec;
}

void x12_virtual_complete(struct wlr_output *output, bool presented)
{
    struct memory_output *out = wl_container_of(output, out, base);
    if (out->pending) {
        struct timespec now;
        clock_gettime(CLOCK_MONOTONIC, &now);
        struct wlr_output_event_present event = {
            .output = output, .commit_seq = out->sequence, .presented = presented,
            .when = presented ? &now : NULL,
            .refresh = out->parent ? 0 : 1000000000000ULL / out->base.refresh,
        };
        out->pending = false;
        wl_signal_emit_mutable(&output->events.present, &event);
    }
}

static int next_frame(int fd, uint32_t mask, void *data)
{
    (void)mask;
    struct memory_output *out = data;
    uint64_t ticks;
    if (read(fd, &ticks, sizeof(ticks)) != sizeof(ticks)) return 0;
    x12_virtual_complete(&out->base, true);
    x12_output_frame_ready(&out->base);
    return 0;
}

static bool check_state(struct wlr_output *output, const struct wlr_output_state *s)
{
    (void)output;
    if (s->tearing_page_flip || (s->committed & ~(WLR_OUTPUT_STATE_BACKEND_OPTIONAL |
            WLR_OUTPUT_STATE_BUFFER | WLR_OUTPUT_STATE_MODE | WLR_OUTPUT_STATE_ENABLED)))
        return false;
    if (s->committed & WLR_OUTPUT_STATE_MODE)
        return s->mode_type == WLR_OUTPUT_STATE_MODE_CUSTOM &&
            s->custom_mode.width > 0 && s->custom_mode.height > 0 &&
            s->custom_mode.refresh > 0 && s->custom_mode.refresh <= 1000000;
    return true;
}

/* A configuration-only commit can leave a virtual output waiting for
 * a frame even though there is no buffer in flight. Resume after the
 * layout has been published, respecting any intervening presentation. */
static void configuration_ready(void *data)
{
    struct memory_output *out = data;
    out->reconfigure = NULL;
    if (out->base.frame_pending && !out->pending && !(out->parent && out->parent->waiting))
        x12_output_frame_ready(&out->base);
}

static bool submit(struct wlr_output *output, const struct wlr_output_state *s)
{
    if (!check_state(output, s)) return false;
    struct memory_output *out = wl_container_of(output, out, base);
    if (!(s->committed & WLR_OUTPUT_STATE_BUFFER) &&
        (out->parent || !(s->committed & WLR_OUTPUT_STATE_MODE))) {
        if (out->reconfigure || out->pending || (out->parent && out->parent->waiting))
            return true;
        struct memory_backend *backend = wl_container_of(output->backend, backend, base);
        out->reconfigure = wl_event_loop_add_idle(backend->loop, configuration_ready, out);
        return out->reconfigure != NULL;
    }
    bool modeset = s->committed & WLR_OUTPUT_STATE_MODE;
    int rate = modeset ? s->custom_mode.refresh : output->refresh;
    if (rate <= 0) return false;
    if (out->parent) {
        out->parent->sequence = output->commit_seq + 1;
        if ((s->committed & WLR_OUTPUT_STATE_BUFFER) &&
            !x12_parent_submit(out->parent, s)) return false;
    } else {
        uint64_t period = 1000000000000ULL / rate;
        uint64_t now = now_ns();
        uint64_t next = (modeset || !out->deadline ? now : out->deadline) + period;
        if (next <= now) next += ((now - next) / period + 1) * period;
        struct itimerspec timer = {.it_value = {next / 1000000000, next % 1000000000}};
        if (timerfd_settime(out->fd, TFD_TIMER_ABSTIME, &timer, NULL) < 0) return false;
        out->deadline = next;
    }
    if (s->committed & WLR_OUTPUT_STATE_BUFFER) {
        x12_virtual_complete(output, false);
        out->sequence = output->commit_seq + 1;
        out->pending = !out->parent || !out->parent->host_timing;
    }
    return true;
}

static void destroy_output(struct wlr_output *output)
{
    struct memory_output *out = wl_container_of(output, out, base);
    struct memory_backend *backend = wl_container_of(output->backend, backend, base);
    backend->output = NULL;
    for (unsigned i = 0; i < X12_OUTPUT_PAGES; i++) {
        if (out->pages[i]) x12_pixels_unref(out->pages[i]);
        pixman_region32_fini(&out->stale[i]);
    }
    if (out->reconfigure) wl_event_source_remove(out->reconfigure);
    if (out->timer) {
        wl_event_source_remove(out->timer);
        close(out->fd);
    }
    free(out);
}

static const struct wlr_output_impl output_impl = {
    .test = check_state, .commit = submit, .destroy = destroy_output,
};

bool x12_is_virtual(const struct wlr_output *output)
{
    return output->impl == &output_impl;
}

static void destroy_backend(struct wlr_backend *base)
{
    struct memory_backend *backend = wl_container_of(base, backend, base);
    if (backend->output) wlr_output_destroy(backend->output);
    wl_signal_emit_mutable(&base->events.destroy, base);
    free(backend);
}

static uint32_t buffer_caps(struct wlr_backend *backend)
{
    (void)backend;
    return WLR_BUFFER_CAP_DATA_PTR | WLR_BUFFER_CAP_SHM;
}

static const struct wlr_backend_impl backend_impl = {
    .destroy = destroy_backend, .get_buffer_caps = buffer_caps,
};

struct wlr_backend *x12_virtual_create(struct wl_event_loop *loop)
{
    struct memory_backend *backend = calloc(1, sizeof(*backend));
    if (!backend) return NULL;
    backend->loop = loop;
    backend->base.impl = &backend_impl;
    wl_signal_init(&backend->base.events.destroy);
    wl_signal_init(&backend->base.events.new_input);
    wl_signal_init(&backend->base.events.new_output);
    return &backend->base;
}

static struct wlr_output *add_output(struct wlr_backend *base, int width, int height,
                                     struct x12_parent *parent)
{
    struct memory_backend *backend = wl_container_of(base, backend, base);
    if (backend->output || width <= 0 || height <= 0) return NULL;
    struct memory_output *out = calloc(1, sizeof(*out));
    if (!out) return NULL;
    out->parent = parent;
    if (!parent) {
        out->fd = timerfd_create(CLOCK_MONOTONIC, TFD_NONBLOCK | TFD_CLOEXEC);
        if (out->fd >= 0)
            out->timer = wl_event_loop_add_fd(backend->loop, out->fd, WL_EVENT_READABLE, next_frame, out);
        if (!out->timer) {
            if (out->fd >= 0) close(out->fd);
            free(out);
            return NULL;
        }
    }
    for (unsigned i = 0; i < X12_OUTPUT_PAGES; ++i) pixman_region32_init(&out->stale[i]);
    struct wlr_output_state initial;
    x12_output_state_init(&initial);
    x12_mode_state(&initial, NULL, (struct x12_mode){width, height, 60000});
    initial.committed |= WLR_OUTPUT_STATE_ENABLED;
    initial.enabled = true;
    wlr_output_init(&out->base, base, &output_impl, backend->loop, &initial);
    x12_output_state_finish(&initial);
    /* Set immutable metadata before publishing the connector. The
     * output lifecycle owns both strings from this point on. */
    out->base.name = strdup(!parent ? "HEADLESS-1" : parent->wayland ? "WL-1" : "X11-1");
    out->base.description = strdup("X12 virtual display");
    if (!out->base.name || !out->base.description) {
        wlr_output_destroy(&out->base);
        return NULL;
    }
    backend->output = &out->base;
    wl_signal_emit_mutable(&base->events.new_output, backend->output);
    if (backend->output) x12_output_schedule_frame(backend->output);
    return backend->output;
}

struct wlr_output *x12_virtual_add(struct wlr_backend *backend, int width, int height)
{
    return add_output(backend, width, height, NULL);
}

struct wlr_output *x12_virtual_nested(struct wlr_backend *backend, struct x12_parent *parent)
{
    return add_output(backend, parent->width, parent->height, parent);
}
