/*
 * Screen zoom: magnifies the screen around the pointer (Super+scroll,
 * or the zoom-in / zoom-out key bindings).
 */
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <wlr/types/wlr_keyboard.h>
#include <wlr/types/wlr_pointer.h>
#include "../wompiz.h"

enum { OPT_STEP, OPT_MAX };
static const struct wz_option options[] = {
	[OPT_STEP] = { "step", "Step", "Zoom factor per scroll step or key press",
		WZ_OPT_FLOAT, "1.25", 1.01, 4 },
	[OPT_MAX] = { "max", "Maximum zoom", NULL, WZ_OPT_FLOAT, "16", 1, 64 },
	{ 0 },
};

static struct wz_effect fx;

static double zoom = 1, target = 1;

static void set_target(struct wz_server *s, double z) {
	target = clampd(z, 1, fx_num(s, &fx, OPT_MAX));
	if (target < 1.05) {
		target = 1;
	}
	server_damage(s);
}

static void step(struct wz_server *s, int dir) {
	double k = fx_num(s, &fx, OPT_STEP);
	set_target(s, target * (dir > 0 ? k : 1 / k));
}

static void output_transform(struct wz_output *o, mat4 proj) {
	if (zoom <= 1.0001) {
		return;
	}
	struct wz_server *s = o->server;
	double cx = clampd(s->cursor->x, o->box.x, o->box.x + o->box.width);
	double cy = clampd(s->cursor->y, o->box.y, o->box.y + o->box.height);
	m_translate(proj, cx, cy, 0);
	m_scale(proj, zoom, zoom, 1);
	m_translate(proj, -cx, -cy, 0);
}

static bool motion(struct wz_server *s, uint32_t time) {
	if (zoom > 1.0001) {
		server_damage(s); /* the zoomed view follows the pointer */
	}
	return false;
}

static bool axis(struct wz_server *s, const struct wlr_pointer_axis_event *e,
		uint32_t mods) {
	if ((mods & (WLR_MODIFIER_LOGO | WLR_MODIFIER_SHIFT)) != WLR_MODIFIER_LOGO ||
			e->orientation != WL_POINTER_AXIS_VERTICAL_SCROLL ||
			input_shortcuts_inhibited(s)) {
		return false;
	}
	step(s, e->delta < 0 ? 1 : -1);
	return true;
}

static bool tick(struct wz_server *s, double dt) {
	return approach(&zoom, target, 10 * s->cfg.anim_speed, dt, 0.001);
}

static bool active(struct wz_server *s) {
	return zoom > 1.0001;
}

static void cancel(struct wz_server *s) {
	target = 1;
}

static void configure(struct wz_server *s) {
	if (!fx_on(s, &fx)) {
		zoom = target = 1;
	} else if (target > fx_num(s, &fx, OPT_MAX)) {
		set_target(s, target);
	}
}

static const char *const actions[] = { "zoom-in", "zoom-out", "zoom", NULL };

static bool action(struct wz_server *s, const char *name, const char *arg) {
	if (!strcmp(name, "zoom")) {
		if (!arg) {
			return false;
		}
		set_target(s, atof(arg));
	} else {
		step(s, !strcmp(name, "zoom-in") ? 1 : -1);
	}
	return true;
}

static void status(struct wz_server *s, char *buf, size_t len) {
	snprintf(buf, len, "zoom=%.2f", target);
}

static struct wz_effect fx = {
	.name = "zoom",
	.label = "Screen zoom",
	.description = "Magnifies the screen around the pointer with Super+scroll",
	.category = "Accessibility",
	.default_on = true,
	.order = 25,
	.options = options,
	.configure = configure,
	.tick = tick,
	.active = active,
	.output_transform = output_transform,
	.motion = motion,
	.axis = axis,
	.cancel = cancel,
	.actions = actions,
	.action = action,
	.status = status,
};
WZ_EFFECT(fx)
