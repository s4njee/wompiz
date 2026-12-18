/*
 * Colour filter, for accessibility or comfort: negative, greyscale, sepia,
 * or a correction for colour blindness (daltonize), on the whole screen or
 * on single windows ("filter-window" toggles the focused one).
 *
 * Each filter is one 3x3 colour matrix plus an offset. Windows get it
 * through the colour matrix of the standard shaders; the whole screen as
 * a pass over the finished frame.
 */
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "../wompiz.h"

enum { OPT_FILTER, OPT_SCREEN };
static const char *const filters[] = { "negative", "grayscale", "sepia", "protanopia",
	"deuteranopia", "tritanopia", NULL };
static const struct wz_option options[] = {
	[OPT_FILTER] = { "filter", "Filter", "negative, grayscale, sepia, or a correction "
		"for protanopia, deuteranopia or tritanopia (red, green or blue blindness)",
		WZ_OPT_CHOICE, "negative", .choices = filters },
	[OPT_SCREEN] = { "screen", "Whole screen", "Filter the whole screen, not only "
		"the windows it is turned on for", WZ_OPT_BOOL, "no" },
	{ 0 },
};

static struct wz_effect fx;

/* column major 3x3, then the offset (times alpha) */
static float matrix[12];

/* Machado et al. (2009), full severity, applied to RGB as most daltonize
 * tools do */
static const float sim[3][9] = {
	{ 0.152286f, 1.052583f, -0.204868f, 0.114503f, 0.786281f, 0.099216f,
	  -0.003882f, -0.048116f, 1.051998f },
	{ 0.367322f, 0.860646f, -0.227968f, 0.280085f, 0.672501f, 0.047413f,
	  -0.011820f, 0.042940f, 0.968881f },
	{ 1.255528f, -0.076749f, -0.178779f, -0.078411f, 0.930809f, 0.147602f,
	  0.004733f, 0.691367f, 0.303900f },
};

/* rows (as written) -> our column-major matrix */
static void set_rows(const float r[9], float off) {
	for (int row = 0; row < 3; row++) {
		for (int col = 0; col < 3; col++) {
			matrix[col * 3 + row] = r[row * 3 + col];
		}
	}
	matrix[9] = matrix[10] = matrix[11] = off;
}

static void build(struct wz_server *s) {
	const char *f = fx_opt(s, &fx, OPT_FILTER)->s;
	f = f ? f : "negative";
	if (!strcmp(f, "grayscale")) {
		const float r[9] = { 0.2126f, 0.7152f, 0.0722f, 0.2126f, 0.7152f, 0.0722f,
			0.2126f, 0.7152f, 0.0722f };
		set_rows(r, 0);
	} else if (!strcmp(f, "sepia")) {
		const float r[9] = { 0.393f, 0.769f, 0.189f, 0.349f, 0.686f, 0.168f, 0.272f,
			0.534f, 0.131f };
		set_rows(r, 0);
	} else if (!strcmp(f, "protanopia") || !strcmp(f, "deuteranopia") ||
			!strcmp(f, "tritanopia")) {
		/* daltonize: what the eye loses (rgb - simulated) is moved into the
		 * channels it still tells apart: M = I + D (I - S) */
		const float *S = sim[f[0] == 'p' ? 0 : f[0] == 'd' ? 1 : 2];
		const float D[9] = { 0, 0, 0, 0.7f, 1, 0, 0.7f, 0, 1 };
		float r[9];
		for (int i = 0; i < 3; i++) {
			for (int j = 0; j < 3; j++) {
				float sum = 0;
				for (int k = 0; k < 3; k++) {
					sum += D[i * 3 + k] * ((k == j) - S[k * 3 + j]);
				}
				r[i * 3 + j] = (i == j) + sum;
			}
		}
		set_rows(r, 0);
	} else { /* negative */
		const float r[9] = { -1, 0, 0, 0, -1, 0, 0, 0, -1 };
		set_rows(r, 1);
	}
}

struct window {
	bool on;
};

static bool window_on(struct wz_view *v) {
	struct window *w = *fx_window_data(v, &fx);
	return w && w->on;
}

static void paint_window(const struct wz_paint_ctx *pc, struct wz_view *v,
		struct wz_window_paint *wp) {
	if (window_on(v) && !fx_bool(pc->server, &fx, OPT_SCREEN)) {
		wp->color = matrix;
	}
}

static struct gl_prog prog_screen = GL_PROG(
	"precision mediump float;\n"
	"varying vec2 v_uv;\n"
	"uniform sampler2D u_tex;\n"
	"uniform mat3 u_cm;\n"
	"uniform vec3 u_co;\n"
	"void main() {\n"
	"  vec3 c = texture2D(u_tex, v_uv).rgb;\n"
	"  gl_FragColor = vec4(clamp(u_cm * c + u_co, 0.0, 1.0), 1.0);\n"
	"}\n", NULL);

static bool post(struct wz_output *o) {
	return fx_bool(o->server, &fx, OPT_SCREEN);
}

static void paint_post(struct wz_output *o, GLuint frame) {
	mat4 id;
	m_ident(id);
	gl_set_color_matrix(matrix);
	bool ok = gl_use(&prog_screen, id);
	gl_set_color_matrix(NULL);
	if (!ok) {
		return;
	}
	glActiveTexture(GL_TEXTURE0);
	glBindTexture(GL_TEXTURE_2D, frame);
	glUniform1i(prog_screen.tex, 0);
	gl_draw_fullscreen(&prog_screen);
}

static bool active(struct wz_server *s) {
	return fx_bool(s, &fx, OPT_SCREEN);
}

static void window_event(struct wz_server *s, struct wz_view *v,
		struct wz_window_event *e) {
	if (e->type == WZ_WIN_DESTROY) {
		free(*fx_window_data(v, &fx));
		*fx_window_data(v, &fx) = NULL;
	}
}

static void configure(struct wz_server *s) {
	build(s);
	server_damage(s);
}

static void init(struct wz_server *s) {
	build(s);
}

static const char *const actions[] = { "filter-window", "filter-screen", NULL };

/* "filter-window [on|off|toggle]" for the focused window, "filter-screen
 * [on|off|toggle]" (not saved; the "screen" option is) */
static bool action(struct wz_server *s, const char *name, const char *arg) {
	bool screen = !strcmp(name, "filter-screen");
	bool cur;
	struct wz_view *v = focused_view(s);
	if (screen) {
		cur = fx_bool(s, &fx, OPT_SCREEN);
	} else {
		if (!v) {
			return false;
		}
		cur = window_on(v);
	}
	bool on = !arg || !strcmp(arg, "toggle") ? !cur : !strcmp(arg, "on");
	if (screen) {
		const char *err;
		return effect_set(s, fx.name, "screen", on ? "yes" : "no", &err);
	}
	void **slot = fx_window_data(v, &fx);
	if (!*slot) {
		*slot = calloc(1, sizeof(struct window));
	}
	((struct window *)*slot)->on = on;
	server_damage(s);
	return true;
}

static struct wz_effect fx = {
	.name = "color_filter",
	.label = "Colour filter",
	.description = "Negative, greyscale, sepia or colour-blindness correction, for "
		"the screen or single windows",
	.category = "Accessibility",
	.default_on = false,
	.order = 90,
	.options = options,
	.init = init,
	.configure = configure,
	.active = active,
	.paint_window = paint_window,
	.post = post,
	.paint_post = paint_post,
	.window_event = window_event,
	.actions = actions,
	.action = action,
};
WZ_EFFECT(fx)
