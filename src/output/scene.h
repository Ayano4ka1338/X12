#ifndef X12_OUTPUT_SCENE_H
#define X12_OUTPUT_SCENE_H

#include <stdbool.h>
#include <stdint.h>
struct wlr_scene_tree;
struct wlr_scene_buffer;
struct x12_pixels *x12_solid_pixel(uint32_t argb);
struct wlr_scene_buffer *x12_scene_fill(struct wlr_scene_tree *parent,
                                        int width, int height, uint32_t argb);

struct wlr_scene_output;
struct wlr_scene_node;
enum x12_stack_position { X12_BELOW, X12_ABOVE };
void x12_scene_stack(struct wlr_scene_node *node, struct wlr_scene_node *sibling,
                     enum x12_stack_position position);
bool x12_scene_origin(const struct wlr_scene_node *node, int *x, int *y);
struct wlr_scene_node *x12_scene_hit(struct wlr_scene_node *node, double x, double y,
                                      double *sx, double *sy);
struct wlr_box;

void x12_scene_damage_all(struct wlr_scene_output *scene);
bool x12_scene_capture_buffer(struct wlr_scene_output *scene, uint32_t *pixels,
                              const struct wlr_box *patch);
bool x12_scene_commit(struct wlr_scene_output *scene);
bool x12_scene_capture(struct wlr_scene_output *scene, uint32_t *pixels,
                       const struct wlr_box *area, const struct wlr_box *part);

#endif
