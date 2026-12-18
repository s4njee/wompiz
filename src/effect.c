/*
 * The effect registry (see effect.h): effects register themselves from a
 * constructor; this file keeps them in hook order, turns option text into
 * values and back, and calls their hooks.
 */
#define _POSIX_C_SOURCE 200809L
#include <ctype.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <json-c/json.h>
#include <wlr/util/log.h>
#include "wompiz.h"
#include "effect.h"

static struct wz_effect *registry[WZ_MAX_EFFECTS];
static int n_registry;

void effect_register(struct wz_effect *fx) {
	if (n_registry >= WZ_MAX_EFFECTS) {
		fprintf(stderr, "wompiz: too many effects, %s left out\n", fx->name);
		return;
	}
	fx->n_options = 0;
	while (fx->options && fx->options[fx->n_options].name) {
		fx->n_options++;
	}
	if (fx->n_options > WZ_MAX_OPTIONS) {
		fprintf(stderr, "wompiz: effect %s has too many options\n", fx->name);
		fx->n_options = WZ_MAX_OPTIONS;
	}
	/* insertion sort by hook order, then name: a stable order whatever
	 * order the constructors run in */
	int i = n_registry++;
	while (i > 0 && (registry[i - 1]->order > fx->order ||
			(registry[i - 1]->order == fx->order &&
			strcmp(registry[i - 1]->name, fx->name) > 0))) {
		registry[i] = registry[i - 1];
		i--;
	}
	registry[i] = fx;
	for (int k = 0; k < n_registry; k++) {
		registry[k]->id = k;
	}
}

int effects_count(void) {
	return n_registry;
}

struct wz_effect *effect_at(int i) {
	return i >= 0 && i < n_registry ? registry[i] : NULL;
}

struct wz_effect *effect_find(const char *name) {
	for (int i = 0; i < n_registry; i++) {
		if (!strcmp(registry[i]->name, name)) {
			return registry[i];
		}
	}
	return NULL;
}

int effect_option_index(const struct wz_effect *fx, const char *name) {
	for (int i = 0; i < fx->n_options; i++) {
		if (!strcmp(fx->options[i].name, name)) {
			return i;
		}
	}
	return -1;
}

/* ---------------------------------------------------------------- values */

static int parse_bool_text(const char *v) {
	const char *yes[] = { "yes", "true", "on", "1" }, *no[] = { "no", "false", "off", "0" };
	for (int i = 0; i < 4; i++) {
		if (!strcasecmp(v, yes[i])) {
			return 1;
		}
		if (!strcasecmp(v, no[i])) {
			return 0;
		}
	}
	return -1;
}

bool option_parse(const struct wz_option *opt, const char *text, union wz_value *out) {
	char *end;
	switch (opt->type) {
	case WZ_OPT_BOOL: {
		int b = parse_bool_text(text);
		if (b < 0) {
			return false;
		}
		out->b = b;
		return true;
	}
	case WZ_OPT_INT: {
		long l = strtol(text, &end, 10);
		if (end == text || *end || l < opt->min || l > opt->max) {
			return false;
		}
		out->i = l;
		return true;
	}
	case WZ_OPT_FLOAT: {
		double d = strtod(text, &end);
		if (end == text || *end || !isfinite(d) || d < opt->min || d > opt->max) {
			return false;
		}
		out->f = d;
		return true;
	}
	case WZ_OPT_COLOR: {
		unsigned r, g, b;
		if (strlen(text) != 7 || sscanf(text, "#%2x%2x%2x", &r, &g, &b) != 3) {
			return false;
		}
		out->color[0] = r / 255.0f;
		out->color[1] = g / 255.0f;
		out->color[2] = b / 255.0f;
		return true;
	}
	case WZ_OPT_CHOICE:
		for (int i = 0; opt->choices && opt->choices[i]; i++) {
			if (!strcasecmp(text, opt->choices[i])) {
				out->s = strdup(opt->choices[i]);
				return true;
			}
		}
		return false;
	case WZ_OPT_STRING:
		out->s = strdup(text);
		return true;
	}
	return false;
}

void option_format(const struct wz_option *opt, const union wz_value *v, char *buf,
		size_t len) {
	switch (opt->type) {
	case WZ_OPT_BOOL:
		snprintf(buf, len, "%s", v->b ? "yes" : "no");
		break;
	case WZ_OPT_INT:
		snprintf(buf, len, "%d", v->i);
		break;
	case WZ_OPT_FLOAT:
		snprintf(buf, len, "%g", v->f);
		break;
	case WZ_OPT_COLOR:
		snprintf(buf, len, "#%02x%02x%02x", (int)lround(v->color[0] * 255),
			(int)lround(v->color[1] * 255), (int)lround(v->color[2] * 255));
		break;
	case WZ_OPT_CHOICE:
	case WZ_OPT_STRING:
		snprintf(buf, len, "%s", v->s ? v->s : "");
		break;
	}
}

void option_value_free(const struct wz_option *opt, union wz_value *v) {
	if (opt->type == WZ_OPT_STRING || opt->type == WZ_OPT_CHOICE) {
		free(v->s);
		v->s = NULL;
	}
}

void option_value_copy(const struct wz_option *opt, union wz_value *dst,
		const union wz_value *src) {
	*dst = *src;
	if ((opt->type == WZ_OPT_STRING || opt->type == WZ_OPT_CHOICE) && src->s) {
		dst->s = strdup(src->s);
	}
}

/* ----------------------------------------------------------------- state */

bool fx_on(struct wz_server *s, const struct wz_effect *fx) {
	return fx && s->cfg.fx[fx->id].on > 0;
}

const union wz_value *fx_opt(struct wz_server *s, const struct wz_effect *fx, int i) {
	return &s->cfg.fx[fx->id].v[i];
}

double fx_num(struct wz_server *s, const struct wz_effect *fx, int i) {
	const union wz_value *v = fx_opt(s, fx, i);
	switch (fx->options[i].type) {
	case WZ_OPT_INT:
		return v->i;
	case WZ_OPT_FLOAT:
		return v->f;
	case WZ_OPT_BOOL:
		return v->b;
	default:
		return 0;
	}
}

bool fx_bool(struct wz_server *s, const struct wz_effect *fx, int i) {
	return fx_opt(s, fx, i)->b;
}

void **fx_window_data(struct wz_view *v, const struct wz_effect *fx) {
	return &v->fx_data[fx->id];
}

void wz_paint_scale_about(struct wz_window_paint *wp, double s, double ox, double oy,
		double tx, double ty) {
	/* T(p) = s (p - o) + t, applied after the current m */
	double *m = wp->m;
	for (int i = 0; i < 6; i++) {
		m[i] *= s;
	}
	m[4] += tx - s * ox;
	m[5] += ty - s * oy;
}

bool wz_paint_is_identity(const struct wz_window_paint *wp) {
	const double *m = wp->m;
	return m[0] == 1 && m[1] == 0 && m[2] == 0 && m[3] == 1 && m[4] == 0 && m[5] == 0 &&
		!wp->deform.eval;
}

/* -------------------------------------------------------------- dispatch */

#define EACH_ON(s, fx) \
	for (int _i = 0; _i < n_registry; _i++) \
		for (struct wz_effect *fx = registry[_i]; fx; fx = NULL) \
			if (fx_on(s, fx))

void effects_init(struct wz_server *s) {
	for (int i = 0; i < n_registry; i++) {
		if (registry[i]->init) {
			registry[i]->init(s);
		}
	}
	effects_configure(s);
}

void effects_finish(struct wz_server *s) {
	for (int i = n_registry - 1; i >= 0; i--) {
		if (registry[i]->finish) {
			registry[i]->finish(s);
		}
	}
}

void effects_configure(struct wz_server *s) {
	for (int i = 0; i < n_registry; i++) {
		if (registry[i]->configure) {
			registry[i]->configure(s);
		}
	}
	server_damage(s);
}

bool effects_tick(struct wz_server *s, double dt) {
	bool busy = false;
	EACH_ON(s, fx) {
		if (fx->tick) {
			busy |= fx->tick(s, dt);
		}
	}
	return busy;
}

bool effects_any_active(struct wz_server *s) {
	EACH_ON(s, fx) {
		if (fx->active && fx->active(s)) {
			return true;
		}
	}
	return false;
}

void effects_modifiers(struct wz_server *s, uint32_t mods) {
	EACH_ON(s, fx) {
		if (fx->modifiers) {
			fx->modifiers(s, mods);
		}
	}
}

struct wz_effect *effects_ws_animator(struct wz_server *s) {
	EACH_ON(s, fx) {
		if (fx->switches_workspaces) {
			return fx;
		}
	}
	return NULL;
}

void effects_window_event(struct wz_server *s, struct wz_view *v,
		enum wz_window_event_type type, double x, double y) {
	struct wz_window_event e = { .type = type, .x = x, .y = y };
	for (int i = 0; i < n_registry; i++) {
		struct wz_effect *fx = registry[i];
		/* per-window data is freed even by effects that are off */
		if (fx->window_event && (fx_on(s, fx) || type == WZ_WIN_DESTROY)) {
			fx->window_event(s, v, &e);
		}
	}
}

void effects_paint_window(const struct wz_paint_ctx *pc, struct wz_view *v,
		struct wz_window_paint *wp) {
	EACH_ON(pc->server, fx) {
		if (fx->paint_window) {
			fx->paint_window(pc, v, wp);
		}
	}
}

bool effects_button(struct wz_server *s, const struct wlr_pointer_button_event *e,
		uint32_t mods) {
	if (s->grab_effect) {
		return s->grab_effect->button && s->grab_effect->button(s, e, mods);
	}
	EACH_ON(s, fx) {
		if (fx->button && fx->button(s, e, mods)) {
			return true;
		}
	}
	return false;
}

bool effects_motion(struct wz_server *s, uint32_t time) {
	if (s->grab_effect) {
		return s->grab_effect->motion && s->grab_effect->motion(s, time);
	}
	EACH_ON(s, fx) {
		if (fx->motion && fx->motion(s, time)) {
			return true;
		}
	}
	return false;
}

bool effects_axis(struct wz_server *s, const struct wlr_pointer_axis_event *e,
		uint32_t mods) {
	EACH_ON(s, fx) {
		if (fx->axis && fx->axis(s, e, mods)) {
			return true;
		}
	}
	return false;
}

bool effects_key(struct wz_server *s, uint32_t sym, uint32_t mods) {
	EACH_ON(s, fx) {
		if (fx->key && fx->key(s, sym, mods)) {
			return true;
		}
	}
	return false;
}

void effects_cancel(struct wz_server *s) {
	for (int i = 0; i < n_registry; i++) {
		if (registry[i]->cancel) {
			registry[i]->cancel(s);
		}
	}
}

void effects_workspace_changed(struct wz_server *s) {
	EACH_ON(s, fx) {
		if (fx->workspace_changed) {
			fx->workspace_changed(s);
		}
	}
	ipc_event_workspace(s);
}

void effects_output_destroy(struct wz_output *o) {
	for (int i = 0; i < n_registry; i++) {
		if (registry[i]->output_destroy) {
			registry[i]->output_destroy(o);
		}
	}
}

struct wz_effect *effect_for_action(const char *name) {
	for (int i = 0; i < n_registry; i++) {
		for (int k = 0; registry[i]->actions && registry[i]->actions[k]; k++) {
			if (!strcmp(registry[i]->actions[k], name)) {
				return registry[i];
			}
		}
	}
	return NULL;
}

bool effects_action(struct wz_server *s, const char *name, const char *arg) {
	struct wz_effect *fx = effect_for_action(name);
	return fx && fx_on(s, fx) && fx->action && fx->action(s, name, arg);
}

struct wz_effect *effects_output_painter(struct wz_output *o, float key[4]) {
	o->face_flags = 0;
	EACH_ON(o->server, fx) {
		if (fx->faces && fx->paint_output && fx->faces(o, key)) {
			return fx;
		}
	}
	return NULL;
}

/* --------------------------------------------------------------- runtime */

bool effect_set(struct wz_server *s, const char *effect, const char *option,
		const char *value, const char **err) {
	struct wz_effect *fx = effect_find(effect);
	if (!fx) {
		*err = "no such effect";
		return false;
	}
	struct wz_fx_cfg *fc = &s->cfg.fx[fx->id];
	if (!option || !strcmp(option, "enabled")) {
		int b = parse_bool_text(value);
		if (b < 0) {
			*err = "want yes or no";
			return false;
		}
		fc->on = b;
	} else {
		int i = effect_option_index(fx, option);
		if (i < 0) {
			*err = "no such option";
			return false;
		}
		union wz_value v;
		if (!option_parse(&fx->options[i], value, &v)) {
			*err = "invalid value";
			return false;
		}
		option_value_free(&fx->options[i], &fc->v[i]);
		fc->v[i] = v;
	}
	effects_configure(s);
	ipc_event_effect(s, fx);
	return true;
}

static const char *type_name(enum wz_opt_type t) {
	switch (t) {
	case WZ_OPT_BOOL:
		return "bool";
	case WZ_OPT_INT:
		return "int";
	case WZ_OPT_FLOAT:
		return "float";
	case WZ_OPT_COLOR:
		return "color";
	case WZ_OPT_STRING:
		return "string";
	case WZ_OPT_CHOICE:
		return "choice";
	}
	return "?";
}

static struct json_object *number_json(double d) {
	char buf[32];
	snprintf(buf, sizeof(buf), "%g", d); /* 0.55, not 0.55000000000000004 */
	return json_object_new_double_s(d, buf);
}

static struct json_object *value_json(const struct wz_option *opt,
		const union wz_value *v) {
	char buf[256];
	switch (opt->type) {
	case WZ_OPT_BOOL:
		return json_object_new_boolean(v->b);
	case WZ_OPT_INT:
		return json_object_new_int(v->i);
	case WZ_OPT_FLOAT:
		return number_json(v->f);
	default:
		option_format(opt, v, buf, sizeof(buf));
		return json_object_new_string(buf);
	}
}

struct json_object *effect_json(struct wz_server *s, const struct wz_effect *fx) {
	struct json_object *e = json_object_new_object();
	json_object_object_add(e, "name", json_object_new_string(fx->name));
	json_object_object_add(e, "label", json_object_new_string(fx->label));
	json_object_object_add(e, "description", json_object_new_string(fx->description));
	json_object_object_add(e, "category", json_object_new_string(fx->category));
	json_object_object_add(e, "enabled", json_object_new_boolean(fx_on(s, fx)));
	json_object_object_add(e, "default", json_object_new_boolean(fx->default_on));
	struct json_object *opts = json_object_new_array();
	for (int i = 0; i < fx->n_options; i++) {
		const struct wz_option *o = &fx->options[i];
		struct json_object *j = json_object_new_object();
		json_object_object_add(j, "name", json_object_new_string(o->name));
		json_object_object_add(j, "label", json_object_new_string(o->label));
		json_object_object_add(j, "description",
			json_object_new_string(o->description ? o->description : ""));
		json_object_object_add(j, "type", json_object_new_string(type_name(o->type)));
		json_object_object_add(j, "default", json_object_new_string(o->def));
		if (o->type == WZ_OPT_INT || o->type == WZ_OPT_FLOAT) {
			json_object_object_add(j, "min", number_json(o->min));
			json_object_object_add(j, "max", number_json(o->max));
		}
		if (o->type == WZ_OPT_CHOICE) {
			struct json_object *c = json_object_new_array();
			for (int k = 0; o->choices && o->choices[k]; k++) {
				json_object_array_add(c, json_object_new_string(o->choices[k]));
			}
			json_object_object_add(j, "choices", c);
		}
		json_object_object_add(j, "value", value_json(o, fx_opt(s, fx, i)));
		json_object_array_add(opts, j);
	}
	json_object_object_add(e, "options", opts);
	char status[128] = "";
	if (fx->status) {
		fx->status(s, status, sizeof(status));
	}
	json_object_object_add(e, "status", json_object_new_string(status));
	return e;
}

char *effects_json(struct wz_server *s) {
	struct json_object *arr = json_object_new_array();
	for (int i = 0; i < n_registry; i++) {
		json_object_array_add(arr, effect_json(s, registry[i]));
	}
	char *out = strdup(json_object_to_json_string_ext(arr, JSON_C_TO_STRING_PLAIN));
	json_object_put(arr);
	return out;
}

/* "wompiz -E": the effects as the config file sets them, without a
 * compositor (the settings app works while wompiz isn't running). */
int effects_print(const char *config_path) {
	struct wz_server *s = calloc(1, sizeof(*s));
	config_load(&s->cfg, config_path);
	struct json_object *res = json_object_new_object();
	json_object_object_add(res, "ok", json_object_new_boolean(true));
	struct json_object *arr = json_object_new_array();
	for (int i = 0; i < n_registry; i++) {
		json_object_array_add(arr, effect_json(s, registry[i]));
	}
	json_object_object_add(res, "effects", arr);
	char *path = s->cfg.path ? strdup(s->cfg.path) : config_default_path();
	if (path) {
		json_object_object_add(res, "config", json_object_new_string(path));
	}
	free(path);
	puts(json_object_to_json_string_ext(res, JSON_C_TO_STRING_PLAIN));
	json_object_put(res);
	config_free(&s->cfg);
	free(s);
	return 0;
}

/* ---------------------------------------------------------------- config */

/* Fills unset values with defaults and WOMPIZ_EFFECT_OPTION overrides. */
void effects_config_finish(struct wz_config *c) {
	for (int i = 0; i < n_registry; i++) {
		struct wz_effect *fx = registry[i];
		struct wz_fx_cfg *fc = &c->fx[i];
		if (fc->on < 0) {
			fc->on = fx->default_on;
		}
		for (int k = 0; k < fx->n_options; k++) {
			const struct wz_option *o = &fx->options[k];
			char env[128];
			snprintf(env, sizeof(env), "WOMPIZ_%s_%s", fx->name, o->name);
			for (char *p = env; *p; p++) {
				*p = toupper((unsigned char)*p);
			}
			const char *ev = getenv(env);
			union wz_value v;
			if (ev && *ev) {
				if (option_parse(o, ev, &v)) {
					if (fc->set[k]) {
						option_value_free(o, &fc->v[k]);
					}
					fc->v[k] = v;
					fc->set[k] = true;
				} else {
					wlr_log(WLR_ERROR, "%s: invalid value '%s'", env, ev);
				}
			}
			if (!fc->set[k]) {
				if (!option_parse(o, o->def, &fc->v[k])) {
					wlr_log(WLR_ERROR, "effect %s: bad default for %s", fx->name,
						o->name);
					memset(&fc->v[k], 0, sizeof(fc->v[k]));
				}
				fc->set[k] = true;
			}
		}
	}
}

void effects_config_init(struct wz_config *c) {
	for (int i = 0; i < WZ_MAX_EFFECTS; i++) {
		c->fx[i].on = -1;
	}
}

void effects_config_free(struct wz_config *c) {
	for (int i = 0; i < n_registry; i++) {
		for (int k = 0; k < registry[i]->n_options; k++) {
			if (c->fx[i].set[k]) {
				option_value_free(&registry[i]->options[k], &c->fx[i].v[k]);
			}
		}
	}
}

bool effects_config_equal(const struct wz_config *a, const struct wz_config *b) {
	for (int i = 0; i < n_registry; i++) {
		if (a->fx[i].on != b->fx[i].on) {
			return false;
		}
		for (int k = 0; k < registry[i]->n_options; k++) {
			char x[256], y[256];
			option_format(&registry[i]->options[k], &a->fx[i].v[k], x, sizeof(x));
			option_format(&registry[i]->options[k], &b->fx[i].v[k], y, sizeof(y));
			if (strcmp(x, y)) {
				return false;
			}
		}
	}
	return true;
}

/* A config line in [effects] or [EFFECT]. 1: used, 0: invalid value,
 * -1: not an effect key. */
int effects_config_line(struct wz_config *c, const char *section, const char *key,
		const char *value) {
	if (!strcmp(section, "effects")) {
		struct wz_effect *fx = effect_find(key);
		if (!fx) {
			return -1;
		}
		int b = parse_bool_text(value);
		if (b < 0) {
			return 0;
		}
		c->fx[fx->id].on = b;
		return 1;
	}
	struct wz_effect *fx = effect_find(section);
	if (!fx) {
		return -1;
	}
	int k = effect_option_index(fx, key);
	if (k < 0) {
		return -1;
	}
	union wz_value v;
	if (!option_parse(&fx->options[k], value, &v)) {
		return 0;
	}
	struct wz_fx_cfg *fc = &c->fx[fx->id];
	if (fc->set[k]) {
		option_value_free(&fx->options[k], &fc->v[k]);
	}
	fc->v[k] = v;
	fc->set[k] = true;
	return 1;
}
