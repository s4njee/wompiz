/*
 * All drawing. wompiz does not use the wlroots scene graph: it draws every
 * surface itself with GLES2 so windows can be deformed (wobbly), put on the
 * faces of a cube, shrunk into a workspace wall and so on.
 *
 * Coordinates: everything is drawn in layout coordinates with y pointing
 * down. wlroots buffers store their top row first, so an orthographic
 * projection that maps y=top to NDC -1 gives an upright image. The output's
 * scale needs nothing extra (the logical box is stretched over the whole
 * buffer); its transform (rotated or flipped panels) is one more matrix,
 * applied last.
 */
#include <math.h>
#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <EGL/egl.h>
#include <GLES2/gl2.h>
#include <GLES2/gl2ext.h>
#include <drm_fourcc.h>
#include <pango/pangocairo.h>
#include <wlr/render/gles2.h>
#include <wlr/render/pass.h>
#include <wlr/types/wlr_buffer.h>
#include <wlr/types/wlr_gamma_control_v1.h>
#include <wlr/util/transform.h>
#include <wlr/types/wlr_presentation_time.h>
#include <wlr/types/wlr_session_lock_v1.h>
#include <wlr/types/wlr_tearing_control_v1.h>
#include <wlr/util/log.h>
#include <wlr/util/region.h>
#include "wompiz.h"

_Static_assert(WOB_G == 4, "bezier evaluation assumes a 4x4 grid");

struct prog {
	GLuint id;
	GLint pos, uv, mvp, tex, alpha, dim;
	GLint size, radius, color, c1, c2, c3, seed;
};

static struct {
	struct prog rgba, rgbx, ext, shadow, wall, color;
	bool have_ext;
	/* GL_EXT_disjoint_timer_query, for the HUD and "stats" */
	bool have_timer;
	PFNGLGENQUERIESEXTPROC GenQueries;
	PFNGLBEGINQUERYEXTPROC BeginQuery;
	PFNGLENDQUERYEXTPROC EndQuery;
	PFNGLGETQUERYOBJECTUIVEXTPROC GetQueryObjectuiv;
	PFNGLGETQUERYOBJECTUI64VEXTPROC GetQueryObjectui64v;
} gl;

/* cube/expo faces drawn at reduced size use this much of their texture */
static float face_uv = 1;

/* the output being drawn, and its transform matrix */
static struct wlr_output *cur_output;
static struct wz_server *srv;
static float cur_otx[16];

/* ------------------------------------------------------------------ math */

typedef float mat4[16]; /* column major */

static void m_ident(mat4 m) {
	memset(m, 0, sizeof(mat4));
	m[0] = m[5] = m[10] = m[15] = 1;
}

static void m_mul(mat4 out, const mat4 a, const mat4 b) {
	mat4 r;
	for (int c = 0; c < 4; c++) {
		for (int row = 0; row < 4; row++) {
			float s = 0;
			for (int k = 0; k < 4; k++) {
				s += a[k * 4 + row] * b[c * 4 + k];
			}
			r[c * 4 + row] = s;
		}
	}
	memcpy(out, r, sizeof(mat4));
}

static void m_translate(mat4 m, float x, float y, float z) {
	mat4 t;
	m_ident(t);
	t[12] = x;
	t[13] = y;
	t[14] = z;
	m_mul(m, m, t);
}

static void m_scale(mat4 m, float x, float y, float z) {
	mat4 t;
	m_ident(t);
	t[0] = x;
	t[5] = y;
	t[10] = z;
	m_mul(m, m, t);
}

static void m_rot_y(mat4 m, float deg) {
	float a = deg * M_PI / 180, c = cosf(a), s = sinf(a);
	mat4 t;
	m_ident(t);
	t[0] = c;
	t[8] = s;
	t[2] = -s;
	t[10] = c;
	m_mul(m, m, t);
}

static void m_rot_x(mat4 m, float deg) {
	float a = deg * M_PI / 180, c = cosf(a), s = sinf(a);
	mat4 t;
	m_ident(t);
	t[5] = c;
	t[9] = -s;
	t[6] = s;
	t[10] = c;
	m_mul(m, m, t);
}

/* Maps the layout box onto NDC, y down. */
static void m_ortho_box(mat4 m, const struct wlr_box *b) {
	m_ident(m);
	m[0] = 2.0f / b->width;
	m[5] = 2.0f / b->height;
	m[12] = -1.0f - m[0] * b->x;
	m[13] = -1.0f - m[5] * b->y;
}

/* NDC of the output as the user sees it -> NDC of its buffer. */
static void m_output_transform(mat4 m, enum wl_output_transform t) {
	enum wl_output_transform inv = wlr_output_transform_invert(t);
	const struct wlr_fbox p[3] = { { 0, 0, 0, 0 }, { 1, 0, 0, 0 }, { 0, 1, 0, 0 } };
	struct wlr_fbox q[3];
	for (int i = 0; i < 3; i++) {
		wlr_fbox_transform(&q[i], &p[i], inv, 1, 1);
	}
	double bx = q[1].x - q[0].x, by = q[1].y - q[0].y;
	double cx = q[2].x - q[0].x, cy = q[2].y - q[0].y;
	m_ident(m);
	m[0] = bx;
	m[1] = by;
	m[4] = cx;
	m[5] = cy;
	m[12] = 2 * q[0].x - 1 + bx + cx;
	m[13] = 2 * q[0].y - 1 + by + cy;
}

static void m_perspective(mat4 m, float fovy_deg, float aspect, float n, float f) {
	float t = 1.0f / tanf(fovy_deg * M_PI / 360);
	memset(m, 0, sizeof(mat4));
	m[0] = t / aspect;
	m[5] = t;
	m[10] = (f + n) / (n - f);
	m[11] = -1;
	m[14] = 2 * f * n / (n - f);
}

/* Layout coordinates -> the buffer of output o, transform included. */
static void output_proj(mat4 out, struct wz_output *o) {
	mat4 ortho;
	m_ortho_box(ortho, &o->box);
	m_mul(out, cur_otx, ortho);
}

static double ease(double t) {
	t = clampd(t, 0, 1);
	return 1 - (1 - t) * (1 - t) * (1 - t);
}

static double lerp(double a, double b, double t) {
	return a + (b - a) * t;
}

/* --------------------------------------------------------------- shaders */

static const char *vs_src =
	"attribute vec3 a_pos;\n"
	"attribute vec2 a_uv;\n"
	"uniform mat4 u_mvp;\n"
	"varying vec2 v_uv;\n"
	"void main() {\n"
	"  v_uv = a_uv;\n"
	"  gl_Position = u_mvp * vec4(a_pos, 1.0);\n"
	"}\n";

#define FS_TEX(ext, sampler, fixalpha) \
	ext \
	"precision mediump float;\n" \
	"varying vec2 v_uv;\n" \
	"uniform " sampler " u_tex;\n" \
	"uniform float u_alpha;\n" \
	"uniform float u_dim;\n" \
	"void main() {\n" \
	"  vec4 c = texture2D(u_tex, v_uv);\n" \
	fixalpha \
	"  gl_FragColor = vec4(c.rgb * u_dim, c.a) * u_alpha;\n" \
	"}\n"

static const char *fs_rgba = FS_TEX("", "sampler2D", "");
static const char *fs_rgbx = FS_TEX("", "sampler2D", "  c.a = 1.0;\n");
static const char *fs_ext = FS_TEX("#extension GL_OES_EGL_image_external : require\n",
	"samplerExternalOES", "");

/* Soft drop shadow of a rounded rectangle; v_uv is in window pixels. */
static const char *fs_shadow =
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

/* Procedural wallpaper: a soft aurora over a vertical gradient. */
static const char *fs_wall =
	"#ifdef GL_FRAGMENT_PRECISION_HIGH\nprecision highp float;\n#else\nprecision mediump float;\n#endif\n"
	"varying vec2 v_uv;\n"
	"uniform vec3 u_c1;\n"
	"uniform vec3 u_c2;\n"
	"uniform vec3 u_c3;\n"
	"uniform float u_seed;\n"
	"uniform float u_alpha;\n"
	"void main() {\n"
	"  vec2 p = v_uv;\n"
	"  vec3 col = mix(u_c1, u_c2, smoothstep(0.0, 1.0, p.y));\n"
	"  float w = 0.0;\n"
	"  for (int i = 0; i < 3; i++) {\n"
	"    float fi = float(i);\n"
	"    float y = 0.38 + 0.12 * fi + 0.07 * sin(p.x * (3.0 + fi) + u_seed * (1.0 + fi));\n"
	"    w += exp(-pow((p.y - y) * (9.0 - 2.0 * fi), 2.0)) * (0.55 - 0.12 * fi);\n"
	"  }\n"
	"  col += u_c3 * w;\n"
	"  vec2 g = p - vec2(0.78, 0.22);\n"
	"  col += u_c3 * 0.25 * exp(-dot(g, g) * 10.0);\n"
	"  vec2 v = p - 0.5;\n"
	"  col *= 1.0 - 0.6 * dot(v, v);\n"
	/* dither away the 8-bit banding of the smooth gradients (interleaved
	 * gradient noise: a sin() hash breaks on large coordinates on some GPUs) */
	"  float n = fract(52.9829189 * fract(dot(gl_FragCoord.xy, vec2(0.06711056, 0.00583715))));\n"
	"  col += (n - 0.5) / 255.0;\n"
	"  gl_FragColor = vec4(col, 1.0) * u_alpha;\n"
	"}\n";

static const char *fs_color =
	"precision mediump float;\n"
	"uniform vec4 u_color;\n"
	"void main() {\n"
	"  gl_FragColor = u_color;\n"
	"}\n";

static GLuint compile(GLenum type, const char *src) {
	GLuint s = glCreateShader(type);
	glShaderSource(s, 1, &src, NULL);
	glCompileShader(s);
	GLint ok;
	glGetShaderiv(s, GL_COMPILE_STATUS, &ok);
	if (!ok) {
		char log[1024];
		glGetShaderInfoLog(s, sizeof(log), NULL, log);
		wlr_log(WLR_ERROR, "shader compile failed: %s", log);
		glDeleteShader(s);
		return 0;
	}
	return s;
}

static bool link_prog(struct prog *p, const char *fs) {
	GLuint v = compile(GL_VERTEX_SHADER, vs_src);
	GLuint f = compile(GL_FRAGMENT_SHADER, fs);
	if (!v || !f) {
		return false;
	}
	p->id = glCreateProgram();
	glAttachShader(p->id, v);
	glAttachShader(p->id, f);
	glLinkProgram(p->id);
	glDeleteShader(v);
	glDeleteShader(f);
	GLint ok;
	glGetProgramiv(p->id, GL_LINK_STATUS, &ok);
	if (!ok) {
		wlr_log(WLR_ERROR, "shader link failed");
		return false;
	}
	p->pos = glGetAttribLocation(p->id, "a_pos");
	p->uv = glGetAttribLocation(p->id, "a_uv");
	p->mvp = glGetUniformLocation(p->id, "u_mvp");
	p->tex = glGetUniformLocation(p->id, "u_tex");
	p->alpha = glGetUniformLocation(p->id, "u_alpha");
	p->dim = glGetUniformLocation(p->id, "u_dim");
	p->size = glGetUniformLocation(p->id, "u_size");
	p->radius = glGetUniformLocation(p->id, "u_radius");
	p->color = glGetUniformLocation(p->id, "u_color");
	p->c1 = glGetUniformLocation(p->id, "u_c1");
	p->c2 = glGetUniformLocation(p->id, "u_c2");
	p->c3 = glGetUniformLocation(p->id, "u_c3");
	p->seed = glGetUniformLocation(p->id, "u_seed");
	return true;
}

/* Shaders are compiled lazily on the first frame, inside a render pass, so
 * the renderer's EGL context is current. */
static bool ensure_programs(struct wz_server *server) {
	static int state = 0; /* 0 = not tried, 1 = ok, -1 = failed */
	if (state != 0) {
		return state > 0;
	}
	state = -1;
	if (!link_prog(&gl.rgba, fs_rgba) || !link_prog(&gl.rgbx, fs_rgbx) ||
			!link_prog(&gl.shadow, fs_shadow) || !link_prog(&gl.wall, fs_wall) ||
			!link_prog(&gl.color, fs_color)) {
		return false;
	}
	gl.have_ext = wlr_gles2_renderer_check_ext(server->renderer,
			"GL_OES_EGL_image_external") && link_prog(&gl.ext, fs_ext);
	state = 1;
	return true;
}

bool render_init(struct wz_server *server) {
	if (!wlr_renderer_is_gles2(server->renderer)) {
		wlr_log(WLR_ERROR, "wompiz needs the GLES2 renderer (WLR_RENDERER=gles2)");
		return false;
	}
	srv = server;
	if (wlr_gles2_renderer_check_ext(server->renderer, "GL_EXT_disjoint_timer_query")) {
		gl.GenQueries = (void *)eglGetProcAddress("glGenQueriesEXT");
		gl.BeginQuery = (void *)eglGetProcAddress("glBeginQueryEXT");
		gl.EndQuery = (void *)eglGetProcAddress("glEndQueryEXT");
		gl.GetQueryObjectuiv = (void *)eglGetProcAddress("glGetQueryObjectuivEXT");
		gl.GetQueryObjectui64v = (void *)eglGetProcAddress("glGetQueryObjectui64vEXT");
		gl.have_timer = gl.GenQueries && gl.BeginQuery && gl.EndQuery &&
			gl.GetQueryObjectuiv && gl.GetQueryObjectui64v;
	}
	if (!gl.have_timer) {
		wlr_log(WLR_INFO, "no GPU timer queries: the HUD shows CPU times only");
	}
	return true;
}

/* ------------------------------------------------------------ primitives */

#define MAX_SUB 24
static float vbuf[MAX_SUB * MAX_SUB * 6 * 5];

static void use_prog(struct prog *p, const mat4 mvp) {
	glUseProgram(p->id);
	glUniformMatrix4fv(p->mvp, 1, GL_FALSE, mvp);
}

static void draw_verts(struct prog *p, int count) {
	glVertexAttribPointer(p->pos, 3, GL_FLOAT, GL_FALSE, 5 * sizeof(float), vbuf);
	glEnableVertexAttribArray(p->pos);
	if (p->uv >= 0) {
		glVertexAttribPointer(p->uv, 2, GL_FLOAT, GL_FALSE, 5 * sizeof(float), vbuf + 3);
		glEnableVertexAttribArray(p->uv);
	}
	glDrawArrays(GL_TRIANGLES, 0, count);
	glDisableVertexAttribArray(p->pos);
	if (p->uv >= 0) {
		glDisableVertexAttribArray(p->uv);
	}
}

/* A flat 3D quad given its four corners (tl, tr, bl, br). */
static void draw_quad3(struct prog *p, const float c[4][3], float u0, float v0,
		float u1, float v1) {
	const int order[6] = { 0, 1, 2, 2, 1, 3 };
	const float uv[4][2] = { { u0, v0 }, { u1, v0 }, { u0, v1 }, { u1, v1 } };
	for (int i = 0; i < 6; i++) {
		float *v = vbuf + i * 5;
		v[0] = c[order[i]][0];
		v[1] = c[order[i]][1];
		v[2] = c[order[i]][2];
		v[3] = uv[order[i]][0];
		v[4] = uv[order[i]][1];
	}
	draw_verts(p, 6);
}

static void draw_rect(struct prog *p, double x, double y, double w, double h,
		float u0, float v0, float u1, float v1) {
	const float c[4][3] = { { x, y, 0 }, { x + w, y, 0 }, { x, y + h, 0 },
		{ x + w, y + h, 0 } };
	draw_quad3(p, c, u0, v0, u1, v1);
}

/* Window deformation: maps window-local points to layout coordinates. */
struct deform {
	const struct wz_wobbly *wob; /* NULL: rigid */
	double x, y, w, h;
};

static void deform_pt(const struct deform *d, double lx, double ly, float out[2]) {
	if (d->wob && d->wob->active) {
		wobbly_eval(d->wob, lx / d->w, ly / d->h, out);
	} else {
		out[0] = d->x + lx;
		out[1] = d->y + ly;
	}
}

/* Draws the window-local rect (lx, ly, w, h) through the deformation as an
 * n x n grid, with uv interpolated between (u0, v0) and (u1, v1). */
static void draw_mesh(struct prog *p, const struct deform *d, double lx, double ly,
		double w, double h, float u0, float v0, float u1, float v1) {
	int n = 1;
	if (d->wob && d->wob->active) {
		n = (int)clampd(fmax(w, h) / 48.0, 3, MAX_SUB);
	}
	float pts[(MAX_SUB + 1) * (MAX_SUB + 1)][4];
	for (int j = 0; j <= n; j++) {
		for (int i = 0; i <= n; i++) {
			float *q = pts[j * (n + 1) + i];
			deform_pt(d, lx + w * i / n, ly + h * j / n, q);
			q[2] = u0 + (u1 - u0) * i / n;
			q[3] = v0 + (v1 - v0) * j / n;
		}
	}
	int k = 0;
	for (int j = 0; j < n; j++) {
		for (int i = 0; i < n; i++) {
			int idx[6] = { j * (n + 1) + i, j * (n + 1) + i + 1, (j + 1) * (n + 1) + i,
				(j + 1) * (n + 1) + i, j * (n + 1) + i + 1, (j + 1) * (n + 1) + i + 1 };
			for (int t = 0; t < 6; t++) {
				float *v = vbuf + k++ * 5;
				float *q = pts[idx[t]];
				v[0] = q[0];
				v[1] = q[1];
				v[2] = 0;
				v[3] = q[2];
				v[4] = q[3];
			}
		}
	}
	draw_verts(p, k);
}

static struct prog *bind_texture(struct wlr_texture *tex) {
	struct wlr_gles2_texture_attribs a;
	wlr_gles2_texture_get_attribs(tex, &a);
	struct prog *p;
	if (a.target == GL_TEXTURE_EXTERNAL_OES) {
		if (!gl.have_ext) {
			return NULL;
		}
		p = &gl.ext;
	} else {
		p = a.has_alpha ? &gl.rgba : &gl.rgbx;
	}
	glActiveTexture(GL_TEXTURE0);
	glBindTexture(a.target, a.tex);
	glTexParameteri(a.target, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
	glTexParameteri(a.target, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
	glTexParameteri(a.target, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
	glTexParameteri(a.target, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
	return p;
}

static void draw_texture(struct wlr_texture *tex, const mat4 mvp,
		const struct deform *d, double lx, double ly, double w, double h,
		const struct wlr_fbox *src, float alpha, float dim) {
	struct prog *p = bind_texture(tex);
	if (!p) {
		return;
	}
	use_prog(p, mvp);
	glUniform1i(p->tex, 0);
	glUniform1f(p->alpha, alpha);
	glUniform1f(p->dim, dim);
	float u0 = 0, v0 = 0, u1 = 1, v1 = 1;
	if (src && src->width > 0 && src->height > 0) {
		u0 = src->x / tex->width;
		v0 = src->y / tex->height;
		u1 = (src->x + src->width) / tex->width;
		v1 = (src->y + src->height) / tex->height;
	}
	draw_mesh(p, d, lx, ly, w, h, u0, v0, u1, v1);
}

static void draw_color_rect(const mat4 mvp, double x, double y, double w, double h,
		float r, float g, float b, float a) {
	use_prog(&gl.color, mvp);
	glUniform4f(gl.color.color, r * a, g * a, b * a, a);
	draw_rect(&gl.color, x, y, w, h, 0, 0, 1, 1);
}

static void draw_frame_rect(const mat4 mvp, double x, double y, double w, double h,
		double t, float r, float g, float b, float a) {
	draw_color_rect(mvp, x - t, y - t, w + 2 * t, t, r, g, b, a);
	draw_color_rect(mvp, x - t, y + h, w + 2 * t, t, r, g, b, a);
	draw_color_rect(mvp, x - t, y, t, h, r, g, b, a);
	draw_color_rect(mvp, x + w, y, t, h, r, g, b, a);
}

static void draw_shadow(const mat4 mvp, const struct deform *d, struct wlr_box geo,
		float alpha) {
	const double r = 28, off = 8;
	use_prog(&gl.shadow, mvp);
	glUniform2f(gl.shadow.size, geo.width, geo.height);
	glUniform1f(gl.shadow.radius, r);
	glUniform1f(gl.shadow.alpha, 0.55f * alpha);
	struct deform sd = *d;
	sd.y += off;
	/* uv carries window pixels relative to the geometry box */
	draw_mesh(&gl.shadow, &sd, geo.x - r, geo.y - r + off, geo.width + 2 * r,
		geo.height + 2 * r, -r, -r, geo.width + r, geo.height + r);
}

/* Wallpaper colours per workspace: top, bottom, glow. */
static const float palettes[][3][3] = {
	{ { 0.05, 0.10, 0.22 }, { 0.02, 0.03, 0.08 }, { 0.10, 0.65, 0.75 } },
	{ { 0.18, 0.06, 0.24 }, { 0.04, 0.02, 0.08 }, { 0.80, 0.25, 0.70 } },
	{ { 0.04, 0.17, 0.13 }, { 0.01, 0.05, 0.05 }, { 0.30, 0.85, 0.45 } },
	{ { 0.24, 0.10, 0.04 }, { 0.07, 0.02, 0.03 }, { 0.95, 0.55, 0.15 } },
	{ { 0.20, 0.05, 0.08 }, { 0.06, 0.01, 0.03 }, { 0.95, 0.30, 0.35 } },
	{ { 0.04, 0.12, 0.22 }, { 0.01, 0.03, 0.07 }, { 0.35, 0.55, 0.95 } },
	{ { 0.16, 0.16, 0.05 }, { 0.04, 0.05, 0.01 }, { 0.85, 0.80, 0.25 } },
	{ { 0.10, 0.10, 0.12 }, { 0.03, 0.03, 0.04 }, { 0.70, 0.75, 0.85 } },
	{ { 0.02, 0.02, 0.04 }, { 0.00, 0.00, 0.00 }, { 0.20, 0.25, 0.45 } }, /* space */
};
#define SPACE_PALETTE MAX_WS

static void draw_aurora(const mat4 mvp, int pal, double x, double y, double w,
		double h, float alpha) {
	const float (*c)[3] = palettes[pal];
	use_prog(&gl.wall, mvp);
	glUniform3fv(gl.wall.c1, 1, c[0]);
	glUniform3fv(gl.wall.c2, 1, c[1]);
	glUniform3fv(gl.wall.c3, 1, c[2]);
	glUniform1f(gl.wall.seed, pal * 1.7f);
	glUniform1f(gl.wall.alpha, alpha);
	draw_rect(&gl.wall, x, y, w, h, 0, 0, 1, 1);
}

static void draw_texture(struct wlr_texture *tex, const mat4 mvp,
	const struct deform *d, double lx, double ly, double w, double h,
	const struct wlr_fbox *src, float alpha, float dim);

/* Workspace pal's wallpaper: its image if it has one, else the aurora. */
static void draw_wallpaper(const mat4 mvp, int pal, double x, double y, double w,
		double h, float alpha) {
	struct wlr_texture *img = pal < MAX_WS && srv ? srv->wall_tex[pal] : NULL;
	enum wz_wall_mode mode = srv ? srv->cfg.wall.mode : WALL_FILL;
	if (!img || mode == WALL_FIT || mode == WALL_CENTER) {
		draw_aurora(mvp, pal, x, y, w, h, alpha);
	}
	if (!img) {
		return;
	}
	double tw = img->width, th = img->height;
	struct wlr_fbox src = { 0, 0, tw, th };
	double dx = 0, dy = 0, dw = w, dh = h;
	switch (mode) {
	case WALL_FILL: /* cover the output, cropping the image */
		if (tw / th > w / h) {
			src.width = th * w / h;
			src.x = (tw - src.width) / 2;
		} else {
			src.height = tw * h / w;
			src.y = (th - src.height) / 2;
		}
		break;
	case WALL_FIT: /* all of the image, letterboxed */
		if (tw / th > w / h) {
			dh = w * th / tw;
		} else {
			dw = h * tw / th;
		}
		break;
	case WALL_CENTER: /* 1:1, cropped to the output */
		dw = fmin(w, tw);
		dh = fmin(h, th);
		src = (struct wlr_fbox){ (tw - dw) / 2, (th - dh) / 2, dw, dh };
		break;
	case WALL_STRETCH:
		break;
	}
	dx = (w - dw) / 2;
	dy = (h - dh) / 2;
	struct deform d = { .x = x, .y = y };
	draw_texture(img, mvp, &d, dx, dy, dw, dh, &src, alpha, 1);
}

/* ------------------------------------------------------------ surfaces */

struct surf_ctx {
	const float *mvp;
	struct deform d;
	float alpha, dim;
};

static void draw_surface_iter(struct wlr_surface *surface, int sx, int sy, void *data) {
	struct surf_ctx *ctx = data;
	struct wlr_texture *tex = wlr_surface_get_texture(surface);
	if (!tex) {
		return;
	}
	if (cur_output) {
		wlr_presentation_surface_textured_on_output(surface, cur_output);
	}
	struct wlr_fbox src;
	wlr_surface_get_buffer_source_box(surface, &src);
	draw_texture(tex, ctx->mvp, &ctx->d, sx, sy, surface->current.width,
		surface->current.height, &src, ctx->alpha, ctx->dim);
}

/* Transform applied around the window centre: scale by s, then move the
 * centre to (cx, cy). */
static void centre_transform(mat4 out, const mat4 base, double ox, double oy,
		double s, double cx, double cy) {
	memcpy(out, base, sizeof(mat4));
	m_translate(out, cx, cy, 0);
	m_scale(out, s, s, 1);
	m_translate(out, -ox, -oy, 0);
}

double view_open_scale(struct wz_view *v) {
	return 0.85 + 0.15 * ease(v->open_t);
}

static void render_view(struct wz_server *s, struct wz_view *v, const mat4 proj,
		bool in_scale) {
	struct wlr_surface *surface = view_surface(v);
	if (!surface) {
		return;
	}
	double w = surface->current.width, h = surface->current.height;
	if (w <= 0 || h <= 0) {
		return;
	}
	double cx = v->x + w / 2, cy = v->y + h / 2;
	double e = ease(v->open_t);
	double scale = 0.85 + 0.15 * e, tx = cx, ty = cy;
	float alpha = v->opacity * e, dim = 1;
	if (v->minimized) {
		alpha *= ease(s->scale_t); /* only shown in scale, faded in */
	}
	if (in_scale) {
		double se = ease(s->scale_t);
		scale *= lerp(1, v->slot_s, se);
		tx = lerp(cx, v->slot_x, se);
		ty = lerp(cy, v->slot_y, se);
		if (s->scale_hover && s->scale_hover != v) {
			dim = lerp(1, 0.7, se);
		}
	}
	mat4 mvp;
	centre_transform(mvp, proj, cx, cy, scale, tx, ty);

	struct deform d = { .wob = &v->wob, .x = v->x, .y = v->y, .w = w, .h = h };
	struct wlr_box geo = view_local_geo(v);
	struct wz_deco_ext ext = view_deco_ext(v);
	/* the frame: geometry plus server-side decoration, window-local */
	struct wlr_box frame = { geo.x - ext.left, geo.y - ext.top,
		geo.width + ext.left + ext.right, geo.height + ext.top + ext.bottom };
	/* clients that draw their own shadows (CSD) have a geometry inset */
	bool own_shadow = !ext.top && (geo.x > 0 || geo.y > 0);
	if (!v->fullscreen && !own_shadow && s->cfg.fx.shadows) {
		draw_shadow(mvp, &d, frame, alpha);
	}
	if (ext.top && v->deco_tex) {
		draw_texture(v->deco_tex, mvp, &d, frame.x, frame.y, frame.width, ext.top,
			NULL, alpha, dim);
		struct wlr_texture *px = s->deco_px[focused_view(s) == v];
		if (px && ext.left) {
			draw_texture(px, mvp, &d, frame.x, geo.y, ext.left,
				geo.height + ext.bottom, NULL, alpha, dim);
			draw_texture(px, mvp, &d, geo.x + geo.width, geo.y, ext.right,
				geo.height + ext.bottom, NULL, alpha, dim);
			draw_texture(px, mvp, &d, geo.x, geo.y + geo.height, geo.width,
				ext.bottom, NULL, alpha, dim);
		}
	}
	struct surf_ctx ctx = { .mvp = mvp, .d = d, .alpha = alpha, .dim = dim };
	view_for_each_surface(v, draw_surface_iter, &ctx);

	if (in_scale && s->scale_hover == v && s->scale_t > 0.5) {
		float a = ease(s->scale_t);
		draw_frame_rect(mvp, frame.x + v->x, frame.y + v->y, frame.width,
			frame.height, 4 / fmax(scale, 0.05), 0.35, 0.65, 1.0, a);
	}
}

static void render_ghost(struct wz_ghost *g, const mat4 proj) {
	struct wlr_client_buffer *cb = wlr_client_buffer_get(g->buffer);
	if (!cb || !cb->texture) {
		return;
	}
	double e = ease(g->t);
	mat4 mvp;
	double cx = g->x + g->w / 2.0, cy = g->y + g->h / 2.0;
	centre_transform(mvp, proj, cx, cy, 1 - 0.2 * e, cx, cy + 30 * e);
	struct deform d = { .wob = &g->wob, .x = g->x, .y = g->y, .w = g->w, .h = g->h };
	if (g->deco_tex) {
		draw_texture(g->deco_tex, mvp, &d, g->deco_box.x, g->deco_box.y,
			g->deco_box.width, g->deco_box.height, NULL, g->opacity * (1 - e),
			1 - 0.3 * e);
	}
	draw_texture(cb->texture, mvp, &d, 0, 0, g->w, g->h, NULL,
		g->opacity * (1 - e), 1 - 0.3 * e);
}

static void render_layer(struct wz_output *o, int layer, const mat4 proj) {
	struct wz_layer *l;
	wl_list_for_each_reverse(l, &o->layers[layer], link) {
		if (!l->mapped) {
			continue;
		}
		struct surf_ctx ctx = { .mvp = proj, .d = { .x = l->x, .y = l->y },
			.alpha = 1, .dim = 1 };
		wlr_layer_surface_v1_for_each_surface(l->ls, draw_surface_iter, &ctx);
	}
}

/* Draws one workspace as seen on output o. */
static void render_ws(struct wz_output *o, int ws, const mat4 proj, bool live) {
	struct wz_server *s = o->server;
	draw_wallpaper(proj, ws % MAX_WS, o->box.x, o->box.y, o->box.width,
		o->box.height, 1);
	render_layer(o, ZWLR_LAYER_SHELL_V1_LAYER_BACKGROUND, proj);
	render_layer(o, ZWLR_LAYER_SHELL_V1_LAYER_BOTTOM, proj);

	bool in_scale = live && s->scale_t > 0.001 && ws == s->ws;
	struct wz_view *top = NULL;
	struct wz_view *v;
	wl_list_for_each_reverse(v, &s->views, link) {
		if (v->mapped && v->ws == ws && (!v->minimized || in_scale)) {
			render_view(s, v, proj, in_scale);
			if (!v->minimized) {
				top = v;
			}
		}
	}
	struct wz_ghost *g;
	wl_list_for_each(g, &s->ghosts, link) {
		if (g->ws == ws) {
			render_ghost(g, proj);
		}
	}
	if (!top || !top->fullscreen) {
		render_layer(o, ZWLR_LAYER_SHELL_V1_LAYER_TOP, proj);
	}
	struct wz_unmanaged *u;
	wl_list_for_each_reverse(u, &s->unmanaged, link) {
		if (u->mapped && u->ws == ws && u->xw->surface) {
			struct surf_ctx ctx = { .mvp = proj,
				.d = { .x = u->xw->x, .y = u->xw->y }, .alpha = 1, .dim = 1 };
			wlr_surface_for_each_surface(u->xw->surface, draw_surface_iter, &ctx);
		}
	}
	render_layer(o, ZWLR_LAYER_SHELL_V1_LAYER_OVERLAY, proj);
}

/* ------------------------------------------------------- offscreen faces */

static void ensure_fbos(struct wz_output *o, int w, int h, int n) {
	if (o->fbo_w == w && o->fbo_h == h && o->fbo_n == n && o->ws_fbo[0]) {
		return;
	}
	render_output_cleanup(o);
	glGenTextures(n, o->ws_tex);
	glGenFramebuffers(n, o->ws_fbo);
	for (int i = 0; i < n; i++) {
		glBindTexture(GL_TEXTURE_2D, o->ws_tex[i]);
		glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, w, h, 0, GL_RGBA,
			GL_UNSIGNED_BYTE, NULL);
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
		glBindFramebuffer(GL_FRAMEBUFFER, o->ws_fbo[i]);
		glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0,
			GL_TEXTURE_2D, o->ws_tex[i], 0);
	}
	glBindTexture(GL_TEXTURE_2D, 0);
	o->fbo_w = w;
	o->fbo_h = h;
	o->fbo_n = n;
}

void render_output_cleanup(struct wz_output *o) {
	if (o->ws_fbo[0]) {
		glDeleteFramebuffers(o->fbo_n, o->ws_fbo);
		glDeleteTextures(o->fbo_n, o->ws_tex);
	}
	memset(o->ws_fbo, 0, sizeof(o->ws_fbo));
	memset(o->ws_tex, 0, sizeof(o->ws_tex));
	o->fbo_w = o->fbo_h = o->fbo_n = 0;
}

/* Each workspace is drawn upright (no output transform) into a texture
 * the size of the output as the user sees it. */
static void render_faces(struct wz_output *o, GLint target_fb, int pw, int ph,
		float res) {
	int tw, th;
	wlr_output_transformed_resolution(o->wlr_output, &tw, &th);
	int n = o->server->num_ws;
	ensure_fbos(o, tw, th, n);
	mat4 proj;
	m_ortho_box(proj, &o->box);
	/* at reduced size the face fills the texture's bottom-left part */
	int vw = (int)ceilf(tw * res), vh = (int)ceilf(th * res);
	face_uv = res;
	for (int i = 0; i < n; i++) {
		glBindFramebuffer(GL_FRAMEBUFFER, o->ws_fbo[i]);
		glViewport(0, 0, vw, vh);
		glClearColor(0, 0, 0, 1);
		glClear(GL_COLOR_BUFFER_BIT);
		render_ws(o, i, proj, false);
	}
	glBindFramebuffer(GL_FRAMEBUFFER, target_fb);
	glViewport(0, 0, pw, ph);
}

static void draw_face_tex(GLuint tex, const mat4 mvp, const float c[4][3],
		float alpha, float dim) {
	glActiveTexture(GL_TEXTURE0);
	glBindTexture(GL_TEXTURE_2D, tex);
	use_prog(&gl.rgba, mvp);
	glUniform1i(gl.rgba.tex, 0);
	glUniform1f(gl.rgba.alpha, alpha);
	glUniform1f(gl.rgba.dim, dim);
	draw_quad3(&gl.rgba, c, 0, 0, face_uv, face_uv);
}

/* ------------------------------------------------------------------ cube */

struct face {
	float c[4][3]; /* tl tr bl br in cube space */
	float n[3];
	int ws; /* -1 = cap */
	float depth;
};

static int face_cmp(const void *a, const void *b) {
	const struct face *fa = a, *fb = b;
	return fa->depth < fb->depth ? -1 : fa->depth > fb->depth;
}

static void transform_pt(const mat4 m, const float p[3], float out[3]) {
	for (int r = 0; r < 3; r++) {
		out[r] = m[r] * p[0] + m[4 + r] * p[1] + m[8 + r] * p[2] + m[12 + r];
	}
}

/* The cube is a prism with one face per workspace: an N-gon seen from
 * above. Faces are W wide, so the N-gon's apothem is (W/2) / tan(pi/N);
 * for 4 workspaces that is W/2, an actual cube. */
static void prism_size(int n, float W, float *apothem, float *radius) {
	*apothem = (W / 2) / tanf(M_PI / n);
	*radius = (W / 2) / sinf(M_PI / n);
}

static void draw_cube_body(struct wz_output *o, const mat4 proj, const mat4 view,
		float alpha) {
	int n = o->server->num_ws;
	float W = o->box.width, H = o->box.height, a, R;
	prism_size(n, W, &a, &R);
	struct face faces[MAX_WS * 3];
	int nf = 0;
	for (int i = 0; i < n; i++) {
		/* face i is face 0 (facing +z) turned by i*360/n degrees around y */
		float ang = i * 2 * M_PI / n, cs = cosf(ang), sn = sinf(ang);
		float base[4][3] = { { -W / 2, H / 2, a }, { W / 2, H / 2, a },
			{ -W / 2, -H / 2, a }, { W / 2, -H / 2, a } };
		struct face *f = &faces[nf++];
		for (int k = 0; k < 4; k++) {
			f->c[k][0] = base[k][0] * cs + base[k][2] * sn;
			f->c[k][1] = base[k][1];
			f->c[k][2] = -base[k][0] * sn + base[k][2] * cs;
		}
		f->n[0] = sn;
		f->n[1] = 0;
		f->n[2] = cs;
		f->ws = i;
		/* the caps are N-gons: one triangle per face edge, drawn as a
		 * quad whose bottom edge collapses into the centre */
		for (int cap = 0; cap < 2; cap++) {
			int top = cap ? 2 : 0; /* corners on this cap's edge */
			struct face *t = &faces[nf++];
			memcpy(t->c[0], f->c[top], sizeof(t->c[0]));
			memcpy(t->c[1], f->c[top + 1], sizeof(t->c[1]));
			float y = cap ? -H / 2 : H / 2;
			const float ctr[3] = { 0, y, 0 };
			memcpy(t->c[2], ctr, sizeof(ctr));
			memcpy(t->c[3], ctr, sizeof(ctr));
			t->n[0] = 0;
			t->n[1] = cap ? -1 : 1;
			t->n[2] = 0;
			t->ws = -1;
		}
	}
	(void)R;
	for (int i = 0; i < nf; i++) {
		float ctr[3] = { 0 }, vc[3];
		for (int k = 0; k < 4; k++) {
			for (int j = 0; j < 3; j++) {
				ctr[j] += faces[i].c[k][j] / 4;
			}
		}
		transform_pt(view, ctr, vc);
		faces[i].depth = vc[2]; /* more negative = farther */
	}
	qsort(faces, nf, sizeof(faces[0]), face_cmp);

	mat4 mvp;
	m_mul(mvp, proj, view);
	for (int i = 0; i < nf; i++) {
		struct face *f = &faces[i];
		/* the cube is convex, so drawing only the faces that point at the
		 * camera is exactly right; light them by how squarely they do */
		float nv[3], zero[3] = { 0 }, oz[3], ctr[3] = { 0 }, vc[3];
		transform_pt(view, f->n, nv);
		transform_pt(view, zero, oz);
		for (int k = 0; k < 4; k++) {
			for (int j = 0; j < 3; j++) {
				ctr[j] += f->c[k][j] / 4;
			}
		}
		transform_pt(view, ctr, vc);
		float n3[3] = { nv[0] - oz[0], nv[1] - oz[1], nv[2] - oz[2] };
		float len = sqrtf(vc[0] * vc[0] + vc[1] * vc[1] + vc[2] * vc[2]);
		float facing = -(n3[0] * vc[0] + n3[1] * vc[1] + n3[2] * vc[2]) / fmaxf(len, 1);
		if (facing <= 0) {
			continue;
		}
		float dim = 0.4f + 0.6f * facing;
		if (f->ws >= 0) {
			draw_face_tex(o->ws_tex[f->ws], mvp, f->c, alpha, dim);
		} else {
			use_prog(&gl.wall, mvp);
			const float (*c)[3] = palettes[SPACE_PALETTE];
			glUniform3fv(gl.wall.c1, 1, c[0]);
			glUniform3fv(gl.wall.c2, 1, c[1]);
			glUniform3fv(gl.wall.c3, 1, c[2]);
			glUniform1f(gl.wall.seed, 3.0f);
			glUniform1f(gl.wall.alpha, alpha * dim);
			draw_quad3(&gl.wall, f->c, 0, 0, 1, 1);
		}
	}
}

static void render_cube(struct wz_output *o) {
	struct wz_server *s = o->server;
	float W = o->box.width, H = o->box.height, a, R;
	prism_size(s->num_ws, W, &a, &R);
	const float fovy = 45;
	float d0 = (H / 2) / tanf(fovy * M_PI / 360);
	double z = ease(s->cube_zoom);
	/* the front face exactly fills the screen at rest; zoom out far enough
	 * to see the whole prism while it turns */
	float dist = a + d0 + z * R * 1.63f;

	mat4 flat_bg;
	output_proj(flat_bg, o);
	draw_wallpaper(flat_bg, SPACE_PALETTE, o->box.x, o->box.y, o->box.width,
		o->box.height, 1);

	mat4 proj, flip, view;
	m_perspective(proj, fovy, W / H, 10, dist + 2 * R + 4 * W);
	m_ident(flip);
	flip[5] = -1; /* world y-up -> our y-down framebuffer */
	m_mul(proj, flip, proj);
	m_mul(proj, cur_otx, proj);

	m_ident(view);
	m_translate(view, 0, 0, -dist);
	m_rot_x(view, s->cube_pitch + 12 * z);
	m_rot_y(view, -s->cube_angle);

	/* reflection on an imaginary floor */
	if (z > 0.01 && s->cfg.fx.cube_reflection) {
		mat4 refl;
		memcpy(refl, view, sizeof(mat4));
		float gap = H * 0.06f;
		m_translate(refl, 0, -H - 2 * gap, 0);
		m_scale(refl, 1, -1, 1);
		draw_cube_body(o, proj, refl, 0.22f * z);
	}
	draw_cube_body(o, proj, view, 1);
}

/* ------------------------------------------------------------------ expo */

#define EXPO_GAP_FRAC 0.06

static int expo_cols(struct wz_server *s) {
	return s->num_ws <= 4 ? 2 : s->num_ws <= 6 ? 3 : 4;
}

static void expo_transform(struct wz_server *s, struct wz_output *o, double *S,
		double *Ox, double *Oy) {
	double W = o->box.width, H = o->box.height;
	double G = W * EXPO_GAP_FRAC, m = fmin(W, H) * 0.05;
	int cols = expo_cols(s), rows = (s->num_ws + cols - 1) / cols;
	double ww = cols * W + (cols - 1) * G, wh = rows * H + (rows - 1) * G;
	double S1 = fmin((W - 2 * m) / ww, (H - 2 * m) / wh);
	double O1x = (W - S1 * ww) / 2, O1y = (H - S1 * wh) / 2;
	double O0x = -(s->ws % cols) * (W + G), O0y = -(s->ws / cols) * (H + G);
	double e = ease(s->expo_t);
	*S = lerp(1, S1, e);
	*Ox = lerp(O0x, O1x, e);
	*Oy = lerp(O0y, O1y, e);
}

int expo_ws_at(struct wz_server *s, struct wz_output *o, double lx, double ly,
		double *wx, double *wy) {
	double S, Ox, Oy, W = o->box.width, H = o->box.height, G = W * EXPO_GAP_FRAC;
	expo_transform(s, o, &S, &Ox, &Oy);
	double px = (lx - o->box.x - Ox) / S, py = (ly - o->box.y - Oy) / S;
	int cols = expo_cols(s);
	int col = floor(px / (W + G)), row = floor(py / (H + G));
	if (col < 0 || row < 0 || col >= cols) {
		return -1;
	}
	double cx = px - col * (W + G), cy = py - row * (H + G);
	int ws = row * cols + col;
	if (ws >= s->num_ws || cx > W || cy > H) {
		return -1;
	}
	if (wx) {
		*wx = o->box.x + cx;
		*wy = o->box.y + cy;
	}
	return ws;
}

static void render_expo(struct wz_output *o) {
	struct wz_server *s = o->server;
	double S, Ox, Oy, W = o->box.width, H = o->box.height, G = W * EXPO_GAP_FRAC;
	expo_transform(s, o, &S, &Ox, &Oy);
	mat4 proj;
	output_proj(proj, o);
	draw_wallpaper(proj, SPACE_PALETTE, o->box.x, o->box.y, W, H, 1);
	double e = ease(s->expo_t);
	int cols = expo_cols(s);
	for (int i = 0; i < s->num_ws; i++) {
		double x = o->box.x + Ox + S * (i % cols) * (W + G);
		double y = o->box.y + Oy + S * (i / cols) * (H + G);
		if (i == s->expo_hover && e > 0.5) {
			draw_frame_rect(proj, x, y, W * S, H * S, 4, 0.35, 0.65, 1.0, e);
		} else if (i == s->ws) {
			draw_frame_rect(proj, x, y, W * S, H * S, 3, 1, 1, 1, 0.5 * e);
		}
		const float c[4][3] = { { x, y, 0 }, { x + W * S, y, 0 },
			{ x, y + H * S, 0 }, { x + W * S, y + H * S, 0 } };
		float dim = (i == s->expo_hover || e < 0.5) ? 1.0f : 0.8f;
		draw_face_tex(o->ws_tex[i], proj, c, 1, dim);
	}
}

/* ----------------------------------------------------------------- scale */

void scale_layout(struct wz_server *s) {
	struct wz_output *o = output_at(s, s->cursor->x, s->cursor->y);
	if (!o) {
		return;
	}
	int n = 0;
	struct wz_view *v;
	wl_list_for_each(v, &s->views, link) {
		if (v->mapped && v->ws == s->ws) {
			n++;
		}
	}
	if (n == 0) {
		return;
	}
	int cols = ceil(sqrt(n)), rows = (n + cols - 1) / cols;
	struct wlr_box a = o->usable;
	double pad = 60, cw = (a.width - pad) / (double)cols,
		ch = (a.height - pad) / (double)rows;
	/* stable order: oldest first, i.e. walk the list back to front */
	int i = 0;
	wl_list_for_each_reverse(v, &s->views, link) {
		if (!v->mapped || v->ws != s->ws) {
			continue;
		}
		int col = i % cols, row = i / cols;
		int in_row = (row == rows - 1) ? n - row * cols : cols;
		double off = (cols - in_row) * cw / 2;
		double w = view_width(v), h = view_height(v);
		v->slot_s = fmin(1, fmin((cw - pad) / w, (ch - pad) / h));
		v->slot_x = a.x + pad / 2 + off + cw * (col + 0.5);
		v->slot_y = a.y + pad / 2 + ch * (row + 0.5);
		i++;
	}
}

struct wz_view *scale_view_at(struct wz_server *s, double lx, double ly) {
	struct wz_view *v;
	wl_list_for_each(v, &s->views, link) {
		if (!v->mapped || v->ws != s->ws) {
			continue;
		}
		double w = view_width(v) * v->slot_s, h = view_height(v) * v->slot_s;
		if (fabs(lx - v->slot_x) <= w / 2 && fabs(ly - v->slot_y) <= h / 2) {
			return v;
		}
	}
	return NULL;
}

/* --------------------------------------------------------------- effects */

static bool approach(double *v, double target, double rate, double dt, double eps) {
	*v += (target - *v) * (1 - exp(-rate * dt));
	if (fabs(target - *v) < eps) {
		*v = target;
		return false;
	}
	return true;
}

bool effects_tick(struct wz_server *s, double dt) {
	double sp = s->cfg.anim_speed;
	bool busy = false;

	busy |= approach(&s->cube_angle, s->cube_angle_target, 7 * sp, dt, 0.05);
	busy |= approach(&s->cube_pitch, s->cube_pitch_target, 7 * sp, dt, 0.05);
	bool rotating = s->cube_held || s->cube_angle != s->cube_angle_target ||
		s->cube_pitch != 0;
	if (rotating && fabs(s->cube_angle - s->cube_angle_target) < 12 && !s->cube_held) {
		rotating = false; /* start zooming back in for the final stretch */
	}
	busy |= approach(&s->cube_zoom, rotating ? 1 : 0, 6 * sp, dt, 0.002);
	if (!busy && !s->cube_held) {
		double a = fmod(s->cube_angle_target, 360);
		if (a < 0) {
			a += 360;
		}
		s->cube_angle = s->cube_angle_target = a;
	}
	busy |= approach(&s->expo_t, s->expo_target, 9 * sp, dt, 0.002);
	busy |= approach(&s->scale_t, s->scale_target, 9 * sp, dt, 0.002);
	busy |= approach(&s->zoom, s->zoom_target, 10 * sp, dt, 0.001);

	struct wz_view *v;
	wl_list_for_each(v, &s->views, link) {
		if (!v->mapped) {
			continue;
		}
		if (v->open_t < 1) {
			v->open_t = s->cfg.fx.open_close ? fmin(1, v->open_t + dt * sp / 0.22) : 1;
			busy = true;
		}
		busy |= wobbly_step(&v->wob, &s->cfg, dt, v->x, v->y, view_width(v),
			view_height(v));
	}
	struct wz_ghost *g, *tmp;
	wl_list_for_each_safe(g, tmp, &s->ghosts, link) {
		g->t += dt * sp / 0.25;
		wobbly_step(&g->wob, &s->cfg, dt, g->x, g->y, g->w, g->h);
		if (g->t >= 1) {
			wl_list_remove(&g->link);
			wlr_buffer_unlock(g->buffer);
			if (g->deco_tex) {
				wlr_texture_destroy(g->deco_tex);
			}
			free(g);
		} else {
			busy = true;
		}
	}
	return busy;
}

/* ---------------------------------------------------------------- output */

static void frame_done_iter(struct wlr_surface *surface, int sx, int sy, void *data) {
	wlr_surface_send_frame_done(surface, data);
}

static void send_frame_done(struct wz_output *o, bool all_ws) {
	struct wz_server *s = o->server;
	struct timespec now;
	clock_gettime(CLOCK_MONOTONIC, &now);
	if (o->lock_surface) {
		wlr_surface_for_each_surface(o->lock_surface->surface, frame_done_iter, &now);
	}
	struct wz_view *v;
	wl_list_for_each(v, &s->views, link) {
		if (v->mapped && (all_ws || v->ws == s->ws)) {
			view_for_each_surface(v, frame_done_iter, &now);
		}
	}
	struct wz_unmanaged *u;
	wl_list_for_each(u, &s->unmanaged, link) {
		if (u->mapped && u->xw->surface) {
			wlr_surface_for_each_surface(u->xw->surface, frame_done_iter, &now);
		}
	}
	for (int i = 0; i < 4; i++) {
		struct wz_layer *l;
		wl_list_for_each(l, &o->layers[i], link) {
			if (l->mapped) {
				wlr_layer_surface_v1_for_each_surface(l->ls, frame_done_iter, &now);
			}
		}
	}
}

/* While locked only the lock surface is drawn. Without a lock client (it
 * crashed) the screen stays red so nothing behind it can be seen. */
static void render_locked(struct wz_output *o) {
	mat4 proj;
	output_proj(proj, o);
	struct wlr_session_lock_surface_v1 *ls = o->lock_surface;
	if (ls && ls->surface->mapped) {
		struct surf_ctx ctx = { .mvp = proj, .d = { .x = o->box.x, .y = o->box.y },
			.alpha = 1, .dim = 1 };
		wlr_surface_for_each_surface(ls->surface, draw_surface_iter, &ctx);
	} else if (!o->server->lock) {
		draw_color_rect(proj, o->box.x, o->box.y, o->box.width, o->box.height,
			0.45, 0.02, 0.02, 1);
	}
}

/* Lets a fullscreen game ask for tearing (async page flips). */
static void maybe_tear(struct wz_output *o, struct wlr_output_state *state) {
	struct wz_server *s = o->server;
	struct wz_view *top = top_view(s);
	if (!top || !top->fullscreen || s->locked) {
		return;
	}
	struct wlr_box g = view_geo(top);
	if (!wlr_box_contains_point(&o->box, g.x + g.width / 2.0, g.y + g.height / 2.0)) {
		return;
	}
	if (wlr_tearing_control_manager_v1_surface_hint_from_surface(s->tearing,
			view_surface(top)) == WP_TEARING_CONTROL_V1_PRESENTATION_HINT_ASYNC) {
		state->tearing_page_flip = true;
		if (!wlr_output_test_state(o->wlr_output, state)) {
			state->tearing_page_flip = false;
		}
	}
}

bool render_gpu_timing(void) {
	return gl.have_timer;
}

bool render_is_plain(struct wz_server *s) {
	return !s->locked && s->expo_t <= 0 && s->scale_t <= 0.001 && s->zoom <= 1.0001 &&
		s->cube_zoom <= 0 && !s->cube_held && s->cube_pitch == 0 &&
		s->cube_angle == s->cube_angle_target;
}

void render_frame_done(struct wz_output *o) {
	send_frame_done(o, !render_is_plain(o->server));
}

static double ms_since(const struct timespec *t0) {
	struct timespec now;
	clock_gettime(CLOCK_MONOTONIC, &now);
	return (now.tv_sec - t0->tv_sec) * 1e3 + (now.tv_nsec - t0->tv_nsec) / 1e6;
}

/* The topmost window that shows on output o, if it is fullscreen there. */
bool view_on_output_fullscreen(struct wz_output *o, struct wz_view **out) {
	struct wz_server *s = o->server;
	struct wz_view *v;
	wl_list_for_each(v, &s->views, link) {
		if (!v->mapped || v->ws != s->ws || v->minimized) {
			continue;
		}
		struct wlr_box g = view_geo(v);
		struct wlr_box hit;
		if (!wlr_box_intersection(&hit, &g, &o->box)) {
			continue;
		}
		bool fs = v->fullscreen && wlr_box_contains_point(&o->box,
			g.x + g.width / 2.0, g.y + g.height / 2.0);
		if (fs && out) {
			*out = v;
		}
		return fs;
	}
	return false;
}

/* --------------------------------------------------------- direct scan-out
 * A fullscreen window whose buffer is exactly the output's can be shown
 * as it is: no copy, no compositing, and games get the lowest latency. */
static bool try_scanout(struct wz_output *o, struct wlr_output_state *state) {
	struct wz_server *s = o->server;
	struct wlr_output *wo = o->wlr_output;
	struct wz_view *v = NULL;
	if (!s->cfg.direct_scanout || !render_is_plain(s) || s->animating || s->hud ||
			!view_on_output_fullscreen(o, &v)) {
		return false;
	}
	struct wlr_surface *surface = view_surface(v);
	if (!surface || !surface->buffer || v->opacity < 1 || v->open_t < 1 ||
			v->wob.active) {
		return false;
	}
	/* nothing else may show on top: subsurfaces, popups, X11 menus,
	 * overlay layers, closing windows */
	if (!wl_list_empty(&surface->current.subsurfaces_above) ||
			!wl_list_empty(&surface->current.subsurfaces_below) ||
			(v->xdg && !wl_list_empty(&v->xdg->base->popups))) {
		return false;
	}
	struct wz_layer *l;
	wl_list_for_each(l, &o->layers[ZWLR_LAYER_SHELL_V1_LAYER_OVERLAY], link) {
		if (l->mapped) {
			return false;
		}
	}
	struct wz_unmanaged *u;
	wl_list_for_each(u, &s->unmanaged, link) {
		if (u->mapped && u->ws == s->ws) {
			return false;
		}
	}
	struct wz_ghost *g;
	wl_list_for_each(g, &s->ghosts, link) {
		if (g->ws == s->ws) {
			return false;
		}
	}
	/* the buffer must be the output, pixel for pixel */
	struct wlr_buffer *buf = &surface->buffer->base;
	struct wlr_fbox src;
	wlr_surface_get_buffer_source_box(surface, &src);
	if (buf->width != wo->width || buf->height != wo->height ||
			surface->current.transform != wo->transform ||
			src.x != 0 || src.y != 0 || src.width != buf->width ||
			src.height != buf->height ||
			surface->current.width != o->box.width ||
			surface->current.height != o->box.height ||
			v->x != o->box.x || v->y != o->box.y) {
		return false;
	}
	if (!wlr_output_is_direct_scanout_allowed(wo)) {
		return false;
	}
	struct wlr_output_state test;
	wlr_output_state_init(&test);
	wlr_output_state_copy(&test, state);
	wlr_output_state_set_buffer(&test, buf);
	bool ok = wlr_output_test_state(wo, &test);
	wlr_output_state_finish(&test);
	if (!ok) {
		return false;
	}
	wlr_output_state_set_buffer(state, buf);
	wlr_presentation_surface_scanned_out_on_output(surface, wo);
	return true;
}

/* ------------------------------------------------------------ GPU timing */

static void gpu_query_begin(struct wz_output *o, int section) {
	if (gl.have_timer && o->gpu_query[0][0]) {
		gl.BeginQuery(GL_TIME_ELAPSED_EXT, o->gpu_query[o->gpu_query_slot][section]);
	}
}

static void gpu_query_end(void) {
	if (gl.have_timer) {
		gl.EndQuery(GL_TIME_ELAPSED_EXT);
	}
}

/* Reads the queries of a frame a few frames back (they are done by now,
 * and reading them doesn't stall), then reuses its slot. */
static bool gpu_queries_start(struct wz_output *o) {
	if (!gl.have_timer) {
		return false;
	}
	if (!o->gpu_query[0][0]) {
		for (int i = 0; i < 4; i++) {
			gl.GenQueries(2, o->gpu_query[i]);
		}
	}
	o->gpu_query_slot = (o->gpu_query_slot + 1) % 4;
	int slot = o->gpu_query_slot;
	if (o->gpu_query_used[slot]) {
		GLuint avail = 0;
		gl.GetQueryObjectuiv(o->gpu_query[slot][1], GL_QUERY_RESULT_AVAILABLE_EXT, &avail);
		GLint disjoint = 0;
		glGetIntegerv(GL_GPU_DISJOINT_EXT, &disjoint);
		if (avail && !disjoint) {
			GLuint64 faces = 0, compose = 0;
			if (o->gpu_query_used[slot] > 1) {
				gl.GetQueryObjectui64v(o->gpu_query[slot][0], GL_QUERY_RESULT_EXT, &faces);
			}
			gl.GetQueryObjectui64v(o->gpu_query[slot][1], GL_QUERY_RESULT_EXT, &compose);
			o->stats.gpu_faces_ms = faces / 1e6;
			o->stats.gpu_ms = (faces + compose) / 1e6;
		} else if (!avail) {
			return false; /* still busy: skip timing this frame */
		}
	}
	return true;
}

/* -------------------------------------------------------------------- HUD
 * Super+Shift+P: what each frame costs, top left of every output. */

#define HUD_W 300
#define HUD_TEXT_H 92
#define HUD_GRAPH_H 64
#define HUD_H (HUD_TEXT_H + HUD_GRAPH_H + 12)
#define HUD_MARGIN 16

static struct wlr_box hud_box(struct wz_output *o) {
	return (struct wlr_box){ o->box.x + HUD_MARGIN, o->box.y + HUD_MARGIN, HUD_W, HUD_H };
}

static int hud_fps(struct wz_output *o) {
	struct timespec now;
	clock_gettime(CLOCK_MONOTONIC, &now);
	int n = 0;
	for (int i = 0; i < HUD_HISTORY; i++) {
		const struct timespec *t = &o->stats.frame_times[i];
		double age = (now.tv_sec - t->tv_sec) + (now.tv_nsec - t->tv_nsec) / 1e9;
		if ((t->tv_sec || t->tv_nsec) && age < 1.0) {
			n++;
		}
	}
	return n;
}

/* The HUD's text, made before the render pass (textures can't be made
 * during one). */
static void hud_prepare(struct wz_output *o) {
	struct wz_server *s = o->server;
	if (!s->hud) {
		return;
	}
	/* new text four times a second is plenty, and costs a lot less */
	if (o->hud_tex && ms_since(&o->hud_updated) < 250) {
		return;
	}
	clock_gettime(CLOCK_MONOTONIC, &o->hud_updated);
	const struct wz_frame_stats *st = &o->stats;
	char text[512];
	char gpu[96] = "gpu: no timer queries";
	if (gl.have_timer) {
		snprintf(gpu, sizeof(gpu), "gpu %6.2f ms  (cube/expo faces %.2f)",
			st->gpu_ms, st->gpu_faces_ms);
	}
	snprintf(text, sizeof(text),
		"%s  %dx%d  %d fps\n"
		"last frame: %s, %.0f%% redrawn\n"
		"cpu %6.2f ms\n"
		"%s\n"
		"frames %llu  partial %llu  scan-out %llu",
		o->wlr_output->name, o->wlr_output->width, o->wlr_output->height, hud_fps(o),
		st->mode, st->damage * 100, st->cpu_ms, gpu,
		(unsigned long long)st->frames, (unsigned long long)st->partial,
		(unsigned long long)st->scanouts);

	float scale = o->wlr_output->scale;
	int w = (int)ceilf(HUD_W * scale), h = (int)ceilf(HUD_TEXT_H * scale);
	cairo_surface_t *cs = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, w, h);
	cairo_t *cr = cairo_create(cs);
	cairo_scale(cr, scale, scale);
	PangoLayout *layout = pango_cairo_create_layout(cr);
	PangoFontDescription *font = pango_font_description_from_string("Monospace 9");
	pango_layout_set_font_description(layout, font);
	pango_layout_set_text(layout, text, -1);
	cairo_move_to(cr, 10, 8);
	cairo_set_source_rgba(cr, 1, 1, 1, 1);
	pango_cairo_show_layout(cr, layout);
	pango_font_description_free(font);
	g_object_unref(layout);
	cairo_destroy(cr);
	cairo_surface_flush(cs);
	if (o->hud_tex) {
		wlr_texture_destroy(o->hud_tex);
	}
	o->hud_tex = wlr_texture_from_pixels(s->renderer, DRM_FORMAT_ARGB8888,
		cairo_image_surface_get_stride(cs), w, h, cairo_image_surface_get_data(cs));
	cairo_surface_destroy(cs);
}

static void render_hud(struct wz_output *o) {
	if (!o->server->hud) {
		return;
	}
	mat4 proj;
	output_proj(proj, o);
	struct wlr_box b = hud_box(o);
	draw_color_rect(proj, b.x, b.y, b.width, b.height, 0.05, 0.06, 0.09, 0.82);
	if (o->hud_tex) {
		struct deform d = { .x = b.x, .y = b.y };
		draw_texture(o->hud_tex, proj, &d, 0, 0, HUD_W, HUD_TEXT_H, NULL, 1, 1);
	}
	/* frame times, newest on the right: cpu (blue) under gpu (orange);
	 * the line is 16.7 ms (60 Hz), the top 33 ms */
	const struct wz_frame_stats *st = &o->stats;
	double gx = b.x + 10, gy = b.y + HUD_TEXT_H, gw = HUD_W - 20, gh = HUD_GRAPH_H;
	double px_per_ms = gh / 33.3, bar = gw / HUD_HISTORY;
	draw_color_rect(proj, gx, gy, gw, gh, 1, 1, 1, 0.06);
	for (int i = 0; i < HUD_HISTORY; i++) {
		int k = (st->hist_pos + i) % HUD_HISTORY;
		double c = fmin(st->hist_cpu[k] * px_per_ms, gh);
		double g = fmin(st->hist_gpu[k] * px_per_ms, gh - c);
		double x = gx + i * bar;
		if (c > 0) {
			draw_color_rect(proj, x, gy + gh - c, bar, c, 0.35, 0.65, 1.0, 0.9);
		}
		if (g > 0) {
			draw_color_rect(proj, x, gy + gh - c - g, bar, g, 1.0, 0.6, 0.2, 0.9);
		}
	}
	draw_color_rect(proj, gx, gy + gh - 16.7 * px_per_ms, gw, 1, 1, 1, 1, 0.5);
}

static int hud_tick(void *data) {
	struct wz_server *s = data;
	if (s->hud) {
		struct wz_output *o;
		wl_list_for_each(o, &s->outputs, link) {
			o->hud_tick = true; /* refresh the numbers even when idle */
			wlr_output_schedule_frame(o->wlr_output);
		}
		wl_event_source_timer_update(s->hud_timer, 500);
	}
	return 0;
}

void hud_toggle(struct wz_server *s, int on) {
	s->hud = on < 0 ? !s->hud : on;
	if (!s->hud_timer) {
		s->hud_timer = wl_event_loop_add_timer(wl_display_get_event_loop(s->display),
			hud_tick, s);
	}
	wl_event_source_timer_update(s->hud_timer, s->hud ? 500 : 0);
	struct wz_output *o;
	wl_list_for_each(o, &s->outputs, link) {
		struct wlr_box b = hud_box(o);
		damage_layout_box(s, &b);
	}
}

void render_finish(struct wz_server *s) {
	if (s->hud_timer) {
		wl_event_source_remove(s->hud_timer);
		s->hud_timer = NULL;
	}
	/* outputs outlive the renderer at shutdown: free their textures now */
	struct wz_output *o;
	wl_list_for_each(o, &s->outputs, link) {
		if (o->hud_tex) {
			wlr_texture_destroy(o->hud_tex);
			o->hud_tex = NULL;
		}
	}
}

/* Adds a layout box to this output's damage without asking for a frame. */
static void add_box_damage(struct wz_output *o, struct wlr_box box) {
	struct wlr_output *wo = o->wlr_output;
	pixman_region32_t r;
	pixman_region32_init_rect(&r, box.x - o->box.x, box.y - o->box.y, box.width,
		box.height);
	wlr_region_scale(&r, &r, wo->scale);
	int tw, th;
	wlr_output_transformed_resolution(wo, &tw, &th);
	wlr_region_transform(&r, &r, wlr_output_transform_invert(wo->transform), tw, th);
	wlr_damage_ring_add(&o->damage_ring, &r);
	pixman_region32_fini(&r);
}

static void record_stats(struct wz_output *o, const char *mode, double damage,
		const struct timespec *t0, bool counted) {
	struct wz_frame_stats *st = &o->stats;
	st->mode = mode;
	st->damage = damage;
	st->cpu_ms = ms_since(t0);
	if (!counted) {
		return; /* a HUD refresh, not a real frame */
	}
	st->frames++;
	st->hist_cpu[st->hist_pos] = st->cpu_ms;
	st->hist_gpu[st->hist_pos] = st->gpu_ms;
	st->hist_pos = (st->hist_pos + 1) % HUD_HISTORY;
	clock_gettime(CLOCK_MONOTONIC, &st->frame_times[st->ft_pos]);
	st->ft_pos = (st->ft_pos + 1) % HUD_HISTORY;
}

/* The parts of the buffer to redraw, as scissor rectangles. Few rects
 * are drawn one by one; many are merged into their bounding box. */
static int damage_rects(const pixman_region32_t *damage, pixman_box32_t *out, int max) {
	int n;
	const pixman_box32_t *rects = pixman_region32_rectangles(damage, &n);
	if (n > max) {
		out[0] = *pixman_region32_extents(damage);
		return 1;
	}
	memcpy(out, rects, n * sizeof(*rects));
	return n;
}

void render_output(struct wz_output *o) {
	struct wz_server *s = o->server;
	struct wlr_output *wo = o->wlr_output;
	struct timespec t0;
	clock_gettime(CLOCK_MONOTONIC, &t0);
	/* a frame with real changes, not only a HUD refresh */
	bool counted = pixman_region32_not_empty(&o->damage_ring.current) ||
		wo->needs_frame || s->animating;
	o->hud_tick = false;

	struct wlr_output_state state;
	wlr_output_state_init(&state);
	struct wlr_gamma_control_v1 *gamma = NULL;
	if (o->gamma_dirty) {
		gamma = wlr_gamma_control_manager_v1_get_control(s->gamma, wo);
		wlr_gamma_control_v1_apply(gamma, &state);
	}
	bool locked = s->locked;
	bool cube = !locked && (s->cube_zoom > 0 || s->cube_held || s->cube_pitch != 0 ||
		s->cube_angle != s->cube_angle_target);
	bool expo = !locked && s->expo_t > 0;
	bool plain = render_is_plain(s);
	output_update_vrr(o, &state);

	if (try_scanout(o, &state)) {
		bool ok = wlr_output_commit_state(wo, &state);
		wlr_output_state_finish(&state);
		if (ok) {
			o->scanned_out = true;
			o->stats.scanouts++;
			record_stats(o, "scan-out", 0, &t0, counted);
			if (o->gamma_dirty) {
				o->gamma_dirty = false;
			}
			send_frame_done(o, false);
			return;
		}
		/* the commit failed after all: composite */
		wlr_output_state_init(&state);
		if (o->gamma_dirty && gamma) {
			wlr_gamma_control_v1_apply(gamma, &state);
		}
		o->vrr_on = !o->vrr_on; /* not committed: try again */
		output_update_vrr(o, &state);
	}
	if (o->scanned_out) {
		/* our buffers haven't seen what the client drew meanwhile */
		o->scanned_out = false;
		wlr_damage_ring_add_whole(&o->damage_ring);
	}
	if (!plain || s->animating) {
		wlr_damage_ring_add_whole(&o->damage_ring);
	}
	if (s->hud) {
		add_box_damage(o, hud_box(o));
	}

	/* cube and expo faces: half size while the view moves, then full */
	float face_res = 1;
	if (cube || expo) {
		float key[4] = { s->cube_angle, s->cube_zoom, s->cube_pitch, s->expo_t };
		if (memcmp(key, o->face_key, sizeof(key))) {
			memcpy(o->face_key, key, sizeof(key));
			o->face_moved = t0;
		}
		if (s->cfg.fx.lowres_faces && ms_since(&o->face_moved) < 150) {
			face_res = 0.5;
		}
	}
	o->face_res = face_res;

	deco_prepare(s); /* textures can't be made inside the render pass */
	struct timespec h0;
	clock_gettime(CLOCK_MONOTONIC, &h0);
	hud_prepare(o);
	double hud_ms = ms_since(&h0); /* the HUD doesn't count itself */
	struct wlr_render_pass *pass = wlr_output_begin_render_pass(wo, &state, NULL);
	if (!pass) {
		wlr_output_state_finish(&state);
		return;
	}
	/* what changed since this buffer was last drawn */
	pixman_region32_t frame_damage, damage;
	pixman_region32_init(&frame_damage);
	pixman_region32_init(&damage);
	pixman_region32_copy(&frame_damage, &o->damage_ring.current);
	wlr_damage_ring_rotate_buffer(&o->damage_ring, state.buffer, &damage);
	pixman_region32_intersect_rect(&damage, &damage, 0, 0, wo->width, wo->height);
	pixman_region32_intersect_rect(&frame_damage, &frame_damage, 0, 0, wo->width,
		wo->height);
	double area = 0;
	int nrects;
	const pixman_box32_t *all = pixman_region32_rectangles(&damage, &nrects);
	for (int i = 0; i < nrects; i++) {
		area += (double)(all[i].x2 - all[i].x1) * (all[i].y2 - all[i].y1);
	}
	double share = area / ((double)wo->width * wo->height);
	bool whole = share > 0.999;

	if (ensure_programs(s)) {
		cur_output = wo;
		m_output_transform(cur_otx, wo->transform);
		GLint fb = 0;
		glGetIntegerv(GL_FRAMEBUFFER_BINDING, &fb);
		int pw = wo->width, ph = wo->height;
		bool timing = gpu_queries_start(o);
		glViewport(0, 0, pw, ph);
		glDisable(GL_SCISSOR_TEST);
		glDisable(GL_DEPTH_TEST);
		glDisable(GL_CULL_FACE);
		glEnable(GL_BLEND);
		glBlendFunc(GL_ONE, GL_ONE_MINUS_SRC_ALPHA);
		glBindBuffer(GL_ARRAY_BUFFER, 0);
		glClearColor(0, 0, 0, 1);

		if (locked) {
			if (timing) {
				gpu_query_begin(o, 1);
			}
			glClear(GL_COLOR_BUFFER_BIT);
			render_locked(o);
			render_hud(o);
		} else if (expo || cube) {
			if (timing) {
				gpu_query_begin(o, 0);
			}
			render_faces(o, fb, pw, ph, face_res);
			if (timing) {
				gpu_query_end();
				gpu_query_begin(o, 1);
			}
			glClear(GL_COLOR_BUFFER_BIT);
			if (expo) {
				render_expo(o);
			} else {
				render_cube(o);
			}
			render_hud(o);
		} else if (pixman_region32_not_empty(&damage)) {
			if (timing) {
				gpu_query_begin(o, 1);
			}
			mat4 proj;
			output_proj(proj, o);
			if (s->zoom > 1.0001) {
				double cx = clampd(s->cursor->x, o->box.x, o->box.x + o->box.width);
				double cy = clampd(s->cursor->y, o->box.y, o->box.y + o->box.height);
				m_translate(proj, cx, cy, 0);
				m_scale(proj, s->zoom, s->zoom, 1);
				m_translate(proj, -cx, -cy, 0);
			}
			/* buffer rows are stored top first and drawn that way (see
			 * the top of this file), so buffer coordinates are scissor
			 * coordinates as they are */
			pixman_box32_t rects[4];
			int n = whole ? 0 : damage_rects(&damage, rects, 4);
			if (n) {
				glEnable(GL_SCISSOR_TEST);
			}
			for (int i = 0; i < (n ? n : 1); i++) {
				if (n) {
					glScissor(rects[i].x1, rects[i].y1, rects[i].x2 - rects[i].x1,
						rects[i].y2 - rects[i].y1);
				}
				glClear(GL_COLOR_BUFFER_BIT);
				render_ws(o, s->ws, proj, true);
				render_hud(o);
			}
			glDisable(GL_SCISSOR_TEST);
		} else {
			timing = false; /* nothing drawn */
		}
		if (timing) {
			gpu_query_end();
			o->gpu_query_used[o->gpu_query_slot] = (expo || cube) ? 2 : 1;
		} else {
			o->gpu_query_used[o->gpu_query_slot] = 0;
		}

		glBindFramebuffer(GL_FRAMEBUFFER, fb);
		glUseProgram(0);
		glActiveTexture(GL_TEXTURE0);
		glBindTexture(GL_TEXTURE_2D, 0);
		glBindBuffer(GL_ARRAY_BUFFER, 0);
		glViewport(0, 0, pw, ph);
		cur_output = NULL;
	}

	wlr_output_add_software_cursors_to_render_pass(wo, pass, &damage);
	if (!wlr_render_pass_submit(pass)) {
		pixman_region32_fini(&frame_damage);
		pixman_region32_fini(&damage);
		wlr_output_state_finish(&state);
		return;
	}
	wlr_output_state_set_damage(&state, &frame_damage);
	if (!locked && !expo && !cube) {
		maybe_tear(o, &state);
	}
	bool ok = wlr_output_commit_state(wo, &state);
	wlr_output_state_finish(&state);
	if (o->gamma_dirty) {
		o->gamma_dirty = false;
		if (!ok && gamma) {
			wlr_gamma_control_v1_send_failed_and_destroy(gamma);
		}
	}
	if (ok && locked) {
		session_lock_output_rendered(o);
	}
	if (!ok) {
		wlr_damage_ring_add_whole(&o->damage_ring);
	}
	const char *mode = locked ? "locked" : expo ? "expo" : cube ? "cube" :
		whole ? "full" : "partial";
	if (!whole && plain && counted) {
		o->stats.partial++;
	}
	record_stats(o, mode, share, &t0, counted);
	o->stats.cpu_ms -= hud_ms;
	if (counted) {
		int last = (o->stats.hist_pos + HUD_HISTORY - 1) % HUD_HISTORY;
		o->stats.hist_cpu[last] = o->stats.cpu_ms;
	}
	pixman_region32_fini(&frame_damage);
	pixman_region32_fini(&damage);
	send_frame_done(o, expo || cube);
	if (face_res < 1) {
		/* draw the faces sharp once the view stops */
		wlr_damage_ring_add_whole(&o->damage_ring);
		wlr_output_schedule_frame(wo);
	}
}
