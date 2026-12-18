"""Small libadwaita windows with made-up content, for the demo recordings.
usage: gtk_demo.py KIND TITLE WIDTH HEIGHT"""
import math
import sys

import cairo
import gi

gi.require_version("Gtk", "4.0")
gi.require_version("Adw", "1")
from gi.repository import Adw, Gio, GLib, Gtk  # noqa: E402

KIND, TITLE, W, H = sys.argv[1], sys.argv[2], int(sys.argv[3]), int(sys.argv[4])

PALETTES = [
    ((0.98, 0.45, 0.35), (0.55, 0.20, 0.75)),
    ((0.20, 0.80, 0.75), (0.10, 0.25, 0.65)),
    ((1.00, 0.80, 0.30), (0.95, 0.35, 0.30)),
    ((0.40, 0.85, 0.45), (0.05, 0.45, 0.55)),
    ((0.60, 0.50, 1.00), (0.95, 0.40, 0.70)),
    ((0.15, 0.60, 0.95), (0.55, 0.90, 0.95)),
    ((0.95, 0.55, 0.20), (0.35, 0.15, 0.30)),
    ((0.85, 0.90, 0.40), (0.25, 0.70, 0.40)),
    ((0.95, 0.30, 0.50), (0.30, 0.20, 0.60)),
]


def art(i, radius=10, rings=True):
    """A gradient tile with soft circles: looks like a photo or album art."""
    a, b = PALETTES[i % len(PALETTES)]

    def draw(area, cr, w, h):
        cr.new_sub_path()
        r = radius
        cr.arc(w - r, r, r, -math.pi / 2, 0)
        cr.arc(w - r, h - r, r, 0, math.pi / 2)
        cr.arc(r, h - r, r, math.pi / 2, math.pi)
        cr.arc(r, r, r, math.pi, 3 * math.pi / 2)
        cr.close_path()
        cr.clip()
        g = cairo.LinearGradient(0, 0, w, h)
        g.add_color_stop_rgb(0, *a)
        g.add_color_stop_rgb(1, *b)
        cr.set_source(g)
        cr.paint()
        if rings:
            for k in range(3):
                cx = w * (0.25 + 0.3 * ((i * 7 + k * 3) % 5) / 4)
                cy = h * (0.3 + 0.4 * ((i * 3 + k * 5) % 4) / 3)
                rg = cairo.RadialGradient(cx, cy, 0, cx, cy, w * (0.25 + 0.1 * k))
                rg.add_color_stop_rgba(0, 1, 1, 1, 0.35)
                rg.add_color_stop_rgba(1, 1, 1, 1, 0)
                cr.set_source(rg)
                cr.paint()

    da = Gtk.DrawingArea()
    da.set_draw_func(draw)
    return da


def glyph(kind, size=16, color=(1, 1, 1)):
    """Icons drawn by hand: some symbolic SVGs fail to load headless."""
    def draw(area, cr, w, h):
        cr.set_source_rgb(*color)
        cx, cy, s = w / 2, h / 2, size / 2
        if kind in ("prev", "next"):
            d = -1 if kind == "prev" else 1
            for off in (-0.45, 0.45):
                x = cx + off * s
                cr.move_to(x - d * 0.45 * s, cy - 0.6 * s)
                cr.line_to(x + d * 0.45 * s, cy)
                cr.line_to(x - d * 0.45 * s, cy + 0.6 * s)
                cr.close_path()
            cr.fill()
        elif kind == "pause":
            cr.rectangle(cx - 0.5 * s, cy - 0.6 * s, 0.33 * s, 1.2 * s)
            cr.rectangle(cx + 0.17 * s, cy - 0.6 * s, 0.33 * s, 1.2 * s)
            cr.fill()
        elif kind in ("sun", "cloud", "rain", "partly"):
            if kind in ("sun", "partly"):
                sx, sy, r = (cx, cy, s * 0.45) if kind == "sun" else (cx - s * 0.25, cy - s * 0.25, s * 0.4)
                cr.set_source_rgb(1.0, 0.78, 0.25)
                cr.arc(sx, sy, r, 0, 2 * math.pi)
                cr.fill()
                cr.set_line_width(max(1.5, s * 0.08))
                for k in range(8):
                    a = k * math.pi / 4
                    cr.move_to(sx + math.cos(a) * r * 1.3, sy + math.sin(a) * r * 1.3)
                    cr.line_to(sx + math.cos(a) * r * 1.6, sy + math.sin(a) * r * 1.6)
                cr.stroke()
            if kind in ("cloud", "rain", "partly"):
                cr.set_source_rgb(0.88, 0.9, 0.95)
                by = cy + s * 0.15
                for (dx, dy, r) in ((-0.35, 0.05, 0.3), (0.0, -0.12, 0.38), (0.35, 0.05, 0.3)):
                    cr.arc(cx + dx * s, by + dy * s, r * s, 0, 2 * math.pi)
                    cr.fill()
                cr.rectangle(cx - 0.35 * s, by, 0.7 * s, 0.3 * s)
                cr.fill()
            if kind == "rain":
                cr.set_source_rgb(0.45, 0.7, 1.0)
                cr.set_line_width(max(1.5, s * 0.08))
                for dx in (-0.3, 0.0, 0.3):
                    cr.move_to(cx + dx * s, cy + s * 0.55)
                    cr.line_to(cx + dx * s - s * 0.1, cy + s * 0.85)
                cr.stroke()
    da = Gtk.DrawingArea(content_width=size + 4, content_height=size + 4)
    da.set_draw_func(draw)
    return da


def photos():
    box = Gtk.FlowBox(selection_mode=Gtk.SelectionMode.NONE, column_spacing=10,
                      row_spacing=10, max_children_per_line=4, min_children_per_line=3,
                      homogeneous=True)
    box.set_margin_top(12)
    box.set_margin_bottom(12)
    box.set_margin_start(12)
    box.set_margin_end(12)
    for i in range(12):
        t = art(i)
        t.set_size_request(110, 90)
        box.append(t)
    sw = Gtk.ScrolledWindow(vexpand=True)
    sw.set_child(box)
    return sw, "Photos"


def music():
    outer = Gtk.Box(orientation=Gtk.Orientation.VERTICAL, spacing=14)
    for m in ("top", "bottom", "start", "end"):
        getattr(outer, f"set_margin_{m}")(20)
    cover = art(4)
    cover.set_size_request(-1, 200)
    cover.set_vexpand(True)
    outer.append(cover)
    t = Gtk.Label(label="Northern Lights", xalign=0)
    t.add_css_class("title-2")
    outer.append(t)
    a = Gtk.Label(label="Aurora Ensemble", xalign=0)
    a.add_css_class("dim-label")
    outer.append(a)
    bar = Gtk.ProgressBar(fraction=0.38)
    outer.append(bar)

    def tick():
        bar.set_fraction((bar.get_fraction() + 0.002) % 1)
        return True
    GLib.timeout_add(60, tick)
    ctl = Gtk.Box(spacing=18, halign=Gtk.Align.CENTER)
    for icon in ("prev", "pause", "next"):
        b = Gtk.Button(child=glyph(icon, 14))
        b.add_css_class("circular")
        if icon == "pause":
            b.add_css_class("suggested-action")
            b.set_size_request(48, 48)
        ctl.append(b)
    outer.append(ctl)
    return outer, "Music"


def weather():
    outer = Gtk.Box(orientation=Gtk.Orientation.VERTICAL, spacing=6)
    for m in ("top", "bottom", "start", "end"):
        getattr(outer, f"set_margin_{m}")(22)
    top = Gtk.Box(spacing=16)
    icon = glyph("partly", 64)
    top.append(icon)
    v = Gtk.Box(orientation=Gtk.Orientation.VERTICAL)
    temp = Gtk.Label(label="21°", xalign=0)
    temp.add_css_class("title-1")
    v.append(temp)
    d = Gtk.Label(label="Partly cloudy · Feels like 19°", xalign=0)
    d.add_css_class("dim-label")
    v.append(d)
    top.append(v)
    outer.append(top)
    lst = Gtk.ListBox(selection_mode=Gtk.SelectionMode.NONE, margin_top=14)
    lst.add_css_class("boxed-list")
    for day, ic, hi, lo in (("Tomorrow", "sun", 24, 14), ("Saturday", "rain", 18, 12),
                            ("Sunday", "cloud", 19, 11), ("Monday", "partly", 23, 13)):
        row = Adw.ActionRow(title=day, subtitle=f"{hi}° / {lo}°")
        row.add_prefix(glyph(ic, 22))
        lst.append(row)
    outer.append(lst)
    return outer, "Weather"


def notes():
    outer = Gtk.Box(orientation=Gtk.Orientation.VERTICAL, spacing=10)
    for m in ("top", "bottom", "start", "end"):
        getattr(outer, f"set_margin_{m}")(16)
    lst = Gtk.ListBox(selection_mode=Gtk.SelectionMode.NONE)
    lst.add_css_class("boxed-list")
    for done, text in ((True, "Wobbly windows"), (True, "Desktop cube"),
                       (True, "Magic lamp"), (True, "Burn"), (False, "Release 0.1"),
                       (False, "Write the man page")):
        row = Adw.ActionRow(title=text)
        cb = Gtk.CheckButton(active=done)
        row.add_prefix(cb)
        lst.append(row)
    outer.append(lst)
    return outer, "To do"


def on_activate(app):
    Adw.StyleManager.get_default().set_color_scheme(Adw.ColorScheme.FORCE_DARK)
    win = Adw.ApplicationWindow(application=app, title=TITLE, default_width=W,
                                default_height=H)
    body, heading = {"photos": photos, "music": music, "weather": weather,
                     "notes": notes}[KIND]()
    view = Adw.ToolbarView()
    hb = Adw.HeaderBar(title_widget=Adw.WindowTitle(title=heading))
    view.add_top_bar(hb)
    view.set_content(body)
    win.set_content(view)
    win.present()


app = Adw.Application(application_id=f"app.{KIND}",
                      flags=Gio.ApplicationFlags.NON_UNIQUE)
app.connect("activate", on_activate)
app.run([])
