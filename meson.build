project('x12', 'c', version: '0.2.0',
  default_options: ['c_std=c17', 'warning_level=3'])

wayland_server = dependency('wayland-server', version: '>=1.23')
wayland_protocols = dependency('wayland-protocols')
wlroots = dependency('wlroots-0.18', version: '>=0.18.2')
xkbcommon = dependency('xkbcommon')
pixman = dependency('pixman-1')
scanner = find_program('wayland-scanner', native: true)

xdg_shell = custom_target('xdg-shell-header',
  input: wayland_protocols.get_variable(pkgconfig: 'pkgdatadir') / 'stable/xdg-shell/xdg-shell.xml',
  output: 'xdg-shell-protocol.h',
  command: [scanner, 'server-header', '@INPUT@', '@OUTPUT@'])

executable('x12',
  'src/server/main.c',
  'src/core/window.c',
  'src/input/input.c',
  'src/output/output.c',
  'src/wayland/xdg.c',
  xdg_shell,
  c_args: ['-DWLR_USE_UNSTABLE'],
  dependencies: [wayland_server, wlroots, xkbcommon, pixman],
  install: true)
