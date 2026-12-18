/*
 * Open and close animations: new windows grow and fade in; closed and
 * minimized windows leave a "ghost" of their last frame that shrinks,
 * sinks and fades out.
 */
#include <math.h>
#include <stdlib.h>
#include <string.h>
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

struct ghost {
	struct wl_list link;
	struct wz_snapshot *snap;
	float t; /* 0 -> 1 */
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

static void ghost_free(struct ghost *g) {
	wl_list_remove(&g->link);
	snapshot_free(g->snap);
	free(g);
}

/* Hands the window's last frame to a ghost that fades out. */
static void make_ghost(struct wz_server *s, struct wz_view *v) {
	struct wz_snapshot *sn = snapshot_take(s, v);
	if (!sn) {
		return;
	}
	struct ghost *g = calloc(1, sizeof(*g));
	g->snap = sn;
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
	struct wz_snapshot *sn = g->snap;
	double e = ease(g->t);
	double cx = sn->x + sn->w / 2.0, cy = sn->y + sn->h / 2.0, sc = 1 - 0.2 * e;
	mat4 mvp;
	memcpy(mvp, proj, sizeof(mat4));
	m_translate(mvp, cx, cy + 30 * e, 0);
	m_scale(mvp, sc, sc, 1);
	m_translate(mvp, -cx, -cy, 0);
	snapshot_draw(sn, mvp, NULL, sn->opacity * (1 - e), 1 - 0.3 * e);
}

static void paint_workspace(const struct wz_paint_ctx *pc, const mat4 proj,
		enum wz_paint_stage stage) {
	struct ghost *g;
	wl_list_for_each(g, &ghosts, link) {
		if (g->snap->ws == pc->ws) {
			paint_ghost(g, proj);
		}
	}
}

static void window_event(struct wz_server *s, struct wz_view *v,
		struct wz_window_event *e) {
	switch (e->type) {
	case WZ_WIN_MAP:
		get(v, true)->t = e->claimed ? 1 : 0;
		break;
	case WZ_WIN_UNMAP:
		if (!v->minimized && !e->claimed) {
			make_ghost(s, v);
		}
		break;
	case WZ_WIN_MINIMIZE:
		if (!e->claimed) {
			make_ghost(s, v);
		}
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
