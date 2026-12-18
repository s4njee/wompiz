/*
 * Scale: the window picker. Every window of the workspace, minimized ones
 * too, is laid out side by side; click one to bring it to the front.
 */
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <linux/input-event-codes.h>
#include <wlr/types/wlr_keyboard.h>
#include <wlr/types/wlr_pointer.h>
#include <xkbcommon/xkbcommon.h>
#include "../wompiz.h"

enum { OPT_SPACING, OPT_DIM };
static const struct wz_option options[] = {
	[OPT_SPACING] = { "spacing", "Spacing", "Pixels between the windows",
		WZ_OPT_INT, "60", 0, 400 },
	[OPT_DIM] = { "dim", "Others' brightness",
		"How bright the windows not under the pointer are", WZ_OPT_FLOAT, "0.7", 0, 1 },
	{ 0 },
};

static struct wz_effect fx;

static struct {
	double t, target;
	struct wz_view *hover;
} sc;

struct slot {
	double x, y, s; /* centre and scale */
};

static struct slot *get(struct wz_view *v) {
	void **p = fx_window_data(v, &fx);
	if (!*p) {
		*p = calloc(1, sizeof(struct slot));
	}
	return *p;
}

static void layout(struct wz_server *s) {
	struct wz_output *o = output_at(s, s->cursor->x, s->cursor->y);
	if (!o) {
		return;
	}
	int n = 0;
	struct wz_view *v;
	wl_list_for_each(v, &s->views, link) {
		if (v->mapped && v->ws == s->ws) {
			n++;
		}
	}
	if (n == 0) {
		return;
	}
	int cols = ceil(sqrt(n)), rows = (n + cols - 1) / cols;
	struct wlr_box a = o->usable;
	double pad = fx_num(s, &fx, OPT_SPACING), cw = (a.width - pad) / (double)cols,
		ch = (a.height - pad) / (double)rows;
	/* stable order: oldest first, i.e. walk the list back to front */
	int i = 0;
	wl_list_for_each_reverse(v, &s->views, link) {
		if (!v->mapped || v->ws != s->ws) {
			continue;
		}
		int col = i % cols, row = i / cols;
		int in_row = (row == rows - 1) ? n - row * cols : cols;
		double off = (cols - in_row) * cw / 2;
		double w = view_width(v), h = view_height(v);
		struct slot *sl = get(v);
		sl->s = fmax(0.02, fmin(1, fmin((cw - pad) / w, (ch - pad) / h)));
		sl->x = a.x + pad / 2 + off + cw * (col + 0.5);
		sl->y = a.y + pad / 2 + ch * (row + 0.5);
		i++;
	}
}

static void set_open(struct wz_server *s, bool open) {
	if (open == (sc.target > 0)) {
		return;
	}
	if (open) {
		if (s->overview || !top_view(s)) {
			return; /* another overview (expo) is up, or nothing to pick */
		}
		layout(s);
		sc.target = 1;
		sc.hover = NULL;
		s->overview = &fx;
		wlr_seat_pointer_clear_focus(s->seat);
	} else {
		sc.target = 0;
		if (s->overview == &fx) {
			s->overview = NULL;
		}
	}
	ipc_event_effect(s, &fx);
	server_damage(s);
}

static bool shown(const struct wz_paint_ctx *pc) {
	return pc->live && sc.t > 0.001 && pc->ws == pc->server->ws;
}

static void paint_window(const struct wz_paint_ctx *pc, struct wz_view *v,
		struct wz_window_paint *wp) {
	if (!shown(pc) || !v->mapped) {
		return;
	}
	struct slot *sl = *fx_window_data(v, &fx);
	if (!sl) {
		return;
	}
	double se = ease(sc.t);
	if (v->minimized) {
		wp->visible = true;
		wp->alpha *= se; /* faded in */
	}
	double cx = v->x + wp->deform.w / 2, cy = v->y + wp->deform.h / 2;
	wz_paint_scale_about(wp, lerp(1, sl->s, se), cx, cy, lerp(cx, sl->x, se),
		lerp(cy, sl->y, se));
	if (sc.hover && sc.hover != v) {
		wp->dim *= lerp(1, fx_num(pc->server, &fx, OPT_DIM), se);
	}
}

static void paint_over(const struct wz_paint_ctx *pc, struct wz_view *v,
		const struct wz_window_paint *wp, const mat4 mvp, struct wlr_box frame) {
	if (!shown(pc) || sc.hover != v || sc.t <= 0.5) {
		return;
	}
	double scale = sqrt(fabs(wp->m[0] * wp->m[3] - wp->m[1] * wp->m[2]));
	gl_draw_frame_rect(mvp, frame.x + v->x, frame.y + v->y, frame.width, frame.height,
		4 / fmax(scale, 0.05), 0.35, 0.65, 1.0, ease(sc.t));
}

static bool motion(struct wz_server *s, uint32_t time) {
	if (sc.target <= 0) {
		return false;
	}
	struct wz_view *h = view_at_painted(s, s->cursor->x, s->cursor->y);
	if (h != sc.hover) {
		sc.hover = h;
		server_damage(s);
	}
	wlr_cursor_set_xcursor(s->cursor, s->cursor_mgr, "default");
	return true;
}

static bool button(struct wz_server *s, const struct wlr_pointer_button_event *e,
		uint32_t mods) {
	if (sc.target <= 0 || e->state != WL_POINTER_BUTTON_STATE_PRESSED) {
		return false;
	}
	struct wz_view *v = view_at_painted(s, s->cursor->x, s->cursor->y);
	set_open(s, false);
	if (v) {
		view_activate(v);
	}
	return true;
}

static bool axis(struct wz_server *s, const struct wlr_pointer_axis_event *e,
		uint32_t mods) {
	return sc.target > 0 && !(mods & WLR_MODIFIER_LOGO);
}

static bool key(struct wz_server *s, uint32_t sym, uint32_t mods) {
	if (sym == XKB_KEY_Escape && sc.target > 0) {
		set_open(s, false);
		return true;
	}
	return false;
}

static void cancel(struct wz_server *s) {
	set_open(s, false);
}

static void window_event(struct wz_server *s, struct wz_view *v,
		const struct wz_window_event *e) {
	switch (e->type) {
	case WZ_WIN_UNMAP:
	case WZ_WIN_MINIMIZE:
		if (sc.hover == v) {
			sc.hover = NULL;
		}
		if (e->type == WZ_WIN_UNMAP && sc.target > 0) {
			if (top_view(s)) {
				layout(s);
			} else {
				set_open(s, false);
			}
		}
		break;
	case WZ_WIN_DESTROY:
		if (sc.hover == v) {
			sc.hover = NULL;
		}
		free(*fx_window_data(v, &fx));
		*fx_window_data(v, &fx) = NULL;
		break;
	default:
		break;
	}
}

static bool tick(struct wz_server *s, double dt) {
	return approach(&sc.t, sc.target, 9 * s->cfg.anim_speed, dt, 0.002);
}

static bool active(struct wz_server *s) {
	return sc.t > 0.001;
}

static void configure(struct wz_server *s) {
	if (!fx_on(s, &fx)) {
		set_open(s, false);
		sc.t = 0;
	} else if (sc.target > 0) {
		layout(s);
	}
}

static const char *const actions[] = { "scale", NULL };

static bool action(struct wz_server *s, const char *name, const char *arg) {
	bool open = !arg || !strcmp(arg, "toggle") ? sc.target <= 0 : !strcmp(arg, "on");
	set_open(s, open);
	return true;
}

static void status(struct wz_server *s, char *buf, size_t len) {
	snprintf(buf, len, "scale=%d", sc.target > 0);
}

static struct wz_effect fx = {
	.name = "scale",
	.label = "Scale",
	.description = "Shows every window of the workspace side by side to pick one",
	.category = "Window management",
	.default_on = true,
	.order = 30,
	.options = options,
	.configure = configure,
	.tick = tick,
	.active = active,
	.paint_window = paint_window,
	.paint_window_over = paint_over,
	.button = button,
	.motion = motion,
	.axis = axis,
	.key = key,
	.cancel = cancel,
	.workspace_changed = cancel,
	.window_event = window_event,
	.actions = actions,
	.action = action,
	.status = status,
};
WZ_EFFECT(fx)
