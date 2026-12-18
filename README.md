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
`wayland-protocols`, `xkbcommon`, `xcb`, `xcb-icccm`, `glesv2`, `pixman-1`,
`meson` and `ninja`. Running X11 apps also needs the `Xwayland` binary.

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
installs the binary and a `wompiz` session entry for your display manager.

Options: `-s CMD` runs a command at startup, `-d` turns on debug logging, and
`-D` runs a demo that cycles through the effects on its own.

## Keys

Super is the Windows/logo key.

| Keys | Action |
| --- | --- |
| Super+Return | terminal |
| Super+D | launcher (fuzzel, wofi, tofi, bemenu or rofi) |
| Super+Q | close window |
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
| Super+Shift+E or Ctrl+Alt+Backspace | quit |

## Settings

Set these as environment variables:

| Variable | Default | Meaning |
| --- | --- | --- |
| `WOMPIZ_TERMINAL` | first found of foot, kitty, alacritty… | Super+Return command |
| `WOMPIZ_LAUNCHER` | first found of fuzzel, wofi… | Super+D command |
| `WOMPIZ_WOBBLY_SPRING` | 380 | stiffness between mesh points (lower = floppier) |
| `WOMPIZ_WOBBLY_ANCHOR` | 30 | pull back to the window's real shape |
| `WOMPIZ_WOBBLY_FRICTION` | 7 | damping (lower = wobbles longer) |
| `WOMPIZ_ANIM_SPEED` | 1 | speed multiplier for all animations |

Keyboard layout comes from the usual `XKB_DEFAULT_LAYOUT`,
`XKB_DEFAULT_VARIANT` and `XKB_DEFAULT_OPTIONS` variables.

## X11 apps

X11 apps run through Xwayland, which starts the first time one connects.
`DISPLAY` is set for everything launched from wompiz. X11 windows get the
same effects as Wayland ones. Their menus and tooltips are drawn on top
without effects.

## Supported protocols

xdg-shell, wlr-layer-shell (bars, launchers, wallpapers), xdg-output,
xdg-activation, viewporter, single-pixel-buffer, cursor-shape, screencopy
(grim works), clipboard, primary selection, and data-control (clipboard
managers).

## Not done yet

- Server-side decorations: apps draw their own title bars
- Output configuration (wlr-randr), rotated monitors, session lock, idle
- Minimize (the request is ignored)
- A config file

## Tests

```sh
meson test -C build
```

This runs two suites:

- `unit`: wobbly physics tests. These need no GPU.
- `headless`: starts wompiz on the wlroots headless backend, opens
  solid-colour test windows, drives expo, scale and the cube through the
  control socket, and checks grim screenshots pixel by pixel. It needs a
  GPU render node and `grim`, and is skipped without them.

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
`rotate left|right`, `zoom F`, `windows`, `idle` (replies once animations
finish), `quit`.

## Layout

- `src/main.c`: server setup, input, keybindings, xdg-shell, layer-shell
- `src/render.c`: all GL drawing (windows, shadows, cube, expo, scale, zoom)
- `src/wobbly.c`: the spring-mesh model behind wobbly windows
- `src/ipc.c`: the control socket
- `tests/`: unit tests, the headless pixel tests, and the solid-colour test
  client
