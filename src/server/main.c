#include "server.h"
#include "../x11/server.h"
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <wlr/backend.h>
#include <wlr/backend/headless.h>
#include <wlr/backend/wayland.h>
#include <wlr/backend/x11.h>
#include <wlr/render/allocator.h>
#include <wlr/render/pixman.h>
#include <wlr/types/wlr_compositor.h>
#include <wlr/types/wlr_cursor.h>
#include <wlr/types/wlr_data_device.h>
#include <wlr/types/wlr_subcompositor.h>
#include <wlr/types/wlr_xcursor_manager.h>
#include <wlr/util/log.h>

static int stop_server(int signal_number, void *data)
{
    (void)signal_number;
    wl_display_terminate(data);
    return 0;
}

static void backend_destroy(struct wl_listener *listener, void *data)
{
    (void)data;
    struct x12_server *server = wl_container_of(listener, server, backend_destroy);
    wl_list_remove(&listener->link);
    server->backend = NULL;
    wl_display_terminate(server->display);
}

static struct wlr_backend *create_backend(struct wl_event_loop *loop, bool headless)
{
    if (headless)
        return wlr_headless_backend_create(loop);
    if (getenv("WAYLAND_DISPLAY"))
        return wlr_wl_backend_create(loop, NULL);
    if (getenv("DISPLAY"))
        return wlr_x11_backend_create(loop, NULL);
    return NULL;
}

int main(int argc, char **argv)
{
    bool headless = false;
    bool enable_x11 = false;
    for (int i = 1; i < argc; ++i) {
        if (strcmp(argv[i], "--headless") == 0) {
            headless = true;
        } else if (strcmp(argv[i], "--x11") == 0) {
            enable_x11 = true;
        } else {
            fputs("Usage: x12 [--headless] [--x11]\n", stderr);
            return EXIT_FAILURE;
        }
    }
    wlr_log_init(WLR_INFO, NULL);
    struct x12_server server = {0};
    server.display = wl_display_create();
    if (!server.display)
        return EXIT_FAILURE;

    int status = EXIT_FAILURE;
    struct x12_x11 *x11 = NULL;
    struct wl_event_loop *loop = wl_display_get_event_loop(server.display);
    struct wl_event_source *interrupt =
        wl_event_loop_add_signal(loop, SIGINT, stop_server, server.display);
    struct wl_event_source *terminate =
        wl_event_loop_add_signal(loop, SIGTERM, stop_server, server.display);
    if (!interrupt || !terminate)
        goto cleanup;

    server.backend = create_backend(loop, headless);
    if (!server.backend) {
        fputs("x12: could not open parent display (use --headless without one)\n", stderr);
        goto cleanup;
    }
    server.backend_destroy.notify = backend_destroy;
    wl_signal_add(&server.backend->events.destroy, &server.backend_destroy);
    server.renderer = wlr_pixman_renderer_create();
    if (!server.renderer)
        goto cleanup;
    server.allocator = wlr_allocator_autocreate(server.backend, server.renderer);
    if (!server.allocator ||
        !wlr_renderer_init_wl_display(server.renderer, server.display) ||
        !wlr_compositor_create(server.display, 5, server.renderer) ||
        !wlr_subcompositor_create(server.display) ||
        !wlr_data_device_manager_create(server.display) ||
        !x12_output_init(&server) || !x12_input_init(&server) ||
        !x12_wayland_init(&server)) {
        fputs("x12: could not initialize compositor\n", stderr);
        goto cleanup;
    }

    const char *socket = wl_display_add_socket_auto(server.display);
    if (!socket) {
        fputs("x12: could not create a Wayland socket in XDG_RUNTIME_DIR\n", stderr);
        goto cleanup;
    }
    if (!wlr_backend_start(server.backend))
        goto cleanup;
    if (headless)
        wlr_headless_add_output(server.backend, 1024, 768);
    else if (wlr_backend_is_wl(server.backend))
        wlr_wl_output_create(server.backend);
    else
        wlr_x11_output_create(server.backend);
    if (!server.output_count) {
        fputs("x12: no usable output\n", stderr);
        goto cleanup;
    }

    if (enable_x11) {
        x11 = x12_x11_create(&server);
        if (!x11) {
            fputs("x12: could not create X11 sockets in /tmp/.X11-unix\n", stderr);
            goto cleanup;
        }
    }

    printf("WAYLAND_DISPLAY=%s\n", socket);
    if (x11)
        printf("DISPLAY=:%d\n", x12_x11_display_number(x11));
    fflush(stdout);
    wl_display_run(server.display);
    status = EXIT_SUCCESS;

cleanup:
    x12_x11_destroy(x11);
    wl_display_destroy_clients(server.display);
    if (server.backend)
        wlr_backend_destroy(server.backend);
    if (server.cursor)
        wlr_cursor_destroy(server.cursor);
    if (server.cursor_manager)
        wlr_xcursor_manager_destroy(server.cursor_manager);
    if (server.scene)
        wlr_scene_node_destroy(&server.scene->tree.node);
    if (server.allocator)
        wlr_allocator_destroy(server.allocator);
    if (server.renderer)
        wlr_renderer_destroy(server.renderer);
    if (terminate)
        wl_event_source_remove(terminate);
    if (interrupt)
        wl_event_source_remove(interrupt);
    wl_display_destroy(server.display);
    return status;
}
