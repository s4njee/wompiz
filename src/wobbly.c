/*
 * Wobbly windows: a WOB_G x WOB_G grid of masses joined by springs. The grid
 * is used as the control points of a bicubic Bezier patch the window texture
 * is mapped onto. Each mass is also pulled towards where it would sit on the
 * undeformed window ("anchor"), and air friction makes the far side of a
 * dragged window lag behind the part you hold.
 */
#include <math.h>
#include "wompiz.h"

#define STEP (1.0 / 240.0)

static void rest_pos(int i, double x, double y, double w, double h,
		double *ox, double *oy) {
	int gx = i % WOB_G, gy = i / WOB_G;
	*ox = x + w * gx / (WOB_G - 1);
	*oy = y + h * gy / (WOB_G - 1);
}

void wobbly_start(struct wz_wobbly *wob, double x, double y, double w, double h) {
	if (wob->active) {
		return;
	}
	for (int i = 0; i < WOB_G * WOB_G; i++) {
		rest_pos(i, x, y, w, h, &wob->p[i].x, &wob->p[i].y);
		wob->p[i].vx = wob->p[i].vy = 0;
	}
	wob->grabbed = -1;
	wob->acc = 0;
	wob->active = true;
}

void wobbly_grab(struct wz_wobbly *wob, double x, double y, double w, double h,
		double cx, double cy) {
	wobbly_start(wob, x, y, w, h);
	double best = INFINITY;
	for (int i = 0; i < WOB_G * WOB_G; i++) {
		double dx = wob->p[i].x - cx, dy = wob->p[i].y - cy;
		double d = dx * dx + dy * dy;
		if (d < best) {
			best = d;
			wob->grabbed = i;
		}
	}
	wob->pin_x = wob->p[wob->grabbed].x;
	wob->pin_y = wob->p[wob->grabbed].y;
}

void wobbly_set_pin(struct wz_wobbly *wob, double x, double y) {
	wob->pin_x = x;
	wob->pin_y = y;
}

void wobbly_release(struct wz_wobbly *wob) {
	wob->grabbed = -1;
}

static void substep(struct wz_wobbly *wob, const struct wz_config *cfg,
		double x, double y, double w, double h) {
	double fx[WOB_G * WOB_G], fy[WOB_G * WOB_G];
	double rx[WOB_G * WOB_G], ry[WOB_G * WOB_G];
	for (int i = 0; i < WOB_G * WOB_G; i++) {
		rest_pos(i, x, y, w, h, &rx[i], &ry[i]);
		fx[i] = cfg->wob_anchor * (rx[i] - wob->p[i].x);
		fy[i] = cfg->wob_anchor * (ry[i] - wob->p[i].y);
	}
	/* springs between horizontal and vertical neighbours */
	for (int gy = 0; gy < WOB_G; gy++) {
		for (int gx = 0; gx < WOB_G; gx++) {
			int i = gy * WOB_G + gx;
			int nb[2] = { gx + 1 < WOB_G ? i + 1 : -1,
				gy + 1 < WOB_G ? i + WOB_G : -1 };
			for (int k = 0; k < 2; k++) {
				int j = nb[k];
				if (j < 0) {
					continue;
				}
				double dx = (wob->p[j].x - wob->p[i].x) - (rx[j] - rx[i]);
				double dy = (wob->p[j].y - wob->p[i].y) - (ry[j] - ry[i]);
				fx[i] += cfg->wob_spring * dx;
				fy[i] += cfg->wob_spring * dy;
				fx[j] -= cfg->wob_spring * dx;
				fy[j] -= cfg->wob_spring * dy;
			}
		}
	}
	double damp = exp(-cfg->wob_friction * STEP);
	for (int i = 0; i < WOB_G * WOB_G; i++) {
		if (i == wob->grabbed) {
			wob->p[i].x = wob->pin_x;
			wob->p[i].y = wob->pin_y;
			wob->p[i].vx = wob->p[i].vy = 0;
			continue;
		}
		wob->p[i].vx = (wob->p[i].vx + fx[i] * STEP) * damp;
		wob->p[i].vy = (wob->p[i].vy + fy[i] * STEP) * damp;
		wob->p[i].x += wob->p[i].vx * STEP;
		wob->p[i].y += wob->p[i].vy * STEP;
	}
}

/* Advances the model. Returns true while it is still moving. */
bool wobbly_step(struct wz_wobbly *wob, const struct wz_config *cfg, double dt,
		double x, double y, double w, double h) {
	if (!wob->active) {
		return false;
	}
	wob->acc += fmin(dt, 0.1);
	while (wob->acc >= STEP) {
		substep(wob, cfg, x, y, w, h);
		wob->acc -= STEP;
	}
	if (wob->grabbed >= 0) {
		return true;
	}
	for (int i = 0; i < WOB_G * WOB_G; i++) {
		double rx, ry;
		rest_pos(i, x, y, w, h, &rx, &ry);
		if (fabs(wob->p[i].x - rx) > 0.3 || fabs(wob->p[i].y - ry) > 0.3 ||
				fabs(wob->p[i].vx) > 2 || fabs(wob->p[i].vy) > 2) {
			return true;
		}
	}
	wob->active = false;
	return false;
}

static void bernstein(double t, double b[4]) {
	double s = 1 - t;
	b[0] = s * s * s;
	b[1] = 3 * t * s * s;
	b[2] = 3 * t * t * s;
	b[3] = t * t * t;
}

/* Evaluates the deformed position of window-relative parameter (u, v). u and v
 * may fall slightly outside 0..1 (popups, shadows): the patch extrapolates. */
void wobbly_eval(const struct wz_wobbly *wob, double u, double v, float out[2]) {
	double bu[4], bv[4];
	bernstein(u, bu);
	bernstein(v, bv);
	double x = 0, y = 0;
	for (int j = 0; j < 4; j++) {
		for (int i = 0; i < 4; i++) {
			double k = bu[i] * bv[j];
			x += k * wob->p[j * 4 + i].x;
			y += k * wob->p[j * 4 + i].y;
		}
	}
	out[0] = x;
	out[1] = y;
}
