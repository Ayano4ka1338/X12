#ifndef X12_MODES_H
#define X12_MODES_H

#include <stdbool.h>
#include <stdint.h>

enum { X12_MODE_LIMIT = 256 };

struct x12_mode {
    uint32_t width, height, refresh; /* mHz */
};

struct x12_modes {
    char name[64];
    unsigned count, current, preferred;
    struct x12_mode items[X12_MODE_LIMIT];
};

static inline bool x12_mode_equal(struct x12_mode a, struct x12_mode b)
{
    return a.width == b.width && a.height == b.height && a.refresh == b.refresh;
}

static inline unsigned x12_mode_add(struct x12_modes *modes, struct x12_mode mode)
{
    for (unsigned i = 0; i < modes->count; i++)
        if (x12_mode_equal(modes->items[i], mode))
            return i;
    if (!mode.width || !mode.height || !mode.refresh || mode.width > UINT16_MAX ||
        mode.height > UINT16_MAX || modes->count == X12_MODE_LIMIT)
        return X12_MODE_LIMIT;
    modes->items[modes->count] = mode;
    return modes->count++;
}

struct x12_server;
struct wlr_output;
struct wlr_output_state;
struct wlr_output_mode;

void x12_mode_state(struct wlr_output_state *state, struct wlr_output_mode *fixed,
                    struct x12_mode timing);
bool x12_commit_timing(struct wlr_output *output, struct x12_mode timing);

void x12_output_modes(struct x12_server *server, struct x12_modes *modes);
bool x12_output_set_mode(struct x12_server *server, struct x12_mode mode);

#endif
