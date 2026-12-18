/*
 * The drawing core: matrices, shader programs, quads, meshes, textures.
 * See gl.h. wompiz draws everything itself with GLES2 inside wlroots'
 * render passes, so windows can be bent, put on cube faces and so on.
 *
 * wlroots buffers store their top row first, so an orthographic projection
 * that maps y=top to NDC -1 gives an upright image. The output's scale
 * needs nothing extra (the logical box is stretched over the whole
 * buffer); its transform (rotated or flipped panels) is one more matrix,
 * applied last.
 */
#include <math.h>
#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif
#include <string.h>
#include <GLES2/gl2.h>
#include <GLES2/gl2ext.h>
#include <wlr/render/gles2.h>
#include <wlr/render/wlr_texture.h>
#include <wlr/util/log.h>
#include <wlr/util/transform.h>
#include "wompiz.h"
#include "gl.h"

/* ------------------------------------------------------------------ math */

void m_ident(mat4 m) {
	memset(m, 0, sizeof(mat4));
	m[0] = m[5] = m[10] = m[15] = 1;
}

void m_mul(mat4 out, const mat4 a, const mat4 b) {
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

void m_translate(mat4 m, float x, float y, float z) {
	mat4 t;
	m_ident(t);
	t[12] = x;
	t[13] = y;
	t[14] = z;
	m_mul(m, m, t);
}

void m_scale(mat4 m, float x, float y, float z) {
	mat4 t;
	m_ident(t);
	t[0] = x;
	t[5] = y;
	t[10] = z;
	m_mul(m, m, t);
}

void m_rot_y(mat4 m, float deg) {
	float a = deg * M_PI / 180, c = cosf(a), s = sinf(a);
	mat4 t;
	m_ident(t);
	t[0] = c;
	t[8] = s;
	t[2] = -s;
	t[10] = c;
	m_mul(m, m, t);
}

void m_rot_x(mat4 m, float deg) {
	float a = deg * M_PI / 180, c = cosf(a), s = sinf(a);
	mat4 t;
	m_ident(t);
	t[5] = c;
	t[9] = -s;
	t[6] = s;
	t[10] = c;
	m_mul(m, m, t);
}

void m_ortho_box(mat4 m, const struct wlr_box *b) {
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

void m_perspective(mat4 m, float fovy_deg, float aspect, float n, float f) {
	float t = 1.0f / tanf(fovy_deg * M_PI / 360);
	memset(m, 0, sizeof(mat4));
	m[0] = t / aspect;
	m[5] = t;
	m[10] = (f + n) / (n - f);
	m[11] = -1;
	m[14] = 2 * f * n / (n - f);
}

void m_transform_pt(const mat4 m, const float p[3], float out[3]) {
	for (int r = 0; r < 3; r++) {
		out[r] = m[r] * p[0] + m[4 + r] * p[1] + m[8 + r] * p[2] + m[12 + r];
	}
}

double ease(double t) {
	t = clampd(t, 0, 1);
	return 1 - (1 - t) * (1 - t) * (1 - t);
}

double lerp(double a, double b, double t) {
	return a + (b - a) * t;
}

bool approach(double *v, double target, double rate, double dt, double eps) {
	*v += (target - *v) * (1 - exp(-rate * dt));
	if (fabs(target - *v) < eps) {
		*v = target;
		return false;
	}
	return true;
}

/* ------------------------------------------------------------- programs */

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
	"uniform mat3 u_cm;\n" \
	"uniform vec3 u_co;\n" \
	"void main() {\n" \
	"  vec4 c = texture2D(u_tex, v_uv);\n" \
	fixalpha \
	"  c.rgb = clamp(u_cm * c.rgb + u_co * c.a, 0.0, c.a);\n" \
	"  gl_FragColor = vec4(c.rgb * u_dim, c.a) * u_alpha;\n" \
	"}\n"

static struct gl_prog prog_rgba = GL_PROG(FS_TEX("", "sampler2D", ""), NULL);
static struct gl_prog prog_rgbx = GL_PROG(FS_TEX("", "sampler2D", "  c.a = 1.0;\n"), NULL);
static struct gl_prog prog_ext = GL_PROG(FS_TEX(
	"#extension GL_OES_EGL_image_external : require\n", "samplerExternalOES", ""), NULL);
static struct gl_prog prog_color = GL_PROG(
	"precision mediump float;\n"
	"uniform vec4 u_color;\n"
	"void main() {\n"
	"  gl_FragColor = u_color;\n"
	"}\n", "u_color");

static float color_matrix[12] = { 1, 0, 0, 0, 1, 0, 0, 0, 1, 0, 0, 0 };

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

static bool link_prog(struct gl_prog *p) {
	GLuint v = compile(GL_VERTEX_SHADER, p->vs ? p->vs : vs_src);
	GLuint f = compile(GL_FRAGMENT_SHADER, p->fs);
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
	p->cm = glGetUniformLocation(p->id, "u_cm");
	p->co = glGetUniformLocation(p->id, "u_co");
	for (int i = 0; p->uniforms && p->uniforms[i] && i < GL_PROG_MAX_UNIFORMS; i++) {
		p->u[i] = glGetUniformLocation(p->id, p->uniforms[i]);
	}
	return true;
}

bool gl_use(struct gl_prog *p, const mat4 mvp) {
	if (p->state == 0) {
		p->state = link_prog(p) ? 1 : -1;
	}
	if (p->state < 0) {
		return false;
	}
	glUseProgram(p->id);
	glUniformMatrix4fv(p->mvp, 1, GL_FALSE, mvp);
	if (p->cm >= 0) {
		glUniformMatrix3fv(p->cm, 1, GL_FALSE, color_matrix);
		glUniform3fv(p->co, 1, color_matrix + 9);
	}
	return true;
}

void gl_set_color_matrix(const float *m) {
	static const float id[12] = { 1, 0, 0, 0, 1, 0, 0, 0, 1, 0, 0, 0 };
	memcpy(color_matrix, m ? m : id, sizeof(color_matrix));
}

/* ------------------------------------------------------------- output */

static struct wz_output *cur_output;
static float cur_otx[16];
static bool have_ext;

void gl_begin_output(struct wz_output *o) {
	cur_output = o;
	m_output_transform(cur_otx, o->wlr_output->transform);
	have_ext = wlr_gles2_renderer_check_ext(o->server->renderer,
		"GL_OES_EGL_image_external");
}

void gl_end_output(void) {
	cur_output = NULL;
}

struct wz_output *gl_current_output(void) {
	return cur_output;
}

const float *gl_output_transform(void) {
	return cur_otx;
}

void gl_output_proj(mat4 out, struct wz_output *o) {
	mat4 ortho;
	m_ortho_box(ortho, &o->box);
	m_mul(out, cur_otx, ortho);
}

bool gl_ready(void) {
	mat4 id;
	m_ident(id);
	/* link the programs every frame needs, once */
	return gl_use(&prog_rgba, id) && gl_use(&prog_rgbx, id) && gl_use(&prog_color, id);
}

/* ---------------------------------------------------------- primitives */

#define MAX_SUB 24
static float vbuf[MAX_SUB * MAX_SUB * 6 * 5];

static void draw_verts(struct gl_prog *p, int count) {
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

void gl_draw_quad3(struct gl_prog *p, const float c[4][3], float u0, float v0,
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

void gl_draw_tris(struct gl_prog *p, int n, const float *v) {
	glVertexAttribPointer(p->pos, 3, GL_FLOAT, GL_FALSE, 5 * sizeof(float), v);
	glEnableVertexAttribArray(p->pos);
	if (p->uv >= 0) {
		glVertexAttribPointer(p->uv, 2, GL_FLOAT, GL_FALSE, 5 * sizeof(float), v + 3);
		glEnableVertexAttribArray(p->uv);
	}
	glDrawArrays(GL_TRIANGLES, 0, n);
	glDisableVertexAttribArray(p->pos);
	if (p->uv >= 0) {
		glDisableVertexAttribArray(p->uv);
	}
}

void gl_draw_fullscreen(struct gl_prog *p) {
	const float c[4][3] = { { -1, -1, 0 }, { 1, -1, 0 }, { -1, 1, 0 }, { 1, 1, 0 } };
	gl_draw_quad3(p, c, 0, 0, 1, 1);
}

void gl_draw_grid(struct gl_prog *p, int nx, int ny, const float *xyz, float u1,
		float v1, int col0, int col1) {
	int k = 0;
	for (int j = 0; j < ny; j++) {
		for (int i = col0; i < col1; i++) {
			const int ci[6] = { i, i + 1, i, i, i + 1, i + 1 };
			const int cj[6] = { j, j, j + 1, j + 1, j, j + 1 };
			if (k + 6 > MAX_SUB * MAX_SUB * 6) { /* whole triangles only */
				draw_verts(p, k);
				k = 0;
			}
			for (int t = 0; t < 6; t++) {
				const float *q = xyz + 3 * (cj[t] * (nx + 1) + ci[t]);
				float *v = vbuf + k++ * 5;
				v[0] = q[0];
				v[1] = q[1];
				v[2] = q[2];
				v[3] = u1 * ci[t] / nx;
				v[4] = v1 * cj[t] / ny;
			}
		}
	}
	draw_verts(p, k);
}

void gl_draw_rect(struct gl_prog *p, double x, double y, double w, double h,
		float u0, float v0, float u1, float v1) {
	const float c[4][3] = { { x, y, 0 }, { x + w, y, 0 }, { x, y + h, 0 },
		{ x + w, y + h, 0 } };
	gl_draw_quad3(p, c, u0, v0, u1, v1);
}

void deform_point(const struct wz_deform *d, double lx, double ly, float out[2]) {
	if (d->eval && d->w > 0 && d->h > 0) {
		d->eval(d->data, lx / d->w, ly / d->h, out);
	} else {
		out[0] = d->x + lx;
		out[1] = d->y + ly;
	}
}

bool deform_invert(const struct wz_deform *d, double x, double y, double *lx,
		double *ly) {
	if (d->eval && d->w > 0 && d->h > 0) {
		double u, v;
		if (!d->invert || !d->invert(d->data, x, y, &u, &v)) {
			return false;
		}
		*lx = u * d->w;
		*ly = v * d->h;
		return true;
	}
	*lx = x - d->x;
	*ly = y - d->y;
	return true;
}

void gl_draw_mesh(struct gl_prog *p, const struct wz_deform *d, double lx, double ly,
		double w, double h, float u0, float v0, float u1, float v1) {
	int n = 1;
	if (d->eval) {
		n = (int)clampd(fmax(w, h) / 48.0, 3, MAX_SUB);
	}
	float pts[(MAX_SUB + 1) * (MAX_SUB + 1)][4];
	for (int j = 0; j <= n; j++) {
		for (int i = 0; i <= n; i++) {
			float *q = pts[j * (n + 1) + i];
			deform_point(d, lx + w * i / n, ly + h * j / n, q);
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

static struct gl_prog *bind_texture(struct wlr_texture *tex) {
	struct wlr_gles2_texture_attribs a;
	wlr_gles2_texture_get_attribs(tex, &a);
	struct gl_prog *p;
	if (a.target == GL_TEXTURE_EXTERNAL_OES) {
		if (!have_ext) {
			return NULL;
		}
		p = &prog_ext;
	} else {
		p = a.has_alpha ? &prog_rgba : &prog_rgbx;
	}
	glActiveTexture(GL_TEXTURE0);
	glBindTexture(a.target, a.tex);
	glTexParameteri(a.target, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
	glTexParameteri(a.target, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
	glTexParameteri(a.target, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
	glTexParameteri(a.target, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
	return p;
}

void gl_draw_texture(struct wlr_texture *tex, const mat4 mvp, const struct wz_deform *d,
		double lx, double ly, double w, double h, const struct wlr_fbox *src,
		float alpha, float dim) {
	struct gl_prog *p = bind_texture(tex);
	if (!p || !gl_use(p, mvp)) {
		return;
	}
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
	gl_draw_mesh(p, d, lx, ly, w, h, u0, v0, u1, v1);
}

void gl_draw_gl_texture(GLuint tex, const mat4 mvp, const float c[4][3], float u1,
		float v1, float alpha, float dim) {
	glActiveTexture(GL_TEXTURE0);
	glBindTexture(GL_TEXTURE_2D, tex);
	if (!gl_use(&prog_rgba, mvp)) {
		return;
	}
	glUniform1i(prog_rgba.tex, 0);
	glUniform1f(prog_rgba.alpha, alpha);
	glUniform1f(prog_rgba.dim, dim);
	gl_draw_quad3(&prog_rgba, c, 0, 0, u1, v1);
}

struct gl_prog *gl_bind_gl_texture(GLuint tex, const mat4 mvp, float alpha, float dim) {
	glActiveTexture(GL_TEXTURE0);
	glBindTexture(GL_TEXTURE_2D, tex);
	if (!gl_use(&prog_rgba, mvp)) {
		return NULL;
	}
	glUniform1i(prog_rgba.tex, 0);
	glUniform1f(prog_rgba.alpha, alpha);
	glUniform1f(prog_rgba.dim, dim);
	return &prog_rgba;
}

struct gl_prog *gl_bind_tex_progs(struct gl_tex_progs *pp, struct wlr_texture *tex,
		const mat4 mvp) {
	struct wlr_gles2_texture_attribs a;
	wlr_gles2_texture_get_attribs(tex, &a);
	struct gl_prog *p;
	if (a.target == GL_TEXTURE_EXTERNAL_OES) {
		if (!have_ext) {
			return NULL;
		}
		p = &pp->ext;
	} else {
		p = a.has_alpha ? &pp->rgba : &pp->rgbx;
	}
	glActiveTexture(GL_TEXTURE0);
	glBindTexture(a.target, a.tex);
	glTexParameteri(a.target, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
	glTexParameteri(a.target, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
	glTexParameteri(a.target, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
	glTexParameteri(a.target, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
	if (!gl_use(p, mvp)) {
		return NULL;
	}
	glUniform1i(p->tex, 0);
	return p;
}

struct gl_prog *gl_bind_gl_tex_progs(struct gl_tex_progs *pp, GLuint tex,
		const mat4 mvp) {
	glActiveTexture(GL_TEXTURE0);
	glBindTexture(GL_TEXTURE_2D, tex);
	if (!gl_use(&pp->rgba, mvp)) {
		return NULL;
	}
	glUniform1i(pp->rgba.tex, 0);
	return &pp->rgba;
}

void gl_draw_color_rect(const mat4 mvp, double x, double y, double w, double h,
		float r, float g, float b, float a) {
	if (!gl_use(&prog_color, mvp)) {
		return;
	}
	glUniform4f(prog_color.u[0], r * a, g * a, b * a, a);
	gl_draw_rect(&prog_color, x, y, w, h, 0, 0, 1, 1);
}

void gl_draw_frame_rect(const mat4 mvp, double x, double y, double w, double h,
		double t, float r, float g, float b, float a) {
	gl_draw_color_rect(mvp, x - t, y - t, w + 2 * t, t, r, g, b, a);
	gl_draw_color_rect(mvp, x - t, y + h, w + 2 * t, t, r, g, b, a);
	gl_draw_color_rect(mvp, x - t, y, t, h, r, g, b, a);
	gl_draw_color_rect(mvp, x + w, y, t, h, r, g, b, a);
}
