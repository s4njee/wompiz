/*
 * Key bindings: what each action does, and keys that can't be rebound.
 */
#define _POSIX_C_SOURCE 200809L
#include <unistd.h>
#include <sys/wait.h>
#include <wlr/util/log.h>
#include "wompiz.h"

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
	return effects_key(s, sym, mods); /* Escape leaves an overview */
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
	case ACT_RELOAD:
		config_reload(s);
		break;
	case ACT_EFFECT:
		effects_action(s, b->cmd, NULL);
		break;
	case ACT_QUIT:
		wl_display_terminate(s->display);
		break;
	}
}

/* ----------------------------------------------------------- matching */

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
bool handle_binding(struct wz_server *s, struct wlr_keyboard *wk,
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
				input_focused_inhibitor(s)) {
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
