/*
 * Shift switcher: Alt+Tab shows the windows in 3D, as a cover flow (the
 * picked one in front, the others turned away to the sides) or a flip
 * stack (receding into the distance). Tab and Shift+Tab, or the arrow
 * keys, move along; letting go of Alt picks the window, Escape cancels.
 *
 * Without it, Alt+Tab is the plain "cycle-windows" key binding.
 */
#include <math.h>
#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <wlr/types/wlr_cursor.h>
#include <wlr/types/wlr_keyboard.h>
#include <wlr/types/wlr_pointer.h>
#include <xkbcommon/xkbcommon.h>
#include "../wompiz.h"

enum { OPT_MODE, OPT_ALL_WS, OPT_DIM };
static const char *const modes[] = { "cover", "flip", NULL };
static const struct wz_option options[] = {
	[OPT_MODE] = { "mode", "Style", "Cover flow, or a stack that flips away",
		WZ_OPT_CHOICE, "cover", .choices = modes },
	[OPT_ALL_WS] = { "all_workspaces", "All workspaces",
		"Show windows from every workspace, not only this one", WZ_OPT_BOOL, "no" },
	[OPT_DIM] = { "dim", "Background", "How dark the desktop gets behind the windows",
		WZ_OPT_FLOAT, "0.6", 0, 1 },
	{ 0 },
};

static struct wz_effect fx;

#define MAX_LIST 64

static struct {
	bool open;
	double t; /* 0 .. 1 shown */
	struct wz_view *list[MAX_LIST];
	int n, sel;
	double pos; /* where the flow is, eased towards sel */
	struct wz_output *out;
	bool drawing; /* our own window draws: their paint state is ours */
	float alpha; /* ... at this opacity */
	struct wlr_texture *title;
	int title_w, title_h;
	char *title_text;
} sw;

static void build_list(struct wz_server *s) {
	bool all = fx_bool(s, &fx, OPT_ALL_WS);
	sw.n = 0;
	struct wz_view *v;
	wl_list_for_each(v, &s->views, link) { /* most recently used first */
		if (v->mapped && (all || v->ws == s->ws) && sw.n < MAX_LIST) {
			sw.list[sw.n++] = v;
		}
	}
}

static void set_sel(int sel) {
	if (sw.n > 0) {
		sw.sel = ((sel % sw.n) + sw.n) % sw.n;
	}
}

static void open_switcher(struct wz_server *s, int dir) {
	build_list(s);
	if (sw.n == 0) {
		return;
	}
	sw.open = true;
	sw.pos = 0;
	set_sel(sw.n > 1 ? dir : 0);
	sw.out = output_at(s, s->cursor->x, s->cursor->y);
	wlr_seat_pointer_clear_focus(s->seat);
	ipc_event_effect(s, &fx);
	server_damage(s);
}

static void close_switcher(struct wz_server *s, bool pick) {
	if (!sw.open) {
		return;
	}
	sw.open = false;
	if (pick && sw.n > 0) {
		view_activate(sw.list[sw.sel]);
	}
	ipc_event_effect(s, &fx);
	server_damage(s);
}

/* ------------------------------------------------------------- layout */

struct place {
	double x, y, z, rot, alpha, k;
};

/* Where the window k places right of the picked one goes (k may be
 * fractional while the flow moves). Units: the output's width W. */
static struct place place_for(struct wz_server *s, double k, double W, double H) {
	struct place p = { .k = k, .alpha = 1 };
	const char *mode = fx_opt(s, &fx, OPT_MODE)->s;
	if (mode && !strcmp(mode, "flip")) {
		/* a stack going up and away to the right */
		if (k >= 0) {
			p.x = -0.1 * W + k * 0.26 * W;
			p.y = -0.04 * H + k * 0.09 * H;
			p.z = -k * 0.35 * W;
			p.rot = -30;
			p.alpha = 1 - clampd(k - 4, 0, 1);
		} else { /* passed: flies at the camera and fades */
			p.x = -0.1 * W + k * 0.1 * W;
			p.y = -0.04 * H + k * 0.1 * H;
			p.z = -k * 0.45 * W;
			p.rot = -30 * (1 + k);
			p.alpha = clampd(1 + k * 1.6, 0, 1);
		}
		return p;
	}
	double a = clampd(k, -1, 1);
	p.x = a * 0.3 * W + (k - a) * 0.1 * W;
	p.z = -fabs(a) * 0.22 * W;
	p.rot = -a * 60;
	p.y = 0.03 * H;
	p.alpha = 1 - clampd(fabs(k) - 5, 0, 1);
	return p;
}

static int place_cmp(const void *a, const void *b) {
	const struct place *pa = a, *pb = b;
	return pa->z < pb->z ? -1 : pa->z > pb->z; /* farthest first */
}

static void paint_output(struct wz_output *o) {
	struct wz_server *s = o->server;
	double e = ease(sw.t);
	mat4 flat;
	gl_output_proj(flat, o);
	render_workspace(o, s->ws, flat, true);
	gl_draw_color_rect(flat, o->box.x, o->box.y, o->box.width, o->box.height, 0, 0, 0,
		fx_num(s, &fx, OPT_DIM) * e);

	double W = o->box.width, H = o->box.height;
	const float fovy = 45;
	float d0 = (H / 2) / tanf(fovy * M_PI / 360);
	mat4 proj, flip, vp;
	m_perspective(proj, fovy, W / H, 10, d0 + 4 * W);
	m_ident(flip);
	flip[5] = -1; /* world y-up -> our y-down framebuffer */
	m_mul(proj, flip, proj);
	m_mul(proj, gl_output_transform(), proj);
	memcpy(vp, proj, sizeof(mat4));
	m_translate(vp, 0, 0, -d0);

	struct place pl[MAX_LIST];
	for (int i = 0; i < sw.n; i++) {
		pl[i] = place_for(s, i - sw.pos, W, H);
		pl[i].k = i; /* remember who */
	}
	qsort(pl, sw.n, sizeof(pl[0]), place_cmp);
	struct wz_paint_ctx pc = { .server = s, .output = o, .live = false };
	sw.drawing = true;
	for (int j = 0; j < sw.n; j++) {
		struct wz_view *v = sw.list[(int)pl[j].k];
		struct wlr_box f = view_frame_box(v);
		double fw = fmax(f.width, 1), fh = fmax(f.height, 1);
		double sc = fmin(1, fmin(0.42 * W / fw, 0.5 * H / fh));
		double cx = v->x + f.x + fw / 2, cy = v->y + f.y + fh / 2;
		mat4 m;
		memcpy(m, vp, sizeof(mat4));
		m_translate(m, pl[j].x, pl[j].y, pl[j].z);
		m_rot_y(m, pl[j].rot);
		m_scale(m, sc, -sc, sc);
		m_translate(m, -cx, -cy, 0);
		pc.ws = v->ws;
		sw.alpha = pl[j].alpha * e;
		render_window(&pc, v, m);
	}
	sw.drawing = false;

	if (sw.title) {
		struct wz_deform d = { .x = o->box.x + (W - sw.title_w) / 2,
			.y = o->box.y + H * 0.84 };
		gl_draw_texture(sw.title, flat, &d, 0, 0, sw.title_w, sw.title_h, NULL, e, 1);
	}
}

static void paint_window(const struct wz_paint_ctx *pc, struct wz_view *v,
		struct wz_window_paint *wp) {
	if (sw.drawing && !pc->live) {
		wp->visible = true; /* minimized ones too */
		wp->alpha = v->opacity * sw.alpha;
	} else if (sw.t > 0.001 && pc->live && pc->output == sw.out) {
		wp->alpha *= 1 - ease(sw.t); /* the desktop's own copies make way */
	}
}

static bool faces(struct wz_output *o, float key[4]) {
	if (sw.t <= 0.001 || o != sw.out) {
		return false;
	}
	o->face_flags = WZ_FACES_NONE;
	key[0] = sw.pos;
	key[1] = sw.t;
	return true;
}

/* the picked window's title, under the flow */
static bool prepare_output(struct wz_output *o) {
	if (sw.t <= 0.001 || o != sw.out || sw.n == 0) {
		return false;
	}
	const char *title = view_title(sw.list[sw.sel]);
	title = title && *title ? title : "(untitled)";
	if (sw.title && sw.title_text && !strcmp(sw.title_text, title)) {
		return true;
	}
	if (sw.title) {
		wlr_texture_destroy(sw.title);
	}
	free(sw.title_text);
	sw.title_text = strdup(title);
	const float fg[4] = { 1, 1, 1, 1 }, bg[4] = { 0, 0, 0, 0.55f };
	sw.title = text_texture(o->server, title, "Sans Bold 13", o->wlr_output->scale, fg,
		bg, 12, o->box.width * 0.6, &sw.title_w, &sw.title_h);
	return true;
}

/* -------------------------------------------------------------- input */

static bool key(struct wz_server *s, uint32_t sym, uint32_t mods) {
	bool tab = sym == XKB_KEY_Tab || sym == XKB_KEY_ISO_Left_Tab;
	bool back = sym == XKB_KEY_ISO_Left_Tab || (mods & WLR_MODIFIER_SHIFT);
	if (!sw.open) {
		if (!tab || !(mods & WLR_MODIFIER_ALT) ||
				(mods & (WLR_MODIFIER_CTRL | WLR_MODIFIER_LOGO)) || s->overview ||
				input_shortcuts_inhibited(s)) {
			return false;
		}
		open_switcher(s, back ? -1 : 1);
		return sw.open;
	}
	switch (sym) {
	case XKB_KEY_Tab:
	case XKB_KEY_ISO_Left_Tab:
		set_sel(sw.sel + (back ? -1 : 1));
		break;
	case XKB_KEY_Right:
	case XKB_KEY_Down:
		set_sel(sw.sel + 1);
		break;
	case XKB_KEY_Left:
	case XKB_KEY_Up:
		set_sel(sw.sel - 1);
		break;
	case XKB_KEY_Escape:
		close_switcher(s, false);
		break;
	case XKB_KEY_Return:
	case XKB_KEY_KP_Enter:
		close_switcher(s, true);
		break;
	default:
		break;
	}
	server_damage(s);
	return true; /* the switcher has the keyboard while it is up */
}

static void modifiers(struct wz_server *s, uint32_t mods) {
	if (sw.open && !(mods & WLR_MODIFIER_ALT)) {
		close_switcher(s, true); /* Alt let go: that one */
	}
}

static bool button(struct wz_server *s, const struct wlr_pointer_button_event *e,
		uint32_t mods) {
	return sw.open;
}

static void cancel(struct wz_server *s) {
	close_switcher(s, false);
}

static void window_event(struct wz_server *s, struct wz_view *v,
		struct wz_window_event *e) {
	if (e->type != WZ_WIN_UNMAP && e->type != WZ_WIN_DESTROY) {
		return;
	}
	for (int i = 0; i < sw.n; i++) {
		if (sw.list[i] == v) {
			memmove(&sw.list[i], &sw.list[i + 1], (sw.n - i - 1) * sizeof(sw.list[0]));
			sw.n--;
			if (sw.sel > i || sw.sel >= sw.n) {
				sw.sel = sw.sel > 0 ? sw.sel - 1 : 0;
			}
			if (sw.pos > sw.n - 1) {
				sw.pos = fmax(0, sw.n - 1);
			}
			break;
		}
	}
	if (sw.n == 0) {
		sw.open = false;
		sw.t = 0;
	}
}

static bool tick(struct wz_server *s, double dt) {
	double sp = s->cfg.anim_speed;
	bool busy = approach(&sw.t, sw.open ? 1 : 0, 12 * sp, dt, 0.002);
	busy |= approach(&sw.pos, sw.sel, 10 * sp, dt, 0.001);
	if (sw.t <= 0) {
		sw.n = 0;
	}
	return busy;
}

static bool active(struct wz_server *s) {
	return sw.t > 0.001;
}

static void output_destroy(struct wz_output *o) {
	if (sw.out == o) {
		sw.out = NULL;
		sw.open = false;
		sw.t = 0;
	}
}

static void finish(struct wz_server *s) {
	if (sw.title) {
		wlr_texture_destroy(sw.title);
		sw.title = NULL;
	}
	free(sw.title_text);
	sw.title_text = NULL;
}

static void configure(struct wz_server *s) {
	if (!fx_on(s, &fx)) {
		sw.open = false;
		sw.t = 0;
		sw.n = 0;
	}
}

static const char *const actions[] = { "switcher", NULL };

/* "switcher next|prev" opens it or moves along, "pick", "cancel": for
 * scripts (from a key binding, Alt does the picking) */
static bool action(struct wz_server *s, const char *name, const char *arg) {
	if (!arg || !strcmp(arg, "next") || !strcmp(arg, "prev")) {
		int dir = arg && !strcmp(arg, "prev") ? -1 : 1;
		if (!sw.open) {
			open_switcher(s, dir);
		} else {
			set_sel(sw.sel + dir);
			server_damage(s);
		}
		return true;
	}
	if (!strcmp(arg, "pick") || !strcmp(arg, "cancel")) {
		close_switcher(s, !strcmp(arg, "pick"));
		return true;
	}
	return false;
}

static void status(struct wz_server *s, char *buf, size_t len) {
	snprintf(buf, len, "switcher=%d", sw.open);
}

static struct wz_effect fx = {
	.name = "switcher",
	.label = "Shift switcher",
	.description = "Alt+Tab shows the windows in 3D, as a cover flow or a flip stack",
	.category = "Window management",
	.default_on = false,
	.order = 35,
	.options = options,
	.configure = configure,
	.finish = finish,
	.tick = tick,
	.active = active,
	.faces = faces,
	.paint_output = paint_output,
	.paint_window = paint_window,
	.prepare_output = prepare_output,
	.key = key,
	.modifiers = modifiers,
	.button = button,
	.cancel = cancel,
	.workspace_changed = cancel,
	.window_event = window_event,
	.output_destroy = output_destroy,
	.actions = actions,
	.action = action,
	.status = status,
};
WZ_EFFECT(fx)
