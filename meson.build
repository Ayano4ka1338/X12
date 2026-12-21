project('x12', 'c', version: '0.1.0',
  default_options: ['c_std=c17', 'warning_level=3'])

wayland_server = dependency('wayland-server', version: '>=1.23')

executable('x12', 'src/server/main.c',
  dependencies: wayland_server,
  install: true)
