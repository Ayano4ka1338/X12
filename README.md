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
  libdrm-dev libfreetype-dev x11proto-dev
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

From an active Linux TTY with elogind:

```sh
./startx12 --tty --elogind i3
./startx12 --fbdev --elogind sway
```

`--tty` requires a DRM/KMS device. Use `--drm-device /dev/dri/cardN` to select
one, or `--nouveau` to select a card already using Nouveau. `--fbdev` requires
write access to `/dev/fb0` and uses software rendering. Tearing is possible
when the framebuffer driver lacks display synchronization.

## Diagnostics

The startup banner reports the log path. Server debug messages go to
`/tmp/X12.log.*` automatically. In `--tty` and `--fbdev` modes, the log is also shown live on the active
VT. Messages written while the VT is inactive stay in the file. With
`--debug`, the live output includes debug messages. Shell redirections still apply. To capture the output
of a nested session:

```sh
./startx12 --xephyr --debug sway > /tmp/x12-debug.log 2>&1
```

X12 reports `DISPLAY` and `WAYLAND_DISPLAY` for connecting clients. The X11
server does not listen on TCP. X11 extensions and clipboard integration
between protocols are still incomplete.
