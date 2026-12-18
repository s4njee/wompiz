/*
 * Blur: what is behind translucent windows and panels shows through
 * frosted, not sharp.
 *
 * Under each such window, the part of the frame drawn so far is copied
 * into a texture, blurred with the dual Kawase method (a few passes down
 * to smaller and smaller sizes, then back up, each pass sampling a small
 * pattern around every pixel), and drawn back through the window's shape.
 * Its own content is then drawn over it as usual.
 */
#include <math.h>
#include <stdlib.h>
#include <string.h>
#include <wlr/render/gles2.h>
#include <wlr/types/wlr_compositor.h>
#include <wlr/types/wlr_layer_shell_v1.h>
#include "../wompiz.h"

enum { OPT_PASSES, OPT_OFFSET, OPT_ALL, OPT_PANELS };
static const struct wz_option options[] = {
	[OPT_PASSES] = { "passes", "Strength", "Blur passes: each one doubles the radius",
		WZ_OPT_INT, "3", 1, 6 },
	[OPT_OFFSET] = { "offset", "Spread", "Sample distance in each pass", WZ_OPT_FLOAT,
		"2.5", 0.5, 10 },
	[OPT_ALL] = { "all_windows", "Every window", "Blur behind windows even when they "
		"look opaque (no transparency of their own)", WZ_OPT_BOOL, "no" },
	[OPT_PANELS] = { "panels", "Panels", "Blur behind translucent panels and docks",
		WZ_OPT_BOOL, "yes" },
	{ 0 },
};

static struct wz_effect fx;

#define MAX_LEVELS 7

/* Scratch textures, grown to the biggest region seen: level 0 holds the
 * copy of the frame (RGB, which any framebuffer can be copied into) and
 * the final result; level i is 1/2^i of the size. */
static struct {
	GLuint copy;
	GLuint tex[MAX_LEVELS], fbo[MAX_LEVELS];
	int cap_w, cap_h;
} bl;

#define FS_HEAD \
	"precision mediump float;\n" \
	"varying vec2 v_uv;\n" \
	"uniform sampler2D u_tex;\n" \
	"uniform vec2 u_half;\n" \
	"uniform vec2 u_max;\n" \
	"vec4 s(vec2 uv) { return texture2D(u_tex, clamp(uv, vec2(0.0), u_max)); }\n"

static struct gl_prog prog_down = GL_PROG(FS_HEAD
	"void main() {\n"
	"  vec2 h = u_half;\n"
	"  vec4 sum = s(v_uv) * 4.0 + s(v_uv - h) + s(v_uv + h)\n"
	"    + s(v_uv + vec2(h.x, -h.y)) + s(v_uv - vec2(h.x, -h.y));\n"
	"  gl_FragColor = sum / 8.0;\n"
	"}\n", "u_half", "u_max");

static struct gl_prog prog_up = GL_PROG(FS_HEAD
	"void main() {\n"
	"  vec2 h = u_half;\n"
	"  vec4 sum = s(v_uv + vec2(-h.x * 2.0, 0.0)) + s(v_uv + vec2(-h.x, h.y)) * 2.0\n"
	"    + s(v_uv + vec2(0.0, h.y * 2.0)) + s(v_uv + vec2(h.x, h.y)) * 2.0\n"
	"    + s(v_uv + vec2(h.x * 2.0, 0.0)) + s(v_uv + vec2(h.x, -h.y)) * 2.0\n"
	"    + s(v_uv + vec2(0.0, -h.y * 2.0)) + s(v_uv + vec2(-h.x, -h.y)) * 2.0;\n"
	"  gl_FragColor = sum / 12.0;\n"
	"}\n", "u_half", "u_max");

/* the result, through the window's shape: texel = where the pixel is */
static struct gl_prog prog_show = GL_PROG(
	"precision mediump float;\n"
	"uniform sampler2D u_tex;\n"
	"uniform float u_alpha;\n"
	"uniform vec2 u_origin;\n"
	"uniform vec2 u_size;\n"
	"void main() {\n"
	"  vec2 uv = (gl_FragCoord.xy - u_origin) / u_size;\n"
	"  gl_FragColor = vec4(texture2D(u_tex, uv).rgb, 1.0) * u_alpha;\n"
	"}\n", "u_origin", "u_size");

static void level_size(int i, int *w, int *h) {
	*w = (bl.cap_w + (1 << i) - 1) >> i;
	*h = (bl.cap_h + (1 << i) - 1) >> i;
}

static void make_tex(GLuint t, GLenum fmt, int w, int h) {
	glBindTexture(GL_TEXTURE_2D, t);
	glTexImage2D(GL_TEXTURE_2D, 0, fmt, w, h, 0, fmt, GL_UNSIGNED_BYTE, NULL);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
}

static void ensure_textures(int w, int h) {
	if (bl.copy && w <= bl.cap_w && h <= bl.cap_h) {
		return;
	}
	if (bl.copy) {
		glDeleteTextures(1, &bl.copy);
		glDeleteTextures(MAX_LEVELS, bl.tex);
		glDeleteFramebuffers(MAX_LEVELS, bl.fbo);
	}
	bl.cap_w = w > bl.cap_w ? w : bl.cap_w;
	bl.cap_h = h > bl.cap_h ? h : bl.cap_h;
	glGenTextures(1, &bl.copy);
	make_tex(bl.copy, GL_RGB, bl.cap_w, bl.cap_h);
	glGenTextures(MAX_LEVELS, bl.tex);
	glGenFramebuffers(MAX_LEVELS, bl.fbo);
	for (int i = 0; i < MAX_LEVELS; i++) {
		int lw, lh;
		level_size(i, &lw, &lh);
		make_tex(bl.tex[i], GL_RGBA, lw, lh);
		glBindFramebuffer(GL_FRAMEBUFFER, bl.fbo[i]);
		glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D,
			bl.tex[i], 0);
	}
	glBindTexture(GL_TEXTURE_2D, 0);
}

/* One pass: the top-left (sw x sh) of texture src (cap size scw x sch)
 * onto the top-left (dw x dh) of level dst. */
static void pass(struct gl_prog *p, GLuint src, int sw, int sh, int scw, int sch,
		int dst, int dw, int dh, float off) {
	mat4 id;
	m_ident(id);
	glBindFramebuffer(GL_FRAMEBUFFER, bl.fbo[dst]);
	glViewport(0, 0, dw, dh);
	if (!gl_use(p, id)) {
		return;
	}
	glActiveTexture(GL_TEXTURE0);
	glBindTexture(GL_TEXTURE_2D, src);
	glUniform1i(p->tex, 0);
	glUniform2f(p->u[0], off / scw, off / sch);
	glUniform2f(p->u[1], (sw - 0.5f) / scw, (sh - 0.5f) / sch);
	const float c[4][3] = { { -1, -1, 0 }, { 1, -1, 0 }, { -1, 1, 0 }, { 1, 1, 0 } };
	gl_draw_quad3(p, c, 0, 0, (float)sw / scw, (float)sh / sch);
}

/* Blurs what is under rect (lx, ly, w, h) of d drawn through mvp, and
 * draws it there with `alpha`. */
static void blur_behind(struct wz_server *s, const mat4 mvp, const struct wz_deform *d,
		double lx, double ly, double w, double h, float alpha) {
	if (w <= 0 || h <= 0 || alpha <= 0) {
		return;
	}
	GLint vp[4], fb, scissor[4];
	glGetIntegerv(GL_VIEWPORT, vp);
	glGetIntegerv(GL_FRAMEBUFFER_BINDING, &fb);
	GLboolean scissoring = glIsEnabled(GL_SCISSOR_TEST);
	glGetIntegerv(GL_SCISSOR_BOX, scissor);

	/* where the window lands in the framebuffer, plus what the blur reaches */
	double x0 = 1e9, y0 = 1e9, x1 = -1e9, y1 = -1e9;
	for (int j = 0; j <= 4; j++) {
		for (int i = 0; i <= 4; i++) {
			float p[2], c[4];
			deform_point(d, lx + w * i / 4, ly + h * j / 4, p);
			for (int r = 0; r < 4; r++) {
				c[r] = mvp[r] * p[0] + mvp[4 + r] * p[1] + mvp[12 + r];
			}
			if (c[3] <= 1e-6f) {
				continue;
			}
			double px = vp[0] + (c[0] / c[3] + 1) / 2 * vp[2];
			double py = vp[1] + (c[1] / c[3] + 1) / 2 * vp[3];
			x0 = fmin(x0, px);
			y0 = fmin(y0, py);
			x1 = fmax(x1, px);
			y1 = fmax(y1, py);
		}
	}
	int passes = (int)clampd(fx_num(s, &fx, OPT_PASSES), 1, MAX_LEVELS - 1);
	float off = fx_num(s, &fx, OPT_OFFSET);
	double reach = off * (1 << passes) * 2;
	int bx = (int)fmax(vp[0], floor(x0 - reach)), by = (int)fmax(vp[1], floor(y0 - reach));
	int bx1 = (int)fmin(vp[0] + vp[2], ceil(x1 + reach));
	int by1 = (int)fmin(vp[1] + vp[3], ceil(y1 + reach));
	int bw = bx1 - bx, bh = by1 - by;
	if (bw < 4 || bh < 4) {
		return;
	}

	glDisable(GL_SCISSOR_TEST);
	glDisable(GL_BLEND);
	ensure_textures(bw, bh);
	glBindTexture(GL_TEXTURE_2D, bl.copy);
	glCopyTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, bx, by, bw, bh);

	/* down: copy -> 1 -> ... -> passes; up: back to 0 */
	int lw[MAX_LEVELS] = { 0 }, lh[MAX_LEVELS] = { 0 }, cw[MAX_LEVELS] = { 0 },
		ch[MAX_LEVELS] = { 0 };
	for (int i = 0; i <= passes; i++) {
		lw[i] = (bw + (1 << i) - 1) >> i;
		lh[i] = (bh + (1 << i) - 1) >> i;
		level_size(i, &cw[i], &ch[i]);
	}
	pass(&prog_down, bl.copy, lw[0], lh[0], cw[0], ch[0], 1, lw[1], lh[1], off);
	for (int i = 1; i < passes; i++) {
		pass(&prog_down, bl.tex[i], lw[i], lh[i], cw[i], ch[i], i + 1, lw[i + 1],
			lh[i + 1], off);
	}
	for (int i = passes; i > 0; i--) {
		pass(&prog_up, bl.tex[i], lw[i], lh[i], cw[i], ch[i], i - 1, lw[i - 1],
			lh[i - 1], off);
	}

	glBindFramebuffer(GL_FRAMEBUFFER, fb);
	glViewport(vp[0], vp[1], vp[2], vp[3]);
	if (scissoring) {
		glEnable(GL_SCISSOR_TEST);
		glScissor(scissor[0], scissor[1], scissor[2], scissor[3]);
	}
	glEnable(GL_BLEND);
	glBlendFunc(GL_ONE, GL_ONE_MINUS_SRC_ALPHA);
	if (!gl_use(&prog_show, mvp)) {
		return;
	}
	glActiveTexture(GL_TEXTURE0);
	glBindTexture(GL_TEXTURE_2D, bl.tex[0]);
	glUniform1i(prog_show.tex, 0);
	glUniform1f(prog_show.alpha, alpha);
	glUniform2f(prog_show.u[0], bx, by);
	glUniform2f(prog_show.u[1], cw[0], ch[0]);
	gl_draw_mesh(&prog_show, d, lx, ly, w, h, 0, 0, 1, 1);
}

/* Is the surface see-through anywhere inside box (surface-local)? */
static bool see_through(struct wlr_surface *surface, struct wlr_box box) {
	struct wlr_texture *t = wlr_surface_get_texture(surface);
	if (!t) {
		return false;
	}
	struct wlr_gles2_texture_attribs a;
	wlr_gles2_texture_get_attribs(t, &a);
	if (!a.has_alpha) {
		return false;
	}
	pixman_box32_t b = { box.x, box.y, box.x + box.width, box.y + box.height };
	return pixman_region32_contains_rectangle(&surface->opaque_region, &b) !=
		PIXMAN_REGION_IN;
}

static bool window_wants_blur(struct wz_server *s, struct wz_view *v) {
	struct wlr_surface *surface = view_surface(v);
	if (!surface) {
		return false;
	}
	return v->opacity < 1 || fx_bool(s, &fx, OPT_ALL) ||
		see_through(surface, view_local_geo(v));
}

static void paint_under(const struct wz_paint_ctx *pc, struct wz_view *v,
		const struct wz_window_paint *wp, const mat4 mvp, struct wlr_box frame) {
	struct wz_server *s = pc->server;
	if (!window_wants_blur(s, v)) {
		return;
	}
	/* translucent windows are see-through title bar and all */
	struct wlr_box r = v->opacity < 1 ? frame : view_local_geo(v);
	float fade = v->opacity > 0 ? fminf(1, wp->alpha / v->opacity) : 0;
	blur_behind(s, mvp, &wp->deform, r.x, r.y, r.width, r.height, fade);
}

static bool layer_wants_blur(struct wz_server *s, struct wz_layer *l) {
	if (!fx_bool(s, &fx, OPT_PANELS) || !l->mapped) {
		return false;
	}
	enum zwlr_layer_shell_v1_layer layer = l->ls->current.layer;
	if (layer != ZWLR_LAYER_SHELL_V1_LAYER_TOP &&
			layer != ZWLR_LAYER_SHELL_V1_LAYER_BOTTOM) {
		return false;
	}
	struct wlr_surface *surf = l->ls->surface;
	return see_through(surf, (struct wlr_box){ 0, 0, surf->current.width,
		surf->current.height });
}

static void paint_layer_under(struct wz_output *o, struct wz_layer *l, const mat4 proj) {
	if (!layer_wants_blur(o->server, l)) {
		return;
	}
	struct wlr_surface *surf = l->ls->surface;
	struct wz_deform d = { .x = l->x, .y = l->y };
	blur_behind(o->server, proj, &d, 0, 0, surf->current.width, surf->current.height, 1);
}

/* While anything is blurred, frames are drawn whole: a partial redraw
 * would blur the window's own old pixels into its background. */
static bool active(struct wz_server *s) {
	struct wz_view *v;
	wl_list_for_each(v, &s->views, link) {
		if (v->mapped && !v->minimized && v->ws == s->ws && window_wants_blur(s, v)) {
			return true;
		}
	}
	struct wz_output *o;
	wl_list_for_each(o, &s->outputs, link) {
		for (int i = 0; i < 4; i++) {
			struct wz_layer *l;
			wl_list_for_each(l, &o->layers[i], link) {
				if (layer_wants_blur(s, l)) {
					return true;
				}
			}
		}
	}
	return false;
}

static void configure(struct wz_server *s) {
	server_damage(s);
}

static struct wz_effect fx = {
	.name = "blur",
	.label = "Blur",
	.description = "What is behind translucent windows and panels shows through "
		"frosted",
	.category = "Appearance",
	.default_on = false,
	.order = 6, /* after the shadow under the window, before the window */
	.options = options,
	.configure = configure,
	.active = active,
	.paint_window_under = paint_under,
	.paint_layer_under = paint_layer_under,
};
WZ_EFFECT(fx)
