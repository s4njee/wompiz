/*
 * Image wallpapers ([wallpaper] in the config), loaded with gdk-pixbuf
 * (PNG, JPEG, WebP... whatever loaders are installed). A workspace without
 * an image keeps the procedural aurora. Drawing is in render.c.
 */
#define _POSIX_C_SOURCE 200809L
#include <stdlib.h>
#include <string.h>
#include <drm_fourcc.h>
#include <gdk-pixbuf/gdk-pixbuf.h>
#include <wlr/render/wlr_texture.h>
#include <wlr/util/log.h>
#include "wompiz.h"

#define MAX_SIZE 8192 /* bigger images are scaled down first */

static struct wlr_texture *load_image(struct wz_server *s, const char *path) {
	GError *err = NULL;
	GdkPixbuf *pb = gdk_pixbuf_new_from_file(path, &err);
	if (!pb) {
		wlr_log(WLR_ERROR, "wallpaper %s: %s", path, err ? err->message : "?");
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
		wlr_log(WLR_INFO, "wallpaper %s: %dx%d", path, w, h);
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
		s->wall_owned[i] = same >= 0 ? NULL : load_image(s, img[i]);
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
