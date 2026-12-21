# X12

X12 is an experimental display server with a planned shared window model for
native Wayland clients and rootless Xwayland windows.

## Build and run

Install a C17 compiler, Meson, Ninja, pkg-config, and the Wayland development
headers (`libwayland-dev` on Debian). X12 currently requires Wayland 1.23 or newer.

```sh
meson setup build
meson compile -C build
./build/x12
```

Run as your regular user with a writable, private `XDG_RUNTIME_DIR`. The server
prints the selected `WAYLAND_DISPLAY` name. Use that name with the same
`XDG_RUNTIME_DIR` when connecting a client.

The current milestone accepts Wayland connections and exposes `wl_shm`.
Window creation, display output, input, and X11 support are future milestones.
