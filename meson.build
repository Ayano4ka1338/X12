project('x12', 'c', version: '0.3.0',
  default_options: ['c_std=c17', 'warning_level=3', 'buildtype=debugoptimized'])

wayland_server = dependency('wayland-server', version: '>=1.23')
wayland_client = dependency('wayland-client')
wayland_protocols = dependency('wayland-protocols')
wlroots = dependency('wlroots-0.18', version: '>=0.18.2')
xkbcommon = dependency('xkbcommon')
pixman = dependency('pixman-1')
xproto = dependency('xproto')
xcb = dependency('xcb')
xcb_shm = dependency('xcb-shm')
drm = dependency('libdrm')
zlib = dependency('zlib')
threads = dependency('threads')
vulkan = dependency('vulkan', required: false)
scanner = find_program('wayland-scanner', native: true)

primary_xml = wayland_protocols.get_variable(pkgconfig: 'pkgdatadir') / 'unstable/primary-selection/primary-selection-unstable-v1.xml'
primary_header = custom_target('primary-selection-header',
  input: primary_xml, output: 'primary-server.h',
  command: [scanner, 'server-header', '@INPUT@', '@OUTPUT@'])
primary_code = custom_target('primary-selection-code',
  input: primary_xml, output: 'primary-server.c',
  command: [scanner, 'private-code', '@INPUT@', '@OUTPUT@'])

presentation_xml = wayland_protocols.get_variable(pkgconfig: 'pkgdatadir') / 'stable/presentation-time/presentation-time.xml'
presentation_header = custom_target('presentation-time-header',
  input: presentation_xml, output: 'presentation-server.h',
  command: [scanner, 'server-header', '@INPUT@', '@OUTPUT@'])
presentation_client = custom_target('presentation-time-client-header',
  input: presentation_xml, output: 'presentation-client.h',
  command: [scanner, 'client-header', '@INPUT@', '@OUTPUT@'])
presentation_code = custom_target('presentation-time-code',
  input: presentation_xml, output: 'presentation-server.c',
  command: [scanner, 'private-code', '@INPUT@', '@OUTPUT@'])

viewport_xml = wayland_protocols.get_variable(pkgconfig: 'pkgdatadir') / 'stable/viewporter/viewporter.xml'
viewport_header = custom_target('viewporter-header',
  input: viewport_xml, output: 'viewporter-server.h',
  command: [scanner, 'server-header', '@INPUT@', '@OUTPUT@'])
viewport_code = custom_target('viewporter-code',
  input: viewport_xml, output: 'viewporter-server.c',
  command: [scanner, 'private-code', '@INPUT@', '@OUTPUT@'])

relative_xml = wayland_protocols.get_variable(pkgconfig: 'pkgdatadir') / 'unstable/relative-pointer/relative-pointer-unstable-v1.xml'
relative_header = custom_target('relative-pointer-header',
  input: relative_xml, output: 'relative-pointer-server.h',
  command: [scanner, 'server-header', '@INPUT@', '@OUTPUT@'])
relative_code = custom_target('relative-pointer-code',
  input: relative_xml, output: 'relative-pointer-server.c',
  command: [scanner, 'private-code', '@INPUT@', '@OUTPUT@'])
constraints_xml = wayland_protocols.get_variable(pkgconfig: 'pkgdatadir') / 'unstable/pointer-constraints/pointer-constraints-unstable-v1.xml'
constraints_code = custom_target('pointer-constraints-code',
  input: constraints_xml,
  output: 'pointer-constraints-server.c',
  command: [scanner, 'private-code', '@INPUT@', '@OUTPUT@'])

constraints_client = custom_target('pointer-constraints-client',
  input: constraints_xml, output: 'pointer-constraints-client.h',
  command: [scanner, 'client-header', '@INPUT@', '@OUTPUT@'])

constraints_header = custom_target('pointer-constraints-header',
  input: constraints_xml,
  output: 'pointer-constraints-unstable-v1-protocol.h',
  command: [scanner, 'server-header', '@INPUT@', '@OUTPUT@'])

xdg_output_xml = wayland_protocols.get_variable(pkgconfig: 'pkgdatadir') / 'unstable/xdg-output/xdg-output-unstable-v1.xml'
xdg_output_header = custom_target('xdg-output-server-header',
  input: xdg_output_xml, output: 'xdg-output-server.h',
  command: [scanner, 'server-header', '@INPUT@', '@OUTPUT@'])
xdg_output_code = custom_target('xdg-output-server-code',
  input: xdg_output_xml, output: 'xdg-output-server.c',
  command: [scanner, 'private-code', '@INPUT@', '@OUTPUT@'])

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
xdg_decoration_server = custom_target('xdg-decoration-server-header',
  input: xdg_decoration_xml, output: 'xdg-decoration-server.h',
  command: [scanner, 'server-header', '@INPUT@', '@OUTPUT@'])
legacy_decoration_header = custom_target('legacy-decoration-header',
  input: 'protocols/server-decoration.xml', output: 'legacy-decoration-server.h',
  command: [scanner, 'server-header', '@INPUT@', '@OUTPUT@'])
legacy_decoration_code = custom_target('legacy-decoration-code',
  input: 'protocols/server-decoration.xml', output: 'legacy-decoration.c',
  command: [scanner, 'private-code', '@INPUT@', '@OUTPUT@'])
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

layer_shell_client = custom_target('layer-shell-client-header',
  input: 'protocols/wlr-layer-shell-unstable-v1.xml',
  output: 'layer-shell-client.h',
  command: [scanner, 'client-header', '@INPUT@', '@OUTPUT@'])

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

management_header = custom_target('output-management-header',
  input: 'protocols/output-management.xml', output: 'output-management-server.h',
  command: [scanner, 'server-header', '@INPUT@', '@OUTPUT@'])
management_code = custom_target('output-management-code',
  input: 'protocols/output-management.xml', output: 'output-management.c',
  command: [scanner, 'private-code', '@INPUT@', '@OUTPUT@'])

screencopy_header = custom_target('screencopy-header',
  input: 'protocols/screencopy.xml', output: 'screencopy-server.h',
  command: [scanner, 'server-header', '@INPUT@', '@OUTPUT@'])
screencopy_code = custom_target('screencopy-code',
  input: 'protocols/screencopy.xml', output: 'screencopy.c',
  command: [scanner, 'private-code', '@INPUT@', '@OUTPUT@'])

executable('x12',
  'src/output/screencopy.c', screencopy_header, screencopy_code,
  control_header, control_code,
  'src/server/main.c',
  'src/server/terminal.c',
  'src/core/window.c',
  'src/core/pixels.c',
  'src/core/geometry.c',
  'src/input/input.c',
  'src/input/seat.c',
  'src/input/pointer.c',
  'src/input/keyboard.c',
  'src/input/cursor.c',
  'src/input/theme.c',
  'src/output/output.c',
  'src/output/frame.c',
  'src/output/management.c', management_header, management_code,
  'src/output/layout.c',
  xdg_output_header, xdg_output_code,
  'src/output/virtual.c',
  'src/output/parent.c',
  'src/output/parent_x11.c',
  'src/output/parent_wayland.c',
  'src/output/compose.c',
  'src/output/scene.c',
  'src/output/detect.c',
  'src/output/fbdev.c',
  'src/output/nvidia.c',
  'src/wayland/xdg.c',
  'src/wayland/pointer.c',
  'src/wayland/selection.c', primary_header, primary_code,
  'src/wayland/presentation.c',
  presentation_header, presentation_client, presentation_code,
  'src/wayland/viewport.c',
  viewport_header, viewport_code,
  relative_header, relative_code, constraints_code,
  'src/wayland/surface.c',
  'src/wayland/layer.c',
  layer_shell, layer_shell_client, layer_shell_code,
  'src/wayland/export.c',
  xdg_client_header, xdg_client_code,
  'src/wayland/decoration.c',
  xdg_decoration_header, xdg_decoration_code, xdg_decoration_server,
  legacy_decoration_header, legacy_decoration_code,
  'src/x11/server.c',
  'src/x11/atoms.c',
  'src/x11/colors.c',
  'src/x11/keyboard.c',
  'src/x11/font.c',
  'src/x11/properties.c',
  xdg_shell,
  constraints_header, constraints_client,
  c_args: [vulkan.found() ? '-DX12_VULKAN=1' : '-DX12_VULKAN=0', '-DWLR_USE_UNSTABLE', '-DX12_VERSION="@0@"'.format(meson.project_version())],
  dependencies: [wayland_server, wayland_client, wlroots, xkbcommon, pixman, xproto, xcb, xcb_shm, drm, zlib, threads, vulkan],
  install: true)

install_data('startx12', 'tools/x12-portal', install_dir: get_option('bindir'), install_mode: 'rwxr-xr-x')
