/*
 * Text in a texture (Pango), for labels effects draw: window titles in
 * the switcher and scale, the scale filter.
 */
#include <math.h>
#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif
#include <drm_fourcc.h>
#include <pango/pangocairo.h>
#include <wlr/render/wlr_texture.h>
#include "wompiz.h"

static void rounded_rect(cairo_t *cr, double x, double y, double w, double h, double r) {
	r = fmin(r, fmin(w, h) / 2);
	cairo_new_sub_path(cr);
	cairo_arc(cr, x + w - r, y + r, r, -M_PI / 2, 0);
	cairo_arc(cr, x + w - r, y + h - r, r, 0, M_PI / 2);
	cairo_arc(cr, x + r, y + h - r, r, M_PI / 2, M_PI);
	cairo_arc(cr, x + r, y + r, r, M_PI, 3 * M_PI / 2);
	cairo_close_path(cr);
}

struct wlr_texture *text_texture(struct wz_server *s, const char *text, const char *font,
		float scale, const float fg[4], const float bg[4], int pad, int max_width,
		int *out_w, int *out_h) {
	/* measure first */
	cairo_surface_t *probe = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, 1, 1);
	cairo_t *cr = cairo_create(probe);
	PangoLayout *layout = pango_cairo_create_layout(cr);
	PangoFontDescription *fd = pango_font_description_from_string(font);
	pango_layout_set_font_description(layout, fd);
	pango_font_description_free(fd);
	pango_layout_set_text(layout, text, -1);
	if (max_width > 0) {
		pango_layout_set_width(layout, (max_width - 2 * pad) * PANGO_SCALE);
		pango_layout_set_ellipsize(layout, PANGO_ELLIPSIZE_END);
	}
	int tw, th;
	pango_layout_get_pixel_size(layout, &tw, &th);
	cairo_destroy(cr);
	cairo_surface_destroy(probe);

	int w = tw + 2 * pad, h = th + 2 * pad;
	int pw = (int)ceilf(w * scale), ph = (int)ceilf(h * scale);
	cairo_surface_t *cs = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, pw, ph);
	cr = cairo_create(cs);
	cairo_scale(cr, scale, scale);
	if (bg && bg[3] > 0) {
		rounded_rect(cr, 0, 0, w, h, h / 2.0);
		cairo_set_source_rgba(cr, bg[0], bg[1], bg[2], bg[3]);
		cairo_fill(cr);
	}
	pango_cairo_update_layout(cr, layout);
	cairo_move_to(cr, pad, pad);
	cairo_set_source_rgba(cr, fg[0], fg[1], fg[2], fg[3]);
	pango_cairo_show_layout(cr, layout);
	g_object_unref(layout);
	cairo_destroy(cr);
	cairo_surface_flush(cs);
	struct wlr_texture *tex = wlr_texture_from_pixels(s->renderer, DRM_FORMAT_ARGB8888,
		cairo_image_surface_get_stride(cs), pw, ph, cairo_image_surface_get_data(cs));
	cairo_surface_destroy(cs);
	*out_w = w;
	*out_h = h;
	return tex;
}
