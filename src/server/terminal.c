#define _POSIX_C_SOURCE 200809L
#include "server.h"
#include "../x11/server.h"
#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/wait.h>
#include <unistd.h>

struct terminal_process {
    struct wl_list link;
    pid_t pid;
};

void x12_terminal_reap(struct x12_server *server)
{
    struct terminal_process *process, *next;
    wl_list_for_each_safe(process, next, &server->terminals, link) {
        if (waitpid(process->pid, NULL, WNOHANG) == process->pid) {
            wl_list_remove(&process->link);
            free(process);
        }
    }
}

bool x12_terminal_open(struct x12_server *server)
{
    const char *socket = server->nested_wayland ? x12_x11_export_display(server->x11) : server->terminal_socket;
    if (!socket)
        return false;
    struct terminal_process *process = calloc(1, sizeof(*process));
    if (!process)
        return false;
    bool native_wayland = !server->x11 || server->nested_wayland;
    char display[32], wayland[256], x12_wayland[256], native_display[48];
    snprintf(display, sizeof(display), "DISPLAY=:%d", server->x11 ? x12_x11_display_number(server->x11) : 0);
    snprintf(wayland, sizeof(wayland), "WAYLAND_DISPLAY=%s", socket);
    snprintf(x12_wayland, sizeof(x12_wayland), "X12_WAYLAND_DISPLAY=%s", socket);
    snprintf(native_display, sizeof(native_display), "X12_NATIVE_DISPLAY=:%d", server->x11 ? x12_x11_display_number(server->x11) : 0);
    char *args[28];
    size_t argc = 0;
    args[argc++] = "env";
    args[argc++] = "-u"; args[argc++] = "DISPLAY";
    args[argc++] = "-u"; args[argc++] = "WAYLAND_SOCKET";
    args[argc++] = "-u"; args[argc++] = "XAUTHORITY";
    args[argc++] = "-u"; args[argc++] = "SESSION_MANAGER";
    args[argc++] = "-u"; args[argc++] = "X12_PARENT_SOCKET";
    args[argc++] = "-u"; args[argc++] = "X12_WAYLAND_DISPLAY";
    args[argc++] = wayland;
    if (!native_wayland)
        args[argc++] = x12_wayland;
    if (server->x11) {
        args[argc++] = display;
        args[argc++] = native_display;
    }
    args[argc++] = native_wayland ? "XDG_SESSION_TYPE=wayland" : "XDG_SESSION_TYPE=x11";
    args[argc++] = "XDG_CURRENT_DESKTOP=X12:sway";
    args[argc++] = native_wayland ? "GDK_BACKEND=wayland" : "GDK_BACKEND=x11";
    char *portal = getenv("X12_PORTAL_HELPER");
    if (portal && access(portal, X_OK) == 0 && access("/usr/bin/dbus-run-session", X_OK) == 0) {
        args[argc++] = portal;
        args[argc++] = "--session";
    } else if (access("/usr/bin/dbus-run-session", X_OK) == 0) {
        args[argc++] = "/usr/bin/dbus-run-session";
        args[argc++] = "--";
    }
    args[argc++] = "xfce4-terminal";
    args[argc++] = "--disable-server";
    args[argc] = NULL;
    int error = x12_spawn_session_program(&process->pid, args);
    if (error) {
        fprintf(stderr, "x12: could not start terminal (%d)\n", error);
        free(process);
        return false;
    }
    wl_list_insert(&server->terminals, &process->link);
    return true;
}

static int start_terminal(void *data)
{
    struct x12_server *server = data;
    if (server->nested_wayland && !x12_x11_export_ready(server->x11)) {
        wl_event_source_timer_update(server->terminal_timer, 100);
        return 0;
    }
    x12_terminal_open(server);
    return 0;
}

bool x12_terminal_init(struct x12_server *server, const char *socket, bool autostart)
{
    server->terminal_socket = socket;
    struct wl_event_loop *loop = wl_display_get_event_loop(server->display);
    if (autostart) {
        server->terminal_timer = wl_event_loop_add_timer(loop, start_terminal, server);
        if (!server->terminal_timer)
            return false;
        wl_event_source_timer_update(server->terminal_timer, 250);
    }
    return true;
}

void x12_terminal_finish(struct x12_server *server)
{
    if (server->terminal_timer) wl_event_source_remove(server->terminal_timer);
    struct terminal_process *process, *next;
    wl_list_for_each_safe(process, next, &server->terminals, link) {
        kill(-process->pid, SIGTERM);
        wl_list_remove(&process->link);
        free(process);
    }
}
