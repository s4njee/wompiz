/*
 * wompiz: server setup, outputs, input, xdg-shell and layer-shell handling.
 */
#define _POSIX_C_SOURCE 200809L
#include <getopt.h>
#include <math.h>
#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/wait.h>
#include <linux/input-event-codes.h>
#include <xkbcommon/xkbcommon.h>
#include <wlr/types/wlr_cursor_shape_v1.h>
#include <wlr/types/wlr_data_control_v1.h>
#include <wlr/types/wlr_data_device.h>
#include <wlr/types/wlr_ext_data_control_v1.h>
#include <wlr/types/wlr_fractional_scale_v1.h>
#include <wlr/types/wlr_keyboard.h>
#include <wlr/types/wlr_pointer.h>
#include <wlr/types/wlr_primary_selection.h>
#include <wlr/types/wlr_primary_selection_v1.h>
#include <wlr/types/wlr_screencopy_v1.h>
#include <wlr/types/wlr_single_pixel_buffer_v1.h>
#include <wlr/types/wlr_subcompositor.h>
#include <wlr/types/wlr_viewporter.h>
#include <wlr/types/wlr_xdg_activation_v1.h>
#include <wlr/types/wlr_xdg_output_v1.h>
#include <wlr/types/wlr_buffer.h>
#include <wlr/types/wlr_session_lock_v1.h>
#include <wlr/util/log.h>
#include <wlr/util/region.h>
#include <wlr/util/transform.h>
#include <wlr/xcursor.h>
#include "wompiz.h"

/* ---------------------------------------------------------------- helpers */

/* Listens to a signal of a global object (manager, cursor, seat, backend).
 * wlroots asserts that no listeners remain when those are destroyed, so all
 * of them are removed together at shutdown. */
void server_listen(struct wz_server *s, struct wl_signal *signal,
		struct wl_listener *listener, wl_notify_func_t notify) {
	if (s->n_global_listeners >= (int)(sizeof(s->global_listeners) /
			sizeof(s->global_listeners[0]))) {
		wlr_log(WLR_ERROR, "too many global listeners");
		abort();
	}
	listener->notify = notify;
	wl_signal_add(signal, listener);
	s->global_listeners[s->n_global_listeners++] = listener;
}

/* Redraws everything. */
void server_damage(struct wz_server *s) {
	struct wz_output *o;
	wl_list_for_each(o, &s->outputs, link) {
		wlr_damage_ring_add_whole(&o->damage_ring);
		wlr_output_schedule_frame(o->wlr_output);
	}
}

void server_schedule_frame(struct wz_server *s) {
	struct wz_output *o;
	wl_list_for_each(o, &s->outputs, link) {
		wlr_output_schedule_frame(o->wlr_output);
	}
}

/* Adds damage in layout coordinates to each output it touches, converted
 * to that output's buffer pixels. */
static void damage_layout_region(struct wz_server *s, const pixman_region32_t *layout) {
	struct wz_output *o;
	wl_list_for_each(o, &s->outputs, link) {
		struct wlr_output *wo = o->wlr_output;
		pixman_region32_t r;
		pixman_region32_init(&r);
		pixman_region32_intersect_rect(&r, layout, o->box.x, o->box.y,
			o->box.width, o->box.height);
		if (pixman_region32_not_empty(&r)) {
			pixman_region32_translate(&r, -o->box.x, -o->box.y);
			wlr_region_scale(&r, &r, wo->scale);
			int tw, th;
			wlr_output_transformed_resolution(wo, &tw, &th);
			wlr_region_transform(&r, &r, wlr_output_transform_invert(wo->transform),
				tw, th);
			wlr_damage_ring_add(&o->damage_ring, &r);
			wlr_output_schedule_frame(wo);
		}
		pixman_region32_fini(&r);
	}
}

void damage_layout_box(struct wz_server *s, const struct wlr_box *box) {
	pixman_region32_t r;
	pixman_region32_init_rect(&r, box->x, box->y, box->width, box->height);
	damage_layout_region(s, &r);
	pixman_region32_fini(&r);
}

struct find_surface {
	struct wlr_surface *target;
	int sx, sy;
	bool found;
};

static void find_surface_iter(struct wlr_surface *surface, int sx, int sy, void *data) {
	struct find_surface *f = data;
	if (surface == f->target) {
		f->sx = sx;
		f->sy = sy;
		f->found = true;
	}
}

/* Where a surface is drawn on the current workspace, in layout
 * coordinates. False if it isn't drawn. *view gets its window, if any. */
static bool surface_drawn_at(struct wz_server *s, struct wlr_surface *surface,
		double *x, double *y, struct wz_view **view) {
	struct find_surface f = { .target = surface };
	*view = NULL;
	struct wz_view *v;
	wl_list_for_each(v, &s->views, link) {
		if (v->mapped && v->ws == s->ws && !v->minimized) {
			view_for_each_surface(v, find_surface_iter, &f);
			if (f.found) {
				*view = v;
				*x = v->x + f.sx;
				*y = v->y + f.sy;
				return true;
			}
		}
	}
	struct wz_unmanaged *u;
	wl_list_for_each(u, &s->unmanaged, link) {
		if (u->mapped && u->ws == s->ws && u->xw->surface) {
			wlr_surface_for_each_surface(u->xw->surface, find_surface_iter, &f);
			if (f.found) {
				*x = u->xw->x + f.sx;
				*y = u->xw->y + f.sy;
				return true;
			}
		}
	}
	struct wz_output *o;
	wl_list_for_each(o, &s->outputs, link) {
		for (int i = 0; i < 4; i++) {
			struct wz_layer *l;
			wl_list_for_each(l, &o->layers[i], link) {
				if (l->mapped) {
					wlr_layer_surface_v1_for_each_surface(l->ls, find_surface_iter, &f);
					if (f.found) {
						*x = l->x + f.sx;
						*y = l->y + f.sy;
						return true;
					}
				}
			}
		}
	}
	return false;
}

void damage_surface_commit(struct wz_server *s, struct wlr_surface *surface) {
	if (!render_is_plain(s)) {
		server_damage(s); /* moving, scaled or on a cube face: redraw it all */
		return;
	}
	double x, y;
	struct wz_view *v;
	if (!surface_drawn_at(s, surface, &x, &y, &v)) {
		return; /* not on screen */
	}
	if (v && surface == view_surface(v)) {
		/* a new size moves the title bar, border and shadow too */
		if (surface->current.width != v->damage_w ||
				surface->current.height != v->damage_h) {
			v->damage_w = surface->current.width;
			v->damage_h = surface->current.height;
			server_damage(s);
			return;
		}
	}
	pixman_region32_t r;
	pixman_region32_init(&r);
	wlr_surface_get_effective_damage(surface, &r);
	/* positions can be fractional and textures are filtered: cover the
	 * pixels around it too */
	pixman_region32_translate(&r, (int)floor(x), (int)floor(y));
	wlr_region_expand(&r, &r, 2);
	damage_layout_region(s, &r);
	pixman_region32_fini(&r);
	/* frame callbacks are answered even when nothing visible changed */
	server_schedule_frame(s);
}

struct wz_output *output_at(struct wz_server *s, double lx, double ly) {
	struct wlr_output *wo = wlr_output_layout_output_at(s->output_layout, lx, ly);
	if (!wo) {
		wo = wlr_output_layout_get_center_output(s->output_layout);
	}
	return wo ? wo->data : NULL;
}

/* ---------------------------------------------------- view abstraction
 * A view is either an xdg-shell toplevel or a managed X11 window. These
 * helpers hide the difference from the rest of the compositor. */

struct wlr_surface *view_surface(struct wz_view *v) {
	return v->xdg ? v->xdg->base->surface : v->xw->surface;
}

int view_width(struct wz_view *v) {
	struct wlr_surface *s = view_surface(v);
	return s ? s->current.width : 0;
}

int view_height(struct wz_view *v) {
	struct wlr_surface *s = view_surface(v);
	return s ? s->current.height : 0;
}

/* The visible window box (without CSD shadows), relative to the surface. */
struct wlr_box view_local_geo(struct wz_view *v) {
	struct wlr_box g = { 0 };
	if (v->xdg) {
		g = v->xdg->base->geometry;
	}
	if (g.width <= 0 || g.height <= 0) {
		g = (struct wlr_box){ 0, 0, view_width(v), view_height(v) };
	}
	return g;
}

void view_for_each_surface(struct wz_view *v, wlr_surface_iterator_func_t it,
		void *data) {
	if (v->xdg) {
		wlr_xdg_surface_for_each_surface(v->xdg->base, it, data);
	} else if (v->xw->surface) {
		wlr_surface_for_each_surface(v->xw->surface, it, data);
	}
}

static struct wlr_surface *view_surface_at(struct wz_view *v, double sx, double sy,
		double *out_x, double *out_y) {
	if (v->xdg) {
		return wlr_xdg_surface_surface_at(v->xdg->base, sx, sy, out_x, out_y);
	}
	return v->xw->surface ?
		wlr_surface_surface_at(v->xw->surface, sx, sy, out_x, out_y) : NULL;
}

/* Asks the client for a new size of its visible box. X11 windows also need
 * to know where they are, so call this after changing v->x / v->y. */
static void view_configure(struct wz_view *v, int w, int h) {
	if (v->xdg) {
		wlr_xdg_toplevel_set_size(v->xdg, w, h);
	} else {
		wlr_xwayland_surface_configure(v->xw, v->x, v->y, w, h);
	}
}

/* Tells an X11 window where it now is (X clients place their menus with it). */
static void view_sync_position(struct wz_view *v) {
	if (v->xw && v->xw->surface) {
		wlr_xwayland_surface_configure(v->xw, v->x, v->y,
			v->xw->width, v->xw->height);
	}
}

static void view_set_activated(struct wz_view *v, bool on) {
	server_damage(v->server); /* the title bar changes colour */
	if (v->xdg) {
		wlr_xdg_toplevel_set_activated(v->xdg, on);
	} else {
		wlr_xwayland_surface_activate(v->xw, on);
		if (on) {
			wlr_xwayland_surface_restack(v->xw, NULL, XCB_STACK_MODE_ABOVE);
		}
	}
}

void view_close(struct wz_view *v) {
	if (v->xdg) {
		wlr_xdg_toplevel_send_close(v->xdg);
	} else {
		wlr_xwayland_surface_close(v->xw);
	}
}

static void view_set_maximized_state(struct wz_view *v, bool on) {
	if (v->xdg) {
		wlr_xdg_toplevel_set_maximized(v->xdg, on);
	} else {
		wlr_xwayland_surface_set_maximized(v->xw, on, on);
	}
}

static void view_set_fullscreen_state(struct wz_view *v, bool on) {
	if (v->xdg) {
		wlr_xdg_toplevel_set_fullscreen(v->xdg, on);
	} else {
		wlr_xwayland_surface_set_fullscreen(v->xw, on);
	}
}

struct wz_view *view_from_surface(struct wlr_surface *surface) {
	if (!surface) {
		return NULL;
	}
	struct wlr_xdg_toplevel *t = wlr_xdg_toplevel_try_from_wlr_surface(surface);
	if (t) {
		return t->base->data;
	}
	struct wlr_xwayland_surface *x = wlr_xwayland_surface_try_from_wlr_surface(surface);
	return x && !x->override_redirect ? x->data : NULL;
}

void spawn(const char *cmd) {
	if (!cmd || !*cmd) {
		return;
	}
	pid_t pid = fork();
	if (pid == 0) {
		setsid();
		/* double fork so children are reparented and never become zombies */
		if (fork() == 0) {
			execl("/bin/sh", "/bin/sh", "-c", cmd, (char *)NULL);
			_exit(127);
		}
		_exit(0);
	} else if (pid > 0) {
		waitpid(pid, NULL, 0);
	}
}

/* The window's frame in layout coords: its visible box (without CSD
 * shadows) plus the server-side title bar and border, if it has them. */
struct wlr_box view_geo(struct wz_view *v) {
	struct wlr_box g = view_local_geo(v);
	struct wz_deco_ext e = view_deco_ext(v);
	g.x += v->x - e.left;
	g.y += v->y - e.top;
	g.width += e.left + e.right;
	g.height += e.top + e.bottom;
	return g;
}

/* Puts the window's frame at f: moves it there and asks the client for
 * the content size that fills it. Set maximized/fullscreen first, they
 * change the decoration. */
static void view_set_frame(struct wz_view *v, struct wlr_box f) {
	struct wz_deco_ext e = view_deco_ext(v);
	struct wlr_box local = view_local_geo(v);
	v->x = f.x + e.left - local.x;
	v->y = f.y + e.top - local.y;
	int w = f.width - e.left - e.right, h = f.height - e.top - e.bottom;
	view_configure(v, w > 1 ? w : 1, h > 1 ? h : 1);
}

/* Mapped, not minimized, and on workspace ws. */
bool view_visible(struct wz_view *v, int ws) {
	return v->mapped && !v->minimized && v->ws == ws;
}

struct wz_view *top_view(struct wz_server *s) {
	struct wz_view *v;
	wl_list_for_each(v, &s->views, link) {
		if (view_visible(v, s->ws)) {
			return v;
		}
	}
	return NULL;
}

struct wz_view *focused_view(struct wz_server *s) {
	return view_from_surface(s->seat->keyboard_state.focused_surface);
}

void keyboard_enter(struct wz_server *s, struct wlr_surface *surface) {
	/* while locked only the lock screen may have the keyboard */
	if (s->locked && surface &&
			!wlr_session_lock_surface_v1_try_from_wlr_surface(surface)) {
		return;
	}
	struct wlr_keyboard *kb = wlr_seat_get_keyboard(s->seat);
	if (!surface) {
		wlr_seat_keyboard_notify_clear_focus(s->seat);
	} else if (kb) {
		wlr_seat_keyboard_notify_enter(s->seat, surface, kb->keycodes,
			kb->num_keycodes, &kb->modifiers);
	} else {
		wlr_seat_keyboard_notify_enter(s->seat, surface, NULL, 0, NULL);
	}
}

void view_focus(struct wz_view *v) {
	struct wz_server *s = v ? v->server : NULL;
	if (!v) {
		return;
	}
	if (s->focused_layer) {
		/* an exclusive layer surface (launcher, lock) keeps the keyboard */
		s->focused_layer = s->focused_layer->mapped ? s->focused_layer : NULL;
	}
	struct wz_view *prev = focused_view(s);
	if (prev && prev != v) {
		view_set_activated(prev, false);
	}
	wl_list_remove(&v->link);
	wl_list_insert(&s->views, &v->link);
	view_set_activated(v, true);
	if (!s->focused_layer) {
		keyboard_enter(s, view_surface(v));
	}
	if (prev && prev != v) {
		toplevel_update_state(prev);
	}
	toplevel_update_state(v);
	server_damage(s);
}

void focus_top(struct wz_server *s) {
	struct wz_view *v = top_view(s);
	if (v) {
		view_focus(v);
	} else if (!s->focused_layer) {
		struct wz_view *prev = focused_view(s);
		keyboard_enter(s, NULL);
		if (prev) {
			view_set_activated(prev, false);
			toplevel_update_state(prev);
		}
	}
}

/* ---------------------------------------------------------------- hit test */

static struct wz_layer *layer_at(struct wz_server *s, int layer, double lx, double ly,
		struct wlr_surface **surface, double *sx, double *sy) {
	struct wz_output *o;
	wl_list_for_each(o, &s->outputs, link) {
		struct wz_layer *l;
		wl_list_for_each(l, &o->layers[layer], link) {
			if (!l->mapped) {
				continue;
			}
			*surface = wlr_layer_surface_v1_surface_at(l->ls, lx - l->x, ly - l->y,
				sx, sy);
			if (*surface) {
				return l;
			}
		}
	}
	return NULL;
}

/* Maps a point on screen back to where it would be on the undeformed
 * window, undoing the open animation and the wobbly mesh, so clicks land
 * where the window is drawn. (Screen zoom is centred on the cursor, so the
 * point under the cursor is the same with or without it.) */
static void view_unproject(struct wz_view *v, double lx, double ly, double *ox,
		double *oy) {
	int w = view_width(v), h = view_height(v);
	double sc = view_open_scale(v);
	if (sc < 0.999 && sc > 0.05) {
		double cx = v->x + w / 2.0, cy = v->y + h / 2.0;
		lx = cx + (lx - cx) / sc;
		ly = cy + (ly - cy) / sc;
	}
	double u, t;
	if (v->wob.active && w > 0 && h > 0 && wobbly_invert(&v->wob, lx, ly, &u, &t)) {
		lx = v->x + u * w;
		ly = v->y + t * h;
	}
	*ox = lx;
	*oy = ly;
}

static struct wz_view *view_at(struct wz_server *s, double lx, double ly,
		struct wlr_surface **surface, double *sx, double *sy) {
	s->hit_part = DECO_NONE;
	s->hit_edges = 0;
	struct wz_view *v;
	wl_list_for_each(v, &s->views, link) {
		if (!view_visible(v, s->ws)) {
			continue;
		}
		double ux, uy;
		view_unproject(v, lx, ly, &ux, &uy);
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

/* ---------------------------------------------------------------- modes */

static bool overview_active(struct wz_server *s) {
	return s->expo_target > 0 || s->scale_target > 0;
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
	s->ws = ((int)lround(snapped / step) % s->num_ws + s->num_ws) % s->num_ws;
	s->cursor_mode = CUR_PASSTHROUGH;
	focus_top(s);
	server_damage(s);
}

/* Drops any grab, drag or overview (e.g. when the screen locks). */
void cancel_modes(struct wz_server *s) {
	switch (s->cursor_mode) {
	case CUR_MOVE:
		if (s->grabbed) {
			wobbly_release(&s->grabbed->wob);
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
	s->expo_target = s->scale_target = 0;
	s->zoom_target = 1;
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
	struct wz_ghost *g;
	wl_list_for_each(g, &s->ghosts, link) {
		g->ws = g->ws < n ? g->ws : n - 1;
	}
	struct wz_unmanaged *u;
	wl_list_for_each(u, &s->unmanaged, link) {
		u->ws = u->ws < n ? u->ws : n - 1;
	}
	s->ws = s->ws < n ? s->ws : n - 1;
	s->cube_angle = s->cube_angle_target = s->ws * ws_step(s);
	s->cube_zoom = 0;
	s->expo_hover = -1;
	session_workspaces_changed(s);
	focus_top(s);
	server_damage(s);
}

void wz_expo_toggle(struct wz_server *s) {
	s->scale_target = 0;
	s->expo_target = s->expo_target > 0 ? 0 : 1;
	s->expo_hover = s->ws;
	if (s->expo_target > 0) {
		wlr_seat_pointer_clear_focus(s->seat);
	}
	server_damage(s);
}

void wz_scale_toggle(struct wz_server *s) {
	if (s->expo_target > 0) {
		return;
	}
	if (s->scale_target > 0) {
		s->scale_target = 0;
	} else if (top_view(s)) {
		scale_layout(s);
		s->scale_target = 1;
		s->scale_hover = NULL;
		wlr_seat_pointer_clear_focus(s->seat);
	}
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
	if (!s->cfg.fx.cube) {
		s->cube_angle = s->cube_angle_target; /* switch without the animation */
	}
	s->ws = ws;
	s->scale_target = 0;
	if (carry) {
		view_focus(carry);
	} else {
		focus_top(s);
	}
	server_damage(s);
}

static void workspace_jump(struct wz_server *s, int ws) {
	/* change workspace without the cube (used by expo) */
	s->ws = ws;
	s->cube_angle = s->cube_angle_target = ws * ws_step(s);
	focus_top(s);
	server_damage(s);
}

void view_toggle_maximize(struct wz_view *v) {
	struct wz_output *o = output_at(v->server, v->x + view_width(v) / 2.0,
		v->y + view_height(v) / 2.0);
	if (!o || v->fullscreen) {
		return;
	}
	struct wlr_box geo = view_geo(v);
	if (v->server->cfg.fx.wobbly) {
		wobbly_start(&v->wob, v->x, v->y, view_width(v), view_height(v));
	}
	if (v->maximized) {
		v->maximized = false;
		view_set_frame(v, v->saved);
	} else {
		v->saved = geo;
		v->maximized = true;
		view_set_frame(v, o->usable);
	}
	view_set_maximized_state(v, v->maximized);
	toplevel_update_state(v);
	server_damage(v->server);
}

void view_set_fullscreen(struct wz_view *v, bool fs) {
	struct wz_output *o = output_at(v->server, v->x + view_width(v) / 2.0,
		v->y + view_height(v) / 2.0);
	if (!o || v->fullscreen == fs) {
		if (v->xdg) {
			wlr_xdg_surface_schedule_configure(v->xdg->base);
		}
		return;
	}
	if (fs) {
		if (!v->maximized) {
			v->saved = view_geo(v);
		}
		v->fullscreen = true;
		view_set_frame(v, o->box);
	} else {
		v->fullscreen = false;
		view_set_frame(v, v->maximized ? o->usable : v->saved);
	}
	view_set_fullscreen_state(v, fs);
	toplevel_update_state(v);
	server_damage(v->server);
}

/* Hands the window's last frame to a ghost that fades out (close and
 * minimize animations). */
static void make_ghost(struct wz_view *v, bool keep_snapshot) {
	if (!v->snapshot) {
		return;
	}
	struct wz_ghost *g = calloc(1, sizeof(*g));
	g->buffer = keep_snapshot ? wlr_buffer_lock(v->snapshot) : v->snapshot;
	g->ws = v->ws;
	g->x = v->x;
	g->y = v->y;
	g->w = v->snap_w;
	g->h = v->snap_h;
	g->opacity = v->opacity;
	g->wob = v->wob;
	g->wob.grabbed = -1;
	struct wz_deco_ext e = view_deco_ext(v);
	if (e.top && v->deco_tex) {
		struct wlr_box geo = view_local_geo(v);
		g->deco_box = (struct wlr_box){ geo.x - e.left, geo.y - e.top,
			geo.width + e.left + e.right, e.top };
		g->deco_tex = deco_take_texture(v);
	}
	if (!v->server->cfg.fx.open_close) {
		g->t = 1; /* no animation: gone on the next frame */
	}
	wl_list_insert(&v->server->ghosts, &g->link);
	if (!keep_snapshot) {
		v->snapshot = NULL;
	}
}

void view_set_minimized(struct wz_view *v, bool on) {
	struct wz_server *s = v->server;
	if (!v->mapped || v->minimized == on || (on && s->locked)) {
		toplevel_update_state(v);
		return;
	}
	if (on) {
		if (s->grabbed == v) {
			s->grabbed = NULL;
			s->cursor_mode = CUR_PASSTHROUGH;
		}
		make_ghost(v, true);
		v->wob.active = false;
		v->minimized = true;
		if (s->scale_hover == v) {
			s->scale_hover = NULL;
		}
		if (focused_view(s) == v) {
			view_set_activated(v, false);
			focus_top(s);
		}
	} else {
		v->minimized = false;
		v->open_t = 0; /* replay the open animation */
	}
	if (v->xw) {
		wlr_xwayland_surface_set_minimized(v->xw, on);
	}
	toplevel_update_state(v);
	server_damage(s);
}

/* Brings a window to the user: restores it, switches to its workspace and
 * focuses it (taskbar clicks, xdg-activation, Alt+Tab, scale). */
void view_activate(struct wz_view *v) {
	struct wz_server *s = v->server;
	if (!v->mapped || s->locked) {
		return;
	}
	if (v->minimized) {
		view_set_minimized(v, false);
	}
	if (v->ws != s->ws) {
		workspace_switch(s, v->ws, NULL);
	}
	view_focus(v);
}

/* Keeps the top edge (where a title bar is) on screen, and at least a
 * strip of the window reachable horizontally. */
void view_clamp(struct wz_view *v) {
	struct wz_server *s = v->server;
	if (v->maximized || v->fullscreen) {
		return;
	}
	struct wlr_box g = view_geo(v);
	double tx = g.x + g.width / 2.0, ty = g.y + 8;
	if (!wlr_output_layout_output_at(s->output_layout, tx, ty)) {
		wlr_output_layout_closest_point(s->output_layout, NULL, tx, ty, &tx, &ty);
	}
	struct wz_output *o = output_at(s, tx, ty);
	if (!o) {
		return;
	}
	struct wlr_box u = o->usable;
	const int keep_x = 64, keep_y = 32;
	double dx = 0, dy = 0;
	if (g.y < u.y) {
		dy = u.y - g.y;
	} else if (g.y > u.y + u.height - keep_y) {
		dy = u.y + u.height - keep_y - g.y;
	}
	if (g.x + g.width < u.x + keep_x) {
		dx = u.x + keep_x - g.x - g.width;
	} else if (g.x > u.x + u.width - keep_x) {
		dx = u.x + u.width - keep_x - g.x;
	}
	if (dx != 0 || dy != 0) {
		v->x += dx;
		v->y += dy;
		view_sync_position(v);
		server_damage(s);
	}
}

/* Puts the window's frame at (x, y). */
void view_move(struct wz_view *v, double x, double y) {
	struct wlr_box g = view_geo(v);
	v->x += x - g.x;
	v->y += y - g.y;
	view_sync_position(v);
	server_damage(v->server);
}

/* After outputs change size, scale or position (or panels change the usable
 * area): keep maximized and fullscreen windows filling their output, and
 * everything else reachable. */
void views_fit_outputs(struct wz_server *s) {
	struct wz_view *v;
	wl_list_for_each(v, &s->views, link) {
		if (!v->mapped || v == s->grabbed) {
			continue;
		}
		struct wlr_box g = view_geo(v);
		struct wz_output *o = output_at(s, g.x + g.width / 2.0, g.y + g.height / 2.0);
		if (!o || wlr_box_empty(&o->box)) {
			continue;
		}
		if ((v->fullscreen && !wlr_box_equal(&g, &o->box)) ||
				(v->maximized && !wlr_box_equal(&g, &o->usable))) {
			view_evacuate(v, o, 0, 0);
		} else {
			view_clamp(v);
		}
	}
}

/* Moves a window to another output (its own output went away). */
void view_evacuate(struct wz_view *v, struct wz_output *dest, double dx, double dy) {
	v->x += dx;
	v->y += dy;
	v->saved.x += dx;
	v->saved.y += dy;
	if (v->fullscreen) {
		view_set_frame(v, dest->box);
	} else if (v->maximized) {
		view_set_frame(v, dest->usable);
	} else {
		view_clamp(v);
	}
	view_sync_position(v);
}

/* ---------------------------------------------------------------- keyboard */

static void cycle_windows(struct wz_server *s) {
	/* bring the bottom-most window of this workspace to the top */
	struct wz_view *v, *last = NULL;
	wl_list_for_each(v, &s->views, link) {
		if (v->mapped && v->ws == s->ws) {
			last = v;
		}
	}
	if (last) {
		view_activate(last); /* minimized windows take part and are restored */
	}
}

/* Keys that are not configurable: VT switching (works even on the lock
 * screen), Escape to leave an overview, and Ctrl+Alt+Backspace to quit. */
bool wz_fixed_key(struct wz_server *s, xkb_keysym_t sym, uint32_t mods) {
	bool ctrl = mods & WLR_MODIFIER_CTRL, alt = mods & WLR_MODIFIER_ALT;
	if (sym >= XKB_KEY_XF86Switch_VT_1 && sym <= XKB_KEY_XF86Switch_VT_12) {
		if (s->session) {
			wlr_session_change_vt(s->session, sym - XKB_KEY_XF86Switch_VT_1 + 1);
		}
		return true;
	}
	if (ctrl && alt && sym == XKB_KEY_BackSpace) {
		wl_display_terminate(s->display);
		return true;
	}
	if (s->locked) {
		return false;
	}
	if (sym == XKB_KEY_Escape && overview_active(s)) {
		s->expo_target = s->scale_target = 0;
		server_damage(s);
		return true;
	}
	return false;
}

/* Goes one face left or right, always turning the cube that way (even
 * across the wrap-around), optionally carrying the focused window. */
void workspace_rotate(struct wz_server *s, int d, bool carry_focused) {
	struct wz_view *carry = carry_focused ? focused_view(s) : NULL;
	int n = s->num_ws;
	s->cube_angle_target += d * ws_step(s);
	if (!s->cfg.fx.cube) {
		s->cube_angle = s->cube_angle_target;
	}
	s->ws = ((s->ws + d) % n + n) % n;
	if (carry) {
		carry->ws = s->ws;
		view_focus(carry);
	} else {
		focus_top(s);
	}
	s->scale_target = 0;
	server_damage(s);
}

/* Runs what a key binding (or the control socket) asks for. */
void wz_run_action(struct wz_server *s, const struct wz_binding *b) {
	struct wz_view *f = focused_view(s);
	switch (b->action) {
	case ACT_NONE:
		break;
	case ACT_EXEC:
		spawn(b->cmd);
		break;
	case ACT_TERMINAL:
		spawn(s->cfg.terminal);
		break;
	case ACT_LAUNCHER:
		spawn(s->cfg.launcher);
		break;
	case ACT_CLOSE:
		if (f) {
			view_close(f);
		}
		break;
	case ACT_MAXIMIZE:
		if (f) {
			view_toggle_maximize(f);
		}
		break;
	case ACT_FULLSCREEN:
		if (f) {
			view_set_fullscreen(f, !f->fullscreen);
		}
		break;
	case ACT_MINIMIZE:
		if (f) {
			view_set_minimized(f, true);
		}
		break;
	case ACT_EXPO:
		wz_expo_toggle(s);
		break;
	case ACT_SCALE:
		wz_scale_toggle(s);
		break;
	case ACT_CYCLE:
		cycle_windows(s);
		break;
	case ACT_WORKSPACE:
	case ACT_MOVE_TO_WORKSPACE: {
		bool carry = b->action == ACT_MOVE_TO_WORKSPACE;
		if (b->arg == WS_PREV || b->arg == WS_NEXT) {
			workspace_rotate(s, b->arg == WS_PREV ? -1 : 1, carry);
		} else if (b->arg >= 0 && b->arg < s->num_ws) {
			workspace_switch(s, b->arg, carry ? f : NULL);
		}
		break;
	}
	case ACT_ZOOM_IN:
	case ACT_ZOOM_OUT:
		s->zoom_target = clampd(s->zoom_target *
			(b->action == ACT_ZOOM_IN ? 1.25 : 0.8), 1, 16);
		if (s->zoom_target < 1.05) {
			s->zoom_target = 1;
		}
		server_damage(s);
		break;
	case ACT_RELOAD:
		config_reload(s);
		break;
	case ACT_HUD:
		hud_toggle(s, -1);
		break;
	case ACT_QUIT:
		wl_display_terminate(s->display);
		break;
	}
}

/* ---------------------------------------------------------------- pointer */

/* Grabs the window for moving at the cursor's spot on it. */
static void move_grab(struct wz_server *s, struct wz_view *v) {
	s->grab_x = s->cursor->x - v->x;
	s->grab_y = s->cursor->y - v->y;
	if (s->cfg.fx.wobbly) {
		wobbly_grab(&v->wob, v->x, v->y, view_width(v), view_height(v),
			s->cursor->x, s->cursor->y);
	}
	/* keep the pinned point where it is relative to the cursor */
	s->drag_start_x = v->wob.pin_x - s->cursor->x;
	s->drag_start_y = v->wob.pin_y - s->cursor->y;
}

static void begin_interactive(struct wz_view *v, enum wz_cursor_mode mode,
		uint32_t edges) {
	struct wz_server *s = v->server;
	if (overview_active(s) || v->fullscreen || s->locked ||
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

static void end_interactive(struct wz_server *s) {
	s->unmaximize_pending = false;
	if (s->grabbed && s->cursor_mode == CUR_MOVE) {
		wobbly_release(&s->grabbed->wob);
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
static void deco_hover(struct wz_server *s, struct wz_view *v, enum wz_deco_part part,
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
		wobbly_set_pin(&v->wob, cx + s->drag_start_x, cy + s->drag_start_y);
		view_sync_position(v);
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
	case CUR_EXPO_CLICK:
		if (fabs(cx - s->drag_start_x) + fabs(cy - s->drag_start_y) > 6 && s->grabbed) {
			s->cursor_mode = CUR_EXPO_DRAG;
		}
		/* fall through */
	case CUR_EXPO_DRAG: {
		struct wz_output *o = output_at(s, cx, cy);
		double wx, wy;
		int ws = o ? expo_ws_at(s, o, cx, cy, &wx, &wy) : -1;
		s->expo_hover = ws;
		if (s->cursor_mode == CUR_EXPO_DRAG && ws >= 0) {
			s->grabbed->ws = ws;
			s->grabbed->x = wx - s->grab_x;
			s->grabbed->y = wy - s->grab_y;
			view_sync_position(s->grabbed);
		}
		server_damage(s);
		return;
	}
	case CUR_PASSTHROUGH:
		break;
	}

	if (s->expo_target > 0 && !s->locked) {
		struct wz_output *o = output_at(s, cx, cy);
		int h = o ? expo_ws_at(s, o, cx, cy, NULL, NULL) : -1;
		if (h != s->expo_hover) {
			s->expo_hover = h;
			server_damage(s);
		}
		wlr_cursor_set_xcursor(s->cursor, s->cursor_mgr, "default");
		return;
	}
	if (s->scale_target > 0 && !s->locked) {
		struct wz_view *h = scale_view_at(s, cx, cy);
		if (h != s->scale_hover) {
			s->scale_hover = h;
			server_damage(s);
		}
		wlr_cursor_set_xcursor(s->cursor, s->cursor_mgr, "default");
		return;
	}
	if (s->zoom > 1.0001) {
		server_damage(s); /* zoom follows the pointer */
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

static void software_cursor_damage(struct wz_server *s) {
	if (s->zoom > 1.0001) {
		server_damage(s); /* the zoomed view follows the pointer */
	}
	/* wlroots damages under software cursors itself */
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
	wlr_cursor_move(s->cursor, dev, dx, dy);
	software_cursor_damage(s);
	process_motion(s, time);
}

static void cursor_motion(struct wl_listener *listener, void *data) {
	struct wz_server *s = wl_container_of(listener, s, cursor_motion);
	struct wlr_pointer_motion_event *e = data;
	pointer_moved(s, &e->pointer->base, e->time_msec, e->delta_x, e->delta_y,
		e->unaccel_dx, e->unaccel_dy);
}

static void cursor_motion_absolute(struct wl_listener *listener, void *data) {
	struct wz_server *s = wl_container_of(listener, s, cursor_motion_absolute);
	struct wlr_pointer_motion_absolute_event *e = data;
	double lx, ly;
	wlr_cursor_absolute_to_layout_coords(s->cursor, &e->pointer->base, e->x, e->y,
		&lx, &ly);
	double dx = lx - s->cursor->x, dy = ly - s->cursor->y;
	pointer_moved(s, &e->pointer->base, e->time_msec, dx, dy, dx, dy);
}

static void cursor_button(struct wl_listener *listener, void *data) {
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
		case CUR_EXPO_CLICK:
		case CUR_EXPO_DRAG: {
			struct wz_output *o = output_at(s, cx, cy);
			int ws = o ? expo_ws_at(s, o, cx, cy, NULL, NULL) : -1;
			bool dragged = s->cursor_mode == CUR_EXPO_DRAG;
			struct wz_view *v = s->grabbed;
			s->grabbed = NULL;
			s->cursor_mode = CUR_PASSTHROUGH;
			if (!dragged && ws >= 0) {
				workspace_jump(s, ws);
				s->expo_target = 0;
			} else if (dragged && v) {
				view_focus(v);
			}
			server_damage(s);
			return;
		}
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
	if (s->expo_target > 0) {
		struct wz_output *o = output_at(s, cx, cy);
		double wx, wy;
		int ws = o ? expo_ws_at(s, o, cx, cy, &wx, &wy) : -1;
		s->cursor_mode = CUR_EXPO_CLICK;
		s->drag_start_x = cx;
		s->drag_start_y = cy;
		s->grabbed = NULL;
		if (ws >= 0) {
			struct wz_view *v;
			wl_list_for_each(v, &s->views, link) {
				if (view_visible(v, ws)) {
					struct wlr_box g = view_geo(v);
					if (wlr_box_contains_point(&g, wx, wy)) {
						s->grabbed = v;
						s->grab_x = wx - v->x;
						s->grab_y = wy - v->y;
						break;
					}
				}
			}
		}
		return;
	}
	if (s->scale_target > 0) {
		struct wz_view *v = scale_view_at(s, cx, cy);
		s->scale_target = 0;
		if (v) {
			view_activate(v);
		}
		server_damage(s);
		return;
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

static void cursor_axis(struct wl_listener *listener, void *data) {
	struct wz_server *s = wl_container_of(listener, s, cursor_axis);
	struct wlr_pointer_axis_event *e = data;
	struct wlr_keyboard *kb = wlr_seat_get_keyboard(s->seat);
	uint32_t mods = kb ? wlr_keyboard_get_modifiers(kb) : 0;
	input_notify_activity(s);
	if ((mods & WLR_MODIFIER_LOGO) && e->orientation == WL_POINTER_AXIS_VERTICAL_SCROLL &&
			!s->locked && !input_shortcuts_inhibited(s)) {
		double step = e->delta < 0 ? 1 : -1;
		if (mods & WLR_MODIFIER_SHIFT) {
			double sx, sy;
			struct wz_view *v;
			struct wz_layer *l;
			surface_at(s, s->cursor->x, s->cursor->y, &sx, &sy, &v, &l);
			if (v) {
				v->opacity = clampd(v->opacity + 0.05 * step, 0.15, 1);
				server_damage(s);
			}
		} else {
			s->zoom_target = clampd(s->zoom_target * (step > 0 ? 1.25 : 0.8), 1, 16);
			if (s->zoom_target < 1.05) {
				s->zoom_target = 1;
			}
		}
		server_damage(s);
		return;
	}
	if (overview_active(s) && !s->locked) {
		return;
	}
	wlr_seat_pointer_notify_axis(s->seat, e->time_msec, e->orientation, e->delta,
		e->delta_discrete, e->source, e->relative_direction);
}

static void cursor_frame(struct wl_listener *listener, void *data) {
	struct wz_server *s = wl_container_of(listener, s, cursor_frame);
	wlr_seat_pointer_notify_frame(s->seat);
}

static void seat_request_cursor(struct wl_listener *listener, void *data) {
	struct wz_server *s = wl_container_of(listener, s, request_cursor);
	struct wlr_seat_pointer_request_set_cursor_event *e = data;
	if (s->seat->pointer_state.focused_client == e->seat_client) {
		wlr_cursor_set_surface(s->cursor, e->surface, e->hotspot_x, e->hotspot_y);
	}
}

static void request_cursor_shape(struct wl_listener *listener, void *data) {
	struct wz_server *s = wl_container_of(listener, s, request_cursor_shape);
	struct wlr_cursor_shape_manager_v1_request_set_shape_event *e = data;
	if (s->seat->pointer_state.focused_client == e->seat_client) {
		wlr_cursor_set_xcursor(s->cursor, s->cursor_mgr,
			wlr_cursor_shape_v1_name(e->shape));
	}
}

static void seat_request_set_selection(struct wl_listener *listener, void *data) {
	struct wz_server *s = wl_container_of(listener, s, request_set_selection);
	struct wlr_seat_request_set_selection_event *e = data;
	wlr_seat_set_selection(s->seat, e->source, e->serial);
}

static void seat_request_set_primary_selection(struct wl_listener *listener, void *data) {
	struct wz_server *s = wl_container_of(listener, s, request_set_primary_selection);
	struct wlr_seat_request_set_primary_selection_event *e = data;
	wlr_seat_set_primary_selection(s->seat, e->source, e->serial);
}

/* ------------------------------------------------------------ layer shell */

void arrange_layers(struct wz_output *o) {
	struct wlr_box full = o->box, usable = o->box;
	/* exclusive surfaces first so they shrink the usable area */
	for (int pass = 0; pass < 2; pass++) {
		for (int i = 3; i >= 0; i--) {
			struct wz_layer *l;
			wl_list_for_each(l, &o->layers[i], link) {
				struct wlr_layer_surface_v1 *ls = l->ls;
				if (!ls->initialized) {
					continue;
				}
				struct wlr_layer_surface_v1_state *st = &ls->current;
				bool exclusive = st->exclusive_zone > 0;
				if (exclusive != (pass == 0)) {
					continue;
				}
				struct wlr_box b = st->exclusive_zone == -1 ? full : usable;
				uint32_t a = st->anchor;
				int w = st->desired_width, h = st->desired_height;
				const uint32_t lr = ZWLR_LAYER_SURFACE_V1_ANCHOR_LEFT |
					ZWLR_LAYER_SURFACE_V1_ANCHOR_RIGHT;
				const uint32_t tb = ZWLR_LAYER_SURFACE_V1_ANCHOR_TOP |
					ZWLR_LAYER_SURFACE_V1_ANCHOR_BOTTOM;
				if (w == 0 && (a & lr) == lr) {
					w = b.width - st->margin.left - st->margin.right;
				}
				if (h == 0 && (a & tb) == tb) {
					h = b.height - st->margin.top - st->margin.bottom;
				}
				int x, y;
				if ((a & lr) == lr || !(a & lr)) {
					x = b.x + (b.width - w) / 2;
				} else if (a & ZWLR_LAYER_SURFACE_V1_ANCHOR_LEFT) {
					x = b.x + st->margin.left;
				} else {
					x = b.x + b.width - w - st->margin.right;
				}
				if ((a & tb) == tb || !(a & tb)) {
					y = b.y + (b.height - h) / 2;
				} else if (a & ZWLR_LAYER_SURFACE_V1_ANCHOR_TOP) {
					y = b.y + st->margin.top;
				} else {
					y = b.y + b.height - h - st->margin.bottom;
				}
				l->x = x;
				l->y = y;
				if (w > 0 && h > 0 && ((uint32_t)w != st->actual_width ||
						(uint32_t)h != st->actual_height || !ls->configured)) {
					wlr_layer_surface_v1_configure(ls, w, h);
				} else if (!ls->configured) {
					wlr_layer_surface_v1_configure(ls, w, h);
				}
				if (exclusive && l->mapped) {
					int z = st->exclusive_zone;
					switch (wlr_layer_surface_v1_get_exclusive_edge(ls)) {
					case WLR_EDGE_TOP:
						usable.y += z + st->margin.top;
						usable.height -= z + st->margin.top;
						break;
					case WLR_EDGE_BOTTOM:
						usable.height -= z + st->margin.bottom;
						break;
					case WLR_EDGE_LEFT:
						usable.x += z + st->margin.left;
						usable.width -= z + st->margin.left;
						break;
					case WLR_EDGE_RIGHT:
						usable.width -= z + st->margin.right;
						break;
					default:
						break;
					}
				}
			}
		}
	}
	bool changed = !wlr_box_equal(&usable, &o->usable);
	o->usable = usable;
	if (changed) {
		views_fit_outputs(o->server);
	}
	server_damage(o->server); /* layer surfaces may have moved */
}

static void layer_map(struct wl_listener *listener, void *data) {
	struct wz_layer *l = wl_container_of(listener, l, map);
	l->mapped = true;
	if (l->output) {
		arrange_layers(l->output);
	}
	if (l->ls->current.keyboard_interactive ==
			ZWLR_LAYER_SURFACE_V1_KEYBOARD_INTERACTIVITY_EXCLUSIVE ||
			(l->ls->current.keyboard_interactive &&
			l->ls->current.layer >= ZWLR_LAYER_SHELL_V1_LAYER_TOP)) {
		l->server->focused_layer = l;
		keyboard_enter(l->server, l->ls->surface);
	}
	server_damage(l->server);
}

static void layer_unmap(struct wl_listener *listener, void *data) {
	struct wz_layer *l = wl_container_of(listener, l, unmap);
	l->mapped = false;
	if (l->output) {
		arrange_layers(l->output);
	}
	if (l->server->focused_layer == l) {
		l->server->focused_layer = NULL;
		focus_top(l->server);
	}
	server_damage(l->server);
}

static void layer_commit(struct wl_listener *listener, void *data) {
	struct wz_layer *l = wl_container_of(listener, l, commit);
	if (!l->output) {
		return;
	}
	struct wlr_layer_surface_v1 *ls = l->ls;
	if (ls->initial_commit || ls->current.committed) {
		/* move to the right layer list if the layer changed */
		wl_list_remove(&l->link);
		wl_list_insert(&l->output->layers[ls->current.layer], &l->link);
		arrange_layers(l->output);
	}
}

static void layer_destroy(struct wl_listener *listener, void *data) {
	struct wz_layer *l = wl_container_of(listener, l, destroy);
	if (l->server->focused_layer == l) {
		l->server->focused_layer = NULL;
	}
	wl_list_remove(&l->link);
	wl_list_remove(&l->map.link);
	wl_list_remove(&l->unmap.link);
	wl_list_remove(&l->commit.link);
	wl_list_remove(&l->destroy.link);
	wl_list_remove(&l->new_popup.link);
	if (l->output) {
		arrange_layers(l->output);
	}
	free(l);
}

static void popup_commit(struct wl_listener *listener, void *data);
static void popup_destroy(struct wl_listener *listener, void *data);

static void track_popup(struct wlr_xdg_popup *xdg_popup) {
	struct wz_popup *p = calloc(1, sizeof(*p));
	p->xdg = xdg_popup;
	p->commit.notify = popup_commit;
	wl_signal_add(&xdg_popup->base->surface->events.commit, &p->commit);
	p->destroy.notify = popup_destroy;
	wl_signal_add(&xdg_popup->events.destroy, &p->destroy);
}

static void layer_new_popup(struct wl_listener *listener, void *data) {
	struct wz_layer *l = wl_container_of(listener, l, new_popup);
	struct wlr_xdg_popup *popup = data;
	popup->base->data = NULL;
	track_popup(popup);
	(void)l;
}

static void server_new_layer_surface(struct wl_listener *listener, void *data) {
	struct wz_server *s = wl_container_of(listener, s, new_layer_surface);
	struct wlr_layer_surface_v1 *ls = data;
	if (!ls->output) {
		struct wz_output *o = output_at(s, s->cursor->x, s->cursor->y);
		if (!o) {
			wlr_layer_surface_v1_destroy(ls);
			return;
		}
		ls->output = o->wlr_output;
	}
	struct wz_layer *l = calloc(1, sizeof(*l));
	l->server = s;
	l->ls = ls;
	l->output = ls->output->data;
	ls->data = l;
	wl_list_insert(&l->output->layers[ls->pending.layer], &l->link);

	l->map.notify = layer_map;
	wl_signal_add(&ls->surface->events.map, &l->map);
	l->unmap.notify = layer_unmap;
	wl_signal_add(&ls->surface->events.unmap, &l->unmap);
	l->commit.notify = layer_commit;
	wl_signal_add(&ls->surface->events.commit, &l->commit);
	l->destroy.notify = layer_destroy;
	wl_signal_add(&ls->events.destroy, &l->destroy);
	l->new_popup.notify = layer_new_popup;
	wl_signal_add(&ls->events.new_popup, &l->new_popup);
}

/* -------------------------------------------------------------- xdg shell */

/* Did the X11 client ask for a specific position? */
static bool xwayland_has_position(struct wlr_xwayland_surface *xw) {
	xcb_size_hints_t *h = xw->size_hints;
	if (!h) {
		return false;
	}
	return (h->flags & XCB_ICCCM_SIZE_HINT_US_POSITION) ||
		((h->flags & XCB_ICCCM_SIZE_HINT_P_POSITION) && (xw->x || xw->y));
}

static void place_new_view(struct wz_view *v) {
	struct wz_server *s = v->server;
	/* transient X11 windows (dialogs) go over the middle of their parent */
	if (v->xw && v->xw->parent && v->xw->parent->data &&
			!v->xw->parent->override_redirect) {
		struct wz_view *p = v->xw->parent->data;
		if (p->mapped) {
			v->x = p->x + (view_width(p) - view_width(v)) / 2;
			v->y = p->y + (view_height(p) - view_height(v)) / 2;
			return;
		}
	}
	struct wz_output *o = output_at(s, s->cursor->x, s->cursor->y);
	if (!o) {
		return;
	}
	struct wlr_box geo = view_geo(v);
	int w = geo.width, h = geo.height;
	/* centre, with a cascade offset per window already on screen */
	int n = 0;
	struct wz_view *it;
	wl_list_for_each(it, &s->views, link) {
		if (it != v && it->mapped && it->ws == s->ws) {
			n++;
		}
	}
	int off = (n % 6) * 32 - 80;
	double x = o->usable.x + (o->usable.width - w) / 2 + (n ? off : 0);
	double y = o->usable.y + (o->usable.height - h) / 2 + (n ? off : 0);
	view_move(v, fmax(x, o->usable.x), fmax(y, o->usable.y));
}

static void view_map(struct wl_listener *listener, void *data) {
	struct wz_view *v = wl_container_of(listener, v, map);
	struct wz_server *s = v->server;
	v->mapped = true;
	v->ws = s->ws;
	v->open_t = 0;
	v->opacity = 1;
	if (v->xw) {
		v->x = v->xw->x;
		v->y = v->xw->y;
	}
	if (!v->maximized && !v->fullscreen && !(v->xw && xwayland_has_position(v->xw))) {
		place_new_view(v);
	}
	view_clamp(v);
	view_sync_position(v);
	wl_list_insert(&s->views, &v->link);
	toplevel_map(v);
	if (!s->locked) {
		view_focus(v); /* while locked it waits behind the lock screen */
	}
	server_damage(s);
}

static void view_unmap(struct wl_listener *listener, void *data) {
	struct wz_view *v = wl_container_of(listener, v, unmap);
	struct wz_server *s = v->server;
	toplevel_unmap(v);
	if (s->grabbed == v) {
		s->grabbed = NULL;
		s->cursor_mode = CUR_PASSTHROUGH;
	}
	if (s->scale_hover == v) {
		s->scale_hover = NULL;
	}
	if (s->deco_hover == v || s->deco_pressed == v) {
		s->deco_hover = s->deco_pressed = NULL;
	}
	v->mapped = false;
	wl_list_remove(&v->link);
	wl_list_init(&v->link);

	/* hand the last frame to a ghost that fades out */
	if (!v->minimized) {
		make_ghost(v, false);
	}
	v->wob.active = false;
	v->maximized = v->fullscreen = v->minimized = false;
	focus_top(s);
	if (wl_list_empty(&s->views) || !top_view(s)) {
		s->scale_target = 0;
	} else if (s->scale_target > 0) {
		scale_layout(s);
	}
	server_damage(s);
}

static void view_commit(struct wl_listener *listener, void *data) {
	struct wz_view *v = wl_container_of(listener, v, commit);
	struct wlr_surface *surface = view_surface(v);
	if (v->xdg && v->xdg->base->initial_commit) {
		wlr_xdg_toplevel_set_wm_capabilities(v->xdg,
			WLR_XDG_TOPLEVEL_WM_CAPABILITIES_MAXIMIZE |
			WLR_XDG_TOPLEVEL_WM_CAPABILITIES_FULLSCREEN |
			WLR_XDG_TOPLEVEL_WM_CAPABILITIES_MINIMIZE);
		wlr_xdg_toplevel_set_size(v->xdg, 0, 0);
		decoration_view_initialized(v);
		return;
	}
	/* keep a reference to the latest buffer for the close animation */
	if (surface->buffer && &surface->buffer->base != v->snapshot) {
		if (v->snapshot) {
			wlr_buffer_unlock(v->snapshot);
		}
		v->snapshot = wlr_buffer_lock(&surface->buffer->base);
		v->snap_w = surface->current.width;
		v->snap_h = surface->current.height;
	}
	/* keep the opposite edge fixed while resizing from the top/left */
	struct wz_server *s = v->server;
	if (s->grabbed == v && s->cursor_mode == CUR_RESIZE) {
		struct wlr_box g = view_geo(v);
		if (s->resize_edges & WLR_EDGE_LEFT) {
			v->x += s->grab_box.x + s->grab_box.width - (g.x + g.width);
		}
		if (s->resize_edges & WLR_EDGE_TOP) {
			v->y += s->grab_box.y + s->grab_box.height - (g.y + g.height);
		}
		/* X11 clients place their menus from what they think their
		 * position is: keep it current while the left/top edge moves */
		if (v->xw && ((int)v->x != v->xw->x || (int)v->y != v->xw->y)) {
			view_sync_position(v);
		}
	}
}

static void view_destroy(struct wl_listener *listener, void *data) {
	struct wz_view *v = wl_container_of(listener, v, destroy);
	wl_list_remove(&v->map.link);
	wl_list_remove(&v->unmap.link);
	wl_list_remove(&v->commit.link);
	wl_list_remove(&v->destroy.link);
	wl_list_remove(&v->request_move.link);
	wl_list_remove(&v->request_resize.link);
	wl_list_remove(&v->request_maximize.link);
	wl_list_remove(&v->request_fullscreen.link);
	wl_list_remove(&v->request_minimize.link);
	wl_list_remove(&v->associate.link);
	wl_list_remove(&v->dissociate.link);
	wl_list_remove(&v->request_configure.link);
	wl_list_remove(&v->request_activate.link);
	wl_list_remove(&v->set_override_redirect.link);
	wl_list_remove(&v->link);
	if (v->xw) {
		v->xw->data = NULL;
	}
	if (v->snapshot) {
		wlr_buffer_unlock(v->snapshot);
	}
	deco_view_destroy(v);
	free(v);
}

static void view_request_move(struct wl_listener *listener, void *data) {
	struct wz_view *v = wl_container_of(listener, v, request_move);
	begin_interactive(v, CUR_MOVE, 0);
}

static void view_request_resize(struct wl_listener *listener, void *data) {
	struct wz_view *v = wl_container_of(listener, v, request_resize);
	struct wlr_xdg_toplevel_resize_event *e = data;
	begin_interactive(v, CUR_RESIZE, e->edges);
}

static void view_request_maximize(struct wl_listener *listener, void *data) {
	struct wz_view *v = wl_container_of(listener, v, request_maximize);
	if (!v->xdg->base->initialized) {
		return;
	}
	if (v->mapped && v->xdg->requested.maximized != v->maximized) {
		view_toggle_maximize(v);
	} else {
		wlr_xdg_surface_schedule_configure(v->xdg->base);
	}
}

static void view_request_fullscreen(struct wl_listener *listener, void *data) {
	struct wz_view *v = wl_container_of(listener, v, request_fullscreen);
	if (!v->xdg->base->initialized) {
		return;
	}
	if (v->mapped) {
		view_set_fullscreen(v, v->xdg->requested.fullscreen);
	} else {
		wlr_xdg_surface_schedule_configure(v->xdg->base);
	}
}

static void view_request_minimize(struct wl_listener *listener, void *data) {
	struct wz_view *v = wl_container_of(listener, v, request_minimize);
	if (v->mapped) {
		view_set_minimized(v, true);
	} else if (v->xdg->base->initialized) {
		wlr_xdg_surface_schedule_configure(v->xdg->base);
	}
}

static void server_new_xdg_toplevel(struct wl_listener *listener, void *data) {
	struct wz_server *s = wl_container_of(listener, s, new_xdg_toplevel);
	struct wlr_xdg_toplevel *xdg = data;
	struct wz_view *v = calloc(1, sizeof(*v));
	v->server = s;
	v->xdg = xdg;
	v->opacity = 1;
	v->wob.grabbed = -1;
	xdg->base->data = v;
	wl_list_init(&v->link);
	wl_list_init(&v->associate.link);
	wl_list_init(&v->dissociate.link);
	wl_list_init(&v->request_configure.link);
	wl_list_init(&v->request_activate.link);
	wl_list_init(&v->set_override_redirect.link);

	v->map.notify = view_map;
	wl_signal_add(&xdg->base->surface->events.map, &v->map);
	v->unmap.notify = view_unmap;
	wl_signal_add(&xdg->base->surface->events.unmap, &v->unmap);
	v->commit.notify = view_commit;
	wl_signal_add(&xdg->base->surface->events.commit, &v->commit);
	v->destroy.notify = view_destroy;
	wl_signal_add(&xdg->events.destroy, &v->destroy);
	v->request_move.notify = view_request_move;
	wl_signal_add(&xdg->events.request_move, &v->request_move);
	v->request_resize.notify = view_request_resize;
	wl_signal_add(&xdg->events.request_resize, &v->request_resize);
	v->request_maximize.notify = view_request_maximize;
	wl_signal_add(&xdg->events.request_maximize, &v->request_maximize);
	v->request_fullscreen.notify = view_request_fullscreen;
	wl_signal_add(&xdg->events.request_fullscreen, &v->request_fullscreen);
	v->request_minimize.notify = view_request_minimize;
	wl_signal_add(&xdg->events.request_minimize, &v->request_minimize);
}

/* --------------------------------------------------------------- Xwayland */

static void new_xwayland_surface(struct wz_server *s, struct wlr_xwayland_surface *xw);

/* X11 windows get a wlr_surface only once "associated"; map/unmap/commit
 * live on that surface. */
static void xw_view_associate(struct wl_listener *listener, void *data) {
	struct wz_view *v = wl_container_of(listener, v, associate);
	struct wlr_surface *surface = v->xw->surface;
	v->map.notify = view_map;
	wl_signal_add(&surface->events.map, &v->map);
	v->unmap.notify = view_unmap;
	wl_signal_add(&surface->events.unmap, &v->unmap);
	v->commit.notify = view_commit;
	wl_signal_add(&surface->events.commit, &v->commit);
}

static void xw_view_dissociate(struct wl_listener *listener, void *data) {
	struct wz_view *v = wl_container_of(listener, v, dissociate);
	wl_list_remove(&v->map.link);
	wl_list_remove(&v->unmap.link);
	wl_list_remove(&v->commit.link);
	wl_list_init(&v->map.link);
	wl_list_init(&v->unmap.link);
	wl_list_init(&v->commit.link);
}

static void xw_view_request_configure(struct wl_listener *listener, void *data) {
	struct wz_view *v = wl_container_of(listener, v, request_configure);
	struct wlr_xwayland_surface_configure_event *e = data;
	if (!v->mapped) {
		wlr_xwayland_surface_configure(v->xw, e->x, e->y, e->width, e->height);
		return;
	}
	if (v->maximized || v->fullscreen) {
		/* keep the size we gave it */
		view_sync_position(v);
		return;
	}
	v->x = e->x;
	v->y = e->y;
	wlr_xwayland_surface_configure(v->xw, e->x, e->y, e->width, e->height);
	server_damage(v->server);
}

static void xw_view_request_activate(struct wl_listener *listener, void *data) {
	struct wz_view *v = wl_container_of(listener, v, request_activate);
	view_activate(v);
}

static void xw_view_request_resize(struct wl_listener *listener, void *data) {
	struct wz_view *v = wl_container_of(listener, v, request_resize);
	struct wlr_xwayland_resize_event *e = data;
	if (v->mapped) {
		begin_interactive(v, CUR_RESIZE, e->edges);
	}
}

static void xw_view_request_move(struct wl_listener *listener, void *data) {
	struct wz_view *v = wl_container_of(listener, v, request_move);
	if (v->mapped) {
		begin_interactive(v, CUR_MOVE, 0);
	}
}

static void xw_view_request_maximize(struct wl_listener *listener, void *data) {
	struct wz_view *v = wl_container_of(listener, v, request_maximize);
	bool want = v->xw->maximized_horz || v->xw->maximized_vert;
	if (v->mapped && want != v->maximized) {
		view_toggle_maximize(v);
	}
}

static void xw_view_request_fullscreen(struct wl_listener *listener, void *data) {
	struct wz_view *v = wl_container_of(listener, v, request_fullscreen);
	if (v->mapped) {
		view_set_fullscreen(v, v->xw->fullscreen);
	}
}

static void xw_view_request_minimize(struct wl_listener *listener, void *data) {
	struct wz_view *v = wl_container_of(listener, v, request_minimize);
	struct wlr_xwayland_minimize_event *e = data;
	if (v->mapped) {
		view_set_minimized(v, e->minimize);
	}
}

/* A window can switch between managed and override-redirect: rebuild it. */
static void xw_switch_kind(struct wz_server *s, struct wlr_xwayland_surface *xw,
		struct wl_listener *destroy, struct wl_listener *dissociate,
		struct wl_listener *unmap) {
	bool associated = xw->surface != NULL;
	bool mapped = associated && xw->surface->mapped;
	if (mapped) {
		unmap->notify(unmap, NULL);
	}
	if (associated) {
		dissociate->notify(dissociate, NULL);
	}
	destroy->notify(destroy, NULL);
	new_xwayland_surface(s, xw);
	/* replay the state on the new wrapper (not via the signals: wlroots
	 * listens to them too) */
	struct wl_listener *assoc, *map;
	if (xw->override_redirect) {
		struct wz_unmanaged *u = wl_container_of(s->unmanaged.next, u, link);
		assoc = &u->associate;
		map = &u->map;
	} else {
		struct wz_view *v = xw->data;
		assoc = &v->associate;
		map = &v->map;
	}
	if (associated) {
		assoc->notify(assoc, NULL);
	}
	if (mapped) {
		map->notify(map, NULL);
	}
}

static void xw_view_set_override_redirect(struct wl_listener *listener, void *data) {
	struct wz_view *v = wl_container_of(listener, v, set_override_redirect);
	xw_switch_kind(v->server, v->xw, &v->destroy, &v->dissociate, &v->unmap);
}

static void new_xw_view(struct wz_server *s, struct wlr_xwayland_surface *xw) {
	struct wz_view *v = calloc(1, sizeof(*v));
	v->server = s;
	v->xw = xw;
	v->opacity = 1;
	v->wob.grabbed = -1;
	xw->data = v;
	wl_list_init(&v->link);
	wl_list_init(&v->map.link);
	wl_list_init(&v->unmap.link);
	wl_list_init(&v->commit.link);

	v->destroy.notify = view_destroy;
	wl_signal_add(&xw->events.destroy, &v->destroy);
	v->associate.notify = xw_view_associate;
	wl_signal_add(&xw->events.associate, &v->associate);
	v->dissociate.notify = xw_view_dissociate;
	wl_signal_add(&xw->events.dissociate, &v->dissociate);
	v->request_configure.notify = xw_view_request_configure;
	wl_signal_add(&xw->events.request_configure, &v->request_configure);
	v->request_activate.notify = xw_view_request_activate;
	wl_signal_add(&xw->events.request_activate, &v->request_activate);
	v->request_move.notify = xw_view_request_move;
	wl_signal_add(&xw->events.request_move, &v->request_move);
	v->request_resize.notify = xw_view_request_resize;
	wl_signal_add(&xw->events.request_resize, &v->request_resize);
	v->request_maximize.notify = xw_view_request_maximize;
	wl_signal_add(&xw->events.request_maximize, &v->request_maximize);
	v->request_fullscreen.notify = xw_view_request_fullscreen;
	wl_signal_add(&xw->events.request_fullscreen, &v->request_fullscreen);
	v->request_minimize.notify = xw_view_request_minimize;
	wl_signal_add(&xw->events.request_minimize, &v->request_minimize);
	v->set_override_redirect.notify = xw_view_set_override_redirect;
	wl_signal_add(&xw->events.set_override_redirect, &v->set_override_redirect);
}

/* ---- override-redirect windows ---- */

static void unmanaged_map(struct wl_listener *listener, void *data) {
	struct wz_unmanaged *u = wl_container_of(listener, u, map);
	struct wz_server *s = u->server;
	u->mapped = true;
	u->ws = s->ws;
	wl_list_remove(&u->link);
	wl_list_insert(&s->unmanaged, &u->link);
	if (wlr_xwayland_surface_override_redirect_wants_focus(u->xw)) {
		keyboard_enter(s, u->xw->surface);
	}
	server_damage(s);
}

static void unmanaged_unmap(struct wl_listener *listener, void *data) {
	struct wz_unmanaged *u = wl_container_of(listener, u, unmap);
	struct wz_server *s = u->server;
	u->mapped = false;
	if (s->seat->keyboard_state.focused_surface == u->xw->surface) {
		/* give the keyboard back to the parent window, if any */
		struct wz_view *p = u->xw->parent && !u->xw->parent->override_redirect ?
			u->xw->parent->data : NULL;
		if (p && p->mapped) {
			view_focus(p);
		} else {
			focus_top(s);
		}
	}
	server_damage(s);
}

static void unmanaged_associate(struct wl_listener *listener, void *data) {
	struct wz_unmanaged *u = wl_container_of(listener, u, associate);
	u->map.notify = unmanaged_map;
	wl_signal_add(&u->xw->surface->events.map, &u->map);
	u->unmap.notify = unmanaged_unmap;
	wl_signal_add(&u->xw->surface->events.unmap, &u->unmap);
}

static void unmanaged_dissociate(struct wl_listener *listener, void *data) {
	struct wz_unmanaged *u = wl_container_of(listener, u, dissociate);
	wl_list_remove(&u->map.link);
	wl_list_remove(&u->unmap.link);
	wl_list_init(&u->map.link);
	wl_list_init(&u->unmap.link);
}

static void unmanaged_set_geometry(struct wl_listener *listener, void *data) {
	struct wz_unmanaged *u = wl_container_of(listener, u, set_geometry);
	if (u->mapped) {
		server_damage(u->server);
	}
}

static void unmanaged_request_configure(struct wl_listener *listener, void *data) {
	struct wz_unmanaged *u = wl_container_of(listener, u, request_configure);
	struct wlr_xwayland_surface_configure_event *e = data;
	wlr_xwayland_surface_configure(u->xw, e->x, e->y, e->width, e->height);
}

static void unmanaged_destroy(struct wl_listener *listener, void *data) {
	struct wz_unmanaged *u = wl_container_of(listener, u, destroy);
	wl_list_remove(&u->link);
	wl_list_remove(&u->associate.link);
	wl_list_remove(&u->dissociate.link);
	wl_list_remove(&u->map.link);
	wl_list_remove(&u->unmap.link);
	wl_list_remove(&u->destroy.link);
	wl_list_remove(&u->set_geometry.link);
	wl_list_remove(&u->set_override_redirect.link);
	wl_list_remove(&u->request_configure.link);
	server_damage(u->server);
	free(u);
}

static void unmanaged_set_override_redirect(struct wl_listener *listener, void *data) {
	struct wz_unmanaged *u = wl_container_of(listener, u, set_override_redirect);
	xw_switch_kind(u->server, u->xw, &u->destroy, &u->dissociate, &u->unmap);
}

static void new_unmanaged(struct wz_server *s, struct wlr_xwayland_surface *xw) {
	struct wz_unmanaged *u = calloc(1, sizeof(*u));
	u->server = s;
	u->xw = xw;
	xw->data = NULL;
	wl_list_insert(&s->unmanaged, &u->link);
	wl_list_init(&u->map.link);
	wl_list_init(&u->unmap.link);
	u->associate.notify = unmanaged_associate;
	wl_signal_add(&xw->events.associate, &u->associate);
	u->dissociate.notify = unmanaged_dissociate;
	wl_signal_add(&xw->events.dissociate, &u->dissociate);
	u->destroy.notify = unmanaged_destroy;
	wl_signal_add(&xw->events.destroy, &u->destroy);
	u->set_geometry.notify = unmanaged_set_geometry;
	wl_signal_add(&xw->events.set_geometry, &u->set_geometry);
	u->set_override_redirect.notify = unmanaged_set_override_redirect;
	wl_signal_add(&xw->events.set_override_redirect, &u->set_override_redirect);
	u->request_configure.notify = unmanaged_request_configure;
	wl_signal_add(&xw->events.request_configure, &u->request_configure);
}

static void new_xwayland_surface(struct wz_server *s, struct wlr_xwayland_surface *xw) {
	if (xw->override_redirect) {
		new_unmanaged(s, xw);
	} else {
		new_xw_view(s, xw);
	}
}

static void server_new_xwayland_surface(struct wl_listener *listener, void *data) {
	struct wz_server *s = wl_container_of(listener, s, new_xwayland_surface);
	new_xwayland_surface(s, data);
}

static void xwayland_ready(struct wl_listener *listener, void *data) {
	struct wz_server *s = wl_container_of(listener, s, xwayland_ready);
	wlr_xwayland_set_seat(s->xwayland, s->seat);
	struct wlr_xcursor *xc = wlr_xcursor_manager_get_xcursor(s->cursor_mgr, "default", 1);
	if (xc) {
		struct wlr_xcursor_image *img = xc->images[0];
		wlr_xwayland_set_cursor(s->xwayland, wlr_xcursor_image_get_buffer(img),
			img->hotspot_x, img->hotspot_y);
	}
}

/* Popups: keep them inside the output they appear on. */
static void popup_commit(struct wl_listener *listener, void *data) {
	struct wz_popup *p = wl_container_of(listener, p, commit);
	if (!p->xdg->base->initial_commit) {
		return;
	}
	struct wlr_surface *parent = p->xdg->parent;
	struct wz_server *s = NULL;
	double ox = 0, oy = 0;
	/* walk up to the toplevel or layer surface that owns this popup */
	while (parent) {
		struct wlr_xdg_surface *xs = wlr_xdg_surface_try_from_wlr_surface(parent);
		if (xs && xs->role == WLR_XDG_SURFACE_ROLE_POPUP) {
			parent = xs->popup->parent;
			continue;
		}
		if (xs && xs->role == WLR_XDG_SURFACE_ROLE_TOPLEVEL && xs->data) {
			struct wz_view *v = xs->data;
			s = v->server;
			ox = v->x;
			oy = v->y;
		} else {
			struct wlr_layer_surface_v1 *ls =
				wlr_layer_surface_v1_try_from_wlr_surface(parent);
			if (ls && ls->data) {
				struct wz_layer *l = ls->data;
				s = l->server;
				ox = l->x;
				oy = l->y;
			}
		}
		break;
	}
	if (s) {
		/* the box is relative to the root surface, which is where the
		 * positioner coordinates of nested popups end up too */
		struct wz_output *o = output_at(s, ox, oy);
		if (o) {
			struct wlr_box box = o->box;
			box.x -= ox;
			box.y -= oy;
			wlr_xdg_popup_unconstrain_from_box(p->xdg, &box);
		}
	}
	wlr_xdg_surface_schedule_configure(p->xdg->base);
}

static void popup_destroy(struct wl_listener *listener, void *data) {
	struct wz_popup *p = wl_container_of(listener, p, destroy);
	wl_list_remove(&p->commit.link);
	wl_list_remove(&p->destroy.link);
	free(p);
}

static void server_new_xdg_popup(struct wl_listener *listener, void *data) {
	track_popup(data);
}

/* Any surface commit anywhere means something may need repainting. */
struct surface_watch {
	struct wz_server *server;
	struct wlr_surface *surface;
	struct wl_listener commit, destroy;
};

static void surface_watch_commit(struct wl_listener *listener, void *data) {
	struct surface_watch *w = wl_container_of(listener, w, commit);
	damage_surface_commit(w->server, w->surface);
}

static void surface_watch_destroy(struct wl_listener *listener, void *data) {
	struct surface_watch *w = wl_container_of(listener, w, destroy);
	wl_list_remove(&w->commit.link);
	wl_list_remove(&w->destroy.link);
	server_damage(w->server);
	free(w);
}

static void server_new_surface(struct wl_listener *listener, void *data) {
	struct wz_server *s = wl_container_of(listener, s, new_surface);
	struct wlr_surface *surface = data;
	struct surface_watch *w = calloc(1, sizeof(*w));
	w->server = s;
	w->surface = surface;
	w->commit.notify = surface_watch_commit;
	wl_signal_add(&surface->events.commit, &w->commit);
	w->destroy.notify = surface_watch_destroy;
	wl_signal_add(&surface->events.destroy, &w->destroy);
}

static void request_activate(struct wl_listener *listener, void *data) {
	struct wz_server *s = wl_container_of(listener, s, request_activate);
	struct wlr_xdg_activation_v1_request_activate_event *e = data;
	struct wz_view *v = view_from_surface(e->surface);
	if (v) {
		view_activate(v);
	}
	(void)s;
}

/* ------------------------------------------------------------------ demo */

/* -D: loops through the effects on its own, handy for showing off and for
 * testing without input devices (e.g. on the headless backend). */
struct demo {
	struct wz_server *s;
	struct wl_event_source *timer;
	double t, sx, sy;
	int step, dir;
};

static void demo_warp(struct wz_server *s, double x, double y) {
	wlr_cursor_warp(s->cursor, NULL, x, y);
	process_motion(s, 0);
}

static int demo_tick(void *data) {
	struct demo *d = data;
	struct wz_server *s = d->s;
	d->t += 0.016;
	switch (d->step) {
	case 0: /* grab the top window */
		if (d->t > 1.0) {
			struct wz_view *v = top_view(s);
			if (v) {
				struct wlr_box g = view_geo(v);
				d->sx = g.x + g.width * 0.3;
				d->sy = g.y + 20;
				demo_warp(s, d->sx, d->sy);
				begin_interactive(v, CUR_MOVE, 0);
			}
			d->step++;
		}
		break;
	case 1: /* fling it sideways */
		if (s->cursor_mode == CUR_MOVE) {
			double p = clampd(d->t - 1.0, 0, 1), e = p * p * (3 - 2 * p);
			demo_warp(s, d->sx + d->dir * 450 * e, d->sy + 140 * sin(M_PI * p));
		}
		if (d->t > 2.0) {
			end_interactive(s);
			d->dir = -d->dir;
			d->step++;
		}
		break;
	case 2:
		if (d->t > 3.5) {
			workspace_rotate(s, 1, false);
			d->step++;
		}
		break;
	case 3:
		if (d->t > 5.5) {
			workspace_rotate(s, -1, false);
			d->step++;
		}
		break;
	case 4:
		if (d->t > 7.5) {
			wz_expo_toggle(s);
			d->step++;
		}
		break;
	case 5:
		if (d->t > 9.5) {
			wz_expo_toggle(s);
			d->step++;
		}
		break;
	case 6:
		if (d->t > 10.5) {
			wz_scale_toggle(s);
			d->step++;
		}
		break;
	case 7:
		if (d->t > 12.5) {
			if (s->scale_target > 0) {
				wz_scale_toggle(s);
			}
			d->step++;
		}
		break;
	default:
		if (d->t > 13.5) {
			d->t = 0;
			d->step = 0;
		}
		break;
	}
	wl_event_source_timer_update(d->timer, 16);
	return 0;
}

static void demo_start(struct wz_server *s) {
	static struct demo d;
	d.s = s;
	d.dir = 1;
	d.timer = wl_event_loop_add_timer(s->loop, demo_tick, &d);
	wl_event_source_timer_update(d.timer, 16);
}

/* ------------------------------------------------------------------ main */

static void usage(const char *argv0) {
	printf("Usage: %s [-c config] [-s startup command] [-d] [-D]\n"
		"\n"
		"  -c FILE use this config file (default ~/.config/wompiz/config)\n"
		"  -s CMD  run CMD once the compositor is up\n"
		"  -d      debug logging\n"
		"  -D      demo mode: cycles through the effects by itself\n"
		"\n"
		"Keys (Super = logo key):\n"
		"  Super+Return        terminal ($WOMPIZ_TERMINAL)\n"
		"  Super+D             launcher ($WOMPIZ_LAUNCHER)\n"
		"  Super+Q             close window\n"
		"  Super+Up / Super+F  maximize / fullscreen\n"
		"  Super+H             minimize (restore from scale, Alt+Tab, taskbar)\n"
		"  Super+drag          move window (wobbly), Super+right-drag resizes\n"
		"  Ctrl+Alt+Left/Right rotate the cube (add Shift to take the window)\n"
		"  Ctrl+Alt+drag       spin the cube by hand\n"
		"  Super+1..4          go to workspace (Shift: send window)\n"
		"  Super+E             expo: all workspaces, drag windows between them\n"
		"  Super+Tab / Super+W scale: pick a window\n"
		"  Alt+Tab             cycle windows\n"
		"  Super+scroll        zoom the screen\n"
		"  Super+Shift+scroll  window opacity\n"
		"  Super+Shift+E or Ctrl+Alt+Backspace  quit\n", argv0);
}

int main(int argc, char *argv[]) {
	char *startup_cmd = NULL, *config_path = NULL;
	enum wlr_log_importance log_level = WLR_INFO;
	bool demo = false;
	int c;
	while ((c = getopt(argc, argv, "c:s:dDh")) != -1) {
		switch (c) {
		case 'c':
			config_path = optarg;
			break;
		case 's':
			startup_cmd = optarg;
			break;
		case 'd':
			log_level = WLR_DEBUG;
			break;
		case 'D':
			demo = true;
			break;
		default:
			usage(argv[0]);
			return c == 'h' ? 0 : 1;
		}
	}
	wlr_log_init(log_level, NULL);
	signal(SIGCHLD, SIG_DFL);
	/* the effects need GL; never fall back to pixman or vulkan */
	setenv("WLR_RENDERER", "gles2", true);

	struct wz_server s = { 0 };
	config_load(&s.cfg, config_path);
	s.config_arg = config_path;
	s.num_ws = s.cfg.workspaces;
	s.zoom = s.zoom_target = 1;
	s.expo_hover = -1;
	s.display = wl_display_create();
	s.loop = wl_display_get_event_loop(s.display);
	s.backend = wlr_backend_autocreate(s.loop, &s.session);
	if (!s.backend) {
		wlr_log(WLR_ERROR, "failed to create backend");
		return 1;
	}
	s.renderer = wlr_renderer_autocreate(s.backend);
	if (!s.renderer || !render_init(&s)) {
		wlr_log(WLR_ERROR, "failed to create a GLES2 renderer");
		return 1;
	}
	wlr_renderer_init_wl_display(s.renderer, s.display);
	s.allocator = wlr_allocator_autocreate(s.backend, s.renderer);
	if (!s.allocator) {
		wlr_log(WLR_ERROR, "failed to create allocator");
		return 1;
	}

	s.compositor = wlr_compositor_create(s.display, 6, s.renderer);
	server_listen(&s, &s.compositor->events.new_surface, &s.new_surface,
		server_new_surface);
	wlr_subcompositor_create(s.display);
	wlr_data_device_manager_create(s.display);
	wlr_primary_selection_v1_device_manager_create(s.display);
	wlr_data_control_manager_v1_create(s.display);
	wlr_ext_data_control_manager_v1_create(s.display, 1);
	wlr_viewporter_create(s.display);
	wlr_single_pixel_buffer_manager_v1_create(s.display);
	wlr_screencopy_manager_v1_create(s.display);

	s.output_layout = wlr_output_layout_create(s.display);
	wlr_xdg_output_manager_v1_create(s.display, s.output_layout);
	wl_list_init(&s.outputs);
	wl_list_init(&s.views);
	wl_list_init(&s.unmanaged);
	wl_list_init(&s.ghosts);

	s.xdg_shell = wlr_xdg_shell_create(s.display, 6);
	server_listen(&s, &s.xdg_shell->events.new_toplevel, &s.new_xdg_toplevel,
		server_new_xdg_toplevel);
	server_listen(&s, &s.xdg_shell->events.new_popup, &s.new_xdg_popup,
		server_new_xdg_popup);
	s.layer_shell = wlr_layer_shell_v1_create(s.display, 4);
	server_listen(&s, &s.layer_shell->events.new_surface, &s.new_layer_surface,
		server_new_layer_surface);
	struct wlr_xdg_activation_v1 *activation = wlr_xdg_activation_v1_create(s.display);
	server_listen(&s, &activation->events.request_activate, &s.request_activate,
		request_activate);

	s.cursor = wlr_cursor_create();
	wlr_cursor_attach_output_layout(s.cursor, s.output_layout);
	s.cursor_mgr = wlr_xcursor_manager_create(getenv("XCURSOR_THEME"),
		getenv("XCURSOR_SIZE") ? atoi(getenv("XCURSOR_SIZE")) : 24);
	server_listen(&s, &s.cursor->events.motion, &s.cursor_motion, cursor_motion);
	server_listen(&s, &s.cursor->events.motion_absolute, &s.cursor_motion_absolute,
		cursor_motion_absolute);
	server_listen(&s, &s.cursor->events.button, &s.cursor_button, cursor_button);
	server_listen(&s, &s.cursor->events.axis, &s.cursor_axis, cursor_axis);
	server_listen(&s, &s.cursor->events.frame, &s.cursor_frame, cursor_frame);
	struct wlr_cursor_shape_manager_v1 *shape_mgr =
		wlr_cursor_shape_manager_v1_create(s.display, 1);
	server_listen(&s, &shape_mgr->events.request_set_shape, &s.request_cursor_shape,
		request_cursor_shape);

	s.seat = wlr_seat_create(s.display, "seat0");
	server_listen(&s, &s.seat->events.request_set_cursor, &s.request_cursor,
		seat_request_cursor);
	server_listen(&s, &s.seat->events.request_set_selection, &s.request_set_selection,
		seat_request_set_selection);
	server_listen(&s, &s.seat->events.request_set_primary_selection,
		&s.request_set_primary_selection, seat_request_set_primary_selection);

	input_init(&s);
	session_init(&s);
	deco_config_changed(&s);
	wallpaper_load(&s);
	output_init(&s);

	/* X11 apps: Xwayland is started on demand when the first one connects */
	s.xwayland = wlr_xwayland_create(s.display, s.compositor, true);
	if (s.xwayland) {
		server_listen(&s, &s.xwayland->events.ready, &s.xwayland_ready, xwayland_ready);
		server_listen(&s, &s.xwayland->events.new_surface, &s.new_xwayland_surface,
			server_new_xwayland_surface);
		setenv("DISPLAY", s.xwayland->display_name, true);
	} else {
		wlr_log(WLR_ERROR, "failed to start Xwayland, X11 apps won't run");
		unsetenv("DISPLAY");
	}

	const char *socket = wl_display_add_socket_auto(s.display);
	if (!socket) {
		wlr_backend_destroy(s.backend);
		return 1;
	}
	if (!wlr_backend_start(s.backend)) {
		wlr_backend_destroy(s.backend);
		wl_display_destroy(s.display);
		return 1;
	}
	setenv("WAYLAND_DISPLAY", socket, true);
	setenv("XDG_CURRENT_DESKTOP", "wompiz", true);
	ipc_init(&s, socket);
	config_watch_init(&s);
	clock_gettime(CLOCK_MONOTONIC, &s.last_tick);
	wlr_cursor_set_xcursor(s.cursor, s.cursor_mgr, "default");
	session_start(&s);
	if (startup_cmd) {
		spawn(startup_cmd);
	}
	if (demo) {
		demo_start(&s);
	}
	wlr_log(WLR_INFO, "wompiz running on WAYLAND_DISPLAY=%s DISPLAY=%s", socket,
		s.xwayland ? s.xwayland->display_name : "(none)");
	wl_display_run(s.display);

	ipc_finish();
	config_watch_finish(&s);
	wl_display_destroy_clients(s.display);
	/* wlroots asserts that nothing still listens to an object it destroys */
	for (int i = 0; i < s.n_global_listeners; i++) {
		wl_list_remove(&s.global_listeners[i]->link);
	}
	if (s.output_update_idle) {
		wl_event_source_remove(s.output_update_idle);
	}
	if (s.xwayland) {
		wlr_xwayland_destroy(s.xwayland);
	}
	wlr_xcursor_manager_destroy(s.cursor_mgr);
	wlr_cursor_destroy(s.cursor);
	deco_finish(&s);
	wallpaper_finish(&s);
	render_finish(&s);
	wlr_allocator_destroy(s.allocator);
	wlr_renderer_destroy(s.renderer);
	wlr_backend_destroy(s.backend);
	wl_display_destroy(s.display);
	config_free(&s.cfg);
	return 0;
}
