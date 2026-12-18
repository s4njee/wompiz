#!/usr/bin/env python3
"""Headless end-to-end tests for wompiz.

Starts wompiz on the wlroots headless backend, drives it through its control
socket, takes screenshots with grim and checks pixels.  Standard library
only.  Exits 77 (meson's "skipped") when there is no GPU render node or no
grim, because wompiz needs GLES2.

Usage: headless_test.py WOMPIZ_BINARY SOLID_CLIENT_BINARY
"""
import glob
import os
import shutil
import signal
import socket
import subprocess
import sys
import tempfile
import time

SKIP = 77
W, H = 1280, 720  # headless output size
RED = (255, 0, 0)


class Fail(Exception):
    pass


def check(cond, msg):
    if not cond:
        raise Fail(msg)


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


class Wompiz:
    def __init__(self, binary, runtime_dir, render_node):
        self.env = dict(os.environ)
        for var in ("WAYLAND_DISPLAY", "DISPLAY", "WAYLAND_SOCKET"):
            self.env.pop(var, None)
        self.env.update({
            "XDG_RUNTIME_DIR": runtime_dir,
            "WLR_BACKENDS": "headless",
            "WLR_HEADLESS_OUTPUTS": "1",
            "WLR_LIBINPUT_NO_DEVICES": "1",
            "WLR_RENDER_DRM_DEVICE": render_node,
            "WOMPIZ_ANIM_SPEED": "4",
            "ASAN_OPTIONS": "detect_leaks=0",
        })
        self.log = open(os.path.join(runtime_dir, "wompiz.log"), "w+")
        self.proc = subprocess.Popen([binary], env=self.env, stdout=self.log,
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

    def windows(self):
        n = int(self.cmd("windows").split()[1])
        wins = []
        for _ in range(n):
            f = self.sock.readline().rstrip("\n").split(" ", 6)
            wins.append({"ws": int(f[0]), "x": int(f[1]), "y": int(f[2]),
                         "w": int(f[3]), "h": int(f[4]), "mapped": f[5] == "1",
                         "title": f[6] if len(f) > 6 else ""})
        return wins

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


# ------------------------------------------------------------------ tests

def test_wallpaper(wz, ctx):
    shot = wz.screenshot()
    check((shot.w, shot.h) == (W, H), f"output is {shot.w}x{shot.h}")
    # no pure-black pixels: catches broken shaders (NaNs render as black),
    # e.g. the sin()-hash dither bug. Skip the corner where a cursor may be.
    black = [(x, y) for y in range(0, H, 2) for x in range(0, W, 2)
             if (x > 64 or y > 64) and shot.get(x, y) == (0, 0, 0)]
    check(not black, f"{len(black)} black wallpaper pixels, first at {black[:3]}")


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


def test_close(wz, ctx):
    ctx["client"].send_signal(signal.SIGTERM)
    ctx["client"].wait(timeout=5)
    time.sleep(0.1)
    wz.cmd("idle")
    check(wz.screenshot().bbox(RED, step=2) is None, "closed window still drawn")
    check(wz.windows() == [], "closed window still listed")


TESTS = [test_wallpaper, test_window_placement, test_expo, test_scale,
         test_workspace_cube, test_close]


def main():
    if len(sys.argv) != 3:
        print(__doc__)
        return 2
    binary, solid = map(os.path.abspath, sys.argv[1:])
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
    try:
        for test in TESTS:
            t0 = time.time()
            try:
                test(wz, ctx)
                print(f"PASS {test.__name__} ({time.time() - t0:.1f}s)")
            except Fail as e:
                failed += 1
                print(f"FAIL {test.__name__}: {e}")
            except Exception as e:  # timeouts, broken pipes...
                failed += 1
                print(f"ERROR {test.__name__}: {type(e).__name__}: {e}")
                break
    finally:
        if ctx.get("client") and ctx["client"].poll() is None:
            ctx["client"].kill()
        code = wz.stop()
        log = wz.logtext()
        shutil.rmtree(runtime_dir, ignore_errors=True)

    bad = [l for l in log.splitlines()
           if "AddressSanitizer" in l or "runtime error:" in l
           or "shader compile failed" in l or "shader link failed" in l]
    if bad:
        failed += 1
        print("FAIL log contains errors:\n  " + "\n  ".join(bad[:20]))
    if code not in (0, None):
        failed += 1
        print(f"FAIL wompiz exited with status {code}")
    if failed:
        print("---- wompiz log (tail) ----")
        print("\n".join(log.splitlines()[-40:]))
    print(f"{len(TESTS)} tests, {failed} failed")
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
