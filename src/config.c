/*
 * Configuration: an INI-style file plus WOMPIZ_* environment overrides.
 *
 * The file is $WOMPIZ_CONFIG, or $XDG_CONFIG_HOME/wompiz/config, or
 * ~/.config/wompiz/config. See README.md for every key. Example:
 *
 *   [output DP-1]
 *   mode = 2560x1440@144
 *   scale = 1.25
 *   transform = 90
 *   position = 0,0
 *
 *   [keyboard]
 *   layout = us,de
 *   options = grp:alt_shift_toggle
 *
 *   [touchpad]
 *   tap = yes
 *   natural_scroll = yes
 *
 *   [keys]
 *   Super+Return = exec foot
 *   Super+Shift+1 = move-to-workspace 1
 *
 *   [autostart]
 *   exec = waybar
 *
 * Lines starting with # or ; are comments, and so is " ; ..." after a value
 * (but not in commands). config.example lists every key.
 */
#define _POSIX_C_SOURCE 200809L
#include <ctype.h>
#include <libgen.h>
#include <math.h>
#include <unistd.h>
#include <sys/inotify.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <xkbcommon/xkbcommon.h>
#include <wlr/types/wlr_keyboard.h>
#include <wlr/util/log.h>
#include "wompiz.h"

static char *trim(char *s) {
	while (isspace((unsigned char)*s)) {
		s++;
	}
	char *e = s + strlen(s);
	while (e > s && isspace((unsigned char)e[-1])) {
		*--e = '\0';
	}
	return s;
}

/* Returns 1, 0, or -1 if the value is not a boolean. */
static int parse_bool(const char *v) {
	const char *yes[] = { "yes", "true", "on", "1", "enabled", NULL };
	const char *no[] = { "no", "false", "off", "0", "disabled", NULL };
	for (int i = 0; yes[i]; i++) {
		if (!strcasecmp(v, yes[i])) {
			return 1;
		}
		if (!strcasecmp(v, no[i])) {
			return 0;
		}
	}
	return -1;
}

int output_transform_parse(const char *s) {
	static const char *const names[] = { "normal", "90", "180", "270",
		"flipped", "flipped-90", "flipped-180", "flipped-270" };
	for (int i = 0; i < 8; i++) {
		if (!strcasecmp(s, names[i])) {
			return i;
		}
	}
	if (!strcmp(s, "0")) {
		return 0;
	}
	return -1;
}

const char *output_transform_name(int t) {
	static const char *const names[] = { "normal", "90", "180", "270",
		"flipped", "flipped-90", "flipped-180", "flipped-270" };
	return t >= 0 && t < 8 ? names[t] : "?";
}

struct wz_output_cfg *config_find_output(struct wz_config *c, const char *name) {
	struct wz_output_cfg *oc, *wild = NULL;
	wl_list_for_each(oc, &c->outputs, link) {
		if (!strcmp(oc->name, name)) {
			return oc;
		}
		if (!strcmp(oc->name, "*")) {
			wild = oc;
		}
	}
	return wild;
}

static void input_cfg_defaults(struct wz_input_cfg *ic) {
	ic->tap = ic->tap_drag = ic->natural_scroll = ic->dwt = -1;
	ic->left_handed = ic->middle_emulation = ic->accel_profile = -1;
	ic->accel_speed = NAN;
}

static bool set_input(struct wz_input_cfg *ic, const char *k, const char *v) {
	struct {
		const char *key;
		int *field;
	} bools[] = {
		{ "tap", &ic->tap },
		{ "tap_drag", &ic->tap_drag },
		{ "natural_scroll", &ic->natural_scroll },
		{ "disable_while_typing", &ic->dwt },
		{ "left_handed", &ic->left_handed },
		{ "middle_emulation", &ic->middle_emulation },
	};
	for (size_t i = 0; i < sizeof(bools) / sizeof(bools[0]); i++) {
		if (!strcmp(k, bools[i].key)) {
			*bools[i].field = parse_bool(v);
			return *bools[i].field >= 0;
		}
	}
	if (!strcmp(k, "accel_profile")) {
		ic->accel_profile = !strcasecmp(v, "flat") ? 0 :
			!strcasecmp(v, "adaptive") ? 1 : -1;
		return ic->accel_profile >= 0;
	}
	if (!strcmp(k, "accel_speed")) {
		ic->accel_speed = clampd(atof(v), -1, 1);
		return true;
	}
	return false;
}

static bool set_output(struct wz_output_cfg *oc, const char *k, const char *v) {
	if (!strcmp(k, "enabled")) {
		oc->enabled = parse_bool(v);
		return oc->enabled >= 0;
	}
	if (!strcmp(k, "mode")) {
		/* WIDTHxHEIGHT[@HZ] */
		oc->refresh = 0;
		int n = sscanf(v, "%dx%d@%lf", &oc->width, &oc->height, &oc->refresh);
		return n >= 2 && oc->width > 0 && oc->height > 0;
	}
	if (!strcmp(k, "scale")) {
		oc->scale = atof(v);
		return oc->scale >= 0.25 && oc->scale <= 8;
	}
	if (!strcmp(k, "transform")) {
		oc->transform = output_transform_parse(v);
		return oc->transform >= 0;
	}
	if (!strcmp(k, "position")) {
		oc->has_position = sscanf(v, "%d,%d", &oc->x, &oc->y) == 2;
		return oc->has_position;
	}
	if (!strcmp(k, "adaptive_sync")) {
		oc->adaptive_sync = !strcasecmp(v, "fullscreen") ? 2 : parse_bool(v);
		return oc->adaptive_sync >= 0;
	}
	return false;
}

/* "#rrggbb" or "rrggbb" */
static bool parse_color(const char *v, float out[3]) {
	unsigned int r, g, b;
	if (*v == '#') {
		v++;
	}
	if (strlen(v) != 6 || sscanf(v, "%2x%2x%2x", &r, &g, &b) != 3) {
		return false;
	}
	out[0] = r / 255.0f;
	out[1] = g / 255.0f;
	out[2] = b / 255.0f;
	return true;
}

/* ------------------------------------------------------------------ keys */

/* "Super+Shift+Return" -> modifiers and lower-case keysym. */
static bool parse_key(const char *spec, uint32_t *mods, uint32_t *sym) {
	char buf[128];
	snprintf(buf, sizeof(buf), "%s", spec);
	*mods = 0;
	*sym = XKB_KEY_NoSymbol;
	char *save = NULL;
	for (char *tok = strtok_r(buf, "+", &save); tok; tok = strtok_r(NULL, "+", &save)) {
		tok = trim(tok);
		const char *more = save && *save ? save : NULL;
		if (more) { /* a modifier */
			if (!strcasecmp(tok, "super") || !strcasecmp(tok, "logo") ||
					!strcasecmp(tok, "win") || !strcasecmp(tok, "mod4")) {
				*mods |= WLR_MODIFIER_LOGO;
			} else if (!strcasecmp(tok, "shift")) {
				*mods |= WLR_MODIFIER_SHIFT;
			} else if (!strcasecmp(tok, "ctrl") || !strcasecmp(tok, "control")) {
				*mods |= WLR_MODIFIER_CTRL;
			} else if (!strcasecmp(tok, "alt") || !strcasecmp(tok, "mod1")) {
				*mods |= WLR_MODIFIER_ALT;
			} else if (!strcasecmp(tok, "altgr") || !strcasecmp(tok, "mod5")) {
				*mods |= WLR_MODIFIER_MOD5;
			} else {
				return false;
			}
			continue;
		}
		xkb_keysym_t ks = xkb_keysym_from_name(tok, XKB_KEYSYM_NO_FLAGS);
		if (ks == XKB_KEY_NoSymbol) {
			ks = xkb_keysym_from_name(tok, XKB_KEYSYM_CASE_INSENSITIVE);
		}
		*sym = xkb_keysym_to_lower(ks);
	}
	return *sym != XKB_KEY_NoSymbol;
}

/* "workspace 3" / "exec foot" / "close" ... */
static bool parse_action(const char *v, struct wz_binding *b) {
	static const struct {
		const char *name;
		enum wz_action action;
	} names[] = {
		{ "none", ACT_NONE }, { "exec", ACT_EXEC }, { "terminal", ACT_TERMINAL },
		{ "launcher", ACT_LAUNCHER }, { "close", ACT_CLOSE },
		{ "maximize", ACT_MAXIMIZE }, { "fullscreen", ACT_FULLSCREEN },
		{ "minimize", ACT_MINIMIZE }, { "expo", ACT_EXPO }, { "scale", ACT_SCALE },
		{ "cycle-windows", ACT_CYCLE }, { "workspace", ACT_WORKSPACE },
		{ "move-to-workspace", ACT_MOVE_TO_WORKSPACE }, { "zoom-in", ACT_ZOOM_IN },
		{ "zoom-out", ACT_ZOOM_OUT }, { "reload", ACT_RELOAD }, { "quit", ACT_QUIT },
		{ "hud", ACT_HUD },
	};
	char name[32];
	if (sscanf(v, "%31s", name) != 1) {
		return false;
	}
	const char *arg = v + strlen(name);
	while (isspace((unsigned char)*arg)) {
		arg++;
	}
	for (size_t i = 0; i < sizeof(names) / sizeof(names[0]); i++) {
		if (strcmp(name, names[i].name)) {
			continue;
		}
		b->action = names[i].action;
		b->arg = 0;
		b->cmd = NULL;
		switch (b->action) {
		case ACT_EXEC:
			if (!*arg) {
				return false;
			}
			b->cmd = strdup(arg);
			return true;
		case ACT_WORKSPACE:
		case ACT_MOVE_TO_WORKSPACE:
			if (!strcmp(arg, "prev") || !strcmp(arg, "left")) {
				b->arg = WS_PREV;
			} else if (!strcmp(arg, "next") || !strcmp(arg, "right")) {
				b->arg = WS_NEXT;
			} else {
				b->arg = atoi(arg) - 1; /* 1-based in the file */
				return b->arg >= 0 && b->arg < MAX_WS;
			}
			return true;
		default:
			return !*arg;
		}
	}
	return false;
}

/* Adds a binding, replacing one for the same keys. "none" removes it. */
static bool bind(struct wz_config *c, const char *keys, const char *action) {
	struct wz_binding b = { 0 };
	if (!parse_key(keys, &b.mods, &b.sym) || !parse_action(action, &b)) {
		return false;
	}
	for (int i = 0; i < c->n_bindings; i++) {
		struct wz_binding *o = &c->bindings[i];
		if (o->mods == b.mods && o->sym == b.sym) {
			free(o->cmd);
			if (b.action == ACT_NONE) {
				c->bindings[i] = c->bindings[--c->n_bindings];
			} else {
				*o = b;
			}
			return true;
		}
	}
	if (b.action != ACT_NONE) {
		c->bindings = realloc(c->bindings, sizeof(b) * (c->n_bindings + 1));
		c->bindings[c->n_bindings++] = b;
	}
	return true;
}

static void default_bindings(struct wz_config *c) {
	static const char *const defs[][2] = {
		{ "Super+Return", "terminal" }, { "Super+D", "launcher" },
		{ "Super+Q", "close" }, { "Super+Up", "maximize" },
		{ "Super+F", "fullscreen" }, { "Super+H", "minimize" },
		{ "Super+E", "expo" }, { "Super+Tab", "scale" }, { "Super+W", "scale" },
		{ "Alt+Tab", "cycle-windows" },
		{ "Super+Left", "workspace prev" }, { "Super+Right", "workspace next" },
		{ "Super+Shift+Left", "move-to-workspace prev" },
		{ "Super+Shift+Right", "move-to-workspace next" },
		{ "Ctrl+Alt+Left", "workspace prev" }, { "Ctrl+Alt+Right", "workspace next" },
		{ "Ctrl+Alt+Shift+Left", "move-to-workspace prev" },
		{ "Ctrl+Alt+Shift+Right", "move-to-workspace next" },
		{ "Super+Shift+R", "reload" }, { "Super+Shift+E", "quit" },
		{ "Super+Shift+P", "hud" },
	};
	for (size_t i = 0; i < sizeof(defs) / sizeof(defs[0]); i++) {
		bind(c, defs[i][0], defs[i][1]);
	}
	for (int i = 1; i <= MAX_WS; i++) {
		char keys[32], act[48];
		snprintf(keys, sizeof(keys), "Super+%d", i);
		snprintf(act, sizeof(act), "workspace %d", i);
		bind(c, keys, act);
		snprintf(keys, sizeof(keys), "Super+Shift+%d", i);
		snprintf(act, sizeof(act), "move-to-workspace %d", i);
		bind(c, keys, act);
	}
}

/* ------------------------------------------------------------- sections */

static bool set_effects(struct wz_config *c, const char *k, const char *v) {
	struct {
		const char *key;
		bool *field;
	} fields[] = {
		{ "wobbly", &c->fx.wobbly }, { "cube", &c->fx.cube },
		{ "cube_reflection", &c->fx.cube_reflection },
		{ "open_close", &c->fx.open_close }, { "shadows", &c->fx.shadows },
		{ "lowres_faces", &c->fx.lowres_faces },
	};
	for (size_t i = 0; i < sizeof(fields) / sizeof(fields[0]); i++) {
		if (!strcmp(k, fields[i].key)) {
			int b = parse_bool(v);
			*fields[i].field = b == 1;
			return b >= 0;
		}
	}
	return false;
}

static bool set_decorations(struct wz_config *c, const char *k, const char *v) {
	if (!strcmp(k, "mode")) {
		c->deco.server_side = !strcasecmp(v, "server");
		return c->deco.server_side || !strcasecmp(v, "client");
	}
	if (!strcmp(k, "font")) {
		free(c->deco.font);
		c->deco.font = strdup(v);
		return true;
	}
	struct {
		const char *key;
		int *field, lo, hi;
	} ints[] = {
		{ "title_height", &c->deco.title_height, 16, 64 },
		{ "border_width", &c->deco.border_width, 0, 16 },
		{ "corner_radius", &c->deco.corner_radius, 0, 24 },
	};
	for (size_t i = 0; i < sizeof(ints) / sizeof(ints[0]); i++) {
		if (!strcmp(k, ints[i].key)) {
			*ints[i].field = (int)clampd(atoi(v), ints[i].lo, ints[i].hi);
			return true;
		}
	}
	float *color = !strcmp(k, "active_color") ? c->deco.active :
		!strcmp(k, "inactive_color") ? c->deco.inactive :
		!strcmp(k, "active_text") ? c->deco.active_text :
		!strcmp(k, "inactive_text") ? c->deco.inactive_text : NULL;
	return color && parse_color(v, color);
}

static char *expand_home(const char *v) {
	const char *home = getenv("HOME");
	if (v[0] == '~' && v[1] == '/' && home) {
		size_t n = strlen(home) + strlen(v);
		char *out = malloc(n);
		snprintf(out, n, "%s%s", home, v + 1);
		return out;
	}
	return strdup(v);
}

static bool set_wallpaper(struct wz_config *c, const char *k, const char *v) {
	if (!strcmp(k, "mode")) {
		static const char *const modes[] = { "fill", "fit", "stretch", "center" };
		for (int i = 0; i < 4; i++) {
			if (!strcasecmp(v, modes[i])) {
				c->wall.mode = i;
				return true;
			}
		}
		return false;
	}
	int ws = 0;
	if (!strcmp(k, "image") || (sscanf(k, "image%d", &ws) == 1 && ws >= 1 &&
			ws <= MAX_WS)) {
		free(c->wall.image[ws]);
		c->wall.image[ws] = *v ? expand_home(v) : NULL;
		return true;
	}
	return false;
}

static void parse_file(struct wz_config *c, FILE *f, const char *path) {
	char line[1024], section[64] = "", arg[128] = "";
	struct wz_output_cfg *oc = NULL;
	int lineno = 0;
	while (fgets(line, sizeof(line), f)) {
		lineno++;
		char *l = trim(line);
		if (!*l || *l == '#' || *l == ';') {
			continue;
		}
		if (*l == '[') {
			char *end = strchr(l, ']');
			if (!end) {
				wlr_log(WLR_ERROR, "%s:%d: missing ]", path, lineno);
				continue;
			}
			*end = '\0';
			arg[0] = '\0';
			if (sscanf(l + 1, "%63s %127s", section, arg) < 1) {
				section[0] = '\0';
			}
			oc = NULL;
			if (!strcmp(section, "output")) {
				if (!arg[0]) {
					wlr_log(WLR_ERROR, "%s:%d: [output] needs a name, "
						"e.g. [output DP-1] or [output *]", path, lineno);
					section[0] = '\0';
					continue;
				}
				oc = calloc(1, sizeof(*oc));
				oc->name = strdup(arg);
				oc->enabled = oc->transform = oc->adaptive_sync = -1;
				wl_list_insert(c->outputs.prev, &oc->link);
			}
			continue;
		}
		char *eq = strchr(l, '=');
		if (!eq) {
			wlr_log(WLR_ERROR, "%s:%d: expected key = value", path, lineno);
			continue;
		}
		*eq = '\0';
		char *k = trim(l), *v = trim(eq + 1);
		/* "value ; comment", except in shell commands where ; means something */
		bool command = !strcmp(section, "autostart") || !strcmp(k, "terminal") ||
			!strcmp(k, "launcher") || (!strcmp(section, "keys") &&
			!strncmp(v, "exec", 4));
		for (char *c = v; !command && *c; c++) {
			if (*c == ';' && c > v && isspace((unsigned char)c[-1])) {
				*c = '\0';
				v = trim(v);
				break;
			}
		}
		bool ok = false;
		if (!strcmp(section, "output") && oc) {
			ok = set_output(oc, k, v);
		} else if (!strcmp(section, "mouse")) {
			ok = set_input(&c->mouse, k, v);
		} else if (!strcmp(section, "touchpad")) {
			ok = set_input(&c->touchpad, k, v);
		} else if (!strcmp(section, "keyboard")) {
			char **field = !strcmp(k, "layout") ? &c->kb.layout :
				!strcmp(k, "variant") ? &c->kb.variant :
				!strcmp(k, "options") ? &c->kb.options :
				!strcmp(k, "model") ? &c->kb.model :
				!strcmp(k, "rules") ? &c->kb.rules : NULL;
			if (field) {
				free(*field);
				*field = strdup(v);
				ok = true;
			} else if (!strcmp(k, "repeat_rate")) {
				c->kb.repeat_rate = atoi(v);
				ok = c->kb.repeat_rate >= 0;
			} else if (!strcmp(k, "repeat_delay")) {
				c->kb.repeat_delay = atoi(v);
				ok = c->kb.repeat_delay > 0;
			}
		} else if (!strcmp(section, "keys")) {
			ok = bind(c, k, v);
		} else if (!strcmp(section, "effects")) {
			ok = set_effects(c, k, v);
		} else if (!strcmp(section, "decorations")) {
			ok = set_decorations(c, k, v);
		} else if (!strcmp(section, "wallpaper")) {
			ok = set_wallpaper(c, k, v);
		} else if (!strcmp(section, "autostart") && !strcmp(k, "exec")) {
			c->autostart = realloc(c->autostart,
				sizeof(char *) * (c->n_autostart + 1));
			c->autostart[c->n_autostart++] = strdup(v);
			ok = true;
		} else if (!strcmp(section, "general")) {
			if (!strcmp(k, "terminal") || !strcmp(k, "launcher")) {
				char **field = k[0] == 't' ? &c->terminal : &c->launcher;
				free(*field);
				*field = strdup(v);
				ok = true;
			} else if (!strcmp(k, "animation_speed")) {
				c->anim_speed = clampd(atof(v), 0.1, 10);
				ok = true;
			} else if (!strcmp(k, "import_environment")) {
				c->import_environment = !strcmp(v, "auto") ? -1 : parse_bool(v);
				ok = !strcmp(v, "auto") || c->import_environment >= 0;
			} else if (!strcmp(k, "gestures") || !strcmp(k, "direct_scanout")) {
				int b = parse_bool(v);
				*(k[0] == 'g' ? &c->gestures : &c->direct_scanout) = b == 1;
				ok = b >= 0;
			} else if (!strcmp(k, "workspaces")) {
				c->workspaces = atoi(v);
				ok = c->workspaces >= 3 && c->workspaces <= MAX_WS;
				if (!ok) {
					c->workspaces = 4;
				}
			}
		} else if (!strcmp(section, "wobbly")) {
			double *field = !strcmp(k, "spring") ? &c->wob_spring :
				!strcmp(k, "anchor") ? &c->wob_anchor :
				!strcmp(k, "friction") ? &c->wob_friction : NULL;
			if (field) {
				*field = atof(v);
				ok = true;
			}
		}
		if (!ok) {
			wlr_log(WLR_ERROR, "%s:%d: ignoring '%s = %s' in [%s]", path, lineno,
				k, v, section);
		}
	}
}

static double env_double(const char *name, double def) {
	const char *v = getenv(name);
	return v && *v ? atof(v) : def;
}

/* A shell command that runs the first candidate found on PATH. */
static char *pick_command(const char *const *candidates) {
	size_t len = 64;
	for (int i = 0; candidates[i]; i++) {
		len += strlen(candidates[i]) * 2 + 64;
	}
	char *cmd = malloc(len);
	cmd[0] = '\0';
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

static char *default_path(void) {
	char buf[4096];
	const char *env = getenv("WOMPIZ_CONFIG");
	if (env) {
		return *env ? strdup(env) : NULL; /* empty: no config file */
	}
	const char *xdg = getenv("XDG_CONFIG_HOME"), *home = getenv("HOME");
	if (xdg && *xdg) {
		snprintf(buf, sizeof(buf), "%s/wompiz/config", xdg);
	} else if (home) {
		snprintf(buf, sizeof(buf), "%s/.config/wompiz/config", home);
	} else {
		return NULL;
	}
	return strdup(buf);
}

void config_free(struct wz_config *c) {
	free(c->terminal);
	free(c->launcher);
	free(c->path);
	struct wz_output_cfg *oc, *tmp;
	wl_list_for_each_safe(oc, tmp, &c->outputs, link) {
		wl_list_remove(&oc->link);
		free(oc->name);
		free(oc);
	}
	free(c->kb.rules);
	free(c->kb.model);
	free(c->kb.layout);
	free(c->kb.variant);
	free(c->kb.options);
	for (int i = 0; i < c->n_autostart; i++) {
		free(c->autostart[i]);
	}
	free(c->autostart);
	for (int i = 0; i < c->n_bindings; i++) {
		free(c->bindings[i].cmd);
	}
	free(c->bindings);
	free(c->deco.font);
	for (int i = 0; i <= MAX_WS; i++) {
		free(c->wall.image[i]);
	}
	memset(c, 0, sizeof(*c));
}

void config_load(struct wz_config *c, const char *path) {
	memset(c, 0, sizeof(*c));
	c->wob_spring = 380;
	c->wob_anchor = 30;
	c->wob_friction = 7;
	c->anim_speed = 1;
	c->import_environment = -1;
	c->gestures = true;
	c->kb.repeat_rate = 25;
	c->kb.repeat_delay = 600;
	wl_list_init(&c->outputs);
	input_cfg_defaults(&c->mouse);
	input_cfg_defaults(&c->touchpad);
	c->touchpad.tap = 1; /* what most people expect from a laptop */
	c->touchpad.dwt = 1;
	c->workspaces = 4;
	default_bindings(c);
	c->fx.wobbly = c->fx.cube = c->fx.cube_reflection = true;
	c->fx.open_close = c->fx.shadows = c->fx.lowres_faces = true;
	c->direct_scanout = true;
	c->deco.server_side = true;
	c->deco.title_height = 30;
	c->deco.border_width = 1;
	c->deco.corner_radius = 8;
	c->deco.font = strdup("Sans Bold 10");
	parse_color("2e3b4e", c->deco.active);
	parse_color("3a3a3c", c->deco.inactive);
	parse_color("ffffff", c->deco.active_text);
	parse_color("9a9a9a", c->deco.inactive_text);
	c->wall.mode = WALL_FILL;

	char *p = path ? strdup(path) : default_path();
	FILE *f = p ? fopen(p, "r") : NULL;
	if (f) {
		wlr_log(WLR_INFO, "loading config from %s", p);
		parse_file(c, f, p);
		fclose(f);
		c->path = p;
	} else {
		if (path) {
			wlr_log(WLR_ERROR, "cannot open config file %s", path);
		}
		free(p);
	}

	/* environment variables win over the file */
	c->wob_spring = env_double("WOMPIZ_WOBBLY_SPRING", c->wob_spring);
	c->wob_anchor = env_double("WOMPIZ_WOBBLY_ANCHOR", c->wob_anchor);
	c->wob_friction = env_double("WOMPIZ_WOBBLY_FRICTION", c->wob_friction);
	c->anim_speed = clampd(env_double("WOMPIZ_ANIM_SPEED", c->anim_speed), 0.1, 10);
	const char *t = getenv("WOMPIZ_TERMINAL"), *l = getenv("WOMPIZ_LAUNCHER");
	if (t && *t) {
		free(c->terminal);
		c->terminal = strdup(t);
	}
	if (l && *l) {
		free(c->launcher);
		c->launcher = strdup(l);
	}
	static const char *const terms[] = { "foot", "kitty", "alacritty", "wezterm",
		"ghostty", "konsole", "gnome-terminal", "xfce4-terminal", "xterm", NULL };
	static const char *const launchers[] = { "fuzzel", "wofi --show drun",
		"tofi-drun --drun-launch=true", "bemenu-run", "rofi -show drun", NULL };
	if (!c->terminal) {
		c->terminal = pick_command(terms);
	}
	if (!c->launcher) {
		c->launcher = pick_command(launchers);
	}
}

/* --------------------------------------------------------------- reload */

/* Re-reads the config file and applies everything that can change at run
 * time: outputs, keyboards and touchpads, key bindings, workspaces,
 * effects, decorations and wallpapers. Autostart commands only run once. */
void config_reload(struct wz_server *s) {
	struct wz_config old = s->cfg;
	/* the list head moved with the struct copy */
	if (wl_list_empty(&s->cfg.outputs)) {
		wl_list_init(&old.outputs);
	} else {
		old.outputs.next->prev = &old.outputs;
		old.outputs.prev->next = &old.outputs;
	}
	config_load(&s->cfg, s->config_arg);
	input_config_changed(s, &old);
	output_config_changed(s, &old);
	workspaces_set_count(s, s->cfg.workspaces);
	deco_config_changed(s);
	wallpaper_load(s);
	config_free(&old);
	server_damage(s);
	wlr_log(WLR_INFO, "config reloaded%s%s", s->cfg.path ? " from " : "",
		s->cfg.path ? s->cfg.path : "");
}

static int reload_timer(void *data) {
	config_reload(data);
	return 0;
}

static int watch_readable(int fd, uint32_t mask, void *data) {
	struct wz_server *s = data;
	char buf[4096] __attribute__((aligned(__alignof__(struct inotify_event))));
	char *path = s->config_arg ? strdup(s->config_arg) : default_path();
	const char *base = path ? basename(path) : "";
	bool ours = false;
	ssize_t n;
	while ((n = read(fd, buf, sizeof(buf))) > 0) {
		for (char *p = buf; p < buf + n;) {
			struct inotify_event *e = (struct inotify_event *)p;
			if (e->len && !strcmp(e->name, base)) {
				ours = true;
			}
			p += sizeof(*e) + e->len;
		}
	}
	free(path);
	if (ours) {
		/* editors write in several steps: wait until they are done */
		wl_event_source_timer_update(s->config_reload_timer, 150);
	}
	return 0;
}

/* Watches the config file's folder (editors often replace the file rather
 * than write it), so saving the file reloads it. */
void config_watch_init(struct wz_server *s) {
	s->config_watch_fd = -1;
	s->config_reload_timer = wl_event_loop_add_timer(s->loop, reload_timer, s);
	char *path = s->config_arg ? strdup(s->config_arg) : default_path();
	if (!path) {
		return;
	}
	char *dir = strdup(path);
	s->config_watch_fd = inotify_init1(IN_NONBLOCK | IN_CLOEXEC);
	if (s->config_watch_fd >= 0) {
		s->config_watch_wd = inotify_add_watch(s->config_watch_fd, dirname(dir),
			IN_CLOSE_WRITE | IN_MOVED_TO | IN_CREATE | IN_DELETE);
		if (s->config_watch_wd < 0) {
			wlr_log(WLR_INFO, "not watching %s for changes (no such folder)", path);
			close(s->config_watch_fd);
			s->config_watch_fd = -1;
		} else {
			s->config_watch_source = wl_event_loop_add_fd(s->loop, s->config_watch_fd,
				WL_EVENT_READABLE, watch_readable, s);
		}
	}
	free(dir);
	free(path);
}

void config_watch_finish(struct wz_server *s) {
	if (s->config_watch_source) {
		wl_event_source_remove(s->config_watch_source);
		s->config_watch_source = NULL;
	}
	if (s->config_reload_timer) {
		wl_event_source_remove(s->config_reload_timer);
		s->config_reload_timer = NULL;
	}
	if (s->config_watch_fd >= 0) {
		close(s->config_watch_fd);
		s->config_watch_fd = -1;
	}
}
