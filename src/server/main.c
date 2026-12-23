#define _POSIX_C_SOURCE 200809L
#include "server.h"
#include "../x11/server.h"
#include <glob.h>
#include <spawn.h>
#include <sys/wait.h>
#include <unistd.h>
#include <signal.h>
#include <sys/stat.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <wlr/backend.h>
#include <wlr/backend/headless.h>
#include <wlr/backend/session.h>
#include <wlr/backend/wayland.h>
#include <wlr/backend/x11.h>
#include <wlr/render/allocator.h>
#include <wlr/render/pixman.h>
#include <wlr/types/wlr_compositor.h>
#include <wlr/types/wlr_cursor.h>
#include <wlr/types/wlr_subcompositor.h>
#include <wlr/types/wlr_viewporter.h>
#include <wlr/types/wlr_xcursor_manager.h>
#include <wlr/util/log.h>

extern char **environ;

struct startup_session {
    struct wl_display *display;
    struct x12_server *server;
    pid_t pid;
    int status;
};

static int session_exited(int signal_number, void *data)
{
    (void)signal_number;
    struct startup_session *session = data;
    x12_terminal_reap(session->server);
    int status;
    if (session->pid > 0 && waitpid(session->pid, &status, WNOHANG) == session->pid) {
        session->pid = 0;
        session->status = WIFEXITED(status) ? WEXITSTATUS(status) : EXIT_FAILURE;
        wl_display_terminate(session->display);
    }
    return 0;
}

static bool start_session(struct startup_session *session, const char *command,
                          const char *socket, struct x12_x11 *x11)
{
    char wayland[128], display[32], native_display[48];
    snprintf(wayland, sizeof(wayland), "WAYLAND_DISPLAY=%s", socket);
    snprintf(display, sizeof(display), "DISPLAY=:%d",
             x11 ? x12_x11_display_number(x11) : 0);
    snprintf(native_display, sizeof(native_display), "X12_NATIVE_DISPLAY=:%d", x11 ? x12_x11_display_number(x11) : 0);
    char *args[] = {"env", "-u", "WAYLAND_SOCKET", "-u", "DISPLAY", "-u", "X12_PARENT_SOCKET", wayland,
                    x11 ? display : "XDG_SESSION_TYPE=wayland",
                    x11 ? native_display : "X12_NATIVE_DISPLAY=",
                    "sh", "-c", (char *)command, NULL};
    posix_spawnattr_t attributes;
    int error = posix_spawnattr_init(&attributes);
    if (error == 0) {
        sigset_t unblocked;
        sigemptyset(&unblocked);
        error = posix_spawnattr_setsigmask(&attributes, &unblocked);
        if (error == 0)
            error = posix_spawnattr_setflags(&attributes,
                POSIX_SPAWN_SETPGROUP | POSIX_SPAWN_SETSIGMASK);
        if (error == 0)
            error = posix_spawnattr_setpgroup(&attributes, 0);
        if (error == 0)
            error = posix_spawnp(&session->pid, "env", NULL, &attributes, args, environ);
        posix_spawnattr_destroy(&attributes);
    }
    if (error != 0) {
        fprintf(stderr, "x12: could not start session: %s\n", strerror(error));
        return false;
    }
    return true;
}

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

static bool configure_tty(const char *device)
{
    if (device) {
        struct stat info;
        if (device[0] != '/' || strchr(device, ':') ||
            stat(device, &info) < 0 || !S_ISCHR(info.st_mode)) {
            fprintf(stderr, "x12: %s is not an available DRM character device\n", device);
            return false;
        }
        if (setenv("WLR_DRM_DEVICES", device, 1) < 0) {
            perror("x12: setenv WLR_DRM_DEVICES");
            return false;
        }
    } else if (!getenv("WLR_DRM_DEVICES")) {
        glob_t cards = {0};
        int result = glob("/dev/dri/card[0-9]*", 0, NULL, &cards);
        globfree(&cards);
        if (result == GLOB_NOMATCH) {
            fputs("x12: no /dev/dri/card* nodes; the current environment does not expose a KMS display device\n",
                  stderr);
            return false;
        }
    }

    if (setenv("WLR_BACKENDS", "drm,libinput", 1) < 0) {
        perror("x12: setenv WLR_BACKENDS");
        return false;
    }
    const char *selection = getenv("WLR_DRM_DEVICES");
    if (selection)
        wlr_log(WLR_INFO, "Requested KMS device path(s): %s", selection);
    return true;
}

int main(int argc, char **argv)
{
    bool headless = false;
    bool enable_x11 = false;
    bool nested_wayland = false;
    bool terminal = false;
    bool tty = false;
    bool debug = false;
    bool legacy_kms = false;
    bool builtin_seat = false;
    bool elogind = false;
    const char *drm_device = NULL;
    const char *session_command = NULL;
    for (int i = 1; i < argc; ++i) {
        if (strcmp(argv[i], "--headless") == 0) {
            headless = true;
        } else if (strcmp(argv[i], "--tty") == 0) {
            tty = true;
        } else if (strcmp(argv[i], "--session") == 0 && i + 1 < argc) {
            session_command = argv[++i];
        } else if (strcmp(argv[i], "--drm-device") == 0 && i + 1 < argc) {
            drm_device = argv[++i];
        } else if (strcmp(argv[i], "--elogind") == 0) {
            elogind = true;
        } else if (strcmp(argv[i], "--builtin-seat") == 0) {
            builtin_seat = true;
        } else if (strcmp(argv[i], "--legacy-kms") == 0) {
            legacy_kms = true;
        } else if (strcmp(argv[i], "--debug") == 0) {
            debug = true;
        } else if (strcmp(argv[i], "--nested-wayland") == 0) {
            nested_wayland = true;
            enable_x11 = true;
        } else if (strcmp(argv[i], "--terminal") == 0) {
            terminal = true;
        } else if (strcmp(argv[i], "--x11") == 0) {
            enable_x11 = true;
        } else {
            fputs("Usage: x12 [--headless | --tty [--drm-device PATH] [--legacy-kms] [--builtin-seat | --elogind]] [--x11 | --nested-wayland] [--session COMMAND] [--terminal] [--debug]\n", stderr);
            return EXIT_FAILURE;
        }
    }
    if (nested_wayland && !session_command) {
        fputs("x12: --nested-wayland requires --session COMMAND\n", stderr);
        return EXIT_FAILURE;
    }
    if (!headless && !getenv("DISPLAY") && !getenv("WAYLAND_DISPLAY") &&
        !getenv("WAYLAND_SOCKET") && isatty(STDIN_FILENO))
        tty = true;
    if (headless && tty) {
        fputs("x12: --headless and --tty are mutually exclusive\n", stderr);
        return EXIT_FAILURE;
    }
    if (builtin_seat && elogind) {
        fputs("x12: --elogind and --builtin-seat are mutually exclusive\n", stderr);
        return EXIT_FAILURE;
    }
    if ((drm_device || legacy_kms || builtin_seat || elogind) && !tty) {
        fputs("x12: DRM and seat options require direct TTY mode\n", stderr);
        return EXIT_FAILURE;
    }
    wlr_log_init(debug ? WLR_DEBUG : WLR_INFO, NULL);
    if (legacy_kms && setenv("WLR_DRM_NO_ATOMIC", "1", 1) < 0) {
        perror("x12: setenv WLR_DRM_NO_ATOMIC");
        return EXIT_FAILURE;
    }
    const char *seat_backend = elogind ? "logind" : builtin_seat ? "builtin" : NULL;
    if (seat_backend && setenv("LIBSEAT_BACKEND", seat_backend, 1) < 0) {
        perror("x12: setenv LIBSEAT_BACKEND");
        return EXIT_FAILURE;
    }
    if (tty && !configure_tty(drm_device))
        return EXIT_FAILURE;

    struct x12_server server = {.nested_wayland = nested_wayland};
    wl_list_init(&server.terminals);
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
    struct startup_session startup = {.display = server.display, .server = &server};
    struct wl_event_source *child = wl_event_loop_add_signal(loop, SIGCHLD, session_exited, &startup);
    if (!interrupt || !terminate || !child)
        goto cleanup;

    server.backend = tty ? wlr_backend_autocreate(loop, &server.session) :
                           create_backend(loop, headless);
    if (!server.backend) {
        fputs(tty ? "x12: could not initialize the TTY backend; see the seat, DRM and libinput messages above\n" :
                    "x12: could not open parent display (use --tty or --headless)\n", stderr);
        goto cleanup;
    }
    server.backend_destroy.notify = backend_destroy;
    wl_signal_add(&server.backend->events.destroy, &server.backend_destroy);
    server.renderer = tty ? wlr_renderer_autocreate(server.backend) :
                             wlr_pixman_renderer_create();
    if (!server.renderer) {
        fputs("x12: could not initialize the renderer\n", stderr);
        goto cleanup;
    }
    server.allocator = wlr_allocator_autocreate(server.backend, server.renderer);
    if (!server.allocator ||
        !wlr_renderer_init_wl_display(server.renderer, server.display) ||
        !wlr_compositor_create(server.display, 5, server.renderer) ||
        !wlr_subcompositor_create(server.display) ||
        !wlr_viewporter_create(server.display) ||
        !x12_output_init(&server) || !x12_input_init(&server) ||
        !x12_wayland_init(&server)) {
        fputs("x12: could not initialize compositor\n", stderr);
        goto cleanup;
    }

    char private_name[64];
    if (nested_wayland) {
        snprintf(private_name, sizeof(private_name), "x12-parent-%ld", (long)getpid());
        setenv("X12_PARENT_SOCKET", private_name, 1);
    }
    const char *private_socket = getenv("X12_PARENT_SOCKET");
    const char *socket = private_socket && *private_socket ?
        (wl_display_add_socket(server.display, private_socket) == 0 ? private_socket : NULL) :
        wl_display_add_socket_auto(server.display);
    if (!socket) {
        fputs("x12: could not create a Wayland socket in XDG_RUNTIME_DIR\n", stderr);
        goto cleanup;
    }
    if (!wlr_backend_start(server.backend)) {
        fputs("x12: could not start the display and input backend\n", stderr);
        goto cleanup;
    }
    if (headless)
        wlr_headless_add_output(server.backend, 1024, 768);
    else if (wlr_backend_is_wl(server.backend))
        wlr_wl_output_create(server.backend);
    else if (wlr_backend_is_x11(server.backend))
        wlr_x11_output_create(server.backend);
    if (!server.output_count) {
        fputs("x12: no usable output\n", stderr);
        goto cleanup;
    }

    if (enable_x11) {
        x11 = x12_x11_create(&server);
        server.x11 = x11;
        if (!x11) {
            fputs("x12: could not create X11 sockets in /tmp/.X11-unix\n", stderr);
            goto cleanup;
        }
    }

    printf("%s=%s\n", private_socket && *private_socket ? "X12_PARENT_WAYLAND_DISPLAY" : "WAYLAND_DISPLAY", socket);
    if (x11)
        printf("DISPLAY=:%d\n", x12_x11_display_number(x11));
    fflush(stdout);
    if (session_command && !start_session(&startup, session_command, socket, x11))
        goto cleanup;
    if (nested_wayland && !x12_x11_export_session(x11, startup.pid))
        goto cleanup;
    if (!x12_terminal_init(&server, socket, terminal))
        goto cleanup;
    wl_display_run(server.display);
    status = startup.status;

cleanup:
    x12_terminal_finish(&server);
    if (child)
        wl_event_source_remove(child);
    if (startup.pid > 0)
        kill(-startup.pid, SIGTERM);
    x12_x11_destroy(x11);
    wl_display_destroy_clients(server.display);
    if (server.backend)
        wlr_backend_destroy(server.backend);
    if (server.session)
        wlr_session_destroy(server.session);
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
