<div align="center">

# wompiz

**Compiz-style eye candy for Wayland.**

A wlroots compositor that draws every frame itself with OpenGL ES, so it can do the
classic Compiz effects: wobbly windows, the desktop cube, expo, magic lamp, burning
windows and more. Each effect can be switched on and off.

[![CI](https://github.com/s4njee/wompiz/actions/workflows/ci.yml/badge.svg)](https://github.com/s4njee/wompiz/actions/workflows/ci.yml)
[![License: MIT](https://img.shields.io/badge/license-MIT-blue.svg)](LICENSE)
![Version](https://img.shields.io/badge/version-0.1.0-informational)
![Status](https://img.shields.io/badge/status-pre--release-orange)
![Platform: Linux](https://img.shields.io/badge/platform-Linux-FCC624?logo=linux&logoColor=black)
<br>
![Wayland](https://img.shields.io/badge/Wayland-compositor-FFBC00?logo=wayland&logoColor=white)
![wlroots 0.20](https://img.shields.io/badge/wlroots-0.20-3c6eb4)
![OpenGL ES 2.0](https://img.shields.io/badge/OpenGL%20ES-2.0-5586A4?logo=opengl&logoColor=white)
![C11](https://img.shields.io/badge/C-11-A8B9CC?logo=c&logoColor=white)
![Meson](https://img.shields.io/badge/build-Meson-7a5af8)
![Xwayland](https://img.shields.io/badge/X11%20apps-Xwayland-555)
![Effects](https://img.shields.io/badge/effects-17-ff69b4)

<img src="docs/media/cube.gif" alt="Switching workspaces on the desktop cube, then grabbing it with the mouse and throwing it" width="720">

[Effects](#effects) ·
[Install](#install) ·
[Keys](#keys) ·
[Configuration](#configuration) ·
[Control socket](#control-socket) ·
[Writing an effect](#writing-an-effect) ·
[Roadmap](plan.md)

</div>

## Highlights

- **The Compiz classics, on Wayland.** Wobbly windows, the desktop cube with
  a reflection, expo, scale, magic lamp, burn, water, the shift switcher and
  more: 17 effects, each one file and each one a switch.
- **Fast.** It only draws what changed: an idle desktop draws no frames,
  typing in a terminal redraws a fraction of a percent of the screen, and a
  fullscreen game goes straight to the display. At 4K the cube turns in
  0.4 ms of GPU time on a Radeon RX 9070 XT.
- **A real desktop.** Bars, lock screens, idle, taskbars, screen sharing,
  monitor setup with `wlr-randr` or `kanshi`, gamma control, X11 apps through
  Xwayland, VRR and fractional scaling all work.
- **Easy to change.** A settings app (GTK 4 and libadwaita), a plain config
  file that reloads when you save it, and a control socket with JSON.
- **Tested.** A headless test suite drives wompiz as real Wayland clients
  and checks its screenshots pixel by pixel on a real GPU, also under the
  address sanitizer.

## Effects

<table>
<tr>
<td width="50%" valign="top">

**Wobbly windows**<br>
Windows are a spring mesh that bends when you drag them and jiggles when
you let go or maximize.

<img src="docs/media/wobbly.gif" alt="Dragging a terminal around: it bends and wobbles" width="100%">
</td>
<td width="50%" valign="top">

**Expo**<br>
Zoom out to see every workspace at once, then drag windows between them.

<img src="docs/media/expo.gif" alt="Expo shows four workspaces; a window is dragged from one to another" width="100%">
</td>
</tr>
<tr>
<td valign="top">

**Scale with type-to-filter**<br>
Every window side by side with its title. Type part of a title to filter,
Return to pick.

<img src="docs/media/scale.gif" alt="Scale spreads out five windows; typing 'mu' leaves only the music player" width="100%">
</td>
<td valign="top">

**Shift switcher**<br>
Alt+Tab as a 3D cover flow or a flip stack. Let go of Alt to pick.

<img src="docs/media/switcher.gif" alt="Alt+Tab shows the windows as a cover flow, then as a flip stack" width="100%">
</td>
</tr>
<tr>
<td valign="top">

**Magic lamp**<br>
Minimized windows pour into their taskbar button (here, with no taskbar,
the bottom of the screen) like a genie into its lamp, and back out.

<img src="docs/media/magic-lamp.gif" alt="Two windows minimize into the bottom of the screen and come back" width="100%">
</td>
<td valign="top">

**Burn**<br>
Closed windows burn away from the bottom, with flames and sparks.

<img src="docs/media/burn.gif" alt="Two windows are closed and burn up in flames" width="100%">
</td>
</tr>
<tr>
<td valign="top">

**Cube shapes**<br>
While it turns, the cube can round into a cylinder or a sphere.

<img src="docs/media/cube-shapes.gif" alt="The cube turning as a cylinder, then as a sphere" width="100%">
</td>
<td valign="top">

**3D windows**<br>
Windows stand off the cube's faces, higher the nearer the top of the stack.

<img src="docs/media/windows-3d.gif" alt="Windows floating above the faces of the turning cube" width="100%">
</td>
</tr>
<tr>
<td valign="top">

**Inside the cube**<br>
Turn the workspaces around you instead of in front of you.

<img src="docs/media/cube-inside.gif" alt="The view from inside the cube as it turns" width="100%">
</td>
<td valign="top">

**Desktop wall**<br>
Workspaces slide side by side, for those who prefer it to the cube.

<img src="docs/media/wall.gif" alt="Workspaces slide sideways one after another" width="100%">
</td>
</tr>
<tr>
<td valign="top">

**Blur**<br>
Dual Kawase blur behind translucent windows and panels. It bends with
wobbly windows.

<img src="docs/media/blur.gif" alt="A translucent terminal dragged over a photo grid blurs what is behind it" width="100%">
</td>
<td valign="top">

**Water**<br>
Ripples where you click, and rain.

<img src="docs/media/water.gif" alt="Clicks drop ripples on the desktop, then rain falls" width="100%">
</td>
</tr>
<tr>
<td valign="top">

**Colour filter**<br>
Negative, greyscale, sepia or a colour-blindness correction, for one window
or the whole screen.

<img src="docs/media/color-filter.gif" alt="One window turns negative, then the whole screen turns grey, sepia and negative" width="100%">
</td>
<td valign="top">

**Annotate**<br>
Draw on the screen with Super+Alt+drag; Super+Alt+right click wipes it.

<img src="docs/media/annotate.gif" alt="A circle, an arrow and an underline drawn over the windows, then wiped" width="100%">
</td>
</tr>
<tr>
<td valign="top">

**Zoom**<br>
Magnify the screen around the pointer with Super+scroll.

<img src="docs/media/zoom.gif" alt="The screen zooms in and follows the pointer" width="100%">
</td>
<td valign="top">

**Settings app**<br>
`wompiz-settings` turns effects on and off and tunes them, live.

<img src="docs/media/settings.png" alt="The wompiz Settings window listing effects by category" width="100%">
</td>
</tr>
</table>

Also: title bars drawn by wompiz (so they wobble and spin with the window),
open and close animations, soft shadows, dimming of inactive windows,
per-window opacity, images on the cube's caps, auto-rotation when idle, a
frame-time overlay, and a procedural aurora wallpaper with its own colour on
each workspace (or your own images).

<details>
<summary><b>Which effects are on by default?</b></summary>

| On | Off (turn on in `[effects]` or the settings app) |
| --- | --- |
| shadows, wobbly, open_close, zoom, scale, expo, cube, hud | blur, dim_inactive, magic_lamp, burn, switcher, wall, water, color_filter, annotate |

</details>

## Install

### Dependencies

| | Arch Linux package |
| --- | --- |
| Build | `meson` `ninja` `pkgconf` |
| Libraries | `wlroots0.20` `wayland` `wayland-protocols` `libxkbcommon` `libinput` `libxcb` `xcb-util-wm` `pixman` `pango` `gdk-pixbuf2` `json-c` `mesa` |
| X11 apps | `xorg-xwayland` |
| Settings app | `python-gobject` `gtk4` `libadwaita` |
| Tests | `grim` and a GPU render node |

wlroots must be 0.20 and built with Xwayland support. By pkg-config name:
`wlroots-0.20`, `wayland-server`, `wayland-protocols`, `xkbcommon`,
`libinput`, `xcb`, `xcb-icccm`, `glesv2`, `pixman-1`, `pangocairo`,
`gdk-pixbuf-2.0` and `json-c`.

### Build

```sh
meson setup build
ninja -C build
```

### Run

Nested in your current Wayland or X11 session, as a window:

```sh
./build/wompiz -s alacritty
```

From a TTY, as your desktop:

```sh
./build/wompiz
```

To pick it from a login screen, install it:

```sh
sudo ninja -C build install
```

That installs `wompiz`, `wompizctl`, `wompiz-settings`, a session entry for
your display manager, an example config, and `wompiz-portals.conf`, which
makes screen sharing use `xdg-desktop-portal-wlr` (install that too).

| Option | |
| --- | --- |
| `-c FILE` | read this config file |
| `-s CMD` | run a command at startup |
| `-d` | debug logging |
| `-D` | demo mode: cycles through the effects on its own |
| `-E` | print the effects, their options and current values as JSON, then exit |

A typical session adds a bar, a lock screen and idle handling in the
config's `[autostart]` section, for example `waybar` and
`swayidle -w timeout 300 'swaylock -f' timeout 600 'wlopm --off \*' resume 'wlopm --on \*'`.

## Keys

Super is the Windows/logo key. These are the defaults; the `[keys]` section
of the config changes them.

| Keys | Action |
| --- | --- |
| <kbd>Super</kbd>+<kbd>Return</kbd> | terminal |
| <kbd>Super</kbd>+<kbd>D</kbd> | launcher (fuzzel, wofi, tofi, bemenu or rofi) |
| <kbd>Super</kbd>+<kbd>Q</kbd> | close window |
| <kbd>Super</kbd>+<kbd>H</kbd> | minimize (bring it back with scale, Alt+Tab or a taskbar) |
| <kbd>Super</kbd>+<kbd>Up</kbd> / <kbd>Super</kbd>+<kbd>F</kbd> | maximize / fullscreen |
| <kbd>Super</kbd>+drag | move window |
| <kbd>Super</kbd>+right-drag | resize window |
| <kbd>Ctrl</kbd>+<kbd>Alt</kbd>+drag | spin the cube by hand; let go to snap, or throw it |
| <kbd>Super</kbd>+<kbd>1</kbd>…<kbd>8</kbd> | go to workspace (add <kbd>Shift</kbd> to send the window there) |
| <kbd>Super</kbd>+<kbd>←</kbd>/<kbd>→</kbd>, <kbd>Ctrl</kbd>+<kbd>Alt</kbd>+<kbd>←</kbd>/<kbd>→</kbd> | previous / next workspace (add <kbd>Shift</kbd> to take the window) |
| <kbd>Super</kbd>+<kbd>E</kbd> | expo |
| <kbd>Super</kbd>+<kbd>Tab</kbd> or <kbd>Super</kbd>+<kbd>W</kbd> | scale (click a window, or type part of its title and press Return) |
| <kbd>Alt</kbd>+<kbd>Tab</kbd> | cycle windows, or the shift switcher when it is on |
| <kbd>Super</kbd>+scroll | zoom the screen |
| <kbd>Super</kbd>+<kbd>Shift</kbd>+scroll | window opacity |
| <kbd>Super</kbd>+<kbd>Alt</kbd>+drag / right click | draw on the screen / wipe it (annotate) |
| <kbd>Esc</kbd> | leave expo or scale |
| <kbd>Super</kbd>+<kbd>Esc</kbd> | take shortcuts back from an app that inhibits them (VMs, remote desktops) |
| 3-finger swipe left/right | turn the cube |
| 4-finger swipe up/down | expo / scale (or close them) |
| <kbd>Super</kbd>+<kbd>Shift</kbd>+<kbd>R</kbd> | reload the config |
| <kbd>Super</kbd>+<kbd>Shift</kbd>+<kbd>P</kbd> | frame-time overlay |
| <kbd>Super</kbd>+<kbd>Shift</kbd>+<kbd>E</kbd> or <kbd>Ctrl</kbd>+<kbd>Alt</kbd>+<kbd>Backspace</kbd> | quit |

Title bars: drag to move, double-click to maximize, drag an edge or corner
to resize; the buttons minimize, maximize and close.

## Configuration

wompiz reads an INI file from `$WOMPIZ_CONFIG`, else
`~/.config/wompiz/config`. [`config.example`](config.example) lists every
key, with its default:

```ini
[effects]
magic_lamp = yes
burn = yes
blur = yes

[cube]
shape = sphere          ; cube, cylinder or sphere while it turns
windows_3d = yes
auto_rotate = 300       ; seconds idle before it turns on its own

[wobbly]
spring = 200

[output DP-1]
mode = 2560x1440@144
scale = 1.25
adaptive_sync = fullscreen
```

It covers monitors, keyboard and touchpad, key bindings, the number of
workspaces, title bars, wallpapers, autostart commands, and every effect's
options. Saving the file applies it at once; mistakes are logged and
skipped.

`wompiz-settings` edits the same file for you and leaves your comments
alone. It also works from a shell: `wompiz-settings --list`,
`--enable wobbly no`, `--set cube reflection no`, `--reset cube reflection`.

<details>
<summary><b>Environment variables</b></summary>

| Variable | Default | Meaning |
| --- | --- | --- |
| `WOMPIZ_TERMINAL` | first found of foot, kitty, alacritty… | Super+Return command |
| `WOMPIZ_LAUNCHER` | first found of fuzzel, wofi… | Super+D command |
| `WOMPIZ_ANIM_SPEED` | 1 | speed multiplier for all animations |
| `WOMPIZ_<EFFECT>_<OPTION>` | | any effect option, e.g. `WOMPIZ_WOBBLY_SPRING=200` |

Without a `[keyboard]` section, the layout comes from `XKB_DEFAULT_LAYOUT`,
`XKB_DEFAULT_VARIANT` and `XKB_DEFAULT_OPTIONS`.

</details>

## Control socket

wompiz listens on `$XDG_RUNTIME_DIR/wompiz.$WAYLAND_DISPLAY.sock` (exported
as `$WOMPIZ_SOCK`) and takes one request per line:

```sh
wompizctl expo toggle
wompizctl effect wobbly off
wompizctl set cube shape cylinder
wompizctl filter-screen on
wompizctl '{"command": "windows"}'
wompizctl subscribe workspace window effect
```

<details>
<summary><b>All commands</b></summary>

A line that starts with `{` is a JSON request and gets a JSON reply:
`windows`, `outputs`, `state`, `effects` (every effect with its option
schema and current values), `set` (an effect's option, or on/off),
`workspace`, `action`, `reload` and `subscribe` (then one JSON line per
workspace switch, window opened or closed, effect change or config reload).

The plain-text commands are `expo|scale|hud on|off|toggle`, `zoom F`,
`effects`, `effect NAME on|off|toggle`, `set EFFECT OPTION VALUE`,
`subscribe [TYPE…]`, `workspace N`, `rotate left|right`, `windows`, `state`,
`outputs`, `move X Y TITLE`, `minimize TITLE`, `activate TITLE`,
`warp X Y`, `fullscreen TITLE`, `reload`, `stats`, `idle` (replies once
animations finish) and `quit`; they reply `ok …` or `error …`. Effects add
their own: `switcher next|prev|pick|cancel`, `water [X Y]`,
`rain on|off|toggle`, `filter-window|filter-screen [on|off|toggle]` and
`annotate clear|X Y X Y …`. The tests also use `output-add W H`,
`output-remove NAME`, `cube ANGLE|release` and `damage` (redraw
everything).

Changes made over the socket are not saved; `wompiz-settings` saves them to
the config file. [`src/ipc.c`](src/ipc.c) documents the reply formats.

</details>

## Desktop support

<details>
<summary><b>Supported Wayland protocols</b></summary>

- **Windows:** xdg-shell, xdg-decoration and KDE server-decoration (server-
  or client-side), xdg-activation, viewporter, single-pixel-buffer,
  fractional-scale, presentation-time, content-type, tearing-control,
  cursor-shape
- **Desktop:** wlr-layer-shell (bars, launchers, wallpapers),
  ext-session-lock (swaylock, hyprlock), ext-idle-notify and idle-inhibit
  (swayidle), wlr-foreign-toplevel and ext-foreign-toplevel-list (taskbars),
  ext-workspace (workspace buttons in bars)
- **Monitors:** xdg-output, wlr-output-management (wlr-randr, kanshi),
  wlr-output-power (wlopm), wlr-gamma-control (gammastep, wlsunset)
- **Capture:** wlr-screencopy (grim), ext-image-copy-capture (screen
  sharing through xdg-desktop-portal-wlr)
- **Input:** pointer-constraints and relative-pointer (games),
  pointer-gestures, keyboard-shortcuts-inhibit, virtual-keyboard (wtype),
  virtual-pointer
- **Clipboard:** data-device, primary selection, data-control (clipboard
  managers)

</details>

X11 apps run through Xwayland, which starts the first time one connects, and
get the same effects as Wayland windows (their menus and tooltips are drawn
on top, without effects).

## Performance

wompiz only draws when something changes, and then only the part that
changed. While an effect moves, whole frames are drawn; the cube and expo
draw their faces at half size while they move and sharp once they stop. A
fullscreen game or video whose buffer fits the monitor goes to the display
as it is (direct scan-out). Blur, water and the whole-screen colour filter
work on the finished frame, so while they are at work every frame is drawn
whole and nothing is scanned out directly.

GPU time per frame at 3840×2160, two large windows on each of four
workspaces:

| | Radeon RX 9070 XT | Radeon 610M (iGPU) |
| --- | --- | --- |
| desktop, full redraw | 0.19 ms | 5.7 ms |
| cube turning | 0.40 ms | 9.8 ms |
| cube held still | 0.92 ms | 22.5 ms |

wompiz's own CPU time stays under 0.4 ms a frame. <kbd>Super</kbd>+<kbd>Shift</kbd>+<kbd>P</kbd>
or `wompizctl stats` shows what each frame costs.

## Writing an effect

An effect is one file in [`src/effects/`](src/effects) plus a line in
`meson.build`. It declares its options and the hooks it needs, and then
appears in the config file, `wompizctl`, `wompiz -E` and the settings app
with no other changes. [`dim_inactive.c`](src/effects/dim_inactive.c) is the
smallest:

```c
static const struct wz_option options[] = {
	{ "brightness", "Brightness", "How bright inactive windows are",
	  WZ_OPT_FLOAT, "0.75", 0.2, 1 },
	{ 0 },
};

static void paint_window(const struct wz_paint_ctx *pc, struct wz_view *v,
		struct wz_window_paint *wp) {
	if (pc->live && v != focused_view(pc->server))
		wp->dim *= fx_num(pc->server, &fx, 0);
}

static struct wz_effect fx = {
	.name = "dim_inactive", .label = "Dim inactive windows",
	.category = "Appearance", .options = options,
	.paint_window = paint_window,
};
WZ_EFFECT(fx)
```

[`src/effect.h`](src/effect.h) documents every hook:

- **Animation:** `tick`, `active`
- **Painting:**
  - `paint_window` changes a window's opacity, brightness, colour, 2D
    transform or mesh
  - `paint_window_under` / `paint_window_over`, `paint_workspace`,
    `paint_output` (a whole frame) and `paint_overlay`
  - `post` / `paint_post`, passes over the finished frame
- **Input:** `button`, `motion`, `axis`, `key`, `modifiers`
- **Events:** window and workspace events, and named actions for key
  bindings and the socket

Hit testing undoes the transforms windows are drawn with, so a click lands
where the window appears, however an effect moved or bent it.
[`src/gl.h`](src/gl.h) has the drawing helpers and macros for an effect's
own shaders.

<details>
<summary><b>Source layout</b></summary>

| Path | |
| --- | --- |
| `src/main.c` | server setup and command line |
| `src/view.c` | windows: focus, maximize, fullscreen, minimize, placement |
| `src/xdg.c`, `src/layer.c`, `src/xwayland.c` | xdg-shell, layer-shell and X11 windows |
| `src/cursor.c` | the pointer: hit testing, move and resize, routing to effects |
| `src/workspace.c` | workspaces and the cube's rotation state |
| `src/keybind.c` | key bindings |
| `src/damage.c` | which parts of each monitor need redrawing |
| `src/output.c` | monitors: config, hotplug, wlr-randr, DPMS, scale |
| `src/input.c` | keyboards, libinput settings, virtual input, pointer lock, gestures |
| `src/session.c` | lock screen, idle, taskbars, workspaces, decorations, autostart |
| `src/config.c` | the config file, key bindings, live reload |
| `src/deco.c` | title bars (cairo/pango) and their hit testing |
| `src/wallpaper.c` | image wallpapers (gdk-pixbuf) |
| `src/render.c` | draws each frame: windows, layers, partial redraws, scan-out, post-processing, timing |
| `src/gl.c` | GL helpers: matrices, shader programs, quads, meshes, the colour matrix |
| `src/snapshot.c` | a closing window's last frame, for effects that animate it away |
| `src/text.c` | text labels (Pango) for effects |
| `src/effect.c` | the effect registry: hooks, options, config and JSON |
| `src/effects/` | one file per effect |
| `src/wobbly.c` | the spring-mesh model behind wobbly windows |
| `src/ipc.c` | the control socket |
| `tools/wompizctl.c` | command-line client for the control socket |
| `tools/wompiz-settings` | the settings app (Python, GTK 4, libadwaita) |
| `tests/` | unit tests, headless pixel tests, and a solid-colour test client |

</details>

## Tests

```sh
meson test -C build
```

- **`unit`** needs no GPU: the wobbly physics (including that hit testing
  can invert a wobbling window), the settings app's config editing, and a
  check that `config.example` documents every effect option with its real
  default.
- **`headless`** starts wompiz on the wlroots headless backend and checks
  `grim` screenshots pixel by pixel, acting as real Wayland clients through
  a small pure-Python client ([`tests/wl.py`](tests/wl.py)). It covers every
  effect, input (virtual keyboard and mouse, pointer lock, shortcut
  inhibiting), the lock screen (including a crashing locker), idle,
  taskbars, workspaces, monitor rotation, scale, DPMS and hotplug, title
  bars, live config edits, partial redraws against full ones, direct
  scan-out, and the settings app. It needs a GPU render node and `grim`, and
  is skipped without them.

Run single tests with
`python3 tests/headless_test.py build/wompiz build/tests/solid-client test_idle`.
For memory and undefined-behaviour checks:

```sh
meson setup build-asan -Db_sanitize=address,undefined -Db_lundef=false
meson test -C build-asan
```

The GIFs in this README are recorded the same way, in a headless wompiz,
with made-up window content; [`docs/media/`](docs/media/README.md) has the
scripts to record them again.

## Roadmap

See [plan.md](plan.md). Next up is the 0.1 release: man pages, an AUR
package, and a first tagged version.

## Acknowledgements

wompiz is a love letter to [Compiz](https://github.com/compiz-reloaded) and
is built on [wlroots](https://gitlab.freedesktop.org/wlroots/wlroots). It
shares no code with Compiz.

## License

[MIT](LICENSE) © 2026 Sanjee Yogeswaran
