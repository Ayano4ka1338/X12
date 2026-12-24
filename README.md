# X12

X12 is an experimental display server. It composites native Wayland and X11
windows in one scene and routes basic pointer and keyboard input to the
focused window.

![i3 on X12 with xterm, Xeyes, and Wayland Foot](docs/x12-terminals.png)

Foot uses Wayland. Xeyes and xterm use native X11 on the same X12 output.
[Earlier Sway demo](docs/x12-nested-sway.png) ·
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

X12 needs a private writable `XDG_RUNTIME_DIR`.
It opens a window on the parent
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
X12 submits frames through the normal wlroots output frame callback without
requesting asynchronous page flips. Direct DRM can synchronize presentation
to the physical output. For nested sessions, the parent display server
controls final presentation to the monitor.
## Universal session launcher

Run X12 with both native X11 and Wayland enabled. The launcher finds the local
Meson build or an installed X12 executable:

```sh
./startx12
./startx12 xfce4
./startx12 openbox
./startx12 i3
./startx12 sway
./startx12 labwc
./startx12 foot
./startx12 xterm -fn fixed
./startx12 --tty --elogind xfce4
./startx12 --xephyr jwm
./startx12 --xephyr --terminal jwm
```

The Bash launcher starts desktop aliases in an independent D-Bus session.
For existing labwc XML configurations, it uses Perl with `XML::LibXML`. Other commands accept
arguments directly. X12 exits when the selected session exits. Without a
session argument, X12 runs until stopped. Use `--wayland` to disable native X11,
`--headless` for a virtual output, or `--help` for the full launcher options.
Use `--xephyr` on an X11 host without shared pixmaps or DRI3 support.
Xephyr is closed automatically with X12. Press Ctrl+Shift inside the Xephyr
window to capture or release the host keyboard and mouse. Capture lets nested
window managers receive shortcuts that the host would otherwise intercept.
Use `./startx12 --xephyr --grab-input sway` to capture input at startup
(requires `xdotool`). `--terminal` starts xfce4-terminal
from X12 itself. Super+Enter is a server shortcut in every session.
After `meson install -C build`, the launcher is available as `startx12` on PATH
when the installation prefix's binary directory is on PATH.

## Direct launch from a Linux TTY

Log in on an active VT (for example, switch with Ctrl+Alt+F2) and run
as your regular user:

```sh
meson compile -C build
./build/x12 --tty --x11
```

### OpenRC with elogind

Log in on the active VT as your regular user. The running elogind service
must recognize the login as a local session, and libseat must include its
`logind` backend. Check the session with `loginctl session-status`, then run:

```sh
./build/x12 --tty --elogind --session foot --debug
```

To start an application immediately on that VT:

```sh
./build/x12 --session foot
```

X12 selects direct output from a local VT when no parent display is set.
Add `--x11` to expose both sockets. For example,
`./build/x12 --tty --x11 --session i3` launches i3 on native X11
and also makes the Wayland socket available to applications it starts.
When the session command exits, X12 exits.

This mode uses the wlroots DRM/KMS and libinput backends through libseat.
It needs a KMS capable GPU, a connected output, and seat access through
the system's logind or seatd setup. The login session must provide a
writable `XDG_RUNTIME_DIR`.

X12 prints the Wayland socket and native X11 display. From another terminal
under the same user, with the same runtime directory, open a client using
the printed values (these names are examples):

```sh
WAYLAND_DISPLAY=wayland-1 foot
DISPLAY=:90 xterm
```

Switch back to the X12 VT to see the windows. Ctrl+Alt+F1 through
Ctrl+Alt+F12 switch virtual terminals.
To stop X12, send SIGTERM to its process from another terminal.

The native X11 screen still reports a fixed 1024×768 logical size.
Use a Wayland client to exercise native display modes.

### Other seat setups and DRM options

You do not need to install seatd if the system
already provides an active logind session. On systems using seatd, the daemon
must already be running and your user must be authorized to connect.
On a Linux system without a running seat service, use the packaged
`seatd-launch` helper from an active VT:

```sh
./tools/run-tty --session foot --debug
./tools/run-tty --x11 --session i3
```

Run these commands as your regular user. The helper must be installed with
the permissions provided by your distribution. It starts a temporary seat
service and launches X12 with your user privileges. The launcher creates a
private runtime directory if your login did not provide one.

On Linux, libseat can also be built with an embedded seat backend, which
runs without an external seatd or logind service:

```sh
./build/x12 --tty --builtin-seat --session foot --debug
```

This requires an active local VT and permission to open the console, DRM and
input devices. X12 has no privileged wrapper to grant those permissions.
Native X12 builds and device handling are currently verified only on Linux.

With several DRM cards, choose the KMS card connected to your monitor:

```sh
./build/x12 --tty --drm-device /dev/dri/card0 --x11 --debug
```

Use a `cardN` node from `/dev/dri`. Render nodes such as `renderD128` cannot
drive a monitor. The debug log shows seat/device errors and reports each enabled
output and its mode. If the card opens but atomic modesetting fails, add
`--legacy-kms` to use legacy KMS. This switch does not affect device discovery.

## Native X11

When an X11 window is resized, X12 retains the overlapping pixels and
initializes newly exposed pixels from the window background. Clients with
bit gravity receive Expose events only for the newly exposed regions.
Client drawing is available on the next normal output frame.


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

## Native X11 in nested Wayland sessions

After building X12, use the launch script from a graphical session:

```sh
./tools/run-sway --terminal
```

The script uses Python 3 and Sway. On an X11 desktop it opens Xephyr, which
provides shared pixmaps for the nested X12 output. Install xfce4-terminal if using
`--terminal`. Super+Enter is handled by X12. Sway retains its own other
keyboard bindings, including workspace switching and closing windows.

Both launchers load your Sway configuration or the system default. On an
X11 host, use `./tools/run-sway --grab-input --terminal` to send host-level
shortcuts to the nested session. To launch via `startx12`, run:

```sh
./startx12 sway
./startx12 --xephyr sway
./startx12 --xephyr --grab-input sway --terminal
```

The launcher enables native X11 and disables Sway's Xwayland integration.
X12 discovers the Wayland socket of the compositor it starts and exports each
ordinary X11 toplevel as an independent `xdg_toplevel`. The nested compositor
manages placement and focus; X12 handles X11 requests, drawable rendering and
input forwarding. Both protocols can share a workspace. The launcher reports
`WAYLAND_DISPLAY` for applications and `X12_PARENT_WAYLAND_DISPLAY` for the
nested compositor itself. The same server bridge can be used with other
compositors, for example:

```sh
./startx12 --xephyr labwc --terminal
./startx12 --nested-wayland <compositor-command>
```

A nested compositor must preserve X12's `DISPLAY` for transparent native X11
application launching. Distribution labwc builds with built-in Xwayland can
replace `DISPLAY`; the launcher disables its persistent Xwayland startup, and
X12's terminal always exports the native display. Other launchers in such a
labwc session can select the native display using `DISPLAY="$X12_NATIVE_DISPLAY"`.
A labwc build with Xwayland disabled avoids this external compositor limitation.
Open `xterm` from Sway to try it:

```sh
swaymsg exec xterm
swaymsg exec foot
```

The bridge currently covers ordinary X11 toplevels and their child windows.
Override-redirect menus, clipboard synchronization across the nested
compositor, and advanced X11 window-manager hints remain experimental.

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

The experimental native SYNC 3.1 counter, alarm, and fence handlers can be
activated with `X12_X11_SYNC=1`. They are disabled by default while
window-manager resize acknowledgement timeouts are being investigated.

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
