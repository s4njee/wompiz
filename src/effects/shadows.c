/*
 * Shadows: a soft drop shadow under every window, a rounded rectangle
 * blurred by a signed-distance shader. Clients that draw their own
 * (client-side decorations with a shadow margin) and fullscreen windows
 * get none.
 */
#include <string.h>
#include "../wompiz.h"

/* Soft drop shadow of a rounded rectangle; v_uv is in window pixels. */
static const char fs_shadow[] =
	"precision mediump float;\n"
	"varying vec2 v_uv;\n"
	"uniform vec2 u_size;\n"
	"uniform float u_radius;\n"
	"uniform float u_alpha;\n"
	"void main() {\n"
	"  vec2 h = u_size * 0.5;\n"
	"  vec2 q = abs(v_uv - h) - h + vec2(8.0);\n"
	"  float d = length(max(q, 0.0)) + min(max(q.x, q.y), 0.0) - 8.0;\n"
	"  float a = 1.0 - smoothstep(-u_radius * 0.5, u_radius, d);\n"
	"  gl_FragColor = vec4(0.0, 0.0, 0.0, a * a * u_alpha);\n"
	"}\n";

static struct gl_prog prog = GL_PROG(fs_shadow, "u_size", "u_radius");

enum { OPT_RADIUS, OPT_OFFSET, OPT_OPACITY };
static const struct wz_option options[] = {
	[OPT_RADIUS] = { "radius", "Blur radius", "How far the shadow spreads, in pixels",
		WZ_OPT_INT, "28", 0, 128 },
	[OPT_OFFSET] = { "offset", "Vertical offset", "How far below the window it falls",
		WZ_OPT_INT, "16", -64, 64 },
	[OPT_OPACITY] = { "opacity", "Opacity", NULL, WZ_OPT_FLOAT, "0.55", 0, 1 },
	{ 0 },
};

static struct wz_effect fx;

static void paint_under(const struct wz_paint_ctx *pc, struct wz_view *v,
		const struct wz_window_paint *wp, const mat4 mvp, struct wlr_box frame) {
	struct wlr_box geo = view_local_geo(v);
	struct wz_deco_ext ext = view_deco_ext(v);
	/* clients that draw their own shadows (CSD) have a geometry inset */
	bool own_shadow = !ext.top && (geo.x > 0 || geo.y > 0);
	if (v->fullscreen || own_shadow) {
		return;
	}
	struct wz_server *s = pc->server;
	double r = fx_num(s, &fx, OPT_RADIUS);
	mat4 m;
	memcpy(m, mvp, sizeof(mat4));
	m_translate(m, 0, fx_num(s, &fx, OPT_OFFSET), 0);
	if (!gl_use(&prog, m)) {
		return;
	}
	glUniform2f(prog.u[0], frame.width, frame.height);
	glUniform1f(prog.u[1], r);
	glUniform1f(prog.alpha, fx_num(s, &fx, OPT_OPACITY) * wp->alpha);
	/* uv carries window pixels relative to the frame */
	gl_draw_mesh(&prog, &wp->deform, frame.x - r, frame.y - r, frame.width + 2 * r,
		frame.height + 2 * r, -r, -r, frame.width + r, frame.height + r);
}

static struct wz_effect fx = {
	.name = "shadows",
	.label = "Window shadows",
	.description = "A soft drop shadow under each window",
	.category = "Appearance",
	.default_on = true,
	.order = 5,
	.options = options,
	.paint_window_under = paint_under,
};
WZ_EFFECT(fx)
