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
 *   [autostart]
 *   exec = waybar
 *
 * Lines starting with # or ; are comments.
 */
#define _POSIX_C_SOURCE 200809L
#include <ctype.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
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
		oc->adaptive_sync = parse_bool(v);
		return oc->adaptive_sync >= 0;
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
			} else if (!strcmp(k, "gestures")) {
				int b = parse_bool(v);
				c->gestures = b == 1;
				ok = b >= 0;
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

void config_load(struct wz_config *c, const char *path) {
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
