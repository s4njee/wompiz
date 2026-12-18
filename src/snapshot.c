/*
 * Snapshots: a window's last frame, title bar and shape, kept after the
 * window is gone or hidden, so close and minimize animations can draw it.
 */
#include <math.h>
#include <stdlib.h>
#include <wlr/types/wlr_buffer.h>
#include "wompiz.h"

/* The shape is sampled on a grid over a margin around the window, so
 * title bars (outside 0..1) are covered too. */
#define G0 (-0.25)
#define G1 1.25

static void shape_eval(const void *data, double u, double v, float out[2]) {
	const struct wz_snapshot *sn = data;
	double gu = (u - G0) / (G1 - G0) * (SNAP_GRID - 1);
	double gv = (v - G0) / (G1 - G0) * (SNAP_GRID - 1);
	int i = (int)clampd(floor(gu), 0, SNAP_GRID - 2);
	int j = (int)clampd(floor(gv), 0, SNAP_GRID - 2);
	double fu = gu - i, fv = gv - j; /* may leave 0..1: extrapolates */
	const float (*p)[SNAP_GRID][2] = sn->shape;
	for (int k = 0; k < 2; k++) {
		double a = p[j][i][k] + (p[j][i + 1][k] - p[j][i][k]) * fu;
		double b = p[j + 1][i][k] + (p[j + 1][i + 1][k] - p[j + 1][i][k]) * fu;
		out[k] = a + (b - a) * fv;
	}
}

struct wz_snapshot *snapshot_take(struct wz_server *s, struct wz_view *v) {
	if (!v->snapshot) {
		return NULL;
	}
	struct wz_snapshot *sn = calloc(1, sizeof(*sn));
	sn->buffer = wlr_buffer_lock(v->snapshot);
	sn->ws = v->ws;
	sn->x = v->x;
	sn->y = v->y;
	sn->w = v->snap_w;
	sn->h = v->snap_h;
	sn->opacity = v->opacity;
	sn->frame = view_frame_box(v);
	/* keep its shape if an effect bends it (wobbly) */
	struct wz_paint_ctx pc = { .server = s, .ws = v->ws, .live = true };
	struct wz_window_paint wp;
	view_paint_state(&pc, v, &wp);
	if (wp.deform.eval) {
		sn->shape = malloc(sizeof(float) * SNAP_GRID * SNAP_GRID * 2);
		float (*p)[SNAP_GRID][2] = sn->shape;
		for (int j = 0; j < SNAP_GRID; j++) {
			for (int i = 0; i < SNAP_GRID; i++) {
				double u = G0 + (G1 - G0) * i / (SNAP_GRID - 1);
				double t = G0 + (G1 - G0) * j / (SNAP_GRID - 1);
				deform_point(&wp.deform, u * wp.deform.w, t * wp.deform.h, p[j][i]);
			}
		}
	}
	struct wz_deco_ext e = view_deco_ext(v);
	if (e.top && v->deco_tex) {
		struct wlr_box geo = view_local_geo(v);
		sn->deco_box = (struct wlr_box){ geo.x - e.left, geo.y - e.top,
			geo.width + e.left + e.right, e.top };
		sn->deco_tex = deco_take_texture(v);
	}
	return sn;
}

void snapshot_free(struct wz_snapshot *sn) {
	if (!sn) {
		return;
	}
	wlr_buffer_unlock(sn->buffer);
	if (sn->deco_tex) {
		wlr_texture_destroy(sn->deco_tex);
	}
	free(sn->shape);
	free(sn);
}

struct wlr_texture *snapshot_texture(struct wz_snapshot *sn) {
	struct wlr_client_buffer *cb = wlr_client_buffer_get(sn->buffer);
	return cb ? cb->texture : NULL;
}

struct wz_deform snapshot_deform(struct wz_snapshot *sn) {
	struct wz_deform d = { .x = sn->x, .y = sn->y, .w = sn->w, .h = sn->h };
	if (sn->shape) {
		d.eval = shape_eval;
		d.data = sn;
	}
	return d;
}

void snapshot_draw(struct wz_snapshot *sn, const mat4 mvp, const struct wz_deform *d,
		float alpha, float dim) {
	struct wlr_texture *tex = snapshot_texture(sn);
	if (!tex) {
		return;
	}
	struct wz_deform own = snapshot_deform(sn);
	if (!d) {
		d = &own;
	}
	if (sn->deco_tex) {
		gl_draw_texture(sn->deco_tex, mvp, d, sn->deco_box.x, sn->deco_box.y,
			sn->deco_box.width, sn->deco_box.height, NULL, alpha, dim);
	}
	gl_draw_texture(tex, mvp, d, 0, 0, sn->w, sn->h, NULL, alpha, dim);
}
