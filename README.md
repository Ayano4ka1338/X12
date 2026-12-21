# X12

X12 is an experimental display server. It composites Wayland windows and routes
pointer and keyboard input to them. Its experimental native X11 endpoint serves
connection setup and basic queries, preparing for X11 windows in the same scene.

![X12 displaying a Wayland demo beside native X11 screen information](docs/x12-native-screenshot.png)

`weston-simple-shm` runs inside X12 on the left. The host terminal on the
right shows `xdpyinfo` querying X12's native X11 socket.

## Build and run

On Debian 13, install a C17 compiler and the build dependencies:

```sh
sudo apt install build-essential meson ninja-build pkg-config libwayland-dev \
  wayland-protocols libwlroots-0.18-dev libxkbcommon-dev libpixman-1-dev x11proto-dev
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

Start both protocols in the same process with:

```sh
./build/x12 --headless --x11
```

The server prints its Wayland socket name and the allocated X11 display number.
Use the reported display number in another terminal, for example:

```sh
xdpyinfo -display :90
```

The X11 endpoint implements the X11.0 handshake, both wire byte orders, a
virtual root and TrueColor visual, basic screen and resource queries, and
creation and release of simple graphics contexts. It accepts Unix socket
connections from the server's own user, using peer credentials. It opens no
TCP socket. The virtual X screen is currently independent of output geometry.

The X11 protocol handlers are part of X12. X.Org and XLibre serve as
references for request behavior and window lifecycle. The build uses standard
X11 protocol headers for constants.

## Desktop session milestones

1. **X11 window lifecycle.** Implement resource IDs for windows and pixmaps,
   root and child geometry, mapping, stacking, properties and event masks.
   Verify that an X11 client can create an independently stacked window.
2. **X11 desktop session.** Add software drawing, input delivery, focus, grabs
   and root substructure redirection. Verify a small X11 window manager can
   manage an application through the X12 display.
3. **Nested Wayland session.** Add popup management and the output, buffer and
   input capabilities needed by a nested Wayland compositor. Verify that Sway
   can start with X12 as its parent display and host a Wayland application.
4. **Mixed desktop.** Verify that an X11 window and a Wayland toplevel
   independently participate in the same stack and receive focus and input.

The Wayland compositor uses libwayland and wlroots. The wlroots TinyWL example
was used as a reference for XDG configuration, scene composition and input
routing.
