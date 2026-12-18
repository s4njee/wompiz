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

## Phase 1: daily-driver basics ✅

These make it usable as a real session on your machine. Everything is
covered by `tests/headless_test.py` unless it says otherwise.

### Display
- [x] Output configuration from `[output NAME]` sections: mode, scale,
      transform, position, adaptive sync, enabled. Falls back to the
      preferred mode if the configured one fails.
- [x] Rendering that respects scale and transform. One output projection
      (`output_proj` in render.c); the cube and expo render upright into
      FBOs, and only the final blit is rotated.
- [x] `wlr-output-management-v1` (wlr-randr, kanshi). Windows follow their
      output when it moves or changes size.
- [x] `wlr-output-power-management-v1`. DPMS on idle works through
      `swayidle` + `wlopm`; there is no built-in idle timeout.
- [x] Hotplug: windows on a removed output move to a remaining one, keeping
      their relative position.

### Input
- [x] libinput settings from `[touchpad]` and `[mouse]`: tap, tap-drag,
      natural scroll, accel profile and speed, disable-while-typing, middle
      emulation, left-handed.
- [x] Keyboard layout, variant, options, model, rules and repeat from
      `[keyboard]` (`XKB_*` env vars still work as defaults).
- [x] `pointer-constraints` and `relative-pointer`.
- [x] `keyboard-shortcuts-inhibit`. Super+Escape takes shortcuts back.
- [x] `virtual-keyboard` and `virtual-pointer`; the tests use them.
- [x] Touchpad gestures: 3-finger horizontal swipe rotates the cube (it
      follows the fingers), 4-finger up opens expo, 4-finger down opens
      scale or closes an overview. **Not tested on a real touchpad yet.**

### Session
- [x] `ext-session-lock-v1`. If the locker crashes the screen goes dark red
      and stays locked until a new locker unlocks it. Only VT switching
      works while locked.
- [x] `ext-idle-notify-v1` and `idle-inhibit` (only inhibitors on visible
      windows count).
- [x] `xdg-decoration` and KDE server-decoration, both client-side.
      Server-side decorations stay in Phase 2.
- [x] `foreign-toplevel-management` and `ext-foreign-toplevel-list`.
- [x] `ext-workspace-v1`: the 4 workspaces, activatable from a bar.
- [x] `presentation-time`, `fractional-scale`, `content-type`,
      `tearing-control` (fullscreen async page flips), and gamma control.
- [x] Screen sharing: `ext-image-copy-capture` + the output capture
      source, `wlr-screencopy`, and `wompiz-portals.conf` choosing
      `xdg-desktop-portal-wlr`. **Not tested with a real portal session
      yet.**
- [x] Minimize (Super+H, taskbar, X11 iconify), restored from scale,
      Alt+Tab or the taskbar.
- [x] `[autostart] exec =` commands, `XDG_CURRENT_DESKTOP=wompiz`, and a
      dbus/systemd environment import when started on a real seat.

### Correctness
- [x] Transform-aware hit testing: the open animation's scale and the
      wobbly mesh are inverted (Newton's method on the Bézier patch, with a
      round-trip unit test). Zoom needed nothing: it is centred on the
      cursor.
- [x] X11 windows resized from the top or left edge get their position on
      every step (checked with `xdotool getwindowgeometry`).
- [x] New, moved and re-laid-out windows are clamped so the title bar
      stays reachable.
- [ ] Verify X11 menus, tooltips and drag-and-drop by hand with GTK and Qt
      apps under `GDK_BACKEND=x11` and `QT_QPA_PLATFORM=xcb`. Needs a
      person; the headless tests only check mapping, focus, move, resize
      and minimize.

**Done when:** you can log into wompiz from your display manager and use it
for a full day, with bar, launcher, lock screen, screenshots, screen
sharing, a game and an X11 app, without dropping back to KDE.
**Still to do:** that day itself, on real hardware.

## Phase 2: configuration and decorations ✅

- [x] Config file (INI, `~/.config/wompiz/config`): general, effects,
      wobbly, decorations, wallpaper, keys, outputs, keyboard, touchpad,
      mouse, autostart. [config.example](config.example) lists every key.
- [x] Live reload: saving the file (inotify on its folder, so editors that
      replace the file work), `wompizctl reload`, or Super+Shift+R.
      Re-applies outputs whose section changed, keyboards, libinput
      settings, keys, workspaces, effects, decorations and wallpapers.
      Autostart only runs at login.
- [x] Remappable keybindings: `Super+Shift+E = quit` lines map to an action
      table. Bindings match the unshifted key, so `Super+Shift+1` works on
      any layout. VT switching, Ctrl+Alt+Backspace, Escape in overviews and
      Super+Escape stay fixed.
- [x] Number of workspaces from config (3–8): the cube is an N-sided prism
      (apothem `(W/2)/tan(π/N)`), expo uses a 2-, 3- or 4-column grid, and
      ext-workspace follows. Windows on removed workspaces move to the last
      one.
- [x] Server-side decorations drawn by wompiz: cairo/pango title bar with
      minimize/maximize/close buttons, rounded top corners, focus colours,
      1px border. They wobble with the window and fade with its ghost.
      Offered via xdg-decoration and KDE server-decoration; X11 windows get
      them unless they ask for none (Motif hints) or are splash/dock/menu
      windows. Drag to move, double-click to maximize, edges and corners
      resize.
- [x] Image wallpapers via gdk-pixbuf (PNG, JPEG, …), per workspace or for
      all, in fill/fit/stretch/center mode.
- [x] Per-effect switches: wobbly, cube, cube reflection, open/close
      animations, shadows.

**Done when:** every setting in the README env-var table, plus keys and
outputs, comes from the config file and reloads without restarting. ✅
Not covered by automated tests: GTK 3 apps through KDE server-decoration,
and how the title bars look on HiDPI outputs (rendered at the highest
output scale).

## Phase 3: performance ✅

- [x] Damage tracking with `wlr_damage_ring`, per output, in buffer pixels
      (scale and rotation included) and per swapchain buffer. A client
      commit redraws only its surface damage, clipped with scissor
      rectangles; anything moving, scaled or in an overview redraws the
      whole output. Frame callbacks are answered without drawing when
      nothing visible changed.
- [x] Direct scan-out for a fullscreen window whose buffer matches the
      output, when nothing is on top (no popups, subsurfaces, overlay
      layers, X11 menus, closing windows, HUD) and no effect is running.
      Falls back to compositing if the output's test commit refuses it.
      `[general] direct_scanout = no` turns it off.
- [x] Adaptive sync: `adaptive_sync = yes|no|fullscreen` per output;
      `fullscreen` enables it in the same commit as the frame, only while a
      fullscreen window covers the output.
- [x] Measured instead of a streamed VBO: wompiz's CPU time is under
      0.4 ms a frame at 4K in every mode, uniform locations were already
      looked up once per program, and the cost is all GPU fill rate. A VBO
      would not buy anything measurable, so client-side arrays stay.
- [x] Cube and expo faces at half size while moving (`lowres_faces`),
      full size 150 ms after they stop.
- [x] Frame-time HUD (Super+Shift+P, `wompizctl hud`): fps, CPU and GPU
      time (GL_EXT_disjoint_timer_query) with the cube/expo faces broken
      out, share of the screen redrawn, frame kinds, a 120-frame graph.
      `wompizctl stats` gives the same numbers.

**Done when:** an idle desktop draws 0 frames per second ✅ (tested), a
fullscreen game scans out directly ✅ (vkcube: every frame scanned out, on
the headless backend), and the cube holds the display's refresh rate at 4K
✅ on the RX 9070 XT: 0.4 ms of GPU time per frame while turning, 0.9 ms
held still. The integrated Radeon 610M needs 9.8 ms turning (60 Hz holds)
but 22 ms held still at 4K.

Not verified on real hardware yet: scan-out through the DRM backend (the
kernel must accept the client's buffer format and modifier) and adaptive
sync on a VRR monitor; both fall back safely when refused.

## Phase 4: more Compiz effects ✅

Each effect is one file in `src/effects/`, off by default.

- [x] **Magic lamp minimize** (`magic_lamp.c`) into the window's taskbar
      button (from `wlr-foreign-toplevel` `set_rectangle`), or the bottom of
      the screen, and back out on restore. The last frame is kept as a
      snapshot (`snapshot.c`, shared with open_close) and bent on a grid.
- [x] **Burn** (`burn.c`): a noise edge eats the closed window from the
      bottom, with a charred rim, and flames and sparks rise from it (CPU
      particles, additive). Effects now *claim* window events, so open_close
      leaves alone the ones the lamp or burn animate.
- [x] **Desktop wall** (`wall.c`): workspaces slide with a little zoom out.
      Whichever effect that switches workspaces comes first is used.
- [x] **Cube extras:** an image on the caps, bending into a cylinder or a
      sphere while it turns, the inside view, auto-rotate after N seconds
      without input (any input stops it and it goes back the short way).
- [x] **Water** (`water.c`): a height field per output, refracting the
      finished frame; ripples on click, rain.
- [x] **Blur** (`blur.c`) behind translucent windows and panels, dual
      Kawase, drawn through the window's mesh so it wobbles with it. A
      window counts as translucent if its buffer has alpha outside its
      opaque region, or its opacity is below 1.
- [x] **Shift switcher** (`switcher.c`): cover flow or flip stack, the
      picked window's title under it. A new `modifiers` hook lets it pick
      when Alt is let go.
- [x] **Scale** shows titles under the windows and filters them as you type
      (title or app id, case ignored). Labels come from a shared Pango
      helper (`text.c`).
- [x] **Annotate** (`annotate.c`): Super+Alt+drag draws over everything,
      Super+Alt+right click wipes it.
- [x] **Colour filter** (`color_filter.c`): negative, greyscale, sepia and
      daltonize for protanopia, deuteranopia and tritanopia (Machado 2009
      matrices), per window through a colour matrix in the window shaders,
      or for the screen as a pass over the frame.
- [x] **3D windows** (cube option `windows_3d`): windows stand off the faces
      by `lift` pixels per stacking level while the cube turns.

New core pieces: a post-process chain (`post`/`paint_post` hooks: the
frame is drawn into a texture, each pass draws into the next, the last one
into the output), `paint_layer_under`, and the colour matrix in
`wz_window_paint`.

**Done when:** each effect can be switched on and off from the config
without touching the others ✅. `test_more_effects` turns each one on, sees
it work (pixels, frames drawn, focus), and turns them off again. With the
new effects off and scale's titles off, the desktop, expo, scale and zoom
draw exactly the same pixels as the Phase 5 build; the cube differs by at
most 1 in a colour channel, from rounding on its new mesh.

Costs and limits: blur, water and the whole-screen filter force whole
frames and no direct scan-out while they are at work. Not verified yet:
any of this on a real monitor, rather than the headless output (the lamp's
taskbar rectangle with a real panel, blur behind a real translucent
panel, rain over a game), and the cost of blur and water on a weak iGPU.

## Phase 5: architecture for plugins and a settings app ✅

- [x] `render.c` split into a core that draws one frame (windows with their
      paint state, layers, damage, scan-out, timing), `gl.c` (matrices,
      shader programs, quads, meshes), and one file per effect in
      `src/effects/`: shadows, wobbly, open_close, zoom, scale, expo, cube,
      hud, and a new dim_inactive. `effect.h` defines the interface:
      `init`/`finish`/`configure`, `tick`/`active`, `paint_window` and
      `paint_window_under`/`_over`, `paint_workspace`, `paint_output` (an
      effect that draws the whole frame, like the cube) with
      `output_transform` and `paint_overlay`, input hooks (`button`,
      `motion`, `axis`, `key`, with a grab), window and workspace events,
      and named actions for key bindings and the socket.
- [x] `main.c` split into `view.c`, `xdg.c`, `layer.c`, `xwayland.c`,
      `cursor.c`, `workspace.c`, `keybind.c` and `damage.c` (`output.c`,
      `input.c` and `config.c` were already separate).
- [x] Effects run in a fixed order and each one edits a window's paint
      state: opacity, brightness, a 2D affine transform and a mesh
      deformation. Hit testing undoes the same state, so clicks land on a
      wobbling, scaled or zoomed window where it is drawn.
- [x] JSON lines on the control socket (`windows`, `outputs`, `state`,
      `effects` with option schemas, `set`, `workspace`, `action`,
      `reload`, `subscribe` to workspace/window/effect/config events), next
      to the text commands; `wompizctl effect NAME on|off`, `set`,
      `subscribe`, or any JSON request.
- [x] **wompiz-settings** (Python, GTK 4, libadwaita): effects grouped by
      category with on/off switches, a page of options for each (switches,
      spin buttons, colour buttons, drop-downs, text), reset to default,
      live updates from events. It reads the effects over the socket, or
      from `wompiz -E` when wompiz isn't running, applies changes live and
      edits the config file in place. Also a command-line mode.
- [ ] Optional: load effects as shared libraries (`dlopen`). Skipped: the
      interface is new and will change with the Phase 4 effects; built-in
      effects register themselves the same way a plugin would, so this
      stays a small change for later.

**Done when:** adding a new effect means adding one file plus a config
schema, and the settings app picks it up without code changes ✅.
`dim_inactive.c` was added that way: one file and one line in
`meson.build`, and it showed up in the config file, `wompizctl`, the
settings app and the docs test. The port draws the same pixels as before
in every mode tested (desktop, cube, expo, scale, zoom).

Not verified yet: the settings app on a real desktop (it was driven in a
headless wompiz with a virtual pointer), and the GUI in CI (CI has no GPU,
so it runs only the unit tests, which do cover its config editing).

## Phase 6: release

- [ ] Man page `wompiz(1)` and `wompiz.toml(5)`.
- [ ] Arch/CachyOS `PKGBUILD` (AUR), and possibly a Fedora COPR spec.
- [ ] Sample config with comments, and sample waybar and fuzzel configs
      that suit it.
- [x] Demo GIFs and screenshots in the README, recorded in a headless
      wompiz by scripts in `docs/media/record/` (run them again when an
      effect changes). A longer demo video is still to do.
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
  rebuilt damage tracking and direct scan-out; color management is still
  missing.
- **HDR and color management** (`color-management-v1`) are out of scope
  for now. Revisit after Phase 3.
- **Mesh hit-testing accuracy:** inverting the Bézier patch can be fiddly.
  Hit-testing against the drawn triangles is the robust fallback.
