/*
 * Server-side decorations, drawn by wompiz like Compiz's decorator: a title
 * bar with minimize, maximize and close buttons and rounded top corners, and
 * a thin border. They are part of the window, so they wobble, fade and
 * spin on the cube with it.
 *
 * The title bar is rendered with cairo and pango into a texture, and
 * re-rendered only when its look changes (size, scale, focus, hovered or
 * pressed button, title). The border is a 1x1 texture stretched over each
 * side.
 *
 * Which windows get them: xdg-shell windows whose xdg-decoration (or KDE
 * server-decoration) mode is server-side, and X11 windows that do not ask
 * for no decorations. See decoration_apply() in session.c for how the mode
 * is chosen.
 */
#define _POSIX_C_SOURCE 200809L
#include <math.h>
#include <stdlib.h>
#include <string.h>
#include <drm_fourcc.h>
#include <pango/pangocairo.h>
#include <wlr/render/wlr_texture.h>
#include <wlr/types/wlr_server_decoration.h>
#include <wlr/util/log.h>
#include "wompiz.h"

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

#define RESIZE_GRAB 8 /* invisible resize margin outside the frame */
#define CORNER_GRAB 16 /* how far along an edge a corner reaches */

/* ------------------------------------------------------------ geometry */

static bool x11_wants_decorations(struct wlr_xwayland_surface *xw) {
	if (xw->decorations != WLR_XWAYLAND_SURFACE_DECORATIONS_ALL) {
		return false; /* _MOTIF_WM_HINTS: the app draws its own (GTK CSD) */
	}
	const enum wlr_xwayland_net_wm_window_type bare[] = {
		WLR_XWAYLAND_NET_WM_WINDOW_TYPE_SPLASH,
		WLR_XWAYLAND_NET_WM_WINDOW_TYPE_DOCK,
		WLR_XWAYLAND_NET_WM_WINDOW_TYPE_NOTIFICATION,
		WLR_XWAYLAND_NET_WM_WINDOW_TYPE_TOOLTIP,
		WLR_XWAYLAND_NET_WM_WINDOW_TYPE_DROPDOWN_MENU,
		WLR_XWAYLAND_NET_WM_WINDOW_TYPE_POPUP_MENU,
		WLR_XWAYLAND_NET_WM_WINDOW_TYPE_COMBO,
		WLR_XWAYLAND_NET_WM_WINDOW_TYPE_DND,
		WLR_XWAYLAND_NET_WM_WINDOW_TYPE_DESKTOP,
	};
	for (size_t i = 0; i < sizeof(bare) / sizeof(bare[0]); i++) {
		if (wlr_xwayland_surface_has_window_type(xw, bare[i])) {
			return false;
		}
	}
	return true;
}

bool view_wants_ssd(struct wz_view *v) {
	struct wz_server *s = v->server;
	if (v->xw) {
		/* X11 apps that do not draw their own title bar always need one */
		return x11_wants_decorations(v->xw);
	}
	if (v->decoration) {
		return v->decoration->current.mode ==
			WLR_XDG_TOPLEVEL_DECORATION_V1_MODE_SERVER_SIDE;
	}
	if (s->kde_deco) {
		struct wlr_server_decoration *d;
		wl_list_for_each(d, &s->kde_deco->decorations, link) {
			if (d->surface == v->xdg->base->surface) {
				return d->mode == WLR_SERVER_DECORATION_MANAGER_MODE_SERVER;
			}
		}
	}
	return false;
}

struct wz_deco_ext view_deco_ext(struct wz_view *v) {
	struct wz_deco_ext e = { 0 };
	if (v->fullscreen || !view_wants_ssd(v)) {
		return e;
	}
	const struct wz_config *c = &v->server->cfg;
	e.top = c->deco.title_height;
	if (!v->maximized) {
		e.left = e.right = e.bottom = c->deco.border_width;
	}
	return e;
}

/* Title bar buttons from the right: close, maximize, minimize. Centre and
 * radius in title bar coordinates (frame width fw, title height th). */
static enum wz_deco_part button_part(int idx) {
	const enum wz_deco_part parts[] = { DECO_CLOSE, DECO_MAXIMIZE, DECO_MINIMIZE };
	return parts[idx];
}

static void button_geo(int fw, int th, int idx, double *cx, double *cy, double *r) {
	double size = round(th * 0.6), margin = floor((th - size) / 2), gap = round(size / 3);
	*r = size / 2;
	*cx = fw - margin - *r - idx * (size + gap);
	*cy = th / 2.0;
}

static double buttons_width(int th) {
	double cx, cy, r;
	button_geo(0, th, 2, &cx, &cy, &r);
	return -cx + r + floor((th - round(th * 0.6)) / 2);
}

enum wz_deco_part deco_part_at(struct wz_view *v, double lx, double ly,
		uint32_t *edges) {
	*edges = 0;
	struct wz_deco_ext e = view_deco_ext(v);
	if (!e.top) {
		return DECO_NONE;
	}
	struct wlr_box f = view_geo(v);
	double x0 = f.x, y0 = f.y, x1 = f.x + f.width, y1 = f.y + f.height;
	if (lx < x0 - RESIZE_GRAB || lx >= x1 + RESIZE_GRAB ||
			ly < y0 - RESIZE_GRAB || ly >= y1 + RESIZE_GRAB) {
		return DECO_NONE;
	}
	if (!v->maximized) {
		int b = e.left > 2 ? e.left : 2;
		if (lx < x0 + b) {
			*edges |= WLR_EDGE_LEFT;
		} else if (lx >= x1 - b) {
			*edges |= WLR_EDGE_RIGHT;
		}
		if (ly < y0 + 3) {
			*edges |= WLR_EDGE_TOP;
		} else if (ly >= y1 - b) {
			*edges |= WLR_EDGE_BOTTOM;
		}
		/* corners reach a little way along each edge */
		if (*edges & (WLR_EDGE_TOP | WLR_EDGE_BOTTOM)) {
			if (lx < x0 + CORNER_GRAB) {
				*edges |= WLR_EDGE_LEFT;
			} else if (lx >= x1 - CORNER_GRAB) {
				*edges |= WLR_EDGE_RIGHT;
			}
		} else if (*edges & (WLR_EDGE_LEFT | WLR_EDGE_RIGHT)) {
			if (ly < y0 + CORNER_GRAB) {
				*edges |= WLR_EDGE_TOP;
			} else if (ly >= y1 - CORNER_GRAB) {
				*edges |= WLR_EDGE_BOTTOM;
			}
		}
		if (*edges) {
			return DECO_EDGE;
		}
	}
	if (lx < x0 || lx >= x1 || ly < y0 || ly >= y0 + e.top) {
		return DECO_NONE;
	}
	for (int i = 0; i < 3; i++) {
		double cx, cy, r;
		button_geo(f.width, e.top, i, &cx, &cy, &r);
		if (hypot(lx - x0 - cx, ly - y0 - cy) <= r + 2) {
			return button_part(i);
		}
	}
	return DECO_TITLE;
}

/* ----------------------------------------------------------- rendering */

static void rounded_top(cairo_t *cr, double w, double h, double r) {
	cairo_new_path(cr);
	cairo_move_to(cr, 0, h);
	if (r > 0) {
		cairo_arc(cr, r, r, r, M_PI, 1.5 * M_PI);
		cairo_arc(cr, w - r, r, r, 1.5 * M_PI, 2 * M_PI);
	} else {
		cairo_line_to(cr, 0, 0);
		cairo_line_to(cr, w, 0);
	}
	cairo_line_to(cr, w, h);
	cairo_close_path(cr);
}

static void draw_button(cairo_t *cr, enum wz_deco_part part, double cx, double cy,
		double r, bool active, bool hover, bool pressed, bool maximized) {
	double a = pressed ? 0.45 : hover ? 0.32 : 0.16;
	cairo_new_path(cr);
	cairo_arc(cr, cx, cy, r, 0, 2 * M_PI);
	if (part == DECO_CLOSE && (active || hover)) {
		double k = pressed ? 0.75 : hover ? 1.1 : 0.95;
		cairo_set_source_rgb(cr, 0.80 * k, 0.30 * k, 0.27 * k);
	} else {
		cairo_set_source_rgba(cr, 1, 1, 1, a);
	}
	cairo_fill(cr);

	double g = r * 0.42;
	cairo_set_source_rgba(cr, 1, 1, 1, active || hover ? 0.95 : 0.6);
	cairo_set_line_width(cr, 1.5);
	cairo_set_line_cap(cr, CAIRO_LINE_CAP_ROUND);
	cairo_new_path(cr);
	switch (part) {
	case DECO_CLOSE:
		cairo_move_to(cr, cx - g, cy - g);
		cairo_line_to(cr, cx + g, cy + g);
		cairo_move_to(cr, cx + g, cy - g);
		cairo_line_to(cr, cx - g, cy + g);
		break;
	case DECO_MAXIMIZE:
		if (maximized) { /* "restore": two overlapping squares */
			cairo_rectangle(cr, cx - g, cy - g * 0.4, g * 1.4, g * 1.4);
			cairo_move_to(cr, cx - g * 0.4, cy - g * 0.4);
			cairo_line_to(cr, cx - g * 0.4, cy - g);
			cairo_line_to(cr, cx + g, cy - g);
			cairo_line_to(cr, cx + g, cy + g * 0.4);
			cairo_line_to(cr, cx + g * 0.4, cy + g * 0.4);
		} else {
			cairo_rectangle(cr, cx - g, cy - g, 2 * g, 2 * g);
		}
		break;
	case DECO_MINIMIZE:
		cairo_move_to(cr, cx - g, cy + g * 0.3);
		cairo_line_to(cr, cx + g, cy + g * 0.3);
		break;
	default:
		break;
	}
	cairo_stroke(cr);
}

static bool look_equal(const struct wz_title_look *a, const struct wz_title_look *b) {
	return a->w == b->w && a->h == b->h && a->scale == b->scale &&
		a->active == b->active && a->maximized == b->maximized &&
		a->hover == b->hover && a->pressed == b->pressed &&
		a->generation == b->generation;
}

static struct wlr_texture *render_title(struct wz_server *s, const struct wz_title_look *l,
		const char *title) {
	const struct wz_config *c = &s->cfg;
	int pw = (int)ceil(l->w * l->scale), ph = (int)ceil(l->h * l->scale);
	cairo_surface_t *cs = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, pw, ph);
	cairo_t *cr = cairo_create(cs);
	cairo_scale(cr, (double)pw / l->w, (double)ph / l->h);

	const float *base = l->active ? c->deco.active : c->deco.inactive;
	cairo_pattern_t *grad = cairo_pattern_create_linear(0, 0, 0, l->h);
	cairo_pattern_add_color_stop_rgb(grad, 0, fmin(1, base[0] * 1.15 + 0.04),
		fmin(1, base[1] * 1.15 + 0.04), fmin(1, base[2] * 1.15 + 0.04));
	cairo_pattern_add_color_stop_rgb(grad, 0.6, base[0], base[1], base[2]);
	cairo_pattern_add_color_stop_rgb(grad, 1, base[0], base[1], base[2]);
	rounded_top(cr, l->w, l->h, l->maximized ? 0 : c->deco.corner_radius);
	cairo_set_source(cr, grad);
	cairo_fill(cr);
	cairo_pattern_destroy(grad);

	for (int i = 0; i < 3; i++) {
		double cx, cy, r;
		button_geo(l->w, l->h, i, &cx, &cy, &r);
		enum wz_deco_part part = button_part(i);
		draw_button(cr, part, cx, cy, r, l->active, l->hover == part,
			l->pressed == part, l->maximized);
	}

	/* the title, centred in the space left of the buttons */
	double pad = 12, avail = l->w - buttons_width(l->h) - 2 * pad;
	if (title && *title && avail > 8) {
		PangoLayout *layout = pango_cairo_create_layout(cr);
		PangoFontDescription *font = pango_font_description_from_string(c->deco.font);
		pango_layout_set_font_description(layout, font);
		pango_font_description_free(font);
		pango_layout_set_text(layout, title, -1);
		pango_layout_set_single_paragraph_mode(layout, TRUE);
		pango_layout_set_ellipsize(layout, PANGO_ELLIPSIZE_END);
		pango_layout_set_width(layout, (int)(avail * PANGO_SCALE));
		int tw, th;
		pango_layout_get_pixel_size(layout, &tw, &th);
		const float *fg = l->active ? c->deco.active_text : c->deco.inactive_text;
		cairo_set_source_rgb(cr, fg[0], fg[1], fg[2]);
		cairo_move_to(cr, pad + (avail - tw) / 2, (l->h - th) / 2.0);
		pango_cairo_show_layout(cr, layout);
		g_object_unref(layout);
	}

	cairo_destroy(cr);
	cairo_surface_flush(cs);
	struct wlr_texture *tex = wlr_texture_from_pixels(s->renderer, DRM_FORMAT_ARGB8888,
		cairo_image_surface_get_stride(cs), pw, ph, cairo_image_surface_get_data(cs));
	cairo_surface_destroy(cs);
	return tex;
}

static const char *view_title_text(struct wz_view *v) {
	const char *t = v->xdg ? v->xdg->title : v->xw->title;
	return t ? t : "";
}

static void drop_texture(struct wz_view *v) {
	if (v->deco_tex) {
		wlr_texture_destroy(v->deco_tex);
		v->deco_tex = NULL;
	}
	free(v->deco_title);
	v->deco_title = NULL;
}

/* Renders title bars whose look changed. Called before each frame, outside
 * the render pass. */
void deco_prepare(struct wz_server *s) {
	float scale = 1;
	struct wz_output *o;
	wl_list_for_each(o, &s->outputs, link) {
		scale = fmaxf(scale, o->wlr_output->scale);
	}
	struct wz_view *focus = focused_view(s);
	struct wz_view *v;
	wl_list_for_each(v, &s->views, link) {
		struct wz_deco_ext e = view_deco_ext(v);
		if (!v->mapped || !e.top) {
			continue;
		}
		struct wz_title_look l = {
			.w = view_geo(v).width, .h = e.top, .scale = scale,
			.active = v == focus, .maximized = v->maximized,
			.hover = s->deco_hover == v ? s->deco_hover_part : DECO_NONE,
			.pressed = s->deco_pressed == v ? s->deco_pressed_part : DECO_NONE,
			.generation = s->deco_generation,
		};
		const char *title = view_title_text(v);
		if (v->deco_tex && look_equal(&l, &v->deco_look) &&
				v->deco_title && !strcmp(title, v->deco_title)) {
			continue;
		}
		drop_texture(v);
		v->deco_tex = render_title(s, &l, title);
		v->deco_title = strdup(title);
		v->deco_look = l;
	}
}

static struct wlr_texture *pixel(struct wz_server *s, const float c[3]) {
	uint32_t px = 0xff000000u | (uint32_t)lroundf(c[0] * 255) << 16 |
		(uint32_t)lroundf(c[1] * 255) << 8 | (uint32_t)lroundf(c[2] * 255);
	return wlr_texture_from_pixels(s->renderer, DRM_FORMAT_ARGB8888, 4, 1, 1, &px);
}

/* (Re)creates what depends on the config: border colours, title bars, and
 * the decoration mode offered to clients. */
void deco_config_changed(struct wz_server *s) {
	for (int i = 0; i < 2; i++) {
		if (s->deco_px[i]) {
			wlr_texture_destroy(s->deco_px[i]);
		}
	}
	s->deco_px[0] = pixel(s, s->cfg.deco.inactive);
	s->deco_px[1] = pixel(s, s->cfg.deco.active);
	s->deco_generation++;
	if (s->kde_deco) {
		wlr_server_decoration_manager_set_default_mode(s->kde_deco,
			s->cfg.deco.server_side ? WLR_SERVER_DECORATION_MANAGER_MODE_SERVER :
			WLR_SERVER_DECORATION_MANAGER_MODE_CLIENT);
	}
	struct wz_view *v;
	wl_list_for_each(v, &s->views, link) {
		decoration_view_initialized(v);
	}
	server_damage(s);
}

/* The title bar's texture leaves with the window's ghost (close and
 * minimize animations). */
struct wlr_texture *deco_take_texture(struct wz_view *v) {
	struct wlr_texture *t = v->deco_tex;
	v->deco_tex = NULL;
	free(v->deco_title);
	v->deco_title = NULL;
	return t;
}

void deco_view_destroy(struct wz_view *v) {
	struct wz_server *s = v->server;
	if (s->deco_hover == v) {
		s->deco_hover = NULL;
	}
	if (s->deco_pressed == v) {
		s->deco_pressed = NULL;
	}
	if (s->last_title_view == v) {
		s->last_title_view = NULL;
	}
	drop_texture(v);
}

void deco_finish(struct wz_server *s) {
	for (int i = 0; i < 2; i++) {
		if (s->deco_px[i]) {
			wlr_texture_destroy(s->deco_px[i]);
			s->deco_px[i] = NULL;
		}
	}
}
