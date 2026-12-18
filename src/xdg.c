/*
 * xdg-shell: toplevels, their requests, popups, and xdg-activation.
 */
#define _POSIX_C_SOURCE 200809L
#include <stdlib.h>
#include <wlr/types/wlr_xdg_activation_v1.h>
#include "wompiz.h"

static void popup_commit(struct wl_listener *listener, void *data);
static void popup_destroy(struct wl_listener *listener, void *data);

void track_popup(struct wlr_xdg_popup *xdg_popup) {
	struct wz_popup *p = calloc(1, sizeof(*p));
	p->xdg = xdg_popup;
	p->commit.notify = popup_commit;
	wl_signal_add(&xdg_popup->base->surface->events.commit, &p->commit);
	p->destroy.notify = popup_destroy;
	wl_signal_add(&xdg_popup->events.destroy, &p->destroy);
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

void server_new_xdg_toplevel(struct wl_listener *listener, void *data) {
	struct wz_server *s = wl_container_of(listener, s, new_xdg_toplevel);
	struct wlr_xdg_toplevel *xdg = data;
	struct wz_view *v = calloc(1, sizeof(*v));
	v->server = s;
	v->xdg = xdg;
	v->opacity = 1;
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

void server_new_xdg_popup(struct wl_listener *listener, void *data) {
	track_popup(data);
}

void request_activate(struct wl_listener *listener, void *data) {
	struct wz_server *s = wl_container_of(listener, s, request_activate);
	struct wlr_xdg_activation_v1_request_activate_event *e = data;
	struct wz_view *v = view_from_surface(e->surface);
	if (v) {
		view_activate(v);
	}
	(void)s;
}
