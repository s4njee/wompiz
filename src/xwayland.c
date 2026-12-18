/*
 * Xwayland: X11 windows. Normal ones become views; override-redirect ones
 * (menus, tooltips) are drawn as they are.
 */
#define _POSIX_C_SOURCE 200809L
#include <stdlib.h>
#include "wompiz.h"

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

void new_xwayland_surface(struct wz_server *s, struct wlr_xwayland_surface *xw) {
	if (xw->override_redirect) {
		new_unmanaged(s, xw);
	} else {
		new_xw_view(s, xw);
	}
}

void server_new_xwayland_surface(struct wl_listener *listener, void *data) {
	struct wz_server *s = wl_container_of(listener, s, new_xwayland_surface);
	new_xwayland_surface(s, data);
}

void xwayland_ready(struct wl_listener *listener, void *data) {
	struct wz_server *s = wl_container_of(listener, s, xwayland_ready);
	wlr_xwayland_set_seat(s->xwayland, s->seat);
	struct wlr_xcursor *xc = wlr_xcursor_manager_get_xcursor(s->cursor_mgr, "default", 1);
	if (xc) {
		struct wlr_xcursor_image *img = xc->images[0];
		wlr_xwayland_set_cursor(s->xwayland, wlr_xcursor_image_get_buffer(img),
			img->hotspot_x, img->hotspot_y);
	}
}
