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
jsonc = dependency('json-c')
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
  ['src/main.c', 'src/damage.c', 'src/view.c', 'src/xdg.c', 'src/xwayland.c',
   'src/layer.c', 'src/cursor.c', 'src/workspace.c', 'src/keybind.c',
   'src/render.c', 'src/wobbly.c', 'src/ipc.c', 'src/config.c',
   'src/output.c', 'src/input.c', 'src/session.c', 'src/deco.c',
   'src/wallpaper.c', 'src/gl.c', 'src/snapshot.c', 'src/text.c', 'src/effect.c',
   # effects register themselves: adding one is adding its file here
   'src/effects/shadows.c', 'src/effects/wobbly.c', 'src/effects/open_close.c',
   'src/effects/zoom.c', 'src/effects/scale.c', 'src/effects/expo.c',
   'src/effects/cube.c', 'src/effects/hud.c', 'src/effects/dim_inactive.c',
   'src/effects/magic_lamp.c', 'src/effects/burn.c',
   'src/effects/wall.c', 'src/effects/water.c',
   'src/effects/blur.c', 'src/effects/switcher.c',
   'src/effects/annotate.c', 'src/effects/color_filter.c'] + proto_src,
  dependencies: [wlroots, wayland_server, xkbcommon, glesv2, egl, pixman, xcb, xcb_icccm,
    libinput, pangocairo, gdk_pixbuf, jsonc, math],
  install: true)

executable('wompizctl', 'tools/wompizctl.c', install: true)
# the settings app (Python, GTK 4, libadwaita): needs nothing to build
install_data('tools/wompiz-settings', install_dir: get_option('bindir'),
  install_mode: 'rwxr-xr-x')
install_data('wompiz-settings.desktop',
  install_dir: get_option('datadir') / 'applications')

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
