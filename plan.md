# wompiz build-out plan

Goal: turn wompiz from a working prototype into a compositor you can use as
your everyday desktop, then grow it into what Compiz was: a plugin-based
effects platform with a settings app.

## Where it stands (Dec 2026)

About 3,800 lines of C on wlroots 0.20:

- `main.c`: server, input, xdg-shell, layer-shell, Xwayland
- `render.c`: all GLES2 drawing
- `wobbly.c`: the spring physics

**Works:** xdg-shell and X11 windows, layer-shell bars and launchers,
wobbly windows, a 4-workspace cube with reflection, expo, scale, zoom,
open/close animations, shadows, opacity, screencopy, clipboard.

**Tested:** headless on an RX 9070 XT with grim screenshots and
AddressSanitizer, plus a short nested run in KDE.

**Not yet tested on real hardware:** a TTY/DRM session with physical input.

### Known gaps and bugs

- **Hit testing ignores effects.** Clicks go to the undeformed position, so
  a wobbling, scaled or zoomed window can get clicks in the wrong place.
- **The whole output is redrawn on every change.** There is no damage
  tracking, which costs GPU time and battery.
- **Output scale and transform are ignored.** There's no HiDPI scale, and
  rotated monitors render wrong.
- **Multi-monitor is approximate.** Each output draws its own cube. Scale
  and expo only use the output under the cursor.
- **No server-side decorations.** Clients that don't draw their own (many
  Qt apps, some games) get no title bar.
- **X11 menus and tooltips have never been exercised with real clicks.**
- ~~The project isn't in git and has no automated tests.~~ Fixed in Phase 0.

---

## Phase 0: foundations ✅ (done Dec 2026)

- [x] `git init`, a `.gitignore` (`build*/`), first commit.
- [x] Add a `LICENSE` (MIT, matching the vendored layer-shell XML).
- [x] Headless end-to-end test (`tests/headless_test.py`). Instead of
      timing a demo, it drives wompiz through a new control socket
      (`src/ipc.c`): `expo`, `scale`, `workspace`, `rotate`, `zoom`,
      `windows`, `idle`, `quit`. It uses a deterministic solid-colour
      client (`tests/solid-client.c`), takes grim screenshots, and fails on
      sanitizer or shader errors in the log.
- [x] `meson test` runs it, plus a unit test for the wobbly physics. For
      sanitizers, use meson's built-in option instead of a custom one:
      `meson setup build-asan -Db_sanitize=address,undefined -Db_lundef=false`.
- [x] Pixel checks: the wallpaper has no pure-black pixels (it catches the
      old dither-hash bug when that bug is put back), a window appears at
      its exact centred rectangle, expo shrinks it into cell 0 with 4
      distinct cells, scale and expo restore it exactly, the cube hides it
      on another workspace, and a closed window disappears.
- [x] CI workflow (`.github/workflows/ci.yml`): Arch container, release
      and sanitizer builds, `meson test`.
- [x] Found and fixed along the way: wompiz aborted on exit because wlroots
      0.20 asserts that no listeners remain on destroyed objects.
- [ ] **Still open:** GitHub runners have no GPU, so the headless test
      reports "skipped" in CI and only the unit tests run there. Options:
      a self-hosted runner with a GPU, or get wlroots' GLES2 renderer
      running on llvmpipe via vkms or a software EGL device. The workflow
      hasn't run on GitHub yet because the repo has no remote.

**Done when:** `meson test -C build` passes locally (✅, on the RX 9070 XT)
and in CI (pending a remote; GPU tests skip there).

## Phase 1: daily-driver basics

These make it usable as a real session on your machine.

### Display
- [ ] Output configuration: preferred mode, scale, transform and position
      from config. Apply `wlr_output_state_set_scale` and set transforms.
- [ ] Rendering that respects scale and transform. Move the per-output
      projection into one place, and fix the cube and expo for rotated
      outputs.
- [ ] `wlr-output-management-v1`, so `wlr-randr` and `kanshi` work.
- [ ] `wlr-output-power-management-v1` and DPMS on idle.
- [ ] Hotplug: windows on a removed output move to a remaining one.

### Input
- [ ] libinput settings from config: tap-to-click, natural scroll, accel
      profile and speed, disable-while-typing.
- [ ] Keyboard layout, variant, options and repeat from config, instead of
      only `XKB_*` env vars.
- [ ] `pointer-constraints` and `relative-pointer`, which games and 3D apps
      need.
- [ ] `keyboard-shortcuts-inhibit`, for VMs and remote desktops.
- [ ] `virtual-keyboard` and `virtual-pointer`, for wtype, wayvnc and
      ydotool. This also makes automated input tests possible.
- [ ] Touchpad gestures (`pointer-gestures`): a 3-finger swipe rotates the
      cube, and a 4-finger swipe opens expo.

### Session
- [ ] `ext-session-lock-v1`, so swaylock and hyprlock work.
- [ ] `ext-idle-notify-v1` and `idle-inhibit`, for swayidle and video
      players.
- [ ] `xdg-decoration` with server-side decorations (see Phase 2). Until
      then, at least advertise client-side mode.
- [ ] `foreign-toplevel-management` and `ext-foreign-toplevel-list`, for
      taskbars like waybar's taskbar module.
- [ ] `ext-workspace-v1`, so bars show the 4 workspaces.
- [ ] `presentation-time`, `fractional-scale`, `content-type` and
      `tearing-control`.
- [ ] Screen sharing through `xdg-desktop-portal-wlr`. Check that
      screencopy works with it, or add `ext-image-copy-capture`.
- [ ] Minimize: keep the window but hide it, and restore it from scale,
      Alt+Tab or the taskbar.
- [ ] Autostart commands from config, and `XDG_CURRENT_DESKTOP` plus a
      systemd/dbus environment import for portals.

### Correctness
- [ ] Transform-aware hit testing. Map the cursor back through the same
      transforms the renderer uses: zoom, scale slot, open animation, and
      the wobbly mesh (invert by searching the Bézier patch, or hit-test
      against the deformed grid triangles).
- [ ] When a window resizes from its top or left edge, keep X11 informed of
      its position on every commit, not only at the end.
- [ ] Clamp new and moved windows so their title bar is never off-screen.
- [ ] Verify X11 menus, tooltips and drag-and-drop by hand with GTK and Qt
      apps under `GDK_BACKEND=x11` and `QT_QPA_PLATFORM=xcb`.

**Done when:** you can log into wompiz from your display manager and use it
for a full day, with bar, launcher, lock screen, screenshots, screen
sharing, a game and an X11 app, without dropping back to KDE.

## Phase 2: configuration and decorations

- [ ] Config file at `~/.config/wompiz/config.toml` (or a simple INI).
      Include a tiny parser, or use a small dependency like tomlc99.
      Sections: outputs, input, keybindings, effects, autostart.
- [ ] Live reload on file change (inotify) or `wompizctl reload`.
- [ ] Remappable keybindings: parse `Super+Shift+E = quit` style lines
      into an action table, replacing the hard-coded switch.
- [ ] Number of workspaces from config (3–8 faces), with the cube
      geometry generalized from a square prism to an N-gon prism.
- [ ] Server-side decorations, drawn in GL by wompiz (like Compiz's
      decorator): title bar, close/maximize/minimize buttons, rounded
      corners and a focus colour. Title text comes from a cairo/pango
      texture or a small font atlas, re-rendered when the title changes.
- [ ] Image wallpapers (PNG/JPEG via stb_image or cairo) as an
      alternative to the procedural aurora, per workspace.

**Done when:** every setting in the README env-var table, plus keys and
outputs, comes from the config file and reloads without restarting.

## Phase 3: performance

- [ ] Damage tracking with `wlr_damage_ring`. Redraw only damaged regions
      in normal mode, and fall back to full redraws while any effect is
      animating.
- [ ] Direct scan-out for fullscreen windows when no effect is active
      (`wlr_output_state_set_buffer` with the client buffer).
- [ ] Adaptive sync (VRR) option.
- [ ] Replace client-side vertex arrays with a streamed VBO, and cache
      shader uniform locations per program. Measure first.
- [ ] Render cube and expo faces at reduced resolution while moving, then
      at full resolution when settled.
- [ ] A frame-time HUD toggle (`Super+Shift+P`) to show the cost of each
      effect.

**Done when:** an idle desktop draws 0 frames per second, a fullscreen game
scans out directly, and the cube holds the display's refresh rate at 4K on
your GPU.

## Phase 4: more Compiz effects

Each effect should become a self-contained module (see Phase 5) that can
be turned on and off.

- [ ] **Magic lamp minimize** into the taskbar or the bottom of the screen
      (mesh deformation, reusing the wobbly grid code).
- [ ] **Burn / fire close effect** (particle system).
- [ ] **Desktop wall** slide as an alternative to the cube for workspace
      switching.
- [ ] **Cube extras:** cap images, deformation into a cylinder or sphere,
      inside-cube view, and auto-rotate on idle.
- [ ] **Rain / water ripples** on click (fragment shader height field).
- [ ] **Blur behind translucent windows and panels** (dual Kawase).
- [ ] **Shift switcher / cover flow** for Alt+Tab.
- [ ] **Window previews in scale** with type-to-filter by title.
- [ ] **Annotate:** draw on the screen.
- [ ] **Negative / colour filter** per window or screen (accessibility).
- [ ] **Head-tracking-free "3D windows"** that lift windows off the cube
      faces by stacking order.

**Done when:** each effect can be switched on and off from the config
without touching the others.

## Phase 5: architecture for plugins and a settings app

- [ ] Split `render.c` into a small core (window drawing, transforms,
      mesh) plus one file per effect behind an `effect` interface:
      `init`, `tick(dt)`, `paint_output` / `paint_window` hooks, `input`
      hooks, and `config`.
- [ ] Split `main.c` into `output.c`, `input.c`, `xdg.c`, `layer.c`,
      `xwayland.c`, `keybind.c` and `config.c`.
- [ ] Effect hook order and window transforms built as a stack. That
      makes transform-aware hit testing fall out naturally.
- [ ] IPC socket and `wompizctl`: list windows, switch workspace, toggle
      effects, set options, reload config, subscribe to events. Use JSON
      lines.
- [ ] **wompiz settings manager**, a GTK4/libadwaita app in the spirit of
      CCSM. It reads the effect list and option schemas over IPC and
      writes the config file.
- [ ] Optional: load effects as shared libraries (`dlopen`) once the
      interface is stable.

**Done when:** adding a new effect means adding one file plus a config
schema, and the settings app picks it up without code changes.

## Phase 6: release

- [ ] Man page `wompiz(1)` and `wompiz.toml(5)`.
- [ ] Arch/CachyOS `PKGBUILD` (AUR), and possibly a Fedora COPR spec.
- [ ] Sample config with comments, and sample waybar and fuzzel configs
      that suit it.
- [ ] Demo video and screenshots (`-D` mode already records nicely with
      `wf-recorder`).
- [ ] Versioning, a changelog, and keeping up with wlroots releases (pin
      one wlroots minor per release).

---

## Suggested order

1. Phase 0 (one sitting).
2. Phase 1 display and session items, plus transform-aware hit testing.
   These block daily use.
3. Phase 2 config file and keybindings. Everything after this needs
   settings.
4. Phase 5 file split, done before the effects list grows, so Phase 4
   effects land as modules.
5. Phase 3 damage tracking, once the effect interface defines what
   "damaged" means.
6. Phase 4 effects, then Phase 6 release.

## Risks

- **wlroots API churn:** 0.20 to 0.21 will break things. Pin the version
  and budget a day per upgrade.
- **Doing our own GL rendering** means we don't get the scene graph's
  damage tracking, direct scan-out or color management for free. Phase 3
  has to rebuild the parts we need.
- **HDR and color management** (`color-management-v1`) are out of scope
  for now. Revisit after Phase 3.
- **Mesh hit-testing accuracy:** inverting the Bézier patch can be fiddly.
  Hit-testing against the drawn triangles is the robust fallback.
