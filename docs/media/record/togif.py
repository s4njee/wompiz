"""One clip to a GIF with its own palette (ffmpeg palettegen/paletteuse).
usage: togif.py IN.mp4 OUT.gif [--ss S] [--t T] [--w 800] [--fps 25] [--dither D] [--colors N]"""
import argparse, subprocess
a = argparse.ArgumentParser()
a.add_argument("inp"); a.add_argument("out")
a.add_argument("--ss", type=float, default=0); a.add_argument("--t", type=float)
a.add_argument("--w", type=int, default=800); a.add_argument("--fps", type=int, default=25)
a.add_argument("--dither", default="bayer:bayer_scale=3"); a.add_argument("--colors", type=int, default=256)
a.add_argument("--crop", default=None)
o = a.parse_args()
vf = []
if o.crop: vf.append(f"crop={o.crop}")
vf += [f"fps={o.fps}", f"scale={o.w}:-2:flags=lanczos",
       f"split[a][b];[a]palettegen=max_colors={o.colors}:stats_mode=full[p];[b][p]paletteuse=dither={o.dither}:diff_mode=rectangle"]
cmd = ["ffmpeg", "-v", "error", "-y", "-ss", str(o.ss)] + (["-t", str(o.t)] if o.t else []) + \
      ["-i", o.inp, "-vf", ",".join(vf), "-loop", "0", o.out]
subprocess.run(cmd, check=True)
