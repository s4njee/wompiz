/*
 * Control socket: a tiny line protocol for scripting wompiz (used by
 * wompizctl and the tests).
 *
 * The socket lives at $XDG_RUNTIME_DIR/wompiz.$WAYLAND_DISPLAY.sock and its
 * path is exported to clients as $WOMPIZ_SOCK. Send one command per line;
 * every command gets exactly one reply line, "ok ..." or "error ...".
 *
 *   expo on|off|toggle      workspace wall
 *   scale on|off|toggle     window picker
 *   workspace N             go to workspace N (0-based), rotating the cube
 *   rotate left|right       rotate the cube one face
 *   zoom F                  screen zoom factor (1 = off)
 *   windows                 "ok N" then N lines: ws x y w h mapped flags title
 *                           (flags: f focused, m minimized, M maximized,
 *                           F fullscreen, - none)
 *   state                   "ok key=value ...": ws expo scale locked zoom
 *                           cursor idle_inhibited, and focus=TITLE last
 *   move X Y TITLE          put a window's top-left corner at X,Y
 *   minimize TITLE / activate TITLE
 *   warp X Y                move the cursor
 *   outputs                 "ok N" then: name x y w h scale transform enabled
 *   output-add W H          add a virtual output (headless backend only)
 *   output-remove NAME      unplug an output
 *   reload                  re-read the config file
 *   cube ANGLE|release      hold the cube zoomed out at ANGLE degrees
 *   fullscreen TITLE        toggle a window's fullscreen state
 *   hud on|off|toggle       frame-time overlay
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

static void client_destroy(struct ipc_client *c) {
	wl_list_remove(&c->link);
	wl_event_source_remove(c->source);
	close(c->fd);
	free(c);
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
	/* replies are small; a blocking client socket is fine */
	if (write(c->fd, line, n) < 0) {
		wlr_log(WLR_DEBUG, "ipc: write failed: %s", strerror(errno));
	}
}

static double on_off(const char *arg, double current) {
	if (!arg || !strcmp(arg, "toggle")) {
		return current > 0 ? 0 : 1;
	}
	return !strcmp(arg, "on") ? 1 : 0;
}

static const char *title_of(struct wz_view *v) {
	const char *t = v->xdg ? v->xdg->title : v->xw->title;
	return t ? t : "";
}

static struct wz_view *find_view(const char *title) {
	struct wz_view *v;
	wl_list_for_each(v, &ipc.server->views, link) {
		if (v->mapped && title && !strcmp(title_of(v), title)) {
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
			g.width, g.height, v->mapped, flags, title_of(v));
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
	char copy[1024];
	snprintf(copy, sizeof(copy), "%s", line);
	char *cmd = strtok(line, " \t");
	char *arg = strtok(NULL, " \t");
	char *arg2 = strtok(NULL, " \t");
	if (!cmd) {
		reply(c, "error empty command");
		return;
	}
	if (!strcmp(cmd, "expo")) {
		if ((on_off(arg, s->expo_target) > 0) != (s->expo_target > 0)) {
			wz_expo_toggle(s);
		}
	} else if (!strcmp(cmd, "scale")) {
		if ((on_off(arg, s->scale_target) > 0) != (s->scale_target > 0)) {
			wz_scale_toggle(s);
		}
	} else if (!strcmp(cmd, "workspace") && arg) {
		workspace_switch(s, atoi(arg), NULL);
	} else if (!strcmp(cmd, "rotate") && arg) {
		workspace_rotate(s, !strcmp(arg, "left") ? -1 : 1, false);
	} else if (!strcmp(cmd, "zoom") && arg) {
		s->zoom_target = clampd(atof(arg), 1, 16);
	} else if (!strcmp(cmd, "cube") && arg) {
		if (!strcmp(arg, "release")) {
			cube_drag_end(s);
		} else { /* hold the cube zoomed out at an angle (tests, screenshots) */
			s->cube_held = true;
			s->cube_angle = s->cube_angle_target = atof(arg);
			s->cube_zoom = 1;
			server_damage(s);
		}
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
	} else if (!strcmp(cmd, "hud")) {
		hud_toggle(s, on_off(arg, s->hud) > 0);
	} else if (!strcmp(cmd, "fullscreen") && arg) {
		struct wz_view *v = find_view(rest_after(copy, 1));
		if (!v) {
			reply(c, "error no such window");
			return;
		}
		view_set_fullscreen(v, !v->fullscreen);
	} else if (!strcmp(cmd, "state")) {
		struct wz_view *f = focused_view(s);
		reply(c, "ok ws=%d workspaces=%d expo=%d scale=%d locked=%d lock_client=%d "
			"zoom=%.2f cursor=%.0f,%.0f idle_inhibited=%d focus=%s", s->ws, s->num_ws,
			s->expo_target > 0, s->scale_target > 0, s->locked, s->lock != NULL,
			s->zoom_target, s->cursor->x, s->cursor->y, s->idle_inhibited,
			f ? title_of(f) : "");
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
	if (c->eof && !c->waiting_idle) {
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
		/* stop polling, but still answer what was already sent */
		c->eof = true;
		wl_event_source_fd_update(c->source, 0);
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
