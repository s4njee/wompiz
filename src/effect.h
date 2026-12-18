/*
 * Effects: everything wompiz draws beyond plain windows is an effect
 * module in src/effects/, one file each. An effect describes itself (name,
 * options with types, ranges and defaults) and hooks into the frame, the
 * pointer and window events. The config file, IPC and the settings app
 * all work from that description, so a new effect needs nothing else:
 *
 *   [effects]
 *   NAME = yes|no          turns it on or off
 *   [NAME]
 *   OPTION = VALUE         its options (WOMPIZ_NAME_OPTION overrides)
 *
 * Hooks run in `order` (lower first); every hook is optional.
 */
#ifndef WOMPIZ_EFFECT_H
#define WOMPIZ_EFFECT_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "gl.h"

struct wz_server;
struct wz_output;
struct wz_view;
struct wlr_pointer_button_event;
struct wlr_pointer_axis_event;
struct wz_config;
struct wz_layer;
struct json_object;

#define WZ_MAX_EFFECTS 32
#define WZ_MAX_OPTIONS 16

enum wz_opt_type {
	WZ_OPT_BOOL,
	WZ_OPT_INT,
	WZ_OPT_FLOAT,
	WZ_OPT_COLOR, /* "#rrggbb" */
	WZ_OPT_STRING,
	WZ_OPT_CHOICE, /* one of `choices` */
};

struct wz_option {
	const char *name; /* key in the effect's section */
	const char *label; /* for the settings app */
	const char *description;
	enum wz_opt_type type;
	const char *def; /* default, written as in the config file */
	double min, max; /* numbers */
	const char *const *choices; /* WZ_OPT_CHOICE, NULL-terminated */
};

union wz_value {
	bool b;
	int i;
	double f;
	float color[3];
	char *s; /* WZ_OPT_STRING and WZ_OPT_CHOICE, owned */
};

/* How a window is drawn this frame; paint_window hooks change it. */
struct wz_window_paint {
	bool visible;
	float alpha, dim;
	/* 2D affine transform in layout coordinates, applied after the
	 * deformation: x' = m[0] x + m[2] y + m[4], y' = m[1] x + m[3] y + m[5] */
	double m[6];
	struct wz_deform deform; /* the window's shape (wobbly), rigid by default */
	const float *color; /* colour matrix (see gl_set_color_matrix), or NULL */
};

/* Pushes "scale by s around (ox, oy), then put that point at (tx, ty)". */
void wz_paint_scale_about(struct wz_window_paint *wp, double s, double ox, double oy,
	double tx, double ty);
bool wz_paint_is_identity(const struct wz_window_paint *wp);

/* What is being drawn: output o, workspace ws. live: the workspace as it
 * is on screen, not a cube or expo face. */
struct wz_paint_ctx {
	struct wz_server *server;
	struct wz_output *output;
	int ws;
	bool live;
};

enum wz_paint_stage {
	WZ_STAGE_ABOVE_WINDOWS, /* after the windows, before top panels */
};

enum wz_window_event_type {
	WZ_WIN_MAP, /* shown (also after a restore) */
	WZ_WIN_UNMAP, /* about to be hidden: its last buffer is still there */
	WZ_WIN_MINIMIZE, /* about to be minimized */
	WZ_WIN_DESTROY, /* free per-window data */
	WZ_WIN_GRAB, /* the user starts moving it, at (x, y) */
	WZ_WIN_DRAG, /* ... the pointer is now at (x, y) */
	WZ_WIN_RELEASE, /* ... and lets go */
	WZ_WIN_GEOMETRY, /* about to jump to a new size (maximize) */
};

struct wz_window_event {
	enum wz_window_event_type type;
	double x, y;
	/* an earlier effect animates this event (magic lamp minimize, burn
	 * close): later ones should not animate it too */
	bool claimed;
};

/* o->face_flags, set by a `faces` hook: how to draw the faces */
enum {
	WZ_FACES_NONE = 1, /* none: the effect draws everything itself */
	WZ_FACES_NO_WINDOWS = 2, /* the workspaces without their windows */
};

struct wz_effect {
	const char *name; /* [effects] key and section name: lowercase, _ */
	const char *label, *description, *category;
	bool default_on;
	int order;
	/* animates workspace switches (cube, wall): the first one on does,
	 * the others stay out of the way */
	bool switches_workspaces;
	const struct wz_option *options; /* ends with { 0 } */

	/* set by the registry */
	int id;
	int n_options;

	/* life: init/finish once, configure after any option or on/off change */
	void (*init)(struct wz_server *s);
	void (*finish)(struct wz_server *s);
	void (*configure)(struct wz_server *s);

	/* animation: true while still moving (keeps frames coming) */
	bool (*tick)(struct wz_server *s, double dt);
	/* true while it changes what outputs show beyond plain windows: those
	 * frames are redrawn whole and never scanned out */
	bool (*active)(struct wz_server *s);

	/* drawing a whole output instead of its workspace (cube, expo).
	 * faces: true to draw o this frame, from every workspace drawn into
	 * o->ws_tex first (the top-left o->face_res of each). key: up to 4
	 * numbers that describe the view: while they change, faces are drawn
	 * at half size. It may set o->face_flags (WZ_FACES_*). */
	bool (*faces)(struct wz_output *o, float key[4]);
	void (*paint_output)(struct wz_output *o);
	/* the plain workspace's projection (screen zoom) */
	void (*output_transform)(struct wz_output *o, mat4 proj);
	/* per window: change wp; must not change state (hit testing calls it) */
	void (*paint_window)(const struct wz_paint_ctx *pc, struct wz_view *v,
		struct wz_window_paint *wp);
	/* drawn under / over each window with its final transform; frame is
	 * the window-local box of its frame */
	void (*paint_window_under)(const struct wz_paint_ctx *pc, struct wz_view *v,
		const struct wz_window_paint *wp, const mat4 mvp, struct wlr_box frame);
	void (*paint_window_over)(const struct wz_paint_ctx *pc, struct wz_view *v,
		const struct wz_window_paint *wp, const mat4 mvp, struct wlr_box frame);
	void (*paint_workspace)(const struct wz_paint_ctx *pc, const mat4 proj,
		enum wz_paint_stage stage);
	/* before the render pass (textures can be made here, and damage
	 * added); true if it will draw an overlay on o (no scan-out then) */
	bool (*prepare_output)(struct wz_output *o);
	void (*paint_overlay)(struct wz_output *o); /* over everything */
	/* under each layer-shell surface (panels) */
	void (*paint_layer_under)(struct wz_output *o, struct wz_layer *l, const mat4 proj);
	/* post-processing: post says whether it changes o's whole frame this
	 * time; then the frame is drawn into a texture first, and paint_post
	 * draws it (buffer-sized, buffer orientation: uv 0..1 over NDC -1..1)
	 * onto the bound framebuffer. Effects chain in order. Overlays (the
	 * HUD) come after. */
	bool (*post)(struct wz_output *o);
	void (*paint_post)(struct wz_output *o, GLuint tex);

	/* pointer: true if handled. While s->grab_effect is this effect, it
	 * gets every button and motion. */
	bool (*button)(struct wz_server *s, const struct wlr_pointer_button_event *e,
		uint32_t mods);
	bool (*motion)(struct wz_server *s, uint32_t time);
	bool (*axis)(struct wz_server *s, const struct wlr_pointer_axis_event *e,
		uint32_t mods);

	/* keys: true if handled (before key bindings; Escape in overviews) */
	bool (*key)(struct wz_server *s, uint32_t sym, uint32_t mods);
	/* the held modifiers changed (Alt let go: the switcher picks) */
	void (*modifiers)(struct wz_server *s, uint32_t mods);
	/* drop any overview or grab (screen lock, Escape, a workspace jump) */
	void (*cancel)(struct wz_server *s);

	void (*window_event)(struct wz_server *s, struct wz_view *v,
		struct wz_window_event *e);
	void (*workspace_changed)(struct wz_server *s);
	void (*output_destroy)(struct wz_output *o); /* free per-output data */

	/* named actions for key bindings and IPC ("expo", "zoom-in"):
	 * actions lists them, NULL-terminated; action runs one (arg may be
	 * NULL; "on", "off" or "toggle" for modes) and says whether it did */
	const char *const *actions;
	bool (*action)(struct wz_server *s, const char *name, const char *arg);
	/* a short state for IPC "status", e.g. "expo=1"; may be NULL */
	void (*status)(struct wz_server *s, char *buf, size_t len);
};

void effect_register(struct wz_effect *fx);
#define WZ_EFFECT(var) \
	__attribute__((constructor)) static void register_##var(void) { \
		effect_register(&var); \
	}

/* the registry, in hook order */
int effects_count(void);
struct wz_effect *effect_at(int i);
struct wz_effect *effect_find(const char *name);
int effect_option_index(const struct wz_effect *fx, const char *name);

/* current state: on/off and option values (config, then IPC changes) */
bool fx_on(struct wz_server *s, const struct wz_effect *fx);
const union wz_value *fx_opt(struct wz_server *s, const struct wz_effect *fx, int i);
double fx_num(struct wz_server *s, const struct wz_effect *fx, int i);
bool fx_bool(struct wz_server *s, const struct wz_effect *fx, int i);

/* "value" in config syntax -> union (false if invalid) and back */
bool option_parse(const struct wz_option *opt, const char *text, union wz_value *out);
void option_format(const struct wz_option *opt, const union wz_value *v, char *buf,
	size_t len);
void option_value_free(const struct wz_option *opt, union wz_value *v);
void option_value_copy(const struct wz_option *opt, union wz_value *dst,
	const union wz_value *src);

/* per-window data slot for effect fx */
void **fx_window_data(struct wz_view *v, const struct wz_effect *fx);

/* dispatch (effect.c) */
bool effects_tick(struct wz_server *s, double dt);
void effects_init(struct wz_server *s);
void effects_finish(struct wz_server *s);
void effects_configure(struct wz_server *s); /* after a config change */
bool effects_any_active(struct wz_server *s);
void effects_window_event(struct wz_server *s, struct wz_view *v,
	enum wz_window_event_type type, double x, double y);
void effects_modifiers(struct wz_server *s, uint32_t mods);
/* the effect animating workspace switches, if any */
struct wz_effect *effects_ws_animator(struct wz_server *s);
void effects_paint_window(const struct wz_paint_ctx *pc, struct wz_view *v,
	struct wz_window_paint *wp);
bool effects_button(struct wz_server *s, const struct wlr_pointer_button_event *e,
	uint32_t mods);
bool effects_motion(struct wz_server *s, uint32_t time);
bool effects_axis(struct wz_server *s, const struct wlr_pointer_axis_event *e,
	uint32_t mods);
bool effects_key(struct wz_server *s, uint32_t sym, uint32_t mods);
void effects_cancel(struct wz_server *s);
void effects_workspace_changed(struct wz_server *s);
void effects_output_destroy(struct wz_output *o);
/* the effect offering action name; runs it if on */
struct wz_effect *effect_for_action(const char *name);
bool effects_action(struct wz_server *s, const char *name, const char *arg);
/* the first on effect that draws whole outputs now (cube, expo) */
struct wz_effect *effects_output_painter(struct wz_output *o, float key[4]);

/* config (config.c calls these) */
void effects_config_init(struct wz_config *c);
void effects_config_finish(struct wz_config *c);
void effects_config_free(struct wz_config *c);
bool effects_config_equal(const struct wz_config *a, const struct wz_config *b);
int effects_config_line(struct wz_config *c, const char *section, const char *key,
	const char *value);

/* sets an option or on/off at runtime (IPC); false and *err if invalid */
bool effect_set(struct wz_server *s, const char *effect, const char *option,
	const char *value, const char **err);
/* the effect list with options and values, as one JSON array */
char *effects_json(struct wz_server *s);
int effects_print(const char *config_path); /* wompiz -E */
struct json_object *effect_json(struct wz_server *s, const struct wz_effect *fx);

#endif
