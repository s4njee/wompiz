# Demo media

The GIFs in the main README, recorded in a headless wompiz with the scripts
in [`record/`](record). Nothing on screen is real: the terminal text, photos,
music, weather and to-do windows are made up by `term_demo.py` and
`gtk_demo.py`.

To record them again after changing an effect (needs a GPU render node,
`wf-recorder`, `ffmpeg`, `alacritty`, and PyGObject with GTK 4 and
libadwaita):

```sh
for s in docs/media/record/scenes/*.py; do python3 docs/media/record/rec.py "$s"; done
python3 docs/media/record/encode_all.py
```

`rec.py` writes `record/out/NAME.mp4`; `encode_all.py` turns those into the
GIFs here. Each scene is a short script: open windows, then drive the
pointer and keyboard inside `with record("name"):`.
