/*
 * Wobbly physics: a WOB_G x WOB_G grid of masses on springs, used as the
 * control points of a Bezier patch the window is drawn on. The wobbly
 * effect (effects/wobbly.c) drives it; tests/test-wobbly.c checks it.
 */
#ifndef WOMPIZ_WOBBLY_H
#define WOMPIZ_WOBBLY_H

#include <stdbool.h>

#define WOB_G 4 /* control grid is WOB_G x WOB_G */

struct wz_wobbly_params {
	double spring; /* stiffness between neighbours */
	double anchor; /* pull back to the window's real shape */
	double friction; /* damping */
};

struct wz_wobbly {
	bool active;
	int grabbed; /* index of pinned control point, -1 if none */
	double pin_x, pin_y; /* layout position the pinned point is held at */
	double acc; /* leftover simulation time */
	struct {
		double x, y, vx, vy;
	} p[WOB_G * WOB_G];
};

void wobbly_start(struct wz_wobbly *wob, double x, double y, double w, double h);
void wobbly_grab(struct wz_wobbly *wob, double x, double y, double w, double h,
	double px, double py);
void wobbly_set_pin(struct wz_wobbly *wob, double x, double y);
void wobbly_release(struct wz_wobbly *wob);
/* Advances the model; true while it is still moving. */
bool wobbly_step(struct wz_wobbly *wob, const struct wz_wobbly_params *p, double dt,
	double x, double y, double w, double h);
void wobbly_eval(const struct wz_wobbly *wob, double u, double v, float out[2]);
bool wobbly_invert(const struct wz_wobbly *wob, double px, double py, double *u,
	double *v);

#endif
