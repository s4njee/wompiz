project('wompiz', 'c',
  version: '0.1.0',
  license: 'MIT',
  default_options: ['c_std=c11', 'warning_level=2', 'buildtype=debugoptimized'])

add_project_arguments(
  '-DWLR_USE_UNSTABLE',
  '-D_POSIX_C_SOURCE=200809L',
  '-Wno-unused-parameter',
  '-Wno-missing-field-initializers',
  '-Wno-sign-compare',
  language: 'c')

cc = meson.get_compiler('c')
wlroots = dependency('wlroots-0.20')
wayland_server = dependency('wayland-server')
wayland_protos = dependency('wayland-protocols')
xkbcommon = dependency('xkbcommon')
xcb = dependency('xcb')
xcb_icccm = dependency('xcb-icccm')
glesv2 = dependency('glesv2')
egl = dependency('egl')
pixman = dependency('pixman-1')
libinput = dependency('libinput')
pangocairo = dependency('pangocairo')
gdk_pixbuf = dependency('gdk-pixbuf-2.0')
math = cc.find_library('m')

scanner = find_program('wayland-scanner')
# server headers that wlroots' own headers include
protocols = [
  'protocols/wlr-layer-shell-unstable-v1.xml',
  'protocols/wlr-output-power-management-unstable-v1.xml',
]
proto_src = []
foreach p : protocols
  proto_src += custom_target(
    p.underscorify() + '_h',
    input: p,
    output: '@BASENAME@-protocol.h',
    command: [scanner, 'server-header', '@INPUT@', '@OUTPUT@'])
endforeach

wompiz = executable('wompiz',
  ['src/main.c', 'src/render.c', 'src/wobbly.c', 'src/ipc.c', 'src/config.c',
   'src/output.c', 'src/input.c', 'src/session.c', 'src/deco.c',
   'src/wallpaper.c'] + proto_src,
  dependencies: [wlroots, wayland_server, xkbcommon, glesv2, egl, pixman, xcb, xcb_icccm,
    libinput, pangocairo, gdk_pixbuf, math],
  install: true)

executable('wompizctl', 'tools/wompizctl.c', install: true)

install_data('wompiz.desktop',
  install_dir: get_option('datadir') / 'wayland-sessions')
# which xdg-desktop-portal backends to use (screen sharing via -wlr)
install_data('wompiz-portals.conf',
  install_dir: get_option('datadir') / 'xdg-desktop-portal')
install_data('config.example',
  install_dir: get_option('datadir') / 'doc' / 'wompiz')

if get_option('tests')
  subdir('tests')
endif
