# wompiz

A Compiz-style Wayland compositor built on wlroots 0.20. It draws everything
itself with OpenGL ES so it can do the classic Compiz effects:

- **Wobbly windows**: windows are a spring mesh that bends when you drag them
  and jiggles when you let go or maximize.
- **Desktop cube**: 4 workspaces on a rotating cube with a reflection.
  Spin it with the keyboard, or grab it with the mouse and throw it around.
- **Expo**: zoom out to see every workspace, then drag windows between them.
- **Scale**: spread out every window on the workspace and pick one.
- **Zoom**: magnify the screen around the pointer.
- Open/close animations, soft drop shadows, per-window opacity, and a
  procedural aurora wallpaper with its own colour on each workspace.

## Build

Needs `wlroots-0.20` (built with Xwayland), `wayland-server`,
`wayland-protocols`, `xkbcommon`, `libinput`, `xcb`, `xcb-icccm`, `glesv2`,
`pixman-1`, `meson` and `ninja`. Running X11 apps also needs the `Xwayland` binary.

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

Super is the Windows/logo key.

| Keys | Action |
| --- | --- |
| Super+Return | terminal |
| Super+D | launcher (fuzzel, wofi, tofi, bemenu or rofi) |
| Super+Q | close window |
| Super+H | minimize (bring it back with scale, Alt+Tab or a taskbar) |
| Super+Up / Super+F | maximize / fullscreen |
| Super+drag | move window (wobbly) |
| Super+right-drag | resize window |
| Ctrl+Alt+Left/Right | rotate the cube (add Shift to take the window along) |
| Ctrl+Alt+drag | spin the cube by hand, release to snap |
| Super+1..4 | go to workspace (Super+Shift+1..4 sends the window there) |
| Super+E | expo; click a workspace or drag windows between them |
| Super+Tab or Super+W | scale; click a window to pick it |
| Alt+Tab | cycle windows |
| Super+scroll | zoom the screen |
| Super+Shift+scroll | window opacity |
| Esc | leave expo/scale |
| Super+Esc | take shortcuts back from an app that inhibits them (VMs, remote desktops) |
| 3-finger swipe left/right | turn the cube |
| 4-finger swipe up / down | expo / scale (or close them) |
| Super+Shift+E or Ctrl+Alt+Backspace | quit |

## Settings

wompiz reads an INI file from `$WOMPIZ_CONFIG`, else
`$XDG_CONFIG_HOME/wompiz/config` (normally `~/.config/wompiz/config`).
[`config.example`](config.example) lists every key: outputs (mode, scale,
rotation, position), keyboard layout and repeat, touchpad and mouse
settings, wobbly tuning, terminal, launcher and autostart commands.
Mistakes are logged and skipped. Changes need a restart for now. Monitors can
also be changed live with `wlr-randr` or `kanshi`.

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

- Windows: xdg-shell, xdg-decoration (client-side), xdg-activation,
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

## Not done yet

- Server-side decorations: apps draw their own title bars
- Remappable keys, and reloading the config without a restart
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
  and scale, DPMS, hotplug and a config file. It needs a GPU render node and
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
echo "expo toggle" | socat - UNIX-CONNECT:$WOMPIZ_SOCK
```

Commands: `expo on|off|toggle`, `scale on|off|toggle`, `workspace N`,
`rotate left|right`, `zoom F`, `windows`, `state`, `outputs`,
`move X Y TITLE`, `minimize TITLE`, `activate TITLE`, `warp X Y`,
`idle` (replies once animations finish), `quit`. The tests also use
`output-add W H` and `output-remove NAME`. `src/ipc.c` documents the reply
formats.

## Layout

- `src/main.c`: server setup, windows, pointer, keybindings, xdg-shell,
  layer-shell, Xwayland
- `src/output.c`: monitors: config, hotplug, wlr-randr, DPMS, scale
- `src/input.c`: keyboards, libinput settings, virtual input, pointer
  lock, gestures
- `src/session.c`: lock screen, idle, taskbars, workspaces, decorations,
  autostart
- `src/config.c`: the config file
- `src/render.c`: all GL drawing (windows, shadows, cube, expo, scale, zoom)
- `src/wobbly.c`: the spring-mesh model behind wobbly windows
- `src/ipc.c`: the control socket
- `tests/`: unit tests, the headless pixel tests, and the solid-colour test
  client
