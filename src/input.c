/*
 * Input devices: keyboards (xkb layout from the config), libinput settings,
 * virtual keyboards/pointers (wtype, wayvnc, tests), pointer constraints and
 * relative motion (games), touchpad gestures, keyboard-shortcuts-inhibit
 * (VMs, remote desktops) and idle activity.
 */
#define _POSIX_C_SOURCE 200809L
#include <math.h>
#include <stdlib.h>
#include <string.h>
#include <libinput.h>
#include <xkbcommon/xkbcommon.h>
#include <wlr/backend/libinput.h>
#include <wlr/types/wlr_idle_notify_v1.h>
#include <wlr/types/wlr_keyboard.h>
#include <wlr/types/wlr_keyboard_shortcuts_inhibit_v1.h>
#include <wlr/types/wlr_pointer.h>
#include <wlr/types/wlr_pointer_constraints_v1.h>
#include <wlr/types/wlr_pointer_gestures_v1.h>
#include <wlr/types/wlr_relative_pointer_v1.h>
#include <wlr/types/wlr_virtual_keyboard_v1.h>
#include <wlr/types/wlr_virtual_pointer_v1.h>
#include <wlr/util/log.h>
#include <wlr/util/region.h>
#include "wompiz.h"

void input_notify_activity(struct wz_server *s) {
	if (s->idle_notifier) {
		wlr_idle_notifier_v1_notify_activity(s->idle_notifier, s->seat);
	}
}

static void update_caps(struct wz_server *s) {
	uint32_t caps = WL_SEAT_CAPABILITY_POINTER;
	if (!wl_list_empty(&s->keyboards)) {
		caps |= WL_SEAT_CAPABILITY_KEYBOARD;
	}
	wlr_seat_set_capabilities(s->seat, caps);
}

/* --------------------------------------------------------- shortcuts */

static struct wlr_keyboard_shortcuts_inhibitor_v1 *focused_inhibitor(
		struct wz_server *s) {
	struct wlr_surface *focus = s->seat->keyboard_state.focused_surface;
	struct wlr_keyboard_shortcuts_inhibitor_v1 *i;
	wl_list_for_each(i, &s->shortcuts_inhibit->inhibitors, link) {
		if (i->surface == focus && i->seat == s->seat && i->active) {
			return i;
		}
	}
	return NULL;
}

bool input_shortcuts_inhibited(struct wz_server *s) {
	return !s->shortcuts_inhibit_overridden && focused_inhibitor(s);
}

static void new_shortcuts_inhibitor(struct wl_listener *listener, void *data) {
	struct wz_server *s = wl_container_of(listener, s, new_shortcuts_inhibitor);
	s->shortcuts_inhibit_overridden = false;
	wlr_keyboard_shortcuts_inhibitor_v1_activate(data);
}

static bool run_binding(struct wz_server *s, xkb_keysym_t sym, uint32_t mods) {
	mods &= ~(WLR_MODIFIER_CAPS | WLR_MODIFIER_MOD2); /* Caps and Num Lock */
	sym = xkb_keysym_to_lower(sym);
	for (int i = 0; i < s->cfg.n_bindings; i++) {
		struct wz_binding *b = &s->cfg.bindings[i];
		if (b->sym == sym && b->mods == mods) {
			wz_run_action(s, b); /* may reload the config: b is gone after */
			return true;
		}
	}
	return false;
}

/* Handles a key press if it is a compositor shortcut. VT switching always
 * works, even on a lock screen, and Super+Escape gets the keyboard back
 * from an app that inhibits shortcuts (a VM or remote desktop).
 *
 * Bindings are matched against the key's unshifted keysym with all
 * modifiers ("Super+Shift+1" works on any layout), then against the keysym
 * the modifiers produce, without the modifiers that produced it
 * ("Super+exclam"). */
static bool handle_binding(struct wz_server *s, struct wlr_keyboard *wk,
		uint32_t keycode) {
	struct xkb_state *st = wk->xkb_state;
	uint32_t mods = wlr_keyboard_get_modifiers(wk);
	const xkb_keysym_t *syms;
	int n = xkb_state_key_get_syms(st, keycode, &syms);
	for (int i = 0; i < n; i++) {
		if (wz_fixed_key(s, syms[i], mods)) {
			return true;
		}
	}
	if (s->locked) {
		return false;
	}
	for (int i = 0; i < n; i++) {
		if (syms[i] == XKB_KEY_Escape && (mods & WLR_MODIFIER_LOGO) &&
				focused_inhibitor(s)) {
			s->shortcuts_inhibit_overridden = !s->shortcuts_inhibit_overridden;
			wlr_log(WLR_INFO, "shortcuts %s for the focused window",
				s->shortcuts_inhibit_overridden ? "taken back" : "handed back");
			return true;
		}
	}
	if (input_shortcuts_inhibited(s)) {
		return false;
	}
	const xkb_keysym_t *raw;
	int nraw = xkb_keymap_key_get_syms_by_level(wk->keymap, keycode,
		xkb_state_key_get_layout(st, keycode), 0, &raw);
	for (int i = 0; i < nraw; i++) {
		if (run_binding(s, raw[i], mods)) {
			return true;
		}
	}
	uint32_t consumed = xkb_state_key_get_consumed_mods2(st, keycode,
		XKB_CONSUMED_MODE_XKB);
	for (int i = 0; i < n; i++) {
		if (run_binding(s, syms[i], mods & ~consumed)) {
			return true;
		}
	}
	return false;
}

/* ---------------------------------------------------------- keyboards */

static void keyboard_handle_modifiers(struct wl_listener *listener, void *data) {
	struct wz_keyboard *kb = wl_container_of(listener, kb, modifiers);
	wlr_seat_set_keyboard(kb->server->seat, kb->wlr_keyboard);
	wlr_seat_keyboard_notify_modifiers(kb->server->seat, &kb->wlr_keyboard->modifiers);
}

static void keyboard_handle_key(struct wl_listener *listener, void *data) {
	struct wz_keyboard *kb = wl_container_of(listener, kb, key);
	struct wz_server *s = kb->server;
	struct wlr_keyboard_key_event *event = data;
	input_notify_activity(s);

	bool handled = false;
	if (event->state == WL_KEYBOARD_KEY_STATE_PRESSED && kb->wlr_keyboard->xkb_state) {
		handled = handle_binding(s, kb->wlr_keyboard, event->keycode + 8);
	}
	if (!handled) {
		wlr_seat_set_keyboard(s->seat, kb->wlr_keyboard);
		wlr_seat_keyboard_notify_key(s->seat, event->time_msec, event->keycode,
			event->state);
	}
}

static void keyboard_handle_destroy(struct wl_listener *listener, void *data) {
	struct wz_keyboard *kb = wl_container_of(listener, kb, destroy);
	struct wz_server *s = kb->server;
	wl_list_remove(&kb->modifiers.link);
	wl_list_remove(&kb->key.link);
	wl_list_remove(&kb->destroy.link);
	wl_list_remove(&kb->link);
	free(kb);
	update_caps(s);
}

/* Layout and repeat rate from the config. */
static void configure_keyboard(struct wz_server *s, struct wlr_keyboard *wk) {
	{
		/* unset fields fall back to XKB_DEFAULT_* and then to "us" */
		struct xkb_rule_names names = {
			.rules = s->cfg.kb.rules, .model = s->cfg.kb.model,
			.layout = s->cfg.kb.layout, .variant = s->cfg.kb.variant,
			.options = s->cfg.kb.options,
		};
		struct xkb_context *ctx = xkb_context_new(XKB_CONTEXT_NO_FLAGS);
		struct xkb_keymap *keymap = xkb_keymap_new_from_names(ctx, &names,
			XKB_KEYMAP_COMPILE_NO_FLAGS);
		if (!keymap) {
			wlr_log(WLR_ERROR, "invalid keyboard layout in the config, "
				"using the default one");
			keymap = xkb_keymap_new_from_names(ctx, NULL, XKB_KEYMAP_COMPILE_NO_FLAGS);
		}
		wlr_keyboard_set_keymap(wk, keymap);
		xkb_keymap_unref(keymap);
		xkb_context_unref(ctx);
		wlr_keyboard_set_repeat_info(wk, s->cfg.kb.repeat_rate, s->cfg.kb.repeat_delay);
	}
}

static void new_keyboard(struct wz_server *s, struct wlr_input_device *device,
		bool is_virtual) {
	struct wlr_keyboard *wk = wlr_keyboard_from_input_device(device);
	struct wz_keyboard *kb = calloc(1, sizeof(*kb));
	kb->server = s;
	kb->wlr_keyboard = wk;
	kb->is_virtual = is_virtual;
	/* a virtual keyboard brings its own keymap */
	if (!is_virtual) {
		configure_keyboard(s, wk);
	}

	kb->modifiers.notify = keyboard_handle_modifiers;
	wl_signal_add(&wk->events.modifiers, &kb->modifiers);
	kb->key.notify = keyboard_handle_key;
	wl_signal_add(&wk->events.key, &kb->key);
	kb->destroy.notify = keyboard_handle_destroy;
	wl_signal_add(&device->events.destroy, &kb->destroy);

	if (!is_virtual) {
		wlr_seat_set_keyboard(s->seat, wk);
	}
	wl_list_insert(&s->keyboards, &kb->link);
	update_caps(s);
}

/* ------------------------------------------------------------ pointers */

static void configure_libinput(struct wz_server *s, struct wlr_input_device *device) {
	if (!wlr_input_device_is_libinput(device)) {
		return;
	}
	struct libinput_device *d = wlr_libinput_get_device_handle(device);
	bool touchpad = libinput_device_config_tap_get_finger_count(d) > 0;
	const struct wz_input_cfg *c = touchpad ? &s->cfg.touchpad : &s->cfg.mouse;
	if (touchpad && c->tap >= 0) {
		libinput_device_config_tap_set_enabled(d, c->tap ?
			LIBINPUT_CONFIG_TAP_ENABLED : LIBINPUT_CONFIG_TAP_DISABLED);
	}
	if (touchpad && c->tap_drag >= 0) {
		libinput_device_config_tap_set_drag_enabled(d, c->tap_drag ?
			LIBINPUT_CONFIG_DRAG_ENABLED : LIBINPUT_CONFIG_DRAG_DISABLED);
	}
	if (c->natural_scroll >= 0 && libinput_device_config_scroll_has_natural_scroll(d)) {
		libinput_device_config_scroll_set_natural_scroll_enabled(d, c->natural_scroll);
	}
	if (c->dwt >= 0 && libinput_device_config_dwt_is_available(d)) {
		libinput_device_config_dwt_set_enabled(d, c->dwt ?
			LIBINPUT_CONFIG_DWT_ENABLED : LIBINPUT_CONFIG_DWT_DISABLED);
	}
	if (c->left_handed >= 0 && libinput_device_config_left_handed_is_available(d)) {
		libinput_device_config_left_handed_set(d, c->left_handed);
	}
	if (c->middle_emulation >= 0 &&
			libinput_device_config_middle_emulation_is_available(d)) {
		libinput_device_config_middle_emulation_set_enabled(d, c->middle_emulation ?
			LIBINPUT_CONFIG_MIDDLE_EMULATION_ENABLED :
			LIBINPUT_CONFIG_MIDDLE_EMULATION_DISABLED);
	}
	if (libinput_device_config_accel_is_available(d)) {
		if (c->accel_profile >= 0) {
			libinput_device_config_accel_set_profile(d, c->accel_profile ?
				LIBINPUT_CONFIG_ACCEL_PROFILE_ADAPTIVE :
				LIBINPUT_CONFIG_ACCEL_PROFILE_FLAT);
		}
		if (!isnan(c->accel_speed)) {
			libinput_device_config_accel_set_speed(d, c->accel_speed);
		}
	}
	wlr_log(WLR_INFO, "configured %s %s", touchpad ? "touchpad" : "pointer",
		device->name ? device->name : "");
}

struct wz_pointer {
	struct wl_list link; /* server->pointers */
	struct wlr_input_device *device;
	struct wl_listener destroy;
};

static void pointer_destroy(struct wl_listener *listener, void *data) {
	struct wz_pointer *p = wl_container_of(listener, p, destroy);
	wl_list_remove(&p->link);
	wl_list_remove(&p->destroy.link);
	free(p);
}

static void new_pointer(struct wz_server *s, struct wlr_input_device *device) {
	configure_libinput(s, device);
	wlr_cursor_attach_input_device(s->cursor, device);
	struct wz_pointer *p = calloc(1, sizeof(*p));
	p->device = device;
	p->destroy.notify = pointer_destroy;
	wl_signal_add(&device->events.destroy, &p->destroy);
	wl_list_insert(&s->pointers, &p->link);
}

static bool str_eq(const char *a, const char *b) {
	return (!a && !b) || (a && b && !strcmp(a, b));
}

/* After a config reload: new layout and repeat rate, new touchpad and
 * mouse settings. */
void input_config_changed(struct wz_server *s, struct wz_config *old) {
	bool kb_changed = !str_eq(old->kb.rules, s->cfg.kb.rules) ||
		!str_eq(old->kb.model, s->cfg.kb.model) ||
		!str_eq(old->kb.layout, s->cfg.kb.layout) ||
		!str_eq(old->kb.variant, s->cfg.kb.variant) ||
		!str_eq(old->kb.options, s->cfg.kb.options) ||
		old->kb.repeat_rate != s->cfg.kb.repeat_rate ||
		old->kb.repeat_delay != s->cfg.kb.repeat_delay;
	if (kb_changed) {
		struct wz_keyboard *kb;
		wl_list_for_each(kb, &s->keyboards, link) {
			if (!kb->is_virtual) {
				configure_keyboard(s, kb->wlr_keyboard);
			}
		}
	}
	struct wz_pointer *p;
	wl_list_for_each(p, &s->pointers, link) {
		configure_libinput(s, p->device);
	}
}

static void server_new_input(struct wl_listener *listener, void *data) {
	struct wz_server *s = wl_container_of(listener, s, new_input);
	struct wlr_input_device *device = data;
	switch (device->type) {
	case WLR_INPUT_DEVICE_KEYBOARD:
		new_keyboard(s, device, false);
		break;
	case WLR_INPUT_DEVICE_POINTER:
		new_pointer(s, device);
		break;
	default:
		break;
	}
	update_caps(s);
}

static void new_virtual_keyboard(struct wl_listener *listener, void *data) {
	struct wz_server *s = wl_container_of(listener, s, new_virtual_keyboard);
	struct wlr_virtual_keyboard_v1 *vk = data;
	new_keyboard(s, &vk->keyboard.base, true);
}

static void new_virtual_pointer(struct wl_listener *listener, void *data) {
	struct wz_server *s = wl_container_of(listener, s, new_virtual_pointer);
	struct wlr_virtual_pointer_v1_new_pointer_event *e = data;
	struct wlr_input_device *dev = &e->new_pointer->pointer.base;
	wlr_cursor_attach_input_device(s->cursor, dev);
	if (e->suggested_output) {
		wlr_cursor_map_input_to_output(s->cursor, dev, e->suggested_output);
	}
}

/* ------------------------------------------------ constraints, relative */

struct wz_constraint {
	struct wz_server *server;
	struct wlr_pointer_constraint_v1 *constraint;
	struct wl_listener destroy;
	struct wl_listener set_region;
};

/* The region takes effect on commit: the pointer may be inside it now. */
static void constraint_set_region(struct wl_listener *listener, void *data) {
	struct wz_constraint *c = wl_container_of(listener, c, set_region);
	input_pointer_focus_changed(c->server);
}

static void constraint_destroy(struct wl_listener *listener, void *data) {
	struct wz_constraint *c = wl_container_of(listener, c, destroy);
	struct wz_server *s = c->server;
	struct wlr_pointer_constraint_v1 *pc = c->constraint;
	if (s->active_constraint == pc) {
		s->active_constraint = NULL;
		/* a locked pointer may say where the cursor should reappear */
		if (pc->type == WLR_POINTER_CONSTRAINT_V1_LOCKED &&
				pc->current.cursor_hint.enabled) {
			wlr_cursor_warp(s->cursor, NULL,
				s->cursor->x - s->ptr_sx + pc->current.cursor_hint.x,
				s->cursor->y - s->ptr_sy + pc->current.cursor_hint.y);
		}
	}
	wl_list_remove(&c->destroy.link);
	wl_list_remove(&c->set_region.link);
	free(c);
}

static void new_constraint(struct wl_listener *listener, void *data) {
	struct wz_server *s = wl_container_of(listener, s, new_constraint);
	struct wlr_pointer_constraint_v1 *pc = data;
	struct wz_constraint *c = calloc(1, sizeof(*c));
	c->server = s;
	c->constraint = pc;
	c->destroy.notify = constraint_destroy;
	wl_signal_add(&pc->events.destroy, &c->destroy);
	c->set_region.notify = constraint_set_region;
	wl_signal_add(&pc->events.set_region, &c->set_region);
	input_pointer_focus_changed(s);
}

/* Activates the constraint of the surface under the pointer, if any. */
void input_pointer_focus_changed(struct wz_server *s) {
	struct wlr_surface *focus = s->seat->pointer_state.focused_surface;
	struct wlr_pointer_constraint_v1 *pc = focus ?
		wlr_pointer_constraints_v1_constraint_for_surface(s->pointer_constraints,
			focus, s->seat) : NULL;
	/* only once the pointer is inside the constraint region */
	if (pc && !pixman_region32_contains_point(&pc->region, floor(s->ptr_sx),
			floor(s->ptr_sy), NULL)) {
		pc = NULL;
	}
	if (pc == s->active_constraint) {
		return;
	}
	struct wlr_pointer_constraint_v1 *old = s->active_constraint;
	s->active_constraint = pc;
	if (old) {
		/* may destroy a oneshot constraint */
		wlr_pointer_constraint_v1_send_deactivated(old);
	}
	if (pc) {
		wlr_pointer_constraint_v1_send_activated(pc);
	}
}

/* Adjusts pointer motion for an active constraint. Returns false if the
 * cursor must not move at all (locked pointer). */
bool input_constrain_motion(struct wz_server *s, double *dx, double *dy) {
	struct wlr_pointer_constraint_v1 *pc = s->active_constraint;
	if (!pc || s->cursor_mode != CUR_PASSTHROUGH ||
			pc->surface != s->seat->pointer_state.focused_surface) {
		return true;
	}
	if (pc->type == WLR_POINTER_CONSTRAINT_V1_LOCKED) {
		return false;
	}
	double nx, ny;
	if (wlr_region_confine(&pc->region, s->ptr_sx, s->ptr_sy,
			s->ptr_sx + *dx, s->ptr_sy + *dy, &nx, &ny)) {
		*dx = nx - s->ptr_sx;
		*dy = ny - s->ptr_sy;
	}
	return true;
}

void input_relative_motion(struct wz_server *s, uint32_t time_msec, double dx,
		double dy, double udx, double udy) {
	wlr_relative_pointer_manager_v1_send_relative_motion(s->relative_pointer,
		s->seat, (uint64_t)time_msec * 1000, dx, dy, udx, udy);
}

/* ------------------------------------------------------------ gestures */

/* 3-finger horizontal swipe turns the cube, 4-finger swipe up opens expo,
 * down opens scale (or closes whichever overview is open). Everything
 * else goes to the client. */
static void swipe_begin(struct wl_listener *listener, void *data) {
	struct wz_server *s = wl_container_of(listener, s, swipe_begin);
	struct wlr_pointer_swipe_begin_event *e = data;
	input_notify_activity(s);
	bool overview = s->expo_target > 0 || s->scale_target > 0;
	s->gesture = 0;
	if (s->cfg.gestures && !s->locked && !input_shortcuts_inhibited(s) &&
			s->cursor_mode == CUR_PASSTHROUGH &&
			(e->fingers == 4 || (e->fingers == 3 && !overview))) {
		s->gesture = e->fingers;
		s->gesture_dx = s->gesture_dy = 0;
		if (e->fingers == 3) {
			s->cube_held = true;
			s->cursor_mode = CUR_CUBE_DRAG;
			wlr_seat_pointer_clear_focus(s->seat);
		}
		server_damage(s);
		return;
	}
	wlr_pointer_gestures_v1_send_swipe_begin(s->gestures, s->seat, e->time_msec,
		e->fingers);
}

static void swipe_update(struct wl_listener *listener, void *data) {
	struct wz_server *s = wl_container_of(listener, s, swipe_update);
	struct wlr_pointer_swipe_update_event *e = data;
	input_notify_activity(s);
	if (!s->gesture) {
		wlr_pointer_gestures_v1_send_swipe_update(s->gestures, s->seat,
			e->time_msec, e->dx, e->dy);
		return;
	}
	s->gesture_dx += e->dx;
	s->gesture_dy += e->dy;
	if (s->gesture == 3) {
		struct wz_output *o = output_at(s, s->cursor->x, s->cursor->y);
		double w = o ? o->box.width : 1000;
		s->cube_angle_target -= e->dx / w * 360;
		s->cube_angle = s->cube_angle_target;
		server_damage(s);
	}
}

static void swipe_end(struct wl_listener *listener, void *data) {
	struct wz_server *s = wl_container_of(listener, s, swipe_end);
	struct wlr_pointer_swipe_end_event *e = data;
	input_notify_activity(s);
	int g = s->gesture;
	s->gesture = 0;
	if (!g) {
		wlr_pointer_gestures_v1_send_swipe_end(s->gestures, s->seat, e->time_msec,
			e->cancelled);
		return;
	}
	if (g == 3) {
		cube_drag_end(s);
		return;
	}
	if (e->cancelled || fabs(s->gesture_dy) < 50) {
		return;
	}
	if (s->gesture_dy < 0) { /* up */
		if (s->expo_target == 0) {
			wz_expo_toggle(s);
		}
	} else if (s->expo_target > 0) {
		wz_expo_toggle(s);
	} else {
		wz_scale_toggle(s);
	}
}

static void pinch_begin(struct wl_listener *listener, void *data) {
	struct wz_server *s = wl_container_of(listener, s, pinch_begin);
	struct wlr_pointer_pinch_begin_event *e = data;
	input_notify_activity(s);
	wlr_pointer_gestures_v1_send_pinch_begin(s->gestures, s->seat, e->time_msec,
		e->fingers);
}

static void pinch_update(struct wl_listener *listener, void *data) {
	struct wz_server *s = wl_container_of(listener, s, pinch_update);
	struct wlr_pointer_pinch_update_event *e = data;
	wlr_pointer_gestures_v1_send_pinch_update(s->gestures, s->seat, e->time_msec,
		e->dx, e->dy, e->scale, e->rotation);
}

static void pinch_end(struct wl_listener *listener, void *data) {
	struct wz_server *s = wl_container_of(listener, s, pinch_end);
	struct wlr_pointer_pinch_end_event *e = data;
	wlr_pointer_gestures_v1_send_pinch_end(s->gestures, s->seat, e->time_msec,
		e->cancelled);
}

static void hold_begin(struct wl_listener *listener, void *data) {
	struct wz_server *s = wl_container_of(listener, s, hold_begin);
	struct wlr_pointer_hold_begin_event *e = data;
	input_notify_activity(s);
	wlr_pointer_gestures_v1_send_hold_begin(s->gestures, s->seat, e->time_msec,
		e->fingers);
}

static void hold_end(struct wl_listener *listener, void *data) {
	struct wz_server *s = wl_container_of(listener, s, hold_end);
	struct wlr_pointer_hold_end_event *e = data;
	wlr_pointer_gestures_v1_send_hold_end(s->gestures, s->seat, e->time_msec,
		e->cancelled);
}

/* ---------------------------------------------------------------- init */

void input_init(struct wz_server *s) {
	wl_list_init(&s->keyboards);
	wl_list_init(&s->pointers);
	server_listen(s, &s->backend->events.new_input, &s->new_input, server_new_input);

	struct wlr_virtual_keyboard_manager_v1 *vkbd =
		wlr_virtual_keyboard_manager_v1_create(s->display);
	server_listen(s, &vkbd->events.new_virtual_keyboard, &s->new_virtual_keyboard,
		new_virtual_keyboard);
	struct wlr_virtual_pointer_manager_v1 *vptr =
		wlr_virtual_pointer_manager_v1_create(s->display);
	server_listen(s, &vptr->events.new_virtual_pointer, &s->new_virtual_pointer,
		new_virtual_pointer);

	s->relative_pointer = wlr_relative_pointer_manager_v1_create(s->display);
	s->pointer_constraints = wlr_pointer_constraints_v1_create(s->display);
	server_listen(s, &s->pointer_constraints->events.new_constraint,
		&s->new_constraint, new_constraint);

	s->shortcuts_inhibit = wlr_keyboard_shortcuts_inhibit_v1_create(s->display);
	server_listen(s, &s->shortcuts_inhibit->events.new_inhibitor,
		&s->new_shortcuts_inhibitor, new_shortcuts_inhibitor);

	s->gestures = wlr_pointer_gestures_v1_create(s->display);
	server_listen(s, &s->cursor->events.swipe_begin, &s->swipe_begin, swipe_begin);
	server_listen(s, &s->cursor->events.swipe_update, &s->swipe_update, swipe_update);
	server_listen(s, &s->cursor->events.swipe_end, &s->swipe_end, swipe_end);
	server_listen(s, &s->cursor->events.pinch_begin, &s->pinch_begin, pinch_begin);
	server_listen(s, &s->cursor->events.pinch_update, &s->pinch_update, pinch_update);
	server_listen(s, &s->cursor->events.pinch_end, &s->pinch_end, pinch_end);
	server_listen(s, &s->cursor->events.hold_begin, &s->hold_begin, hold_begin);
	server_listen(s, &s->cursor->events.hold_end, &s->hold_end, hold_end);
}
