#define _POSIX_C_SOURCE 200809L
#include "server.h"
#include "../output/detect.h"
#include "../output/fbdev.h"
#include "../output/nvidia.h"
#include "../x11/server.h"
#include <glob.h>
#include <linux/vt.h>
#include <sys/ioctl.h>
#include <fcntl.h>
#include <spawn.h>
#include <sys/wait.h>
#include <unistd.h>
#include <signal.h>
#include <sys/stat.h>
#include <sys/utsname.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <wlr/backend.h>
#include <wlr/interfaces/wlr_keyboard.h>
#include "../output/virtual.h"
#include <wlr/backend/session.h>
#include "../output/parent.h"
#include <wlr/render/allocator.h>
#include <wlr/render/pixman.h>
#include <wlr/types/wlr_compositor.h>
#include <wlr/types/wlr_subcompositor.h>
#include "../wayland/viewport.h"
#include <wlr/util/log.h>

static FILE *startup_log;
static bool debug_console, redirect_child_tty, mirror_stderr;

struct vt_log_mirror {
    struct wl_event_source *timer;
    int console, number;
    off_t offset;
    size_t line_size;
    char line[4096];
    bool continuation, show_line;
};
static struct timespec log_start;

static void write_log_line(FILE *stream, const char *prefix,
                           const char *format, va_list args)
{
    va_list copy;
    va_copy(copy, args);
    fputs(prefix, stream);
    vfprintf(stream, format, copy);
    fputc('\n', stream);
    va_end(copy);
}

static void server_log(enum wlr_log_importance importance, const char *format, va_list args)
{
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    long long ms = (now.tv_sec - log_start.tv_sec) * 1000LL +
                   (now.tv_nsec - log_start.tv_nsec) / 1000000;
    const char *level = importance == WLR_ERROR ? "ERROR" :
                        importance == WLR_DEBUG ? "DEBUG" : "INFO";
    char prefix[96];
    snprintf(prefix, sizeof(prefix), "%02lld:%02lld:%02lld.%03lld [%s] ",
        ms / 3600000, ms / 60000 % 60, ms / 1000 % 60, ms % 1000, level);
    if (!mirror_stderr && (debug_console || importance <= WLR_INFO))
        write_log_line(stderr, prefix, format, args);
    if (startup_log) {
        fprintf(startup_log, "(%s) ", importance == WLR_ERROR ? "EE" :
                                      importance == WLR_DEBUG ? "DD" : "II");
        write_log_line(startup_log, prefix, format, args);
    }
}

static void open_startup_log(char *path)
{
    int fd = mkstemp(path);
    if (fd < 0) {
        perror("x12: create startup log");
        return;
    }
    if (fcntl(fd, F_SETFD, FD_CLOEXEC) < 0) {
        perror("x12: set close-on-exec on startup log");
        close(fd);
        unlink(path);
        return;
    }
    startup_log = fdopen(fd, "w");
    if (!startup_log) {
        perror("x12: open startup log");
        close(fd);
        unlink(path);
        return;
    }
    setvbuf(startup_log, NULL, _IOLBF, 0);
}

static bool active_log_console(const struct vt_log_mirror *mirror)
{
    pid_t foreground = tcgetpgrp(mirror->console);
    if (foreground > 0 && foreground != getpgrp())
        return false;
    if (!mirror->number)
        return true;
    struct vt_stat state;
    return ioctl(mirror->console, VT_GETSTATE, &state) == 0 &&
        state.v_active == mirror->number;
}

static void mirror_log_chunk(struct vt_log_mirror *mirror)
{
    int fd = fileno(startup_log);
    if (!active_log_console(mirror)) {
        struct stat info;
        if (fstat(fd, &info) == 0)
            mirror->offset = info.st_size;
        mirror->line_size = 0;
        mirror->continuation = false;
        return;
    }

    // pread keeps the append position used by the server and session processes.
    char buffer[8192];
    ssize_t count = pread(fd, buffer, sizeof(buffer), mirror->offset);
    if (count <= 0)
        return;
    mirror->offset += count;
    for (ssize_t i = 0; i < count; ++i) {
        bool newline = buffer[i] == '\n';
        mirror->line[mirror->line_size++] = buffer[i];
        if (!newline && mirror->line_size < sizeof(mirror->line))
            continue;
        if (!mirror->continuation) {
            mirror->show_line = debug_console || mirror->line_size < 5 ||
                memcmp(mirror->line, "(DD) ", 5) != 0;
        }
        if (mirror->show_line && active_log_console(mirror)) {
            ssize_t written = write(mirror->console, mirror->line, mirror->line_size);
            (void)written;
        }
        mirror->line_size = 0;
        mirror->continuation = !newline;
    }
}

static int mirror_log_timer(void *data)
{
    struct vt_log_mirror *mirror = data;
    mirror_log_chunk(mirror);
    wl_event_source_timer_update(mirror->timer, 50);
    return 0;
}

static void start_log_mirror(struct vt_log_mirror *mirror, struct wl_event_loop *loop)
{
    if (!redirect_child_tty || !startup_log || !isatty(STDERR_FILENO))
        return;
    int fd = fileno(startup_log);
    mirror->offset = lseek(fd, 0, SEEK_END);
    if (mirror->offset < 0)
        return;
    mirror->console = fcntl(STDERR_FILENO, F_DUPFD_CLOEXEC, STDERR_FILENO + 1);
    if (mirror->console < 0)
        return;
    const char *name = ttyname(mirror->console);
    if (name && strncmp(name, "/dev/tty", 8) == 0)
        mirror->number = atoi(name + 8);
    mirror->timer = wl_event_loop_add_timer(loop, mirror_log_timer, mirror);
    if (mirror->timer && dup2(fd, STDERR_FILENO) >= 0) {
        mirror_stderr = true;
        wl_event_source_timer_update(mirror->timer, 50);
        return;
    }
    if (mirror->timer)
        wl_event_source_remove(mirror->timer);
    close(mirror->console);
    mirror->console = -1;
    mirror->timer = NULL;
}

static void finish_log_mirror(struct vt_log_mirror *mirror)
{
    if (!mirror->timer)
        return;
    wl_event_source_remove(mirror->timer);
    mirror_log_chunk(mirror);
    close(mirror->console);
}

extern char **environ;

int x12_spawn_session_program(pid_t *pid, char *const args[])
{
    posix_spawn_file_actions_t files;
    int error = posix_spawn_file_actions_init(&files);
    if (error)
        return error;

    // A session process can outlive X12 and the shell may already be reading input.
    if (redirect_child_tty && startup_log) {
        int log_fd = fileno(startup_log);
        for (int fd = STDOUT_FILENO; fd <= STDERR_FILENO && !error; ++fd) {
            if (isatty(fd))
                error = posix_spawn_file_actions_adddup2(&files, log_fd, fd);
        }
    }
    posix_spawnattr_t attributes;
    if (!error)
        error = posix_spawnattr_init(&attributes);
    if (!error) {
        sigset_t unblocked;
        sigemptyset(&unblocked);
        error = posix_spawnattr_setsigmask(&attributes, &unblocked);
        if (!error)
            error = posix_spawnattr_setflags(&attributes,
                POSIX_SPAWN_SETPGROUP | POSIX_SPAWN_SETSIGMASK);
        if (!error)
            error = posix_spawnattr_setpgroup(&attributes, 0);
        if (!error)
            error = posix_spawnp(pid, args[0], &files, &attributes, args, environ);
        posix_spawnattr_destroy(&attributes);
    }
    posix_spawn_file_actions_destroy(&files);
    return error;
}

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
                          const char *socket, struct x12_x11 *x11, bool nested)
{
    char wayland[128], native_wayland[128], display[32], native_display[48];
    snprintf(wayland, sizeof(wayland), "WAYLAND_DISPLAY=%s", socket);
    snprintf(native_wayland, sizeof(native_wayland), "X12_WAYLAND_DISPLAY=%s", socket);
    snprintf(display, sizeof(display), "DISPLAY=:%d",
             x11 ? x12_x11_display_number(x11) : 0);
    snprintf(native_display, sizeof(native_display), "X12_NATIVE_DISPLAY=:%d", x11 ? x12_x11_display_number(x11) : 0);
    char *args[18] = {"env", "-u", "WAYLAND_SOCKET", "-u", "DISPLAY",
                      "-u", "X12_PARENT_SOCKET", "-u", "X12_WAYLAND_DISPLAY"};
    size_t argc = 9;
    args[argc++] = wayland;
    if (x11) {
        args[argc++] = display;
        args[argc++] = native_display;
        if (!nested)
            args[argc++] = native_wayland;
    } else {
        args[argc++] = "XDG_SESSION_TYPE=wayland";
    }
    args[argc++] = "sh";
    args[argc++] = "-c";
    args[argc++] = (char *)command;
    args[argc] = NULL;
    int error = x12_spawn_session_program(&session->pid, args);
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

static bool check_active_vt(void)
{
    const char *terminal = ttyname(STDIN_FILENO);
    if (terminal && strncmp(terminal, "/dev/tty", 8) == 0 &&
            terminal[8] >= '1' && terminal[8] <= '9') {
        FILE *console = fopen("/sys/class/tty/tty0/active", "r");
        if (console) {
            char active[32];
            bool different = fscanf(console, "%31s", active) == 1 &&
                             strcmp(terminal + 5, active) != 0;
            fclose(console);
            if (different) {
                fprintf(stderr, "x12: %s is inactive (active VT: %s); switch to %s before launching X12\n",
                        terminal, active, terminal + 5);
                return false;
            }
        }
    }
    return true;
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
        if (result == 0 && cards.gl_pathc == 1) {
            struct stat info;
            const char *card = cards.gl_pathv[0];
            if (stat(card, &info) == 0 && S_ISCHR(info.st_mode) &&
                setenv("WLR_DRM_DEVICES", card, 1) < 0) {
                perror("x12: setenv WLR_DRM_DEVICES");
                globfree(&cards);
                return false;
            }
        }
        globfree(&cards);
        if (result == GLOB_NOMATCH) {
            fputs("x12: no /dev/dri/card* nodes; the current environment does not expose a KMS display device\n",
                  stderr);
            return false;
        }
        if (result != 0) {
            fputs("x12: could not enumerate /dev/dri/card* nodes\n", stderr);
            return false;
        }
    }

    if (setenv("WLR_BACKENDS", "drm,libinput", 1) < 0) {
        perror("x12: setenv WLR_BACKENDS");
        return false;
    }
    const char *selection = getenv("WLR_DRM_DEVICES");
    if (selection) {
        wlr_log(WLR_INFO, "Requested KMS device path(s): %s", selection);
        const char *name = strrchr(selection, '/');
        if (name && strncmp(name + 1, "card", 4) == 0 &&
                name[5] && strspn(name + 5, "0123456789") == strlen(name + 5) &&
                !strchr(selection, ':')) {
            char pattern[64];
            if (snprintf(pattern, sizeof(pattern), "/sys/class/drm/%s-*", name + 1) <
                    (int)sizeof(pattern)) {
                glob_t connectors = {0};
                if (glob(pattern, 0, NULL, &connectors) == GLOB_NOMATCH)
                    wlr_log(WLR_INFO, "No KMS connectors exposed for %s; check the kernel driver's modesetting configuration",
                            selection);
                globfree(&connectors);
            }
        }
    }
    return true;
}

int main(int argc, char **argv)
{
    bool headless = false;
    bool enable_x11 = false;
    bool nested_wayland = false;
    bool terminal = false;
    bool tty = false;
    bool use_fbdev = false, nvidia = false, probe = false;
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
        } else if (strcmp(argv[i], "--nvidia") == 0) {
            nvidia = true;
        } else if (strcmp(argv[i], "--nvidia-probe") == 0) {
            probe = true;
        } else if (strcmp(argv[i], "--fbdev") == 0) {
            use_fbdev = true;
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
            fputs("Usage: x12 [--headless | --fbdev | --nvidia | --nvidia-probe | --tty [--drm-device PATH] [--legacy-kms]] [--builtin-seat | --elogind] [--x11 | --nested-wayland] [--session COMMAND] [--terminal] [--debug]\n", stderr);
            return EXIT_FAILURE;
        }
    }
    if (nested_wayland && !session_command) {
        fputs("x12: --nested-wayland requires --session COMMAND\n", stderr);
        return EXIT_FAILURE;
    }
    if (probe) {
        if (headless || tty || use_fbdev || nvidia || drm_device || legacy_kms || session_command) {
            fputs("x12: --nvidia-probe cannot start an output or session\n", stderr);
            return EXIT_FAILURE;
        }
        struct x12_modes modes = {0};
        struct x12_nvidia *test = x12_nvidia_open(true, &modes);
        if (!test)
            return EXIT_FAILURE;
        for (unsigned i = 0; i < modes.count; i++)
            printf("%s %ux%u @ %.3f Hz\n", modes.name, modes.items[i].width,
                   modes.items[i].height, modes.items[i].refresh / 1000.0);
        x12_nvidia_close(test);
        return EXIT_SUCCESS;
    }
    bool direct = use_fbdev || nvidia;
    if (!headless && !direct && !getenv("DISPLAY") && !getenv("WAYLAND_DISPLAY") &&
        !getenv("WAYLAND_SOCKET") && isatty(STDIN_FILENO))
        tty = true;
    if (headless && tty) {
        fputs("x12: --headless and --tty are mutually exclusive\n", stderr);
        return EXIT_FAILURE;
    }
    if (direct && (tty || headless || drm_device || legacy_kms || (use_fbdev && nvidia))) {
        fputs("x12: choose one output mode, DRM options require --tty\n", stderr);
        return EXIT_FAILURE;
    }
    if (builtin_seat && elogind) {
        fputs("x12: --elogind and --builtin-seat are mutually exclusive\n", stderr);
        return EXIT_FAILURE;
    }
    if ((drm_device || legacy_kms || builtin_seat || elogind) && !tty && !direct) {
        fputs("x12: device and seat options require --tty, --nvidia or --fbdev\n", stderr);
        return EXIT_FAILURE;
    }
    struct x12_gpu gpu = {0};
    if (tty && !drm_device && !legacy_kms && !getenv("WLR_DRM_DEVICES")) {
        gpu = x12_detect_gpu("/sys");
        if (gpu.direct_nvidia) {
            tty = false;
            direct = nvidia = true;
        }
    }
    if (nvidia && !getenv("__GLX_VENDOR_LIBRARY_NAME") && !getenv("LIBGL_ALWAYS_SOFTWARE") &&
        setenv("__GLX_VENDOR_LIBRARY_NAME", "nvidia", 0) < 0) {
        perror("x12: setenv __GLX_VENDOR_LIBRARY_NAME");
        return EXIT_FAILURE;
    }
    /* mkstemp requires the placeholder at the end. */
    char log_template[] = "/tmp/X12.log.XXXXXX";
    open_startup_log(log_template);
    debug_console = debug;
    clock_gettime(CLOCK_MONOTONIC, &log_start);
    wlr_log_init(startup_log || debug ? WLR_DEBUG : WLR_INFO, server_log);
    struct utsname system;
    bool have_system = uname(&system) == 0;
    const char *backend = nvidia ? "NVIDIA Vulkan direct display" : use_fbdev ? "fbdev" : tty ? "DRM/KMS" : headless ? "headless" :
            getenv("WAYLAND_DISPLAY") || getenv("WAYLAND_SOCKET") ? "nested Wayland" :
            getenv("DISPLAY") ? "nested X11" : "auto";
    time_t started = time(NULL);
    struct tm local;
    char timestamp[64] = "unknown";
    if (localtime_r(&started, &local))
        strftime(timestamp, sizeof(timestamp), "%a %b %e %T %Y", &local);
    FILE *logs[] = {stderr, startup_log};
    for (size_t i = 0; i < sizeof(logs) / sizeof(*logs) && logs[i]; ++i) {
        FILE *stream = logs[i];
        fprintf(stream, "\nX12 Graphics Server %s\n", X12_VERSION);
        if (have_system)
            fprintf(stream, "Current Operating System: %s %s %s\n",
                    system.sysname, system.release, system.machine);
        fputs("Markers: (--) probed, (**) from config file, (==) default setting,\n"
              "         (++) from command line, (!!) notice, (II) informational,\n"
              "         (WW) warning, (EE) error, (NI) not implemented, (?" "?) unknown,\n"
              "         (DD) debug.\n", stream);
        if (startup_log)
            fprintf(stream, "(==) Log file: \"%s\", Time: %s\n", log_template, timestamp);
        if (gpu.driver[0])
            fprintf(stream, "(--) Detected graphics driver: %s (%s)\n", gpu.driver,
                    gpu.card[0] ? gpu.card : "PCI");
        fprintf(stream, "(II) Output backend: %s\n(II) Client protocols: %s\n\n",
                backend, enable_x11 ? "Wayland, native X11" : "Wayland");
    }
    redirect_child_tty = tty || direct;
    if (legacy_kms && setenv("WLR_DRM_NO_ATOMIC", "1", 1) < 0) {
        perror("x12: setenv WLR_DRM_NO_ATOMIC");
        return EXIT_FAILURE;
    }
    const char *seat_backend = elogind ? "logind" : builtin_seat ? "builtin" : NULL;
    if (seat_backend && setenv("LIBSEAT_BACKEND", seat_backend, 1) < 0) {
        perror("x12: setenv LIBSEAT_BACKEND");
        return EXIT_FAILURE;
    }
    if ((tty || direct) && !check_active_vt())
        return EXIT_FAILURE;
    if (tty && !configure_tty(drm_device))
        return EXIT_FAILURE;

    struct x12_server server = {.nested_wayland = nested_wayland};
    struct wlr_keyboard headless_keyboard = {0};
    wl_list_init(&server.terminals);
    server.display = wl_display_create();
    if (!server.display)
        return EXIT_FAILURE;

    int status = EXIT_FAILURE;
    struct x12_fbdev *fbdev = NULL;
    struct x12_x11 *x11 = NULL;
    struct wl_event_loop *loop = wl_display_get_event_loop(server.display);
    struct vt_log_mirror log_mirror = {.console = -1};
    start_log_mirror(&log_mirror, loop);
    struct wl_event_source *interrupt =
        wl_event_loop_add_signal(loop, SIGINT, stop_server, server.display);
    struct wl_event_source *terminate =
        wl_event_loop_add_signal(loop, SIGTERM, stop_server, server.display);
    struct startup_session startup = {.display = server.display, .server = &server};
    struct wl_event_source *child = wl_event_loop_add_signal(loop, SIGCHLD, session_exited, &startup);
    if (!interrupt || !terminate || !child)
        goto cleanup;

    if (direct) {
        fbdev = x12_fbdev_create(&server, loop, nvidia);
        server.direct = fbdev;
        if (!fbdev)
            goto cleanup;
    } else {
        server.backend = tty ? wlr_backend_autocreate(loop, &server.session) :
                               x12_virtual_create(loop);
    }
    if (!server.backend) {
        fputs(tty ? "x12: could not initialize the TTY backend; see the seat, DRM and libinput messages above\n" :
                    "x12: could not open parent display (use --tty or --headless)\n", stderr);
        goto cleanup;
    }
    server.backend_destroy.notify = backend_destroy;
    wl_signal_add(&server.backend->events.destroy, &server.backend_destroy);
    server.renderer = tty ? wlr_renderer_autocreate(server.backend) :
                             wlr_pixman_renderer_create();
    if (!server.renderer && tty && !getenv("WLR_RENDERER")) {
        wlr_log(WLR_INFO, "%s", "Automatic renderer initialization failed; trying Pixman on the existing KMS backend");
        server.renderer = wlr_pixman_renderer_create();
    }
    if (!server.renderer) {
        fputs("x12: could not initialize the renderer\n", stderr);
        goto cleanup;
    }
    server.allocator = wlr_allocator_autocreate(server.backend, server.renderer);
    if (!server.allocator) {
        fputs("x12: could not allocate buffers for the selected renderer and output backend\n",
              stderr);
        goto cleanup;
    }
    if (!wlr_renderer_init_wl_display(server.renderer, server.display) ||
        !wlr_compositor_create(server.display, 5, server.renderer) ||
        !wlr_subcompositor_create(server.display) ||
        !x12_viewporter_init(server.display) ||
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
    bool parent_socket = private_socket && *private_socket;
    /* Do not let unrelated Xorg clients on another VT auto-discover wayland-0. */
    if ((direct || tty) && !parent_socket) {
        snprintf(private_name, sizeof(private_name), "x12-vt-%ld", (long)getpid());
        private_socket = private_name;
    }
    /* Connect to the host before binding a guest socket. Otherwise a stale
     * WAYLAND_DISPLAY could resolve to our own not-yet-running server. */
    if (!wlr_backend_start(server.backend)) {
        fputs("x12: could not start the display and input backend\n", stderr);
        goto cleanup;
    }
    if (direct) {
        if (!x12_fbdev_add_output(fbdev))
            goto cleanup;
    } else if (headless) {
        /* There is no host seat to supply the keymap and keyboard enter
         * serials used by Wayland clients for selection ownership. */
        static const struct wlr_keyboard_impl keyboard = {.name = "X12 headless keyboard"};
        wlr_keyboard_init(&headless_keyboard, &keyboard, keyboard.name);
        wl_signal_emit_mutable(&server.backend->events.new_input, &headless_keyboard.base);
        x12_virtual_add(server.backend, 1024, 768);
    } else if (!tty && !x12_parent_start(&server, getenv("WAYLAND_DISPLAY") || getenv("WAYLAND_SOCKET"))) {
        fputs("x12: could not open parent window (use --tty or --headless)\n", stderr);
        goto cleanup;
    }
    if (!server.output_count) {
        fputs("x12: no usable output\n", stderr);
        goto cleanup;
    }

    const char *socket = private_socket && *private_socket ?
        (wl_display_add_socket(server.display, private_socket) == 0 ? private_socket : NULL) :
        wl_display_add_socket_auto(server.display);
    if (!socket) {
        fputs("x12: could not create a Wayland socket in XDG_RUNTIME_DIR\n", stderr);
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

    printf("%s=%s\n", parent_socket ? "X12_PARENT_WAYLAND_DISPLAY" : "WAYLAND_DISPLAY", socket);
    if (x11)
        printf("DISPLAY=:%d\n", x12_x11_display_number(x11));
    fflush(stdout);
    if (session_command && !start_session(&startup, session_command, socket, x11, nested_wayland))
        goto cleanup;
    if (nested_wayland && !x12_x11_export_session(x11, startup.pid))
        goto cleanup;
    if (!x12_terminal_init(&server, socket, terminal))
        goto cleanup;
    wl_display_run(server.display);
    status = x12_fbdev_failed(fbdev) ? EXIT_FAILURE : startup.status;

cleanup:
    x12_terminal_finish(&server);
    if (child)
        wl_event_source_remove(child);
    if (startup.pid > 0)
        kill(-startup.pid, SIGTERM);
    x12_parent_stop(&server);
    if (headless_keyboard.impl) wlr_keyboard_finish(&headless_keyboard);
    /* Unmapping Wayland clients can still send crossing events to the X11 root. */
    wl_display_destroy_clients(server.display);
    x12_x11_destroy(x11);
    if (server.backend)
        wlr_backend_destroy(server.backend);
    x12_fbdev_destroy(fbdev);
    if (server.session)
        wlr_session_destroy(server.session);
    x12_cursor_finish(&server);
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
    finish_log_mirror(&log_mirror);
    wl_display_destroy(server.display);
    if (startup_log)
        fclose(startup_log);
    return status;
}
