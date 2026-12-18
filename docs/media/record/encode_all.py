"""Turns the recordings in out/ into the README's GIFs in docs/media/.

usage: python3 encode_all.py   (after rec.py has recorded every scene)

The hero (cube) is 720 px wide at 18 fps with a full palette; the rest are
480 px at 15 fps with 128 colours, which is all a README table cell shows."""
import os
import shutil
import subprocess

HERE = os.path.dirname(os.path.abspath(__file__))
MEDIA = os.path.dirname(HERE)
CLIPS = ["cube", "wobbly", "expo", "scale", "switcher", "magic-lamp", "burn", "cube-shapes",
         "windows-3d", "cube-inside", "wall", "blur", "water", "color-filter", "annotate", "zoom"]
START = {"cube": 0.9, "burn": 1.2}  # skip the recorder's warm-up
LONGEST = {"water": 7.6}

total = 0
for c in CLIPS:
    src = os.path.join(HERE, "out", c + ".mp4")
    dst = os.path.join(MEDIA, c + ".gif")
    dur = float(subprocess.run(["ffprobe", "-v", "error", "-show_entries", "format=duration",
                                "-of", "csv=p=0", src], capture_output=True, text=True,
                               check=True).stdout)
    ss = START.get(c, 0.7)
    t = min(dur - ss - 0.25, LONGEST.get(c, 99))
    hero = c == "cube"
    subprocess.run(["python3", os.path.join(HERE, "togif.py"), src, dst, "--ss", str(ss),
                    "--t", f"{t:.2f}", "--w", "720" if hero else "480",
                    "--fps", "18" if hero else "15", "--dither", "bayer:bayer_scale=2",
                    "--colors", "256" if hero else "128"], check=True)
    total += os.path.getsize(dst)
    print(f"{c:14s} {t:5.1f}s {os.path.getsize(dst) / 1e6:5.2f} MB")
shutil.copy(os.path.join(HERE, "out", "settings.png"), os.path.join(MEDIA, "settings.png"))
print(f"total {total / 1e6:.1f} MB")
