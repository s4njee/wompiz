wayland_client = dependency('wayland-client')
wl_protocol_dir = wayland_protos.get_variable('pkgdatadir')
xdg_shell_xml = wl_protocol_dir / 'stable/xdg-shell/xdg-shell.xml'

xdg_shell_client_h = custom_target('xdg-shell-client-header',
  input: xdg_shell_xml,
  output: 'xdg-shell-client-protocol.h',
  command: [scanner, 'client-header', '@INPUT@', '@OUTPUT@'])
xdg_shell_code = custom_target('xdg-shell-code',
  input: xdg_shell_xml,
  output: 'xdg-shell-protocol.c',
  command: [scanner, 'private-code', '@INPUT@', '@OUTPUT@'])

solid_client = executable('solid-client',
  ['solid-client.c', xdg_shell_client_h, xdg_shell_code],
  dependencies: [wayland_client])

test_wobbly = executable('test-wobbly',
  ['test-wobbly.c', '../src/wobbly.c'] + proto_src,
  dependencies: [wlroots, wayland_server, glesv2, pixman, xcb, xcb_icccm, math])
test('wobbly', test_wobbly, suite: 'unit')

python = find_program('python3')
test('headless', python,
  args: [files('headless_test.py'), wompiz, solid_client],
  suite: 'headless',
  timeout: 120,
  is_parallel: false)
