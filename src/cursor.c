/*
 * The pointer: what is under it, moving and resizing windows, title bar
 * clicks, and the cursor and selection requests of clients.
 */
#define _POSIX_C_SOURCE 200809L
#include <math.h>
#include <linux/input-event-codes.h>
#include <wlr/types/wlr_cursor_shape_v1.h>
#include <wlr/types/wlr_data_device.h>
#include <wlr/types/wlr_primary_selection.h>
#include "wompiz.h"

static struct wz_view *view_at(struct wz_server *s, double lx, double ly,
		struct wlr_surface **surface, double *sx, double *sy) {
	s->hit_part = DECO_NONE;
	s->hit_edges = 0;
	struct wz_view *v;
	wl_list_for_each(v, &s->views, link) {
		if (!view_visible(v, s->ws)) {
			continue;
		}
		/* where on the window, undoing the effects that move or bend it */
		double ux, uy;
		if (!view_unpaint(s, v, lx, ly, &ux, &uy)) {
			continue;
		}
		*surface = view_surface_at(v, ux - v->x, uy - v->y, sx, sy);
		if (*surface) {
			return v;
		}
		uint32_t edges;
		enum wz_deco_part part = deco_part_at(v, ux, uy, &edges);
		if (part != DECO_NONE) {
			s->hit_part = part;
			s->hit_edges = edges;
			return v; /* on its decoration: no surface */
		}
	}
	return NULL;
}

/* Finds what is under the cursor, topmost first. Returns the view if the
 * surface belongs to one. */
static struct wlr_surface *surface_at(struct wz_server *s, double lx, double ly,
		double *sx, double *sy, struct wz_view **view, struct wz_layer **layer) {
	struct wlr_surface *surface = NULL;
	*view = NULL;
	*layer = NULL;
	if (s->locked) {
		return session_lock_surface_at(s, lx, ly, sx, sy);
	}
	struct wz_unmanaged *u;
	wl_list_for_each(u, &s->unmanaged, link) {
		if (u->mapped && u->ws == s->ws && u->xw->surface) {
			surface = wlr_surface_surface_at(u->xw->surface, lx - u->xw->x,
				ly - u->xw->y, sx, sy);
			if (surface) {
				return surface;
			}
		}
	}
	struct wz_view *top = top_view(s);
	bool fs = top && top->fullscreen;
	const int above[] = { ZWLR_LAYER_SHELL_V1_LAYER_OVERLAY, ZWLR_LAYER_SHELL_V1_LAYER_TOP };
	for (int i = 0; i < (fs ? 1 : 2); i++) {
		if ((*layer = layer_at(s, above[i], lx, ly, &surface, sx, sy))) {
			return surface;
		}
	}
	if ((*view = view_at(s, lx, ly, &surface, sx, sy))) {
		return surface;
	}
	const int below[] = { ZWLR_LAYER_SHELL_V1_LAYER_BOTTOM,
		ZWLR_LAYER_SHELL_V1_LAYER_BACKGROUND };
	for (int i = 0; i < 2; i++) {
		if ((*layer = layer_at(s, below[i], lx, ly, &surface, sx, sy))) {
			return surface;
		}
	}
	return NULL;
}

/* ---------------------------------------------------------------- pointer */

/* Grabs the window for moving at the cursor's spot on it. */
static void move_grab(struct wz_server *s, struct wz_view *v) {
	s->grab_x = s->cursor->x - v->x;
	s->grab_y = s->cursor->y - v->y;
	effects_window_event(s, v, WZ_WIN_GRAB, s->cursor->x, s->cursor->y);
}

void begin_interactive(struct wz_view *v, enum wz_cursor_mode mode,
		uint32_t edges) {
	struct wz_server *s = v->server;
	if (s->overview || v->fullscreen || s->locked ||
			s->cursor_mode != CUR_PASSTHROUGH) {
		return;
	}
	s->grabbed = v;
	s->cursor_mode = mode;
	wlr_seat_pointer_clear_focus(s->seat);
	if (mode == CUR_MOVE) {
		if (v->maximized) {
			/* un-maximize once the pointer really moves (a click or a
			 * double-click on the title bar must not) */
			s->unmaximize_pending = true;
			s->press_x = s->cursor->x;
			s->press_y = s->cursor->y;
		} else {
			move_grab(s, v);
		}
	} else {
		struct wlr_box g = view_geo(v);
		double bx = g.x + ((edges & WLR_EDGE_RIGHT) ? g.width : 0);
		double by = g.y + ((edges & WLR_EDGE_BOTTOM) ? g.height : 0);
		s->grab_x = s->cursor->x - bx;
		s->grab_y = s->cursor->y - by;
		s->grab_box = g;
		s->resize_edges = edges;
		if (v->maximized) {
			v->maximized = false;
			view_set_maximized_state(v, false);
		}
	}
	server_damage(s);
}

void end_interactive(struct wz_server *s) {
	s->unmaximize_pending = false;
	if (s->grabbed && s->cursor_mode == CUR_MOVE) {
		effects_window_event(s, s->grabbed, WZ_WIN_RELEASE, 0, 0);
		view_clamp(s->grabbed);
	}
	if (s->grabbed) {
		view_sync_position(s->grabbed);
	}
	s->grabbed = NULL;
	s->cursor_mode = CUR_PASSTHROUGH;
	server_damage(s);
}

static void process_resize(struct wz_server *s) {
	struct wz_view *v = s->grabbed;
	double bx = s->cursor->x - s->grab_x, by = s->cursor->y - s->grab_y;
	int l = s->grab_box.x, r = s->grab_box.x + s->grab_box.width;
	int t = s->grab_box.y, b = s->grab_box.y + s->grab_box.height;
	if (s->resize_edges & WLR_EDGE_TOP) {
		t = fmin(by, b - 1);
	} else if (s->resize_edges & WLR_EDGE_BOTTOM) {
		b = fmax(by, t + 1);
	}
	if (s->resize_edges & WLR_EDGE_LEFT) {
		l = fmin(bx, r - 1);
	} else if (s->resize_edges & WLR_EDGE_RIGHT) {
		r = fmax(bx, l + 1);
	}
	view_set_frame(v, (struct wlr_box){ l, t, r - l, b - t });
}

/* The pointer is over a window's decoration (or nothing, v = NULL): show
 * the right cursor and light up the button under it. */
void deco_hover(struct wz_server *s, struct wz_view *v, enum wz_deco_part part,
		uint32_t edges) {
	if (v) {
		wlr_cursor_set_xcursor(s->cursor, s->cursor_mgr, part == DECO_EDGE ?
			wlr_xcursor_get_resize_name(edges) : "default");
	}
	bool button = part == DECO_CLOSE || part == DECO_MAXIMIZE || part == DECO_MINIMIZE;
	struct wz_view *hv = button ? v : NULL;
	enum wz_deco_part hp = button ? part : DECO_NONE;
	if (s->deco_hover != hv || s->deco_hover_part != hp) {
		s->deco_hover = hv;
		s->deco_hover_part = hp;
		server_damage(s);
	}
}

/* A press on a decoration: drag the title bar to move (double-click to
 * maximize), drag an edge to resize, or press a button (it acts on
 * release, if the pointer is still on it). */
static void deco_press(struct wz_server *s, struct wz_view *v, uint32_t button,
		uint32_t time) {
	enum wz_deco_part part = s->hit_part;
	if (button != BTN_LEFT) {
		return;
	}
	switch (part) {
	case DECO_TITLE:
		if (s->last_title_view == v && time - s->last_title_click < 400) {
			s->last_title_view = NULL;
			view_toggle_maximize(v);
			return;
		}
		s->last_title_view = v;
		s->last_title_click = time;
		begin_interactive(v, CUR_MOVE, 0);
		return;
	case DECO_EDGE:
		begin_interactive(v, CUR_RESIZE, s->hit_edges);
		return;
	case DECO_CLOSE:
	case DECO_MAXIMIZE:
	case DECO_MINIMIZE:
		s->deco_pressed = v;
		s->deco_pressed_part = part;
		server_damage(s);
		return;
	case DECO_NONE:
		return;
	}
}

static void deco_release(struct wz_server *s) {
	struct wz_view *v = s->deco_pressed;
	enum wz_deco_part part = s->deco_pressed_part;
	s->deco_pressed = NULL;
	server_damage(s);
	double sx, sy;
	struct wz_view *hv;
	struct wz_layer *l;
	struct wlr_surface *surface = surface_at(s, s->cursor->x, s->cursor->y, &sx, &sy,
		&hv, &l);
	if (hv != v || surface || s->hit_part != part) {
		return; /* moved off the button: cancelled */
	}
	switch (part) {
	case DECO_CLOSE:
		view_close(v);
		break;
	case DECO_MAXIMIZE:
		view_toggle_maximize(v);
		break;
	case DECO_MINIMIZE:
		view_set_minimized(v, true);
		break;
	default:
		break;
	}
}

void process_motion(struct wz_server *s, uint32_t time) {
	double cx = s->cursor->x, cy = s->cursor->y;
	switch (s->cursor_mode) {
	case CUR_MOVE: {
		struct wz_view *v = s->grabbed;
		if (s->unmaximize_pending) {
			if (hypot(cx - s->press_x, cy - s->press_y) < 8) {
				return;
			}
			/* un-maximize under the pointer, keeping the relative grab spot */
			s->unmaximize_pending = false;
			struct wlr_box g = view_geo(v);
			double fx = (s->press_x - g.x) / g.width;
			view_toggle_maximize(v);
			view_move(v, cx - fx * v->saved.width, g.y);
			move_grab(s, v);
		}
		v->x = cx - s->grab_x;
		v->y = cy - s->grab_y;
		view_sync_position(v);
		effects_window_event(s, v, WZ_WIN_DRAG, cx, cy);
		server_damage(s);
		return;
	}
	case CUR_RESIZE:
		process_resize(s);
		return;
	case CUR_CUBE_DRAG: {
		struct wz_output *o = output_at(s, cx, cy);
		double w = o ? o->box.width : 1000;
		s->cube_angle_target -= (cx - s->drag_start_x) / w * 180;
		s->cube_angle = s->cube_angle_target;
		s->cube_pitch_target = clampd(s->cube_pitch_target +
			(cy - s->drag_start_y) / w * 120, -60, 60);
		s->cube_pitch = s->cube_pitch_target;
		s->drag_start_x = cx;
		s->drag_start_y = cy;
		server_damage(s);
		return;
	}
	case CUR_EFFECT:
		effects_motion(s, time);
		return;
	case CUR_PASSTHROUGH:
		break;
	}
	/* overviews take the pointer; zoom follows it */
	if (!s->locked && effects_motion(s, time)) {
		return;
	}

	double sx, sy;
	struct wz_view *v;
	struct wz_layer *l;
	struct wlr_surface *surface = surface_at(s, cx, cy, &sx, &sy, &v, &l);
	if (v && !surface) {
		deco_hover(s, v, s->hit_part, s->hit_edges);
		wlr_seat_pointer_clear_focus(s->seat);
		input_pointer_focus_changed(s);
		return;
	}
	deco_hover(s, NULL, DECO_NONE, 0);
	if (!surface) {
		wlr_cursor_set_xcursor(s->cursor, s->cursor_mgr, "default");
		wlr_seat_pointer_clear_focus(s->seat);
		input_pointer_focus_changed(s);
		return;
	}
	wlr_seat_pointer_notify_enter(s->seat, surface, sx, sy);
	wlr_seat_pointer_notify_motion(s->seat, time, sx, sy);
	s->ptr_sx = sx;
	s->ptr_sy = sy;
	input_pointer_focus_changed(s);
}

/* Relative motion goes to clients that asked for it (games), then the
 * cursor moves unless a pointer constraint locks or confines it. */
static void pointer_moved(struct wz_server *s, struct wlr_input_device *dev,
		uint32_t time, double dx, double dy, double udx, double udy) {
	input_notify_activity(s);
	input_relative_motion(s, time, dx, dy, udx, udy);
	if (!input_constrain_motion(s, &dx, &dy)) {
		return;
	}
	/* (wlroots damages under software cursors itself) */
	wlr_cursor_move(s->cursor, dev, dx, dy);
	process_motion(s, time);
}

void cursor_motion(struct wl_listener *listener, void *data) {
	struct wz_server *s = wl_container_of(listener, s, cursor_motion);
	struct wlr_pointer_motion_event *e = data;
	pointer_moved(s, &e->pointer->base, e->time_msec, e->delta_x, e->delta_y,
		e->unaccel_dx, e->unaccel_dy);
}

void cursor_motion_absolute(struct wl_listener *listener, void *data) {
	struct wz_server *s = wl_container_of(listener, s, cursor_motion_absolute);
	struct wlr_pointer_motion_absolute_event *e = data;
	double lx, ly;
	wlr_cursor_absolute_to_layout_coords(s->cursor, &e->pointer->base, e->x, e->y,
		&lx, &ly);
	double dx = lx - s->cursor->x, dy = ly - s->cursor->y;
	pointer_moved(s, &e->pointer->base, e->time_msec, dx, dy, dx, dy);
}

void cursor_button(struct wl_listener *listener, void *data) {
	struct wz_server *s = wl_container_of(listener, s, cursor_button);
	struct wlr_pointer_button_event *e = data;
	bool pressed = e->state == WL_POINTER_BUTTON_STATE_PRESSED;
	double cx = s->cursor->x, cy = s->cursor->y;
	struct wlr_keyboard *kb = wlr_seat_get_keyboard(s->seat);
	uint32_t mods = kb ? wlr_keyboard_get_modifiers(kb) : 0;
	input_notify_activity(s);

	if (s->locked) {
		double sx, sy;
		struct wlr_surface *surface = session_lock_surface_at(s, cx, cy, &sx, &sy);
		if (pressed && surface) {
			keyboard_enter(s, wlr_surface_get_root_surface(surface));
		}
		wlr_seat_pointer_notify_button(s->seat, e->time_msec, e->button, e->state);
		return;
	}

	if (!pressed) {
		if (s->deco_pressed && e->button == BTN_LEFT) {
			deco_release(s);
			return;
		}
		switch (s->cursor_mode) {
		case CUR_CUBE_DRAG:
			if (s->gesture) {
				break; /* a swipe owns the cube */
			}
			cube_drag_end(s);
			return;
		case CUR_EFFECT:
			if (effects_button(s, e, mods)) {
				return;
			}
			break;
		case CUR_MOVE:
		case CUR_RESIZE:
			end_interactive(s);
			break;
		default:
			break;
		}
		wlr_seat_pointer_notify_button(s->seat, e->time_msec, e->button, e->state);
		return;
	}

	/* ---- press ---- */
	if (effects_button(s, e, mods) || s->cursor_mode == CUR_EFFECT) {
		return; /* an overview has the pointer */
	}
	if ((mods & WLR_MODIFIER_CTRL) && (mods & WLR_MODIFIER_ALT) && e->button == BTN_LEFT) {
		s->cursor_mode = CUR_CUBE_DRAG;
		s->cube_held = true;
		s->drag_start_x = cx;
		s->drag_start_y = cy;
		wlr_seat_pointer_clear_focus(s->seat);
		server_damage(s);
		return;
	}

	double sx, sy;
	struct wz_view *v;
	struct wz_layer *l;
	struct wlr_surface *hit = surface_at(s, cx, cy, &sx, &sy, &v, &l);
	if (v) {
		view_focus(v);
		if (mods & WLR_MODIFIER_LOGO) {
			if (e->button == BTN_LEFT) {
				begin_interactive(v, CUR_MOVE, 0);
				return;
			} else if (e->button == BTN_RIGHT) {
				struct wlr_box g = view_geo(v);
				uint32_t edges = (cx < g.x + g.width / 2 ? WLR_EDGE_LEFT : WLR_EDGE_RIGHT) |
					(cy < g.y + g.height / 2 ? WLR_EDGE_TOP : WLR_EDGE_BOTTOM);
				begin_interactive(v, CUR_RESIZE, edges);
				return;
			}
		}
		if (!hit) {
			deco_press(s, v, e->button, e->time_msec);
			return;
		}
	} else if (l && l->ls->current.keyboard_interactive) {
		s->focused_layer = l;
		keyboard_enter(s, l->ls->surface);
	}
	wlr_seat_pointer_notify_button(s->seat, e->time_msec, e->button, e->state);
}

void cursor_axis(struct wl_listener *listener, void *data) {
	struct wz_server *s = wl_container_of(listener, s, cursor_axis);
	struct wlr_pointer_axis_event *e = data;
	struct wlr_keyboard *kb = wlr_seat_get_keyboard(s->seat);
	uint32_t mods = kb ? wlr_keyboard_get_modifiers(kb) : 0;
	input_notify_activity(s);
	/* Super+scroll zooms, overviews swallow scrolling */
	if (!s->locked && effects_axis(s, e, mods)) {
		return;
	}
	/* Super+Shift+scroll: window opacity */
	if ((mods & WLR_MODIFIER_LOGO) && (mods & WLR_MODIFIER_SHIFT) &&
			e->orientation == WL_POINTER_AXIS_VERTICAL_SCROLL &&
			!s->locked && !input_shortcuts_inhibited(s)) {
		double sx, sy;
		struct wz_view *v;
		struct wz_layer *l;
		surface_at(s, s->cursor->x, s->cursor->y, &sx, &sy, &v, &l);
		if (v) {
			v->opacity = clampd(v->opacity + (e->delta < 0 ? 0.05 : -0.05), 0.15, 1);
			server_damage(s);
		}
		return;
	}
	wlr_seat_pointer_notify_axis(s->seat, e->time_msec, e->orientation, e->delta,
		e->delta_discrete, e->source, e->relative_direction);
}

void cursor_frame(struct wl_listener *listener, void *data) {
	struct wz_server *s = wl_container_of(listener, s, cursor_frame);
	wlr_seat_pointer_notify_frame(s->seat);
}

void seat_request_cursor(struct wl_listener *listener, void *data) {
	struct wz_server *s = wl_container_of(listener, s, request_cursor);
	struct wlr_seat_pointer_request_set_cursor_event *e = data;
	if (s->seat->pointer_state.focused_client == e->seat_client) {
		wlr_cursor_set_surface(s->cursor, e->surface, e->hotspot_x, e->hotspot_y);
	}
}

void request_cursor_shape(struct wl_listener *listener, void *data) {
	struct wz_server *s = wl_container_of(listener, s, request_cursor_shape);
	struct wlr_cursor_shape_manager_v1_request_set_shape_event *e = data;
	if (s->seat->pointer_state.focused_client == e->seat_client) {
		wlr_cursor_set_xcursor(s->cursor, s->cursor_mgr,
			wlr_cursor_shape_v1_name(e->shape));
	}
}

void seat_request_set_selection(struct wl_listener *listener, void *data) {
	struct wz_server *s = wl_container_of(listener, s, request_set_selection);
	struct wlr_seat_request_set_selection_event *e = data;
	wlr_seat_set_selection(s->seat, e->source, e->serial);
}

void seat_request_set_primary_selection(struct wl_listener *listener, void *data) {
	struct wz_server *s = wl_container_of(listener, s, request_set_primary_selection);
	struct wlr_seat_request_set_primary_selection_event *e = data;
	wlr_seat_set_primary_selection(s->seat, e->source, e->serial);
}
