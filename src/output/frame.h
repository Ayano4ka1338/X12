#ifndef X12_OUTPUT_FRAME_H
#define X12_OUTPUT_FRAME_H

struct wlr_output;
struct wlr_output_state;

void x12_output_require_composition(struct wlr_output *output);
void x12_output_release_composition(struct wlr_output *output);
void x12_output_schedule_frame(struct wlr_output *output);
void x12_output_frame_ready(struct wlr_output *output);
void x12_output_state_init(struct wlr_output_state *state);
void x12_output_state_finish(struct wlr_output_state *state);

#endif
