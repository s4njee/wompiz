# wompiz

A Compiz-style Wayland compositor built on wlroots 0.20. It draws everything
itself with OpenGL ES so it can do the classic Compiz effects:

- **Wobbly windows**: windows are a spring mesh that bends when you drag them
  and jiggles when you let go or maximize.
- **Desktop cube**: 4 workspaces (3 to 8 if you like) on a rotating cube
  with a reflection.
  Spin it with the keyboard, or grab it with the mouse and throw it around.
- **Expo**: zoom out to see every workspace, then drag windows between them.
- **Scale**: spread out every window on the workspace and pick one.
- **Zoom**: magnify the screen around the pointer.
- **Title bars** drawn by wompiz, so they wobble and spin with the window.
- Open/close animations, soft drop shadows, per-window opacity, and a
  procedural aurora wallpaper with its own colour on each workspace (or
  your own images).

## Build

Needs `wlroots-0.20` (built with Xwayland), `wayland-server`,
`wayland-protocols`, `xkbcommon`, `libinput`, `xcb`, `xcb-icccm`, `glesv2`,
`pixman-1`, `pangocairo`, `gdk-pixbuf-2.0`, `meson` and `ninja`. Running X11 apps also needs the `Xwayland` binary.

```sh
meson setup build
ninja -C build
```

## Run

Nested in your current Wayland or X11 session (opens as a window):

```sh
./build/wompiz -s alacritty
```

From a TTY, as your desktop:

```sh
./build/wompiz
```

To pick it from a login screen, run `sudo ninja -C build install`. That
installs the binary, a `wompiz` session entry for your display manager, an
example config, and `wompiz-portals.conf`, which makes screen sharing use
`xdg-desktop-portal-wlr` (install that package too).

Options: `-c FILE` reads that config file, `-s CMD` runs a command at
startup, `-d` turns on debug logging, and `-D` runs a demo that cycles
through the effects on its own.

A typical session adds a bar, a lock screen and idle handling in the config's
`[autostart]` section, for example `waybar` and
`swayidle -w timeout 300 'swaylock -f' timeout 600 'wlopm --off \*' resume 'wlopm --on \*'`.

## Keys

Super is the Windows/logo key. These are the defaults; the `[keys]` section
of the config changes them (see [config.example](config.example)).

| Keys | Action |
| --- | --- |
| Super+Return | terminal |
| Super+D | launcher (fuzzel, wofi, tofi, bemenu or rofi) |
| Super+Q | close window |
| Super+H | minimize (bring it back with scale, Alt+Tab or a taskbar) |
| Super+Up / Super+F | maximize / fullscreen |
| Super+drag | move window (wobbly) |
| Super+right-drag | resize window |
| Ctrl+Alt+drag | spin the cube by hand, release to snap |
| Super+1..8 | go to workspace (Super+Shift+1..8 sends the window there) |
| Super+Left/Right, Ctrl+Alt+Left/Right | previous/next workspace (add Shift to take the window) |
| Super+E | expo; click a workspace or drag windows between them |
| Super+Tab or Super+W | scale; click a window to pick it |
| Alt+Tab | cycle windows |
| Super+scroll | zoom the screen |
| Super+Shift+scroll | window opacity |
| Esc | leave expo/scale |
| Super+Esc | take shortcuts back from an app that inhibits them (VMs, remote desktops) |
| 3-finger swipe left/right | turn the cube |
| 4-finger swipe up / down | expo / scale (or close them) |
| Super+Shift+R | reload the config |
| Super+Shift+P | frame-time overlay (what each frame costs) |
| Super+Shift+E or Ctrl+Alt+Backspace | quit |

Title bars: drag to move, double-click to maximize, drag an edge or corner
to resize, and the buttons minimize, maximize and close.

## Settings

wompiz reads an INI file from `$WOMPIZ_CONFIG`, else
`$XDG_CONFIG_HOME/wompiz/config` (normally `~/.config/wompiz/config`).
[`config.example`](config.example) lists every key: outputs (mode, scale,
rotation, position), keyboard layout and repeat, touchpad and mouse
settings, key bindings, number of workspaces, which effects are on, title
bar look, wallpaper images, wobbly tuning, terminal, launcher and autostart
commands. Mistakes are logged and skipped.

Saving the file applies it at once (autostart commands only run at login).
`wompizctl reload` or Super+Shift+R reload it by hand. Monitors can also be
changed live with `wlr-randr` or `kanshi`; a reload only touches monitors
whose section changed.

These environment variables override the file:

| Variable | Default | Meaning |
| --- | --- | --- |
| `WOMPIZ_TERMINAL` | first found of foot, kitty, alacritty… | Super+Return command |
| `WOMPIZ_LAUNCHER` | first found of fuzzel, wofi… | Super+D command |
| `WOMPIZ_WOBBLY_SPRING` | 380 | stiffness between mesh points (lower = floppier) |
| `WOMPIZ_WOBBLY_ANCHOR` | 30 | pull back to the window's real shape |
| `WOMPIZ_WOBBLY_FRICTION` | 7 | damping (lower = wobbles longer) |
| `WOMPIZ_ANIM_SPEED` | 1 | speed multiplier for all animations |

Without a `[keyboard]` section, the layout comes from the usual
`XKB_DEFAULT_LAYOUT`, `XKB_DEFAULT_VARIANT` and `XKB_DEFAULT_OPTIONS`
variables.

## X11 apps

X11 apps run through Xwayland, which starts the first time one connects.
`DISPLAY` is set for everything launched from wompiz. X11 windows get the
same effects as Wayland ones. Their menus and tooltips are drawn on top
without effects.

## Supported protocols

- Windows: xdg-shell, xdg-decoration and KDE server-decoration (server- or
  client-side), xdg-activation,
  viewporter, single-pixel-buffer, fractional-scale, presentation-time,
  content-type, tearing-control, cursor-shape
- Desktop: wlr-layer-shell (bars, launchers, wallpapers),
  ext-session-lock (swaylock, hyprlock), ext-idle-notify and idle-inhibit
  (swayidle), wlr-foreign-toplevel and ext-foreign-toplevel-list (taskbars),
  ext-workspace (workspace buttons in bars)
- Monitors: xdg-output, wlr-output-management (wlr-randr, kanshi),
  wlr-output-power (wlopm), wlr-gamma-control (gammastep, wlsunset)
- Capture: wlr-screencopy (grim), ext-image-copy-capture (screen sharing
  via xdg-desktop-portal-wlr)
- Input: pointer-constraints and relative-pointer (games), pointer-gestures,
  keyboard-shortcuts-inhibit, virtual-keyboard (wtype), virtual-pointer
- Clipboard: data-device, primary selection, data-control (clipboard
  managers)

## Performance

wompiz only draws when something changes, and then only the part that
changed: an idle desktop draws no frames, and typing in a terminal redraws
a fraction of a percent of the screen. While an effect is moving, whole
frames are drawn. A fullscreen game or video whose buffer fits the monitor
is handed to the display as it is (direct scan-out), with nothing composited.
The cube and expo draw their faces at half size while they move and sharp
once they stop.

Super+Shift+P shows what frames cost: CPU and GPU time, how much of the
screen was redrawn, and how (full, partial, scan-out, cube, expo).
`wompizctl stats` prints the same numbers.

Measured at 3840x2160 with two large windows on each of four workspaces
(GPU time per frame):

| | Radeon RX 9070 XT | Radeon 610M (iGPU) |
| --- | --- | --- |
| desktop, full redraw | 0.19 ms | 5.7 ms |
| cube turning | 0.40 ms | 9.8 ms |
| cube held still | 0.92 ms | 22.5 ms |

wompiz's own CPU time stays under 0.4 ms a frame.

For variable refresh rate, set `adaptive_sync = yes` on a monitor, or
`adaptive_sync = fullscreen` to turn it on only while a fullscreen window
covers it.

## Not done yet

- See [plan.md](plan.md) for the roadmap

## Tests

```sh
meson test -C build
```

This runs two suites:

- `unit`: wobbly physics tests. These need no GPU. They also check that hit testing can invert a wobbling window.
- `headless`: starts wompiz on the wlroots headless backend and checks grim
  screenshots pixel by pixel. It drives expo, scale and the cube through the
  control socket, and acts as real Wayland clients through
  [`tests/wl.py`](tests/wl.py) (a small pure-Python client): virtual
  keyboard and mouse, pointer lock, shortcut inhibiting, lock screen
  (including a crashing locker), idle, taskbar, workspaces, monitor rotation
  and scale, DPMS, hotplug, title bars, and a config file that is edited
  while running (keys, a six-sided cube, wallpapers, colours). It also checks
  that an idle desktop draws nothing, that partial redraws (on a rotated
  HiDPI output too) match a full redraw pixel for pixel, direct scan-out,
  the HUD, and half-size faces while expo moves. It needs a GPU render node and
  `grim`, and is skipped without them. Run some tests only with
  `python3 tests/headless_test.py build/wompiz build/tests/solid-client test_idle`.

For memory and undefined-behaviour checks:

```sh
meson setup build-asan -Db_sanitize=address,undefined -Db_lundef=false
meson test -C build-asan
```

## Control socket

wompiz listens on `$XDG_RUNTIME_DIR/wompiz.$WAYLAND_DISPLAY.sock` and exports
the path as `$WOMPIZ_SOCK`. It takes one command per line, and replies
`ok …` or `error …`:

```sh
wompizctl expo toggle
wompizctl reload
```

`wompizctl` is installed with wompiz; any tool that writes to a Unix socket
works too (`echo "expo toggle" | socat - UNIX-CONNECT:$WOMPIZ_SOCK`).

Commands: `expo on|off|toggle`, `scale on|off|toggle`, `workspace N`,
`rotate left|right`, `zoom F`, `windows`, `state`, `outputs`,
`move X Y TITLE`, `minimize TITLE`, `activate TITLE`, `warp X Y`,
`fullscreen TITLE`, `reload`, `hud on|off|toggle`, `stats`, `idle`
(replies once animations finish), `quit`. The tests also use
`output-add W H`, `output-remove NAME`, `cube ANGLE|release` and `damage`
(redraw everything). `src/ipc.c` documents the reply formats.

## Layout

- `src/main.c`: server setup, windows, pointer, keybindings, xdg-shell,
  layer-shell, Xwayland
- `src/output.c`: monitors: config, hotplug, wlr-randr, DPMS, scale
- `src/input.c`: keyboards, libinput settings, virtual input, pointer
  lock, gestures
- `src/session.c`: lock screen, idle, taskbars, workspaces, decorations,
  autostart
- `src/config.c`: the config file, key bindings, live reload
- `src/deco.c`: title bars (cairo/pango) and their hit testing
- `src/wallpaper.c`: image wallpapers (gdk-pixbuf)
- `tools/wompizctl.c`: command-line client for the control socket
- `src/render.c`: all GL drawing (windows, shadows, cube, expo, scale, zoom)
- `src/wobbly.c`: the spring-mesh model behind wobbly windows
- `src/ipc.c`: the control socket
- `tests/`: unit tests, the headless pixel tests, and the solid-colour test
  client
