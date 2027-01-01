# X12

X12 is an experimental display server that runs native X11 and Wayland clients
in one compositor. In nested Sway sessions, X11 windows participate in tiling
and floating through a Wayland bridge. Xwayland is not required.

![i3 on X12 with X11 and Wayland clients](docs/x12-terminals.png)

## Build

On Debian 13, install the dependencies and build with Meson.

```sh
sudo apt install build-essential meson ninja-build pkg-config libwayland-dev \
  wayland-protocols libwlroots-0.18-dev libxkbcommon-dev libpixman-1-dev \
  libxcb1-dev libxcb-shm0-dev libdrm-dev zlib1g-dev xfonts-base x11proto-dev libvulkan-dev
meson setup build
meson compile -C build
```

## Run

X12 needs a private, writable `XDG_RUNTIME_DIR`. Run `./startx12 --help` for
all options. Pass an installed session ID, a session `.desktop` file, or an
executable with arguments. IDs are filenames without `.desktop` in the
`xsessions` and `wayland-sessions` directories under the XDG data paths.
Reading session entries requires Python 3 and `dbus-run-session`.

```sh
./startx12 xfce
./startx12 --xephyr i3
./startx12 --xephyr --terminal sway
./startx12 --headless
```

A Wayland session entry enables the native X11 bridge automatically. Use
`--nested-wayland -- COMMAND` for a custom Wayland compositor command, or
`--wayland` for Wayland without native X11. Disable Xwayland in the nested
compositor’s own configuration if it would otherwise replace `DISPLAY`.

With Xephyr, press
**Ctrl+Shift** inside its window to capture or release host input. Use
`--terminal` to open xfce4-terminal at startup or **Super+Enter** to open it
during the session.

## Automatic GPU selection

From an active Linux TTY, run the session directly as your regular user.

```sh
./startx12 i3
```

X12 reads the bound kernel drivers and connector status from sysfs. AMD
(amdgpu or radeon), Intel (i915 or xe) and Nouveau use DRM/KMS. On systems
with multiple GPUs, a connected KMS output takes priority. A proprietary
NVIDIA GPU without a connected KMS output uses the Vulkan display backend
and defaults to NVIDIA GLX. The startup log lists the detected driver and
output backend. Inside an existing graphical session, X12 stays nested.

To explicitly request direct output or select a specific backend, use

```sh
./startx12 --tty --elogind i3
./startx12 --fbdev --elogind sway
```

`--tty` uses the same automatic driver selection. Use
`--tty --drm-device /dev/dri/cardN` to force DRM/KMS on a specific card,
or `--nouveau` to select a card already using Nouveau. `--fbdev` requires
write access to `/dev/fb0` and uses software rendering. Tearing is possible
when the framebuffer driver lacks display synchronization.

## Native NVIDIA output without DRM mode setting

Build with `libvulkan-dev` and install the proprietary NVIDIA Vulkan driver.
First check the display, mode, queue and upload memory without changing the
active monitor. The probe stops before creating a presentation swapchain.

```sh
./startx12 --nvidia-probe
```

To force the Vulkan backend manually, run one of these commands from an
active Linux VT with a free display and an available seat.

```sh
./startx12 --nvidia --elogind i3
./startx12 --nvidia --mesa --elogind xfce
```

X12 uses Vulkan `VK_KHR_display` directly. This path requires neither Xorg
nor access to `/dev/fb0`. It leaves the kernel settings unchanged and can
run with `nvidia_drm.modeset=0` when the driver exposes a usable display.
If another session owns the monitor, the probe may succeed while swapchain
creation fails. X12 reports the Vulkan error and exits in that case.

The NVIDIA backend starts at the highest refresh rate reported for the
native resolution. A worker uploads the latest complete frame to Vulkan
while the main thread processes input. X12 uses a separate transfer queue
when available and tracks changes for each swapchain image. After the first
full upload, X12 transfers disjoint changes in one copy command. If the
region exceeds 32 rectangles, X12 uses its bounding box to limit the cost
of tracking and submitting updates. Presentation uses MAILBOX when
available and FIFO otherwise. If acquisition times out, the worker retries
unless a newer frame is ready. Display refresh and application frame rates
can differ.

Headless, NVIDIA and fbdev sessions share X12's virtual output, monotonic
frame clock and two memory buffers. X12 composites visible, changed regions
directly from packed shared-memory buffers. It supports RGB565 and BGR565,
the eight 8888 layouts and the four 2101010 layouts. The compositor converts
10-bit channels to 8 bits for the destination page. X12 checks the mapped
format and row stride before accessing pixels and rejects overlapping CPU
access to the same buffer. Client buffer providers still handle mapping
and synchronization. X12 implements
`wp_viewporter` for client cropping and scaling. Source rectangles are checked
on surface commit after applying the buffer transform and scale. The software
compositor samples rotated and mirrored buffers with nearest or bilinear
filtering. On virtual outputs X12 combines the client viewport with integer
or fractional output scaling, rotation and reflection in a single pass.
Adjacent layers share rounded pixel edges. X11 root captures use logical
coordinates. Screencopy regions use the underlying buffer orientation.
These paths do not require a parent X server. The virtual clock measures
software frame delivery, not physical scanout.

Nested sessions use X12's own Wayland and X11 clients. Wayland uses shared
buffers, frame callbacks and buffer release events. X11 uses XCB with Present
and shared pixmaps when available. Without shared pixmaps, X12 uploads the
pixels to the parent server. Without Present, X12 uses CopyArea and cannot
guarantee synchronization with scanout. In both sessions the parent controls
presentation timing. The reported virtual refresh rate is nominal.

X12 implements `wp_presentation` and tracks feedback by surface commit and
output frame. X12 queues feedback, pointer constraint changes and layer
settings by commit number. Changes on synchronized subsurfaces wait until
the parent applies the corresponding commit.

Nested Wayland sessions request host feedback on demand when
the parent uses the monotonic clock. Otherwise nested sessions estimate
presentation time from frame completion and report an unknown refresh
interval. Headless sessions use the configured virtual frame period.

X12 manages monitor placement, publishes logical geometry through
`xdg-output` versions 1–3 and positions menus relative to their parent.
Pointer movement and popup placement use the same monitor boundaries.
Layer surfaces and screen captures resolve output bindings against the
current layout. X12 groups version 3 geometry updates with the corresponding
`wl_output.done` event.
X12 implements `zwlr_output_manager_v1` versions 1–4. Display settings
clients can test a configuration before applying it. Changing a mode through
RandR updates Wayland clients and invalidates outstanding configurations.
The virtual output advertises the same resolutions and refresh rates to both
protocols. Headless sessions also accept custom Wayland modes. A zero
refresh request keeps the current refresh rate. RandR lists the custom
mode while it is active. Disabling an output remains unsupported.

X12 handles `xdg-decoration` and KDE server decoration requests. It selects
server frames for XDG windows managed through the X11 window manager and
client frames otherwise. X12 computes window bounds from committed, mapped
subsurfaces and clips the client geometry to those bounds. Window content
and nested menus have separate origins so shadows do not displace submenus.
Only pointer presses on the toplevel or its mapped subsurfaces can start a
client-requested move or resize.
X12 tracks changes per buffer and composites the software cursor on native
virtual frames. Moving the cursor repaints its previous and current bounds.
X12 coalesces repaint requests into one callback per output. If a frame
is already in flight, the next repaint waits for backend completion.
Headless outputs wake on the frame timer and nested outputs wake when
the parent is ready. Each native frame holds a reference to its pixel
page until submission finishes, including across mode changes. Overlapping
screen captures keep composition enabled until the last capture ends.
On native frames X12 transfers the damage region directly,
transforming rectangles only for rotated or flipped outputs. Buffers
outside the target or entirely covered by opaque layers do not force a
switch to the fallback renderer.
The first frame back on that renderer repaints the whole output.

X12 maintains its own X11 window hierarchy and stacking order. Tree queries,
visibility, coordinate translation and nested X11 exports use that hierarchy.
X12 resolves relative and absolute window positions in the mixed X11 and
Wayland stack. The shared render tree applies the resulting order and tracks
damage. X11 rectangle fills and clears accumulate clipped damage bounds
until the next frame. X12 walks enabled subtrees in paint order to deliver
presentation feedback on each buffer's primary output. Committed Wayland
frame callbacks for surfaces and the cursor share one timestamp per output frame.
X12 draws X11 backgrounds, borders and screen blanking as solid colors
during native composition. Each fill uses one pixel for the shared render
tree. Unpainted backgrounds retain their input bounds without a pixel buffer.

X12 still requires wlroots for the scene tree and its damage events, core
Wayland objects, XDG shell, seat and output integration, backend mode testing
and DRM/KMS. Physical DRM/KMS outputs and visible unsupported buffers use
the wlroots renderer. Physical outputs and the fallback renderer use the
wlroots output cursor API.

When switching with Ctrl+Alt+Fn, X12 releases the NVIDIA display before
requesting the VT switch and restores the selected mode on return.
Direct sessions use their own Wayland socket so applications on other VTs
do not discover X12 through the default socket.

## Resolution and refresh rate

On a single NVIDIA or DRM/KMS output, run `xrandr` in an X12 terminal.
Choose the connected output and a listed mode and refresh rate. For example,

```sh
xrandr --query
xrandr --output DP-4 --mode 1920x1080 --rate 300
xrandr --current
```

The asterisk marks the active rate. If the driver supplies no connector
name, use the name printed by xrandr (usually `X12-1`). The NVIDIA probe
also lists driver modes. If a hardware mode change fails, X12 tries to
restore the previous mode. Session startup commands such as i3's `exec xrandr`
can override the default.

Nested sessions follow the host window size. The fbdev backend keeps its
existing framebuffer mode. Headless output has virtual modes for testing.
Run `tools/randr-smoke` with xrandr and xdpyinfo installed to test mode
changes on an isolated virtual display.

## Native X11 GLX

`--nvidia-glx` selects NVIDIA for GLX clients. It is the default with
`--nvidia`. Use `--mesa` for software rendering with Mesa. Both flags also
work independently of the output backend. X12 advertises Mesa to GLVND by default. On Debian, install `mesa-utils` for glxinfo
and glxgears, and `libglx-mesa0` and `libgl1-mesa-dri` for Mesa.

```sh
./startx12 --headless --mesa -- glxinfo -B
./startx12 --headless --nvidia-glx -- glxinfo -B
./startx12 --nvidia -- glxgears
```

X12 implements direct GLX with single- and double-buffered 24-bit
TrueColor visuals and offscreen pbuffers. On NVIDIA, the GLVND vendor
list also includes Mesa so clients in a sandbox can use an available
driver. Pixels travel through core X11 or MIT-SHM image requests. Clients
can enable BIG-REQUESTS to send up to 32 MiB per request. X12 can receive
a full-window 24-bit ZPixmap directly into a reusable buffer. The previous
frame stays visible until the complete request arrives. X12 also assembles
consecutive full-width strips. On virtual outputs, an opaque X12 buffer covering the
screen at native size can bypass composition when no cursor or overlay
covers it. On devices supporting `VK_EXT_external_memory_host`, the NVIDIA
presenter can import aligned, reusable X12 frames as Vulkan transfer sources.
Other frames use a staging buffer. This saves a CPU copy on output. GPU
readback by the client and transfer through the X11 socket still cost time.
Present supports configuration events
only. Indirect GLX, GLX pixmaps, DRI3 and PresentPixmap are
unsupported. The GLX flags do not enable GPU compositing in X12.

To check actual presentation, install `libgl-dev` and `libx11-dev`, then run
the following test. It reads back a red frame and a green frame from the
X11 window and a blue pixel from a single-buffered pbuffer. It prints
`GLX OK` on success.

```sh
cc tools/glx-smoke.c -o build/glx-smoke -lGL -lX11
./startx12 --headless --mesa -- build/glx-smoke
./startx12 --headless --nvidia-glx -- build/glx-smoke
```

## Desktop applications

X11 sessions export both `DISPLAY` and `WAYLAND_DISPLAY`. Wayland clients
such as foot can start directly in i3. X12 keeps `X12_WAYLAND_DISPLAY`
as an alias for the same socket. Steam requires the X11
endpoint. X12 supports X-Resource client ID queries and MIT-SHM image
transfers with System V segments. Shared pixmaps are unsupported.

X12 accepts up to 128 simultaneous X11 connections. Applications such as
OBS and Steam can each open several connections for plugins and helpers.

In i3, X12 requests a floating window without an extra border through i3
IPC when a normal X11 window requests both an undecorated frame via
`_MOTIF_WM_HINTS` and user positioning via `WM_NORMAL_HINTS` (`USPosition`).
This lets applications such as Steam move their own windows. The request
is sent once, so users can switch the window back to tiling.
For these windows, when a separate X11 client renders the frame, X12
reserves five pixels inside each edge for resizing. Dragging a corner
changes both dimensions. The opposite edges stay fixed and the window's
minimum size applies. The middle third of the title strip (rows 5–29)
also supports moving the window when the renderer grabs the pointer.
Both operations use window manager geometry requests. The XFCE outline
move mode uses root XOR rectangles.

X12 reads Xcursor themes directly, including inherited themes and animated
cursors. It honors `XCURSOR_THEME`, `XCURSOR_PATH` and `XCURSOR_SIZE` (24 by
default). The core theme uses the installed cursor.pcf.gz font, including
its masks and hotspots. X12 draws built-in shapes for missing cursors.
Applications can supply Wayland cursor surfaces. X12 samples shared-memory
cursors directly into the sprite, including cropping, rotation and scaling.
GPU-only images and released sources can still use texture readback.
X12 tracks cursor visibility per output. A client binding an output after
its cursor becomes visible receives an enter event on the new binding.
Updating the cursor image alone leaves existing bindings unchanged.

Native X11 pointer grabs can confine the cursor to the visible bounds of
a window. Empty bitmap cursor masks hide the pointer during capture.
An X11 application exported to a Wayland compositor can confine the
pointer to its own toplevel when the compositor supports pointer
constraints. The compositor controls activation on focus changes.
X12 implements the Wayland relative pointer and pointer constraints
protocols. A locked pointer delivers relative motion without moving the
cursor. Confinement follows the motion path through the surface input
region so that large deltas cannot skip over gaps. Region updates and
cursor position hints take effect on surface commit.

X12 manages keyboard and pointer focus for Wayland surfaces and delegates
explicit grabs to their protocol handlers. Keyboard focus carries the held
keys and current modifiers. When the pointer crosses between surfaces of
one client, X12 groups leave and enter in one frame. Dismissing an XDG
menu restores pointer focus under the cursor without waiting for motion.
X12 sends pointer motion and scroll frames to focused Wayland clients.
X12 also dispatches buttons, keys and modifiers. Multiple bindings of
the same input device in one client share an event serial. X12 tracks
consecutive serials as ranges per seat client, including across 32-bit
wraparound. Clipboard and primary selection requests must come from the
focused client and pass the seat's serial check. Only the press
that started a pointer grab can authorize a drag, move or resize, and
its serial expires when that button is released.
Both axes of a scroll gesture share a frame. Version 8 and newer pointers
receive high-resolution wheel units. Older pointers and X11 windows
accumulate partial wheel steps independently on each axis. A direction
change discards an unfinished step.

X12 announces seat capabilities as devices connect and disconnect.
Plugging in an additional keyboard leaves focus and the active keyboard
unchanged until input arrives. X12 sends updated keymaps and repeat
settings to Wayland clients when the active device changes. X11 and
Wayland share the set of held keys across keyboards. Holding Shift on one
keyboard affects typing on another, including after a focus change.
When multiple devices hold the same key or mouse button, clients receive
one press and a release when the last device lets go or disconnects.
X12 cancels pointer grabs on session deactivation or loss of the pointer
capability.

The XKEYBOARD interface exposes the active keyboard map, modifiers,
state notifications and per-client detectable repeat. As with core X11,
the map covers the first two layouts and two levels per key. X12 accepts
component-based XKB keymaps from `setxkbmap` via GetKbdByName. Layout
switching follows the supplied XKB options. New keyboards inherit the map,
and X11 and Wayland clients on the X12 seat receive the updated layout.
X12 prepares the XKB state for every keyboard before publishing a new
map. If preparation fails, all keyboards keep their previous map. The
devices share a sealed keymap file and retain independent key and lock
state. X12 owns the virtual keyboards for headless and nested sessions.
In nested sessions X12 tracks key transitions on a single keyboard. It
uses the Wayland host's modifier state until a guest selects its own
keymap. The guest then computes modifiers and layout changes locally.
Host repeat settings apply to both X11 and Wayland clients, including
when the Wayland host disables repeat.
Run `tools/layout-smoke` with Xvfb, xdotool, i3, setxkbmap and GTK 3 Python
bindings to test both protocols on an isolated display.

X12 negotiates XInput 2.0 with a master pointer and keyboard and two
source devices. Window subscriptions distinguish physical input from
master device events. It supports raw motion, key and button subscriptions,
window events, pointer queries, warps and active grabs. Asynchronous XI2
passive key and button grabs share the core grab tables and report
conflicts per modifier. Device hierarchy changes, touch devices and
synchronous XI2 passive grabs remain unsupported.

Captured mouse motion defaults to one output count per input count.
In nested Sway, X12 uses the hidden cursor and relative pointer subscription
to detect capture. To calibrate a measured difference, set
`X12_CAPTURE_SCALE` before starting X12. Divide the physical distance for
a full turn on X12 by the distance on Xorg with the same game settings.
For example, 36 cm versus 30 cm gives `X12_CAPTURE_SCALE=1.2 ./startx12 sway`.
This scales relative input during capture and leaves desktop motion alone.

OBS can start in X11 sessions. Per-window capture via XComposite is unsupported.

Run `flameshot gui` inside the session. X11 root image reads capture the
composed desktop without the cursor. Wayland sessions started by `startx12`
use a private D-Bus session and a Screenshot portal backend. Install
`dbus-daemon`, `xdg-desktop-portal`, `python3-dbus`, `python3-gi` and
`grim` for this path. The desktop list includes `sway` for older clients
that detect screencopy support by desktop name. Use trusted clients only.
Local clients can read the screen through X11 or Wayland screencopy.
X12 serves `zwlr_screencopy_manager_v1` versions 1–3, including region capture
and damage tracking per client and output. Native virtual frames are copied
from the composed page. For captures without the cursor, X12 saves the
requested background under the pointer before drawing it. All readers of
that frame share the saved pixels. X11 and Wayland captures can read packed
CPU buffers directly. GPU copies use the renderer's DMA-BUF interface.

Desktop sessions use a private D-Bus for display-dependent services.
If the user already has a document portal mounted at `$XDG_RUNTIME_DIR/doc`,
X12 connects the session's desktop portal to that service over the inherited
user bus or `$XDG_RUNTIME_DIR/bus`. This requires Python GObject bindings
and a reachable user bus. File selection stays on the session display.

With `libx11-dev` and `libxext-dev`, test concurrent connections, pointer propagation and capture
on an isolated display. Run the second test inside a separate X12 i3
session with focus following the mouse.

```sh
cc tools/x11-smoke.c -o build/x11-smoke -lX11 -lXext
./startx12 --headless -- build/x11-smoke
build/x11-smoke --i3
```

With `libxi-dev`, verify XI2 device discovery, pointer grabs and fractional
warps on an isolated display.

```sh
cc tools/xi2-smoke.c -o build/xi2-smoke -lXi -lX11
./startx12 --headless -- build/xi2-smoke
```

In an isolated interactive X12 session, run `build/xi2-smoke --wheel`
and scroll one step up, then one down. The test checks the physical and
master press/release sequence under a pointer grab and rejects duplicate
core button events.

## Diagnostics

The startup banner reports the log path. Server debug messages go to
`/tmp/X12.log.*` automatically. In `--tty`, `--nvidia` and `--fbdev` modes, the log is also shown live on the active
VT. Messages written while the VT is inactive stay in the file. With
`--debug`, the live output includes debug messages. Shell redirections still apply. To capture the output
of a nested session:

```sh
./startx12 --xephyr --debug sway > /tmp/x12-debug.log 2>&1
```

X12 reports `DISPLAY` and `WAYLAND_DISPLAY` for connecting clients. The X11
server does not listen on TCP. Some X11 extensions remain incomplete.

X12 implements `wl_data_device_manager` versions 1–3 and shares the regular
clipboard between native X11 and Wayland clients.
Text and MIME types such as `image/png` transfer on demand, with X11 INCR
for large payloads. Keep the copying application running until paste completes.
X12 implements `zwp_primary_selection_device_manager_v1` and bridges PRIMARY
(middle-click selection) separately between X11 and Wayland. Only the
Wayland client with keyboard focus receives offers. Changing the owner or
losing focus invalidates old offers. The headless seat supplies a virtual
keyboard so clients receive a keymap and focus serials without a host display.
Nested sessions such as Sway share the regular clipboard through
`zwlr_data_control_manager_v1`. Version 2 also bridges PRIMARY independently
when the nested compositor supports it. Transfers pass file descriptors
directly between clients without staging a second copy in the bridge.
Qt services activated by the private D-Bus outside a nested desktop prefer X11
when both displays exist, because they lack a Wayland input serial. An explicit
`QT_QPA_PLATFORM` takes precedence. Desktop applications retain their own backend.

X12 manages visibility of layer surfaces, drag icons and their committed
subsurfaces. It maps children before announcing the parent and hides the
parent before its children.

Native Wayland clients can drag data between surfaces with the mouse.
X12 negotiates the MIME type and action, draws the drag icon outside the
input hit test and keeps the selected offer available for reads after
the drop. Escape cancels an active drag. In an X11 window manager such as
i3, the Xdnd bridge supports copying data in both directions between X11
windows and managed Wayland toplevels. It uses XdndSelection independently
of PRIMARY and CLIPBOARD. Cross-protocol moves and touch drags are unsupported.

Run `/usr/bin/python3 tools/clipboard-smoke.py` from the project root to
test UTF-8 and large PNG transfers in both directions. The isolated test
uses Xvfb, xclip, GTK 3 Python bindings, dbus-run-session and ImageMagick.
