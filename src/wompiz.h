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
#include <wlr/types/wlr_damage_ring.h>
#include <wlr/types/wlr_layer_shell_v1.h>
#include <wlr/types/wlr_output.h>
#include <wlr/types/wlr_output_layout.h>
#include <wlr/types/wlr_seat.h>
#include <wlr/types/wlr_xcursor_manager.h>
#include <wlr/types/wlr_xdg_shell.h>
#include <wlr/types/wlr_ext_foreign_toplevel_list_v1.h>
#include <wlr/types/wlr_foreign_toplevel_management_v1.h>
#include <wlr/types/wlr_session_lock_v1.h>
#include <wlr/types/wlr_xdg_decoration_v1.h>
#include <wlr/util/box.h>
#include <wlr/xwayland.h>

#include "effect.h"

#define MAX_WS 8 /* workspaces (cube faces): 3 .. MAX_WS, 4 by default */

enum wz_cursor_mode {
	CUR_PASSTHROUGH,
	CUR_MOVE,
	CUR_RESIZE,
	CUR_CUBE_DRAG, /* Ctrl+Alt+drag or a swipe turns the workspaces */
	CUR_EFFECT, /* an effect has the pointer (s->grab_effect) */
};

/* Parts of a server-side decoration (deco.c). */
enum wz_deco_part {
	DECO_NONE, DECO_TITLE, DECO_MINIMIZE, DECO_MAXIMIZE, DECO_CLOSE, DECO_EDGE,
};

/* How far the decoration reaches out from the window's geometry box. */
struct wz_deco_ext {
	int top, left, right, bottom;
};

/* What a title bar texture was rendered for. */
struct wz_title_look {
	int w, h; /* logical size */
	float scale;
	bool active, maximized;
	enum wz_deco_part hover, pressed;
	int generation; /* bumped when the config changes */
};


struct wz_view {
	struct wl_list link; /* server->views, front (top) to back */
	struct wz_server *server;
	uint32_t id; /* for IPC: set when first mapped, never reused */
	struct wlr_xdg_toplevel *xdg; /* one of xdg / xw is set */
	struct wlr_xwayland_surface *xw;
	bool mapped;
	int ws;
	double x, y; /* layout position of the surface origin */
	float opacity; /* user controlled, 0.1 .. 1 */
	int damage_w, damage_h; /* surface size at the last commit: a resize redraws all */
	void *fx_data[WZ_MAX_EFFECTS]; /* per-window effect state */
	struct wlr_buffer *snapshot; /* last client buffer, kept for close anim */
	int snap_w, snap_h;

	bool maximized, fullscreen, minimized;
	struct wlr_box saved; /* geometry before maximize/fullscreen */

	/* taskbars (wlr-foreign-toplevel) and ext-foreign-toplevel-list */
	struct wlr_foreign_toplevel_handle_v1 *ftl;
	struct wlr_ext_foreign_toplevel_handle_v1 *ext_ftl;
	struct wl_listener ftl_activate, ftl_close, ftl_maximize, ftl_minimize;
	struct wl_listener ftl_fullscreen, ftl_set_rectangle;
	/* where a taskbar shows the window (for minimize animations), in
	 * layout coordinates; empty if none said */
	struct wlr_box icon_box;
	struct wl_listener set_title, set_app_id; /* X11: set_class */
	struct wlr_xdg_toplevel_decoration_v1 *decoration;
	struct wlr_texture *deco_tex; /* rendered title bar */
	struct wz_title_look deco_look;
	char *deco_title;

	/* output the window was on before a layout change (output.c) */
	struct wz_output *fit_from;
	struct wlr_box fit_old;
	double fit_cx, fit_cy;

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

#define HUD_HISTORY 120

/* What drawing an output cost: the IPC "stats" command and the HUD. */
struct wz_frame_stats {
	uint64_t frames; /* frames drawn by wompiz */
	uint64_t partial; /* ... of which only the damaged part */
	uint64_t scanouts; /* frames where a fullscreen window was shown directly */
	uint64_t skipped; /* frame events with nothing to draw */
	const char *mode; /* how the last frame was made */
	double cpu_ms; /* last frame, wompiz's own work */
	double gpu_faces_ms, gpu_ms; /* last measured GPU time: cube/expo faces, all */
	double damage; /* share of the output the last frame redrew */
	float hist_cpu[HUD_HISTORY], hist_gpu[HUD_HISTORY];
	int hist_pos;
	struct timespec frame_times[HUD_HISTORY]; /* for frames per second */
	int ft_pos;
};

struct wz_output {
	struct wl_list link;
	struct wz_server *server;
	struct wlr_output *wlr_output;
	struct wlr_box box; /* in layout coords */
	struct wlr_box usable; /* box minus exclusive zones */
	struct wl_list layers[4];
	/* what changed since each buffer was last drawn, in buffer pixels */
	struct wlr_damage_ring damage_ring;
	bool scanned_out; /* the last frame was a client buffer */
	bool vrr_on; /* adaptive_sync = fullscreen: currently enabled */
	bool vrr_unsupported;
	struct wz_frame_stats stats;
	/* cube/expo faces: drawn at reduced size while the view moves */
	float face_key[4]; /* what the painting effect showed last frame */
	struct timespec face_moved; /* ... when that last changed */
	float face_res; /* share of full size the faces were drawn at */
	int face_flags; /* WZ_FACES_*, from the painting effect */
	/* post-processing targets (effects with a `post` hook) */
	GLuint post_fbo[2], post_tex[2];
	int post_w, post_h;
	/* GPU timer queries (GL_EXT_disjoint_timer_query), a few frames deep */
	GLuint gpu_query[4][2];
	uint8_t gpu_query_used[4]; /* 0 unused, 1 compose only, 2 faces too */
	int gpu_query_slot;
	bool force_frame; /* draw even without damage (the HUD's refresh) */
	void *fx_data[WZ_MAX_EFFECTS]; /* per-output effect state */
	struct wlr_session_lock_surface_v1 *lock_surface;
	bool lock_rendered; /* drew a locked frame since the lock started */
	bool gamma_dirty; /* a night-light client changed the gamma ramp */

	/* offscreen per-workspace render targets (faces for the cube, expo) */
	GLuint ws_fbo[MAX_WS], ws_tex[MAX_WS];
	int fbo_w, fbo_h, fbo_n;

	struct wl_listener frame, request_state, destroy, damage, needs_frame;
};

struct wz_keyboard {
	struct wl_list link;
	struct wz_server *server;
	struct wlr_keyboard *wlr_keyboard;
	bool is_virtual; /* brings its own keymap */
	struct wl_listener modifiers, key, destroy;
};

/* [output NAME] section of the config file. Unset fields are -1 / 0. */
struct wz_output_cfg {
	struct wl_list link;
	char *name; /* connector name, e.g. "DP-1", or "*" for every output */
	int enabled; /* -1 = unset */
	int width, height; /* 0 = preferred mode */
	double refresh; /* Hz, 0 = any */
	double scale; /* 0 = unset */
	int transform; /* enum wl_output_transform, -1 = unset */
	bool has_position;
	int x, y;
	int adaptive_sync; /* -1 = unset, 0 no, 1 yes, 2 only for fullscreen windows */
};

/* What a key binding does ([keys] section, see config.c). */
enum wz_action {
	ACT_NONE, /* "none": removes a default binding */
	ACT_EXEC, ACT_TERMINAL, ACT_LAUNCHER,
	ACT_CLOSE, ACT_MAXIMIZE, ACT_FULLSCREEN, ACT_MINIMIZE,
	ACT_CYCLE,
	ACT_WORKSPACE, ACT_MOVE_TO_WORKSPACE, /* arg: index, or WS_PREV/WS_NEXT */
	ACT_RELOAD, ACT_QUIT,
	ACT_EFFECT, /* an effect's action: cmd is its name, e.g. "expo" */
};
#define WS_PREV (-1)
#define WS_NEXT (-2)

struct wz_binding {
	uint32_t mods; /* WLR_MODIFIER_* */
	uint32_t sym; /* lower-case keysym */
	enum wz_action action;
	int arg;
	char *cmd; /* ACT_EXEC: the command; ACT_EFFECT: the action */
};

enum wz_wall_mode { WALL_FILL, WALL_FIT, WALL_STRETCH, WALL_CENTER };

/* [mouse] / [touchpad] sections; -1 / NAN keep the libinput default. */
struct wz_input_cfg {
	int tap, tap_drag, natural_scroll, dwt, left_handed, middle_emulation;
	int accel_profile; /* 0 = flat, 1 = adaptive */
	double accel_speed; /* -1 .. 1 */
};

struct wz_config {
	double anim_speed; /* multiplier, 1 = default */
	bool direct_scanout; /* show fullscreen windows without compositing */
	char *terminal, *launcher;
	char *path; /* the file that was loaded, if any */
	struct wl_list outputs; /* wz_output_cfg */
	struct wz_input_cfg mouse, touchpad;
	struct {
		char *rules, *model, *layout, *variant, *options;
		int repeat_rate, repeat_delay;
	} kb;
	char **autostart;
	int n_autostart;
	int import_environment; /* -1 = only when running on a real seat */
	bool gestures;
	int workspaces; /* 3 .. MAX_WS */
	struct wz_binding *bindings;
	int n_bindings;
	bool lowres_faces; /* cube/expo faces at half size while moving */
	struct wz_fx_cfg { /* [effects] NAME = yes|no, and [NAME] options */
		int on; /* -1 unset */
		bool set[WZ_MAX_OPTIONS];
		union wz_value v[WZ_MAX_OPTIONS];
	} fx[WZ_MAX_EFFECTS];
	struct { /* [decorations] */
		bool server_side; /* preferred mode; clients may still ask for theirs */
		int title_height, border_width, corner_radius;
		char *font;
		float active[3], inactive[3], active_text[3], inactive_text[3];
	} deco;
	struct { /* [wallpaper] */
		char *image[MAX_WS + 1]; /* [0]: every workspace, [i]: workspace i */
		enum wz_wall_mode mode;
	} wall;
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

	struct wlr_cursor *cursor;
	struct wlr_xcursor_manager *cursor_mgr;
	struct wlr_seat *seat;
	struct wl_list keyboards;
	struct wl_list pointers; /* physical pointers, for libinput settings */
	enum wz_cursor_mode cursor_mode;
	struct wz_view *grabbed;
	double grab_x, grab_y;
	struct wlr_box grab_box;
	uint32_t resize_edges;
	double drag_start_x, drag_start_y;
	bool unmaximize_pending; /* dragging a maximized window, not moved yet */
	double press_x, press_y;
	struct wz_layer *focused_layer;
	double ptr_sx, ptr_sy; /* last pointer position on the focused surface */

	/* ---- workspaces ---- */
	int ws; /* current workspace */
	int num_ws; /* number of workspaces (cube faces) */
	/* the workspaces turn like a prism (face i at i * 360/num_ws degrees);
	 * the cube effect animates this, without it switches are instant */
	double cube_angle, cube_angle_target;
	double cube_pitch, cube_pitch_target;
	bool cube_held; /* a drag or swipe is turning it */

	/* ---- effects (effect.c, effects/) ---- */
	struct wz_effect *grab_effect; /* has the pointer (CUR_EFFECT) */
	struct wz_effect *overview; /* the open overview (expo, scale), if any */
	struct timespec last_tick;
	struct timespec last_input; /* the last key, click or motion */
	bool animating;
	struct wz_config cfg;
	const char *config_arg; /* -c FILE, if given */
	int config_watch_fd, config_watch_wd;
	struct wl_event_source *config_watch_source, *config_reload_timer;

	/* ---- protocols (output.c, input.c, session.c) ---- */
	struct wlr_output_manager_v1 *output_manager;
	struct wl_event_source *output_update_idle;
	bool layout_busy; /* suppresses layout_change while we edit the layout */
	struct wlr_relative_pointer_manager_v1 *relative_pointer;
	struct wlr_pointer_constraints_v1 *pointer_constraints;
	struct wlr_pointer_constraint_v1 *active_constraint;
	struct wlr_pointer_gestures_v1 *gestures;
	int gesture; /* fingers of a swipe wompiz is handling, 0 = none */
	double gesture_dx, gesture_dy;
	struct wlr_keyboard_shortcuts_inhibit_manager_v1 *shortcuts_inhibit;
	bool shortcuts_inhibit_overridden; /* Super+Escape escape hatch */
	struct wlr_idle_notifier_v1 *idle_notifier;
	struct wlr_idle_inhibit_manager_v1 *idle_inhibit;
	bool idle_inhibited;
	struct wlr_session_lock_v1 *lock;
	bool locked, lock_sent;
	struct wlr_foreign_toplevel_manager_v1 *foreign_toplevels;
	struct wlr_ext_foreign_toplevel_list_v1 *ext_toplevels;
	struct wlr_ext_workspace_manager_v1 *workspace_manager;
	struct wlr_ext_workspace_group_handle_v1 *workspace_group;
	struct wlr_ext_workspace_handle_v1 *workspace_handles[MAX_WS];
	int workspace_reported;
	struct wlr_tearing_control_manager_v1 *tearing;
	struct wlr_gamma_control_manager_v1 *gamma;
	struct wlr_server_decoration_manager *kde_deco;

	/* ---- server-side decorations (deco.c) ---- */
	struct wlr_texture *deco_px[2]; /* border colour: inactive, active */
	int deco_generation;
	struct wz_view *deco_hover, *deco_pressed;
	enum wz_deco_part deco_hover_part, deco_pressed_part;
	struct wz_view *last_title_view; /* double-click detection */
	uint32_t last_title_click;
	enum wz_deco_part hit_part; /* what view_at found, if not a surface */
	uint32_t hit_edges;

	/* ---- wallpapers (wallpaper.c) ---- */
	struct wlr_texture *wall_tex[MAX_WS]; /* per workspace, NULL = aurora */
	struct wlr_texture *wall_owned[MAX_WS + 1];

	/* listeners on globals; removed in one go at shutdown */
	struct wl_listener *global_listeners[64];
	int n_global_listeners;
	struct wl_listener layout_change, output_manager_apply, output_manager_test;
	struct wl_listener output_power_set_mode;
	struct wl_listener new_virtual_keyboard, new_virtual_pointer, new_constraint;
	struct wl_listener new_shortcuts_inhibitor, new_idle_inhibitor;
	struct wl_listener swipe_begin, swipe_update, swipe_end;
	struct wl_listener pinch_begin, pinch_update, pinch_end, hold_begin, hold_end;
	struct wl_listener new_lock, lock_new_surface, lock_unlock, lock_destroy;
	struct wl_listener workspace_commit, new_decoration, set_gamma;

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
void server_listen(struct wz_server *server, struct wl_signal *signal,
	struct wl_listener *listener, wl_notify_func_t notify);
void spawn(const char *cmd);
void server_damage(struct wz_server *server);
/* Asks for frame events without redrawing anything (frame callbacks, ticks). */
void server_schedule_frame(struct wz_server *server);
/* Redraws a box given in layout coordinates. */
void damage_layout_box(struct wz_server *server, const struct wlr_box *box);
/* A surface committed: redraws what it changed. */
void damage_surface_commit(struct wz_server *server, struct wlr_surface *surface);
bool view_visible(struct wz_view *view, int ws);
struct wz_view *view_from_surface(struct wlr_surface *surface);
struct wz_view *focused_view(struct wz_server *server);
struct wz_view *top_view(struct wz_server *server);
void focus_top(struct wz_server *server);
void keyboard_enter(struct wz_server *server, struct wlr_surface *surface);
void view_close(struct wz_view *view);
void view_toggle_maximize(struct wz_view *view);
void view_set_fullscreen(struct wz_view *view, bool fullscreen);
void view_set_minimized(struct wz_view *view, bool minimized);
const char *view_title(struct wz_view *v); /* never NULL */
const char *view_app_id(struct wz_view *v);
void view_activate(struct wz_view *view);
struct wlr_box view_geo(struct wz_view *view);
void view_clamp(struct wz_view *view);
void view_move(struct wz_view *view, double x, double y);
void views_fit_outputs(struct wz_server *server);
void view_evacuate(struct wz_view *view, struct wz_output *dest, double dx, double dy);
void process_motion(struct wz_server *server, uint32_t time);
void cube_drag_end(struct wz_server *server);
bool workspace_animated(struct wz_server *server); /* the cube turns them */
void arrange_layers(struct wz_output *output);
void cancel_modes(struct wz_server *server);
struct wz_output *output_at(struct wz_server *server, double lx, double ly);
void view_focus(struct wz_view *view);
int view_width(struct wz_view *view);
struct wlr_surface *view_surface(struct wz_view *view);
struct wlr_box view_local_geo(struct wz_view *view);
void view_for_each_surface(struct wz_view *view, wlr_surface_iterator_func_t it,
	void *data);
int view_height(struct wz_view *view);
void workspace_switch(struct wz_server *server, int ws, struct wz_view *carry);
void workspace_rotate(struct wz_server *server, int direction, bool carry_focused);
void workspaces_set_count(struct wz_server *server, int count);
bool wz_fixed_key(struct wz_server *server, uint32_t sym, uint32_t mods);
void wz_run_action(struct wz_server *server, const struct wz_binding *binding);
double ws_step(struct wz_server *server);

/* config.c */
void config_load(struct wz_config *config, const char *path);
void config_free(struct wz_config *config);
char *config_default_path(void); /* NULL if there is none ($WOMPIZ_CONFIG="") */
struct wz_output_cfg *config_find_output(struct wz_config *config, const char *name);
void config_reload(struct wz_server *server);
void config_watch_init(struct wz_server *server);
void config_watch_finish(struct wz_server *server);

/* output.c */
void output_init(struct wz_server *server);
void output_update_surfaces(struct wz_server *server);
void output_manager_schedule_update(struct wz_server *server);
void output_config_changed(struct wz_server *server, struct wz_config *old);
bool output_add_headless(struct wz_server *server, int width, int height);
bool output_remove(struct wz_server *server, const char *name);
int output_transform_parse(const char *s);
const char *output_transform_name(int transform);

/* input.c */
void input_init(struct wz_server *server);
void input_config_changed(struct wz_server *server, struct wz_config *old);
void input_notify_activity(struct wz_server *server);
bool input_shortcuts_inhibited(struct wz_server *server);
void input_pointer_focus_changed(struct wz_server *server);
bool input_constrain_motion(struct wz_server *server, double *dx, double *dy);
void input_relative_motion(struct wz_server *server, uint32_t time_msec,
	double dx, double dy, double udx, double udy);

/* session.c */
void session_init(struct wz_server *server);
void session_start(struct wz_server *server);
void session_lock_output_rendered(struct wz_output *output);
struct wlr_surface *session_lock_surface_at(struct wz_server *server, double lx,
	double ly, double *sx, double *sy);
void session_tick(struct wz_server *server);
void toplevel_map(struct wz_view *view);
void toplevel_unmap(struct wz_view *view);
void toplevel_update_state(struct wz_view *view);
void decoration_view_initialized(struct wz_view *view);
void session_workspaces_changed(struct wz_server *server);

/* deco.c */
bool view_wants_ssd(struct wz_view *view);
struct wz_deco_ext view_deco_ext(struct wz_view *view);
enum wz_deco_part deco_part_at(struct wz_view *view, double lx, double ly,
	uint32_t *edges);
void deco_prepare(struct wz_server *server);
void deco_config_changed(struct wz_server *server);
struct wlr_texture *deco_take_texture(struct wz_view *view);
void deco_view_destroy(struct wz_view *view);
void deco_finish(struct wz_server *server);

/* wallpaper.c */
void wallpaper_load(struct wz_server *server);
void wallpaper_finish(struct wz_server *server);
#define WALL_SPACE MAX_WS /* the palette behind the cube and expo */
/* Workspace ws's wallpaper (image or aurora) over the layout rect. */
/* an image file as a texture (gdk-pixbuf), or NULL (logged) */
struct wlr_texture *wallpaper_load_image(struct wz_server *s, const char *path);
void wallpaper_draw(struct wz_server *server, const mat4 mvp, int ws, double x,
	double y, double w, double h, float alpha);
/* The aurora of palette pal on a 3D quad (the cube's caps). */
void wallpaper_draw_aurora_quad(const mat4 mvp, int pal, const float c[4][3],
	float seed, float alpha);

/* ipc.c */
void ipc_init(struct wz_server *server, const char *wayland_display);
void ipc_frame_tick(struct wz_server *server);
void ipc_finish(void);
/* events for "subscribe" clients */
void ipc_event_workspace(struct wz_server *server);
void ipc_event_window(struct wz_server *server, struct wz_view *view, const char *change);
void ipc_event_effect(struct wz_server *server, const struct wz_effect *fx);
void ipc_event_config(struct wz_server *server);

/* render.c */
bool render_init(struct wz_server *server);
void render_output(struct wz_output *output);
void render_frame_done(struct wz_output *output); /* a frame with nothing to draw */
void output_update_vrr(struct wz_output *output, struct wlr_output_state *state);
void render_output_cleanup(struct wz_output *output);
void render_finish(struct wz_server *server);
/* Nothing but the current workspace, unscaled: only damage needs drawing. */
bool render_is_plain(struct wz_server *server);
bool render_gpu_timing(void); /* GPU timer queries work */
/* Adds a layout box to o's damage without asking for a frame. */
void output_add_damage(struct wz_output *o, struct wlr_box box);
double ms_since(const struct timespec *t0);
bool view_on_output_fullscreen(struct wz_output *output, struct wz_view **out);
/* How window v is drawn: its plain state run through the effects. */
void view_paint_state(const struct wz_paint_ctx *pc, struct wz_view *view,
	struct wz_window_paint *wp);
/* The window frame (geometry plus decoration), window-local. */
struct wlr_box view_frame_box(struct wz_view *view);
/* Draws workspace ws of output o with projection proj (into a face, or
 * live: as it shows on screen). */
void render_workspace(struct wz_output *o, int ws, const mat4 proj, bool live);
/* Text drawn with Pango into a texture (text.c): fg on a rounded bg (NULL
 * for none), pad pixels around it, ellipsized past max_width (0: no
 * limit); *w, *h get its size in layout pixels. Not inside a render pass. */
struct wlr_texture *text_texture(struct wz_server *s, const char *text, const char *font,
	float scale, const float fg[4], const float bg[4], int pad, int max_width, int *w,
	int *h);

/* A window's last frame, title bar and shape (snapshot.c), for close and
 * minimize animations. */
#define SNAP_GRID 13
struct wz_snapshot {
	struct wlr_buffer *buffer;
	int ws;
	double x, y; /* surface origin */
	int w, h; /* surface size */
	float opacity;
	struct wlr_box frame; /* window-local frame (title bar included) */
	void *shape; /* float[SNAP_GRID][SNAP_GRID][2], NULL: rigid */
	struct wlr_texture *deco_tex; /* the title bar, if it had one */
	struct wlr_box deco_box; /* where, relative to x, y */
};
struct wz_snapshot *snapshot_take(struct wz_server *s, struct wz_view *v);
void snapshot_free(struct wz_snapshot *sn);
struct wlr_texture *snapshot_texture(struct wz_snapshot *sn);
struct wz_deform snapshot_deform(struct wz_snapshot *sn); /* its own shape */
/* d: NULL for its own shape */
void snapshot_draw(struct wz_snapshot *sn, const mat4 mvp, const struct wz_deform *d,
	float alpha, float dim);

/* windows: false draws the workspace without them (3D windows) */
void render_workspace_ex(struct wz_output *o, int ws, const mat4 proj, bool live,
	bool windows);
/* one window with its paint state, through proj (may be 3D) */
void render_window(const struct wz_paint_ctx *pc, struct wz_view *v, const mat4 proj);
/* Layout point -> where on window v (layout coordinates of the unpainted
 * window) it shows; false if v isn't drawn there. */
bool view_unpaint(struct wz_server *server, struct wz_view *view, double lx, double ly,
	double *wx, double *wy);
/* The topmost window whose frame is drawn at (lx, ly). */
struct wz_view *view_at_painted(struct wz_server *server, double lx, double ly);

static inline double clampd(double v, double lo, double hi) {
	return v < lo ? lo : v > hi ? hi : v;
}

/* damage.c */
void server_new_surface(struct wl_listener *listener, void *data);

/* view.c */
struct wlr_surface *view_surface_at(struct wz_view *v, double sx, double sy,
		double *out_x, double *out_y);
void view_sync_position(struct wz_view *v);
void view_set_maximized_state(struct wz_view *v, bool on);
void view_set_frame(struct wz_view *v, struct wlr_box f);
void view_map(struct wl_listener *listener, void *data);
void view_unmap(struct wl_listener *listener, void *data);
void view_commit(struct wl_listener *listener, void *data);
void view_destroy(struct wl_listener *listener, void *data);

/* xdg.c */
void track_popup(struct wlr_xdg_popup *xdg_popup);
void server_new_xdg_toplevel(struct wl_listener *listener, void *data);
void server_new_xdg_popup(struct wl_listener *listener, void *data);
void request_activate(struct wl_listener *listener, void *data);

/* layer.c */
struct wz_layer *layer_at(struct wz_server *s, int layer, double lx, double ly,
		struct wlr_surface **surface, double *sx, double *sy);
void server_new_layer_surface(struct wl_listener *listener, void *data);

/* xwayland.c */
void new_xwayland_surface(struct wz_server *s, struct wlr_xwayland_surface *xw);
void server_new_xwayland_surface(struct wl_listener *listener, void *data);
void xwayland_ready(struct wl_listener *listener, void *data);

/* cursor.c */
void begin_interactive(struct wz_view *v, enum wz_cursor_mode mode,
		uint32_t edges);
void end_interactive(struct wz_server *s);
void deco_hover(struct wz_server *s, struct wz_view *v, enum wz_deco_part part,
		uint32_t edges);
void cursor_motion(struct wl_listener *listener, void *data);
void cursor_motion_absolute(struct wl_listener *listener, void *data);
void cursor_button(struct wl_listener *listener, void *data);
void cursor_axis(struct wl_listener *listener, void *data);
void cursor_frame(struct wl_listener *listener, void *data);
void seat_request_cursor(struct wl_listener *listener, void *data);
void request_cursor_shape(struct wl_listener *listener, void *data);
void seat_request_set_selection(struct wl_listener *listener, void *data);
void seat_request_set_primary_selection(struct wl_listener *listener, void *data);

/* keybind.c: a key press that is a shortcut runs it and returns true */
bool handle_binding(struct wz_server *s, struct wlr_keyboard *wk, uint32_t keycode);

/* input.c */
struct wlr_keyboard_shortcuts_inhibitor_v1 *input_focused_inhibitor(
		struct wz_server *s);

/* workspace.c */
void workspace_jump(struct wz_server *s, int ws);

#endif
