# X12

X12 is an experimental display server. It composites native Wayland and X11
windows in one scene and routes basic pointer and keyboard input to the
focused window.

![Nested Sway with a Wayland app beside a native X11 window](docs/x12-nested-sway.png)

On the left, Sway runs as a Wayland client of X12 and displays
`weston-simple-shm`. On the right, a minimal XCB window manager positions a
native X11 client on the same X12 output.
[Mixed window and popup demo](docs/x12-mixed-screenshot.png) ·
[X11 protocol query demo](docs/x12-native-screenshot.png)

## Build and run

On Debian 13, install a C17 compiler and the build dependencies:

```sh
sudo apt install build-essential meson ninja-build pkg-config libwayland-dev \
  wayland-protocols libwlroots-0.18-dev libxkbcommon-dev libpixman-1-dev libdrm-dev libfreetype-dev x11proto-dev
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
The prototype supports software compositing, XDG popups, maximization and fullscreen.
Wayland clients can exchange regular clipboard and primary selection contents.
They can use `wp_presentation` to receive feedback from the output backend. On the nested X11 path, wlroots schedules frames through X Present.
Physical display synchronization depends on the parent display stack.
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
X11 clients can intern atoms and share window properties. A manager can select
substructure redirection on the root and approve or replace map and configure
requests. The compositor also sends basic structure and property notifications.
The default TrueColor colormap supports color allocation, lookup and queries.
Named colors use the system X11 RGB database when available. X11 clients can
query the active keyboard's first two groups and their first two levels, plus
the modifier key mapping.

The endpoint accepts Unix socket connections from the server's own user,
using peer credentials. It opens no TCP socket. The virtual X screen is
currently independent of output geometry.

The X11 protocol handlers are part of X12. X.Org and XLibre serve as
references for request behavior and window lifecycle. The build uses standard
X11 protocol headers for constants.

## Run Sway inside X12

After building X12, use the launch script from a graphical session:

```sh
./tools/run-sway --terminal
```

The script uses Python 3 and Sway. On an X11 desktop it opens Xephyr, which
provides shared pixmaps for the nested X12 output. Install Foot if using
`--terminal`. Mod+Enter opens another Foot window and Mod+Shift+E closes
the nested session. The script prints the X12 display addresses and Sway IPC
socket.

For a manual launch, start X12 with a visible parent display and pass the
Wayland socket name it prints to Sway:

```sh
printf '%s\n' 'xwayland disable' 'output WL-1 mode --custom 500x400' > x12-sway.conf
WAYLAND_DISPLAY=wayland-0 WLR_BACKENDS=wayland WLR_RENDERER=pixman \
  sway -c "$PWD/x12-sway.conf"
```

Use Sway's own Wayland socket for applications inside the nested session.
This configuration was verified with `weston-simple-shm` while a native X11
window was mapped on the same X12 output.

## Run i3 on X12

Start X12 with `--x11`. Use the X11 display number it prints to start i3
with a minimal config:

```sh
printf '%s\n' 'font pango:monospace 9' 'default_border pixel 0' \
  'default_floating_border pixel 0' > /tmp/x12-i3.conf
DISPLAY=:90 i3 -c /tmp/x12-i3.conf
```

i3 4.24 tiled two native X11 demo clients in one workspace and changed their
focus through the X11 API. This config avoids core fonts and titlebar rendering.
Standard i3 decoration drawing and shortcut grabs need additional X11 support.
Set `X12_X11_DEBUG=1` when starting X12 to log X11 protocol errors.

With i3 running, open Xeyes on the native X11 display and Foot on the
Wayland socket reported by the same X12 process:

```sh
DISPLAY=:90 xeyes +render +shape -bw 0
WAYLAND_DISPLAY=wayland-1 foot
```

Xeyes uses core X11 ellipse drawing in this mode. X12 reads the `fixed`, `5x7`, `10x20` and `nil2` bitmap fonts from Debian's
`xfonts-base` package at runtime. The X11 keyboard grab supports asynchronous
grabs on a client's own visible window.

## Desktop session milestones

1. **X11 window management.** The root event flow supports i3 tiling, reparenting,
   a save set and per-client event masks. Add selections and keyboard grabs to
   support more window manager behavior.
2. **X11 application support.** Extend drawable and graphics context handling
   for pixmaps, fonts, full keyboard mapping and grabs. Verify a terminal can
   draw and receive input under an existing X11 window manager.
3. **Nested Wayland session.** The software-rendered Sway session starts and
   displays an application. Expand input and buffer compatibility for broader
   desktop workloads.

The Wayland compositor uses libwayland and wlroots. The wlroots TinyWL example
was used as a reference for XDG configuration, scene composition and input
routing.
