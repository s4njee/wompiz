/*
 * Magic lamp: minimized windows pour into their taskbar button (or the
 * bottom of the screen) like a genie into its lamp, and pour back out when
 * restored.
 *
 * Each row of the window slides towards the target, the rows nearest to
 * it first, and narrows to the target's width as it gets close: a funnel.
 */
#include <math.h>
#include <stdlib.h>
#include <string.h>
#include "../wompiz.h"

enum { OPT_TIME, OPT_RESTORE };
static const struct wz_option options[] = {
	[OPT_TIME] = { "time", "Duration", "Seconds the animation takes", WZ_OPT_FLOAT,
		"0.45", 0.05, 3 },
	[OPT_RESTORE] = { "restore", "Animate restoring",
		"Windows also pour back out of the lamp when restored", WZ_OPT_BOOL, "yes" },
	{ 0 },
};

static struct wz_effect fx;

/* Where the window goes: its frame, its surface and the target. */
struct lamp {
	double fx, fy, fw, fh; /* frame, layout coordinates */
	double sx, sy, sw, sh; /* surface */
	double tx, ty, tw; /* target: centre x, the edge facing the window, width */
	bool down; /* target below the window */
	double p; /* 0 window .. 1 in the lamp */
};

static double smooth(double t) {
	t = clampd(t, 0, 1);
	return t * t * (3 - 2 * t);
}

static void lamp_eval(const void *data, double u, double v, float out[2]) {
	const struct lamp *L = data;
	double x = L->sx + u * L->sw, y = L->sy + v * L->sh;
	double a = (x - L->fx) / L->fw, b = (y - L->fy) / L->fh;
	double d = L->down ? b : 1 - b; /* 1 at the edge nearest the target */
	double far = L->down ? L->fy : L->fy + L->fh;
	double k = clampd(L->p * 1.7 - (1 - d) * 0.7, 0, 1);
	double ny = lerp(y, L->ty, k * k);
	double q = L->ty != far ? clampd((ny - far) / (L->ty - far), 0, 1) : 1;
	double f = smooth(q) * fmin(1, L->p * 3); /* the funnel forms first */
	double cx = lerp(L->fx + L->fw / 2, L->tx, f);
	out[0] = cx + (a - 0.5) * lerp(L->fw, L->tw, f);
	out[1] = ny;
}

/* The lamp for v: its taskbar button if a taskbar said where that is,
 * else the middle of the bottom of its output. */
static void lamp_setup(struct wz_server *s, struct lamp *L, double x, double y,
		int w, int h, struct wlr_box frame, struct wz_view *v) {
	L->sx = x;
	L->sy = y;
	L->sw = w;
	L->sh = h;
	L->fx = x + frame.x;
	L->fy = y + frame.y;
	L->fw = fmax(frame.width, 1);
	L->fh = fmax(frame.height, 1);
	struct wlr_box t = v->icon_box;
	if (wlr_box_empty(&t)) {
		struct wz_output *o = output_at(s, L->fx + L->fw / 2, L->fy + L->fh / 2);
		struct wlr_box ob = o ? o->box : (struct wlr_box){ 0, 0, 1920, 1080 };
		t = (struct wlr_box){ ob.x + ob.width / 2 - 32, ob.y + ob.height, 64, 0 };
	}
	L->tx = t.x + t.width / 2.0;
	L->tw = fmax(t.width, 8);
	L->down = t.y + t.height / 2.0 > L->fy + L->fh / 2;
	L->ty = L->down ? t.y : t.y + t.height;
}

/* a minimized window pouring in: drawn from its snapshot */
struct ghost {
	struct wl_list link;
	struct wz_snapshot *snap;
	struct lamp lamp;
	double t;
};
static struct wl_list ghosts = { &ghosts, &ghosts };

/* a restored window pouring out: drawn live */
struct window {
	bool in_lamp; /* minimized by us */
	struct lamp lamp;
	double t; /* 1 in the lamp .. 0 out; < 0: not animating */
};

static struct window *get(struct wz_view *v, bool create) {
	void **slot = fx_window_data(v, &fx);
	if (!*slot && create) {
		struct window *w = calloc(1, sizeof(struct window));
		w->t = -1;
		*slot = w;
	}
	return *slot;
}

static void ghost_free(struct ghost *g) {
	wl_list_remove(&g->link);
	snapshot_free(g->snap);
	free(g);
}

static void paint_window(const struct wz_paint_ctx *pc, struct wz_view *v,
		struct wz_window_paint *wp) {
	struct window *w = get(v, false);
	if (!w || w->t < 0 || !wp->visible) {
		return;
	}
	w->lamp.p = ease(w->t) * 0.999; /* hit testing calls this: keep it pure */
	wp->deform = (struct wz_deform){ .eval = lamp_eval, .data = &w->lamp,
		.x = v->x, .y = v->y, .w = wp->deform.w, .h = wp->deform.h };
	wp->alpha *= 1 - smooth((w->t - 0.85) / 0.15);
}

static void paint_workspace(const struct wz_paint_ctx *pc, const mat4 proj,
		enum wz_paint_stage stage) {
	struct ghost *g;
	wl_list_for_each_reverse(g, &ghosts, link) {
		if (g->snap->ws != pc->ws) {
			continue;
		}
		/* ease in: slow to leave, fast into the lamp */
		g->lamp.p = g->t * g->t * (3 - 2 * g->t);
		struct wz_deform d = { .eval = lamp_eval, .data = &g->lamp, .x = g->snap->x,
			.y = g->snap->y, .w = g->snap->w, .h = g->snap->h };
		float alpha = g->snap->opacity * (1 - smooth((g->t - 0.85) / 0.15));
		snapshot_draw(g->snap, proj, &d, alpha, 1);
	}
}

static void window_event(struct wz_server *s, struct wz_view *v,
		struct wz_window_event *e) {
	switch (e->type) {
	case WZ_WIN_MINIMIZE: {
		struct wz_snapshot *sn = snapshot_take(s, v);
		if (!sn) {
			break;
		}
		struct ghost *g = calloc(1, sizeof(*g));
		g->snap = sn;
		lamp_setup(s, &g->lamp, sn->x, sn->y, sn->w, sn->h, sn->frame, v);
		wl_list_insert(&ghosts, &g->link);
		get(v, true)->in_lamp = true;
		e->claimed = true;
		break;
	}
	case WZ_WIN_MAP: {
		struct window *w = get(v, false);
		if (!w || !w->in_lamp) {
			break; /* newly opened: not ours */
		}
		w->in_lamp = false;
		if (!fx_bool(s, &fx, OPT_RESTORE)) {
			break;
		}
		struct wlr_surface *surf = view_surface(v);
		if (!surf) {
			break;
		}
		lamp_setup(s, &w->lamp, v->x, v->y, surf->current.width, surf->current.height,
			view_frame_box(v), v);
		w->t = 1;
		e->claimed = true;
		break;
	}
	case WZ_WIN_UNMAP:
	case WZ_WIN_GEOMETRY: {
		struct window *w = get(v, false);
		if (w) {
			w->t = -1;
		}
		break;
	}
	case WZ_WIN_DESTROY:
		free(get(v, false));
		*fx_window_data(v, &fx) = NULL;
		break;
	default:
		break;
	}
}

static bool tick(struct wz_server *s, double dt) {
	double step = dt * s->cfg.anim_speed / fx_num(s, &fx, OPT_TIME);
	bool busy = false;
	struct ghost *g, *tmp;
	wl_list_for_each_safe(g, tmp, &ghosts, link) {
		g->t += step;
		if (g->t >= 1) {
			ghost_free(g);
		} else {
			busy = true;
		}
	}
	struct wz_view *v;
	wl_list_for_each(v, &s->views, link) {
		struct window *w = get(v, false);
		if (w && w->t >= 0) {
			w->t -= step;
			if (w->t <= 0) {
				w->t = -1;
			}
			busy = true;
		}
	}
	return busy;
}

static bool active(struct wz_server *s) {
	if (!wl_list_empty(&ghosts)) {
		return true;
	}
	struct wz_view *v;
	wl_list_for_each(v, &s->views, link) {
		struct window *w = get(v, false);
		if (w && w->t >= 0) {
			return true;
		}
	}
	return false;
}

static void stop_all(struct wz_server *s) {
	struct ghost *g, *tmp;
	wl_list_for_each_safe(g, tmp, &ghosts, link) {
		ghost_free(g);
	}
	struct wz_view *v;
	wl_list_for_each(v, &s->views, link) {
		struct window *w = get(v, false);
		if (w) {
			w->t = -1;
			w->in_lamp = false;
		}
	}
}

static void configure(struct wz_server *s) {
	if (!fx_on(s, &fx)) {
		stop_all(s);
	}
}

static struct wz_effect fx = {
	.name = "magic_lamp",
	.label = "Magic lamp",
	.description = "Minimized windows pour into their taskbar button like a genie "
		"into its lamp",
	.category = "Animation",
	.default_on = false,
	.order = 18,
	.options = options,
	.configure = configure,
	.finish = stop_all,
	.tick = tick,
	.active = active,
	.paint_window = paint_window,
	.paint_workspace = paint_workspace,
	.window_event = window_event,
};
WZ_EFFECT(fx)
