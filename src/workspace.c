/*
 * Workspaces: switching (with the cube), moving windows between them,
 * how many there are, and entering and leaving expo and scale.
 */
#define _POSIX_C_SOURCE 200809L
#include <math.h>
#include "wompiz.h"

/* ---------------------------------------------------------------- modes */

bool workspace_animated(struct wz_server *s) {
	struct wz_effect *cube = effect_find("cube");
	return cube && fx_on(s, cube);
}

/* Degrees the cube turns per workspace. */
double ws_step(struct wz_server *s) {
	return 360.0 / s->num_ws;
}

/* Snaps the cube to the nearest face after a drag or swipe. */
void cube_drag_end(struct wz_server *s) {
	s->cube_held = false;
	double step = ws_step(s);
	double snapped = round(s->cube_angle_target / step) * step;
	s->cube_angle_target = snapped;
	s->cube_pitch_target = 0;
	if (!workspace_animated(s)) {
		s->cube_angle = s->cube_angle_target;
		s->cube_pitch = 0;
	}
	int ws = s->ws;
	s->ws = ((int)lround(snapped / step) % s->num_ws + s->num_ws) % s->num_ws;
	s->cursor_mode = CUR_PASSTHROUGH;
	focus_top(s);
	if (ws != s->ws) {
		effects_workspace_changed(s);
	}
	server_damage(s);
}

/* Drops any grab, drag or overview (e.g. when the screen locks). */
void cancel_modes(struct wz_server *s) {
	switch (s->cursor_mode) {
	case CUR_MOVE:
		if (s->grabbed) {
			effects_window_event(s, s->grabbed, WZ_WIN_RELEASE, 0, 0);
		}
		break;
	case CUR_CUBE_DRAG:
		cube_drag_end(s);
		break;
	default:
		break;
	}
	s->grabbed = NULL;
	s->cursor_mode = CUR_PASSTHROUGH;
	s->unmaximize_pending = false;
	s->gesture = 0;
	effects_cancel(s);
	s->grab_effect = NULL;
	server_damage(s);
}

/* Changes the number of workspaces (config reload). Windows on workspaces
 * that go away move to the last one that stays. */
void workspaces_set_count(struct wz_server *s, int n) {
	if (n == s->num_ws) {
		return;
	}
	cancel_modes(s);
	s->num_ws = n;
	struct wz_view *v;
	wl_list_for_each(v, &s->views, link) {
		v->ws = v->ws < n ? v->ws : n - 1;
	}
	struct wz_unmanaged *u;
	wl_list_for_each(u, &s->unmanaged, link) {
		u->ws = u->ws < n ? u->ws : n - 1;
	}
	s->ws = s->ws < n ? s->ws : n - 1;
	s->cube_angle = s->cube_angle_target = s->ws * ws_step(s);
	effects_configure(s); /* effects that lay workspaces out */
	effects_workspace_changed(s);
	session_workspaces_changed(s);
	focus_top(s);
	server_damage(s);
}

void workspace_switch(struct wz_server *s, int ws, struct wz_view *carry) {
	int n = s->num_ws;
	ws = ((ws % n) + n) % n;
	if (carry) {
		carry->ws = ws;
	}
	if (ws == s->ws) {
		return;
	}
	/* rotate the cube the short way round */
	int delta = ws - s->ws;
	if (delta > n / 2) {
		delta -= n;
	} else if (delta < -n / 2) {
		delta += n;
	}
	s->cube_angle_target += delta * ws_step(s);
	if (!workspace_animated(s)) {
		s->cube_angle = s->cube_angle_target; /* switch without the animation */
	}
	s->ws = ws;
	if (carry) {
		view_focus(carry);
	} else {
		focus_top(s);
	}
	effects_workspace_changed(s);
	server_damage(s);
}

void workspace_jump(struct wz_server *s, int ws) {
	/* change workspace without the cube (used by expo) */
	s->ws = ws;
	s->cube_angle = s->cube_angle_target = ws * ws_step(s);
	focus_top(s);
	effects_workspace_changed(s);
	server_damage(s);
}

/* Goes one face left or right, always turning the cube that way (even
 * across the wrap-around), optionally carrying the focused window. */
void workspace_rotate(struct wz_server *s, int d, bool carry_focused) {
	struct wz_view *carry = carry_focused ? focused_view(s) : NULL;
	int n = s->num_ws;
	s->cube_angle_target += d * ws_step(s);
	if (!workspace_animated(s)) {
		s->cube_angle = s->cube_angle_target;
	}
	s->ws = ((s->ws + d) % n + n) % n;
	if (carry) {
		carry->ws = s->ws;
		view_focus(carry);
	} else {
		focus_top(s);
	}
	effects_workspace_changed(s);
	server_damage(s);
}
