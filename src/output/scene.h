#ifndef X12_OUTPUT_SCENE_H
#define X12_OUTPUT_SCENE_H

#include <stdbool.h>
#include <stdint.h>
struct wlr_scene_output;
struct wlr_box;

bool x12_scene_commit(struct wlr_scene_output *scene);
bool x12_scene_capture(struct wlr_scene_output *scene, uint32_t *pixels,
                       const struct wlr_box *area, const struct wlr_box *part);

#endif
