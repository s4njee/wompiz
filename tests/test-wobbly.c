/*
 * Unit tests for the wobbly-window spring model. No GPU or display needed.
 */
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include "../src/wompiz.h"

static int failures;

#define CHECK(cond, ...) do { \
	if (!(cond)) { \
		fprintf(stderr, "FAIL %s:%d: ", __FILE__, __LINE__); \
		fprintf(stderr, __VA_ARGS__); \
		fprintf(stderr, "\n"); \
		failures++; \
	} \
} while (0)

static const struct wz_config cfg = {
	.wob_spring = 380, .wob_anchor = 30, .wob_friction = 7, .anim_speed = 1,
};

/* At rest the Bezier patch must be the plain window rectangle. */
static void test_rest_is_identity(void) {
	struct wz_wobbly w = { 0 };
	wobbly_start(&w, 100, 50, 400, 300);
	for (double u = 0; u <= 1.0001; u += 0.25) {
		for (double v = 0; v <= 1.0001; v += 0.25) {
			float p[2];
			wobbly_eval(&w, u, v, p);
			CHECK(fabs(p[0] - (100 + 400 * u)) < 1e-3 &&
				fabs(p[1] - (50 + 300 * v)) < 1e-3,
				"rest eval (%g,%g) -> (%g,%g)", u, v, p[0], p[1]);
		}
	}
}

/* Dragging bends the window: far corners lag behind the grabbed one. */
static void test_drag_lags(void) {
	struct wz_wobbly w = { 0 };
	double x = 0, y = 0;
	wobbly_grab(&w, x, y, 400, 300, 0, 0); /* grab top-left */
	CHECK(w.grabbed == 0, "grabbed point %d, want 0", w.grabbed);
	for (int i = 0; i < 30; i++) { /* move right at 1500 px/s for 0.5 s */
		x += 25;
		wobbly_set_pin(&w, x, y);
		wobbly_step(&w, &cfg, 1.0 / 60, x, y, 400, 300);
	}
	float tl[2], br[2];
	wobbly_eval(&w, 0, 0, tl);
	wobbly_eval(&w, 1, 1, br);
	CHECK(fabs(tl[0] - x) < 1, "pinned corner at %g, want %g", tl[0], x);
	CHECK(br[0] < x + 400 - 10, "far corner should lag: %g vs %g", br[0], x + 400);
}

/* After letting go the model settles back to rest and switches off. */
static void test_settles(void) {
	struct wz_wobbly w = { 0 };
	wobbly_grab(&w, 0, 0, 400, 300, 200, 150);
	wobbly_set_pin(&w, w.pin_x + 300, w.pin_y + 200);
	for (int i = 0; i < 10; i++) {
		wobbly_step(&w, &cfg, 1.0 / 60, 0, 0, 400, 300);
	}
	wobbly_release(&w);
	double t = 0;
	while (wobbly_step(&w, &cfg, 1.0 / 60, 0, 0, 400, 300) && t < 10) {
		t += 1.0 / 60;
	}
	CHECK(!w.active, "still active after %g s", t);
	CHECK(t < 5, "took %g s to settle", t);
	float p[2];
	wobbly_eval(&w, 1, 1, p);
	CHECK(fabs(p[0] - 400) < 1 && fabs(p[1] - 300) < 1, "settled corner (%g,%g)",
		p[0], p[1]);
}

/* Huge frame gaps (a stalled compositor) must not blow the model up. */
static void test_stable_with_big_dt(void) {
	struct wz_wobbly w = { 0 };
	wobbly_grab(&w, 0, 0, 400, 300, 0, 0);
	wobbly_set_pin(&w, 2000, 1000);
	for (int i = 0; i < 20; i++) {
		wobbly_step(&w, &cfg, 1.0, 0, 0, 400, 300);
	}
	for (int i = 0; i < WOB_G * WOB_G; i++) {
		CHECK(isfinite(w.p[i].x) && fabs(w.p[i].x) < 1e5, "point %d exploded: %g",
			i, w.p[i].x);
	}
}

/* Hit testing: inverting the deformed patch must give back the window
 * point that was drawn there, mid-wobble. */
static void test_invert_round_trip(void) {
	struct wz_wobbly w = { 0 };
	wobbly_grab(&w, 100, 50, 400, 300, 0, 0);
	wobbly_set_pin(&w, w.pin_x + 180, w.pin_y + 90);
	for (int i = 0; i < 6; i++) { /* mid-swing: strongly bent */
		wobbly_step(&w, &cfg, 1.0 / 60, 100, 50, 400, 300);
	}
	int bad = 0;
	for (double u = 0.05; u < 1; u += 0.1) {
		for (double v = 0.05; v < 1; v += 0.1) {
			float p[2];
			wobbly_eval(&w, u, v, p);
			double iu, iv;
			bool ok = wobbly_invert(&w, p[0], p[1], &iu, &iv);
			if (!ok || fabs(iu - u) > 1e-3 || fabs(iv - v) > 1e-3) {
				if (bad++ < 3) {
					CHECK(false, "invert(eval(%.2f, %.2f)) = %d (%.4f, %.4f)", u, v,
						ok, iu, iv);
				}
			}
		}
	}
	CHECK(bad == 0, "%d of 100 points did not round-trip", bad);
	/* a point outside the window maps outside [0, 1] */
	double iu, iv;
	if (wobbly_invert(&w, -5000, -5000, &iu, &iv)) {
		CHECK(iu < 0 || iv < 0, "far-away point inside the window: %f %f", iu, iv);
	}
}

int main(void) {
	test_rest_is_identity();
	test_drag_lags();
	test_settles();
	test_stable_with_big_dt();
	test_invert_round_trip();
	if (failures) {
		fprintf(stderr, "%d failure(s)\n", failures);
		return 1;
	}
	printf("wobbly: all tests passed\n");
	return 0;
}
