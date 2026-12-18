"""Records one demo scene for the README.

usage: python3 rec.py SCENE.py [CONFIG_FILE]

Starts wompiz on the headless backend at normal animation speed, opens demo
windows with made-up content, runs SCENE with the helpers below (term, gtk,
record, glide, drag, chord, ...) and writes out/NAME.mp4 with wf-recorder.
Needs a GPU render node, wf-recorder, alacritty and PyGObject with GTK 4 and
libadwaita. WOMPIZ_TEST_RENDER_NODE picks the render node."""
import glob, os, signal, subprocess, sys, tempfile, shutil, time, math

HERE = os.path.dirname(os.path.abspath(__file__))
REPO = os.path.normpath(os.path.join(HERE, "..", "..", ".."))
B = os.environ.get("WOMPIZ_BUILD", os.path.join(REPO, "build"))
sys.path.insert(0, os.path.join(REPO, "tests"))
import headless_test as ht  # noqa: E402
OUT = os.path.join(HERE, "out")
os.makedirs(OUT, exist_ok=True)
script = sys.argv[1]
cfg = open(sys.argv[2]).read() if len(sys.argv) > 2 else ""

node = os.environ.get("WOMPIZ_TEST_RENDER_NODE") or sorted(glob.glob("/dev/dri/renderD*"))[0]
rt = tempfile.mkdtemp(prefix="wz-rec-"); os.chmod(rt, 0o700)
wz = ht.Wompiz(B + "/wompiz", rt, node, cfg, anim_speed="1")
env = dict(wz.env)
env.update({"WOMPIZ_SOCK": os.path.join(rt, "wompiz.wayland-0.sock"),
            "WOMPIZCTL": os.path.join(B, "wompizctl"), "GDK_BACKEND": "wayland",
            "GTK_A11Y": "none", "NO_AT_BRIDGE": "1", "LANG": "en_US.UTF-8",
            "HOME": os.path.join(rt, "home")})
os.makedirs(env["HOME"], exist_ok=True)
procs = []

def launch(argv, title, x=None, y=None):
    p = subprocess.Popen(argv, env=env, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL,
                         cwd=env["HOME"])
    procs.append(p)
    wz.wait_window(title, timeout=20)
    if x is not None:
        wz.cmd(f"move {x} {y} {title}")
    wz.cmd("idle")
    return p

def term(title, mode, cols=70, lines=18, x=None, y=None, opacity=1.0):
    return launch(["alacritty", "--config-file", os.path.join(HERE, "alacritty.toml"),
                   "-o", f"window.dimensions.columns={cols}", "-o", f"window.dimensions.lines={lines}",
                   "-o", f"window.opacity={opacity}", "--title", title, "--class", "Alacritty",
                   "-e", "python3", os.path.join(HERE, "term_demo.py"), mode], title, x, y)

def gtk(kind, title, w, h, x=None, y=None):
    return launch(["python3", os.path.join(HERE, "gtk_demo.py"), kind, title, str(w), str(h)],
                  title, x, y)

def settings(x=None, y=None):
    return launch(["python3", os.path.join(REPO, "tools", "wompiz-settings")], "wompiz Settings",
                  x, y)

def solid(color, title, w, h, x=None, y=None):
    return launch([B + "/tests/solid-client", str(w), str(h), color, title], title, x, y)

def sh(cmd):
    return ht.raw_cmd(wz, cmd)

class record:
    def __init__(self, name):
        self.name = name
    def __enter__(self):
        self.path = os.path.join(OUT, self.name + ".mp4")
        self.p = subprocess.Popen(["wf-recorder", "-y", "-f", self.path, "-c", "libx264rgb",
                                   "-p", "crf=6", "-p", "preset=ultrafast", "-r", "30"],
                                  env=env, stdout=subprocess.DEVNULL, stderr=subprocess.PIPE)
        time.sleep(0.8)
        return self
    def __exit__(self, *a):
        time.sleep(0.3)
        self.p.send_signal(signal.SIGINT)
        try:
            err = self.p.communicate(timeout=120)[1]
        except subprocess.TimeoutExpired:
            self.p.kill(); err = self.p.communicate()[1]
        if not os.path.exists(self.path) or os.path.getsize(self.path) == 0:
            print("wf-recorder:", err.decode()[-800:])
        print("recorded", self.path)

vin = ht.VInput(wz.connect())
cur = [640, 360]

def glide(x, y, dur=0.6):
    x0, y0 = cur
    n = max(2, int(dur * 120))
    for i in range(1, n + 1):
        t = i / n
        e = t * t * (3 - 2 * t)
        vin.move_to(x0 + (x - x0) * e, y0 + (y - y0) * e)
        time.sleep(dur / n)
    cur[:] = [x, y]

def warp(x, y):
    vin.move_to(x, y); cur[:] = [x, y]

def press(btn=ht.BTN_LEFT): vin.button(True, btn)
def release(btn=ht.BTN_LEFT): vin.button(False, btn)
def click(btn=ht.BTN_LEFT):
    press(btn); time.sleep(0.05); release(btn)

def drag(path, dur=1.0, btn=ht.BTN_LEFT, hold=0.0):
    """Drags along a list of points, eased between each."""
    press(btn)
    time.sleep(0.1)
    for (x, y) in path:
        glide(x, y, dur / len(path))
    time.sleep(hold)
    release(btn)

MODS = {"shift": (42, 1), "ctrl": (29, 4), "alt": (56, 8), "super": (125, 64)}
held = []

def hold(*mods):
    for m in mods:
        vin.kbd.key(vin.t(), MODS[m][0], 1); held.append(m)
    vin.kbd.modifiers(sum(MODS[m][1] for m in held), 0, 0, 0); vin.conn.roundtrip()

def let_go(*mods):
    for m in mods or list(held):
        vin.kbd.key(vin.t(), MODS[m][0], 0); held.remove(m)
    vin.kbd.modifiers(sum(MODS[m][1] for m in held), 0, 0, 0); vin.conn.roundtrip()

def tap(code):
    vin.kbd.key(vin.t(), code, 1); vin.conn.roundtrip(); time.sleep(0.04)
    vin.kbd.key(vin.t(), code, 0); vin.conn.roundtrip()

def chord(code, *mods):
    hold(*mods); time.sleep(0.05); tap(code); time.sleep(0.05); let_go(*mods)

KEY = {c: k for c, k in zip("qwertyuiop", range(16, 26))}
KEY.update({c: k for c, k in zip("asdfghjkl", range(30, 39))})
KEY.update({c: k for c, k in zip("zxcvbnm", range(44, 51))})
KEY.update({str(i): 1 + i for i in range(1, 10)}); KEY["0"] = 11
KEY.update({"tab": 15, "enter": 28, "esc": 1, "left": 105, "right": 106, "up": 103,
            "down": 108, "space": 57, "backspace": 14})

def typ(text, delay=0.12):
    for ch in text:
        tap(KEY[ch]); time.sleep(delay)

def wait(s): time.sleep(s)

def idle(): wz.cmd("idle")

def ws(n): sh(f"workspace {n}"); idle()

def three():
    term("Terminal", "code", 72, 20, 60, 60)
    gtk("photos", "Photos", 520, 420, 700, 110)
    gtk("music", "Music", 340, 470, 420, 200)

def five():
    three()
    gtk("weather", "Weather", 400, 420, 130, 250)
    gtk("notes", "To do", 380, 400, 860, 290)

def four_workspaces():
    three()
    ws(1); gtk("weather", "Weather", 420, 440, 140, 110); term("btop", "top", 52, 16, 640, 220)
    ws(2); gtk("notes", "To do", 420, 420, 740, 90); term("Build", "build", 70, 20, 90, 200)
    ws(3); term("About", "fetch", 56, 12, 400, 230); gtk("photos", "Gallery", 460, 380, 560, 300)
    ws(0)

def spin(x0, x1, dur, y=360, back=None):
    """Ctrl+Alt+drag the cube from x0 to x1 (and on to back)."""
    glide(x0, y, 0.3)
    hold("ctrl", "alt"); press()
    glide(x1, y, dur)
    if back is not None:
        glide(back, y, dur * 0.8)
    release(); let_go()

try:
    warp(1240, 690)
    exec(open(script).read())
finally:
    for p in procs:
        if p.poll() is None:
            p.terminate()
    for p in procs:
        try: p.wait(timeout=5)
        except Exception: p.kill()
    wz.stop()
    log = wz.logtext()
    bad = [l for l in log.splitlines() if "[ERROR]" in l]
    if bad: print("LOG:", "\n".join(bad[:20]))
    shutil.rmtree(rt, ignore_errors=True)
