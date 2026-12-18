/*
 * The drawing core that effects build on: matrices, lazily linked shader
 * programs, textured and coloured quads, and meshes bent by a deformation.
 *
 * Coordinates are layout coordinates, y down. gl_output_proj() maps them
 * onto the buffer of the output being drawn, its scale and rotation
 * included.
 */
#ifndef WOMPIZ_GL_H
#define WOMPIZ_GL_H

#include <stdbool.h>
#include <GLES2/gl2.h>
#include <wlr/util/box.h>

struct wlr_texture;
struct wz_output;

typedef float mat4[16]; /* column major */

void m_ident(mat4 m);
void m_mul(mat4 out, const mat4 a, const mat4 b);
void m_translate(mat4 m, float x, float y, float z);
void m_scale(mat4 m, float x, float y, float z);
void m_rot_x(mat4 m, float deg);
void m_rot_y(mat4 m, float deg);
void m_ortho_box(mat4 m, const struct wlr_box *b); /* layout box -> NDC, y down */
void m_perspective(mat4 m, float fovy_deg, float aspect, float n, float f);
void m_transform_pt(const mat4 m, const float p[3], float out[3]);

double ease(double t); /* cubic ease-out, t clamped to 0..1 */
double lerp(double a, double b, double t);
/* Moves *v towards target exponentially; false once it got there. */
bool approach(double *v, double target, double rate, double dt, double eps);

/* A shader program over the shared vertex shader (attributes a_pos,
 * a_uv; uniform u_mvp; varying v_uv). Standard uniforms u_tex, u_alpha
 * and u_dim are looked up if present; `uniforms` names up to 8 more, found
 * in u[]. Linked on first use, inside a render pass. */
#define GL_PROG_MAX_UNIFORMS 8
struct gl_prog {
	const char *fs;
	const char *const *uniforms;
	int state; /* 0 not tried, 1 ok, -1 failed */
	GLuint id;
	GLint pos, uv, mvp, tex, alpha, dim;
	GLint u[GL_PROG_MAX_UNIFORMS];
};
#define GL_PROG(fs_src, ...) \
	{ .fs = (fs_src), .uniforms = (const char *const[]){ __VA_ARGS__, NULL } }
/* Binds p (linking it first if needed) and sets u_mvp. */
bool gl_use(struct gl_prog *p, const mat4 mvp);

/* Where window-local point (lx, ly) of a w x h window is drawn. Rigid:
 * at (x + lx, y + ly). With eval: eval(data, lx / w, ly / h), and the
 * window is drawn as a mesh fine enough to show the bend. */
struct wz_deform {
	void (*eval)(const void *data, double u, double v, float out[2]);
	bool (*invert)(const void *data, double x, double y, double *u, double *v);
	const void *data;
	double x, y, w, h;
};
void deform_point(const struct wz_deform *d, double lx, double ly, float out[2]);
/* Layout point -> window-local point; false if it isn't on the window. */
bool deform_invert(const struct wz_deform *d, double x, double y, double *lx,
	double *ly);

void gl_draw_quad3(struct gl_prog *p, const float c[4][3], float u0, float v0,
	float u1, float v1); /* corners tl, tr, bl, br */
void gl_draw_rect(struct gl_prog *p, double x, double y, double w, double h,
	float u0, float v0, float u1, float v1);
/* The window-local rect (lx, ly, w, h) through d, uv from (u0, v0) to (u1, v1). */
void gl_draw_mesh(struct gl_prog *p, const struct wz_deform *d, double lx, double ly,
	double w, double h, float u0, float v0, float u1, float v1);
void gl_draw_texture(struct wlr_texture *tex, const mat4 mvp, const struct wz_deform *d,
	double lx, double ly, double w, double h, const struct wlr_fbox *src, float alpha,
	float dim);
/* A GL texture (cube/expo faces) on a quad, using uv 0..u1, 0..v1. */
void gl_draw_gl_texture(GLuint tex, const mat4 mvp, const float c[4][3], float u1,
	float v1, float alpha, float dim);
void gl_draw_color_rect(const mat4 mvp, double x, double y, double w, double h,
	float r, float g, float b, float a);
/* A frame of thickness t around (outside) the rect. */
void gl_draw_frame_rect(const mat4 mvp, double x, double y, double w, double h,
	double t, float r, float g, float b, float a);

/* The output being drawn (between gl_begin_output and gl_end_output). */
void gl_begin_output(struct wz_output *o);
void gl_end_output(void);
struct wz_output *gl_current_output(void);
const float *gl_output_transform(void); /* NDC as seen -> NDC of the buffer */
void gl_output_proj(mat4 out, struct wz_output *o);
bool gl_ready(void); /* the standard programs linked */

#endif
