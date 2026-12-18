/*
 * wompiz - a compiz-style eye-candy compositor for Wayland, built on wlroots.
 */
#ifndef WOMPIZ_H
#define WOMPIZ_H

#include <stdbool.h>
#include <stdint.h>
#include <time.h>
#include <GLES2/gl2.h>
#include <wayland-server-core.h>
#include <wlr/backend.h>
#include <wlr/backend/session.h>
#include <wlr/render/allocator.h>
#include <wlr/render/wlr_renderer.h>
#include <wlr/types/wlr_compositor.h>
#include <wlr/types/wlr_cursor.h>
#include <wlr/types/wlr_layer_shell_v1.h>
#include <wlr/types/wlr_output.h>
#include <wlr/types/wlr_output_layout.h>
#include <wlr/types/wlr_seat.h>
#include <wlr/types/wlr_xcursor_manager.h>
#include <wlr/types/wlr_xdg_shell.h>
#include <wlr/util/box.h>
#include <wlr/xwayland.h>

#define NUM_WS 4
#define WOB_G 4 /* wobbly control grid is WOB_G x WOB_G */

enum wz_cursor_mode {
	CUR_PASSTHROUGH,
	CUR_MOVE,
	CUR_RESIZE,
	CUR_CUBE_DRAG,
	CUR_EXPO_DRAG,
	CUR_EXPO_CLICK,
};

struct wz_wobbly {
	bool active;
	int grabbed; /* index of pinned control point, -1 if none */
	double pin_x, pin_y; /* layout position the pinned point is held at */
	double acc; /* leftover simulation time */
	struct {
		double x, y, vx, vy;
	} p[WOB_G * WOB_G];
};

struct wz_view {
	struct wl_list link; /* server->views, front (top) to back */
	struct wz_server *server;
	struct wlr_xdg_toplevel *xdg; /* one of xdg / xw is set */
	struct wlr_xwayland_surface *xw;
	bool mapped;
	int ws;
	double x, y; /* layout position of the surface origin */
	float opacity; /* user controlled, 0.1 .. 1 */
	float open_t; /* 0 -> 1 open animation progress */

	struct wz_wobbly wob;
	struct wlr_buffer *snapshot; /* last client buffer, kept for close anim */
	int snap_w, snap_h;

	bool maximized, fullscreen;
	struct wlr_box saved; /* geometry before maximize/fullscreen */

	/* scale (window picker) slot */
	double slot_x, slot_y, slot_s;

	struct wl_listener map, unmap, commit, destroy;
	struct wl_listener request_move, request_resize;
	struct wl_listener request_maximize, request_fullscreen, request_minimize;
	/* Xwayland only */
	struct wl_listener associate, dissociate, request_configure;
	struct wl_listener request_activate, set_override_redirect;
};

/* An override-redirect X11 window (menu, tooltip, dropdown): no decorations,
 * no window management, drawn on top at the position X gives it. */
struct wz_unmanaged {
	struct wl_list link; /* server->unmanaged, top first */
	struct wz_server *server;
	struct wlr_xwayland_surface *xw;
	int ws;
	bool mapped;
	struct wl_listener associate, dissociate, map, unmap, destroy;
	struct wl_listener set_geometry, set_override_redirect, request_configure;
};

/* A window that has been unmapped and is fading out. */
struct wz_ghost {
	struct wl_list link;
	struct wlr_buffer *buffer;
	int ws;
	double x, y;
	int w, h;
	float opacity, t; /* t: 0 -> 1 close animation progress */
	struct wz_wobbly wob;
};

struct wz_layer {
	struct wl_list link; /* output->layers[layer] */
	struct wz_server *server;
	struct wz_output *output;
	struct wlr_layer_surface_v1 *ls;
	double x, y;
	bool mapped;
	struct wl_listener map, unmap, commit, destroy, new_popup;
};

struct wz_popup {
	struct wlr_xdg_popup *xdg;
	struct wl_listener commit, destroy;
};

struct wz_output {
	struct wl_list link;
	struct wz_server *server;
	struct wlr_output *wlr_output;
	struct wlr_box box; /* in layout coords */
	struct wlr_box usable; /* box minus exclusive zones */
	struct wl_list layers[4];
	bool dirty;

	/* offscreen per-workspace render targets for the cube and expo */
	GLuint ws_fbo[NUM_WS], ws_tex[NUM_WS];
	int fbo_w, fbo_h;

	struct wl_listener frame, request_state, destroy, damage, needs_frame;
};

struct wz_keyboard {
	struct wl_list link;
	struct wz_server *server;
	struct wlr_keyboard *wlr_keyboard;
	struct wl_listener modifiers, key, destroy;
};

struct wz_config {
	double wob_spring, wob_anchor, wob_friction;
	double anim_speed; /* multiplier, 1 = default */
	char *terminal, *launcher;
};

struct wz_server {
	struct wl_display *display;
	struct wl_event_loop *loop;
	struct wlr_backend *backend;
	struct wlr_session *session;
	struct wlr_renderer *renderer;
	struct wlr_allocator *allocator;
	struct wlr_compositor *compositor;
	struct wlr_output_layout *output_layout;
	struct wl_list outputs;

	struct wlr_xdg_shell *xdg_shell;
	struct wlr_layer_shell_v1 *layer_shell;
	struct wl_list views; /* wz_view, top first */
	struct wl_list unmanaged; /* wz_unmanaged */
	struct wlr_xwayland *xwayland;
	struct wl_list ghosts;

	struct wlr_cursor *cursor;
	struct wlr_xcursor_manager *cursor_mgr;
	struct wlr_seat *seat;
	struct wl_list keyboards;
	enum wz_cursor_mode cursor_mode;
	struct wz_view *grabbed;
	double grab_x, grab_y;
	struct wlr_box grab_box;
	uint32_t resize_edges;
	double drag_start_x, drag_start_y;
	struct wz_layer *focused_layer;

	/* ---- effect state ---- */
	int ws; /* current workspace */
	/* cube: angle in degrees, face i sits at i*90 */
	double cube_angle, cube_angle_target;
	double cube_pitch, cube_pitch_target;
	double cube_zoom; /* 0 = flat face, 1 = fully zoomed out */
	bool cube_held; /* mouse drag in progress */
	/* expo (workspace wall) */
	double expo_t, expo_target;
	int expo_hover;
	/* scale (window picker) */
	double scale_t, scale_target;
	struct wz_view *scale_hover;
	/* screen zoom */
	double zoom, zoom_target;

	struct timespec last_tick;
	bool animating;
	struct wz_config cfg;

	struct wl_listener new_output, new_input, new_xdg_toplevel, new_xdg_popup;
	struct wl_listener new_layer_surface, new_surface;
	struct wl_listener cursor_motion, cursor_motion_absolute, cursor_button;
	struct wl_listener cursor_axis, cursor_frame;
	struct wl_listener request_cursor, request_set_selection;
	struct wl_listener request_set_primary_selection, request_cursor_shape;
	struct wl_listener request_activate;
	struct wl_listener xwayland_ready, new_xwayland_surface;
};

/* main.c */
void server_damage(struct wz_server *server);
struct wz_output *output_at(struct wz_server *server, double lx, double ly);
void view_focus(struct wz_view *view);
int view_width(struct wz_view *view);
struct wlr_surface *view_surface(struct wz_view *view);
struct wlr_box view_local_geo(struct wz_view *view);
void view_for_each_surface(struct wz_view *view, wlr_surface_iterator_func_t it,
	void *data);
int view_height(struct wz_view *view);
void workspace_switch(struct wz_server *server, int ws, struct wz_view *carry);
void wz_expo_toggle(struct wz_server *server);
void wz_scale_toggle(struct wz_server *server);
bool wz_keybinding(struct wz_server *server, uint32_t sym, uint32_t mods);

/* ipc.c */
void ipc_init(struct wz_server *server, const char *wayland_display);
void ipc_frame_tick(struct wz_server *server);
void ipc_finish(void);

/* wobbly.c */
void wobbly_start(struct wz_wobbly *wob, double x, double y, double w, double h);
void wobbly_grab(struct wz_wobbly *wob, double x, double y, double w, double h,
	double cx, double cy);
void wobbly_set_pin(struct wz_wobbly *wob, double x, double y);
void wobbly_release(struct wz_wobbly *wob);
bool wobbly_step(struct wz_wobbly *wob, const struct wz_config *cfg, double dt,
	double x, double y, double w, double h);
void wobbly_eval(const struct wz_wobbly *wob, double u, double v, float out[2]);

/* render.c */
bool render_init(struct wz_server *server);
void render_output(struct wz_output *output);
void render_output_cleanup(struct wz_output *output);
bool effects_tick(struct wz_server *server, double dt);
void scale_layout(struct wz_server *server);
struct wz_view *scale_view_at(struct wz_server *server, double lx, double ly);
int expo_ws_at(struct wz_server *server, struct wz_output *o, double lx,
	double ly, double *wx, double *wy);

static inline double clampd(double v, double lo, double hi) {
	return v < lo ? lo : v > hi ? hi : v;
}

#endif
