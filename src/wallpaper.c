/*
 * Image wallpapers ([wallpaper] in the config), loaded with gdk-pixbuf
 * (PNG, JPEG, WebP... whatever loaders are installed). A workspace without
 * an image keeps the procedural aurora, drawn by a shader.
 */
#define _POSIX_C_SOURCE 200809L
#include <math.h>
#include <stdlib.h>
#include <string.h>
#include <drm_fourcc.h>
#include <gdk-pixbuf/gdk-pixbuf.h>
#include <wlr/render/wlr_texture.h>
#include <wlr/util/log.h>
#include "wompiz.h"

#define MAX_SIZE 8192 /* bigger images are scaled down first */

struct wlr_texture *wallpaper_load_image(struct wz_server *s, const char *path) {
	GError *err = NULL;
	GdkPixbuf *pb = gdk_pixbuf_new_from_file(path, &err);
	if (!pb) {
		wlr_log(WLR_ERROR, "image %s: %s", path, err ? err->message : "?");
		g_clear_error(&err);
		return NULL;
	}
	GdkPixbuf *rot = gdk_pixbuf_apply_embedded_orientation(pb); /* camera photos */
	g_object_unref(pb);
	pb = rot;
	int w = gdk_pixbuf_get_width(pb), h = gdk_pixbuf_get_height(pb);
	if (w > MAX_SIZE || h > MAX_SIZE) {
		double k = (double)MAX_SIZE / (w > h ? w : h);
		GdkPixbuf *small = gdk_pixbuf_scale_simple(pb, w * k, h * k, GDK_INTERP_BILINEAR);
		g_object_unref(pb);
		pb = small;
		w = gdk_pixbuf_get_width(pb);
		h = gdk_pixbuf_get_height(pb);
	}
	/* to premultiplied ARGB, which is what textures hold */
	int n = gdk_pixbuf_get_n_channels(pb), stride = gdk_pixbuf_get_rowstride(pb);
	bool alpha = gdk_pixbuf_get_has_alpha(pb);
	const guchar *src = gdk_pixbuf_read_pixels(pb);
	uint32_t *px = malloc((size_t)w * h * 4);
	for (int y = 0; y < h; y++) {
		const guchar *row = src + (size_t)y * stride;
		for (int x = 0; x < w; x++) {
			const guchar *p = row + x * n;
			uint32_t a = alpha ? p[3] : 255;
			uint32_t r = p[0] * a / 255, g = p[1] * a / 255, b = p[2] * a / 255;
			px[(size_t)y * w + x] = a << 24 | r << 16 | g << 8 | b;
		}
	}
	g_object_unref(pb);
	struct wlr_texture *tex = wlr_texture_from_pixels(s->renderer,
		alpha ? DRM_FORMAT_ARGB8888 : DRM_FORMAT_XRGB8888, w * 4, w, h, px);
	free(px);
	if (tex) {
		wlr_log(WLR_INFO, "image %s: %dx%d", path, w, h);
	}
	return tex;
}

void wallpaper_finish(struct wz_server *s) {
	for (int i = 0; i <= MAX_WS; i++) {
		if (s->wall_owned[i]) {
			wlr_texture_destroy(s->wall_owned[i]);
			s->wall_owned[i] = NULL;
		}
	}
	memset(s->wall_tex, 0, sizeof(s->wall_tex));
}

/* Loads the configured images: image (every workspace) and image1..imageN
 * (one workspace each). Each file is loaded once. */
void wallpaper_load(struct wz_server *s) {
	wallpaper_finish(s);
	char **img = s->cfg.wall.image;
	for (int i = 0; i <= MAX_WS; i++) {
		if (!img[i]) {
			continue;
		}
		int same = -1;
		for (int j = 0; j < i; j++) {
			if (img[j] && !strcmp(img[j], img[i])) {
				same = j;
				break;
			}
		}
		s->wall_owned[i] = same >= 0 ? NULL : wallpaper_load_image(s, img[i]);
		struct wlr_texture *t = same >= 0 ? s->wall_owned[same] : s->wall_owned[i];
		if (i == 0) {
			for (int ws = 0; ws < MAX_WS; ws++) {
				s->wall_tex[ws] = t;
			}
		} else {
			s->wall_tex[i - 1] = t;
		}
	}
	/* a per-workspace image that failed to load falls back to "image" */
	for (int ws = 0; ws < MAX_WS; ws++) {
		if (!s->wall_tex[ws]) {
			s->wall_tex[ws] = s->wall_owned[0];
		}
	}
	server_damage(s);
}

/* ------------------------------------------------------------- drawing */

/* Procedural wallpaper: a soft aurora over a vertical gradient. */
static const char fs_wall[] =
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

static struct gl_prog prog_wall = GL_PROG(fs_wall, "u_c1", "u_c2", "u_c3", "u_seed");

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

static bool use_aurora(const mat4 mvp, int pal, float seed, float alpha) {
	if (!gl_use(&prog_wall, mvp)) {
		return false;
	}
	const float (*c)[3] = palettes[pal];
	glUniform3fv(prog_wall.u[0], 1, c[0]);
	glUniform3fv(prog_wall.u[1], 1, c[1]);
	glUniform3fv(prog_wall.u[2], 1, c[2]);
	glUniform1f(prog_wall.u[3], seed);
	glUniform1f(prog_wall.alpha, alpha);
	return true;
}

void wallpaper_draw_aurora_quad(const mat4 mvp, int pal, const float c[4][3],
		float seed, float alpha) {
	if (use_aurora(mvp, pal, seed, alpha)) {
		gl_draw_quad3(&prog_wall, c, 0, 0, 1, 1);
	}
}

/* Workspace ws's wallpaper: its image if it has one, else the aurora. */
void wallpaper_draw(struct wz_server *s, const mat4 mvp, int ws, double x, double y,
		double w, double h, float alpha) {
	struct wlr_texture *img = ws < MAX_WS ? s->wall_tex[ws] : NULL;
	enum wz_wall_mode mode = s->cfg.wall.mode;
	if ((!img || mode == WALL_FIT || mode == WALL_CENTER) &&
			use_aurora(mvp, ws, ws * 1.7f, alpha)) {
		gl_draw_rect(&prog_wall, x, y, w, h, 0, 0, 1, 1);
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
	struct wz_deform d = { .x = x, .y = y };
	gl_draw_texture(img, mvp, &d, dx, dy, dw, dh, &src, alpha, 1);
}
