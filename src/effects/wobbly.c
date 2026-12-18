/*
 * Wobbly windows: windows bend like jelly while dragged, and spring back
 * when let go or maximized. The physics is in wobbly.c; this effect
 * drives it from window events and bends the drawn window along it.
 */
#include <stdlib.h>
#include "../wompiz.h"
#include "../wobbly.h"

_Static_assert(WOB_G == 4, "bezier evaluation assumes a 4x4 grid");

enum { OPT_SPRING, OPT_ANCHOR, OPT_FRICTION, OPT_MAXIMIZE };
static const struct wz_option options[] = {
	[OPT_SPRING] = { "spring", "Spring stiffness",
		"How hard the window pulls itself together", WZ_OPT_FLOAT, "380", 10, 5000 },
	[OPT_ANCHOR] = { "anchor", "Shape memory",
		"How hard each part pulls back to the window's real shape", WZ_OPT_FLOAT,
		"30", 0, 1000 },
	[OPT_FRICTION] = { "friction", "Friction", "Higher settles faster", WZ_OPT_FLOAT,
		"7", 0.1, 100 },
	[OPT_MAXIMIZE] = { "maximize", "Wobble on maximize", NULL, WZ_OPT_BOOL, "yes" },
	{ 0 },
};

static struct wz_effect fx;

struct window {
	struct wz_wobbly wob;
	double off_x, off_y; /* pinned point - pointer, while dragged */
};

static struct window *get(struct wz_view *v, bool create) {
	void **slot = fx_window_data(v, &fx);
	if (!*slot && create) {
		*slot = calloc(1, sizeof(struct window));
	}
	return *slot;
}

static void eval(const void *data, double u, double v, float out[2]) {
	wobbly_eval(data, u, v, out);
}

static bool invert(const void *data, double x, double y, double *u, double *v) {
	return wobbly_invert(data, x, y, u, v);
}

static void paint_window(const struct wz_paint_ctx *pc, struct wz_view *v,
		struct wz_window_paint *wp) {
	struct window *w = get(v, false);
	if (w && w->wob.active && wp->deform.w > 0 && wp->deform.h > 0) {
		wp->deform.eval = eval;
		wp->deform.invert = invert;
		wp->deform.data = &w->wob;
	}
}

static void window_event(struct wz_server *s, struct wz_view *v,
		const struct wz_window_event *e) {
	struct window *w;
	switch (e->type) {
	case WZ_WIN_GRAB:
		w = get(v, true);
		wobbly_grab(&w->wob, v->x, v->y, view_width(v), view_height(v), e->x, e->y);
		w->off_x = w->wob.pin_x - e->x;
		w->off_y = w->wob.pin_y - e->y;
		break;
	case WZ_WIN_DRAG:
		if ((w = get(v, false)) && w->wob.grabbed >= 0) {
			wobbly_set_pin(&w->wob, e->x + w->off_x, e->y + w->off_y);
		}
		break;
	case WZ_WIN_RELEASE:
		if ((w = get(v, false))) {
			wobbly_release(&w->wob);
		}
		break;
	case WZ_WIN_GEOMETRY:
		if (fx_bool(s, &fx, OPT_MAXIMIZE)) {
			w = get(v, true);
			wobbly_start(&w->wob, v->x, v->y, view_width(v), view_height(v));
		}
		break;
	case WZ_WIN_MAP: /* (not at unmap: the close animation keeps the shape) */
		if ((w = get(v, false))) {
			w->wob.active = false;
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
	struct wz_wobbly_params p = {
		.spring = fx_num(s, &fx, OPT_SPRING),
		.anchor = fx_num(s, &fx, OPT_ANCHOR),
		.friction = fx_num(s, &fx, OPT_FRICTION),
	};
	bool busy = false;
	struct wz_view *v;
	wl_list_for_each(v, &s->views, link) {
		struct window *w = get(v, false);
		if (w && v->mapped) {
			busy |= wobbly_step(&w->wob, &p, dt, v->x, v->y, view_width(v),
				view_height(v));
		}
	}
	return busy;
}

static void configure(struct wz_server *s) {
	if (fx_on(s, &fx)) {
		return;
	}
	struct wz_view *v;
	wl_list_for_each(v, &s->views, link) {
		struct window *w = get(v, false);
		if (w) {
			w->wob.active = false;
		}
	}
}

static struct wz_effect fx = {
	.name = "wobbly",
	.label = "Wobbly windows",
	.description = "Windows bend like jelly while you drag them",
	.category = "Animation",
	.default_on = true,
	.order = 10,
	.options = options,
	.configure = configure,
	.tick = tick,
	.paint_window = paint_window,
	.window_event = window_event,
};
WZ_EFFECT(fx)
