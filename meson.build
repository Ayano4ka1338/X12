project('x12', 'c', version: '0.3.0',
  default_options: ['c_std=c17', 'warning_level=3', 'buildtype=debugoptimized'])

wayland_server = dependency('wayland-server', version: '>=1.23')
wayland_client = dependency('wayland-client')
wayland_protocols = dependency('wayland-protocols')
wlroots = dependency('wlroots-0.18', version: '>=0.18.2')
xkbcommon = dependency('xkbcommon')
pixman = dependency('pixman-1')
xproto = dependency('xproto')
drm = dependency('libdrm')
zlib = dependency('zlib')
threads = dependency('threads')
vulkan = dependency('vulkan', required: false)
scanner = find_program('wayland-scanner', native: true)

constraints_header = custom_target('pointer-constraints-header',
  input: wayland_protocols.get_variable(pkgconfig: 'pkgdatadir') / 'unstable/pointer-constraints/pointer-constraints-unstable-v1.xml',
  output: 'pointer-constraints-unstable-v1-protocol.h',
  command: [scanner, 'server-header', '@INPUT@', '@OUTPUT@'])

xdg_shell = custom_target('xdg-shell-header',
  input: wayland_protocols.get_variable(pkgconfig: 'pkgdatadir') / 'stable/xdg-shell/xdg-shell.xml',
  output: 'xdg-shell-protocol.h',
  command: [scanner, 'server-header', '@INPUT@', '@OUTPUT@'])

xdg_client_header = custom_target('xdg-shell-client-header',
  input: wayland_protocols.get_variable(pkgconfig: 'pkgdatadir') / 'stable/xdg-shell/xdg-shell.xml',
  output: 'xdg-shell-client-protocol.h',
  command: [scanner, 'client-header', '@INPUT@', '@OUTPUT@'])
xdg_client_code = custom_target('xdg-shell-client-code',
  input: wayland_protocols.get_variable(pkgconfig: 'pkgdatadir') / 'stable/xdg-shell/xdg-shell.xml',
  output: 'xdg-shell-client-protocol.c',
  command: [scanner, 'private-code', '@INPUT@', '@OUTPUT@'])

xdg_decoration_xml = wayland_protocols.get_variable(pkgconfig: 'pkgdatadir') / 'unstable/xdg-decoration/xdg-decoration-unstable-v1.xml'
xdg_decoration_header = custom_target('xdg-decoration-client-header',
  input: xdg_decoration_xml,
  output: 'xdg-decoration-client-protocol.h',
  command: [scanner, 'client-header', '@INPUT@', '@OUTPUT@'])
xdg_decoration_code = custom_target('xdg-decoration-client-code',
  input: xdg_decoration_xml,
  output: 'xdg-decoration-client-protocol.c',
  command: [scanner, 'private-code', '@INPUT@', '@OUTPUT@'])

layer_shell = custom_target('wlr-layer-shell-header',
  input: 'protocols/wlr-layer-shell-unstable-v1.xml',
  output: 'wlr-layer-shell-unstable-v1-protocol.h',
  command: [scanner, 'server-header', '@INPUT@', '@OUTPUT@'])

layer_shell_code = custom_target('wlr-layer-shell-code',
  input: 'protocols/wlr-layer-shell-unstable-v1.xml',
  output: 'wlr-layer-shell-unstable-v1-protocol.c',
  command: [scanner, 'private-code', '@INPUT@', '@OUTPUT@'])

control_header = custom_target('data-control-client-header',
  input: 'protocols/wlr-data-control-v1.xml',
  output: 'data-control-client-protocol.h',
  command: [scanner, 'client-header', '@INPUT@', '@OUTPUT@'])
control_code = custom_target('data-control-client-code',
  input: 'protocols/wlr-data-control-v1.xml',
  output: 'data-control-client-protocol.c',
  command: [scanner, 'private-code', '@INPUT@', '@OUTPUT@'])

executable('x12',
  control_header, control_code,
  'src/server/main.c',
  'src/server/terminal.c',
  'src/core/window.c',
  'src/core/pixels.c',
  'src/input/input.c',
  'src/output/output.c',
  'src/output/virtual.c',
  'src/output/compose.c',
  'src/output/scene.c',
  'src/output/detect.c',
  'src/output/fbdev.c',
  'src/output/nvidia.c',
  'src/wayland/xdg.c',
  'src/wayland/layer.c',
  layer_shell, layer_shell_code,
  'src/wayland/export.c',
  xdg_client_header, xdg_client_code,
  xdg_decoration_header, xdg_decoration_code,
  'src/x11/server.c',
  'src/x11/atoms.c',
  'src/x11/colors.c',
  'src/x11/keyboard.c',
  'src/x11/font.c',
  'src/x11/properties.c',
  xdg_shell,
  constraints_header,
  c_args: [vulkan.found() ? '-DX12_VULKAN=1' : '-DX12_VULKAN=0', '-DWLR_USE_UNSTABLE', '-DX12_VERSION="@0@"'.format(meson.project_version())],
  dependencies: [wayland_server, wayland_client, wlroots, xkbcommon, pixman, xproto, drm, zlib, threads, vulkan],
  install: true)

install_data('startx12', 'tools/x12-portal', install_dir: get_option('bindir'), install_mode: 'rwxr-xr-x')

gpu_probe = executable('detect-test', 'tests/detect.c', 'src/output/detect.c')
test('GPU selection', find_program('sh'), args: [files('tests/detect.sh'), gpu_probe])

font_test = executable('font-test', 'tests/font.c', 'src/x11/font.c', dependencies: zlib)
test('X11 bitmap fonts', font_test)

compose_test = executable('compose-test', 'tests/compose.c', 'src/output/compose.c', dependencies: pixman)
test('Output composition', compose_test)
