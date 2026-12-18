/*
 * Desktop-session protocols: the lock screen (ext-session-lock), idle
 * (ext-idle-notify, idle-inhibit), decorations, taskbars
 * (wlr-foreign-toplevel, ext-foreign-toplevel-list), workspaces
 * (ext-workspace), night light (gamma control), screen capture, and
 * autostart.
 */
#define _POSIX_C_SOURCE 200809L
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <wlr/types/wlr_content_type_v1.h>
#include <wlr/types/wlr_ext_image_capture_source_v1.h>
#include <wlr/types/wlr_ext_image_copy_capture_v1.h>
#include <wlr/types/wlr_ext_workspace_v1.h>
#include <wlr/types/wlr_gamma_control_v1.h>
#include <wlr/types/wlr_idle_inhibit_v1.h>
#include <wlr/types/wlr_idle_notify_v1.h>
#include <wlr/types/wlr_presentation_time.h>
#include <wlr/types/wlr_server_decoration.h>
#include <wlr/types/wlr_tearing_control_v1.h>
#include <wlr/util/log.h>
#include "wompiz.h"

/* ------------------------------------------------------------ session lock
 * While locked nothing but the lock client's surfaces is drawn or gets
 * input. If the lock client dies without unlocking, the session stays
 * locked (red screen) until a new lock client takes over and unlocks. */

struct wz_lock_surface {
	struct wz_server *server;
	struct wlr_session_lock_surface_v1 *ls;
	int conf_w, conf_h;
	struct wl_listener map, destroy;
};

static struct wz_output *lock_surface_output(struct wz_lock_surface *l) {
	struct wz_output *o;
	wl_list_for_each(o, &l->server->outputs, link) {
		if (o->lock_surface == l->ls) {
			return o;
		}
	}
	return NULL;
}

static void focus_some_lock_surface(struct wz_server *s) {
	struct wz_output *want = output_at(s, s->cursor->x, s->cursor->y), *o;
	struct wlr_surface *pick = NULL;
	wl_list_for_each(o, &s->outputs, link) {
		if (o->lock_surface && o->lock_surface->surface->mapped &&
				(!pick || o == want)) {
			pick = o->lock_surface->surface;
		}
	}
	keyboard_enter(s, pick);
}

static void lock_surface_map(struct wl_listener *listener, void *data) {
	struct wz_lock_surface *l = wl_container_of(listener, l, map);
	struct wz_server *s = l->server;
	struct wlr_surface *focus = s->seat->keyboard_state.focused_surface;
	if (!focus || !wlr_session_lock_surface_v1_try_from_wlr_surface(focus) ||
			lock_surface_output(l) == output_at(s, s->cursor->x, s->cursor->y)) {
		keyboard_enter(s, l->ls->surface);
	}
	server_damage(s);
}

static void lock_surface_destroy(struct wl_listener *listener, void *data) {
	struct wz_lock_surface *l = wl_container_of(listener, l, destroy);
	struct wz_server *s = l->server;
	struct wz_output *o = lock_surface_output(l);
	if (o) {
		o->lock_surface = NULL;
	}
	bool had_focus = s->seat->keyboard_state.focused_surface == l->ls->surface;
	wl_list_remove(&l->map.link);
	wl_list_remove(&l->destroy.link);
	free(l);
	if (had_focus && s->locked) {
		keyboard_enter(s, NULL);
		focus_some_lock_surface(s);
	}
	server_damage(s);
}

static void configure_lock_surface(struct wz_output *o) {
	struct wz_lock_surface *l = o->lock_surface->data;
	int w = o->box.width, h = o->box.height;
	if (wlr_box_empty(&o->box)) {
		wlr_output_effective_resolution(o->wlr_output, &w, &h);
	}
	if (w != l->conf_w || h != l->conf_h) {
		wlr_session_lock_surface_v1_configure(l->ls, w, h);
		l->conf_w = w;
		l->conf_h = h;
	}
}

static void lock_new_surface(struct wl_listener *listener, void *data) {
	struct wz_server *s = wl_container_of(listener, s, lock_new_surface);
	struct wlr_session_lock_surface_v1 *ls = data;
	struct wz_output *o = ls->output->data;
	struct wz_lock_surface *l = calloc(1, sizeof(*l));
	l->server = s;
	l->ls = ls;
	ls->data = l;
	l->map.notify = lock_surface_map;
	wl_signal_add(&ls->surface->events.map, &l->map);
	l->destroy.notify = lock_surface_destroy;
	wl_signal_add(&ls->events.destroy, &l->destroy);
	if (o) {
		o->lock_surface = ls;
		configure_lock_surface(o);
	}
}

static void lock_detach(struct wz_server *s) {
	wl_list_remove(&s->lock_new_surface.link);
	wl_list_remove(&s->lock_unlock.link);
	wl_list_remove(&s->lock_destroy.link);
	s->lock = NULL;
}

static void lock_unlock(struct wl_listener *listener, void *data) {
	struct wz_server *s = wl_container_of(listener, s, lock_unlock);
	wlr_log(WLR_INFO, "session unlocked");
	lock_detach(s);
	s->locked = false;
	keyboard_enter(s, NULL);
	focus_top(s);
	process_motion(s, 0);
	server_damage(s);
}

static void lock_destroy(struct wl_listener *listener, void *data) {
	struct wz_server *s = wl_container_of(listener, s, lock_destroy);
	lock_detach(s);
	if (s->locked) {
		wlr_log(WLR_ERROR, "the lock screen went away without unlocking; "
			"staying locked until a new lock client unlocks");
	}
	server_damage(s);
}

static void new_lock(struct wl_listener *listener, void *data) {
	struct wz_server *s = wl_container_of(listener, s, new_lock);
	struct wlr_session_lock_v1 *lock = data;
	if (s->lock) {
		wlr_log(WLR_ERROR, "refusing a second lock client");
		wlr_session_lock_v1_destroy(lock);
		return;
	}
	wlr_log(WLR_INFO, "session locked");
	s->lock = lock;
	/* a replacement for a crashed locker is "locked" right away */
	s->lock_sent = false;
	s->locked = true;
	struct wz_output *o;
	wl_list_for_each(o, &s->outputs, link) {
		o->lock_rendered = false;
	}
	cancel_modes(s);
	wlr_seat_pointer_clear_focus(s->seat);
	keyboard_enter(s, NULL);
	s->lock_new_surface.notify = lock_new_surface;
	wl_signal_add(&lock->events.new_surface, &s->lock_new_surface);
	s->lock_unlock.notify = lock_unlock;
	wl_signal_add(&lock->events.unlock, &s->lock_unlock);
	s->lock_destroy.notify = lock_destroy;
	wl_signal_add(&lock->events.destroy, &s->lock_destroy);
	server_damage(s);
}

/* "locked" may only be sent once every output shows the lock screen. */
void session_lock_output_rendered(struct wz_output *o) {
	struct wz_server *s = o->server;
	if (!s->locked) {
		return;
	}
	o->lock_rendered = true;
	if (!s->lock || s->lock_sent) {
		return;
	}
	struct wz_output *it;
	wl_list_for_each(it, &s->outputs, link) {
		if (it->wlr_output->enabled && !it->lock_rendered) {
			return;
		}
	}
	wlr_session_lock_v1_send_locked(s->lock);
	s->lock_sent = true;
}

struct wlr_surface *session_lock_surface_at(struct wz_server *s, double lx,
		double ly, double *sx, double *sy) {
	struct wz_output *o = output_at(s, lx, ly);
	if (!o || !o->lock_surface || !o->lock_surface->surface->mapped) {
		return NULL;
	}
	return wlr_surface_surface_at(o->lock_surface->surface, lx - o->box.x,
		ly - o->box.y, sx, sy);
}

/* --------------------------------------------------------------- idle */

struct wz_idle_inhibitor {
	struct wz_server *server;
	struct wl_listener destroy;
};

static void idle_inhibitor_destroy(struct wl_listener *listener, void *data) {
	struct wz_idle_inhibitor *i = wl_container_of(listener, i, destroy);
	struct wz_server *s = i->server;
	wl_list_remove(&i->destroy.link);
	free(i);
	server_damage(s); /* re-evaluated on the next frame */
}

static void new_idle_inhibitor(struct wl_listener *listener, void *data) {
	struct wz_server *s = wl_container_of(listener, s, new_idle_inhibitor);
	struct wlr_idle_inhibitor_v1 *inhibitor = data;
	struct wz_idle_inhibitor *i = calloc(1, sizeof(*i));
	i->server = s;
	i->destroy.notify = idle_inhibitor_destroy;
	wl_signal_add(&inhibitor->events.destroy, &i->destroy);
	server_damage(s);
}

/* Idle is inhibited while an inhibiting surface is visible (e.g. a video
 * player on the current workspace). */
static void idle_update(struct wz_server *s) {
	bool inhibit = false;
	struct wlr_idle_inhibitor_v1 *i;
	wl_list_for_each(i, &s->idle_inhibit->inhibitors, link) {
		struct wlr_surface *root = wlr_surface_get_root_surface(i->surface);
		struct wz_view *v = view_from_surface(root);
		if (v ? view_visible(v, s->ws) : root->mapped) {
			inhibit = true;
			break;
		}
	}
	if (inhibit != s->idle_inhibited) {
		s->idle_inhibited = inhibit;
		wlr_idle_notifier_v1_set_inhibited(s->idle_notifier, inhibit);
	}
}

/* ---------------------------------------------------------- decorations
 * The config says which mode we prefer ([decorations] mode, server by
 * default); a client that asks for a mode gets it. deco.c draws them. */

struct wz_decoration {
	struct wz_server *server;
	struct wlr_xdg_toplevel_decoration_v1 *deco;
	struct wl_listener request_mode, destroy;
};

static void decoration_apply(struct wz_server *s,
		struct wlr_xdg_toplevel_decoration_v1 *deco) {
	if (!deco->toplevel->base->initialized) {
		return;
	}
	enum wlr_xdg_toplevel_decoration_v1_mode mode = deco->requested_mode;
	if (mode == WLR_XDG_TOPLEVEL_DECORATION_V1_MODE_NONE) {
		mode = s->cfg.deco.server_side ?
			WLR_XDG_TOPLEVEL_DECORATION_V1_MODE_SERVER_SIDE :
			WLR_XDG_TOPLEVEL_DECORATION_V1_MODE_CLIENT_SIDE;
	}
	if (deco->scheduled_mode != mode) { /* each set_mode sends a configure */
		wlr_xdg_toplevel_decoration_v1_set_mode(deco, mode);
	}
}

void decoration_view_initialized(struct wz_view *v) {
	if (v->decoration) {
		decoration_apply(v->server, v->decoration);
	}
}

static void decoration_request_mode(struct wl_listener *listener, void *data) {
	struct wz_decoration *d = wl_container_of(listener, d, request_mode);
	decoration_apply(d->server, d->deco);
}

static void decoration_destroy(struct wl_listener *listener, void *data) {
	struct wz_decoration *d = wl_container_of(listener, d, destroy);
	struct wz_view *v = d->deco->toplevel->base->data;
	if (v && v->decoration == d->deco) {
		v->decoration = NULL;
	}
	wl_list_remove(&d->request_mode.link);
	wl_list_remove(&d->destroy.link);
	free(d);
}

static void new_decoration(struct wl_listener *listener, void *data) {
	struct wz_server *s = wl_container_of(listener, s, new_decoration);
	struct wlr_xdg_toplevel_decoration_v1 *deco = data;
	struct wz_decoration *d = calloc(1, sizeof(*d));
	d->server = s;
	d->deco = deco;
	d->request_mode.notify = decoration_request_mode;
	wl_signal_add(&deco->events.request_mode, &d->request_mode);
	d->destroy.notify = decoration_destroy;
	wl_signal_add(&deco->events.destroy, &d->destroy);
	struct wz_view *v = deco->toplevel->base->data;
	if (v) {
		v->decoration = deco;
	}
	decoration_apply(s, deco);
}

/* ------------------------------------------------------ foreign toplevels */

static void toplevel_update_names(struct wz_view *v) {
	const char *title = view_title(v), *app_id = view_app_id(v);
	if (v->ftl) {
		wlr_foreign_toplevel_handle_v1_set_title(v->ftl, title ? title : "");
		wlr_foreign_toplevel_handle_v1_set_app_id(v->ftl, app_id ? app_id : "");
	}
	if (v->ext_ftl) {
		struct wlr_ext_foreign_toplevel_handle_v1_state st = {
			.title = title, .app_id = app_id };
		wlr_ext_foreign_toplevel_handle_v1_update_state(v->ext_ftl, &st);
	}
}

static void view_set_title(struct wl_listener *listener, void *data) {
	struct wz_view *v = wl_container_of(listener, v, set_title);
	toplevel_update_names(v);
	server_damage(v->server); /* redraw the title bar */
}

static void view_set_app_id(struct wl_listener *listener, void *data) {
	struct wz_view *v = wl_container_of(listener, v, set_app_id);
	toplevel_update_names(v);
}

static void ftl_activate(struct wl_listener *listener, void *data) {
	struct wz_view *v = wl_container_of(listener, v, ftl_activate);
	view_activate(v);
}

static void ftl_close(struct wl_listener *listener, void *data) {
	struct wz_view *v = wl_container_of(listener, v, ftl_close);
	view_close(v);
}

static void ftl_maximize(struct wl_listener *listener, void *data) {
	struct wz_view *v = wl_container_of(listener, v, ftl_maximize);
	struct wlr_foreign_toplevel_handle_v1_maximized_event *e = data;
	if (e->maximized != v->maximized) {
		view_toggle_maximize(v);
	}
}

static void ftl_minimize(struct wl_listener *listener, void *data) {
	struct wz_view *v = wl_container_of(listener, v, ftl_minimize);
	struct wlr_foreign_toplevel_handle_v1_minimized_event *e = data;
	view_set_minimized(v, e->minimized);
}

static void ftl_fullscreen(struct wl_listener *listener, void *data) {
	struct wz_view *v = wl_container_of(listener, v, ftl_fullscreen);
	struct wlr_foreign_toplevel_handle_v1_fullscreen_event *e = data;
	view_set_fullscreen(v, e->fullscreen);
}

/* A taskbar says where it shows the window, relative to one of its
 * surfaces: minimize animations aim there. */
static void ftl_set_rectangle(struct wl_listener *listener, void *data) {
	struct wz_view *v = wl_container_of(listener, v, ftl_set_rectangle);
	struct wlr_foreign_toplevel_handle_v1_set_rectangle_event *e = data;
	v->icon_box = (struct wlr_box){ 0 };
	if (!e->surface || e->width <= 0 || e->height <= 0) {
		return;
	}
	struct wlr_layer_surface_v1 *ls =
		wlr_layer_surface_v1_try_from_wlr_surface(e->surface);
	struct wz_layer *l = ls ? ls->data : NULL;
	if (l) {
		v->icon_box = (struct wlr_box){ l->x + e->x, l->y + e->y, e->width, e->height };
	}
}

void toplevel_update_state(struct wz_view *v) {
	if (!v->ftl) {
		return;
	}
	wlr_foreign_toplevel_handle_v1_set_activated(v->ftl,
		focused_view(v->server) == v && !v->minimized);
	wlr_foreign_toplevel_handle_v1_set_maximized(v->ftl, v->maximized);
	wlr_foreign_toplevel_handle_v1_set_minimized(v->ftl, v->minimized);
	wlr_foreign_toplevel_handle_v1_set_fullscreen(v->ftl, v->fullscreen);
}

void toplevel_map(struct wz_view *v) {
	struct wz_server *s = v->server;
	v->ftl = wlr_foreign_toplevel_handle_v1_create(s->foreign_toplevels);
	struct wlr_ext_foreign_toplevel_handle_v1_state st = {
		.title = view_title(v), .app_id = view_app_id(v) };
	v->ext_ftl = wlr_ext_foreign_toplevel_handle_v1_create(s->ext_toplevels, &st);
	toplevel_update_names(v);

	struct wz_view *parent = NULL;
	if (v->xdg && v->xdg->parent) {
		parent = v->xdg->parent->base->data;
	} else if (v->xw && v->xw->parent && !v->xw->parent->override_redirect) {
		parent = v->xw->parent->data;
	}
	if (parent && parent->ftl) {
		wlr_foreign_toplevel_handle_v1_set_parent(v->ftl, parent->ftl);
	}

	v->ftl_activate.notify = ftl_activate;
	wl_signal_add(&v->ftl->events.request_activate, &v->ftl_activate);
	v->ftl_close.notify = ftl_close;
	wl_signal_add(&v->ftl->events.request_close, &v->ftl_close);
	v->ftl_maximize.notify = ftl_maximize;
	wl_signal_add(&v->ftl->events.request_maximize, &v->ftl_maximize);
	v->ftl_minimize.notify = ftl_minimize;
	wl_signal_add(&v->ftl->events.request_minimize, &v->ftl_minimize);
	v->ftl_fullscreen.notify = ftl_fullscreen;
	wl_signal_add(&v->ftl->events.request_fullscreen, &v->ftl_fullscreen);
	v->ftl_set_rectangle.notify = ftl_set_rectangle;
	wl_signal_add(&v->ftl->events.set_rectangle, &v->ftl_set_rectangle);

	v->set_title.notify = view_set_title;
	v->set_app_id.notify = view_set_app_id;
	if (v->xdg) {
		wl_signal_add(&v->xdg->events.set_title, &v->set_title);
		wl_signal_add(&v->xdg->events.set_app_id, &v->set_app_id);
	} else {
		wl_signal_add(&v->xw->events.set_title, &v->set_title);
		wl_signal_add(&v->xw->events.set_class, &v->set_app_id);
	}
	toplevel_update_state(v);
}

void toplevel_unmap(struct wz_view *v) {
	if (!v->ftl) {
		return;
	}
	wl_list_remove(&v->ftl_activate.link);
	wl_list_remove(&v->ftl_close.link);
	wl_list_remove(&v->ftl_maximize.link);
	wl_list_remove(&v->ftl_minimize.link);
	wl_list_remove(&v->ftl_fullscreen.link);
	wl_list_remove(&v->ftl_set_rectangle.link);
	v->icon_box = (struct wlr_box){ 0 };
	wl_list_remove(&v->set_title.link);
	wl_list_remove(&v->set_app_id.link);
	wlr_foreign_toplevel_handle_v1_destroy(v->ftl);
	wlr_ext_foreign_toplevel_handle_v1_destroy(v->ext_ftl);
	v->ftl = NULL;
	v->ext_ftl = NULL;
}

/* ------------------------------------------------------------ workspaces */

static void workspace_commit(struct wl_listener *listener, void *data) {
	struct wz_server *s = wl_container_of(listener, s, workspace_commit);
	struct wlr_ext_workspace_v1_commit_event *e = data;
	struct wlr_ext_workspace_v1_request *req;
	wl_list_for_each(req, e->requests, link) {
		if (req->type == WLR_EXT_WORKSPACE_V1_REQUEST_ACTIVATE &&
				req->activate.workspace && !s->locked) {
			workspace_switch(s, (int)(intptr_t)req->activate.workspace->data, NULL);
		}
	}
}

/* Creates or destroys workspace handles to match s->num_ws. */
void session_workspaces_changed(struct wz_server *s) {
	for (int i = s->num_ws; i < MAX_WS; i++) {
		if (s->workspace_handles[i]) {
			wlr_ext_workspace_handle_v1_destroy(s->workspace_handles[i]);
			s->workspace_handles[i] = NULL;
		}
	}
	for (int i = 0; i < s->num_ws; i++) {
		if (s->workspace_handles[i]) {
			wlr_ext_workspace_handle_v1_set_active(s->workspace_handles[i], i == s->ws);
			continue;
		}
		char id[32], name[16];
		snprintf(id, sizeof(id), "wompiz-workspace-%d", i + 1);
		snprintf(name, sizeof(name), "%d", i + 1);
		struct wlr_ext_workspace_handle_v1 *h = wlr_ext_workspace_handle_v1_create(
			s->workspace_manager, id,
			EXT_WORKSPACE_HANDLE_V1_WORKSPACE_CAPABILITIES_ACTIVATE);
		h->data = (void *)(intptr_t)i;
		wlr_ext_workspace_handle_v1_set_group(h, s->workspace_group);
		wlr_ext_workspace_handle_v1_set_name(h, name);
		uint32_t coord = i;
		wlr_ext_workspace_handle_v1_set_coordinates(h, &coord, 1);
		wlr_ext_workspace_handle_v1_set_active(h, i == s->ws);
		s->workspace_handles[i] = h;
	}
	s->workspace_reported = s->ws;
}

static void workspaces_init(struct wz_server *s) {
	s->workspace_manager = wlr_ext_workspace_manager_v1_create(s->display, 1);
	s->workspace_group = wlr_ext_workspace_group_handle_v1_create(
		s->workspace_manager, 0);
	session_workspaces_changed(s);
	server_listen(s, &s->workspace_manager->events.commit, &s->workspace_commit,
		workspace_commit);
}

/* --------------------------------------------------------------- gamma */

static void set_gamma(struct wl_listener *listener, void *data) {
	struct wz_server *s = wl_container_of(listener, s, set_gamma);
	struct wlr_gamma_control_manager_v1_set_gamma_event *e = data;
	struct wz_output *o = e->output->data;
	if (o) {
		o->gamma_dirty = true;
		wlr_damage_ring_add_whole(&o->damage_ring);
		wlr_output_schedule_frame(e->output);
	}
}

/* ------------------------------------------------------------- per frame */

void session_tick(struct wz_server *s) {
	idle_update(s);
	if (s->workspace_reported != s->ws) {
		wlr_ext_workspace_handle_v1_set_active(
			s->workspace_handles[s->workspace_reported], false);
		wlr_ext_workspace_handle_v1_set_active(s->workspace_handles[s->ws], true);
		s->workspace_reported = s->ws;
	}
	struct wz_output *o;
	wl_list_for_each(o, &s->outputs, link) {
		if (o->lock_surface) {
			configure_lock_surface(o);
		}
	}
}

/* ------------------------------------------------------------------ init */

void session_init(struct wz_server *s) {
	struct wlr_session_lock_manager_v1 *lock_mgr =
		wlr_session_lock_manager_v1_create(s->display);
	server_listen(s, &lock_mgr->events.new_lock, &s->new_lock, new_lock);

	s->idle_notifier = wlr_idle_notifier_v1_create(s->display);
	s->idle_inhibit = wlr_idle_inhibit_v1_create(s->display);
	server_listen(s, &s->idle_inhibit->events.new_inhibitor, &s->new_idle_inhibitor,
		new_idle_inhibitor);

	struct wlr_xdg_decoration_manager_v1 *deco =
		wlr_xdg_decoration_manager_v1_create(s->display);
	server_listen(s, &deco->events.new_toplevel_decoration, &s->new_decoration,
		new_decoration);
	/* GTK 3 and some Qt apps use KDE's protocol; deco_config_changed()
	 * sets its default mode from the config */
	s->kde_deco = wlr_server_decoration_manager_create(s->display);

	s->foreign_toplevels = wlr_foreign_toplevel_manager_v1_create(s->display);
	s->ext_toplevels = wlr_ext_foreign_toplevel_list_v1_create(s->display, 1);
	workspaces_init(s);

	s->gamma = wlr_gamma_control_manager_v1_create(s->display);
	server_listen(s, &s->gamma->events.set_gamma, &s->set_gamma, set_gamma);

	wlr_presentation_create(s->display, s->backend, 2);
	wlr_content_type_manager_v1_create(s->display, 1);
	s->tearing = wlr_tearing_control_manager_v1_create(s->display, 1);
	/* screen capture for grim and xdg-desktop-portal-wlr */
	wlr_ext_image_copy_capture_manager_v1_create(s->display, 1);
	wlr_ext_output_image_capture_source_manager_v1_create(s->display, 1);
}

/* Runs once the Wayland socket is up. */
void session_start(struct wz_server *s) {
	setenv("XDG_SESSION_TYPE", "wayland", true);
	int import = s->cfg.import_environment;
	if (import == -1) {
		/* only for a real login: from a nested or test session this would
		 * point the user's desktop portals at the wrong compositor */
		import = s->session != NULL;
	}
	if (import) {
		const char *vars = "WAYLAND_DISPLAY DISPLAY XDG_CURRENT_DESKTOP "
			"XDG_SESSION_TYPE WOMPIZ_SOCK";
		char cmd[512];
		snprintf(cmd, sizeof(cmd), "dbus-update-activation-environment --systemd %s "
			">/dev/null 2>&1 || systemctl --user import-environment %s "
			">/dev/null 2>&1", vars, vars);
		if (system(cmd) != 0) {
			wlr_log(WLR_ERROR, "could not export the environment to dbus/systemd; "
				"portals (screen sharing) may not find wompiz");
		}
	}
	for (int i = 0; i < s->cfg.n_autostart; i++) {
		wlr_log(WLR_INFO, "autostart: %s", s->cfg.autostart[i]);
		spawn(s->cfg.autostart[i]);
	}
}
