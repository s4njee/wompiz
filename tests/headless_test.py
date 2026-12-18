#!/usr/bin/env python3
"""Headless end-to-end tests for wompiz.

Starts wompiz on the wlroots headless backend and drives it two ways:
through its control socket, and as a real Wayland client (tests/wl.py) that
injects input with the virtual pointer/keyboard protocols and exercises the
desktop protocols (lock screen, taskbar, workspaces, idle, output
management...). Screenshots come from grim and are checked pixel by pixel.

Standard library only. Exits 77 (meson's "skipped") when there is no GPU
render node or no grim, because wompiz needs GLES2.

Usage: headless_test.py WOMPIZ_BINARY SOLID_CLIENT_BINARY [TEST_NAME...]
"""
import ctypes
import glob
import json
import mmap
import os
import shutil
import signal
import socket
import struct
import subprocess
import sys
import tempfile
import time
import zlib

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import wl  # noqa: E402

SKIP = 77
W, H = 1280, 720  # headless output size
RED = (255, 0, 0)
BLUE = (0, 0, 255)
GREEN = (0, 255, 0)

# evdev key codes
KEY_ESC, KEY_TAB, KEY_E, KEY_A, KEY_H = 1, 15, 18, 30, 35
KEY_LEFTMETA = 125
BTN_LEFT = 0x110
MOD_SUPER = 1 << 6  # Mod4 in an xkbcommon keymap


class Fail(Exception):
    pass


def check(cond, msg):
    if not cond:
        raise Fail(msg)


def near(a, b, tol=2):
    return all(abs(x - y) <= tol for x, y in zip(a, b))


def write_png(path, w, h, color):
    """A solid-colour RGB PNG, standard library only."""
    def chunk(kind, data):
        return (struct.pack(">I", len(data)) + kind + data +
                struct.pack(">I", zlib.crc32(kind + data) & 0xffffffff))
    raw = b"".join(b"\0" + bytes(color) * w for _ in range(h))
    with open(path, "wb") as f:
        f.write(b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", struct.pack(">IIBBBBB", w, h, 8, 2, 0, 0, 0))
                + chunk(b"IDAT", zlib.compress(raw)) + chunk(b"IEND", b""))


def hex_rgb(h):
    return tuple(int(h[i:i + 2], 16) for i in (0, 2, 4))


# decoration defaults (src/config.c) and button layout (src/deco.c)
TITLE_H, BORDER = 30, 1
ACTIVE = hex_rgb("2e3b4e")


def deco_button(frame_x, frame_y, frame_w, idx):
    """Centre of title bar button idx (0 close, 1 maximize, 2 minimize)."""
    size = round(TITLE_H * 0.6)
    margin = (TITLE_H - size) // 2
    gap = round(size / 3)
    return (frame_x + frame_w - margin - size / 2 - idx * (size + gap),
            frame_y + TITLE_H / 2)


class Screenshot:
    def __init__(self, data):
        # binary PPM (P6): header, then RGB bytes
        parts = data.split(b"\n", 3)
        check(parts[0] == b"P6", "grim did not return a PPM")
        self.w, self.h = map(int, parts[1].split())
        self.px = parts[3]

    def get(self, x, y):
        i = (y * self.w + x) * 3
        return tuple(self.px[i:i + 3])

    def differing(self, other):
        """How many pixels differ from another screenshot of the same size."""
        if self.px == other.px:
            return 0
        a, b = memoryview(self.px), memoryview(other.px)
        bad = [i // 3 for i in range(0, len(a), 3) if a[i:i + 3] != b[i:i + 3]]
        xs, ys = [i % self.w for i in bad], [i // self.w for i in bad]
        self.diff_box = (min(xs), min(ys), max(xs) + 1, max(ys) + 1)
        return len(bad)

    def bbox(self, color, step=1):
        """Bounding box (x0, y0, x1, y1) of pixels exactly equal to color."""
        c = bytes(color)
        x0 = y0 = 1 << 30
        x1 = y1 = -1
        for y in range(0, self.h, step):
            row = self.px[y * self.w * 3:(y + 1) * self.w * 3]
            i = row.find(c)
            while i != -1:
                if i % 3 == 0:
                    x = i // 3
                    x0, x1 = min(x0, x), max(x1, x)
                    y0, y1 = min(y0, y), max(y1, y)
                i = row.find(c, i + 1)
        return None if x1 < 0 else (x0, y0, x1 + 1, y1 + 1)

    def fraction(self, pred, step=4, skip=None):
        """Share of sampled pixels for which pred(rgb) holds; skip is a box
        (x0, y0, x1, y1) to leave out, e.g. around the cursor."""
        n = hit = 0
        for y in range(0, self.h, step):
            for x in range(0, self.w, step):
                if skip and skip[0] <= x < skip[2] and skip[1] <= y < skip[3]:
                    continue
                n += 1
                hit += pred(self.get(x, y))
        return hit / max(n, 1)


class Wompiz:
    def __init__(self, binary, runtime_dir, render_node, config=None, anim_speed="4"):
        self.runtime_dir = runtime_dir
        self.env = dict(os.environ)
        for var in ("WAYLAND_DISPLAY", "DISPLAY", "WAYLAND_SOCKET"):
            self.env.pop(var, None)
        self.env.update({
            "XDG_RUNTIME_DIR": runtime_dir,
            "WLR_BACKENDS": "headless",
            "WLR_HEADLESS_OUTPUTS": "1",
            "WLR_LIBINPUT_NO_DEVICES": "1",
            "WLR_RENDER_DRM_DEVICE": render_node,
            "WOMPIZ_ANIM_SPEED": anim_speed,
            "WOMPIZ_CONFIG": "",  # never read the user's config
            "XKB_DEFAULT_LAYOUT": "us",
            "ASAN_OPTIONS": "detect_leaks=0",
        })
        argv = [binary]
        if config is not None:
            path = os.path.join(runtime_dir, "config")
            with open(path, "w") as f:
                f.write(config)
            argv += ["-c", path]
        self.log = open(os.path.join(runtime_dir, "wompiz.log"), "w+")
        self.proc = subprocess.Popen(argv, env=self.env, stdout=self.log,
                                     stderr=subprocess.STDOUT)
        self.sock = None
        deadline = time.time() + 15
        path = os.path.join(runtime_dir, "wompiz.wayland-0.sock")
        while time.time() < deadline:
            check(self.proc.poll() is None, "wompiz exited at startup:\n" + self.logtext())
            if os.path.exists(path):
                try:
                    s = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
                    s.connect(path)
                    self.raw = s
                    self.sock = s.makefile("rw", buffering=1)
                    break
                except OSError:
                    pass
            time.sleep(0.05)
        check(self.sock, "control socket never appeared:\n" + self.logtext())
        self.env["WAYLAND_DISPLAY"] = "wayland-0"

    def logtext(self):
        self.log.flush()
        self.log.seek(0)
        return self.log.read()

    def cmd(self, line, timeout=20):
        self.sock.write(line + "\n")
        self.sock.flush()
        self.raw.settimeout(timeout)
        reply = self.sock.readline().strip()
        check(reply.startswith("ok"), f"'{line}' -> '{reply}'")
        return reply

    def state(self):
        reply = self.cmd("state")[3:]
        head, _, focus = reply.partition(" focus=")
        st = dict(kv.split("=", 1) for kv in head.split())
        st["focus"] = focus
        return st

    def windows(self):
        n = int(self.cmd("windows").split()[1])
        wins = []
        for _ in range(n):
            f = self.sock.readline().rstrip("\n").split(" ", 7)
            wins.append({"ws": int(f[0]), "x": int(f[1]), "y": int(f[2]),
                         "w": int(f[3]), "h": int(f[4]), "mapped": f[5] == "1",
                         "flags": f[6], "title": f[7] if len(f) > 7 else ""})
        return wins

    def window(self, title):
        for w in self.windows():
            if w["title"] == title:
                return w
        raise Fail(f"no window '{title}'")

    def outputs(self):
        n = int(self.cmd("outputs").split()[1])
        outs = []
        for _ in range(n):
            f = self.sock.readline().split()
            outs.append({"name": f[0], "box": tuple(map(int, f[1:5])),
                         "scale": float(f[5]), "transform": f[6], "enabled": f[7] == "1"})
        return outs

    def stats(self):
        """Per output: frames drawn, how, and what they cost."""
        n = int(self.cmd("stats").split()[1])
        out = []
        for _ in range(n):
            f = self.sock.readline().split()
            d = {"name": f[0]}
            for kv in f[1:]:
                k, v = kv.split("=", 1)
                d[k] = v if k == "mode" else float(v)
            out.append(d)
        return out

    def screenshot(self):
        out = subprocess.run(["grim", "-t", "ppm", "-"], env=self.env,
                             capture_output=True, timeout=20)
        check(out.returncode == 0, "grim failed: " + out.stderr.decode())
        return Screenshot(out.stdout)

    def spawn(self, argv):
        return subprocess.Popen(argv, env=self.env, stdout=subprocess.DEVNULL,
                                stderr=subprocess.DEVNULL)

    def wait_window(self, title, timeout=10):
        deadline = time.time() + timeout
        while time.time() < deadline:
            for w in self.windows():
                if w["title"] == title and w["mapped"]:
                    self.cmd("idle")
                    return w
            time.sleep(0.05)
        raise Fail(f"window '{title}' never mapped")

    def wait(self, cond, what, timeout=5, pump=None):
        deadline = time.time() + timeout
        while time.time() < deadline:
            if pump:
                pump.pump(0.02)
            if cond():
                return
            time.sleep(0.02)
        raise Fail(f"timed out waiting for {what}")

    def connect(self):
        return wl.Connection(wl.protocol_files(), "wayland-0", self.runtime_dir)

    def stop(self):
        if self.proc.poll() is None:
            try:
                self.cmd("quit", timeout=5)
            except Exception:
                pass
            try:
                self.proc.wait(timeout=10)
            except subprocess.TimeoutExpired:
                self.proc.kill()
                self.proc.wait()
        return self.proc.returncode


def xkb_keymap_fd(layout="us"):
    """An xkb keymap (as a memfd) for the virtual keyboard, via libxkbcommon."""
    lib = ctypes.CDLL("libxkbcommon.so.0")
    libc = ctypes.CDLL(None)

    class Names(ctypes.Structure):
        _fields_ = [(n, ctypes.c_char_p) for n in
                    ("rules", "model", "layout", "variant", "options")]
    lib.xkb_context_new.restype = ctypes.c_void_p
    lib.xkb_keymap_new_from_names.restype = ctypes.c_void_p
    lib.xkb_keymap_new_from_names.argtypes = [ctypes.c_void_p, ctypes.POINTER(Names),
                                              ctypes.c_int]
    lib.xkb_keymap_get_as_string.restype = ctypes.c_void_p
    lib.xkb_keymap_get_as_string.argtypes = [ctypes.c_void_p, ctypes.c_int]
    lib.xkb_keymap_unref.argtypes = [ctypes.c_void_p]
    lib.xkb_context_unref.argtypes = [ctypes.c_void_p]
    libc.free.argtypes = [ctypes.c_void_p]
    ctx = lib.xkb_context_new(0)
    names = Names(layout=layout.encode())
    km = lib.xkb_keymap_new_from_names(ctx, ctypes.byref(names), 0)
    ptr = lib.xkb_keymap_get_as_string(km, 1)
    text = ctypes.string_at(ptr) + b"\0"
    libc.free(ptr)
    lib.xkb_keymap_unref(km)
    lib.xkb_context_unref(ctx)
    fd = os.memfd_create("keymap")
    os.write(fd, text)
    return fd, len(text)


class VInput:
    """Virtual pointer and keyboard, like wtype/ydotool would use."""

    def __init__(self, conn):
        self.conn = conn
        self.seat = conn.bind("wl_seat", 7)
        self.ptr = conn.bind("zwlr_virtual_pointer_manager_v1").create_virtual_pointer(
            self.seat)
        self.kbd = conn.bind("zwp_virtual_keyboard_manager_v1").create_virtual_keyboard(
            self.seat)
        fd, size = xkb_keymap_fd()
        self.kbd.keymap(1, fd, size)  # 1 = xkb_v1
        os.close(fd)
        self.extent = (W, H)
        conn.roundtrip()

    def t(self):
        return int(time.monotonic() * 1000) & 0xffffffff

    def move_to(self, x, y):
        self.ptr.motion_absolute(self.t(), int(x), int(y), *self.extent)
        self.ptr.frame()
        self.conn.roundtrip()

    def move_by(self, dx, dy):
        self.ptr.motion(self.t(), dx, dy)
        self.ptr.frame()
        self.conn.roundtrip()

    def button(self, pressed, btn=BTN_LEFT):
        self.ptr.button(self.t(), btn, 1 if pressed else 0)
        self.ptr.frame()
        self.conn.roundtrip()

    def click(self, x, y):
        self.move_to(x, y)
        self.button(True)
        self.button(False)

    def drag(self, x0, y0, x1, y1, btn=BTN_LEFT, steps=8):
        self.move_to(x0, y0)
        self.button(True, btn)
        for i in range(1, steps + 1):
            self.move_to(x0 + (x1 - x0) * i / steps, y0 + (y1 - y0) * i / steps)
        self.button(False, btn)

    def key(self, code, mods=0):
        """Taps a key, holding Super (mods=MOD_SUPER) if asked."""
        if mods:
            self.kbd.key(self.t(), KEY_LEFTMETA, 1)
            self.kbd.modifiers(mods, 0, 0, 0)
        self.kbd.key(self.t(), code, 1)
        self.kbd.key(self.t(), code, 0)
        if mods:
            self.kbd.key(self.t(), KEY_LEFTMETA, 0)
            self.kbd.modifiers(0, 0, 0, 0)
        self.conn.roundtrip()


class App:
    """A client with a window, a wl_pointer and a wl_keyboard."""

    def __init__(self, wz):
        self.conn = wz.connect()
        self.seat = self.conn.bind("wl_seat", 7)
        self.pointer = self.seat.get_pointer()
        self.keyboard = self.seat.get_keyboard()
        self.win = wl.Window(self.conn, "blue", 300, 200, 0x0000ff)
        self.frac = self.conn.bind("wp_fractional_scale_manager_v1").get_fractional_scale(
            self.win.surface)
        self.conn.roundtrip()

    def keys(self):
        return [(a["key"], a["state"]) for a in self.keyboard.all("key")]


# ------------------------------------------------------------------ tests

def test_wallpaper(wz, ctx):
    shot = wz.screenshot()
    check((shot.w, shot.h) == (W, H), f"output is {shot.w}x{shot.h}")
    # no pure-black pixels: catches broken shaders (NaNs render as black),
    # e.g. the sin()-hash dither bug. Skip the corner where a cursor may be.
    black = [(x, y) for y in range(0, H, 2) for x in range(0, W, 2)
             if (x > 64 or y > 64) and shot.get(x, y) == (0, 0, 0)]
    check(not black, f"{len(black)} black wallpaper pixels, first at {black[:3]}")


GLOBALS = [
    "zwlr_output_manager_v1", "zwlr_output_power_manager_v1",
    "zwp_relative_pointer_manager_v1", "zwp_pointer_constraints_v1",
    "zwp_pointer_gestures_v1", "zwp_keyboard_shortcuts_inhibit_manager_v1",
    "zwp_virtual_keyboard_manager_v1", "zwlr_virtual_pointer_manager_v1",
    "ext_session_lock_manager_v1", "ext_idle_notifier_v1", "zwp_idle_inhibit_manager_v1",
    "zxdg_decoration_manager_v1", "org_kde_kwin_server_decoration_manager",
    "zwlr_foreign_toplevel_manager_v1", "ext_foreign_toplevel_list_v1",
    "ext_workspace_manager_v1", "wp_presentation", "wp_fractional_scale_manager_v1",
    "wp_content_type_manager_v1", "wp_tearing_control_manager_v1",
    "ext_image_copy_capture_manager_v1", "ext_output_image_capture_source_manager_v1",
    "zwlr_gamma_control_manager_v1", "zwlr_screencopy_manager_v1",
]


def test_globals(wz, ctx):
    ctx["tool"] = tool = wz.connect()
    missing = [g for g in GLOBALS if not tool.has(g)]
    check(not missing, f"globals not advertised: {missing}")
    # virtual devices first, so the seat has a keyboard for the app below
    ctx["vin"] = VInput(tool)


def test_window_placement(wz, ctx):
    ctx["client"] = wz.spawn([ctx["solid"], "400", "300", "ff0000", "red"])
    win = wz.wait_window("red")
    want = ((W - 400) // 2, (H - 300) // 2)
    check((win["x"], win["y"], win["w"], win["h"]) == (*want, 400, 300),
          f"window geometry {win}, want centred 400x300 at {want}")
    box = wz.screenshot().bbox(RED)
    check(box == (want[0], want[1], want[0] + 400, want[1] + 300),
          f"red pixels at {box}, want {want} 400x300")


def test_expo(wz, ctx):
    wz.cmd("expo on")
    wz.cmd("idle")
    shot = wz.screenshot()
    box = shot.bbox(RED)
    check(box is not None, "window missing in expo")
    bw, bh = box[2] - box[0], box[3] - box[1]
    check(bw < 250 and bh < 200, f"window not shrunk in expo: {bw}x{bh}")
    check(box[2] <= W // 2 and box[3] <= H // 2,
          f"workspace 0 window not in the top-left cell: {box}")
    # the four cells show four different wallpapers
    centres = [shot.get(x, y) for y in (H // 4 + 60, 3 * H // 4 - 60)
               for x in (W // 4 - 150, 3 * W // 4 - 150)]
    check(len(set(centres)) == 4, f"expo cells not distinct: {centres}")
    wz.cmd("expo off")
    wz.cmd("idle")
    check(wz.screenshot().bbox(RED) == (440, 210, 840, 510), "window not restored after expo")


def test_scale(wz, ctx):
    wz.cmd("scale on")
    wz.cmd("idle")
    box = wz.screenshot().bbox(RED)
    check(box is not None, "window missing in scale mode")
    wz.cmd("scale off")
    wz.cmd("idle")
    check(wz.screenshot().bbox(RED) == (440, 210, 840, 510), "window not restored after scale")


def test_workspace_cube(wz, ctx):
    wz.cmd("rotate right")
    wz.cmd("idle")
    check(wz.screenshot().bbox(RED) is None, "window visible on workspace 1")
    wz.cmd("workspace 0")
    wz.cmd("idle")
    check(wz.screenshot().bbox(RED) == (440, 210, 840, 510), "window not back on workspace 0")


def test_client_window(wz, ctx):
    """A protocol-level client without xdg-decoration: no title bar."""
    ctx["app"] = app = App(wz)
    win = wz.wait_window("blue")
    check(win["w"] == 300 and win["h"] == 200, f"blue window is {win}")
    wz.wait(lambda: app.win.surface.last("enter"), "wl_surface.enter", pump=app.conn)
    wz.cmd("move 100 100 blue")
    wz.cmd("idle")
    check(wz.screenshot().bbox(BLUE) == (100, 100, 400, 300), "blue window not at 100,100")


def test_click_focus_and_keys(wz, ctx):
    app, vin = ctx["app"], ctx["vin"]
    wz.cmd("activate red")
    check(wz.state()["focus"] == "red", "activate red did not focus it")
    vin.click(250, 200)  # middle of blue
    check(wz.state()["focus"] == "blue", f"click did not focus blue: {wz.state()}")
    app.conn.pump(0.1)
    enter = app.pointer.last("enter")
    check(enter and enter["surface"] is app.win.surface and
          near((enter["surface_x"], enter["surface_y"]), (150, 100)),
          f"pointer enter {enter}")
    vin.key(KEY_A)
    wz.wait(lambda: (KEY_A, 1) in app.keys(), "key A to reach the window", pump=app.conn)
    vin.key(KEY_E, MOD_SUPER)
    check(wz.state()["expo"] == "1", "Super+E (virtual keyboard) did not open expo")
    vin.key(KEY_ESC)
    check(wz.state()["expo"] == "0", "Escape did not close expo")
    wz.cmd("idle")


def test_shortcuts_inhibit(wz, ctx):
    app, vin = ctx["app"], ctx["vin"]
    mgr = app.conn.bind("zwp_keyboard_shortcuts_inhibit_manager_v1")
    inh = mgr.inhibit_shortcuts(app.win.surface, app.seat)
    wz.wait(lambda: inh.last("active") is not None, "inhibitor active", pump=app.conn)
    before = len(app.keys())
    vin.key(KEY_E, MOD_SUPER)
    check(wz.state()["expo"] == "0", "Super+E opened expo despite the inhibitor")
    wz.wait(lambda: (KEY_E, 1) in app.keys()[before:], "Super+E to reach the app",
            pump=app.conn)
    vin.key(KEY_ESC, MOD_SUPER)  # escape hatch: take shortcuts back
    vin.key(KEY_E, MOD_SUPER)
    check(wz.state()["expo"] == "1", "Super+E still inhibited after Super+Escape")
    vin.key(KEY_ESC)
    inh.destroy()
    app.conn.roundtrip()
    wz.cmd("idle")


def test_pointer_lock_and_confine(wz, ctx):
    app, vin = ctx["app"], ctx["vin"]
    vin.move_to(250, 200)
    rel = app.conn.bind("zwp_relative_pointer_manager_v1").get_relative_pointer(
        app.pointer)
    constraints = app.conn.bind("zwp_pointer_constraints_v1")
    lock = constraints.lock_pointer(app.win.surface, app.pointer, None, 2)
    app.win.surface.commit()  # constraint state is applied on commit
    wz.wait(lambda: lock.last("locked") is not None, "pointer locked", pump=app.conn)
    vin.move_by(50, 30)
    app.conn.pump(0.1)
    motion = rel.last("relative_motion")
    check(motion and near((motion["dx"], motion["dy"]), (50, 30), 0.01),
          f"relative motion {motion}")
    check(wz.state()["cursor"] == "250,200", f"locked cursor moved: {wz.state()}")
    lock.destroy()
    app.conn.roundtrip()
    vin.move_by(10, 0)
    check(wz.state()["cursor"] == "260,200", f"cursor stuck after unlock: {wz.state()}")
    confine = constraints.confine_pointer(app.win.surface, app.pointer, None, 2)
    app.win.surface.commit()
    wz.wait(lambda: confine.last("confined") is not None, "pointer confined",
            pump=app.conn)
    vin.move_by(1000, 0)
    x = float(wz.state()["cursor"].split(",")[0])
    check(x < 400, f"confined cursor left the window: x={x}")
    confine.destroy()
    app.conn.roundtrip()


def test_taskbar_minimize(wz, ctx):
    tool, vin = ctx["tool"], ctx["vin"]
    ftm = tool.bind("zwlr_foreign_toplevel_manager_v1")
    ext = tool.bind("ext_foreign_toplevel_list_v1")
    tool.roundtrip()
    tool.pump(0.1)

    def handles(mgr, ev):
        return {h["toplevel"].last("title")["title"]: h["toplevel"]
                for h in mgr.all(ev) if h["toplevel"].last("title")}
    wl_handles = handles(ftm, "toplevel")
    ext_handles = handles(ext, "toplevel")
    check({"red", "blue"} <= set(wl_handles), f"wlr taskbar sees {set(wl_handles)}")
    check({"red", "blue"} <= set(ext_handles), f"ext list sees {set(ext_handles)}")

    blue = wl_handles["blue"]
    blue.set_minimized()
    tool.roundtrip()
    wz.wait(lambda: "m" in wz.window("blue")["flags"], "blue minimized")
    wz.cmd("idle")
    check(wz.screenshot().bbox(BLUE) is None, "minimized window still drawn")

    def states():
        st = blue.last("state")
        return struct.unpack(f"<{len(st['state']) // 4}I", st["state"]) if st else ()
    wz.wait(lambda: 1 in states(), "taskbar to see the minimized state", pump=tool)  # 1 = minimized
    wz.cmd("scale on")
    wz.cmd("idle")
    check(wz.screenshot().bbox(BLUE) is not None, "minimized window missing from scale")
    wz.cmd("scale off")
    blue.activate(vin.seat)
    tool.roundtrip()
    wz.wait(lambda: wz.window("blue")["flags"] == "f", "blue restored and focused")
    wz.cmd("idle")
    check(wz.screenshot().bbox(BLUE) == (100, 100, 400, 300), f"restored window not drawn: {wz.screenshot().bbox(BLUE)}")
    vin.key(KEY_H, MOD_SUPER)
    check("m" in wz.window("blue")["flags"], "Super+H did not minimize")
    wz.cmd("activate blue")
    wz.cmd("idle")


def test_workspaces_protocol(wz, ctx):
    tool = ctx["tool"]
    mgr = tool.bind("ext_workspace_manager_v1")
    tool.roundtrip()
    tool.pump(0.1)
    ws = {w["workspace"].last("name")["name"]: w["workspace"] for w in mgr.all("workspace")}
    check(sorted(ws) == ["1", "2", "3", "4"], f"workspaces {sorted(ws)}")

    def active(name):
        st = ws[name].last("state")
        return bool(st and st["state"] & 1)
    check(active("1") and not active("2"), "workspace 1 should be the active one")
    ws["2"].activate()
    mgr.commit()
    tool.roundtrip()
    wz.wait(lambda: wz.state()["ws"] == "1", "compositor to switch to workspace 2")
    wz.cmd("idle")
    wz.wait(lambda: active("2") and not active("1"), "bar to see workspace 2", pump=tool)
    wz.cmd("workspace 0")
    wz.cmd("idle")


def test_idle(wz, ctx):
    tool, app, vin = ctx["tool"], ctx["app"], ctx["vin"]
    notifier = tool.bind("ext_idle_notifier_v1")
    n = notifier.get_idle_notification(300, vin.seat)
    wz.wait(lambda: n.last("idled") is not None, "idled after 300 ms", pump=tool)
    vin.move_by(1, 0)
    wz.wait(lambda: n.last("resumed") is not None, "resumed on input", pump=tool)
    n.destroy()
    inh = app.conn.bind("zwp_idle_inhibit_manager_v1").create_inhibitor(app.win.surface)
    app.conn.roundtrip()
    wz.cmd("idle")
    wz.wait(lambda: wz.state()["idle_inhibited"] == "1", "idle inhibited")
    n = notifier.get_idle_notification(300, vin.seat)
    tool.pump(0.8)
    check(n.last("idled") is None, "went idle while a visible window inhibits it")
    inh.destroy()
    app.conn.roundtrip()
    wz.wait(lambda: n.last("idled") is not None, "idled once the inhibitor is gone",
            pump=tool)
    n.destroy()
    vin.move_by(-1, 0)


class Locker:
    """A lock screen client that fills every output with one colour."""

    def __init__(self, wz, color=0x00ff00):
        self.conn = c = wz.connect()
        comp = c.bind("wl_compositor", 4)
        shm = c.bind("wl_shm")
        self.seat = c.bind("wl_seat", 7)
        self.keyboard = self.seat.get_keyboard()
        self.lock = c.bind("ext_session_lock_manager_v1").lock()
        self.surfaces = []
        for out in c.bind_all("wl_output", 4):
            surf = comp.create_surface()
            ls = self.lock.get_lock_surface(surf, out)

            def configure(serial, w, h, surf=surf, ls=ls):
                ls.ack_configure(serial)
                surf.attach(wl.shm_buffer(c, shm, w, h, color), 0, 0)
                surf.damage_buffer(0, 0, w, h)
                surf.commit()
            ls.on("configure", configure)
            self.surfaces.append(ls)
        c.wait_for(lambda: self.lock.last("locked") is not None, what="locked")


def test_session_lock(wz, ctx):
    app, vin = ctx["app"], ctx["vin"]
    locker = Locker(wz)
    st = wz.state()
    check(st["locked"] == "1", f"not locked: {st}")
    cx, cy = map(float, st["cursor"].split(","))
    around_cursor = (cx - 40, cy - 40, cx + 64, cy + 64)
    shot = wz.screenshot()
    green = shot.fraction(lambda p: p == GREEN, skip=around_cursor)
    check(green > 0.999, f"lock screen covers only {green:.1%} of the output")
    before = len(app.keys())
    vin.key(KEY_E, MOD_SUPER)
    check(wz.state()["expo"] == "0", "Super+E worked on the lock screen")
    vin.key(KEY_A)
    locker.conn.pump(0.1)
    got = [a["key"] for a in locker.keyboard.all("key")]
    check(KEY_A in got, f"lock screen did not get the key: {got}")
    app.conn.pump(0.1)
    check(len(app.keys()) == before, "a window got keys while locked")
    locker.lock.unlock_and_destroy()
    locker.conn.roundtrip()
    check(wz.state()["locked"] == "0", "unlock did not unlock")
    wz.cmd("idle")
    check(wz.screenshot().bbox(BLUE) is not None, "windows not back after unlock")
    locker.conn.close()

    # a lock client that dies must leave the session locked
    crashing = Locker(wz)
    crashing.conn.close()
    wz.wait(lambda: wz.state()["lock_client"] == "0", "lock client to be gone")
    check(wz.state()["locked"] == "1", "session unlocked when the locker crashed")
    wz.cmd("idle")
    shot = wz.screenshot()
    check(shot.bbox(RED) is None and shot.bbox(BLUE) is None,
          "windows visible after the locker crashed")
    dark_red = shot.fraction(lambda p: p[0] > 80 and p[1] < 30 and p[2] < 30,
                             skip=around_cursor)
    check(dark_red > 0.99, f"crashed-lock screen is not red ({dark_red:.1%})")
    # a new locker can take over and unlock
    rescue = Locker(wz)
    rescue.lock.unlock_and_destroy()
    rescue.conn.roundtrip()
    check(wz.state()["locked"] == "0", "a new lock client could not unlock")
    rescue.conn.close()
    wz.cmd("idle")


def test_drag_and_clamp(wz, ctx):
    vin = ctx["vin"]
    wz.cmd("activate blue")
    vin.move_to(250, 150)
    vin.kbd.key(vin.t(), KEY_LEFTMETA, 1)
    vin.kbd.modifiers(MOD_SUPER, 0, 0, 0)
    vin.button(True)
    for y in range(140, -1, -20):  # drag up past the top edge
        vin.move_to(250 + (150 - y), y)
    vin.button(False)
    vin.kbd.key(vin.t(), KEY_LEFTMETA, 0)
    vin.kbd.modifiers(0, 0, 0, 0)
    tool = ctx["tool"]
    tool.roundtrip()
    wz.cmd("idle")
    win = wz.window("blue")
    check(win["x"] > 150, f"Super+drag did not move the window: {win}")
    check(win["y"] == 0, f"window not clamped below the top edge: {win}")
    wz.cmd("move 100 100 blue")
    wz.cmd("idle")


def test_output_scale_transform(wz, ctx):
    tool, app = ctx["tool"], ctx["app"]
    wz.cmd("move 20 30 red")
    mgr = tool.bind("zwlr_output_manager_v1")
    tool.wait_for(lambda: mgr.last("done"), what="output manager done")
    head = mgr.last("head")["head"]

    def configure(transform, scale):
        cfg = mgr.create_configuration(mgr.last("done")["serial"])
        ch = cfg.enable_head(head)
        ch.set_transform(transform)
        ch.set_scale(scale)
        cfg.apply()
        tool.wait_for(lambda: cfg.last("succeeded") is not None or
                      cfg.last("failed") is not None,
                      what="apply result")
        check(cfg.last("succeeded") is not None, "output configuration failed")
        cfg.destroy()
        wz.cmd("idle")
        tool.pump(0.1)

    configure(1, 2.0)  # 90 degrees, HiDPI
    out = wz.outputs()[0]
    check(out["box"] == (0, 0, 360, 640) and out["scale"] == 2 and out["transform"] == "90",
          f"output after config: {out}")
    wz.wait(lambda: app.win.surface.last("preferred_buffer_scale") and
            app.win.surface.last("preferred_buffer_scale")["factor"] == 2,
            "preferred buffer scale 2", pump=app.conn)
    wz.wait(lambda: app.frac.last("preferred_scale") and
            app.frac.last("preferred_scale")["scale"] == 240,
            "fractional scale 2.0", pump=app.conn)
    shot = wz.screenshot()
    check((shot.w, shot.h) == (720, 1280), f"screenshot {shot.w}x{shot.h}, want 720x1280")
    for title, color in (("red", RED), ("blue", BLUE)):
        g = wz.window(title)
        check(g["x"] + g["w"] > 0 and g["x"] < 360 and 0 <= g["y"] < 640,
              f"{title} not on the rotated output: {g}")
    # the topmost window must be drawn exactly where it is, at 2x
    top = wz.windows()[0]
    color = BLUE if top["title"] == "blue" else RED
    want = (max(0, 2 * top["x"]), max(0, 2 * top["y"]),
            min(720, 2 * (top["x"] + top["w"])), min(1280, 2 * (top["y"] + top["h"])))
    got = shot.bbox(color)
    check(got and near(got, want), f"{top['title']} drawn at {got}, want {want}")
    # partial redraws land in the right place on a rotated HiDPI output
    wz.cmd("activate blue")
    wz.cmd("idle")
    check_partial_matches_full(wz, app.win, "rotated 2x")
    configure(0, 1.0)
    out = wz.outputs()[0]
    check(out["box"] == (0, 0, W, H), f"output not restored: {out}")
    wz.cmd("move 440 210 red")
    wz.cmd("move 100 100 blue")
    wz.cmd("idle")


def test_output_power(wz, ctx):
    tool = ctx["tool"]
    out = tool.bind_all("wl_output", 4)[0]
    p = tool.bind("zwlr_output_power_manager_v1").get_output_power(out)
    tool.wait_for(lambda: p.last("mode"), what="power mode")
    check(p.last("mode")["mode"] == 1, "output should start powered on")
    p.set_mode(0)
    tool.wait_for(lambda: p.last("mode")["mode"] == 0, what="power off")
    check(not wz.outputs()[0]["enabled"], "output still enabled after DPMS off")
    p.set_mode(1)
    tool.wait_for(lambda: p.last("mode")["mode"] == 1, what="power on")
    check(wz.outputs()[0]["enabled"], "output not back on")
    wz.cmd("idle")
    check(wz.screenshot().bbox(RED) == (440, 210, 840, 510), "nothing drawn after DPMS on")
    p.destroy()


def test_hotplug(wz, ctx):
    wz.cmd("output-add 800 600")
    outs = wz.outputs()
    check(len(outs) == 2, f"outputs after hotplug: {outs}")
    second = outs[1]
    check(second["box"] == (W, 0, 800, 600), f"new output at {second['box']}")
    wz.cmd(f"move {W + 200} 200 blue")
    check(wz.window("blue")["x"] == W + 200, "could not move blue to the new output")
    wz.cmd(f"output-remove {second['name']}")
    wz.cmd("idle")
    b = wz.window("blue")
    cx, cy = b["x"] + b["w"] / 2, b["y"] + b["h"] / 2
    check(0 <= cx < W and 0 <= cy < H, f"window lost with the unplugged output: {b}")
    check(wz.window("red")["x"] == 440, "a window on the remaining output moved")
    wz.cmd("move 100 100 blue")
    wz.cmd("idle")


def test_server_decorations(wz, ctx):
    vin = ctx["vin"]
    conn = wz.connect()
    win = wl.Window(conn, "deco", 300, 200, 0x00aa00, decorations=True)
    mode = win.decoration.last("configure")
    check(mode and mode["mode"] == 2, f"decoration mode {mode}, want server_side (2)")
    g = wz.wait_window("deco")
    fw, fh = 300 + 2 * BORDER, 200 + TITLE_H + BORDER
    check((g["w"], g["h"]) == (fw, fh), f"frame {g}, want {fw}x{fh}")
    wz.cmd("move 600 100 deco")
    wz.cmd("idle")
    shot = wz.screenshot()
    check(shot.bbox((0, 170, 0)) == (601, 130, 901, 330),
          f"content at {shot.bbox((0, 170, 0))}, want below the title bar")
    title_px = shot.get(640, 100 + TITLE_H - 3)
    check(near(title_px, ACTIVE, 14), f"title bar colour {title_px}, want ~{ACTIVE}")
    check(shot.get(600, 200) == ACTIVE, f"border colour {shot.get(600, 200)}")

    def frame():
        w = wz.window("deco")
        return w["x"], w["y"], w["w"], w["h"]

    # maximize button, and back
    vin.click(*deco_button(600, 100, fw, 1))
    wz.wait(lambda: "M" in wz.window("deco")["flags"], "maximize button")
    wz.cmd("idle")  # clicks follow the wobble: let it settle
    # (the test client keeps its buffer size, so only the position and the
    # requested size can be checked)
    check(frame()[:2] == (0, 0), f"maximized frame {frame()}")
    conn.pump(0.1)
    cfg = win.toplevel.last("configure")
    check(cfg["width"] == W and cfg["height"] == H - TITLE_H,
          f"maximized content size {cfg['width']}x{cfg['height']}")
    x, y, w, h = frame()
    vin.click(*deco_button(x, y, w, 1))
    wz.wait(lambda: "M" not in wz.window("deco")["flags"], "restore button")
    wz.cmd("idle")
    check(frame()[:2] == (600, 100), f"restored frame {frame()}")

    # double-click the title bar maximizes
    vin.click(700, 110)
    vin.click(700, 110)
    wz.wait(lambda: "M" in wz.window("deco")["flags"], "double-click maximize")
    wz.cmd("idle")
    vin.click(100, 10)
    vin.click(100, 10)
    wz.wait(lambda: "M" not in wz.window("deco")["flags"], "double-click restore")
    wz.cmd("idle")

    # drag the title bar
    time.sleep(0.45)  # not a double-click
    vin.drag(700, 110, 500, 300)
    wz.cmd("idle")
    check(frame()[:2] == (400, 290), f"title drag moved the frame to {frame()[:2]}")

    # drag the bottom-right corner: the client is asked for a bigger size
    x, y, w, h = frame()
    vin.drag(x + w - 1, y + h - 1, x + w + 49, y + h + 39)
    conn.pump(0.1)
    cfg = win.toplevel.last("configure")
    check((cfg["width"], cfg["height"]) == (350, 240),
          f"resize asked for {cfg['width']}x{cfg['height']}, want 350x240")

    # minimize, then close via the buttons
    x, y, w, h = frame()
    vin.click(*deco_button(x, y, w, 2))
    wz.wait(lambda: "m" in wz.window("deco")["flags"], "minimize button")
    wz.cmd("activate deco")
    wz.cmd("idle")
    vin.click(*deco_button(x, y, w, 0))
    conn.wait_for(lambda: win.toplevel.last("close") is not None, what="close event")
    win.destroy()
    conn.roundtrip()
    conn.close()
    wz.cmd("idle")


def check_partial_matches_full(wz, win, what):
    """Paints patches with damage for just those, so the following frames
    are partial, then compares the screen with a full redraw."""
    colors = [0xff0000, 0x00ff00, 0x0000ff, 0xffff00, 0xff00ff]
    for i, c in enumerate(colors):
        n = wz.stats()[0]["partial"]
        win.paint(c, 10 + 30 * i, 20 + 10 * i, 40, 30)
        wz.wait(lambda: wz.stats()[0]["partial"] > n, f"{what}: partial frame {i}")
    st = wz.stats()[0]
    check(st["mode"] == "partial" and 0 < st["damage"] < 0.02, f"{what}: last frame {st}")
    partial = wz.screenshot()
    wz.cmd("damage")
    wz.cmd("idle")
    full = wz.screenshot()
    bad = partial.differing(full)
    check(bad == 0, f"{what}: {bad} pixels differ between partial redraws and a full "
          f"one, in {getattr(partial, 'diff_box', None)}")
    return full


def test_damage_tracking(wz, ctx):
    """An idle desktop draws nothing; a client redraws only what it
    damaged, and the result is the same as a full redraw."""
    conn = wz.connect()
    win = wl.Window(conn, "dmg", 300, 200, 0x303030)
    wz.wait_window("dmg")
    wz.cmd("move 200 150 dmg")
    wz.cmd("idle")
    time.sleep(0.2)
    before = wz.stats()[0]
    time.sleep(1)
    after = wz.stats()[0]
    check(after["frames"] == before["frames"],
          f"idle desktop drew {after['frames'] - before['frames']:.0f} frames in a second")
    shot = check_partial_matches_full(wz, win, "1x")
    check(shot.get(200 + 10 + 30 * 4 + 5, 150 + 20 + 40 + 5) == (255, 0, 255),
          "last patch not on screen")
    check(shot.get(200 + 5, 150 + 5) == (0x30, 0x30, 0x30), "window background")
    # focus moving between windows recolours their title bars, though the
    # clients themselves draw nothing new
    other = wl.Window(conn, "dmg-deco", 200, 120, 0x404040, decorations=True)
    wz.wait_window("dmg-deco")
    wz.cmd("move 700 100 dmg-deco")
    wz.cmd("idle")
    wz.cmd("activate dmg")
    wz.cmd("idle")
    shot = wz.screenshot()
    wz.cmd("damage")
    wz.cmd("idle")
    bad = shot.differing(wz.screenshot())
    check(bad == 0, f"focus change: {bad} stale pixels in {getattr(shot, 'diff_box', None)}")
    other.destroy()
    win.destroy()
    conn.roundtrip()
    conn.close()
    wz.cmd("idle")


def test_direct_scanout(wz, ctx):
    """A fullscreen window with a buffer the size of the output is shown as
    it is, until something has to be drawn on top of it."""
    conn = wz.connect()
    win = wl.Window(conn, "game", 640, 480, 0x00aa55, follow_size=True)
    wz.wait_window("game")
    wz.cmd("fullscreen game")
    conn.wait_for(lambda: (win.w, win.h) == (W, H), what="fullscreen size")
    wz.cmd("idle")
    n = wz.stats()[0]["scanouts"]
    win.paint(0x2040ff, 100, 100, 50, 50)
    wz.wait(lambda: wz.stats()[0]["scanouts"] > n, "a scanned-out frame")
    check(wz.stats()[0]["mode"] == "scan-out", f"stats {wz.stats()[0]}")
    shot = wz.screenshot()
    check(shot.get(640, 360) == (0, 0xaa, 0x55) and shot.get(120, 120) == (0x20, 0x40, 0xff),
          f"scanned-out frame shows {shot.get(640, 360)} {shot.get(120, 120)}")
    # the HUD is drawn on top, so the window must be composited
    wz.cmd("hud on")
    n = wz.stats()[0]["frames"]
    win.paint(0x2040ff, 200, 100, 50, 50)
    wz.wait(lambda: wz.stats()[0]["frames"] > n, "a frame with the HUD")
    check(wz.stats()[0]["mode"] != "scan-out", "scanned out under the HUD")
    check(max(wz.screenshot().get(HUD := 20, HUD)) < 60, "HUD panel not drawn")
    wz.cmd("hud off")
    wz.cmd("fullscreen game")
    win.destroy()
    conn.roundtrip()
    conn.close()
    wz.cmd("idle")


def test_hud(wz, ctx):
    """Super+Shift+P shows frame times; it goes away again."""
    vin = ctx["vin"]
    clean = wz.screenshot()
    vin.key(25, MOD_SUPER | 1)  # Super+Shift+P
    wz.cmd("idle")
    shot = wz.screenshot()
    panel = shot.get(24, 24)
    check(panel != clean.get(24, 24) and max(panel) < 60, f"HUD background {panel}")
    text = sum(1 for y in range(20, 110, 2) for x in range(20, 310, 2)
               if min(shot.get(x, y)) > 180)
    check(text > 40, f"HUD text: {text} bright pixels")
    vin.key(25, MOD_SUPER | 1)
    wz.cmd("idle")
    check(wz.screenshot().differing(clean) == 0, "HUD still drawn after hiding it")


def test_lowres_faces(wz, ctx):
    """Expo faces are drawn at half size while zooming, sharp at rest."""
    wz.cmd("expo on")
    seen = set()
    deadline = time.time() + 3
    while time.time() < deadline:
        st = wz.stats()[0]
        seen.add((st["mode"], st["face_res"]))
        if wz.state()["expo"] == "1" and ("expo", 1.0) in seen and len(seen) > 2:
            break
        time.sleep(0.01)
    wz.cmd("idle")
    time.sleep(0.3)
    st = wz.stats()[0]
    wz.cmd("expo off")
    wz.cmd("idle")
    check(("expo", 0.5) in seen, f"no reduced-size frames while zooming: {seen}")
    check(st["mode"] == "expo" and st["face_res"] == 1.0, f"expo at rest: {st}")


def test_close(wz, ctx):
    ctx["app"].win.destroy()
    ctx["app"].conn.roundtrip()
    ctx["client"].send_signal(signal.SIGTERM)
    ctx["client"].wait(timeout=5)
    time.sleep(0.1)
    wz.cmd("idle")
    shot = wz.screenshot()
    check(shot.bbox(RED, step=2) is None and shot.bbox(BLUE, step=2) is None,
          "closed window still drawn")
    check(wz.windows() == [], "closed window still listed")


TESTS = [test_wallpaper, test_globals, test_window_placement, test_expo, test_scale,
         test_workspace_cube, test_client_window, test_click_focus_and_keys,
         test_shortcuts_inhibit, test_pointer_lock_and_confine, test_taskbar_minimize,
         test_workspaces_protocol, test_idle, test_session_lock, test_drag_and_clamp,
         test_output_scale_transform, test_output_power, test_hotplug,
         test_server_decorations, test_damage_tracking, test_direct_scanout, test_hud,
         test_lowres_faces, test_close]

CONFIG = """
# exercised by test_config_file
[general]
import_environment = no
[output HEADLESS-1]
scale = 2
transform = 180   ; upside down (inline comments are allowed)
adaptive_sync = fullscreen
[keyboard]
layout = de
repeat_rate = 30
[touchpad]
tap = no
[autostart]
exec = touch {marker}
[bogus]
nonsense = 1
"""


def test_config_file(binary, solid, node):
    """A second compositor started with a config file."""
    runtime_dir = tempfile.mkdtemp(prefix="wompiz-test-")
    os.chmod(runtime_dir, 0o700)
    marker = os.path.join(runtime_dir, "autostart-ran")
    wz = Wompiz(binary, runtime_dir, node, CONFIG.format(marker=marker))
    try:
        out = wz.outputs()[0]
        check(out["scale"] == 2 and out["transform"] == "180" and
              out["box"] == (0, 0, 640, 360), f"config not applied to the output: {out}")
        wz.wait(lambda: os.path.exists(marker), "autostart command to run")
        client = wz.spawn([solid, "100", "60", "ff0000", "red"])
        wz.wait_window("red")
        wz.cmd("move 10 20 red")
        wz.cmd("idle")
        shot = wz.screenshot()
        check((shot.w, shot.h) == (1280, 720), f"screenshot {shot.w}x{shot.h}")
        got = shot.bbox(RED)
        check(got and near(got, (20, 40, 220, 160)),
              f"window drawn at {got} on the flipped HiDPI output, want (20, 40, 220, 160)")
        client.terminate()
        client.wait(timeout=5)
        log = wz.logtext()
        check("ignoring 'nonsense = 1' in [bogus]" in log,
              "unknown config keys are not reported")
    finally:
        code = wz.stop()
        log = wz.logtext()
        shutil.rmtree(runtime_dir, ignore_errors=True)
    check(code == 0, f"wompiz exited with status {code}")
    return log


EFFECTS_CONFIG = """
[effects]
wobbly = no
[cube]
reflection = no
bogus = 1
"""

EFFECT_NAMES = {"shadows", "wobbly", "dim_inactive", "open_close", "zoom", "scale", "expo",
                "cube", "hud", "magic_lamp", "burn", "wall", "water", "blur", "switcher",
                "annotate", "color_filter"}


def raw_cmd(wz, line):
    """A command whose reply may be an error."""
    wz.sock.write(line + "\n")
    wz.sock.flush()
    return wz.sock.readline().strip()


def json_cmd(wz, req):
    return json.loads(raw_cmd(wz, json.dumps(req)))


def effect_info(wz, name):
    res = json_cmd(wz, {"command": "effects"})
    check(res["ok"], f"effects: {res}")
    return {e["name"]: e for e in res["effects"]}[name]


def option_value(effect, name):
    return {o["name"]: o["value"] for o in effect["options"]}[name]


def test_effects(binary, solid, node):
    """Effects from the config file and the environment, turned on and off
    and changed over the socket, with events for subscribers."""
    runtime_dir = tempfile.mkdtemp(prefix="wompiz-test-")
    os.chmod(runtime_dir, 0o700)
    os.environ["WOMPIZ_ZOOM_MAX"] = "2"
    try:
        wz = Wompiz(binary, runtime_dir, node, EFFECTS_CONFIG)
    finally:
        del os.environ["WOMPIZ_ZOOM_MAX"]
    clients = []
    try:
        res = json_cmd(wz, {"command": "effects"})
        names = {e["name"] for e in res["effects"]}
        check(names == EFFECT_NAMES, f"effects: {sorted(names)}")
        check(not effect_info(wz, "wobbly")["enabled"], "[effects] wobbly = no ignored")
        check(option_value(effect_info(wz, "cube"), "reflection") is False,
              "[cube] reflection = no ignored")
        check(option_value(effect_info(wz, "zoom"), "max") == 2, "WOMPIZ_ZOOM_MAX ignored")
        check("[cube] has no 'bogus'" in wz.logtext(), "unknown effect option not reported")
        for e in res["effects"]:
            for o in e["options"]:
                check(o["type"] in ("bool", "int", "float", "color", "string", "choice") and
                      o["label"] and "default" in o, f"{e['name']}.{o['name']}: {o}")

        # events, on a second connection
        sub = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
        sub.connect(os.path.join(runtime_dir, "wompiz.wayland-0.sock"))
        sub.settimeout(10)
        subf = sub.makefile("rw", buffering=1)
        subf.write("subscribe workspace window effect\n")
        subf.flush()
        check(subf.readline().strip() == "ok", "subscribe")

        clients.append(wz.spawn([solid, "200", "150", "ff0000", "red"]))
        wz.wait_window("red")
        ev = json.loads(subf.readline())
        check(ev["event"] == "window" and ev["change"] == "map" and
              ev["window"]["title"] == "red", f"map event: {ev}")
        clients.append(wz.spawn([solid, "200", "150", "00ff00", "green"]))
        wz.wait_window("green")
        json.loads(subf.readline())
        wz.cmd("move 100 100 red")
        wz.cmd("move 600 300 green")
        wz.cmd("workspace 2")
        ev = json.loads(subf.readline())
        check(ev == {"event": "workspace", "workspace": 2, "workspaces": 4},
              f"workspace event: {ev}")
        wz.cmd("workspace 0")
        json.loads(subf.readline())
        wz.cmd("idle")
        wins = json_cmd(wz, {"command": "windows"})["windows"]
        check({w["title"] for w in wins} == {"red", "green"} and
              [w for w in wins if w["focused"]][0]["title"] == "green", f"windows: {wins}")

        # shadows off and on again: back to the same pixels
        with_shadows = wz.screenshot()
        wz.cmd("effect shadows off")
        ev = json.loads(subf.readline())
        check(ev["event"] == "effect" and ev["effect"]["name"] == "shadows" and
              not ev["effect"]["enabled"], f"effect event: {ev}")
        wz.cmd("idle")
        plain = wz.screenshot()
        n = plain.differing(with_shadows)
        check(n > 1000, f"turning shadows off changed {n} pixels")
        wz.cmd("effect shadows on")
        wz.cmd("idle")
        check(wz.screenshot().differing(with_shadows) == 0, "shadows not drawn the same again")

        # an effect that is off by default: dims the window without focus
        wz.cmd("effect dim_inactive on")
        wz.cmd("idle")
        shot = wz.screenshot()
        check(near(shot.get(200, 175), (191, 0, 0), 3), f"inactive red: {shot.get(200, 175)}")
        check(shot.get(700, 375) == (0, 255, 0), f"focused green: {shot.get(700, 375)}")
        wz.cmd("set dim_inactive brightness 0.5")
        wz.cmd("idle")
        check(near(wz.screenshot().get(200, 175), (128, 0, 0), 3), "brightness option ignored")
        wz.cmd("effect dim_inactive off")

        # options are checked against their schema
        for bad in ("set cube reflection maybe", "set zoom max 1000", "set cube nope 1",
                    "set nope x 1", "effect nope on"):
            check(raw_cmd(wz, bad).startswith("error"), f"'{bad}' accepted")
        res = json_cmd(wz, {"command": "set", "effect": "zoom", "option": "max", "value": 99})
        check(res["ok"] is False and res["error"] == "invalid value", f"JSON set: {res}")
        res = json_cmd(wz, {"command": "set", "effect": "zoom", "option": "max", "value": 3})
        check(res == {"ok": True}, f"JSON set: {res}")
        wz.cmd("zoom 9")
        check(wz.state()["zoom"] == "3.00", f"zoom limit: {wz.state()}")
        wz.cmd("zoom 1")
        check(json_cmd(wz, {"command": "nonsense"})["ok"] is False, "unknown JSON command")
        check(json_cmd(wz, {"command": "action", "name": "expo", "arg": "on"})["ok"], "action")
        check(wz.state()["expo"] == "1", "JSON action did not open expo")
        wz.cmd("expo off")

        # without the cube, workspace switches are instant and "cube" is refused
        wz.cmd("effect cube off")
        check(raw_cmd(wz, "cube 30") == "error effect cube is off", "cube while off")
        wz.cmd("idle")
        before = wz.stats()[0]["frames"]
        wz.cmd("workspace 1")
        wz.cmd("idle")
        st = wz.stats()[0]
        check(st["mode"] != "cube" and st["frames"] - before <= 3,
              f"switch without the cube: {st['frames'] - before} frames, {st['mode']}")
        wz.cmd("workspace 0")
        wz.cmd("effect cube on")
        sub.close()
        for p in clients:
            p.terminate()
            p.wait(timeout=5)
        wz.cmd("idle")
    finally:
        code = wz.stop()
        log = wz.logtext()
        shutil.rmtree(runtime_dir, ignore_errors=True)
    check(code == 0, f"wompiz exited with status {code}")
    return log


MORE_EFFECTS_CONFIG = """
[effects]
magic_lamp = yes
burn = yes
water = yes
blur = yes
switcher = yes
annotate = yes
color_filter = yes
[water]
click = no
"""

KEY_LEFTALT, KEY_ENTER, KEY_Y = 56, 28, 21
BTN_RIGHT = 0x111
MOD_ALT = 8


def frames(wz):
    return wz.stats()[0]["frames"]


def test_more_effects(binary, solid, node):
    """The Phase 4 effects, each doing its thing, and each switched off
    without touching the others."""
    runtime_dir = tempfile.mkdtemp(prefix="wompiz-test-")
    os.chmod(runtime_dir, 0o700)
    wz = Wompiz(binary, runtime_dir, node, MORE_EFFECTS_CONFIG)
    clients = {}

    def spawn(color, title, w=300, h=200, x=None, y=None):
        clients[title] = wz.spawn([solid, str(w), str(h), color, title])
        wz.wait_window(title)
        if x is not None:
            wz.cmd(f"move {x} {y} {title}")
        wz.cmd("idle")

    try:
        vin = VInput(wz.connect())
        bare = wz.screenshot()
        spawn("ff0000", "red", x=100, y=100)
        spawn("00ff00", "green", x=500, y=100)
        spawn("0000ff", "blue", x=900, y=100)

        # magic lamp: minimizing takes frames, and the window is gone after
        f0 = frames(wz)
        wz.cmd("minimize red")
        wz.cmd("idle")
        check(frames(wz) - f0 > 5, f"lamp minimize drew {frames(wz) - f0} frames")
        shot = wz.screenshot()
        check(shot.get(250, 200) == bare.get(250, 200), f"red after the lamp: {shot.get(250, 200)}")
        f0 = frames(wz)
        wz.cmd("activate red")
        wz.cmd("idle")
        check(frames(wz) - f0 > 5, "lamp restore not animated")
        check(wz.screenshot().get(250, 200) == (255, 0, 0), "red not back after the lamp")

        # burn: closing burns away over many frames and leaves nothing
        f0 = frames(wz)
        clients.pop("blue").terminate()
        wz.wait(lambda: "blue" not in [w["title"] for w in wz.windows()], "blue to close")
        wz.cmd("idle")
        check(frames(wz) - f0 > 10, f"burn drew {frames(wz) - f0} frames")
        shot = wz.screenshot()
        check(shot.get(1050, 200) == bare.get(1050, 200), f"after burning: {shot.get(1050, 200)}")
        check(wz.state()["focus"] in ("red", "green"), "focus after close")

        # colour filter: a negative of the focused window, then of the screen
        wz.cmd("activate green")
        wz.cmd("idle")
        wz.cmd("filter-window on")
        wz.cmd("idle")
        shot = wz.screenshot()
        check(shot.get(650, 200) == (255, 0, 255) and shot.get(250, 200) == (255, 0, 0),
              f"filtered window: {shot.get(650, 200)}, {shot.get(250, 200)}")
        wz.cmd("filter-screen on")
        wz.cmd("idle")
        shot = wz.screenshot()
        check(shot.get(250, 200) == (0, 255, 255), f"negative screen: {shot.get(250, 200)}")
        wz.cmd("set color_filter filter grayscale")
        wz.cmd("idle")
        g = wz.screenshot().get(250, 200)
        check(g[0] == g[1] == g[2] and near(g, (54, 54, 54), 3), f"grayscale red: {g}")
        wz.cmd("filter-screen off")
        wz.cmd("filter-window off")
        wz.cmd("idle")
        check(wz.screenshot().get(650, 200) == (0, 255, 0), "filters not off")

        # annotate: a stroke over everything, then wiped
        before = wz.screenshot()
        wz.cmd("annotate 100 500 400 500 400 650")
        wz.cmd("idle")
        check(wz.state()["annotations"] == "1", f"annotations: {wz.state()}")
        shot = wz.screenshot()
        check(near(shot.get(250, 500), (255, 48, 64), 3), f"stroke: {shot.get(250, 500)}")
        vin.kbd.key(vin.t(), KEY_LEFTMETA, 1)
        vin.kbd.key(vin.t(), KEY_LEFTALT, 1)
        vin.kbd.modifiers(MOD_SUPER | MOD_ALT, 0, 0, 0)
        vin.drag(700, 500, 900, 600)
        check(wz.state()["annotations"] == "2", "Super+Alt+drag did not draw")
        vin.move_to(800, 700)
        vin.button(True, BTN_RIGHT)
        vin.button(False, BTN_RIGHT)
        vin.kbd.key(vin.t(), KEY_LEFTMETA, 0)
        vin.kbd.key(vin.t(), KEY_LEFTALT, 0)
        vin.kbd.modifiers(0, 0, 0, 0)
        vin.conn.roundtrip()
        wz.cmd("idle")
        check(wz.state()["annotations"] == "0", "Super+Alt+right click did not wipe")
        check(wz.screenshot().get(250, 500) == before.get(250, 500), "stroke left behind")

        # shift switcher: Alt+Tab, Tab, let go of Alt: two windows back
        spawn("ffff00", "yellow", x=300, y=400)
        wz.cmd("activate green")
        wz.cmd("activate yellow")
        wz.cmd("idle")  # most recent first: yellow, green, red
        vin.kbd.key(vin.t(), KEY_LEFTALT, 1)
        vin.kbd.modifiers(MOD_ALT, 0, 0, 0)
        vin.key(KEY_TAB)
        vin.key(KEY_TAB)
        wz.cmd("idle")
        check(wz.state()["switcher"] == "1", "Alt+Tab did not open the switcher")
        check(wz.state()["focus"] == "yellow", "focus moved before Alt was let go")
        vin.kbd.key(vin.t(), KEY_LEFTALT, 0)
        vin.kbd.modifiers(0, 0, 0, 0)
        vin.conn.roundtrip()
        wz.cmd("idle")
        st = wz.state()
        check(st["switcher"] == "0" and st["focus"] == "red", f"after Alt+Tab+Tab: {st}")
        vin.kbd.key(vin.t(), KEY_LEFTALT, 1)
        vin.kbd.modifiers(MOD_ALT, 0, 0, 0)
        vin.key(KEY_TAB)
        vin.key(KEY_ESC)
        vin.kbd.key(vin.t(), KEY_LEFTALT, 0)
        vin.kbd.modifiers(0, 0, 0, 0)
        vin.conn.roundtrip()
        wz.cmd("idle")
        check(wz.state()["focus"] == "red", "Escape did not cancel the switcher")

        # scale: typing filters by title, Enter picks the match
        wz.cmd("scale on")
        wz.cmd("idle")
        for code in (KEY_Y, KEY_E):
            vin.key(code)
        wz.cmd("idle")
        shot = wz.screenshot()
        check(not any(shot.get(x, y) in ((255, 0, 0), (0, 255, 0))
                      for x in range(0, W, 16) for y in range(0, H, 16)),
              "windows that do not match the filter still shown")
        vin.key(KEY_ENTER)
        wz.cmd("idle")
        st = wz.state()
        check(st["scale"] == "0" and st["focus"] == "yellow", f"scale filter pick: {st}")

        # water: a drop ripples the screen, which calms down again
        calm = wz.screenshot()
        wz.cmd("water 640 360")
        time.sleep(0.1)
        n = wz.screenshot().differing(calm)
        check(n > 2000, f"a drop changed only {n} pixels")
        wz.cmd("idle")
        n = wz.screenshot().differing(calm)
        check(n == 0, f"water not calm again: {n} pixels")

        # blur: what is behind a translucent window is blurred
        spawn("80f0f0f0", "glass", 500, 300, x=200, y=80)
        blurred = wz.screenshot()
        check(near(blurred.get(400, 230), blurred.get(420, 230), 40) and
              blurred.get(400, 230) != blurred.get(240, 230),
              "blur missing")
        wz.cmd("effect blur off")
        wz.cmd("idle")
        sharp = wz.screenshot()
        n = sharp.differing(blurred)
        check(n > 2000, f"turning blur off changed {n} pixels")
        # the edge of red under the glass is sharp without blur
        check(abs(sharp.get(398, 230)[0] - sharp.get(402, 230)[0]) > 50,
              f"sharp edge: {sharp.get(398, 230)} {sharp.get(402, 230)}")
        check(abs(blurred.get(398, 230)[0] - blurred.get(402, 230)[0]) < 40,
              f"blurred edge: {blurred.get(398, 230)} {blurred.get(402, 230)}")

        # the cube's shapes and extras all draw, and differently
        wz.cmd("cube 30")
        wz.cmd("idle")
        shots = {"cube": wz.screenshot()}
        for opt, val in (("shape", "cylinder"), ("shape", "sphere"), ("inside", "yes"),
                         ("windows_3d", "yes")):
            wz.cmd(f"set cube {opt} {val}")
            wz.cmd("cube 30")
            wz.cmd("idle")
            shots[val] = wz.screenshot()
            for other, s in shots.items():
                if other != val:
                    check(shots[val].differing(s) > 1000, f"{val} looks like {other}")
            if opt == "inside":
                wz.cmd("set cube inside no")
            if opt == "shape" and val == "sphere":
                wz.cmd("set cube shape cube")
        check(raw_cmd(wz, "cube off").startswith("error"), "'cube off' taken as an angle")
        wz.cmd("cube release")
        wz.cmd("set cube windows_3d no")
        wz.cmd("idle")

        # auto-rotate when idle, stopped by input
        wz.cmd("set cube auto_rotate 1")
        f0 = frames(wz)
        time.sleep(2.5)
        check(frames(wz) - f0 > 10, "the cube did not turn by itself")
        vin.move_to(640, 360)
        wz.cmd("idle")
        check(wz.state()["ws"] == "0", f"auto-rotate left {wz.state()['ws']}")
        wz.cmd("set cube auto_rotate 0")

        # the wall instead of the cube
        wz.cmd("effect cube off")
        wz.cmd("effect wall on")
        f0 = frames(wz)
        wz.cmd("workspace 1")
        wz.wait(lambda: wz.stats()[0]["mode"] == "wall", "the wall to draw the switch")
        wz.cmd("idle")
        check(frames(wz) - f0 > 5, "the wall did not slide")
        wz.cmd("workspace 0")
        wz.cmd("idle")
        wz.cmd("effect wall off")
        wz.cmd("effect cube on")

        # each switched off: the plain behaviour again
        for name in ("magic_lamp", "burn", "water", "switcher", "annotate", "color_filter"):
            wz.cmd(f"effect {name} off")
        check(raw_cmd(wz, "annotate clear").startswith("error"), "annotate while off")
        f0 = frames(wz)
        wz.cmd("minimize yellow")
        wz.cmd("idle")
        check(frames(wz) - f0 > 3, "open_close did not take minimize back")
        vin.kbd.key(vin.t(), KEY_LEFTALT, 1)
        vin.kbd.modifiers(MOD_ALT, 0, 0, 0)
        vin.key(KEY_TAB)
        vin.kbd.key(vin.t(), KEY_LEFTALT, 0)
        vin.kbd.modifiers(0, 0, 0, 0)
        vin.conn.roundtrip()
        wz.cmd("idle")
        check(wz.state()["switcher"] == "0", "switcher came up while off")
        for p in clients.values():
            p.terminate()
            p.wait(timeout=5)
        wz.cmd("idle")
    finally:
        for p in clients.values():
            if p.poll() is None:
                p.kill()
        code = wz.stop()
        log = wz.logtext()
        shutil.rmtree(runtime_dir, ignore_errors=True)
    check(code == 0, f"wompiz exited with status {code}")
    return log


SETTINGS = os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "tools",
                        "wompiz-settings")


def test_settings_app(binary, solid, node):
    """wompiz-settings changes wompiz and edits the config file in place;
    its window opens (when GTK 4 and libadwaita are there)."""
    runtime_dir = tempfile.mkdtemp(prefix="wompiz-test-")
    os.chmod(runtime_dir, 0o700)
    wz = Wompiz(binary, runtime_dir, node, "# keep me\n[cube]\nreflection = yes ; shiny\n")
    cfg = os.path.join(runtime_dir, "config")
    env = dict(wz.env, WOMPIZ_SOCK=os.path.join(runtime_dir, "wompiz.wayland-0.sock"),
               WOMPIZ_BIN=binary, NO_AT_BRIDGE="1")

    def settings(*args):
        return subprocess.run([sys.executable, SETTINGS, *args], env=env,
                              capture_output=True, text=True, timeout=30)
    try:
        r = settings("--set", "cube", "reflection", "no")
        check(r.returncode == 0, f"--set: {r.stderr}")
        text = open(cfg).read()
        check("# keep me" in text and "reflection = no ; shiny" in text, f"config:\n{text}")
        check(option_value(effect_info(wz, "cube"), "reflection") is False,
              "--set did not reach wompiz")
        r = settings("--enable", "wobbly", "no")
        check(r.returncode == 0 and "[effects]\nwobbly = no" in open(cfg).read(),
              f"--enable: {r.stderr}")
        check(not effect_info(wz, "wobbly")["enabled"], "--enable did not reach wompiz")
        check(settings("--set", "zoom", "max", "1000").returncode == 1, "bad value accepted")
        r = settings("--reset", "cube", "reflection")
        check(r.returncode == 0 and "reflection" not in open(cfg).read(),
              f"--reset: {open(cfg).read()}")
        check(option_value(effect_info(wz, "cube"), "reflection") is True,
              "--reset did not reach wompiz")
        # without wompiz it reads the same through "wompiz -E"
        r = settings("--list")
        check(r.returncode == 0 and "wobbly       off" in r.stdout, f"--list:\n{r.stdout}")

        has_gtk = subprocess.run(
            [sys.executable, "-c", "import gi; gi.require_version('Gtk', '4.0'); "
             "gi.require_version('Adw', '1'); from gi.repository import Adw"],
            capture_output=True).returncode == 0
        if has_gtk:
            app = subprocess.Popen([sys.executable, SETTINGS], env=env,
                                   stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
            try:
                wz.wait_window("wompiz Settings", timeout=30)
                w = wz.window("wompiz Settings")
                check(w["w"] > 300 and w["h"] > 300, f"settings window {w}")
            finally:
                app.terminate()
                app.wait(timeout=10)
        else:
            print("  (no GTK 4 / libadwaita for Python: window not checked)")
    finally:
        code = wz.stop()
        log = wz.logtext()
        shutil.rmtree(runtime_dir, ignore_errors=True)
    check(code == 0, f"wompiz exited with status {code}")
    return log


WS_COLORS = [(220, 40, 40), (40, 200, 60), (50, 80, 230), (230, 210, 40), (200, 50, 200),
             (40, 210, 210)]

RELOAD_CONFIG = """
[general]
workspaces = {n}
[keys]
Super+X = {x_action}
Super+E = none
{extra_keys}
[decorations]
active_color = {color}
[wallpaper]
{images}
"""


def test_config_reload(binary, solid, node):
    """Keys, workspaces, wallpapers and decorations from the config file,
    changed while running: by saving the file, and with wompizctl."""
    runtime_dir = tempfile.mkdtemp(prefix="wompiz-test-")
    os.chmod(runtime_dir, 0o700)
    marker = os.path.join(runtime_dir, "key-ran")
    images = ""
    for i, c in enumerate(WS_COLORS):
        write_png(os.path.join(runtime_dir, f"ws{i}.png"), 64, 36, c)
        images += f"image{i + 1} = {runtime_dir}/ws{i}.png\n"

    def config(**kw):
        args = dict(n=6, x_action="expo", color="#804020", images=images,
                    extra_keys=f"Super+Z = exec touch {marker}")
        args.update(kw)
        return RELOAD_CONFIG.format(**args)

    wz = Wompiz(binary, runtime_dir, node, config())
    cfg_path = os.path.join(runtime_dir, "config")
    ctl = os.path.join(os.path.dirname(binary), "wompizctl")
    try:
        check(wz.state()["workspaces"] == "6", f"state {wz.state()}")
        tool = wz.connect()
        vin = VInput(tool)
        # key bindings from the file
        vin.key(KEY_E, MOD_SUPER)
        check(wz.state()["expo"] == "0", "Super+E = none did not unbind it")
        vin.key(45, MOD_SUPER)  # KEY_X
        check(wz.state()["expo"] == "1", "Super+X = expo did not work")
        vin.key(KEY_ESC)
        wz.cmd("idle")
        vin.key(44, MOD_SUPER)  # KEY_Z
        wz.wait(lambda: os.path.exists(marker), "Super+Z = exec to run")

        # each workspace shows its own image
        shot = wz.screenshot()
        check(shot.get(W // 2, H // 2) == WS_COLORS[0], f"ws 1 wallpaper {shot.get(640, 360)}")
        wz.cmd("workspace 4")
        wz.cmd("idle")
        check(wz.screenshot().get(W // 2, H // 2) == WS_COLORS[4], "ws 5 wallpaper")
        wz.cmd("workspace 0")
        wz.cmd("idle")

        # a six-sided cube: halfway between faces 1 and 2, both show and the
        # face behind does not
        wz.cmd("cube 30")
        time.sleep(0.3)
        shot = wz.screenshot()
        wz.cmd("cube release")
        wz.cmd("idle")

        def share(pred):
            return shot.fraction(lambda p: pred(*p))
        red = share(lambda r, g, b: r > 60 and r > 2.5 * g and r > 2.5 * b)
        green = share(lambda r, g, b: g > 60 and g > 2.5 * r and g > 2.5 * b)
        yellow = share(lambda r, g, b: r > 60 and g > 60 and r > 2.5 * b and g > 2.5 * b)
        check(red > 0.05 and green > 0.05 and yellow < 0.001,
              f"cube at 30 degrees: red {red:.1%} green {green:.1%} yellow {yellow:.1%}")

        # the title bar colour from the file
        conn = wz.connect()
        win = wl.Window(conn, "deco", 300, 200, 0x00aa00, decorations=True)
        wz.wait_window("deco")
        wz.cmd("move 100 100 deco")
        wz.cmd("idle")
        px = wz.screenshot().get(140, 100 + TITLE_H - 3)
        check(near(px, (0x80, 0x40, 0x20), 14), f"title colour {px}, want ~#804020")

        # save a new config: fewer workspaces, other keys and colours
        vin.key(6, MOD_SUPER | 1)  # Super+Shift+5: take the window to workspace 5
        check(wz.window("deco")["ws"] == 4 and wz.state()["ws"] == "4",
              f"Super+Shift+5: {wz.window('deco')}")
        with open(cfg_path + ".tmp", "w") as f:  # the way editors save
            f.write(config(n=3, x_action="scale", color="#205080", extra_keys=""))
        os.rename(cfg_path + ".tmp", cfg_path)
        wz.wait(lambda: wz.state()["workspaces"] == "3", "reload after saving the file")
        wz.cmd("idle")
        check(wz.window("deco")["ws"] == 2 and wz.state()["ws"] == "2",
              f"window not moved off a removed workspace: {wz.window('deco')}")
        vin.key(45, MOD_SUPER)
        check(wz.state()["scale"] == "1", "reloaded Super+X = scale did not work")
        vin.key(KEY_ESC)
        wz.cmd("idle")
        os.remove(marker)
        vin.key(44, MOD_SUPER)
        time.sleep(0.3)
        check(not os.path.exists(marker), "removed Super+Z binding still runs")
        wz.cmd("move 100 100 deco")
        wz.cmd("idle")
        px = wz.screenshot().get(140, 100 + TITLE_H - 3)
        check(near(px, (0x20, 0x50, 0x80), 14), f"reloaded title colour {px}")

        # wompizctl
        with open(cfg_path, "w") as f:
            f.write(config(n=5))
        out = subprocess.run([ctl, "reload"], env=wz.env, capture_output=True, text=True)
        check(out.returncode == 0 and out.stdout.startswith("ok"),
              f"wompizctl reload: {out.returncode} {out.stdout!r} {out.stderr!r}")
        out = subprocess.run([ctl, "state"], env=wz.env, capture_output=True, text=True)
        check("workspaces=5" in out.stdout, f"wompizctl state: {out.stdout!r}")
        out = subprocess.run([ctl, "no-such-command"], env=wz.env, capture_output=True)
        check(out.returncode == 1, f"wompizctl error exit status {out.returncode}")
        win.destroy()
        conn.roundtrip()
        conn.close()
    finally:
        code = wz.stop()
        log = wz.logtext()
        shutil.rmtree(runtime_dir, ignore_errors=True)
    check(code == 0, f"wompiz exited with status {code}")
    return log


def bad_log_lines(log):
    return [line for line in log.splitlines()
            if "AddressSanitizer" in line or "runtime error:" in line
            or "shader compile failed" in line or "shader link failed" in line
            or "Assertion" in line]


def main():
    if len(sys.argv) < 3:
        print(__doc__)
        return 2
    binary, solid = map(os.path.abspath, sys.argv[1:3])
    only = set(sys.argv[3:])
    nodes = sorted(glob.glob("/dev/dri/renderD*"))
    node = os.environ.get("WOMPIZ_TEST_RENDER_NODE") or (nodes[0] if nodes else None)
    if not node or not os.access(node, os.R_OK | os.W_OK):
        print("SKIP: no usable GPU render node")
        return SKIP
    if not shutil.which("grim"):
        print("SKIP: grim not installed")
        return SKIP

    runtime_dir = tempfile.mkdtemp(prefix="wompiz-test-")
    os.chmod(runtime_dir, 0o700)
    wz = Wompiz(binary, runtime_dir, node)
    ctx = {"solid": solid}
    failed = 0
    ran = 0
    try:
        for test in TESTS:
            if only and test.__name__ not in only and test.__name__ not in (
                    "test_globals", "test_window_placement", "test_client_window"):
                continue
            ran += 1
            t0 = time.time()
            try:
                test(wz, ctx)
                print(f"PASS {test.__name__} ({time.time() - t0:.1f}s)", flush=True)
            except Fail as e:
                failed += 1
                print(f"FAIL {test.__name__}: {e}", flush=True)
            except Exception as e:  # timeouts, broken pipes, protocol errors
                failed += 1
                print(f"ERROR {test.__name__}: {type(e).__name__}: {e}", flush=True)
                if wz.proc.poll() is not None:
                    break
    finally:
        if ctx.get("client") and ctx["client"].poll() is None:
            ctx["client"].kill()
        code = wz.stop()
        log = wz.logtext()
        shutil.rmtree(runtime_dir, ignore_errors=True)

    for extra in (test_config_file, test_config_reload, test_effects, test_more_effects,
                  test_settings_app):
        if only and extra.__name__ not in only:
            continue
        ran += 1
        t0 = time.time()
        try:
            log += extra(binary, solid, node)
            print(f"PASS {extra.__name__} ({time.time() - t0:.1f}s)")
        except Exception as e:
            failed += 1
            print(f"FAIL {extra.__name__}: {type(e).__name__}: {e}")

    bad = bad_log_lines(log)
    if bad:
        failed += 1
        print("FAIL log contains errors:\n  " + "\n  ".join(bad[:20]))
    if code not in (0, None):
        failed += 1
        print(f"FAIL wompiz exited with status {code}")
    if failed:
        print("---- wompiz log (tail) ----")
        print("\n".join(log.splitlines()[-40:]))
    print(f"{ran} tests, {failed} failed")
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
