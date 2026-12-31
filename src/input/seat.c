#include "seat.h"

/* Initial bindings and shell grabs can also issue events. Keep one
 * history per seat client so those paths see the same serials as X12. */
uint32_t x12_seat_next_serial(struct wlr_seat_client *client)
{
    uint32_t serial = wl_display_next_serial(client->seat->display);
    struct wlr_serial_ringset *history = &client->serials;
    if (history->count && serial == history->data[history->end].max_incl + 1u) {
        history->data[history->end].max_incl = serial;
        return serial;
    }

    history->end = history->count ? (history->end + 1) % WLR_SERIAL_RINGSET_SIZE : 0;
    history->data[history->end] = (struct wlr_serial_range){
        .min_incl = serial, .max_incl = serial,
    };
    if (history->count < WLR_SERIAL_RINGSET_SIZE) ++history->count;
    return serial;
}

bool x12_seat_valid_serial(const struct wlr_seat_client *client, uint32_t serial)
{
    uint32_t now = wl_display_get_serial(client->seat->display);
    if (now - serial > INT32_MAX) return false;

    /* Compare unsigned distances so a run may span UINT32_MAX and zero.
     * Stop at the first run preceding the request. A gap is a known miss. */
    const struct wlr_serial_ringset *history = &client->serials;
    int index = history->end;
    for (int i = 0; i < history->count; ++i) {
        const struct wlr_serial_range *run = &history->data[index];
        if (serial - run->min_incl <= run->max_incl - run->min_incl) return true;
        if (now - serial < now - run->max_incl) return false;
        index = index ? index - 1 : WLR_SERIAL_RINGSET_SIZE - 1;
    }
    /* Older events may have been evicted. Preserve delayed requests
     * only once the seat's entire history has filled up. */
    return history->count == WLR_SERIAL_RINGSET_SIZE;
}
