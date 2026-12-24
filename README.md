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
all options. The launcher accepts a desktop alias or a command with arguments.

```sh
./startx12 xfce4
./startx12 --xephyr i3
./startx12 --xephyr --terminal sway
./startx12 --headless
```

Desktop aliases include XFCE, Openbox, i3, Sway, and labwc. With Xephyr, press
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
`/tmp/X12.log.*` automatically. To include terminal output and messages from
session programs in one file:

```sh
./startx12 --xephyr --debug sway > /tmp/x12-debug.log 2>&1
```

X12 reports `DISPLAY` and `WAYLAND_DISPLAY` for connecting clients. The X11
server does not listen on TCP. X11 extensions and clipboard integration
between protocols are still incomplete.
