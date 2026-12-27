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
  libdrm-dev libfreetype-dev x11proto-dev libvulkan-dev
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
native resolution. Pixman composes the desktop. A worker uploads the latest
frame to Vulkan while the main thread continues processing input. Display
refresh and application frame rates can differ.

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
work independently of the output backend. Without a selection, the system
GLX loader chooses the driver. On Debian, install `mesa-utils` for glxinfo
and glxgears, and `libglx-mesa0` and `libgl1-mesa-dri` for Mesa.

```sh
./startx12 --headless --mesa -- glxinfo -B
./startx12 --headless --nvidia-glx -- glxinfo -B
./startx12 --nvidia -- glxgears
```

X12 implements a subset of GLX for direct client rendering with one
double-buffered 24-bit TrueColor visual. Pixels travel through core X11 image
requests, which can limit frame rates. Present supports configuration events
only. Indirect GLX, pbuffers, GLX pixmaps, DRI3 and PresentPixmap are
unsupported. The GLX flags do not enable GPU compositing in X12.

To check actual presentation, install `libgl-dev` and `libx11-dev`, then run
the following test. It reads back a red frame and a green frame from the
X11 window and prints `GLX OK` on success.

```sh
cc tools/glx-smoke.c -o build/glx-smoke -lGL -lX11
./startx12 --headless --mesa -- build/glx-smoke
./startx12 --headless --nvidia-glx -- build/glx-smoke
```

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
server does not listen on TCP. X11 extensions and clipboard integration
between protocols are still incomplete.
