#!/usr/bin/env python3
"""config.example documents every effect option: uncomment them all and
wompiz must accept each line, with the documented defaults. Needs no GPU
("wompiz -E" reads the config and exits)."""
import json
import os
import re
import subprocess
import sys
import tempfile

wompiz = sys.argv[1]
example = os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "config.example")
schema = json.loads(subprocess.run([wompiz, "-E"], env=dict(os.environ, WOMPIZ_CONFIG=""),
                                   capture_output=True, text=True, check=True).stdout)
effects = {e["name"]: e for e in schema["effects"]}
sections = {"effects"} | set(effects)

out, section, documented = [], None, set()
for line in open(example).read().splitlines():
    m = re.match(r"(?:# )?\[(.+)\]$", line)  # "# [output X]" starts one too
    if m:
        section = m.group(1)
    m = re.match(r"# (\w+) =(?: (.*))?$", line)
    if m and section in sections:
        line = line[2:]
        documented.add((section, m.group(1)))
    out.append(line)

failures = []
for e in effects.values():
    if ("effects", e["name"]) not in documented:
        failures.append(f"[effects] {e['name']} not in config.example")
    for o in e["options"]:
        if (e["name"], o["name"]) not in documented:
            failures.append(f"[{e['name']}] {o['name']} not in config.example")

with tempfile.NamedTemporaryFile("w", suffix=".conf", delete=False) as f:
    f.write("\n".join(out) + "\n")
try:
    r = subprocess.run([wompiz, "-c", f.name, "-E"], capture_output=True, text=True)
finally:
    os.unlink(f.name)
if r.returncode or r.stderr.strip():
    failures.append(f"wompiz complained:\n{r.stderr}")
else:
    got = {e["name"]: e for e in json.loads(r.stdout)["effects"]}
    for name, e in effects.items():
        if got[name]["enabled"] != e["default"]:
            failures.append(f"[effects] {name}: example says "
                            f"{'yes' if got[name]['enabled'] else 'no'}, default differs")
        for o, g in zip(e["options"], got[name]["options"]):
            if g["value"] != o["value"]:
                failures.append(f"[{name}] {o['name']}: example gives {g['value']}, "
                                f"default is {o['value']}")
for f in failures:
    print("FAIL:", f)
sys.exit(1 if failures else 0)
