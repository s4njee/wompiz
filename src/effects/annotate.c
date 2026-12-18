/*
 * Annotate: draw on the screen. Super+Alt+drag with the left button draws,
 * Super+Alt+right click wipes everything ("annotate clear" too). The
 * strokes stay over all windows until cleared.
 */
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <linux/input-event-codes.h>
#include <wlr/types/wlr_cursor.h>
#include <wlr/types/wlr_keyboard.h>
#include <wlr/types/wlr_pointer.h>
#include "../wompiz.h"

enum { OPT_COLOR, OPT_WIDTH };
static const struct wz_option options[] = {
	[OPT_COLOR] = { "color", "Colour", NULL, WZ_OPT_COLOR, "#ff3040" },
	[OPT_WIDTH] = { "width", "Width", "Line width in pixels", WZ_OPT_FLOAT, "4", 1, 40 },
	{ 0 },
};

static struct wz_effect fx;

struct stroke {
	struct wl_list link;
	float color[3];
	float width;
	int n, cap;
	float (*pts)[2]; /* layout coordinates */
};

static struct {
	struct wl_list strokes; /* oldest first */
	struct stroke *drawing; /* the one the pointer is drawing */
} an = { .strokes = { &an.strokes, &an.strokes } };

/* round dots: discard outside the circle */
static struct gl_prog prog_dot = GL_PROG(
	"precision mediump float;\n"
	"varying vec2 v_uv;\n"
	"uniform vec4 u_color;\n"
	"void main() {\n"
	"  float d = length(v_uv - 0.5) * 2.0;\n"
	"  float a = 1.0 - smoothstep(0.85, 1.0, d);\n"
	"  gl_FragColor = u_color * a;\n"
	"}\n", "u_color");
static struct gl_prog prog_line = GL_PROG(
	"precision mediump float;\n"
	"uniform vec4 u_color;\n"
	"void main() {\n"
	"  gl_FragColor = u_color;\n"
	"}\n", "u_color");

static struct wlr_box stroke_box(struct stroke *st, int from) {
	double x0 = 1e9, y0 = 1e9, x1 = -1e9, y1 = -1e9;
	for (int i = from; i < st->n; i++) {
		x0 = fmin(x0, st->pts[i][0]);
		y0 = fmin(y0, st->pts[i][1]);
		x1 = fmax(x1, st->pts[i][0]);
		y1 = fmax(y1, st->pts[i][1]);
	}
	double r = st->width + 2;
	return (struct wlr_box){ (int)floor(x0 - r), (int)floor(y0 - r),
		(int)ceil(x1 - x0 + 2 * r), (int)ceil(y1 - y0 + 2 * r) };
}

static void damage_box(struct wz_server *s, struct wlr_box b) {
	struct wz_output *o;
	wl_list_for_each(o, &s->outputs, link) {
		output_add_damage(o, b);
		wlr_output_schedule_frame(o->wlr_output);
	}
}

static void add_point(struct wz_server *s, struct stroke *st, double x, double y) {
	if (st->n && hypot(st->pts[st->n - 1][0] - x, st->pts[st->n - 1][1] - y) < 1.5) {
		return;
	}
	if (st->n == st->cap) {
		st->cap = st->cap ? st->cap * 2 : 64;
		st->pts = realloc(st->pts, st->cap * sizeof(st->pts[0]));
	}
	st->pts[st->n][0] = x;
	st->pts[st->n][1] = y;
	st->n++;
	damage_box(s, stroke_box(st, st->n > 1 ? st->n - 2 : 0));
}

static void clear_all(struct wz_server *s) {
	struct stroke *st, *tmp;
	wl_list_for_each_safe(st, tmp, &an.strokes, link) {
		wl_list_remove(&st->link);
		free(st->pts);
		free(st);
	}
	an.drawing = NULL;
	if (s->grab_effect == &fx) {
		s->grab_effect = NULL;
		s->cursor_mode = CUR_PASSTHROUGH;
	}
	server_damage(s);
}

static void draw_stroke(struct stroke *st, const mat4 proj) {
	float r = st->width / 2;
	/* segments as quads... */
	if (st->n > 1 && gl_use(&prog_line, proj)) {
		glUniform4f(prog_line.u[0], st->color[0], st->color[1], st->color[2], 1);
		float *v = malloc(sizeof(float) * 5 * 6 * (st->n - 1));
		int k = 0;
		for (int i = 0; i + 1 < st->n; i++) {
			float *a = st->pts[i], *b = st->pts[i + 1];
			float dx = b[0] - a[0], dy = b[1] - a[1], l = hypotf(dx, dy);
			if (l < 1e-3f) {
				continue;
			}
			float nx = -dy / l * r, ny = dx / l * r;
			const float q[4][2] = { { a[0] + nx, a[1] + ny }, { b[0] + nx, b[1] + ny },
				{ a[0] - nx, a[1] - ny }, { b[0] - nx, b[1] - ny } };
			const int order[6] = { 0, 1, 2, 2, 1, 3 };
			for (int t = 0; t < 6; t++) {
				float *p = v + k++ * 5;
				p[0] = q[order[t]][0];
				p[1] = q[order[t]][1];
				p[2] = p[3] = p[4] = 0;
			}
		}
		gl_draw_tris(&prog_line, k, v);
		free(v);
	}
	/* ...with round joints and ends */
	if (gl_use(&prog_dot, proj)) {
		glUniform4f(prog_dot.u[0], st->color[0], st->color[1], st->color[2], 1);
		float *v = malloc(sizeof(float) * 5 * 6 * st->n);
		int k = 0;
		for (int i = 0; i < st->n; i++) {
			float x = st->pts[i][0], y = st->pts[i][1];
			const float q[4][4] = { { x - r, y - r, 0, 0 }, { x + r, y - r, 1, 0 },
				{ x - r, y + r, 0, 1 }, { x + r, y + r, 1, 1 } };
			const int order[6] = { 0, 1, 2, 2, 1, 3 };
			for (int t = 0; t < 6; t++) {
				float *p = v + k++ * 5;
				p[0] = q[order[t]][0];
				p[1] = q[order[t]][1];
				p[2] = 0;
				p[3] = q[order[t]][2];
				p[4] = q[order[t]][3];
			}
		}
		gl_draw_tris(&prog_dot, k, v);
		free(v);
	}
}

static bool prepare_output(struct wz_output *o) {
	return !wl_list_empty(&an.strokes);
}

static void paint_overlay(struct wz_output *o) {
	if (wl_list_empty(&an.strokes)) {
		return;
	}
	mat4 proj;
	gl_output_proj(proj, o);
	struct stroke *st;
	wl_list_for_each(st, &an.strokes, link) {
		draw_stroke(st, proj);
	}
}

static bool chord(uint32_t mods) {
	uint32_t want = WLR_MODIFIER_LOGO | WLR_MODIFIER_ALT;
	return (mods & (want | WLR_MODIFIER_CTRL | WLR_MODIFIER_SHIFT)) == want;
}

static bool button(struct wz_server *s, const struct wlr_pointer_button_event *e,
		uint32_t mods) {
	bool pressed = e->state == WL_POINTER_BUTTON_STATE_PRESSED;
	if (an.drawing) {
		if (!pressed && e->button == BTN_LEFT) {
			an.drawing = NULL;
			s->grab_effect = NULL;
			s->cursor_mode = CUR_PASSTHROUGH;
		}
		return true;
	}
	if (!pressed || !chord(mods)) {
		return false;
	}
	if (e->button == BTN_RIGHT) {
		clear_all(s);
		return true;
	}
	if (e->button != BTN_LEFT) {
		return false;
	}
	struct stroke *st = calloc(1, sizeof(*st));
	memcpy(st->color, fx_opt(s, &fx, OPT_COLOR)->color, sizeof(st->color));
	st->width = fx_num(s, &fx, OPT_WIDTH);
	wl_list_insert(an.strokes.prev, &st->link);
	an.drawing = st;
	add_point(s, st, s->cursor->x, s->cursor->y);
	s->grab_effect = &fx;
	s->cursor_mode = CUR_EFFECT;
	return true;
}

static bool motion(struct wz_server *s, uint32_t time) {
	if (!an.drawing) {
		return false;
	}
	add_point(s, an.drawing, s->cursor->x, s->cursor->y);
	return true;
}

static void cancel(struct wz_server *s) {
	if (an.drawing) {
		an.drawing = NULL;
		if (s->grab_effect == &fx) {
			s->grab_effect = NULL;
			s->cursor_mode = CUR_PASSTHROUGH;
		}
	}
}

static void configure(struct wz_server *s) {
	if (!fx_on(s, &fx)) {
		clear_all(s);
	}
}

static const char *const actions[] = { "annotate", NULL };

/* "annotate clear", or "annotate X0 Y0 X1 Y1 ..." draws a stroke */
static bool action(struct wz_server *s, const char *name, const char *arg) {
	if (!arg) {
		return false;
	}
	if (!strcmp(arg, "clear")) {
		clear_all(s);
		return true;
	}
	struct stroke *st = calloc(1, sizeof(*st));
	memcpy(st->color, fx_opt(s, &fx, OPT_COLOR)->color, sizeof(st->color));
	st->width = fx_num(s, &fx, OPT_WIDTH);
	const char *p = arg;
	double x, y;
	int used;
	while (sscanf(p, "%lf %lf%n", &x, &y, &used) == 2) {
		add_point(s, st, x, y);
		p += used;
	}
	if (st->n == 0) {
		free(st);
		return false;
	}
	wl_list_insert(an.strokes.prev, &st->link);
	return true;
}

static void status(struct wz_server *s, char *buf, size_t len) {
	snprintf(buf, len, "annotations=%d", wl_list_length(&an.strokes));
}

static struct wz_effect fx = {
	.name = "annotate",
	.label = "Annotate",
	.description = "Draw on the screen with Super+Alt+drag; Super+Alt+right click "
		"wipes it",
	.category = "Utility",
	.default_on = false,
	.order = 95,
	.options = options,
	.configure = configure,
	.finish = clear_all,
	.prepare_output = prepare_output,
	.paint_overlay = paint_overlay,
	.button = button,
	.motion = motion,
	.cancel = cancel,
	.actions = actions,
	.action = action,
	.status = status,
};
WZ_EFFECT(fx)
