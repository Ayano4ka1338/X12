# X12

X12 is an experimental display server. It composites native Wayland and X11
windows in one scene and routes basic pointer and keyboard input to the
focused window.

![Wayland toplevel and popup alongside a native X11 window](docs/x12-mixed-screenshot.png)

The Wayland toplevel and its popup are on the left. The X11 client on the right
draws a border with `PolyFillRectangle` and uploads its image with `PutImage`.
[Earlier protocol demo](docs/x12-native-screenshot.png) shows `xdpyinfo` querying
the native X11 socket.

## Build and run

On Debian 13, install a C17 compiler and the build dependencies:

```sh
sudo apt install build-essential meson ninja-build pkg-config libwayland-dev \
  wayland-protocols libwlroots-0.18-dev libxkbcommon-dev libpixman-1-dev libdrm-dev x11proto-dev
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
The prototype supports software compositing, basic toplevels and XDG popups.
Interactive move and resize and direct DRM output are pending.

## Native X11

Start both protocols in the same process with:

```sh
./build/x12 --x11
```

Add `--headless` to check the protocol sockets without a parent display.

The server prints its Wayland socket name and the allocated X11 display number.
Use the reported display number in another terminal, for example:

```sh
xdpyinfo -display :90
```

The X11 endpoint supports one TrueColor screen, borderless root-child windows,
mapping and destruction, geometry and tree queries, plus `Expose`.
Clients can fill rectangles or upload 24-bit ZPixmap images through a basic
graphics context. Windows share the Wayland scene and support click-to-focus,
pointer motion, buttons and key events when the client selects those events.

The endpoint accepts Unix socket connections from the server's own user,
using peer credentials. It opens no TCP socket. The virtual X screen is
currently independent of output geometry.

The X11 protocol handlers are part of X12. X.Org and XLibre serve as
references for request behavior and window lifecycle. The build uses standard
X11 protocol headers for constants.

## Desktop session milestones

1. **X11 window management.** Add child windows, atoms, properties, geometry
   changes and root substructure redirection. Verify an X11 window manager can
   manage an application through the X12 display.
2. **X11 application support.** Extend drawable and graphics context handling
   for pixmaps, drawing, keyboard mapping and grabs. Verify a terminal can
   draw and receive input under that window manager.
3. **Nested Wayland session.** Add the output, buffer and input capabilities
   needed by a nested Wayland compositor. Verify that Sway can start with X12
   as its parent display and host a Wayland application.

The Wayland compositor uses libwayland and wlroots. The wlroots TinyWL example
was used as a reference for XDG configuration, scene composition and input
routing.
