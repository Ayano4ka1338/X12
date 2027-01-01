#include "frame.h"
#include <assert.h>
#include <stdlib.h>
#include <wlr/types/wlr_buffer.h>
#include <wlr/types/wlr_output.h>

/* Captures may overlap or run on a permanently composited framebuffer.
 * The renderer consults this shared count before trying direct scanout. */
void x12_output_require_composition(struct wlr_output *output)
{
    ++output->attach_render_locks;
}

void x12_output_release_composition(struct wlr_output *output)
{
    assert(output->attach_render_locks > 0);
    --output->attach_render_locks;
}

void x12_output_frame_ready(struct wlr_output *output)
{
    output->frame_pending = false;
    if (output->enabled)
        wl_signal_emit_mutable(&output->events.frame, output);
}

static void dispatch_frame(void *data)
{
    struct wlr_output *output = data;
    output->idle_frame = NULL;
    /* A commit between scheduling and dispatch hands timing back to
     * the backend. Its completion will wake the compositor instead. */
    if (!output->frame_pending) x12_output_frame_ready(output);
}

void x12_output_schedule_frame(struct wlr_output *output)
{
    if (!output->needs_frame) {
        output->needs_frame = true;
        wl_signal_emit_mutable(&output->events.needs_frame, output);
    }
    /* Share the pending callback with scene damage and output teardown. */
    if (!output->frame_pending && !output->idle_frame)
        output->idle_frame = wl_event_loop_add_idle(output->event_loop, dispatch_frame, output);
}

void x12_output_state_init(struct wlr_output_state *state)
{
    *state = (struct wlr_output_state){0};
    pixman_region32_init(&state->damage);
}

void x12_output_state_finish(struct wlr_output_state *state)
{
    /* Mode and layer storage belong to the caller. A state owns its
     * damage region, gamma table and one reader lock on the frame. */
    pixman_region32_fini(&state->damage);
    free(state->gamma_lut);
    if (state->buffer) wlr_buffer_unlock(state->buffer);
}
