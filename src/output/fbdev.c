#define _GNU_SOURCE
#include "fbdev.h"
#include "../server/server.h"
#include <drm_fourcc.h>
#include <fcntl.h>
#include <limits.h>
#include <linux/fb.h>
#include <linux/kd.h>
#include <stdint.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <unistd.h>
#include <wlr/backend/headless.h>
#include <wlr/backend/libinput.h>
#include <wlr/backend/multi.h>
#include <wlr/backend/session.h>
#include <wlr/types/wlr_buffer.h>
#include <wlr/types/wlr_output.h>
#include <wlr/util/log.h>

struct x12_fbdev {
    struct x12_server *server;
    struct wlr_backend *headless;
    struct fb_fix_screeninfo fixed;
    struct fb_var_screeninfo mode;
    void *mapping;
    pixman_image_t *image;
    pixman_image_t *back_image;
    uint32_t *shadow;
    pixman_image_t *pending_frame, *worker_frame;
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

static void present_frame(struct x12_fbdev *fbdev, uint64_t generation)
{
    pixman_image_t *source = fbdev->worker_frame;
    if (!frame_is_current(fbdev, generation))
        return;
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
    if (!fbdev->no_vsync) {
        uint32_t crtc = 0;
        if (ioctl(fbdev->fd, FBIO_WAITFORVSYNC, &crtc) < 0) {
            fbdev->no_vsync = true;
            wlr_log_errno(WLR_INFO, "%s", "Framebuffer vertical sync unavailable");
        }
    }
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
        pixman_image_t *next = fbdev->pending_frame;
        fbdev->pending_frame = fbdev->worker_frame;
        fbdev->worker_frame = next;
        fbdev->pending = false;
        uint64_t generation = fbdev->session_generation;
        pthread_mutex_unlock(&fbdev->lock);

        if (generation != previous_generation)
            fbdev->shadow_valid = false;
        previous_generation = generation;
        present_frame(fbdev, generation);

        pthread_mutex_lock(&fbdev->lock);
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

static void session_active(struct wl_listener *listener, void *data)
{
    (void)data;
    struct x12_fbdev *fbdev = wl_container_of(listener, fbdev, session_active);
    set_active(fbdev, fbdev->server->session->active);
}

static void commit(struct wl_listener *listener, void *data)
{
    struct x12_fbdev *fbdev = wl_container_of(listener, fbdev, commit);
    struct wlr_output_event_commit *event = data;
    if (!fbdev->server->session->active || !(event->state->committed & WLR_OUTPUT_STATE_BUFFER))
        return;
    struct wlr_buffer *buffer = event->state->buffer;
    void *pixels;
    uint32_t format;
    size_t stride;
    if (!wlr_buffer_begin_data_ptr_access(buffer, WLR_BUFFER_DATA_PTR_ACCESS_READ,
                                         &pixels, &format, &stride))
        return;
    size_t row_bytes = (size_t)fbdev->mode.xres * sizeof(uint32_t);
    if ((format == DRM_FORMAT_XRGB8888 || format == DRM_FORMAT_ARGB8888) &&
            stride >= row_bytes && buffer->width == (int)fbdev->mode.xres &&
            buffer->height == (int)fbdev->mode.yres) {
        /* Copy into owned RAM. wlroots buffers stay on the compositor thread. */
        pthread_mutex_lock(&fbdev->lock);
        uint8_t *target = (uint8_t *)pixman_image_get_data(fbdev->pending_frame);
        const uint8_t *source = pixels;
        for (int y = 0; y < buffer->height; ++y)
            memcpy(target + y * row_bytes, source + y * stride, row_bytes);
        fbdev->pending = true;
        pthread_cond_signal(&fbdev->ready);
        pthread_mutex_unlock(&fbdev->lock);
    }
    wlr_buffer_end_data_ptr_access(buffer);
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
    fbdev->worker_started = true;
    return true;
}

static void output_destroy(struct wl_listener *listener, void *data)
{
    (void)data;
    struct x12_fbdev *fbdev = wl_container_of(listener, fbdev, destroy);
    set_active(fbdev, false);
    wl_list_remove(&fbdev->commit.link);
    wl_list_remove(&fbdev->destroy.link);
    wl_list_remove(&fbdev->session_active.link);
}

void x12_fbdev_destroy(struct x12_fbdev *fbdev)
{
    if (!fbdev)
        return;
    if (fbdev->worker_started) {
        pthread_mutex_lock(&fbdev->lock);
        fbdev->stopping = true;
        pthread_cond_signal(&fbdev->ready);
        pthread_mutex_unlock(&fbdev->lock);
        pthread_join(fbdev->worker, NULL);
        pthread_cond_destroy(&fbdev->ready);
        pthread_mutex_destroy(&fbdev->lock);
    }
    if (fbdev->pending_frame)
        pixman_image_unref(fbdev->pending_frame);
    if (fbdev->worker_frame)
        pixman_image_unref(fbdev->worker_frame);
    if (fbdev->back_visible) {
        struct fb_var_screeninfo pan = fbdev->mode;
        ioctl(fbdev->fd, FBIOPAN_DISPLAY, &pan);
    }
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
    close(fbdev->fd);
    free(fbdev);
}

struct x12_fbdev *x12_fbdev_create(struct x12_server *server, struct wl_event_loop *loop)
{
    int fd = open("/dev/fb0", O_RDWR | O_CLOEXEC);
    if (fd < 0) {
        wlr_log_errno(WLR_ERROR, "%s", "Could not open /dev/fb0");
        return NULL;
    }
    struct x12_fbdev *fbdev = calloc(1, sizeof(*fbdev));
    if (!fbdev) {
        close(fd);
        return NULL;
    }
    fbdev->server = server;
    fbdev->fd = fd;
    fbdev->console_fd = -1;
    fbdev->mapping = MAP_FAILED;
    if (ioctl(fd, FBIOGET_FSCREENINFO, &fbdev->fixed) < 0 ||
            ioctl(fd, FBIOGET_VSCREENINFO, &fbdev->mode) < 0) {
        wlr_log_errno(WLR_ERROR, "%s", "Could not query /dev/fb0");
        goto fail;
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
        goto fail;
    }
    fbdev->mapping = mmap(NULL, fixed->smem_len, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (fbdev->mapping == MAP_FAILED) {
        wlr_log_errno(WLR_ERROR, "%s", "Could not map /dev/fb0");
        goto fail;
    }
    fbdev->image = pixman_image_create_bits(format, mode->xres, mode->yres,
        (uint32_t *)((uint8_t *)fbdev->mapping + start), fixed->line_length);
    if (!fbdev->image)
        goto fail;
    fbdev->shadow = calloc((size_t)mode->xres * mode->yres, sizeof(*fbdev->shadow));
    uint64_t page_size = (uint64_t)mode->yres * fixed->line_length;
    if (!mode->yoffset && fixed->ypanstep && mode->yres % fixed->ypanstep == 0 &&
            mode->yres <= mode->yres_virtual / 2 && page_size <= fixed->smem_len / 2)
        fbdev->back_image = pixman_image_create_bits(format, mode->xres, mode->yres,
            (uint32_t *)((uint8_t *)fbdev->mapping + start + page_size), fixed->line_length);

    server->session = wlr_session_create(loop);
    if (!server->session)
        goto fail;
    struct wlr_backend *multi = wlr_multi_backend_create(loop);
    if (!multi)
        goto fail;
    fbdev->headless = wlr_headless_backend_create(loop);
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
    if (ioctl(fbdev->console_fd, KDGETMODE, &fbdev->console_mode) < 0 ||
            ioctl(fbdev->console_fd, KDSETMODE, KD_GRAPHICS) < 0) {
        wlr_log_errno(WLR_ERROR, "Could not set graphics mode on %s (launch from a Linux VT)", console);
        return false;
    }
    fbdev->graphics_mode = true;
    struct wlr_output *output = wlr_headless_add_output(fbdev->headless,
        fbdev->mode.xres, fbdev->mode.yres);
    if (!output)
        return false;
    if (!start_presenter(fbdev)) {
        wlr_log(WLR_ERROR, "%s", "Could not start framebuffer presenter");
        return false;
    }
    // fbdev presents the software-rendered output, including the cursor.
    // Client buffers can have a layout the framebuffer copy cannot read.
    wlr_output_lock_attach_render(output, true);
    fbdev->commit.notify = commit;
    fbdev->destroy.notify = output_destroy;
    fbdev->session_active.notify = session_active;
    wl_signal_add(&output->events.commit, &fbdev->commit);
    wl_signal_add(&output->events.destroy, &fbdev->destroy);
    wl_signal_add(&fbdev->server->session->events.active, &fbdev->session_active);
    return true;
}
