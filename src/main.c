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
#include <wlr/util/log.h>
#include "wompiz.h"

/* ---------------------------------------------------------------- helpers */

void server_damage(struct wz_server *s) {
	struct wz_output *o;
	wl_list_for_each(o, &s->outputs, link) {
		o->dirty = true;
		wlr_output_schedule_frame(o->wlr_output);
	}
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
	if (v->xdg) {
		wlr_xdg_toplevel_set_activated(v->xdg, on);
	} else {
		wlr_xwayland_surface_activate(v->xw, on);
		if (on) {
			wlr_xwayland_surface_restack(v->xw, NULL, XCB_STACK_MODE_ABOVE);
		}
	}
}

static void view_close(struct wz_view *v) {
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

static struct wz_view *view_from_surface(struct wlr_surface *surface) {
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

static void spawn(const char *cmd) {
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

/* The geometry (visible window box, without CSD shadows) in layout coords. */
static struct wlr_box view_geo(struct wz_view *v) {
	struct wlr_box g = view_local_geo(v);
	g.x += v->x;
	g.y += v->y;
	return g;
}

static struct wz_view *top_view(struct wz_server *s) {
	struct wz_view *v;
	wl_list_for_each(v, &s->views, link) {
		if (v->mapped && v->ws == s->ws) {
			return v;
		}
	}
	return NULL;
}

static struct wz_view *focused_view(struct wz_server *s) {
	return view_from_surface(s->seat->keyboard_state.focused_surface);
}

static void keyboard_enter(struct wz_server *s, struct wlr_surface *surface) {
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
	server_damage(s);
}

static void focus_top(struct wz_server *s) {
	struct wz_view *v = top_view(s);
	if (v) {
		view_focus(v);
	} else if (!s->focused_layer) {
		keyboard_enter(s, NULL);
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

static struct wz_view *view_at(struct wz_server *s, double lx, double ly,
		struct wlr_surface **surface, double *sx, double *sy) {
	struct wz_view *v;
	wl_list_for_each(v, &s->views, link) {
		if (!v->mapped || v->ws != s->ws) {
			continue;
		}
		*surface = view_surface_at(v, lx - v->x, ly - v->y, sx, sy);
		if (*surface) {
			return v;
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
	ws = ((ws % NUM_WS) + NUM_WS) % NUM_WS;
	if (carry) {
		carry->ws = ws;
	}
	if (ws == s->ws) {
		return;
	}
	/* rotate the cube the short way round */
	int delta = ws - s->ws;
	if (delta > NUM_WS / 2) {
		delta -= NUM_WS;
	} else if (delta < -NUM_WS / 2) {
		delta += NUM_WS;
	}
	s->cube_angle_target += delta * 90.0;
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
	s->cube_angle = s->cube_angle_target = ws * 90.0;
	focus_top(s);
	server_damage(s);
}

static void view_toggle_maximize(struct wz_view *v) {
	struct wz_output *o = output_at(v->server, v->x + view_width(v) / 2.0,
		v->y + view_height(v) / 2.0);
	if (!o || v->fullscreen) {
		return;
	}
	struct wlr_box geo = view_geo(v);
	wobbly_start(&v->wob, v->x, v->y, view_width(v), view_height(v));
	if (v->maximized) {
		v->x = v->saved.x - view_local_geo(v).x;
		v->y = v->saved.y - view_local_geo(v).y;
		view_configure(v, v->saved.width, v->saved.height);
	} else {
		v->saved = geo;
		v->x = o->usable.x - view_local_geo(v).x;
		v->y = o->usable.y - view_local_geo(v).y;
		view_configure(v, o->usable.width, o->usable.height);
	}
	v->maximized = !v->maximized;
	view_set_maximized_state(v, v->maximized);
	server_damage(v->server);
}

static void view_set_fullscreen(struct wz_view *v, bool fs) {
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
		v->x = o->box.x - view_local_geo(v).x;
		v->y = o->box.y - view_local_geo(v).y;
		view_configure(v, o->box.width, o->box.height);
	} else if (v->maximized) {
		v->x = o->usable.x - view_local_geo(v).x;
		v->y = o->usable.y - view_local_geo(v).y;
		view_configure(v, o->usable.width, o->usable.height);
	} else {
		v->x = v->saved.x - view_local_geo(v).x;
		v->y = v->saved.y - view_local_geo(v).y;
		view_configure(v, v->saved.width, v->saved.height);
	}
	v->fullscreen = fs;
	view_set_fullscreen_state(v, fs);
	server_damage(v->server);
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
		view_focus(last);
	}
}

bool wz_keybinding(struct wz_server *s, xkb_keysym_t sym, uint32_t mods) {
	bool logo = mods & WLR_MODIFIER_LOGO, shift = mods & WLR_MODIFIER_SHIFT;
	bool ctrl = mods & WLR_MODIFIER_CTRL, alt = mods & WLR_MODIFIER_ALT;

	if (sym >= XKB_KEY_XF86Switch_VT_1 && sym <= XKB_KEY_XF86Switch_VT_12) {
		if (s->session) {
			wlr_session_change_vt(s->session, sym - XKB_KEY_XF86Switch_VT_1 + 1);
		}
		return true;
	}
	if (sym == XKB_KEY_Escape && overview_active(s)) {
		s->expo_target = s->scale_target = 0;
		server_damage(s);
		return true;
	}
	if (ctrl && alt && (sym == XKB_KEY_Left || sym == XKB_KEY_Right)) {
		int d = sym == XKB_KEY_Left ? -1 : 1;
		struct wz_view *carry = shift ? focused_view(s) : NULL;
		s->cube_angle_target += d * 90.0; /* always rotate, even wrapping */
		s->ws = ((s->ws + d) % NUM_WS + NUM_WS) % NUM_WS;
		if (carry) {
			carry->ws = s->ws;
			view_focus(carry);
		} else {
			focus_top(s);
		}
		s->scale_target = 0;
		server_damage(s);
		return true;
	}
	if (ctrl && alt && sym == XKB_KEY_BackSpace) {
		wl_display_terminate(s->display);
		return true;
	}
	if (alt && !logo && sym == XKB_KEY_Tab) {
		cycle_windows(s);
		return true;
	}
	if (!logo) {
		return false;
	}
	struct wz_view *f = focused_view(s);
	switch (sym) {
	case XKB_KEY_Return:
		spawn(s->cfg.terminal);
		return true;
	case XKB_KEY_d:
		spawn(s->cfg.launcher);
		return true;
	case XKB_KEY_q:
		if (f) {
			view_close(f);
		}
		return true;
	case XKB_KEY_Up:
		if (f) {
			view_toggle_maximize(f);
		}
		return true;
	case XKB_KEY_f:
		if (f) {
			view_set_fullscreen(f, !f->fullscreen);
		}
		return true;
	case XKB_KEY_e:
		wz_expo_toggle(s);
		return true;
	case XKB_KEY_Tab:
	case XKB_KEY_w:
		wz_scale_toggle(s);
		return true;
	case XKB_KEY_E:
		if (shift) {
			wl_display_terminate(s->display);
		}
		return true;
	case XKB_KEY_Left:
	case XKB_KEY_Right:
		workspace_switch(s, s->ws + (sym == XKB_KEY_Left ? -1 : 1), shift ? f : NULL);
		return true;
	default:
		break;
	}
	/* Super+1..4, Super+Shift+1..4 (keysyms differ with shift, so use the
	 * keysym's position on the number row) */
	const xkb_keysym_t num[] = { XKB_KEY_1, XKB_KEY_2, XKB_KEY_3, XKB_KEY_4 };
	const xkb_keysym_t shifted[] = { XKB_KEY_exclam, XKB_KEY_at,
		XKB_KEY_numbersign, XKB_KEY_dollar };
	for (int i = 0; i < NUM_WS && i < 4; i++) {
		if (sym == num[i] || sym == shifted[i]) {
			workspace_switch(s, i, shift ? f : NULL);
			return true;
		}
	}
	return false;
}

static void keyboard_handle_modifiers(struct wl_listener *listener, void *data) {
	struct wz_keyboard *kb = wl_container_of(listener, kb, modifiers);
	wlr_seat_set_keyboard(kb->server->seat, kb->wlr_keyboard);
	wlr_seat_keyboard_notify_modifiers(kb->server->seat, &kb->wlr_keyboard->modifiers);
}

static void keyboard_handle_key(struct wl_listener *listener, void *data) {
	struct wz_keyboard *kb = wl_container_of(listener, kb, key);
	struct wz_server *s = kb->server;
	struct wlr_keyboard_key_event *event = data;

	uint32_t keycode = event->keycode + 8;
	const xkb_keysym_t *syms;
	int nsyms = xkb_state_key_get_syms(kb->wlr_keyboard->xkb_state, keycode, &syms);
	uint32_t mods = wlr_keyboard_get_modifiers(kb->wlr_keyboard);
	bool handled = false;
	if (event->state == WL_KEYBOARD_KEY_STATE_PRESSED) {
		for (int i = 0; i < nsyms && !handled; i++) {
			handled = wz_keybinding(s, syms[i], mods);
		}
	}
	if (!handled) {
		wlr_seat_set_keyboard(s->seat, kb->wlr_keyboard);
		wlr_seat_keyboard_notify_key(s->seat, event->time_msec, event->keycode,
			event->state);
	}
}

static void keyboard_handle_destroy(struct wl_listener *listener, void *data) {
	struct wz_keyboard *kb = wl_container_of(listener, kb, destroy);
	wl_list_remove(&kb->modifiers.link);
	wl_list_remove(&kb->key.link);
	wl_list_remove(&kb->destroy.link);
	wl_list_remove(&kb->link);
	free(kb);
}

static void new_keyboard(struct wz_server *s, struct wlr_input_device *device) {
	struct wlr_keyboard *wk = wlr_keyboard_from_input_device(device);
	struct wz_keyboard *kb = calloc(1, sizeof(*kb));
	kb->server = s;
	kb->wlr_keyboard = wk;

	/* XKB_DEFAULT_LAYOUT etc. are honoured by xkbcommon */
	struct xkb_context *ctx = xkb_context_new(XKB_CONTEXT_NO_FLAGS);
	struct xkb_keymap *keymap = xkb_keymap_new_from_names(ctx, NULL,
		XKB_KEYMAP_COMPILE_NO_FLAGS);
	wlr_keyboard_set_keymap(wk, keymap);
	xkb_keymap_unref(keymap);
	xkb_context_unref(ctx);
	wlr_keyboard_set_repeat_info(wk, 25, 600);

	kb->modifiers.notify = keyboard_handle_modifiers;
	wl_signal_add(&wk->events.modifiers, &kb->modifiers);
	kb->key.notify = keyboard_handle_key;
	wl_signal_add(&wk->events.key, &kb->key);
	kb->destroy.notify = keyboard_handle_destroy;
	wl_signal_add(&device->events.destroy, &kb->destroy);

	wlr_seat_set_keyboard(s->seat, wk);
	wl_list_insert(&s->keyboards, &kb->link);
}

static void server_new_input(struct wl_listener *listener, void *data) {
	struct wz_server *s = wl_container_of(listener, s, new_input);
	struct wlr_input_device *device = data;
	switch (device->type) {
	case WLR_INPUT_DEVICE_KEYBOARD:
		new_keyboard(s, device);
		break;
	case WLR_INPUT_DEVICE_POINTER:
		wlr_cursor_attach_input_device(s->cursor, device);
		break;
	default:
		break;
	}
	uint32_t caps = WL_SEAT_CAPABILITY_POINTER;
	if (!wl_list_empty(&s->keyboards)) {
		caps |= WL_SEAT_CAPABILITY_KEYBOARD;
	}
	wlr_seat_set_capabilities(s->seat, caps);
}

/* ---------------------------------------------------------------- pointer */

static void begin_interactive(struct wz_view *v, enum wz_cursor_mode mode,
		uint32_t edges) {
	struct wz_server *s = v->server;
	if (overview_active(s) || v->fullscreen) {
		return;
	}
	s->grabbed = v;
	s->cursor_mode = mode;
	wlr_seat_pointer_clear_focus(s->seat);
	if (mode == CUR_MOVE) {
		if (v->maximized) {
			/* un-maximize under the pointer, keeping the relative grab spot */
			struct wlr_box g = view_geo(v);
			double fx = (s->cursor->x - g.x) / g.width;
			view_toggle_maximize(v);
			v->x = s->cursor->x - fx * v->saved.width - view_local_geo(v).x;
			v->y = s->cursor->y - (s->cursor->y - g.y) - view_local_geo(v).y;
		}
		s->grab_x = s->cursor->x - v->x;
		s->grab_y = s->cursor->y - v->y;
		wobbly_grab(&v->wob, v->x, v->y, view_width(v), view_height(v),
			s->cursor->x, s->cursor->y);
		/* keep the pinned point where it is relative to the cursor */
		s->drag_start_x = v->wob.pin_x - s->cursor->x;
		s->drag_start_y = v->wob.pin_y - s->cursor->y;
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
	if (s->grabbed && s->cursor_mode == CUR_MOVE) {
		wobbly_release(&s->grabbed->wob);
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
	v->x = l - view_local_geo(v).x;
	v->y = t - view_local_geo(v).y;
	view_configure(v, r - l, b - t);
}

static void process_motion(struct wz_server *s, uint32_t time) {
	double cx = s->cursor->x, cy = s->cursor->y;
	switch (s->cursor_mode) {
	case CUR_MOVE: {
		struct wz_view *v = s->grabbed;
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

	if (s->expo_target > 0) {
		struct wz_output *o = output_at(s, cx, cy);
		int h = o ? expo_ws_at(s, o, cx, cy, NULL, NULL) : -1;
		if (h != s->expo_hover) {
			s->expo_hover = h;
			server_damage(s);
		}
		wlr_cursor_set_xcursor(s->cursor, s->cursor_mgr, "default");
		return;
	}
	if (s->scale_target > 0) {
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
	if (!surface) {
		wlr_cursor_set_xcursor(s->cursor, s->cursor_mgr, "default");
		wlr_seat_pointer_clear_focus(s->seat);
		return;
	}
	wlr_seat_pointer_notify_enter(s->seat, surface, sx, sy);
	wlr_seat_pointer_notify_motion(s->seat, time, sx, sy);
}

static void software_cursor_damage(struct wz_server *s) {
	struct wz_output *o;
	wl_list_for_each(o, &s->outputs, link) {
		if (!o->wlr_output->hardware_cursor) {
			o->dirty = true;
		}
	}
}

static void cursor_motion(struct wl_listener *listener, void *data) {
	struct wz_server *s = wl_container_of(listener, s, cursor_motion);
	struct wlr_pointer_motion_event *e = data;
	wlr_cursor_move(s->cursor, &e->pointer->base, e->delta_x, e->delta_y);
	software_cursor_damage(s);
	process_motion(s, e->time_msec);
}

static void cursor_motion_absolute(struct wl_listener *listener, void *data) {
	struct wz_server *s = wl_container_of(listener, s, cursor_motion_absolute);
	struct wlr_pointer_motion_absolute_event *e = data;
	wlr_cursor_warp_absolute(s->cursor, &e->pointer->base, e->x, e->y);
	software_cursor_damage(s);
	process_motion(s, e->time_msec);
}

static void cursor_button(struct wl_listener *listener, void *data) {
	struct wz_server *s = wl_container_of(listener, s, cursor_button);
	struct wlr_pointer_button_event *e = data;
	bool pressed = e->state == WL_POINTER_BUTTON_STATE_PRESSED;
	double cx = s->cursor->x, cy = s->cursor->y;
	struct wlr_keyboard *kb = wlr_seat_get_keyboard(s->seat);
	uint32_t mods = kb ? wlr_keyboard_get_modifiers(kb) : 0;

	if (!pressed) {
		switch (s->cursor_mode) {
		case CUR_CUBE_DRAG: {
			/* snap to the nearest face */
			s->cube_held = false;
			double snapped = round(s->cube_angle_target / 90.0) * 90.0;
			s->cube_angle_target = snapped;
			s->cube_pitch_target = 0;
			int ws = ((int)lround(snapped / 90.0) % NUM_WS + NUM_WS) % NUM_WS;
			s->ws = ws;
			s->cursor_mode = CUR_PASSTHROUGH;
			focus_top(s);
			server_damage(s);
			return;
		}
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
				if (v->mapped && v->ws == ws) {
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
			view_focus(v);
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
	surface_at(s, cx, cy, &sx, &sy, &v, &l);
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
	if ((mods & WLR_MODIFIER_LOGO) && e->orientation == WL_POINTER_AXIS_VERTICAL_SCROLL) {
		double step = e->delta < 0 ? 1 : -1;
		if (mods & WLR_MODIFIER_SHIFT) {
			double sx, sy;
			struct wz_view *v;
			struct wz_layer *l;
			surface_at(s, s->cursor->x, s->cursor->y, &sx, &sy, &v, &l);
			if (v) {
				v->opacity = clampd(v->opacity + 0.05 * step, 0.15, 1);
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
	if (overview_active(s)) {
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

/* ---------------------------------------------------------------- outputs */

static void arrange_layers(struct wz_output *o);

static void output_frame(struct wl_listener *listener, void *data) {
	struct wz_output *o = wl_container_of(listener, o, frame);
	struct wz_server *s = o->server;

	struct timespec now;
	clock_gettime(CLOCK_MONOTONIC, &now);
	double dt = (now.tv_sec - s->last_tick.tv_sec) +
		(now.tv_nsec - s->last_tick.tv_nsec) / 1e9;
	if (dt > 0.0005) {
		s->animating = effects_tick(s, clampd(dt, 0, 0.05));
		s->last_tick = now;
		ipc_frame_tick(s);
	}
	/* needs_frame: wlroots wants a commit, e.g. for screencopy */
	if (!o->dirty && !s->animating && !o->wlr_output->needs_frame) {
		return;
	}
	o->dirty = false;
	render_output(o);
	if (s->animating) {
		wlr_output_schedule_frame(o->wlr_output);
	}
}

/* software cursors and backend-specific damage */
static void output_damage(struct wl_listener *listener, void *data) {
	struct wz_output *o = wl_container_of(listener, o, damage);
	o->dirty = true;
	wlr_output_schedule_frame(o->wlr_output);
}

/* wlroots wants a new frame committed (screencopy, backend logic) */
static void output_needs_frame(struct wl_listener *listener, void *data) {
	struct wz_output *o = wl_container_of(listener, o, needs_frame);
	o->dirty = true;
	wlr_output_schedule_frame(o->wlr_output);
}

static void output_request_state(struct wl_listener *listener, void *data) {
	struct wz_output *o = wl_container_of(listener, o, request_state);
	const struct wlr_output_event_request_state *e = data;
	wlr_output_commit_state(o->wlr_output, e->state);
	wlr_output_layout_get_box(o->server->output_layout, o->wlr_output, &o->box);
	arrange_layers(o);
	server_damage(o->server);
}

static void output_destroy(struct wl_listener *listener, void *data) {
	struct wz_output *o = wl_container_of(listener, o, destroy);
	for (int i = 0; i < 4; i++) {
		struct wz_layer *l, *tmp;
		wl_list_for_each_safe(l, tmp, &o->layers[i], link) {
			l->output = NULL;
			wl_list_remove(&l->link);
			wl_list_init(&l->link);
			wlr_layer_surface_v1_destroy(l->ls);
		}
	}
	wl_list_remove(&o->frame.link);
	wl_list_remove(&o->request_state.link);
	wl_list_remove(&o->destroy.link);
	wl_list_remove(&o->damage.link);
	wl_list_remove(&o->needs_frame.link);
	wl_list_remove(&o->link);
	free(o);
}

static void update_output_boxes(struct wz_server *s) {
	struct wz_output *o;
	wl_list_for_each(o, &s->outputs, link) {
		wlr_output_layout_get_box(s->output_layout, o->wlr_output, &o->box);
		arrange_layers(o);
	}
}

static void server_new_output(struct wl_listener *listener, void *data) {
	struct wz_server *s = wl_container_of(listener, s, new_output);
	struct wlr_output *wo = data;
	wlr_output_init_render(wo, s->allocator, s->renderer);

	struct wlr_output_state state;
	wlr_output_state_init(&state);
	wlr_output_state_set_enabled(&state, true);
	struct wlr_output_mode *mode = wlr_output_preferred_mode(wo);
	if (mode) {
		wlr_output_state_set_mode(&state, mode);
	}
	wlr_output_commit_state(wo, &state);
	wlr_output_state_finish(&state);

	struct wz_output *o = calloc(1, sizeof(*o));
	o->wlr_output = wo;
	o->server = s;
	wo->data = o;
	for (int i = 0; i < 4; i++) {
		wl_list_init(&o->layers[i]);
	}
	o->frame.notify = output_frame;
	wl_signal_add(&wo->events.frame, &o->frame);
	o->request_state.notify = output_request_state;
	wl_signal_add(&wo->events.request_state, &o->request_state);
	o->destroy.notify = output_destroy;
	wl_signal_add(&wo->events.destroy, &o->destroy);
	o->damage.notify = output_damage;
	wl_signal_add(&wo->events.damage, &o->damage);
	o->needs_frame.notify = output_needs_frame;
	wl_signal_add(&wo->events.needs_frame, &o->needs_frame);
	wl_list_insert(&s->outputs, &o->link);

	wlr_output_layout_add_auto(s->output_layout, wo);
	update_output_boxes(s);
	server_damage(s);
}

/* ------------------------------------------------------------ layer shell */

static void arrange_layers(struct wz_output *o) {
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
	o->usable = usable;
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
	struct wlr_box geo = view_local_geo(v);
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
	v->x = o->usable.x + (o->usable.width - w) / 2 - geo.x + (n ? off : 0);
	v->y = o->usable.y + (o->usable.height - h) / 2 - geo.y + (n ? off : 0);
	v->x = fmax(v->x, o->usable.x - geo.x);
	v->y = fmax(v->y, o->usable.y - geo.y);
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
	view_sync_position(v);
	wl_list_insert(&s->views, &v->link);
	view_focus(v);
	server_damage(s);
}

static void view_unmap(struct wl_listener *listener, void *data) {
	struct wz_view *v = wl_container_of(listener, v, unmap);
	struct wz_server *s = v->server;
	if (s->grabbed == v) {
		s->grabbed = NULL;
		s->cursor_mode = CUR_PASSTHROUGH;
	}
	if (s->scale_hover == v) {
		s->scale_hover = NULL;
	}
	v->mapped = false;
	wl_list_remove(&v->link);
	wl_list_init(&v->link);

	/* hand the last frame to a ghost that fades out */
	if (v->snapshot) {
		struct wz_ghost *g = calloc(1, sizeof(*g));
		g->buffer = v->snapshot;
		g->ws = v->ws;
		g->x = v->x;
		g->y = v->y;
		g->w = v->snap_w;
		g->h = v->snap_h;
		g->opacity = v->opacity;
		g->wob = v->wob;
		g->wob.grabbed = -1;
		wl_list_insert(&s->ghosts, &g->link);
		v->snapshot = NULL;
	}
	v->wob.active = false;
	v->maximized = v->fullscreen = false;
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
			WLR_XDG_TOPLEVEL_WM_CAPABILITIES_FULLSCREEN);
		wlr_xdg_toplevel_set_size(v->xdg, 0, 0);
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
		struct wlr_box g = view_local_geo(v);
		if (s->resize_edges & WLR_EDGE_LEFT) {
			v->x = s->grab_box.x + s->grab_box.width - g.width - g.x;
		}
		if (s->resize_edges & WLR_EDGE_TOP) {
			v->y = s->grab_box.y + s->grab_box.height - g.height - g.y;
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
	if (v->xdg->base->initialized) {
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
	if (!v->mapped) {
		return;
	}
	if (v->ws != v->server->ws) {
		workspace_switch(v->server, v->ws, NULL);
	}
	view_focus(v);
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
	/* minimize isn't supported: stay visible */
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
	struct wl_listener commit, destroy;
};

static void surface_watch_commit(struct wl_listener *listener, void *data) {
	struct surface_watch *w = wl_container_of(listener, w, commit);
	server_damage(w->server);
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
	w->commit.notify = surface_watch_commit;
	wl_signal_add(&surface->events.commit, &w->commit);
	w->destroy.notify = surface_watch_destroy;
	wl_signal_add(&surface->events.destroy, &w->destroy);
}

static void request_activate(struct wl_listener *listener, void *data) {
	struct wz_server *s = wl_container_of(listener, s, request_activate);
	struct wlr_xdg_activation_v1_request_activate_event *e = data;
	struct wz_view *v = view_from_surface(e->surface);
	if (!v || !v->mapped) {
		return;
	}
	if (v->ws != s->ws) {
		workspace_switch(s, v->ws, NULL);
	}
	view_focus(v);
}

/* ---------------------------------------------------------------- config */

static double env_double(const char *name, double def) {
	const char *v = getenv(name);
	return v && *v ? atof(v) : def;
}

static char *pick_command(const char *env, const char *const *candidates) {
	const char *v = getenv(env);
	if (v && *v) {
		return strdup(v);
	}
	/* first candidate whose program exists on PATH */
	size_t len = 64;
	for (int i = 0; candidates[i]; i++) {
		len += strlen(candidates[i]) * 2 + 64;
	}
	char *cmd = malloc(len);
	strcpy(cmd, "");
	for (int i = 0; candidates[i]; i++) {
		char prog[64];
		sscanf(candidates[i], "%63s", prog);
		char part[512];
		snprintf(part, sizeof(part), "%scommand -v %s >/dev/null && exec %s",
			i ? " || " : "", prog, candidates[i]);
		strcat(cmd, part);
	}
	return cmd;
}

static void load_config(struct wz_config *c) {
	c->wob_spring = env_double("WOMPIZ_WOBBLY_SPRING", 380);
	c->wob_anchor = env_double("WOMPIZ_WOBBLY_ANCHOR", 30);
	c->wob_friction = env_double("WOMPIZ_WOBBLY_FRICTION", 7);
	c->anim_speed = clampd(env_double("WOMPIZ_ANIM_SPEED", 1), 0.1, 10);
	static const char *const terms[] = { "foot", "kitty", "alacritty", "wezterm",
		"ghostty", "konsole", "gnome-terminal", "xfce4-terminal", "xterm", NULL };
	static const char *const launchers[] = { "fuzzel", "wofi --show drun",
		"tofi-drun --drun-launch=true", "bemenu-run", "rofi -show drun", NULL };
	c->terminal = pick_command("WOMPIZ_TERMINAL", terms);
	c->launcher = pick_command("WOMPIZ_LAUNCHER", launchers);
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
	const uint32_t ca = WLR_MODIFIER_CTRL | WLR_MODIFIER_ALT;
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
			wz_keybinding(s, XKB_KEY_Right, ca);
			d->step++;
		}
		break;
	case 3:
		if (d->t > 5.5) {
			wz_keybinding(s, XKB_KEY_Left, ca);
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
	printf("Usage: %s [-s startup command] [-d] [-D]\n"
		"\n"
		"  -s CMD  run CMD once the compositor is up\n"
		"  -d      debug logging\n"
		"  -D      demo mode: cycles through the effects by itself\n"
		"\n"
		"Keys (Super = logo key):\n"
		"  Super+Return        terminal ($WOMPIZ_TERMINAL)\n"
		"  Super+D             launcher ($WOMPIZ_LAUNCHER)\n"
		"  Super+Q             close window\n"
		"  Super+Up / Super+F  maximize / fullscreen\n"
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
	char *startup_cmd = NULL;
	enum wlr_log_importance log_level = WLR_INFO;
	bool demo = false;
	int c;
	while ((c = getopt(argc, argv, "s:dDh")) != -1) {
		switch (c) {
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
	load_config(&s.cfg);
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
	s.new_surface.notify = server_new_surface;
	wl_signal_add(&s.compositor->events.new_surface, &s.new_surface);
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
	s.new_output.notify = server_new_output;
	wl_signal_add(&s.backend->events.new_output, &s.new_output);

	wl_list_init(&s.views);
	wl_list_init(&s.unmanaged);
	wl_list_init(&s.ghosts);
	s.xdg_shell = wlr_xdg_shell_create(s.display, 6);
	s.new_xdg_toplevel.notify = server_new_xdg_toplevel;
	wl_signal_add(&s.xdg_shell->events.new_toplevel, &s.new_xdg_toplevel);
	s.new_xdg_popup.notify = server_new_xdg_popup;
	wl_signal_add(&s.xdg_shell->events.new_popup, &s.new_xdg_popup);

	s.layer_shell = wlr_layer_shell_v1_create(s.display, 4);
	s.new_layer_surface.notify = server_new_layer_surface;
	wl_signal_add(&s.layer_shell->events.new_surface, &s.new_layer_surface);

	struct wlr_xdg_activation_v1 *activation = wlr_xdg_activation_v1_create(s.display);
	s.request_activate.notify = request_activate;
	wl_signal_add(&activation->events.request_activate, &s.request_activate);

	s.cursor = wlr_cursor_create();
	wlr_cursor_attach_output_layout(s.cursor, s.output_layout);
	s.cursor_mgr = wlr_xcursor_manager_create(getenv("XCURSOR_THEME"),
		getenv("XCURSOR_SIZE") ? atoi(getenv("XCURSOR_SIZE")) : 24);
	s.cursor_motion.notify = cursor_motion;
	wl_signal_add(&s.cursor->events.motion, &s.cursor_motion);
	s.cursor_motion_absolute.notify = cursor_motion_absolute;
	wl_signal_add(&s.cursor->events.motion_absolute, &s.cursor_motion_absolute);
	s.cursor_button.notify = cursor_button;
	wl_signal_add(&s.cursor->events.button, &s.cursor_button);
	s.cursor_axis.notify = cursor_axis;
	wl_signal_add(&s.cursor->events.axis, &s.cursor_axis);
	s.cursor_frame.notify = cursor_frame;
	wl_signal_add(&s.cursor->events.frame, &s.cursor_frame);

	struct wlr_cursor_shape_manager_v1 *shape_mgr =
		wlr_cursor_shape_manager_v1_create(s.display, 1);
	s.request_cursor_shape.notify = request_cursor_shape;
	wl_signal_add(&shape_mgr->events.request_set_shape, &s.request_cursor_shape);

	wl_list_init(&s.keyboards);
	s.new_input.notify = server_new_input;
	wl_signal_add(&s.backend->events.new_input, &s.new_input);
	s.seat = wlr_seat_create(s.display, "seat0");
	s.request_cursor.notify = seat_request_cursor;
	wl_signal_add(&s.seat->events.request_set_cursor, &s.request_cursor);
	s.request_set_selection.notify = seat_request_set_selection;
	wl_signal_add(&s.seat->events.request_set_selection, &s.request_set_selection);
	s.request_set_primary_selection.notify = seat_request_set_primary_selection;
	wl_signal_add(&s.seat->events.request_set_primary_selection,
		&s.request_set_primary_selection);

	/* X11 apps: Xwayland is started on demand when the first one connects */
	s.xwayland = wlr_xwayland_create(s.display, s.compositor, true);
	if (s.xwayland) {
		s.xwayland_ready.notify = xwayland_ready;
		wl_signal_add(&s.xwayland->events.ready, &s.xwayland_ready);
		s.new_xwayland_surface.notify = server_new_xwayland_surface;
		wl_signal_add(&s.xwayland->events.new_surface, &s.new_xwayland_surface);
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
	ipc_init(&s, socket);
	setenv("XDG_CURRENT_DESKTOP", "wompiz", true);
	clock_gettime(CLOCK_MONOTONIC, &s.last_tick);
	wlr_cursor_set_xcursor(s.cursor, s.cursor_mgr, "default");
	if (startup_cmd) {
		spawn(startup_cmd);
	}
	if (demo) {
		demo_start(&s);
	}
	wlr_log(WLR_INFO, "wompiz running on WAYLAND_DISPLAY=%s", socket);
	wl_display_run(s.display);

	if (s.xwayland) {
		wl_list_remove(&s.xwayland_ready.link);
		wl_list_remove(&s.new_xwayland_surface.link);
		wlr_xwayland_destroy(s.xwayland);
	}
	ipc_finish();
	wl_display_destroy_clients(s.display);

	/* wlroots asserts that nothing still listens to an object it destroys */
	struct wl_listener *listeners[] = {
		&s.cursor_motion, &s.cursor_motion_absolute, &s.cursor_button,
		&s.cursor_axis, &s.cursor_frame, &s.new_input, &s.new_output,
		&s.request_cursor, &s.request_set_selection,
		&s.request_set_primary_selection, &s.request_cursor_shape,
		&s.request_activate, &s.new_xdg_toplevel, &s.new_xdg_popup,
		&s.new_layer_surface, &s.new_surface,
	};
	for (size_t i = 0; i < sizeof(listeners) / sizeof(listeners[0]); i++) {
		wl_list_remove(&listeners[i]->link);
	}
	wlr_xcursor_manager_destroy(s.cursor_mgr);
	wlr_cursor_destroy(s.cursor);
	wlr_allocator_destroy(s.allocator);
	wlr_renderer_destroy(s.renderer);
	wlr_backend_destroy(s.backend);
	wl_display_destroy(s.display);
	return 0;
}
