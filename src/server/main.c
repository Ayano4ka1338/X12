#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <wayland-server-core.h>

static int stop_server(int signal_number, void *data)
{
    (void)signal_number;
    wl_display_terminate(data);
    return 0;
}

int main(void)
{
    struct wl_display *display = wl_display_create();
    if (!display) {
        fputs("x12: could not create Wayland display\n", stderr);
        return EXIT_FAILURE;
    }

    int status = EXIT_FAILURE;
    struct wl_event_loop *loop = wl_display_get_event_loop(display);
    struct wl_event_source *interrupt =
        wl_event_loop_add_signal(loop, SIGINT, stop_server, display);
    struct wl_event_source *terminate =
        wl_event_loop_add_signal(loop, SIGTERM, stop_server, display);

    if (!interrupt || !terminate || wl_display_init_shm(display) < 0) {
        fputs("x12: could not initialize Wayland server\n", stderr);
        goto cleanup;
    }

    const char *socket = wl_display_add_socket_auto(display);
    if (!socket) {
        fputs("x12: could not create a Wayland socket in XDG_RUNTIME_DIR\n",
              stderr);
        goto cleanup;
    }

    printf("WAYLAND_DISPLAY=%s\n", socket);
    fflush(stdout);
    wl_display_run(display);
    status = EXIT_SUCCESS;

cleanup:
    wl_display_destroy_clients(display);
    if (terminate)
        wl_event_source_remove(terminate);
    if (interrupt)
        wl_event_source_remove(interrupt);
    wl_display_destroy(display);
    return status;
}
