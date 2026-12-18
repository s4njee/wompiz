/*
 * wompiz: startup and shutdown (creating the wlroots objects and globals,
 * listening to them, running the event loop), and the -D demo.
 */
#define _POSIX_C_SOURCE 200809L
#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>
#include <sys/wait.h>
#include <wlr/types/wlr_cursor_shape_v1.h>
#include <wlr/types/wlr_data_control_v1.h>
#include <wlr/types/wlr_data_device.h>
#include <wlr/types/wlr_ext_data_control_v1.h>
#include <wlr/types/wlr_primary_selection_v1.h>
#include <wlr/types/wlr_screencopy_v1.h>
#include <wlr/types/wlr_single_pixel_buffer_v1.h>
#include <wlr/types/wlr_subcompositor.h>
#include <wlr/types/wlr_viewporter.h>
#include <wlr/types/wlr_xdg_activation_v1.h>
#include <wlr/types/wlr_xdg_output_v1.h>
#include <wlr/util/log.h>
#include "wompiz.h"

/* ---------------------------------------------------------------- helpers */

/* Listens to a signal of a global object (manager, cursor, seat, backend).
 * wlroots asserts that no listeners remain when those are destroyed, so all
 * of them are removed together at shutdown. */
void server_listen(struct wz_server *s, struct wl_signal *signal,
		struct wl_listener *listener, wl_notify_func_t notify) {
	if (s->n_global_listeners >= (int)(sizeof(s->global_listeners) /
			sizeof(s->global_listeners[0]))) {
		wlr_log(WLR_ERROR, "too many global listeners");
		abort();
	}
	listener->notify = notify;
	wl_signal_add(signal, listener);
	s->global_listeners[s->n_global_listeners++] = listener;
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
			workspace_rotate(s, 1, false);
			d->step++;
		}
		break;
	case 3:
		if (d->t > 5.5) {
			workspace_rotate(s, -1, false);
			d->step++;
		}
		break;
	case 4:
		if (d->t > 7.5) {
			effects_action(s, "expo", "toggle");
			d->step++;
		}
		break;
	case 5:
		if (d->t > 9.5) {
			effects_action(s, "expo", "toggle");
			d->step++;
		}
		break;
	case 6:
		if (d->t > 10.5) {
			effects_action(s, "scale", "toggle");
			d->step++;
		}
		break;
	case 7:
		if (d->t > 12.5) {
			effects_action(s, "scale", "off");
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
	printf("Usage: %s [-c config] [-s startup command] [-d] [-D] [-E]\n"
		"\n"
		"  -c FILE use this config file (default ~/.config/wompiz/config)\n"
		"  -s CMD  run CMD once the compositor is up\n"
		"  -d      debug logging\n"
		"  -D      demo mode: cycles through the effects by itself\n"
		"  -E      print the effects, their options and the config's values\n"
		"          as JSON, and exit (wompiz-settings uses it)\n"
		"\n"
		"Keys (Super = logo key):\n"
		"  Super+Return        terminal ($WOMPIZ_TERMINAL)\n"
		"  Super+D             launcher ($WOMPIZ_LAUNCHER)\n"
		"  Super+Q             close window\n"
		"  Super+Up / Super+F  maximize / fullscreen\n"
		"  Super+H             minimize (restore from scale, Alt+Tab, taskbar)\n"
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
	char *startup_cmd = NULL, *config_path = NULL;
	enum wlr_log_importance log_level = WLR_INFO;
	bool demo = false, print_effects = false;
	int c;
	while ((c = getopt(argc, argv, "c:s:dDEh")) != -1) {
		switch (c) {
		case 'c':
			config_path = optarg;
			break;
		case 's':
			startup_cmd = optarg;
			break;
		case 'd':
			log_level = WLR_DEBUG;
			break;
		case 'D':
			demo = true;
			break;
		case 'E':
			print_effects = true;
			break;
		default:
			usage(argv[0]);
			return c == 'h' ? 0 : 1;
		}
	}
	wlr_log_init(print_effects ? WLR_ERROR : log_level, NULL);
	if (print_effects) {
		return effects_print(config_path);
	}
	signal(SIGCHLD, SIG_DFL);
	/* the effects need GL; never fall back to pixman or vulkan */
	setenv("WLR_RENDERER", "gles2", true);

	struct wz_server s = { 0 };
	config_load(&s.cfg, config_path);
	s.config_arg = config_path;
	s.num_ws = s.cfg.workspaces;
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
	server_listen(&s, &s.compositor->events.new_surface, &s.new_surface,
		server_new_surface);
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
	wl_list_init(&s.views);
	wl_list_init(&s.unmanaged);

	s.xdg_shell = wlr_xdg_shell_create(s.display, 6);
	server_listen(&s, &s.xdg_shell->events.new_toplevel, &s.new_xdg_toplevel,
		server_new_xdg_toplevel);
	server_listen(&s, &s.xdg_shell->events.new_popup, &s.new_xdg_popup,
		server_new_xdg_popup);
	s.layer_shell = wlr_layer_shell_v1_create(s.display, 4);
	server_listen(&s, &s.layer_shell->events.new_surface, &s.new_layer_surface,
		server_new_layer_surface);
	struct wlr_xdg_activation_v1 *activation = wlr_xdg_activation_v1_create(s.display);
	server_listen(&s, &activation->events.request_activate, &s.request_activate,
		request_activate);

	s.cursor = wlr_cursor_create();
	wlr_cursor_attach_output_layout(s.cursor, s.output_layout);
	s.cursor_mgr = wlr_xcursor_manager_create(getenv("XCURSOR_THEME"),
		getenv("XCURSOR_SIZE") ? atoi(getenv("XCURSOR_SIZE")) : 24);
	server_listen(&s, &s.cursor->events.motion, &s.cursor_motion, cursor_motion);
	server_listen(&s, &s.cursor->events.motion_absolute, &s.cursor_motion_absolute,
		cursor_motion_absolute);
	server_listen(&s, &s.cursor->events.button, &s.cursor_button, cursor_button);
	server_listen(&s, &s.cursor->events.axis, &s.cursor_axis, cursor_axis);
	server_listen(&s, &s.cursor->events.frame, &s.cursor_frame, cursor_frame);
	struct wlr_cursor_shape_manager_v1 *shape_mgr =
		wlr_cursor_shape_manager_v1_create(s.display, 1);
	server_listen(&s, &shape_mgr->events.request_set_shape, &s.request_cursor_shape,
		request_cursor_shape);

	s.seat = wlr_seat_create(s.display, "seat0");
	server_listen(&s, &s.seat->events.request_set_cursor, &s.request_cursor,
		seat_request_cursor);
	server_listen(&s, &s.seat->events.request_set_selection, &s.request_set_selection,
		seat_request_set_selection);
	server_listen(&s, &s.seat->events.request_set_primary_selection,
		&s.request_set_primary_selection, seat_request_set_primary_selection);

	input_init(&s);
	session_init(&s);
	deco_config_changed(&s);
	wallpaper_load(&s);
	effects_init(&s);
	output_init(&s);

	/* X11 apps: Xwayland is started on demand when the first one connects */
	s.xwayland = wlr_xwayland_create(s.display, s.compositor, true);
	if (s.xwayland) {
		server_listen(&s, &s.xwayland->events.ready, &s.xwayland_ready, xwayland_ready);
		server_listen(&s, &s.xwayland->events.new_surface, &s.new_xwayland_surface,
			server_new_xwayland_surface);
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
	setenv("XDG_CURRENT_DESKTOP", "wompiz", true);
	ipc_init(&s, socket);
	config_watch_init(&s);
	clock_gettime(CLOCK_MONOTONIC, &s.last_tick);
	wlr_cursor_set_xcursor(s.cursor, s.cursor_mgr, "default");
	session_start(&s);
	if (startup_cmd) {
		spawn(startup_cmd);
	}
	if (demo) {
		demo_start(&s);
	}
	wlr_log(WLR_INFO, "wompiz running on WAYLAND_DISPLAY=%s DISPLAY=%s", socket,
		s.xwayland ? s.xwayland->display_name : "(none)");
	wl_display_run(s.display);

	ipc_finish();
	config_watch_finish(&s);
	wl_display_destroy_clients(s.display);
	/* wlroots asserts that nothing still listens to an object it destroys */
	for (int i = 0; i < s.n_global_listeners; i++) {
		wl_list_remove(&s.global_listeners[i]->link);
	}
	if (s.output_update_idle) {
		wl_event_source_remove(s.output_update_idle);
	}
	if (s.xwayland) {
		wlr_xwayland_destroy(s.xwayland);
	}
	wlr_xcursor_manager_destroy(s.cursor_mgr);
	wlr_cursor_destroy(s.cursor);
	deco_finish(&s);
	wallpaper_finish(&s);
	effects_finish(&s); /* before the renderer: effects hold textures */
	render_finish(&s);
	wlr_allocator_destroy(s.allocator);
	wlr_renderer_destroy(s.renderer);
	wlr_backend_destroy(s.backend);
	wl_display_destroy(s.display);
	config_free(&s.cfg);
	return 0;
}
