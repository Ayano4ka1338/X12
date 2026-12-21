# X12

X12 is an experimental display server with a shared stacking model for native
Wayland and planned native X11 windows. The current version displays Wayland
toplevels and routes pointer and keyboard input to them.

## Build and run

On Debian 13, install a C17 compiler and the build dependencies:

```sh
sudo apt install build-essential meson ninja-build pkg-config libwayland-dev \
  wayland-protocols libwlroots-0.18-dev libxkbcommon-dev libpixman-1-dev
meson setup build
meson compile -C build
./build/x12
```

X12 needs a private writable `XDG_RUNTIME_DIR`. It opens a window on the parent
Wayland display if `WAYLAND_DISPLAY` is set, or on the parent X11 display if
`DISPLAY` is set. Use `./build/x12 --headless` to run a virtual 1024×768 output.
The nested X11 output is a client of the parent X server.

In a second terminal with the same `XDG_RUNTIME_DIR`, use the socket name
reported by X12:

```sh
WAYLAND_DISPLAY=wayland-1 weston-simple-shm
```

New toplevels are placed with an offset and stacked above earlier windows.
Click an exposed part of a window to raise it and give it keyboard focus.
The prototype supports software compositing and basic toplevels. Popup
management, interactive move and resize, and direct DRM output are pending.

## Native X11

The native X11 frontend will build a dedicated DDX against an X.Org or XLibre
server tree. X.Org 21.1 on Debian is the initial build reference. Compare the
chosen server releases before carrying patches between them, since internal
interfaces differ. For example, XLibre's Xvfb passes the screen configuration
through an `AddScreen` closure and labels wheel buttons on its virtual pointer.

Xvfb shows how to initialize a software screen with `fbScreenInit`. Xephyr
shows how to track updates with Damage. In a mixed session, use redirected
window pixmaps and report updates for each window so that X11 and Wayland
windows can interleave in the same stack. In an X11 session, a regular X11 window
manager must be able to own the root window and control placement. The
compositor needs distinct policy modes for those two cases.

The first X11 milestone is an X.Org framebuffer screen with its own local
`DISPLAY`, socket authorization, and software rendering. A regular X client
must connect, draw and receive input. The mixed-session milestone adds
individual redirected X11 windows to the shared stack and verifies focus
transitions between X11 and Wayland. X12 currently accepts Wayland clients.

The compositor uses libwayland and wlroots directly. The wlroots TinyWL example
was used as a reference for XDG configuration, scene composition and input
routing.
