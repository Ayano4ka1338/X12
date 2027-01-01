#define _GNU_SOURCE
#include "fbdev.h"
#include "frame.h"
#include "../core/pixels.h"
#include "damage.h"
#include "nvidia.h"
#include "virtual.h"
#include "modes.h"
#include "../server/server.h"
#include <drm_fourcc.h>
#include <fcntl.h>
#include <errno.h>
#include <limits.h>
#include <linux/fb.h>
#include <linux/kd.h>
#include <stdint.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/eventfd.h>
#include <linux/vt.h>
#include <sys/mman.h>
#include <unistd.h>
#include <wlr/backend/libinput.h>
#include <wlr/backend/multi.h>
#include <wlr/backend/session.h>
#include <wlr/types/wlr_buffer.h>
#include <wlr/types/wlr_output.h>
#include <wlr/util/log.h>

/* The compositor owns these links. Only the worker initializes an import
 * while it holds a reference to the page. The mapping dies with the page
 * or after the worker joins on a mode/VT change. */
struct page_import {
    struct wl_listener destroy;
    struct x12_pixels *page;
    struct x12_nvidia *nv;
    struct x12_upload *upload;
    bool attempted;
};

struct x12_fbdev {
    struct x12_server *server;
    struct x12_nvidia *nv;
    struct x12_modes modes;
    struct wlr_output *output;
    int error_fd;
    struct wl_event_source *error_source, *resume_timer;
    bool nvidia, failed;
    struct wlr_backend *headless;
    struct fb_fix_screeninfo fixed;
    struct fb_var_screeninfo mode;
    void *mapping;
    pixman_image_t *image;
    pixman_image_t *back_image;
    uint32_t *shadow;
    pixman_image_t *pending_frame, *worker_frame;
    struct x12_pixels *pending_page, *worker_page;
    /* Composed pages stay allocated while a fullscreen drawable cycles
     * through its own pages. Keep room for both sets across transitions. */
    struct page_import imports[2 * X12_OUTPUT_PAGES], *pending_import;
    bool reading_page;
    pixman_region32_t pending_damage, worker_damage;
    pthread_mutex_t lock;
    pthread_cond_t ready;
    pthread_t worker;
    uint64_t session_generation;
    bool active, pending, stopping, worker_started;
    struct wl_listener commit, destroy, session_active;
    int fd, console_fd;
    int console_mode;
    bool graphics_mode, no_vsync, back_visible, shadow_valid;
};

static bool field(struct fb_bitfield channel, unsigned offset, unsigned length)
{
    return channel.offset == offset && channel.length == length && !channel.msb_right;
}

static pixman_format_code_t framebuffer_format(const struct fb_var_screeninfo *mode)
{
    if (mode->bits_per_pixel == 32 && field(mode->green, 8, 8)) {
        if (field(mode->red, 16, 8) && field(mode->blue, 0, 8))
            return PIXMAN_x8r8g8b8;
        if (field(mode->red, 0, 8) && field(mode->blue, 16, 8))
            return PIXMAN_x8b8g8r8;
    }
    if (mode->bits_per_pixel == 16 && field(mode->red, 11, 5) &&
            field(mode->green, 5, 6) && field(mode->blue, 0, 5))
        return PIXMAN_r5g6b5;
    return 0;
}

static void copy_frame(struct x12_fbdev *fbdev, pixman_image_t *source)
{
    int width = pixman_image_get_width(source), height = pixman_image_get_height(source);
    const uint32_t *pixels = pixman_image_get_data(source);
    if (!fbdev->shadow_valid || !fbdev->shadow) {
        pixman_image_composite32(PIXMAN_OP_SRC, source, NULL, fbdev->image,
            0, 0, 0, 0, 0, 0, width, height);
        if (fbdev->shadow)
            memcpy(fbdev->shadow, pixels, (size_t)width * height * sizeof(*pixels));
        fbdev->shadow_valid = true;
        return;
    }

    /* A newer snapshot can replace queued frames, so compare with what was
     * actually presented. Reading back the EFI framebuffer is expensive. */
    for (int y = 0; y < height; y += 16) {
        int rows = height - y < 16 ? height - y : 16;
        for (int x = 0; x < width; x += 64) {
            int columns = width - x < 64 ? width - x : 64;
            size_t bytes = (size_t)columns * sizeof(*pixels);
            bool changed = false;
            for (int row = y; row < y + rows; ++row) {
                size_t offset = (size_t)row * width + x;
                if (memcmp(pixels + offset, fbdev->shadow + offset, bytes) != 0) {
                    memcpy(fbdev->shadow + offset, pixels + offset, bytes);
                    changed = true;
                }
            }
            if (changed)
                pixman_image_composite32(PIXMAN_OP_SRC, source, NULL, fbdev->image,
                    x, y, 0, 0, x, y, columns, rows);
        }
    }
}

static bool frame_is_current(struct x12_fbdev *fbdev, uint64_t generation)
{
    pthread_mutex_lock(&fbdev->lock);
    bool current = fbdev->active && !fbdev->stopping &&
        fbdev->session_generation == generation;
    pthread_mutex_unlock(&fbdev->lock);
    return current;
}

static void wait_vblank(struct x12_fbdev *fbdev)
{
    if (fbdev->no_vsync) return;
    uint32_t crtc = 0;
    int result;
    do {
        result = ioctl(fbdev->fd, FBIO_WAITFORVSYNC, &crtc);
    } while (result < 0 && errno == EINTR);
    if (result < 0) {
        fbdev->no_vsync = true;
        wlr_log_errno(WLR_INFO, "%s", "Framebuffer vertical sync unavailable");
    }
}

static void drop_import(struct wl_listener *listener, void *data)
{
    (void)data;
    struct page_import *entry = wl_container_of(listener, entry, destroy);
    wl_list_remove(&entry->destroy.link);
    x12_nvidia_unimport(entry->nv, entry->upload);
    *entry = (struct page_import){0};
}

static struct page_import *page_import(struct x12_fbdev *fbdev, struct x12_pixels *page)
{
    if (!page || !page->private_mapping) return NULL;
    struct page_import *slot = NULL;
    for (size_t i = 0; i < sizeof(fbdev->imports) / sizeof(fbdev->imports[0]); ++i) {
        struct page_import *entry = &fbdev->imports[i];
        if (entry->page == page) return entry;
        if (!entry->page) slot = entry;
    }
    if (!slot) return NULL;
    slot->nv = fbdev->nv;
    slot->page = page;
    slot->destroy.notify = drop_import;
    wl_signal_add(&page->buffer.events.destroy, &slot->destroy);
    /* Only pay the import cost for pages that are actually reused. */
    return NULL;
}

static void present_frame(struct x12_fbdev *fbdev, uint64_t generation,
                          const pixman_region32_t *upload, struct page_import *entry)
{
    pixman_image_t *source = fbdev->worker_frame;
    if (!frame_is_current(fbdev, generation))
        return;
    if (fbdev->nvidia) {
        const struct x12_pixels *page = fbdev->worker_page;
        const void *data = page ? page->data : pixman_image_get_data(source);
        size_t stride = page ? (size_t)page->buffer.width * 4 : (size_t)pixman_image_get_stride(source);
        if (entry && !entry->attempted) {
            entry->attempted = true;
            entry->upload = x12_nvidia_import(fbdev->nv, page->data, stride * page->buffer.height);
        }
        /* A timeout must not lose the last frame of an idle desktop.
         * Keep the page pinned across retries. Prefer a newer complete
         * snapshot when one arrived while waiting for the swapchain. */
        for (;;) {
            enum x12_present_result result = x12_nvidia_present(fbdev->nv,
                data, stride, upload, entry ? entry->upload : NULL);
            if (result == X12_PRESENT_FAILED) eventfd_write(fbdev->error_fd, 1);
            if (result != X12_PRESENT_BUSY) break;
            pthread_mutex_lock(&fbdev->lock);
            bool retry = !fbdev->pending && !fbdev->stopping && fbdev->active &&
                         generation == fbdev->session_generation;
            pthread_mutex_unlock(&fbdev->lock);
            if (!retry) break;
            upload = NULL;
        }
        return;
    }
    if (fbdev->back_image) {
        pixman_image_t *target = fbdev->back_visible ? fbdev->image : fbdev->back_image;
        pixman_image_composite32(PIXMAN_OP_SRC, source, NULL, target,
            0, 0, 0, 0, 0, 0, fbdev->mode.xres, fbdev->mode.yres);
        struct fb_var_screeninfo pan = fbdev->mode;
        pan.yoffset = fbdev->back_visible ? 0 : pan.yres;
        pan.activate = FB_ACTIVATE_VBL;
        if (!frame_is_current(fbdev, generation))
            return;
        if (ioctl(fbdev->fd, FBIOPAN_DISPLAY, &pan) == 0) {
            fbdev->back_visible = !fbdev->back_visible;
            /* PAN_DISPLAY can return before the old front page is free. */
            wait_vblank(fbdev);
            return;
        }
        wlr_log_errno(WLR_INFO, "%s", "Framebuffer page flip unavailable");
        if (fbdev->back_visible) {
            pixman_image_t *front = fbdev->back_image;
            fbdev->back_image = fbdev->image;
            fbdev->image = front;
        }
        pixman_image_unref(fbdev->back_image);
        fbdev->back_image = NULL;
        fbdev->shadow_valid = false;
    }
    wait_vblank(fbdev);
    if (frame_is_current(fbdev, generation))
        copy_frame(fbdev, source);
}

static void *present_frames(void *data)
{
    struct x12_fbdev *fbdev = data;
    uint64_t previous_generation = 0;
    pthread_mutex_lock(&fbdev->lock);
    while (!fbdev->stopping) {
        if (!fbdev->pending) {
            pthread_cond_wait(&fbdev->ready, &fbdev->lock);
            continue;
        }
        /* Only the compositor thread changes reference counts. Return
         * the previous page through the vacant pending slot. */
        struct x12_pixels *old = fbdev->worker_page;
        fbdev->worker_page = fbdev->pending_page;
        fbdev->pending_page = old;
        fbdev->reading_page = fbdev->worker_page != NULL;
        pixman_region32_t upload;
        pixman_region32_init(&upload);
        if (fbdev->nvidia) {
            /* Accumulate all changes since the last staging upload, even
             * when a newer frame replaces a queued frame. */
            upload = fbdev->pending_damage;
            pixman_region32_init(&fbdev->pending_damage);
        } else {
            pixman_region32_t damage = fbdev->pending_damage;
            fbdev->pending_damage = fbdev->worker_damage;
            fbdev->worker_damage = damage;
        }
        pixman_image_t *next = fbdev->pending_frame;
        fbdev->pending_frame = fbdev->worker_frame;
        fbdev->worker_frame = next;
        struct page_import *entry = fbdev->pending_import;
        fbdev->pending_import = NULL;
        fbdev->pending = false;
        uint64_t generation = fbdev->session_generation;
        pthread_mutex_unlock(&fbdev->lock);

        if (generation != previous_generation)
            fbdev->shadow_valid = false;
        previous_generation = generation;
        present_frame(fbdev, generation, &upload, entry);
        pixman_region32_fini(&upload);

        pthread_mutex_lock(&fbdev->lock);
        fbdev->reading_page = false;
    }
    pthread_mutex_unlock(&fbdev->lock);
    return NULL;
}

static void set_active(struct x12_fbdev *fbdev, bool active)
{
    pthread_mutex_lock(&fbdev->lock);
    fbdev->active = active;
    fbdev->pending = false;
    fbdev->session_generation++;
    pthread_mutex_unlock(&fbdev->lock);
}

bool x12_fbdev_failed(const struct x12_fbdev *fbdev)
{
    return fbdev && fbdev->failed;
}

static void display_failed(struct x12_fbdev *fbdev)
{
    wlr_log(WLR_ERROR, "%s", "NVIDIA direct display lost or unavailable");
    fbdev->failed = true;
    wl_display_terminate(fbdev->server->display);
}

static bool start_presenter(struct x12_fbdev *fbdev);

void x12_fbdev_recycle(struct x12_fbdev *fbdev)
{
    if (!fbdev || !fbdev->nvidia || !fbdev->worker_started) return;
    pthread_mutex_lock(&fbdev->lock);
    struct x12_pixels *done = fbdev->reading_page ? NULL : fbdev->worker_page;
    struct x12_pixels *old = fbdev->pending ? NULL : fbdev->pending_page;
    if (done) fbdev->worker_page = NULL;
    if (old) fbdev->pending_page = NULL;
    pthread_mutex_unlock(&fbdev->lock);
    if (done) x12_pixels_unref(done);
    if (old) x12_pixels_unref(old);
}

static void stop_presenter(struct x12_fbdev *fbdev)
{
    if (fbdev->worker_started) {
        pthread_mutex_lock(&fbdev->lock);
        fbdev->stopping = true;
        pthread_cond_signal(&fbdev->ready);
        pthread_mutex_unlock(&fbdev->lock);
        pthread_join(fbdev->worker, NULL);
        pixman_region32_fini(&fbdev->pending_damage);
        pixman_region32_fini(&fbdev->worker_damage);
        pthread_cond_destroy(&fbdev->ready);
        pthread_mutex_destroy(&fbdev->lock);
    }
    fbdev->pending_import = NULL;
    for (size_t i = 0; i < sizeof(fbdev->imports) / sizeof(fbdev->imports[0]); ++i)
        if (fbdev->imports[i].page) drop_import(&fbdev->imports[i].destroy, NULL);
    if (fbdev->pending_page) x12_pixels_unref(fbdev->pending_page);
    if (fbdev->worker_page) x12_pixels_unref(fbdev->worker_page);
    fbdev->pending_page = fbdev->worker_page = NULL;
    if (fbdev->pending_frame)
        pixman_image_unref(fbdev->pending_frame);
    if (fbdev->worker_frame)
        pixman_image_unref(fbdev->worker_frame);
    fbdev->pending_frame = fbdev->worker_frame = NULL;
    fbdev->worker_started = fbdev->pending = fbdev->stopping = false;
}

static int presentation_error(int fd, uint32_t mask, void *data)
{
    (void)mask;
    struct x12_fbdev *fbdev = data;
    eventfd_t errors;
    if (eventfd_read(fd, &errors) == 0 && fbdev->nv && fbdev->server->session->active)
        display_failed(fbdev);
    return 0;
}

static void release_display(struct x12_fbdev *fbdev)
{
    if (fbdev->nvidia) {
        stop_presenter(fbdev);
        x12_nvidia_close(fbdev->nv);
        fbdev->nv = NULL;
        eventfd_t errors;
        eventfd_read(fbdev->error_fd, &errors);
    } else if (fbdev->worker_started) {
        set_active(fbdev, false);
    }
}

static bool open_display(struct x12_fbdev *fbdev)
{
    fbdev->nv = x12_nvidia_open(false, &fbdev->modes);
    if (!fbdev->nv)
        return false;
    struct x12_mode mode = fbdev->modes.items[fbdev->modes.current];
    fbdev->mode.xres = mode.width;
    fbdev->mode.yres = mode.height;
    if (start_presenter(fbdev))
        return true;
    release_display(fbdev);
    return false;
}

static int resume_display(void *data)
{
    struct x12_fbdev *fbdev = data;
    struct wlr_session *session = fbdev->server->session;
    struct vt_stat state;
    if (!fbdev->output || !session->active || fbdev->nv)
        return 0;
    if (session->vtnr && (ioctl(fbdev->console_fd, VT_GETSTATE, &state) < 0 ||
                          state.v_active != session->vtnr)) {
        wl_event_source_timer_update(fbdev->resume_timer, 100);
        return 0;
    }
    if (!open_display(fbdev))
        display_failed(fbdev);
    else
        x12_output_repaint(fbdev->output);
    return 0;
}

static void session_active(struct wl_listener *listener, void *data)
{
    (void)data;
    struct x12_fbdev *fbdev = wl_container_of(listener, fbdev, session_active);
    if (!fbdev->server->session->active)
        release_display(fbdev);
    else if (fbdev->nvidia)
        resume_display(fbdev);
    else
        set_active(fbdev, true);
}

bool x12_change_vt(struct x12_server *server, unsigned vt)
{
    if (vt == server->session->vtnr)
        return true;
    struct x12_fbdev *fbdev = server->direct;
    /* logind may notify us only after Xorg has tried to reacquire the monitor. */
    if (fbdev && fbdev->nvidia) {
        wlr_log(WLR_INFO, "Releasing NVIDIA display before switching to VT %u", vt);
        release_display(fbdev);
        /* Recover if the switch is refused or no seat notification arrives. */
        wl_event_source_timer_update(fbdev->resume_timer, 500);
    }
    return wlr_session_change_vt(server->session, vt);
}

const struct x12_modes *x12_fbdev_modes(struct x12_fbdev *fbdev)
{
    return &fbdev->modes;
}

static bool commit_mode(struct x12_fbdev *fbdev)
{
    struct x12_mode mode = fbdev->modes.items[fbdev->modes.current];
    return x12_commit_timing(fbdev->output, mode);
}

bool x12_fbdev_set_mode(struct x12_fbdev *fbdev, struct x12_mode mode)
{
    if (!fbdev->nv || !fbdev->server->session->active)
        return false;
    struct x12_modes *list = &fbdev->modes;
    unsigned previous = list->current;
    for (unsigned i = 0; i < list->count; i++) {
        if (!x12_mode_equal(list->items[i], mode))
            continue;
        if (previous == i)
            return true;
        release_display(fbdev);
        list->current = i;
        if (open_display(fbdev) && commit_mode(fbdev))
            return true;
        release_display(fbdev);
        list->current = previous;
        if (!open_display(fbdev) || !commit_mode(fbdev))
            display_failed(fbdev);
        return false;
    }
    return false;
}

static void commit(struct wl_listener *listener, void *data)
{
    struct x12_fbdev *fbdev = wl_container_of(listener, fbdev, commit);
    struct wlr_output_event_commit *event = data;
    if (!fbdev->worker_started || !fbdev->server->session->active || !(event->state->committed & WLR_OUTPUT_STATE_BUFFER))
        return;
    struct wlr_buffer *buffer = event->state->buffer;
    struct x12_pixel_map map;
    if (!x12_pixels_read(buffer, &map)) return;
    size_t row_bytes = (size_t)fbdev->mode.xres * sizeof(uint32_t);
    if ((map.format == DRM_FORMAT_XRGB8888 || map.format == DRM_FORMAT_ARGB8888) &&
            buffer->width == (int)fbdev->mode.xres && buffer->height == (int)fbdev->mode.yres) {
        /* X12 pages stay immutable until the presenter returns them.
         * Foreign buffers must be copied before their mapping expires. */
        struct x12_pixels *page = fbdev->nvidia ? x12_pixels_retain_buffer(buffer) : NULL;
        pthread_mutex_lock(&fbdev->lock);
        uint8_t *target = (uint8_t *)pixman_image_get_data(fbdev->pending_frame);
        /* Each snapshot may skip different commits while presentation blocks. */
        pixman_region32_t *regions[] = {&fbdev->pending_damage, &fbdev->worker_damage};
        for (unsigned i = 0; i < (fbdev->nvidia ? 1u : 2u); ++i) {
            if (event->state->committed & WLR_OUTPUT_STATE_DAMAGE) {
                pixman_region32_union(regions[i], regions[i], &event->state->damage);
                pixman_region32_intersect_rect(regions[i], regions[i], 0, 0,
                                               buffer->width, buffer->height);
            } else {
                pixman_region32_union_rect(regions[i], regions[i], 0, 0,
                                           buffer->width, buffer->height);
            }
        }
        struct x12_pixels *old = fbdev->pending_page;
        fbdev->pending_page = page;
        fbdev->pending_import = page_import(fbdev, page);
        if (!fbdev->nvidia) {
            x12_copy_damage(target, row_bytes, map.data, map.stride, &fbdev->pending_damage);
            pixman_region32_clear(&fbdev->pending_damage);
        } else if (!page) {
            for (int y = 0; y < buffer->height; y++)
                memcpy(target + y * row_bytes, (const uint8_t *)map.data + y * map.stride, row_bytes);
        }
        fbdev->pending = true;
        pthread_cond_signal(&fbdev->ready);
        pthread_mutex_unlock(&fbdev->lock);
        if (old) x12_pixels_unref(old);
    }
    x12_pixels_end(buffer);
}

static bool start_presenter(struct x12_fbdev *fbdev)
{
    int width = fbdev->mode.xres, height = fbdev->mode.yres;
    fbdev->pending_frame = pixman_image_create_bits(PIXMAN_x8r8g8b8, width, height, NULL, 0);
    fbdev->worker_frame = pixman_image_create_bits(PIXMAN_x8r8g8b8, width, height, NULL, 0);
    if (!fbdev->pending_frame || !fbdev->worker_frame)
        return false;
    if (pthread_mutex_init(&fbdev->lock, NULL) != 0)
        return false;
    if (pthread_cond_init(&fbdev->ready, NULL) != 0) {
        pthread_mutex_destroy(&fbdev->lock);
        return false;
    }
    fbdev->active = true;
    if (pthread_create(&fbdev->worker, NULL, present_frames, fbdev) != 0) {
        pthread_cond_destroy(&fbdev->ready);
        pthread_mutex_destroy(&fbdev->lock);
        return false;
    }
    pixman_region32_init_rect(&fbdev->pending_damage, 0, 0, width, height);
    pixman_region32_init_rect(&fbdev->worker_damage, 0, 0, width, height);
    fbdev->worker_started = true;
    return true;
}

static void output_destroy(struct wl_listener *listener, void *data)
{
    (void)data;
    struct x12_fbdev *fbdev = wl_container_of(listener, fbdev, destroy);
    release_display(fbdev);
    fbdev->output = NULL;
    wl_list_remove(&fbdev->commit.link);
    wl_list_remove(&fbdev->destroy.link);
    wl_list_remove(&fbdev->session_active.link);
}

void x12_fbdev_destroy(struct x12_fbdev *fbdev)
{
    if (!fbdev)
        return;
    stop_presenter(fbdev);
    if (fbdev->resume_timer)
        wl_event_source_remove(fbdev->resume_timer);
    if (fbdev->error_source)
        wl_event_source_remove(fbdev->error_source);
    if (fbdev->error_fd >= 0)
        close(fbdev->error_fd);
    if (fbdev->back_visible) {
        struct fb_var_screeninfo pan = fbdev->mode;
        ioctl(fbdev->fd, FBIOPAN_DISPLAY, &pan);
    }
    x12_nvidia_close(fbdev->nv);
    if (fbdev->graphics_mode)
        ioctl(fbdev->console_fd, KDSETMODE, fbdev->console_mode);
    if (fbdev->console_fd >= 0)
        close(fbdev->console_fd);
    if (fbdev->image)
        pixman_image_unref(fbdev->image);
    if (fbdev->back_image)
        pixman_image_unref(fbdev->back_image);
    free(fbdev->shadow);
    if (fbdev->mapping != MAP_FAILED)
        munmap(fbdev->mapping, fbdev->fixed.smem_len);
    if (fbdev->fd >= 0)
        close(fbdev->fd);
    free(fbdev);
}

static bool open_framebuffer(struct x12_fbdev *fbdev)
{
    int fd = open("/dev/fb0", O_RDWR | O_CLOEXEC);
    if (fd < 0) {
        wlr_log_errno(WLR_ERROR, "%s", "Could not open /dev/fb0");
        return false;
    }
    fbdev->fd = fd;
    if (ioctl(fd, FBIOGET_FSCREENINFO, &fbdev->fixed) < 0 ||
            ioctl(fd, FBIOGET_VSCREENINFO, &fbdev->mode) < 0) {
        wlr_log_errno(WLR_ERROR, "%s", "Could not query /dev/fb0");
        return false;
    }
    const struct fb_var_screeninfo *mode = &fbdev->mode;
    const struct fb_fix_screeninfo *fixed = &fbdev->fixed;
    unsigned bytes = mode->bits_per_pixel / 8;
    uint64_t start = (uint64_t)mode->yoffset * fixed->line_length + (uint64_t)mode->xoffset * bytes;
    uint64_t row_end = ((uint64_t)mode->xoffset + mode->xres) * bytes;
    pixman_format_code_t format = framebuffer_format(mode);
    if (!format || fixed->type != FB_TYPE_PACKED_PIXELS ||
            fixed->visual != FB_VISUAL_TRUECOLOR || mode->nonstd || mode->grayscale ||
            !mode->xres || !mode->yres || mode->xres > INT_MAX || mode->yres > INT_MAX ||
            fixed->line_length > INT_MAX || fixed->line_length % 4 || start % 4 ||
            row_end > fixed->line_length ||
            start + (uint64_t)(mode->yres - 1) * fixed->line_length +
                (uint64_t)mode->xres * bytes > fixed->smem_len) {
        wlr_log(WLR_ERROR, "%s", "Unsupported framebuffer format or layout on /dev/fb0");
        return false;
    }
    fbdev->mapping = mmap(NULL, fixed->smem_len, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (fbdev->mapping == MAP_FAILED) {
        wlr_log_errno(WLR_ERROR, "%s", "Could not map /dev/fb0");
        return false;
    }
    fbdev->image = pixman_image_create_bits(format, mode->xres, mode->yres,
        (uint32_t *)((uint8_t *)fbdev->mapping + start), fixed->line_length);
    if (!fbdev->image)
        return false;
    fbdev->shadow = calloc((size_t)mode->xres * mode->yres, sizeof(*fbdev->shadow));
    uint64_t page_size = (uint64_t)mode->yres * fixed->line_length;
    if (!mode->yoffset && fixed->ypanstep && mode->yres % fixed->ypanstep == 0 &&
            mode->yres <= mode->yres_virtual / 2 && page_size <= fixed->smem_len / 2)
        fbdev->back_image = pixman_image_create_bits(format, mode->xres, mode->yres,
            (uint32_t *)((uint8_t *)fbdev->mapping + start + page_size), fixed->line_length);

    return true;
}

struct x12_fbdev *x12_fbdev_create(struct x12_server *server, struct wl_event_loop *loop,
                                   bool nvidia)
{
    struct x12_fbdev *fbdev = calloc(1, sizeof(*fbdev));
    if (!fbdev)
        return NULL;
    fbdev->server = server;
    fbdev->nvidia = nvidia;
    fbdev->error_fd = fbdev->fd = fbdev->console_fd = -1;
    fbdev->mapping = MAP_FAILED;
    if (!nvidia && !open_framebuffer(fbdev))
        goto fail;
    server->session = wlr_session_create(loop);
    if (!server->session)
        goto fail;
    struct wlr_backend *multi = wlr_multi_backend_create(loop);
    if (!multi)
        goto fail;
    fbdev->headless = x12_virtual_create(loop);
    if (!fbdev->headless || !wlr_multi_backend_add(multi, fbdev->headless)) {
        if (fbdev->headless)
            wlr_backend_destroy(fbdev->headless);
        wlr_backend_destroy(multi);
        goto fail;
    }
    struct wlr_backend *input = wlr_libinput_backend_create(server->session);
    if (!input || !wlr_multi_backend_add(multi, input)) {
        if (input)
            wlr_backend_destroy(input);
        wlr_backend_destroy(multi);
        goto fail;
    }
    server->backend = multi;
    return fbdev;

fail:
    x12_fbdev_destroy(fbdev);
    return NULL;
}

bool x12_fbdev_add_output(struct x12_fbdev *fbdev)
{
    if (!fbdev->server->session->active) {
        wlr_log(WLR_ERROR, "%s", "Framebuffer output requires an active VT");
        return false;
    }
    char console[32] = "/dev/tty";
    if (fbdev->server->session->vtnr)
        snprintf(console, sizeof(console), "/dev/tty%u", fbdev->server->session->vtnr);
    fbdev->console_fd = open(console, O_RDWR | O_NOCTTY | O_CLOEXEC);
    if (fbdev->console_fd < 0) {
        wlr_log_errno(WLR_ERROR, "Could not open the session console %s", console);
        return false;
    }
    struct vt_stat state;
    if (fbdev->server->session->vtnr &&
        (ioctl(fbdev->console_fd, VT_GETSTATE, &state) < 0 ||
         state.v_active != fbdev->server->session->vtnr)) {
        wlr_log(WLR_ERROR, "Session console %s is inactive", console);
        return false;
    }
    if (ioctl(fbdev->console_fd, KDGETMODE, &fbdev->console_mode) < 0 ||
            ioctl(fbdev->console_fd, KDSETMODE, KD_GRAPHICS) < 0) {
        wlr_log_errno(WLR_ERROR, "Could not set graphics mode on %s (launch from a Linux VT)", console);
        return false;
    }
    fbdev->graphics_mode = true;
    if (fbdev->nvidia) {
        struct wl_event_loop *loop = wl_display_get_event_loop(fbdev->server->display);
        fbdev->error_fd = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
        if (fbdev->error_fd < 0)
            return false;
        fbdev->error_source = wl_event_loop_add_fd(loop, fbdev->error_fd, WL_EVENT_READABLE,
                                                   presentation_error, fbdev);
        fbdev->resume_timer = wl_event_loop_add_timer(loop, resume_display, fbdev);
        if (!fbdev->error_source || !fbdev->resume_timer || !open_display(fbdev)) {
            wlr_log(WLR_ERROR, "%s", "Cannot start NVIDIA direct display on this VT");
            return false;
        }
    }
    struct wlr_output *output = x12_virtual_add(fbdev->headless,
        fbdev->mode.xres, fbdev->mode.yres);
    if (!output)
        return false;
    fbdev->output = output;
    if (fbdev->nvidia && !commit_mode(fbdev))
        return false;
    if (!fbdev->nvidia && !start_presenter(fbdev)) {
        wlr_log(WLR_ERROR, "%s", "Could not start framebuffer presenter");
        return false;
    }
    // fbdev presents the software-rendered output, including the cursor.
    // Client buffers can have a layout the framebuffer copy cannot read.
    x12_output_require_composition(output);
    fbdev->commit.notify = commit;
    fbdev->destroy.notify = output_destroy;
    fbdev->session_active.notify = session_active;
    wl_signal_add(&output->events.commit, &fbdev->commit);
    wl_signal_add(&output->events.destroy, &fbdev->destroy);
    /* Release the display before slower input teardown on external VT switches. */
    wl_list_insert(&fbdev->server->session->events.active.listener_list,
                   &fbdev->session_active.link);
    return true;
}
