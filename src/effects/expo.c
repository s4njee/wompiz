/*
 * Expo: zooms out to show every workspace as a wall. Click one to go
 * there; drag a window to move it to another workspace.
 */
#include <math.h>
#include <stdio.h>
#include <string.h>
#include <linux/input-event-codes.h>
#include <wlr/types/wlr_keyboard.h>
#include <wlr/types/wlr_pointer.h>
#include <xkbcommon/xkbcommon.h>
#include "../wompiz.h"

enum { OPT_SPACING };
static const struct wz_option options[] = {
	[OPT_SPACING] = { "spacing", "Spacing",
		"Gap between workspaces, as a share of the screen width", WZ_OPT_FLOAT,
		"0.06", 0, 0.5 },
	{ 0 },
};

static struct wz_effect fx;

static struct {
	double t, target;
	int hover; /* workspace under the pointer, -1 none */
	/* a click: a drag once it moves */
	bool pressed, dragging;
	double press_x, press_y;
	struct wz_view *grabbed;
	double grab_x, grab_y;
} ex = { .hover = -1 };

static int cols_for(struct wz_server *s) {
	return s->num_ws <= 4 ? 2 : s->num_ws <= 6 ? 3 : 4;
}

static double gap(struct wz_server *s, struct wz_output *o) {
	return o->box.width * fx_num(s, &fx, OPT_SPACING);
}

/* The wall: workspace i's top-left at O + S * (col (W + G), row (H + G)). */
static void wall_transform(struct wz_server *s, struct wz_output *o, double *S,
		double *Ox, double *Oy) {
	double W = o->box.width, H = o->box.height;
	double G = gap(s, o), m = fmin(W, H) * 0.05;
	int cols = cols_for(s), rows = (s->num_ws + cols - 1) / cols;
	double ww = cols * W + (cols - 1) * G, wh = rows * H + (rows - 1) * G;
	double S1 = fmin((W - 2 * m) / ww, (H - 2 * m) / wh);
	double O1x = (W - S1 * ww) / 2, O1y = (H - S1 * wh) / 2;
	double O0x = -(s->ws % cols) * (W + G), O0y = -(s->ws / cols) * (H + G);
	double e = ease(ex.t);
	*S = lerp(1, S1, e);
	*Ox = lerp(O0x, O1x, e);
	*Oy = lerp(O0y, O1y, e);
}

/* The workspace at layout point (lx, ly), and where on it (wx, wy). */
static int ws_at(struct wz_server *s, double lx, double ly, double *wx, double *wy) {
	struct wz_output *o = output_at(s, lx, ly);
	if (!o) {
		return -1;
	}
	double S, Ox, Oy, W = o->box.width, H = o->box.height, G = gap(s, o);
	wall_transform(s, o, &S, &Ox, &Oy);
	double px = (lx - o->box.x - Ox) / S, py = (ly - o->box.y - Oy) / S;
	int cols = cols_for(s);
	int col = floor(px / (W + G)), row = floor(py / (H + G));
	if (col < 0 || row < 0 || col >= cols) {
		return -1;
	}
	double cx = px - col * (W + G), cy = py - row * (H + G);
	int ws = row * cols + col;
	if (ws >= s->num_ws || cx > W || cy > H) {
		return -1;
	}
	if (wx) {
		*wx = o->box.x + cx;
		*wy = o->box.y + cy;
	}
	return ws;
}

static void drop_grab(struct wz_server *s) {
	if (s->grab_effect == &fx) {
		s->grab_effect = NULL;
		s->cursor_mode = CUR_PASSTHROUGH;
	}
	ex.pressed = ex.dragging = false;
	ex.grabbed = NULL;
}

static void set_open(struct wz_server *s, bool open) {
	if (open == (ex.target > 0)) {
		return;
	}
	if (open) {
		if (s->overview && s->overview->cancel) {
			s->overview->cancel(s); /* expo replaces scale */
		}
		ex.target = 1;
		ex.hover = s->ws;
		s->overview = &fx;
		wlr_seat_pointer_clear_focus(s->seat);
	} else {
		ex.target = 0;
		drop_grab(s);
		if (s->overview == &fx) {
			s->overview = NULL;
		}
	}
	ipc_event_effect(s, &fx);
	server_damage(s);
}

static bool faces(struct wz_output *o, float key[4]) {
	key[0] = ex.t;
	return ex.t > 0;
}

static void paint_output(struct wz_output *o) {
	struct wz_server *s = o->server;
	double S, Ox, Oy, W = o->box.width, H = o->box.height, G = gap(s, o);
	wall_transform(s, o, &S, &Ox, &Oy);
	mat4 proj;
	gl_output_proj(proj, o);
	wallpaper_draw(s, proj, WALL_SPACE, o->box.x, o->box.y, W, H, 1);
	double e = ease(ex.t);
	int cols = cols_for(s);
	for (int i = 0; i < s->num_ws; i++) {
		double x = o->box.x + Ox + S * (i % cols) * (W + G);
		double y = o->box.y + Oy + S * (i / cols) * (H + G);
		if (i == ex.hover && e > 0.5) {
			gl_draw_frame_rect(proj, x, y, W * S, H * S, 4, 0.35, 0.65, 1.0, e);
		} else if (i == s->ws) {
			gl_draw_frame_rect(proj, x, y, W * S, H * S, 3, 1, 1, 1, 0.5 * e);
		}
		const float c[4][3] = { { x, y, 0 }, { x + W * S, y, 0 },
			{ x, y + H * S, 0 }, { x + W * S, y + H * S, 0 } };
		float dim = (i == ex.hover || e < 0.5) ? 1.0f : 0.8f;
		gl_draw_gl_texture(o->ws_tex[i], proj, c, o->face_res, o->face_res, 1, dim);
	}
}

static bool button(struct wz_server *s, const struct wlr_pointer_button_event *e,
		uint32_t mods) {
	double cx = s->cursor->x, cy = s->cursor->y;
	if (e->state != WL_POINTER_BUTTON_STATE_PRESSED) {
		if (!ex.pressed) {
			return false;
		}
		int ws = ws_at(s, cx, cy, NULL, NULL);
		bool dragged = ex.dragging;
		struct wz_view *v = ex.grabbed;
		drop_grab(s);
		if (!dragged && ws >= 0) {
			workspace_jump(s, ws);
			set_open(s, false);
		} else if (dragged && v) {
			view_focus(v);
		}
		server_damage(s);
		return true;
	}
	if (ex.target <= 0) {
		return false;
	}
	double wx, wy;
	int ws = ws_at(s, cx, cy, &wx, &wy);
	ex.pressed = true;
	ex.dragging = false;
	ex.press_x = cx;
	ex.press_y = cy;
	ex.grabbed = NULL;
	s->cursor_mode = CUR_EFFECT;
	s->grab_effect = &fx;
	if (ws >= 0) {
		struct wz_view *v;
		wl_list_for_each(v, &s->views, link) {
			if (view_visible(v, ws)) {
				struct wlr_box g = view_geo(v);
				if (wlr_box_contains_point(&g, wx, wy)) {
					ex.grabbed = v;
					ex.grab_x = wx - v->x;
					ex.grab_y = wy - v->y;
					break;
				}
			}
		}
	}
	return true;
}

static bool motion(struct wz_server *s, uint32_t time) {
	double cx = s->cursor->x, cy = s->cursor->y;
	if (ex.pressed) {
		if (!ex.dragging && ex.grabbed &&
				fabs(cx - ex.press_x) + fabs(cy - ex.press_y) > 6) {
			ex.dragging = true;
		}
		double wx, wy;
		int ws = ws_at(s, cx, cy, &wx, &wy);
		ex.hover = ws;
		if (ex.dragging && ws >= 0) {
			ex.grabbed->ws = ws;
			ex.grabbed->x = wx - ex.grab_x;
			ex.grabbed->y = wy - ex.grab_y;
			view_sync_position(ex.grabbed);
		}
		server_damage(s);
		return true;
	}
	if (ex.target <= 0) {
		return false;
	}
	int h = ws_at(s, cx, cy, NULL, NULL);
	if (h != ex.hover) {
		ex.hover = h;
		server_damage(s);
	}
	wlr_cursor_set_xcursor(s->cursor, s->cursor_mgr, "default");
	return true;
}

static bool axis(struct wz_server *s, const struct wlr_pointer_axis_event *e,
		uint32_t mods) {
	return ex.target > 0 && !(mods & WLR_MODIFIER_LOGO);
}

static bool key(struct wz_server *s, uint32_t sym, uint32_t mods) {
	if (sym == XKB_KEY_Escape && ex.target > 0) {
		set_open(s, false);
		return true;
	}
	return false;
}

static void cancel(struct wz_server *s) {
	set_open(s, false);
	drop_grab(s);
}

static void window_event(struct wz_server *s, struct wz_view *v,
		const struct wz_window_event *e) {
	if ((e->type == WZ_WIN_UNMAP || e->type == WZ_WIN_DESTROY ||
			e->type == WZ_WIN_MINIMIZE) && ex.grabbed == v) {
		ex.grabbed = NULL;
		ex.dragging = false;
	}
}

static bool tick(struct wz_server *s, double dt) {
	return approach(&ex.t, ex.target, 9 * s->cfg.anim_speed, dt, 0.002);
}

static bool active(struct wz_server *s) {
	return ex.t > 0;
}

static void configure(struct wz_server *s) {
	if (!fx_on(s, &fx)) {
		cancel(s);
		ex.t = 0;
	}
	if (ex.hover >= s->num_ws) {
		ex.hover = -1;
	}
}

static const char *const actions[] = { "expo", NULL };

static bool action(struct wz_server *s, const char *name, const char *arg) {
	bool open = !arg || !strcmp(arg, "toggle") ? ex.target <= 0 : !strcmp(arg, "on");
	set_open(s, open);
	return true;
}

static void status(struct wz_server *s, char *buf, size_t len) {
	snprintf(buf, len, "expo=%d", ex.target > 0);
}

static struct wz_effect fx = {
	.name = "expo",
	.label = "Expo",
	.description = "Zooms out to a wall of all workspaces; drag windows between them",
	.category = "Workspaces",
	.default_on = true,
	.order = 40,
	.options = options,
	.configure = configure,
	.tick = tick,
	.active = active,
	.faces = faces,
	.paint_output = paint_output,
	.button = button,
	.motion = motion,
	.axis = axis,
	.key = key,
	.cancel = cancel,
	.window_event = window_event,
	.actions = actions,
	.action = action,
	.status = status,
};
WZ_EFFECT(fx)
