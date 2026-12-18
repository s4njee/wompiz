#!/usr/bin/env python3
"""Unit tests for wompiz-settings' in-place config editing. No GPU or
display needed."""
import importlib.machinery
import importlib.util
import os
import sys
import tempfile

HERE = os.path.dirname(os.path.abspath(__file__))
loader = importlib.machinery.SourceFileLoader(
    "wompiz_settings", os.path.join(HERE, "..", "tools", "wompiz-settings"))
spec = importlib.util.spec_from_loader("wompiz_settings", loader)
ws = importlib.util.module_from_spec(spec)
loader.exec_module(ws)

failures = 0


def check(cond, msg):
    global failures
    if not cond:
        failures += 1
        print("FAIL:", msg)


def edited(text, *ops):
    with tempfile.TemporaryDirectory() as d:
        path = os.path.join(d, "sub", "config")
        if text is not None:
            os.makedirs(os.path.dirname(path))
            with open(path, "w") as f:
                f.write(text)
        cfg = ws.ConfigFile(path)
        for op in ops:
            getattr(cfg, op[0])(*op[1:])
        created = cfg.save()
        with open(path) as f:
            return f.read(), created


ORIG = """# my settings
[general]
workspaces = 6

[cube]
reflection = yes ; shiny floor
zoom = 1.5

[keys]
Super+X = expo
"""

# a value changes where it is, comment kept, nothing else touched
out, created = edited(ORIG, ("set", "cube", "reflection", "no"))
check(out == ORIG.replace("reflection = yes ; shiny", "reflection = no ; shiny"),
      f"in-place change:\n{out}")
check(not created, "an existing file counted as new")

# a new key goes at the end of its section, before the blank line
out, _ = edited(ORIG, ("set", "cube", "reflection_opacity", "0.4"))
check("zoom = 1.5\nreflection_opacity = 0.4\n\n[keys]" in out, f"new key:\n{out}")

# a new section is appended
out, _ = edited(ORIG, ("set", "effects", "wobbly", "no"))
check(out.endswith("Super+X = expo\n\n[effects]\nwobbly = no\n"), f"new section:\n{out}")

# remove (reset to default) drops every line for the key in that section only
out, _ = edited(ORIG + "[cube]\nzoom = 2\n[other]\nzoom = 3\n", ("remove", "cube", "zoom"))
check("zoom = 1.5" not in out and "zoom = 2" not in out and "zoom = 3" in out,
      f"remove:\n{out}")

# the last of repeated sections / keys is the one changed (later lines win)
out, _ = edited("[cube]\nzoom = 1\n[cube]\nzoom = 2\n", ("set", "cube", "zoom", "3"))
check(out == "[cube]\nzoom = 1\n[cube]\nzoom = 3\n", f"later key:\n{out}")

# comments that look like keys are not keys
cfg_text = "[cube]\n# zoom = 9\n"
out, _ = edited(cfg_text, ("set", "cube", "zoom", "4"))
check(out == "[cube]\n# zoom = 9\nzoom = 4\n", f"commented key:\n{out}")

# a file (and its folder) that doesn't exist yet
out, created = edited(None, ("set", "cube", "reflection", "no"))
check(out == "[cube]\nreflection = no\n" and created, f"new file:\n{out}")

# get reads back what wompiz would use
with tempfile.TemporaryDirectory() as d:
    p = os.path.join(d, "config")
    with open(p, "w") as f:
        f.write(ORIG)
    cfg = ws.ConfigFile(p)
    check(cfg.get("cube", "reflection") == "yes", "get with inline comment")
    check(cfg.get("cube", "nope") is None, "get missing")

# values in config syntax
opt = {"type": "float"}
check(ws.format_value(opt, 0.55) == "0.55", "float format")
check(ws.format_value({"type": "int"}, 27.6) == "28", "int format")
check(ws.format_value({"type": "bool"}, False) == "no", "bool format")
check(ws.parse_value({"type": "bool"}, "Yes") is True, "bool parse")
try:
    ws.parse_value({"type": "bool"}, "maybe")
    check(False, "bad bool accepted")
except ValueError:
    pass

sys.exit(1 if failures else 0)
