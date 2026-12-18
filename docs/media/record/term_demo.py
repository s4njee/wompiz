"""Fixed, made-up terminal content for the demo recordings (no real user,
host or file names)."""
import math, os, random, re, subprocess, sys, time

R = "\x1b[0m"
def c(n): return f"\x1b[{n}m"
BLUE, CYAN, GREEN, MAG, YEL, RED, GREY, BOLD = c(34), c(36), c(32), c(35), c(33), c(31), c("90"), c(1)
PROMPT = f"{BLUE}{BOLD}~/wompiz{R} {MAG}❯{R} "
out = sys.stdout

def hide_cursor():
    out.write("\x1b[?25l")

def typed(cmd, delay=0.0):
    out.write(PROMPT)
    out.flush()
    for ch in cmd:
        out.write(ch)
        out.flush()
        if delay:
            time.sleep(delay)
    out.write("\n")

KW = r"\b(static|struct|const|double|float|int|bool|void|return|for|if|else|while|unsigned)\b"

def hl(line):
    line = re.sub(r"(/\*.*?\*/|//.*$)", lambda m: GREY + m.group(1) + R, line)
    if GREY in line:
        return line
    line = re.sub(r"(\"[^\"]*\")", GREEN + r"\1" + R, line)
    line = re.sub(KW, MAG + r"\1" + R, line)
    line = re.sub(r"\b(\d+(\.\d+)?f?)\b", YEL + r"\1" + R, line)
    line = re.sub(r"\b([a-z_]+)(?=\()", BLUE + r"\1" + R, line)
    return line

CODE = """/* One step of the spring mesh behind wobbly windows */
static void wobbly_step(struct wobbly *w, double dt) {
\tfor (int i = 0; i < w->n; i++) {
\t\tstruct node *p = &w->nodes[i];
\t\tdouble fx = -w->friction * p->vx;
\t\tdouble fy = -w->friction * p->vy;
\t\tfor (int k = 0; k < p->springs; k++) {
\t\t\tstruct spring *s = &p->spring[k];
\t\t\tfx += w->k * (s->other->x - p->x - s->dx);
\t\t\tfy += w->k * (s->other->y - p->y - s->dy);
\t\t}
\t\tp->vx += fx * dt;
\t\tp->vy += fy * dt;
\t}
\tsettle(w, dt); /* 60 Hz or 240 Hz, same wobble */
}"""

def code():
    hide_cursor()
    typed("bat src/wobbly.c")
    for i, l in enumerate(CODE.split("\n"), 1):
        out.write(f"{GREY}{i:3d} │{R} {hl(l.replace(chr(9), '    '))}\n")
    out.flush()

def effects():
    hide_cursor()
    typed("wompizctl effects")
    r = subprocess.run([os.environ["WOMPIZCTL"], "effects"], capture_output=True, text=True)
    for line in r.stdout.splitlines()[1:]:
        parts = line.split()
        if len(parts) >= 2:
            name, on = parts[0], parts[1]
            mark = f"{GREEN}● on {R}" if on in ("1", "on", "yes") else f"{GREY}○ off{R}"
            out.write(f"  {mark}  {name}\n")
    out.flush()

def build():
    hide_cursor()
    typed("meson compile -C build")
    files = ["main", "view", "render", "gl", "effect", "snapshot", "effects_wobbly",
             "effects_cube", "effects_expo", "effects_scale", "effects_switcher",
             "effects_magic_lamp", "effects_burn", "effects_blur", "effects_water"]
    n = len(files) + 2
    for i, f in enumerate(files, 1):
        out.write(f"{GREY}[{i}/{n}]{R} Compiling C object {CYAN}wompiz.p/src_{f}.c.o{R}\n")
    out.write(f"{GREY}[{n-1}/{n}]{R} Linking target {GREEN}{BOLD}wompiz{R}\n")
    out.write(f"{GREY}[{n}/{n}]{R} Linking target {GREEN}{BOLD}wompizctl{R}\n")
    out.write(PROMPT)
    out.flush()

def top():
    """A small animated system monitor with made-up numbers."""
    hide_cursor()
    random.seed(4)
    hist = [0.3] * 44
    t0 = time.time()
    while True:
        t = time.time() - t0
        out.write("\x1b[H\x1b[2J")
        out.write(f" {BOLD}{CYAN}cpu{R}\n")
        for core in range(8):
            v = 0.5 + 0.45 * math.sin(t * (1.3 + core * 0.37) + core)
            n = int(v * 30)
            col = GREEN if v < 0.6 else YEL if v < 0.85 else RED
            out.write(f" {GREY}{core}{R} {col}{'▮' * n}{GREY}{'·' * (30 - n)}{R} {int(v*100):3d}%\n")
        hist = hist[1:] + [0.5 + 0.4 * math.sin(t * 2.1) * math.cos(t * 0.7)]
        bars = " ▁▂▃▄▅▆▇█"
        out.write(f"\n {BOLD}{MAG}gpu{R}  {''.join(bars[int(h * 8)] for h in hist)}\n")
        out.write(f"\n {BOLD}{BLUE}mem{R}  {BLUE}{'▮' * 19}{GREY}{'·' * 11}{R}  9.6 / 16 GiB\n")
        out.flush()
        time.sleep(0.12)

def neofetch():
    hide_cursor()
    typed("wompiz --version")
    art = [f"{CYAN}   ╭───────╮   {R}", f"{CYAN}  ╱       ╱│   {R}", f"{CYAN} ╭───────╮ │   {R}",
           f"{CYAN} │ {MAG}w o m{CYAN} │ │   {R}", f"{CYAN} │ {MAG}p i z{CYAN} │╱    {R}", f"{CYAN} ╰───────╯     {R}"]
    info = [f"{BOLD}wompiz{R} 0.1.0", f"{GREY}────────────{R}", f"{BLUE}wlroots{R}  0.20",
            f"{BLUE}renderer{R} GLES2", f"{BLUE}effects{R}  17", f"{BLUE}license{R}  MIT"]
    for a, b in zip(art, info):
        out.write(f" {a} {b}\n")
    out.write("\n " + "".join(f"\x1b[4{i}m   " for i in range(8)) + R + "\n")
    out.flush()

{"code": code, "effects": effects, "build": build, "top": top, "fetch": neofetch}[sys.argv[1]]()
while True:
    time.sleep(3600)
