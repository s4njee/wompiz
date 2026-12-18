/*
 * Scale: the window picker. Every window of the workspace, minimized ones
 * too, is laid out side by side with its title under it; click one to
 * bring it to the front. Typing filters the windows by title (or app id):
 * Enter picks the first match, Backspace and Escape edit the filter.
 */
#define _GNU_SOURCE /* strcasestr */
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <linux/input-event-codes.h>
#include <wlr/types/wlr_keyboard.h>
#include <wlr/types/wlr_pointer.h>
#include <xkbcommon/xkbcommon.h>
#include "../wompiz.h"

enum { OPT_SPACING, OPT_DIM, OPT_TITLES, OPT_FILTER };
static const struct wz_option options[] = {
	[OPT_SPACING] = { "spacing", "Spacing", "Pixels between the windows",
		WZ_OPT_INT, "60", 0, 400 },
	[OPT_DIM] = { "dim", "Others' brightness",
		"How bright the windows not under the pointer are", WZ_OPT_FLOAT, "0.7", 0, 1 },
	[OPT_TITLES] = { "titles", "Titles", "Show each window's title under it",
		WZ_OPT_BOOL, "yes" },
	[OPT_FILTER] = { "filter", "Type to filter",
		"Typing shows only the windows whose title has the text", WZ_OPT_BOOL, "yes" },
	{ 0 },
};

static struct wz_effect fx;

static struct {
	double t, target;
	struct wz_view *hover;
	char filter[128];
	struct wlr_texture *filter_tex; /* the filter text, drawn at the top */
	int filter_w, filter_h;
	bool filter_dirty;
	struct wz_output *out; /* where the windows are laid out */
} sc;

struct slot {
	double x, y, s; /* centre and scale */
	bool match; /* passes the filter */
	struct wlr_texture *label; /* its title */
	int label_w, label_h;
	char *label_text;
	float label_scale;
};

static bool matches(struct wz_view *v) {
	if (!sc.filter[0]) {
		return true;
	}
	return strcasestr(view_title(v), sc.filter) || strcasestr(view_app_id(v), sc.filter);
}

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
	sc.out = o;
	int n = 0;
	struct wz_view *v;
	wl_list_for_each(v, &s->views, link) {
		if (v->mapped && v->ws == s->ws) {
			get(v)->match = matches(v);
			n += get(v)->match;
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
		if (!v->mapped || v->ws != s->ws || !get(v)->match) {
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
		sc.filter[0] = '\0';
		sc.filter_dirty = true;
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
	if (!sl->match && sc.target > 0) {
		wp->visible = false; /* filtered out */
		return;
	}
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

/* Labels are made before the frame (not possible while drawing). */
static bool prepare_output(struct wz_output *o) {
	struct wz_server *s = o->server;
	if (sc.t <= 0.001 || o != sc.out) {
		return false;
	}
	float scale = o->wlr_output->scale;
	if (fx_bool(s, &fx, OPT_TITLES)) {
		const float fg[4] = { 1, 1, 1, 1 }, bg[4] = { 0, 0, 0, 0.6f };
		struct wz_view *v;
		wl_list_for_each(v, &s->views, link) {
			struct slot *sl = *fx_window_data(v, &fx);
			if (!sl || !v->mapped || v->ws != s->ws) {
				continue;
			}
			const char *title = view_title(v);
			if (sl->label && sl->label_scale == scale && sl->label_text &&
					!strcmp(sl->label_text, title)) {
				continue;
			}
			if (sl->label) {
				wlr_texture_destroy(sl->label);
			}
			free(sl->label_text);
			sl->label_text = strdup(title);
			sl->label_scale = scale;
			double width = view_width(v) * sl->s;
			sl->label = *title ? text_texture(s, title, "Sans 10", scale, fg, bg, 6,
				fmax(80, width), &sl->label_w, &sl->label_h) : NULL;
		}
	}
	if (sc.filter_dirty) {
		sc.filter_dirty = false;
		if (sc.filter_tex) {
			wlr_texture_destroy(sc.filter_tex);
			sc.filter_tex = NULL;
		}
		if (sc.filter[0]) {
			const float fg[4] = { 1, 1, 1, 1 }, bg[4] = { 0.1f, 0.3f, 0.6f, 0.85f };
			sc.filter_tex = text_texture(s, sc.filter, "Sans Bold 16", scale, fg, bg, 14,
				o->box.width * 0.6, &sc.filter_w, &sc.filter_h);
		}
	}
	return true;
}

static void paint_workspace(const struct wz_paint_ctx *pc, const mat4 proj,
		enum wz_paint_stage stage) {
	struct wz_server *s = pc->server;
	if (!shown(pc) || pc->output != sc.out) {
		return;
	}
	double se = ease(sc.t);
	float a = clampd((se - 0.6) / 0.4, 0, 1);
	if (fx_bool(s, &fx, OPT_TITLES) && a > 0) {
		struct wz_view *v;
		wl_list_for_each(v, &s->views, link) {
			struct slot *sl = *fx_window_data(v, &fx);
			if (!sl || !sl->label || !v->mapped || v->ws != s->ws || !sl->match) {
				continue;
			}
			struct wlr_box f = view_frame_box(v);
			double bottom = sl->y + (f.y + f.height - view_height(v) / 2.0) * sl->s;
			struct wz_deform d = { .x = sl->x - sl->label_w / 2.0, .y = bottom + 8 };
			gl_draw_texture(sl->label, proj, &d, 0, 0, sl->label_w, sl->label_h, NULL, a, 1);
		}
	}
	if (sc.filter_tex) {
		struct wlr_box b = sc.out->usable;
		struct wz_deform d = { .x = b.x + (b.width - sc.filter_w) / 2.0, .y = b.y + 16 };
		gl_draw_texture(sc.filter_tex, proj, &d, 0, 0, sc.filter_w, sc.filter_h, NULL,
			se, 1);
	}
}

static void slot_free(struct slot *sl) {
	if (!sl) {
		return;
	}
	if (sl->label) {
		wlr_texture_destroy(sl->label);
	}
	free(sl->label_text);
	free(sl);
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

static void filter_changed(struct wz_server *s) {
	sc.filter_dirty = true;
	if (sc.hover && !matches(sc.hover)) {
		sc.hover = NULL;
	}
	layout(s);
	server_damage(s);
}

/* the first window that passes the filter, in layout order */
static struct wz_view *first_match(struct wz_server *s) {
	struct wz_view *v, *found = NULL;
	wl_list_for_each_reverse(v, &s->views, link) {
		if (v->mapped && v->ws == s->ws && matches(v)) {
			found = v;
			break;
		}
	}
	return found;
}

static bool key(struct wz_server *s, uint32_t sym, uint32_t mods) {
	if (sc.target <= 0) {
		return false;
	}
	size_t len = strlen(sc.filter);
	if (sym == XKB_KEY_Escape) {
		if (len) {
			sc.filter[0] = '\0'; /* first Escape clears the filter */
			filter_changed(s);
		} else {
			set_open(s, false);
		}
		return true;
	}
	if (sym == XKB_KEY_Return || sym == XKB_KEY_KP_Enter) {
		struct wz_view *v = sc.hover ? sc.hover : first_match(s);
		set_open(s, false);
		if (v) {
			view_activate(v);
		}
		return true;
	}
	if (!fx_bool(s, &fx, OPT_FILTER) ||
			(mods & (WLR_MODIFIER_CTRL | WLR_MODIFIER_ALT | WLR_MODIFIER_LOGO))) {
		return false;
	}
	if (sym == XKB_KEY_BackSpace) {
		while (len > 0 && (sc.filter[len - 1] & 0xc0) == 0x80) {
			len--; /* back over a whole UTF-8 character */
		}
		if (len > 0) {
			sc.filter[len - 1] = '\0';
			filter_changed(s);
		}
		return true;
	}
	char buf[8];
	int n = xkb_keysym_to_utf8(sym, buf, sizeof(buf));
	if (n <= 1 || (unsigned char)buf[0] < 0x20 || buf[0] == 0x7f) {
		return false; /* not a printable character (n counts the NUL) */
	}
	if (len + n < sizeof(sc.filter)) {
		memcpy(sc.filter + len, buf, n);
		filter_changed(s);
	}
	return true;
}

static void cancel(struct wz_server *s) {
	set_open(s, false);
}

static void window_event(struct wz_server *s, struct wz_view *v,
		struct wz_window_event *e) {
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
		slot_free(*fx_window_data(v, &fx));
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

static void finish(struct wz_server *s) {
	if (sc.filter_tex) {
		wlr_texture_destroy(sc.filter_tex);
		sc.filter_tex = NULL;
	}
}

static void output_destroy(struct wz_output *o) {
	if (sc.out == o) {
		sc.out = NULL;
	}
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
	.finish = finish,
	.tick = tick,
	.active = active,
	.paint_window = paint_window,
	.paint_window_over = paint_over,
	.paint_workspace = paint_workspace,
	.prepare_output = prepare_output,
	.output_destroy = output_destroy,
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
