/*
 * Views: xdg-shell toplevels and managed X11 windows behind one interface.
 * Geometry, focus, maximize/fullscreen/minimize, placement, mapping.
 */
#define _POSIX_C_SOURCE 200809L
#include <math.h>
#include <stdlib.h>
#include "wompiz.h"

/* never NULL */
const char *view_title(struct wz_view *v) {
	const char *t = v->xdg ? v->xdg->title : v->xw->title;
	return t ? t : "";
}

const char *view_app_id(struct wz_view *v) {
	const char *t = v->xdg ? v->xdg->app_id : v->xw->class;
	return t ? t : "";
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

struct wlr_surface *view_surface_at(struct wz_view *v, double sx, double sy,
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
void view_sync_position(struct wz_view *v) {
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

void view_set_maximized_state(struct wz_view *v, bool on) {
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
void view_set_frame(struct wz_view *v, struct wlr_box f) {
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

void view_toggle_maximize(struct wz_view *v) {
	struct wz_output *o = output_at(v->server, v->x + view_width(v) / 2.0,
		v->y + view_height(v) / 2.0);
	if (!o || v->fullscreen) {
		return;
	}
	struct wlr_box geo = view_geo(v);
	effects_window_event(v->server, v, WZ_WIN_GEOMETRY, 0, 0);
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
		effects_window_event(s, v, WZ_WIN_MINIMIZE, 0, 0);
		v->minimized = true;
		if (focused_view(s) == v) {
			view_set_activated(v, false);
			focus_top(s);
		}
	} else {
		v->minimized = false;
		effects_window_event(s, v, WZ_WIN_MAP, 0, 0); /* replays the open animation */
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

void view_map(struct wl_listener *listener, void *data) {
	struct wz_view *v = wl_container_of(listener, v, map);
	struct wz_server *s = v->server;
	static uint32_t next_id;
	if (!v->id) {
		v->id = ++next_id;
	}
	v->mapped = true;
	v->ws = s->ws;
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
	effects_window_event(s, v, WZ_WIN_MAP, 0, 0);
	if (!s->locked) {
		view_focus(v); /* while locked it waits behind the lock screen */
	}
	ipc_event_window(s, v, "map");
	server_damage(s);
}

void view_unmap(struct wl_listener *listener, void *data) {
	struct wz_view *v = wl_container_of(listener, v, unmap);
	struct wz_server *s = v->server;
	toplevel_unmap(v);
	if (s->grabbed == v) {
		s->grabbed = NULL;
		s->cursor_mode = CUR_PASSTHROUGH;
	}
	if (s->deco_hover == v || s->deco_pressed == v) {
		s->deco_hover = s->deco_pressed = NULL;
	}
	v->mapped = false;
	wl_list_remove(&v->link);
	wl_list_init(&v->link);

	/* effects may keep the last frame (the close animation) */
	effects_window_event(s, v, WZ_WIN_UNMAP, 0, 0);
	if (v->snapshot) {
		wlr_buffer_unlock(v->snapshot);
		v->snapshot = NULL;
	}
	v->maximized = v->fullscreen = v->minimized = false;
	focus_top(s);
	ipc_event_window(s, v, "unmap");
	server_damage(s);
}

void view_commit(struct wl_listener *listener, void *data) {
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

void view_destroy(struct wl_listener *listener, void *data) {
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
	effects_window_event(v->server, v, WZ_WIN_DESTROY, 0, 0);
	deco_view_destroy(v);
	free(v);
}
