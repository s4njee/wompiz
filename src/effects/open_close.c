/*
 * Open and close animations: new windows grow and fade in; closed and
 * minimized windows leave a "ghost" of their last frame that shrinks,
 * sinks and fades out.
 */
#include <math.h>
#include <stdlib.h>
#include <string.h>
#include <wlr/types/wlr_buffer.h>
#include "../wompiz.h"

enum { OPT_OPEN_TIME, OPT_CLOSE_TIME };
static const struct wz_option options[] = {
	[OPT_OPEN_TIME] = { "open_time", "Open time", "Seconds a window takes to appear",
		WZ_OPT_FLOAT, "0.22", 0.01, 3 },
	[OPT_CLOSE_TIME] = { "close_time", "Close time",
		"Seconds a closed window takes to fade out", WZ_OPT_FLOAT, "0.25", 0.01, 3 },
	{ 0 },
};

static struct wz_effect fx;

/* A window's shape frozen when it left: sampled on a grid over a margin
 * around the window, so title bars (outside 0..1) are covered too. */
#define GRID 13
#define G0 (-0.25)
#define G1 1.25
struct shape {
	float p[GRID][GRID][2];
};

struct ghost {
	struct wl_list link;
	struct wlr_buffer *buffer;
	int ws;
	double x, y;
	int w, h;
	float opacity, t; /* t: 0 -> 1 */
	struct shape *shape; /* NULL: rigid */
	struct wlr_texture *deco_tex; /* the title bar, if it had one */
	struct wlr_box deco_box; /* where, relative to x, y */
};

static struct wl_list ghosts = { &ghosts, &ghosts };

struct window {
	float t; /* 0 -> 1 open animation */
};

static struct window *get(struct wz_view *v, bool create) {
	void **slot = fx_window_data(v, &fx);
	if (!*slot && create) {
		*slot = calloc(1, sizeof(struct window));
	}
	return *slot;
}

static void shape_eval(const void *data, double u, double v, float out[2]) {
	const struct shape *sh = data;
	double gu = (u - G0) / (G1 - G0) * (GRID - 1);
	double gv = (v - G0) / (G1 - G0) * (GRID - 1);
	int i = (int)clampd(floor(gu), 0, GRID - 2), j = (int)clampd(floor(gv), 0, GRID - 2);
	double fu = gu - i, fv = gv - j; /* may leave 0..1: extrapolates */
	for (int k = 0; k < 2; k++) {
		double a = sh->p[j][i][k] + (sh->p[j][i + 1][k] - sh->p[j][i][k]) * fu;
		double b = sh->p[j + 1][i][k] + (sh->p[j + 1][i + 1][k] - sh->p[j + 1][i][k]) * fu;
		out[k] = a + (b - a) * fv;
	}
}

static void ghost_free(struct ghost *g) {
	wl_list_remove(&g->link);
	wlr_buffer_unlock(g->buffer);
	if (g->deco_tex) {
		wlr_texture_destroy(g->deco_tex);
	}
	free(g->shape);
	free(g);
}

/* Hands the window's last frame to a ghost that fades out. */
static void make_ghost(struct wz_server *s, struct wz_view *v) {
	if (!v->snapshot) {
		return;
	}
	struct ghost *g = calloc(1, sizeof(*g));
	g->buffer = wlr_buffer_lock(v->snapshot);
	g->ws = v->ws;
	g->x = v->x;
	g->y = v->y;
	g->w = v->snap_w;
	g->h = v->snap_h;
	g->opacity = v->opacity;
	/* keep its shape if an effect bends it (wobbly) */
	struct wz_paint_ctx pc = { .server = s, .ws = v->ws, .live = true };
	struct wz_window_paint wp;
	view_paint_state(&pc, v, &wp);
	if (wp.deform.eval) {
		g->shape = malloc(sizeof(*g->shape));
		for (int j = 0; j < GRID; j++) {
			for (int i = 0; i < GRID; i++) {
				double u = G0 + (G1 - G0) * i / (GRID - 1);
				double t = G0 + (G1 - G0) * j / (GRID - 1);
				deform_point(&wp.deform, u * wp.deform.w, t * wp.deform.h,
					g->shape->p[j][i]);
			}
		}
	}
	struct wz_deco_ext e = view_deco_ext(v);
	if (e.top && v->deco_tex) {
		struct wlr_box geo = view_local_geo(v);
		g->deco_box = (struct wlr_box){ geo.x - e.left, geo.y - e.top,
			geo.width + e.left + e.right, e.top };
		g->deco_tex = deco_take_texture(v);
	}
	wl_list_insert(&ghosts, &g->link);
}

static void paint_window(const struct wz_paint_ctx *pc, struct wz_view *v,
		struct wz_window_paint *wp) {
	struct window *w = get(v, false);
	if (!w || w->t >= 1) {
		return;
	}
	double e = ease(w->t);
	double cx = v->x + wp->deform.w / 2, cy = v->y + wp->deform.h / 2;
	wz_paint_scale_about(wp, 0.85 + 0.15 * e, cx, cy, cx, cy);
	wp->alpha *= e;
}

static void paint_ghost(struct ghost *g, const mat4 proj) {
	struct wlr_client_buffer *cb = wlr_client_buffer_get(g->buffer);
	if (!cb || !cb->texture) {
		return;
	}
	double e = ease(g->t);
	double cx = g->x + g->w / 2.0, cy = g->y + g->h / 2.0, sc = 1 - 0.2 * e;
	mat4 mvp;
	memcpy(mvp, proj, sizeof(mat4));
	m_translate(mvp, cx, cy + 30 * e, 0);
	m_scale(mvp, sc, sc, 1);
	m_translate(mvp, -cx, -cy, 0);
	struct wz_deform d = { .x = g->x, .y = g->y, .w = g->w, .h = g->h };
	if (g->shape) {
		d.eval = shape_eval;
		d.data = g->shape;
	}
	float alpha = g->opacity * (1 - e), dim = 1 - 0.3 * e;
	if (g->deco_tex) {
		gl_draw_texture(g->deco_tex, mvp, &d, g->deco_box.x, g->deco_box.y,
			g->deco_box.width, g->deco_box.height, NULL, alpha, dim);
	}
	gl_draw_texture(cb->texture, mvp, &d, 0, 0, g->w, g->h, NULL, alpha, dim);
}

static void paint_workspace(const struct wz_paint_ctx *pc, const mat4 proj,
		enum wz_paint_stage stage) {
	struct ghost *g;
	wl_list_for_each(g, &ghosts, link) {
		if (g->ws == pc->ws) {
			paint_ghost(g, proj);
		}
	}
}

static void window_event(struct wz_server *s, struct wz_view *v,
		const struct wz_window_event *e) {
	switch (e->type) {
	case WZ_WIN_MAP:
		get(v, true)->t = 0;
		break;
	case WZ_WIN_UNMAP:
		if (!v->minimized) {
			make_ghost(s, v);
		}
		break;
	case WZ_WIN_MINIMIZE:
		make_ghost(s, v);
		break;
	case WZ_WIN_DESTROY:
		free(get(v, false));
		*fx_window_data(v, &fx) = NULL;
		break;
	default:
		break;
	}
}

static bool tick(struct wz_server *s, double dt) {
	double sp = s->cfg.anim_speed;
	bool busy = false;
	struct wz_view *v;
	wl_list_for_each(v, &s->views, link) {
		struct window *w = get(v, false);
		if (w && v->mapped && w->t < 1) {
			w->t = fmin(1, w->t + dt * sp / fx_num(s, &fx, OPT_OPEN_TIME));
			busy = true;
		}
	}
	struct ghost *g, *tmp;
	wl_list_for_each_safe(g, tmp, &ghosts, link) {
		g->t += dt * sp / fx_num(s, &fx, OPT_CLOSE_TIME);
		if (g->t >= 1) {
			ghost_free(g);
		} else {
			busy = true;
		}
	}
	return busy;
}

static bool active(struct wz_server *s) {
	return !wl_list_empty(&ghosts);
}

static void configure(struct wz_server *s) {
	if (fx_on(s, &fx)) {
		return;
	}
	struct ghost *g, *tmp;
	wl_list_for_each_safe(g, tmp, &ghosts, link) {
		ghost_free(g);
	}
	struct wz_view *v;
	wl_list_for_each(v, &s->views, link) {
		struct window *w = get(v, false);
		if (w) {
			w->t = 1;
		}
	}
}

static void finish(struct wz_server *s) {
	struct ghost *g, *tmp;
	wl_list_for_each_safe(g, tmp, &ghosts, link) {
		ghost_free(g);
	}
}

static struct wz_effect fx = {
	.name = "open_close",
	.label = "Open and close animations",
	.description = "Windows grow in when they open and fade away when closed "
		"or minimized",
	.category = "Animation",
	.default_on = true,
	.order = 20,
	.options = options,
	.configure = configure,
	.finish = finish,
	.tick = tick,
	.active = active,
	.paint_window = paint_window,
	.paint_workspace = paint_workspace,
	.window_event = window_event,
};
WZ_EFFECT(fx)
