#define _GNU_SOURCE
#include "parent.h"
#include <X11/Xmd.h>
#include <X11/extensions/presentproto.h>
#include <linux/input-event-codes.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <wayland-server-core.h>
#include <wayland-server-protocol.h>
#include <xcb/shm.h>
#include <xcb/xcbext.h>

struct xhost {
    xcb_connection_t *conn;
    xcb_window_t window;
    xcb_atom_t protocols, delete;
    xcb_gcontext_t gc;
    xcb_pixmap_t pixmap;
    xcb_shm_seg_t segment;
    struct x12_pixels *image;
    uint32_t *mapping;
    int width, height;
    uint8_t depth, present_opcode;
    uint32_t serial;
    bool shm, shared_pixmaps, shared, fresh;
};

static xcb_extension_t present = {PRESENT_NAME, 0};

/* Use the protocol definitions from xorgproto through the XCB wire API. */
static unsigned request(struct xhost *x, unsigned op, void *data, size_t size, bool reply)
{
    xcb_protocol_request_t req = {.count = 1, .ext = &present, .opcode = op, .isvoid = !reply};
    struct iovec vec[3] = {[2] = {data, size}};
    return xcb_send_request(x->conn, reply ? XCB_REQUEST_CHECKED : 0, vec + 2, &req);
}

static xcb_atom_t atom(struct xhost *x, const char *name)
{
    xcb_intern_atom_reply_t *r = xcb_intern_atom_reply(x->conn,
        xcb_intern_atom(x->conn, false, strlen(name), name), NULL);
    if (!r) return XCB_NONE;
    xcb_atom_t result = r->atom;
    free(r);
    return result;
}

static void free_image(struct xhost *x)
{
    if (x->pixmap) xcb_free_pixmap(x->conn, x->pixmap);
    x->pixmap = XCB_NONE;
    x->shared = false;
    if (x->mapping) {
        xcb_shm_detach(x->conn, x->segment);
        x12_parent_drop(x->image);
        x->image = NULL;
        x->mapping = NULL;
    }
}

static bool attach_image(struct xhost *x, int w, int h)
{
    int fd;
    x->image = x12_parent_page(w, h, &fd, &x->mapping);
    if (!x->image) return false;
    x->segment = xcb_generate_id(x->conn);
    /* XCB takes ownership of fd. Remote displays use bounded PutImage rows. */
    xcb_generic_error_t *error = xcb_request_check(x->conn,
        xcb_shm_attach_fd_checked(x->conn, x->segment, fd, !x->shared_pixmaps));
    if (error) {
        free(error);
        x12_parent_drop(x->image);
        x->image = NULL;
        x->mapping = NULL;
        x->shm = false;
        return false;
    }
    return true;
}

static void allocate_image(struct xhost *x, int w, int h)
{
    free_image(x);
    x->width = w;
    x->height = h;
    x->fresh = true;
    x->pixmap = xcb_generate_id(x->conn);
    if (x->shm && attach_image(x, w, h) && x->shared_pixmaps) {
        xcb_generic_error_t *error = xcb_request_check(x->conn,
            xcb_shm_create_pixmap_checked(x->conn, x->pixmap, x->window, w, h,
                                          x->depth, x->segment, 0));
        if (!error) {
            x->shared = true;
            return;
        }
        free(error);
        x->shared_pixmaps = false;
    }
    xcb_create_pixmap(x->conn, x->depth, x->pixmap, x->window, w, h);
}

static struct x12_pixels *acquire(struct x12_parent *parent, int w, int h,
                                   const pixman_region32_t *changed, pixman_region32_t *repaint)
{
    struct xhost *x = parent->transport;
    if (!x->shm) return NULL;
    if (w != x->width || h != x->height || !x12_parent_available(x->image))
        allocate_image(x, w, h);
    if (x->fresh) {
        pixman_region32_union_rect(repaint, repaint, 0, 0, w, h);
    } else pixman_region32_copy(repaint, changed);
    return x->image;
}

static bool show(struct x12_parent *parent, const uint32_t *pixels, size_t stride, int w, int h,
                 const pixman_region32_t *changed)
{
    struct xhost *x = parent->transport;
    if (w != x->width || h != x->height ||
        (pixels != x->mapping && !x12_parent_available(x->image)))
        allocate_image(x, w, h);
    size_t row = (size_t)w * 4;
    if (x->mapping) {
        if (pixels != x->mapping) {
            /* Fallback renderer or initial mode-setting buffer. */
            for (int y = 0; y < h; ++y)
                memcpy((char *)x->mapping + y * row, (const char *)pixels + y * stride, row);
        }
        pixman_box32_t area = x->fresh ? (pixman_box32_t){0, 0, w, h} :
                                      *pixman_region32_extents(changed);
        if (!x->shared && area.x2 > area.x1 && area.y2 > area.y1)
            xcb_shm_put_image(x->conn, x->pixmap, x->gc, w, h, area.x1, area.y1,
                              area.x2 - area.x1, area.y2 - area.y1, area.x1, area.y1,
                              x->depth, XCB_IMAGE_FORMAT_Z_PIXMAP, false, x->segment, 0);
    } else {
        int rows = stride == row ? (xcb_get_setup(x->conn)->maximum_request_length * 4u - 32) / row : 1;
        if (!rows) return false;
        for (int y = 0; y < h; y += rows) {
            int n = h - y < rows ? h - y : rows;
            xcb_put_image(x->conn, XCB_IMAGE_FORMAT_Z_PIXMAP, x->pixmap, x->gc, w, n,
                          0, y, 0, x->depth, row * n, (const uint8_t *)pixels + y * stride);
        }
    }
    x->fresh = false;
    /* Force copy presentation so CompleteNotify also retires our pixmap.
     * The next upload cannot overwrite an image being scanned out. */
    if (x->present_opcode) {
        xPresentPixmapReq req = {.window = x->window, .pixmap = x->pixmap,
            .serial = ++x->serial, .options = PresentOptionCopy};
        request(x, X_PresentPixmap, &req, sizeof(req), false);
    } else {
        xcb_copy_area(x->conn, x->pixmap, x->window, x->gc, 0, 0, 0, 0, w, h);
    }
    return xcb_flush(x->conn) > 0;
}

static void button(struct x12_parent *p, xcb_button_press_event_t *e, bool down)
{
    unsigned b = e->detail;
    if (b >= 4 && b <= 7) {
        int sign = b & 1 ? 1 : -1;
        if (down) x12_parent_scroll(p, e->time, b >= 6, sign * 15, sign * 120,
                                   WL_POINTER_AXIS_SOURCE_WHEEL);
    } else if (b) {
        unsigned code = b == 1 ? BTN_LEFT : b == 2 ? BTN_MIDDLE :
                        b == 3 ? BTN_RIGHT : BTN_SIDE + b - 8;
        x12_parent_button(p, e->time, code, down);
    }
}

static int dispatch(int fd, uint32_t mask, void *data)
{
    (void)fd;
    struct x12_parent *p = data;
    struct xhost *x = p->transport;
    bool completed = false, skipped = false;
    xcb_generic_event_t *event;
    while ((event = xcb_poll_for_event(x->conn))) {
        int type = event->response_type & 127;
        switch (type) {
        case XCB_GE_GENERIC: {
            xPresentCompleteNotify *done = (void *)event;
            if (done->extension == x->present_opcode && done->evtype == PresentCompleteNotify &&
                done->window == x->window && done->serial == x->serial) {
                completed = true;
                skipped = done->mode == PresentCompleteModeSkip;
            }
            break;
        }
        case XCB_NO_EXPOSURE:
            if (!x->present_opcode) completed = true;
            break;
        case XCB_GRAPHICS_EXPOSURE:
            if (!x->present_opcode && !((xcb_graphics_exposure_event_t *)event)->count)
                completed = true;
            break;
        case XCB_EXPOSE:
            if (!((xcb_expose_event_t *)event)->count) x12_parent_repaint(p);
            break;
        case XCB_CONFIGURE_NOTIFY: {
            xcb_configure_notify_event_t *e = (void *)event;
            x12_parent_resize(p, e->width, e->height);
            break;
        }
        case XCB_MOTION_NOTIFY:
        case XCB_ENTER_NOTIFY: {
            xcb_motion_notify_event_t *e = (void *)event;
            x12_parent_motion(p, e->time, e->event_x, e->event_y);
            break;
        }
        case XCB_BUTTON_PRESS:
        case XCB_BUTTON_RELEASE:
            button(p, (void *)event, type == XCB_BUTTON_PRESS);
            break;
        case XCB_KEY_PRESS:
        case XCB_KEY_RELEASE: {
            xcb_key_press_event_t *e = (void *)event;
            if (e->detail >= 8) x12_parent_key(p, e->time, e->detail - 8, type == XCB_KEY_PRESS);
            break;
        }
        case XCB_FOCUS_OUT:
            x12_parent_release(p, true);
            x12_parent_release(p, false);
            break;
        case XCB_CLIENT_MESSAGE: {
            xcb_client_message_event_t *e = (void *)event;
            if (e->type == x->protocols && e->data.data32[0] == x->delete) x12_parent_quit(p);
            break;
        }
        case XCB_DESTROY_NOTIFY: x12_parent_quit(p); break;
        case 0: {
            xcb_generic_error_t *error = (void *)event;
            if (x->present_opcode && error->major_code == x->present_opcode) {
                x->present_opcode = 0;
                completed = true;
                skipped = true;
                x12_parent_repaint(p);
            }
            break;
        }
        }
        free(event);
    }
    if (xcb_connection_has_error(x->conn) || (mask & (WL_EVENT_HANGUP | WL_EVENT_ERROR)))
        x12_parent_quit(p);
    else if (completed) {
        /* Deliver queued input before composing the next frame. */
        x12_parent_frame(p, !skipped);
    }
    return 0;
}

static void finish(struct x12_parent *p)
{
    struct xhost *x = p->transport;
    free_image(x);
    xcb_disconnect(x->conn);
    free(x);
}

bool x12_parent_open_x11(struct x12_parent *p, struct wl_event_loop *loop)
{
    struct xhost *x = calloc(1, sizeof(*x));
    if (!x) return false;
    p->transport = x;
    p->close = finish;
    p->present = show;
    p->acquire = acquire;
    int screen;
    x->conn = xcb_connect(NULL, &screen);
    xcb_connection_t *c = x->conn;
    if (xcb_connection_has_error(c)) return false;
    xcb_screen_iterator_t it = xcb_setup_roots_iterator(xcb_get_setup(c));
    while (it.rem && screen-- > 0) xcb_screen_next(&it);
    if (!it.rem || (it.data->root_depth != 24 && it.data->root_depth != 32)) return false;
    x->depth = it.data->root_depth;
    const xcb_query_extension_reply_t *ext = xcb_get_extension_data(c, &present);
    if (ext && ext->present) {
        xPresentQueryVersionReq version = {.majorVersion = 1};
        void *reply = xcb_wait_for_reply(c, request(x, X_PresentQueryVersion,
                                           &version, sizeof(version), true), NULL);
        if (reply) x->present_opcode = ext->major_opcode;
        free(reply);
    }
    ext = xcb_get_extension_data(c, &xcb_shm_id);
    if (ext && ext->present) {
        xcb_shm_query_version_reply_t *r = xcb_shm_query_version_reply(c, xcb_shm_query_version(c), NULL);
        x->shm = r && (r->major_version > 1 || r->minor_version >= 2);
        x->shared_pixmaps = x->shm && r->shared_pixmaps && r->pixmap_format == XCB_IMAGE_FORMAT_Z_PIXMAP;
        free(r);
    }
    x->window = xcb_generate_id(c);
    x->gc = xcb_generate_id(c);
    x->protocols = atom(x, "WM_PROTOCOLS");
    x->delete = atom(x, "WM_DELETE_WINDOW");
    xcb_pixmap_t blank = xcb_generate_id(c);
    xcb_cursor_t hidden = xcb_generate_id(c);
    xcb_create_pixmap(c, 1, blank, it.data->root, 1, 1);
    xcb_gcontext_t gc = xcb_generate_id(c);
    xcb_create_gc(c, gc, blank, XCB_GC_FOREGROUND, (uint32_t[]){0});
    xcb_poly_fill_rectangle(c, blank, gc, 1, &(xcb_rectangle_t){0,0,1,1});
    xcb_free_gc(c, gc);
    xcb_create_cursor(c, hidden, blank, blank, 0,0,0,0,0,0,0,0);
    xcb_free_pixmap(c, blank);
    uint32_t events = XCB_EVENT_MASK_EXPOSURE | XCB_EVENT_MASK_STRUCTURE_NOTIFY |
        XCB_EVENT_MASK_KEY_PRESS | XCB_EVENT_MASK_KEY_RELEASE | XCB_EVENT_MASK_FOCUS_CHANGE |
        XCB_EVENT_MASK_POINTER_MOTION | XCB_EVENT_MASK_ENTER_WINDOW |
        XCB_EVENT_MASK_BUTTON_PRESS | XCB_EVENT_MASK_BUTTON_RELEASE;
    xcb_create_window(c, x->depth, x->window, it.data->root, 0, 0, p->width, p->height, 0,
        XCB_WINDOW_CLASS_INPUT_OUTPUT, it.data->root_visual, XCB_CW_EVENT_MASK | XCB_CW_CURSOR,
        (uint32_t[]){events, hidden});
    xcb_create_gc(c, x->gc, x->window, 0, NULL);
    xcb_change_property(c, XCB_PROP_MODE_REPLACE, x->window, XCB_ATOM_WM_NAME,
                        XCB_ATOM_STRING, 8, 3, "X12");
    xcb_change_property(c, XCB_PROP_MODE_REPLACE, x->window, XCB_ATOM_WM_CLASS,
                        XCB_ATOM_STRING, 8, 8, "x12\0X12");
    xcb_change_property(c, XCB_PROP_MODE_REPLACE, x->window, x->protocols,
                        XCB_ATOM_ATOM, 32, 1, &x->delete);
    if (x->present_opcode) {
        xPresentSelectInputReq select = {.eid = xcb_generate_id(c), .window = x->window,
                                         .eventMask = PresentCompleteNotifyMask};
        request(x, X_PresentSelectInput, &select, sizeof(select), false);
    }
    xcb_map_window(c, x->window);
    p->source = wl_event_loop_add_fd(loop, xcb_get_file_descriptor(c), WL_EVENT_READABLE, dispatch, p);
    if (p->source) wl_event_source_check(p->source);
    return p->source && xcb_flush(c) > 0;
}
