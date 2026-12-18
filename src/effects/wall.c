/*
 * Desktop wall: workspaces sit side by side on a wall, and switching
 * slides it, zooming out a little on the way. An alternative to the cube:
 * when both are on, the wall animates switches.
 *
 * It reads the same workspace state as the cube (s->cube_angle, one
 * workspace per 360/n degrees), so keys, Ctrl+Alt+drag and swipes slide
 * the wall just as they turn the cube.
 */
#include <math.h>
#include <stdlib.h>
#include <string.h>
#include "../wompiz.h"

enum { OPT_ZOOM, OPT_SPACING };
static const struct wz_option options[] = {
	[OPT_ZOOM] = { "zoom", "Zoom out", "How much smaller the workspaces get while "
		"the wall slides", WZ_OPT_FLOAT, "0.12", 0, 0.6 },
	[OPT_SPACING] = { "spacing", "Spacing", "Gap between workspaces, as a share of "
		"the screen width", WZ_OPT_FLOAT, "0.04", 0, 0.5 },
	{ 0 },
};

static struct wz_effect fx;

static double zoom; /* 0 = flat, 1 = zoomed out */

static bool sliding(struct wz_server *s) {
	return zoom > 0 || s->cube_held || s->cube_angle != s->cube_angle_target;
}

static bool mine(struct wz_server *s) {
	return effects_ws_animator(s) == &fx;
}

static void paint_output(struct wz_output *o) {
	struct wz_server *s = o->server;
	int n = s->num_ws;
	double step = 360.0 / n;
	double pos = s->cube_angle / step; /* workspace index, fractional */
	double z = ease(zoom), sc = 1 - fx_num(s, &fx, OPT_ZOOM) * z;
	double W = o->box.width, H = o->box.height;
	double pitch = W * (1 + fx_num(s, &fx, OPT_SPACING));

	mat4 proj;
	gl_output_proj(proj, o);
	wallpaper_draw(s, proj, WALL_SPACE, o->box.x, o->box.y, W, H, 1);
	gl_draw_color_rect(proj, o->box.x, o->box.y, W, H, 0, 0, 0, 0.35 * z);

	/* enough workspaces to the left and right to cover the screen */
	int reach = (int)ceil(0.5 / sc) + 1;
	for (int k = (int)floor(pos) - reach; k <= (int)floor(pos) + reach; k++) {
		int ws = ((k % n) + n) % n;
		double cx = o->box.x + W / 2 + (k - pos) * pitch * sc;
		double cy = o->box.y + H / 2;
		double w = W * sc, h = H * sc;
		if (cx + w / 2 < o->box.x || cx - w / 2 > o->box.x + W) {
			continue;
		}
		float c[4][3] = { { cx - w / 2, cy - h / 2, 0 }, { cx + w / 2, cy - h / 2, 0 },
			{ cx - w / 2, cy + h / 2, 0 }, { cx + w / 2, cy + h / 2, 0 } };
		gl_draw_gl_texture(o->ws_tex[ws], proj, c, o->face_res, o->face_res, 1, 1);
	}
}

static bool faces(struct wz_output *o, float key[4]) {
	struct wz_server *s = o->server;
	if (!mine(s)) {
		return false;
	}
	key[0] = s->cube_angle;
	key[1] = zoom;
	return sliding(s);
}

static bool tick(struct wz_server *s, double dt) {
	if (!mine(s)) {
		zoom = 0;
		return false;
	}
	double sp = s->cfg.anim_speed;
	bool busy = approach(&s->cube_angle, s->cube_angle_target, 7 * sp, dt, 0.05);
	s->cube_pitch = s->cube_pitch_target = 0; /* a wall doesn't tilt */
	double step = 360.0 / s->num_ws;
	bool moving = s->cube_held ||
		fabs(s->cube_angle - s->cube_angle_target) > step * 0.15;
	busy |= approach(&zoom, moving ? 1 : 0, 8 * sp, dt, 0.002);
	if (!busy && !s->cube_held) {
		double a = fmod(s->cube_angle_target, 360);
		if (a < 0) {
			a += 360;
		}
		s->cube_angle = s->cube_angle_target = a;
	}
	return busy;
}

static bool active(struct wz_server *s) {
	return mine(s) && sliding(s);
}

static void configure(struct wz_server *s) {
	if (!fx_on(s, &fx)) {
		zoom = 0;
		if (!effects_ws_animator(s)) {
			s->cube_angle = s->cube_angle_target;
		}
	}
}

static void workspace_changed(struct wz_server *s) {
	if (s->cube_angle == s->cube_angle_target && !s->cube_held) {
		zoom = 0; /* a jump (from expo) */
	}
}

static struct wz_effect fx = {
	.name = "wall",
	.label = "Desktop wall",
	.description = "Workspaces side by side on a wall that slides when you switch, "
		"instead of the cube",
	.category = "Workspaces",
	.default_on = false,
	.order = 45,
	.switches_workspaces = true,
	.options = options,
	.configure = configure,
	.tick = tick,
	.active = active,
	.faces = faces,
	.paint_output = paint_output,
	.workspace_changed = workspace_changed,
};
WZ_EFFECT(fx)
