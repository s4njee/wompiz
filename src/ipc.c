/*
 * Control socket for scripting wompiz: wompizctl, the settings app and the
 * tests use it.
 *
 * The socket lives at $XDG_RUNTIME_DIR/wompiz.$WAYLAND_DISPLAY.sock and its
 * path is exported to clients as $WOMPIZ_SOCK. Send one request per line;
 * every request gets exactly one reply line.
 *
 * A line starting with "{" is a JSON request, answered with a JSON object
 * ({"ok": true, ...} or {"ok": false, "error": "..."}):
 *
 *   {"command": "windows"}                     every window, as objects
 *   {"command": "outputs"} / {"command": "state"}
 *   {"command": "effects"}                     effects, option schemas, values
 *   {"command": "set", "effect": E, "option": O, "value": V}
 *                                              change an option (not saved;
 *                                              without option: on/off)
 *   {"command": "workspace", "index": N}
 *   {"command": "action", "name": "expo", "arg": "toggle"}
 *   {"command": "reload"}
 *   {"command": "subscribe", "events": ["workspace", "window", "effect",
 *    "config"]}                                then one JSON line per event
 *
 * Other lines are text commands, answered "ok ..." or "error ...":
 *
 *   effects                 "ok [...]": the effects as JSON, as above
 *   effect NAME on|off|toggle   turn an effect on or off (not saved)
 *   set EFFECT OPTION VALUE change an effect's option (not saved)
 *   subscribe [TYPE...]     "ok", then events as JSON lines
 *   ACTION [ARG]            an effect's action: expo|scale|hud on|off|toggle,
 *                           zoom F, zoom-in, zoom-out, cube ANGLE|release
 *   workspace N             go to workspace N (0-based), rotating the cube
 *   rotate left|right       rotate the cube one face
 *   windows                 "ok N" then N lines: ws x y w h mapped flags title
 *                           (flags: f focused, m minimized, M maximized,
 *                           F fullscreen, - none)
 *   state                   "ok key=value ...": ws workspaces, the effects'
 *                           state (expo scale zoom hud), locked cursor
 *                           idle_inhibited, and focus=TITLE last
 *   move X Y TITLE          put a window's top-left corner at X,Y
 *   minimize TITLE / activate TITLE
 *   warp X Y                move the cursor
 *   outputs                 "ok N" then: name x y w h scale transform enabled
 *   output-add W H          add a virtual output (headless backend only)
 *   output-remove NAME      unplug an output
 *   reload                  re-read the config file
 *   fullscreen TITLE        toggle a window's fullscreen state
 *   damage                  redraw everything (tests compare against it)
 *   stats                   "ok N" then per output: name frames=N
 *                           partial=N scanouts=N skipped=N mode=M damage=F
 *                           face_res=F
 *                           cpu_ms=F gpu_ms=F gpu_faces_ms=F (gpu: -1 if
 *                           the GPU can't time itself)
 *   idle                    replies once no animation is running
 *   quit                    exit the compositor
 */
#define _GNU_SOURCE
#include <errno.h>
#include <json-c/json.h>
#include <stdarg.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>
#include <xkbcommon/xkbcommon.h>
#include <wlr/util/log.h>
#include "wompiz.h"

struct ipc_client {
	struct wl_list link;
	int fd;
	struct wl_event_source *source;
	char buf[1024];
	size_t len;
	bool waiting_idle;
	bool eof; /* peer finished sending; close once everything is answered */
	bool dead; /* a write failed: closed at the next chance */
	uint32_t events; /* subscribed event types (EV_*), 0 = none */
	uint64_t idle_after; /* reply once tick_count passes this */
};

static struct {
	struct wz_server *server;
	int fd;
	struct wl_event_source *source;
	char path[108];
	struct wl_list clients;
	uint64_t tick_count;
} ipc = { .fd = -1 };

enum {
	EV_WORKSPACE = 1 << 0,
	EV_WINDOW = 1 << 1,
	EV_EFFECT = 1 << 2,
	EV_CONFIG = 1 << 3,
	EV_ALL = (1 << 4) - 1,
};
static const char *const event_names[] = { "workspace", "window", "effect", "config" };

static void client_destroy(struct ipc_client *c) {
	wl_list_remove(&c->link);
	wl_event_source_remove(c->source);
	close(c->fd);
	free(c);
}

static void send_all(struct ipc_client *c, const char *data, size_t n) {
	/* replies are small and clients read them: a blocking write is fine */
	while (n > 0 && !c->dead) {
		ssize_t w = send(c->fd, data, n, MSG_NOSIGNAL);
		if (w < 0 && errno == EINTR) {
			continue;
		}
		if (w <= 0) {
			wlr_log(WLR_DEBUG, "ipc: write failed: %s", strerror(errno));
			c->dead = true;
			return;
		}
		data += w;
		n -= w;
	}
}

/* prefix, then text, then a newline: for replies of any length */
static void reply_text(struct ipc_client *c, const char *prefix, const char *text) {
	send_all(c, prefix, strlen(prefix));
	send_all(c, text, strlen(text));
	send_all(c, "\n", 1);
}

static void reply_json(struct ipc_client *c, struct json_object *obj) {
	reply_text(c, "", json_object_to_json_string_ext(obj, JSON_C_TO_STRING_PLAIN));
	json_object_put(obj);
}

static void reply(struct ipc_client *c, const char *fmt, ...) {
	char line[512];
	va_list ap;
	va_start(ap, fmt);
	int n = vsnprintf(line, sizeof(line) - 1, fmt, ap);
	va_end(ap);
	if (n < 0) {
		return;
	}
	if (n > (int)sizeof(line) - 2) {
		n = sizeof(line) - 2;
	}
	line[n++] = '\n';
	send_all(c, line, n);
}

static struct wz_view *find_view(const char *title) {
	struct wz_view *v;
	wl_list_for_each(v, &ipc.server->views, link) {
		if (v->mapped && title && !strcmp(view_title(v), title)) {
			return v;
		}
	}
	return NULL;
}

static void list_windows(struct ipc_client *c) {
	struct wz_server *s = ipc.server;
	int n = 0;
	struct wz_view *v;
	wl_list_for_each(v, &s->views, link) {
		n++;
	}
	reply(c, "ok %d", n);
	struct wz_view *focus = focused_view(s);
	wl_list_for_each(v, &s->views, link) {
		struct wlr_box g = view_geo(v); /* the frame, decorations included */
		char flags[8], *f = flags;
		if (v == focus) {
			*f++ = 'f';
		}
		if (v->minimized) {
			*f++ = 'm';
		}
		if (v->maximized) {
			*f++ = 'M';
		}
		if (v->fullscreen) {
			*f++ = 'F';
		}
		if (f == flags) {
			*f++ = '-';
		}
		*f = '\0';
		reply(c, "%d %d %d %d %d %d %s %s", v->ws, g.x, g.y,
			g.width, g.height, v->mapped, flags, view_title(v));
	}
}

static void list_stats(struct ipc_client *c) {
	struct wz_server *s = ipc.server;
	reply(c, "ok %d", wl_list_length(&s->outputs));
	struct wz_output *o;
	wl_list_for_each(o, &s->outputs, link) {
		const struct wz_frame_stats *st = &o->stats;
		bool timed = render_gpu_timing();
		reply(c, "%s frames=%llu partial=%llu scanouts=%llu skipped=%llu mode=%s "
			"damage=%.3f face_res=%.2f cpu_ms=%.3f gpu_ms=%.3f gpu_faces_ms=%.3f",
			o->wlr_output->name, (unsigned long long)st->frames,
			(unsigned long long)st->partial, (unsigned long long)st->scanouts,
			(unsigned long long)st->skipped, st->mode, st->damage, o->face_res, st->cpu_ms,
			timed ? st->gpu_ms : -1, timed ? st->gpu_faces_ms : -1);
	}
}

static void list_outputs(struct ipc_client *c) {
	struct wz_server *s = ipc.server;
	reply(c, "ok %d", wl_list_length(&s->outputs));
	struct wz_output *o;
	wl_list_for_each(o, &s->outputs, link) {
		struct wlr_output *wo = o->wlr_output;
		reply(c, "%s %d %d %d %d %.2f %s %d", wo->name, o->box.x, o->box.y,
			o->box.width, o->box.height, wo->scale,
			output_transform_name(wo->transform), wo->enabled);
	}
}

/* ------------------------------------------------------------------ JSON */

static struct json_object *window_json(struct wz_view *v) {
	struct wz_server *s = ipc.server;
	struct json_object *o = json_object_new_object();
	struct wlr_box g = view_geo(v);
	const char *app = v->xdg ? v->xdg->app_id : v->xw->class;
	json_object_object_add(o, "id", json_object_new_int64(v->id));
	json_object_object_add(o, "title", json_object_new_string(view_title(v)));
	json_object_object_add(o, "app_id", json_object_new_string(app ? app : ""));
	json_object_object_add(o, "workspace", json_object_new_int(v->ws));
	json_object_object_add(o, "x", json_object_new_int(g.x));
	json_object_object_add(o, "y", json_object_new_int(g.y));
	json_object_object_add(o, "width", json_object_new_int(g.width));
	json_object_object_add(o, "height", json_object_new_int(g.height));
	json_object_object_add(o, "mapped", json_object_new_boolean(v->mapped));
	json_object_object_add(o, "focused", json_object_new_boolean(focused_view(s) == v));
	json_object_object_add(o, "minimized", json_object_new_boolean(v->minimized));
	json_object_object_add(o, "maximized", json_object_new_boolean(v->maximized));
	json_object_object_add(o, "fullscreen", json_object_new_boolean(v->fullscreen));
	json_object_object_add(o, "xwayland", json_object_new_boolean(v->xw != NULL));
	json_object_object_add(o, "opacity", json_object_new_double(v->opacity));
	return o;
}

static struct json_object *output_json(struct wz_output *o) {
	struct wlr_output *wo = o->wlr_output;
	struct json_object *j = json_object_new_object();
	json_object_object_add(j, "name", json_object_new_string(wo->name));
	json_object_object_add(j, "x", json_object_new_int(o->box.x));
	json_object_object_add(j, "y", json_object_new_int(o->box.y));
	json_object_object_add(j, "width", json_object_new_int(o->box.width));
	json_object_object_add(j, "height", json_object_new_int(o->box.height));
	json_object_object_add(j, "scale", json_object_new_double(wo->scale));
	json_object_object_add(j, "transform",
		json_object_new_string(output_transform_name(wo->transform)));
	json_object_object_add(j, "enabled", json_object_new_boolean(wo->enabled));
	return j;
}

/* "expo=1 zoom=1.00" -> { "expo": "1", "zoom": "1.00" } in obj */
static void add_status(struct json_object *obj, const char *status) {
	char buf[512];
	snprintf(buf, sizeof(buf), "%s", status);
	for (char *save, *kv = strtok_r(buf, " ", &save); kv; kv = strtok_r(NULL, " ", &save)) {
		char *eq = strchr(kv, '=');
		if (eq) {
			*eq = '\0';
			json_object_object_add(obj, kv, json_object_new_string(eq + 1));
		}
	}
}

static void effects_status(struct wz_server *s, char *buf, size_t len) {
	buf[0] = '\0';
	for (int i = 0; i < effects_count(); i++) {
		struct wz_effect *fx = effect_at(i);
		char one[128] = "";
		if (fx->status) {
			fx->status(s, one, sizeof(one));
		}
		if (one[0] && strlen(buf) + strlen(one) + 2 < len) {
			strcat(buf, one);
			strcat(buf, " ");
		}
	}
}

static struct json_object *state_json(struct wz_server *s) {
	struct json_object *o = json_object_new_object();
	struct wz_view *f = focused_view(s);
	json_object_object_add(o, "workspace", json_object_new_int(s->ws));
	json_object_object_add(o, "workspaces", json_object_new_int(s->num_ws));
	json_object_object_add(o, "locked", json_object_new_boolean(s->locked));
	json_object_object_add(o, "focus", f ? json_object_new_int64(f->id) : NULL);
	char st[512];
	effects_status(s, st, sizeof(st));
	struct json_object *fx = json_object_new_object();
	add_status(fx, st);
	json_object_object_add(o, "effects", fx);
	return o;
}

static struct json_object *ok_json(void) {
	struct json_object *o = json_object_new_object();
	json_object_object_add(o, "ok", json_object_new_boolean(true));
	return o;
}

static struct json_object *error_json(const char *msg) {
	struct json_object *o = json_object_new_object();
	json_object_object_add(o, "ok", json_object_new_boolean(false));
	json_object_object_add(o, "error", json_object_new_string(msg));
	return o;
}

static const char *jstr(struct json_object *req, const char *key) {
	struct json_object *v;
	return json_object_object_get_ex(req, key, &v) && json_object_is_type(v, json_type_string) ?
		json_object_get_string(v) : NULL;
}

/* An option value from JSON in config-file syntax. */
static void value_text(struct json_object *v, char *buf, size_t len) {
	switch (json_object_get_type(v)) {
	case json_type_boolean:
		snprintf(buf, len, "%s", json_object_get_boolean(v) ? "yes" : "no");
		break;
	case json_type_int:
		snprintf(buf, len, "%lld", (long long)json_object_get_int64(v));
		break;
	case json_type_double:
		snprintf(buf, len, "%.17g", json_object_get_double(v));
		break;
	case json_type_string:
		snprintf(buf, len, "%s", json_object_get_string(v));
		break;
	default:
		buf[0] = '\0';
		break;
	}
}

static uint32_t parse_events(struct json_object *arr) {
	if (!arr || !json_object_is_type(arr, json_type_array)) {
		return EV_ALL;
	}
	uint32_t mask = 0;
	for (size_t i = 0; i < json_object_array_length(arr); i++) {
		const char *name = json_object_get_string(json_object_array_get_idx(arr, i));
		for (int k = 0; name && k < 4; k++) {
			if (!strcmp(name, event_names[k])) {
				mask |= 1u << k;
			}
		}
	}
	return mask;
}

static void run_json(struct ipc_client *c, const char *line) {
	struct wz_server *s = ipc.server;
	struct json_object *req = json_tokener_parse(line);
	const char *cmd = req ? jstr(req, "command") : NULL;
	if (!cmd) {
		reply_json(c, error_json(req ? "no command" : "invalid JSON"));
		json_object_put(req);
		return;
	}
	struct json_object *res = NULL;
	if (!strcmp(cmd, "windows")) {
		res = ok_json();
		struct json_object *arr = json_object_new_array();
		struct wz_view *v;
		wl_list_for_each(v, &s->views, link) {
			json_object_array_add(arr, window_json(v));
		}
		json_object_object_add(res, "windows", arr);
	} else if (!strcmp(cmd, "outputs")) {
		res = ok_json();
		struct json_object *arr = json_object_new_array();
		struct wz_output *o;
		wl_list_for_each(o, &s->outputs, link) {
			json_object_array_add(arr, output_json(o));
		}
		json_object_object_add(res, "outputs", arr);
	} else if (!strcmp(cmd, "state")) {
		res = state_json(s);
		json_object_object_add(res, "ok", json_object_new_boolean(true));
	} else if (!strcmp(cmd, "effects")) {
		res = ok_json();
		struct json_object *arr = json_object_new_array();
		for (int i = 0; i < effects_count(); i++) {
			json_object_array_add(arr, effect_json(s, effect_at(i)));
		}
		json_object_object_add(res, "effects", arr);
		if (s->cfg.path) {
			json_object_object_add(res, "config", json_object_new_string(s->cfg.path));
		}
	} else if (!strcmp(cmd, "set")) {
		const char *effect = jstr(req, "effect"), *option = jstr(req, "option");
		struct json_object *jv;
		char value[256];
		const char *err = "want effect and value";
		if (effect && json_object_object_get_ex(req, "value", &jv)) {
			value_text(jv, value, sizeof(value));
			res = effect_set(s, effect, option, value, &err) ? ok_json() : NULL;
		}
		if (!res) {
			res = error_json(err);
		}
	} else if (!strcmp(cmd, "workspace")) {
		struct json_object *jv;
		if (json_object_object_get_ex(req, "index", &jv)) {
			workspace_switch(s, json_object_get_int(jv), NULL);
			res = ok_json();
		} else {
			res = error_json("want index");
		}
	} else if (!strcmp(cmd, "action")) {
		const char *name = jstr(req, "name");
		res = name && effects_action(s, name, jstr(req, "arg")) ? ok_json() :
			error_json("no such action, or its effect is off");
	} else if (!strcmp(cmd, "reload")) {
		config_reload(s);
		res = ok_json();
	} else if (!strcmp(cmd, "subscribe")) {
		struct json_object *ev = NULL;
		json_object_object_get_ex(req, "events", &ev);
		c->events |= parse_events(ev);
		res = ok_json();
	} else {
		res = error_json("unknown command");
	}
	json_object_put(req);
	reply_json(c, res);
}

/* ---------------------------------------------------------------- events */

static void broadcast(uint32_t type, struct json_object *ev) {
	const char *text = json_object_to_json_string_ext(ev, JSON_C_TO_STRING_PLAIN);
	struct ipc_client *c;
	wl_list_for_each(c, &ipc.clients, link) {
		if ((c->events & type) && !c->dead) {
			reply_text(c, "", text);
		}
	}
	json_object_put(ev);
}

static struct json_object *event(const char *name) {
	struct json_object *o = json_object_new_object();
	json_object_object_add(o, "event", json_object_new_string(name));
	return o;
}

void ipc_event_workspace(struct wz_server *s) {
	if (!ipc.server) {
		return;
	}
	struct json_object *e = event("workspace");
	json_object_object_add(e, "workspace", json_object_new_int(s->ws));
	json_object_object_add(e, "workspaces", json_object_new_int(s->num_ws));
	broadcast(EV_WORKSPACE, e);
}

void ipc_event_window(struct wz_server *s, struct wz_view *v, const char *change) {
	if (!ipc.server) {
		return;
	}
	struct json_object *e = event("window");
	json_object_object_add(e, "change", json_object_new_string(change));
	json_object_object_add(e, "window", window_json(v));
	broadcast(EV_WINDOW, e);
}

void ipc_event_effect(struct wz_server *s, const struct wz_effect *fx) {
	if (!ipc.server) {
		return;
	}
	struct json_object *e = event("effect");
	json_object_object_add(e, "effect", effect_json(s, fx));
	broadcast(EV_EFFECT, e);
}

void ipc_event_config(struct wz_server *s) {
	if (!ipc.server) {
		return;
	}
	struct json_object *e = event("config");
	json_object_object_add(e, "path",
		s->cfg.path ? json_object_new_string(s->cfg.path) : NULL);
	broadcast(EV_CONFIG, e);
}

/* The rest of the line after the first n words. */
static char *rest_after(char *line_copy, int n) {
	char *p = line_copy;
	for (int i = 0; i < n && p; i++) {
		p += strspn(p, " \t");
		p += strcspn(p, " \t");
	}
	return p ? p + strspn(p, " \t") : NULL;
}

static void run_command(struct ipc_client *c, char *line) {
	struct wz_server *s = ipc.server;
	line[strcspn(line, "\r")] = '\0';
	if (line[strspn(line, " \t")] == '{') {
		run_json(c, line);
		return;
	}
	char copy[1024];
	snprintf(copy, sizeof(copy), "%s", line);
	char *cmd = strtok(line, " \t");
	char *arg = strtok(NULL, " \t");
	char *arg2 = strtok(NULL, " \t");
	if (!cmd) {
		reply(c, "error empty command");
		return;
	}
	struct wz_effect *fx_act = effect_for_action(cmd);
	if (fx_act) {
		if (!fx_on(s, fx_act)) {
			reply(c, "error effect %s is off", fx_act->name);
			return;
		}
		/* the action gets the whole rest of the line ("water 300 200") */
		const char *all = arg ? rest_after(copy, 1) : NULL;
		if (!effects_action(s, cmd, all && *all ? all : NULL)) {
			reply(c, "error %s: bad argument", cmd);
			return;
		}
	} else if (!strcmp(cmd, "effects")) {
		char *json = effects_json(s);
		reply_text(c, "ok ", json);
		free(json);
		return;
	} else if (!strcmp(cmd, "effect") && arg && arg2) {
		struct wz_effect *fx = effect_find(arg);
		const char *err = "no such effect";
		const char *value = !strcmp(arg2, "toggle") ? (fx_on(s, fx) ? "no" : "yes") :
			!strcmp(arg2, "on") ? "yes" : !strcmp(arg2, "off") ? "no" : arg2;
		if (!fx || !effect_set(s, arg, NULL, value, &err)) {
			reply(c, "error %s", err);
			return;
		}
	} else if (!strcmp(cmd, "set") && arg && arg2) {
		const char *err;
		char *value = rest_after(copy, 3);
		if (!value || !effect_set(s, arg, arg2, value, &err)) {
			reply(c, "error %s", value ? err : "set EFFECT OPTION VALUE");
			return;
		}
	} else if (!strcmp(cmd, "subscribe")) {
		uint32_t mask = 0;
		for (char *t = arg; t; t = arg2, arg2 = arg2 ? strtok(NULL, " \t") : NULL) {
			for (int k = 0; k < 4; k++) {
				if (!strcmp(t, event_names[k])) {
					mask |= 1u << k;
				}
			}
		}
		c->events |= mask ? mask : EV_ALL;
		reply(c, "ok");
		return;
	} else if (!strcmp(cmd, "workspace") && arg) {
		workspace_switch(s, atoi(arg), NULL);
	} else if (!strcmp(cmd, "rotate") && arg) {
		workspace_rotate(s, !strcmp(arg, "left") ? -1 : 1, false);
	} else if (!strcmp(cmd, "reload")) {
		config_reload(s);
	} else if (!strcmp(cmd, "windows")) {
		list_windows(c);
		return;
	} else if (!strcmp(cmd, "outputs")) {
		list_outputs(c);
		return;
	} else if (!strcmp(cmd, "stats")) {
		list_stats(c);
		return;
	} else if (!strcmp(cmd, "damage")) {
		server_damage(s);
	} else if (!strcmp(cmd, "fullscreen") && arg) {
		struct wz_view *v = find_view(rest_after(copy, 1));
		if (!v) {
			reply(c, "error no such window");
			return;
		}
		view_set_fullscreen(v, !v->fullscreen);
	} else if (!strcmp(cmd, "state")) {
		struct wz_view *f = focused_view(s);
		char st[512];
		effects_status(s, st, sizeof(st));
		reply(c, "ok ws=%d workspaces=%d %slocked=%d lock_client=%d "
			"cursor=%.0f,%.0f idle_inhibited=%d focus=%s", s->ws, s->num_ws, st,
			s->locked, s->lock != NULL, s->cursor->x, s->cursor->y, s->idle_inhibited,
			f ? view_title(f) : "");
		return;
	} else if (!strcmp(cmd, "move") && arg && arg2) {
		struct wz_view *v = find_view(rest_after(copy, 3));
		if (!v) {
			reply(c, "error no such window");
			return;
		}
		view_move(v, atof(arg), atof(arg2));
	} else if (!strcmp(cmd, "minimize") || !strcmp(cmd, "activate")) {
		struct wz_view *v = find_view(rest_after(copy, 1));
		if (!v) {
			reply(c, "error no such window");
			return;
		}
		if (cmd[0] == 'm') {
			view_set_minimized(v, true);
		} else {
			view_activate(v);
		}
	} else if (!strcmp(cmd, "warp") && arg && arg2) {
		wlr_cursor_warp(s->cursor, NULL, atof(arg), atof(arg2));
		process_motion(s, 0);
	} else if (!strcmp(cmd, "output-add") && arg && arg2) {
		if (!output_add_headless(s, atoi(arg), atoi(arg2))) {
			reply(c, "error only possible on the headless backend");
			return;
		}
	} else if (!strcmp(cmd, "output-remove") && arg) {
		if (!output_remove(s, arg)) {
			reply(c, "error no such output");
			return;
		}
	} else if (!strcmp(cmd, "idle")) {
		c->waiting_idle = true;
		c->idle_after = ipc.tick_count + 1;
		server_damage(s);
		return; /* replied from ipc_frame_tick */
	} else if (!strcmp(cmd, "quit")) {
		reply(c, "ok");
		wl_display_terminate(s->display);
		return;
	} else {
		reply(c, "error unknown command '%s'", cmd);
		return;
	}
	server_damage(s);
	reply(c, "ok");
}

/* Runs every complete line in the buffer. Returns false if the client was
 * destroyed. */
static bool process_buffer(struct ipc_client *c) {
	char *start = c->buf, *nl;
	/* commands after "idle" wait until it has been answered */
	while (!c->waiting_idle && (nl = strchr(start, '\n'))) {
		*nl = '\0';
		run_command(c, start);
		start = nl + 1;
	}
	c->len = strlen(start);
	memmove(c->buf, start, c->len + 1);
	if (c->len >= sizeof(c->buf) - 1) {
		reply(c, "error line too long");
		c->len = 0;
	}
	/* subscribers stay after they stop sending: events go on */
	if (c->dead || (c->eof && !c->waiting_idle && !c->events)) {
		client_destroy(c);
		return false;
	}
	return true;
}

static int client_readable(int fd, uint32_t mask, void *data) {
	struct ipc_client *c = data;
	ssize_t n = 0;
	if (!(mask & WL_EVENT_ERROR)) {
		n = read(fd, c->buf + c->len, sizeof(c->buf) - 1 - c->len);
	}
	if (n <= 0) {
		/* stop polling, but still answer what was already sent; a
		 * subscriber that hung up (an error, not a half-close) is gone */
		c->eof = true;
		wl_event_source_fd_update(c->source, 0);
		if ((mask & (WL_EVENT_ERROR | WL_EVENT_HANGUP)) && c->events) {
			c->dead = true;
		}
	} else {
		c->len += n;
		c->buf[c->len] = '\0';
	}
	process_buffer(c);
	return 0;
}

static int listener_readable(int fd, uint32_t mask, void *data) {
	int cfd = accept4(fd, NULL, NULL, SOCK_CLOEXEC);
	if (cfd < 0) {
		return 0;
	}
	struct ipc_client *c = calloc(1, sizeof(*c));
	c->fd = cfd;
	c->source = wl_event_loop_add_fd(ipc.server->loop, cfd, WL_EVENT_READABLE,
		client_readable, c);
	wl_list_insert(&ipc.clients, &c->link);
	return 0;
}

/* Called after each effects tick. */
void ipc_frame_tick(struct wz_server *s) {
	ipc.tick_count++;
	if (s->animating || ipc.fd < 0) {
		return;
	}
	struct ipc_client *c, *tmp;
	wl_list_for_each_safe(c, tmp, &ipc.clients, link) {
		if (c->dead && !c->waiting_idle) {
			client_destroy(c); /* a subscriber that went away */
			continue;
		}
		if (c->waiting_idle && ipc.tick_count > c->idle_after) {
			c->waiting_idle = false;
			reply(c, "ok");
			/* run anything queued behind the idle */
			process_buffer(c);
		}
	}
	/* keep ticking until every idle waiter has seen a quiet frame */
	wl_list_for_each(c, &ipc.clients, link) {
		if (c->waiting_idle) {
			server_schedule_frame(s);
			break;
		}
	}
}

void ipc_init(struct wz_server *s, const char *wayland_display) {
	wl_list_init(&ipc.clients);
	ipc.server = s;
	const char *dir = getenv("XDG_RUNTIME_DIR");
	if (!dir) {
		return;
	}
	snprintf(ipc.path, sizeof(ipc.path), "%s/wompiz.%s.sock", dir, wayland_display);
	unlink(ipc.path);
	ipc.fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
	struct sockaddr_un addr = { .sun_family = AF_UNIX };
	memcpy(addr.sun_path, ipc.path, sizeof(addr.sun_path));
	if (ipc.fd < 0 || bind(ipc.fd, (struct sockaddr *)&addr, sizeof(addr)) < 0 ||
			listen(ipc.fd, 8) < 0) {
		wlr_log(WLR_ERROR, "ipc: cannot listen on %s: %s", ipc.path, strerror(errno));
		if (ipc.fd >= 0) {
			close(ipc.fd);
		}
		ipc.fd = -1;
		return;
	}
	ipc.source = wl_event_loop_add_fd(s->loop, ipc.fd, WL_EVENT_READABLE,
		listener_readable, NULL);
	setenv("WOMPIZ_SOCK", ipc.path, true);
	wlr_log(WLR_INFO, "control socket at %s", ipc.path);
}

void ipc_finish(void) {
	struct ipc_client *c, *tmp;
	wl_list_for_each_safe(c, tmp, &ipc.clients, link) {
		client_destroy(c);
	}
	if (ipc.fd >= 0) {
		wl_event_source_remove(ipc.source);
		close(ipc.fd);
		unlink(ipc.path);
		ipc.fd = -1;
	}
}
