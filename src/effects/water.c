/*
 * Water: clicks drop ripples on the screen, and rain can fall on it.
 *
 * A height field per output runs the wave equation on the CPU (a coarse
 * grid is plenty, the GPU interpolates); its slopes go into a small
 * texture, and the finished frame is drawn refracted through it.
 */
#include <math.h>
#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <wlr/types/wlr_cursor.h>
#include <wlr/types/wlr_pointer.h>
#include "../wompiz.h"

enum { OPT_CLICK, OPT_RAIN, OPT_RAIN_RATE, OPT_STRENGTH };
static const struct wz_option options[] = {
	[OPT_CLICK] = { "click", "Ripple on click", "Every click drops a ripple",
		WZ_OPT_BOOL, "yes" },
	[OPT_RAIN] = { "rain", "Rain", "Raindrops fall on the screen", WZ_OPT_BOOL, "no" },
	[OPT_RAIN_RATE] = { "rain_rate", "Rain", "Drops per second on each screen",
		WZ_OPT_FLOAT, "4", 0.1, 60 },
	[OPT_STRENGTH] = { "strength", "Strength", "How much the ripples bend the screen",
		WZ_OPT_FLOAT, "1", 0.1, 4 },
	{ 0 },
};

static struct wz_effect fx;

#define GRID_W 256
#define MAX_DROPS 64

struct drop {
	double x, y; /* layout */
	float strength;
};

static struct {
	struct drop drops[MAX_DROPS];
	int n_drops;
	bool rain;
	unsigned seed;
} water;

struct sim {
	int gw, gh;
	float *h0, *h1; /* previous and current height */
	uint8_t *px; /* slopes, RGBA */
	GLuint tex;
	bool active;
	double owed; /* steps owed (60 per second) */
	double rain_owed;
	struct timespec last;
};

static struct gl_prog prog_water = GL_PROG(
	"precision mediump float;\n"
	"varying vec2 v_uv;\n"
	"uniform sampler2D u_tex;\n"
	"uniform sampler2D u_wave;\n"
	"uniform vec2 u_px;\n"
	"void main() {\n"
	"  vec2 g = texture2D(u_wave, v_uv).rg - 0.5;\n"
	"  vec4 c = texture2D(u_tex, v_uv + g * u_px);\n"
	"  float light = clamp((g.x - g.y) * 0.9, -0.2, 0.35);\n"
	"  gl_FragColor = vec4(clamp(c.rgb + light, 0.0, 1.0), 1.0);\n"
	"}\n", "u_wave", "u_px");

static struct sim *get(struct wz_output *o) {
	return o->fx_data[fx.id];
}

static struct sim *get_sized(struct wz_output *o, int pw, int ph) {
	struct sim *sm = get(o);
	int gw = GRID_W, gh = (int)fmax(16, round(GRID_W * (double)ph / pw));
	if (sm && sm->gw == gw && sm->gh == gh) {
		return sm;
	}
	if (!sm) {
		sm = calloc(1, sizeof(*sm));
		o->fx_data[fx.id] = sm;
	}
	free(sm->h0);
	free(sm->h1);
	free(sm->px);
	sm->gw = gw;
	sm->gh = gh;
	sm->h0 = calloc((size_t)gw * gh, sizeof(float));
	sm->h1 = calloc((size_t)gw * gh, sizeof(float));
	sm->px = malloc((size_t)gw * gh * 4);
	if (sm->tex) {
		glDeleteTextures(1, &sm->tex);
		sm->tex = 0;
	}
	return sm;
}

static double rnd(void) {
	return rand_r(&water.seed) / (double)RAND_MAX;
}

/* a round dent of radius r cells at grid point (gx, gy) */
static void dent(struct sim *sm, double gx, double gy, double r, double depth) {
	for (int y = (int)(gy - r); y <= (int)(gy + r) + 1; y++) {
		for (int x = (int)(gx - r); x <= (int)(gx + r) + 1; x++) {
			if (x < 1 || y < 1 || x >= sm->gw - 1 || y >= sm->gh - 1) {
				continue;
			}
			double d = hypot(x - gx, y - gy) / r;
			if (d < 1) {
				sm->h1[y * sm->gw + x] -= depth * 0.5 * (1 + cos(d * M_PI));
			}
		}
	}
	sm->active = true;
}

/* one step of the wave equation; false once it has calmed down */
static bool step(struct sim *sm) {
	int w = sm->gw;
	float peak = 0;
	for (int y = 1; y < sm->gh - 1; y++) {
		for (int x = 1; x < w - 1; x++) {
			int i = y * w + x;
			/* a 9-point Laplacian keeps rings round, not square */
			const float *h = sm->h1;
			float s4 = h[i - 1] + h[i + 1] + h[i - w] + h[i + w];
			float sd = h[i - w - 1] + h[i - w + 1] + h[i + w - 1] + h[i + w + 1];
			float n = (4 * s4 + sd + 4 * h[i]) / 12 - sm->h0[i];
			n *= 0.975f;
			sm->h0[i] = n;
			peak = fmaxf(peak, fabsf(n));
		}
	}
	float *t = sm->h0;
	sm->h0 = sm->h1;
	sm->h1 = t;
	return peak > 0.003f;
}

static void upload(struct sim *sm) {
	int w = sm->gw, h = sm->gh;
	for (int y = 0; y < h; y++) {
		for (int x = 0; x < w; x++) {
			int i = y * w + x;
			float dx = x > 0 && x < w - 1 ? sm->h1[i + 1] - sm->h1[i - 1] : 0;
			float dy = y > 0 && y < h - 1 ? sm->h1[i + w] - sm->h1[i - w] : 0;
			uint8_t *p = sm->px + i * 4;
			p[0] = (uint8_t)clampd(128 + dx * 160, 0, 255);
			p[1] = (uint8_t)clampd(128 + dy * 160, 0, 255);
			p[2] = 128;
			p[3] = 255;
		}
	}
	glActiveTexture(GL_TEXTURE1);
	if (!sm->tex) {
		glGenTextures(1, &sm->tex);
		glBindTexture(GL_TEXTURE_2D, sm->tex);
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
		glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, w, h, 0, GL_RGBA, GL_UNSIGNED_BYTE, sm->px);
	} else {
		glBindTexture(GL_TEXTURE_2D, sm->tex);
		glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, w, h, GL_RGBA, GL_UNSIGNED_BYTE, sm->px);
	}
	glActiveTexture(GL_TEXTURE0);
}

static bool box_has(const struct wlr_box *b, double x, double y) {
	return x >= b->x && y >= b->y && x < b->x + b->width && y < b->y + b->height;
}

static bool post(struct wz_output *o) {
	struct sim *sm = get(o);
	if (water.rain || (sm && sm->active)) {
		return true;
	}
	for (int i = 0; i < water.n_drops; i++) {
		if (box_has(&o->box, water.drops[i].x, water.drops[i].y)) {
			return true;
		}
	}
	return false;
}

static void paint_post(struct wz_output *o, GLuint frame) {
	struct wz_server *s = o->server;
	int pw = o->wlr_output->width, ph = o->wlr_output->height;
	struct sim *sm = get_sized(o, pw, ph);

	/* the drops that fell on this output, from layout to grid
	 * coordinates (the grid lies over the buffer, rotation and all) */
	mat4 proj;
	gl_output_proj(proj, o);
	for (int i = 0; i < water.n_drops;) {
		struct drop *d = &water.drops[i];
		if (!box_has(&o->box, d->x, d->y)) {
			i++;
			continue;
		}
		float p[3] = { d->x, d->y, 0 }, ndc[3];
		m_transform_pt(proj, p, ndc);
		dent(sm, (ndc[0] + 1) / 2 * sm->gw, (ndc[1] + 1) / 2 * sm->gh, 4, d->strength);
		*d = water.drops[--water.n_drops];
	}

	struct timespec now;
	clock_gettime(CLOCK_MONOTONIC, &now);
	double dt = sm->last.tv_sec ? (now.tv_sec - sm->last.tv_sec) +
		(now.tv_nsec - sm->last.tv_nsec) / 1e9 : 1 / 60.0;
	sm->last = now;
	dt = fmin(dt, 0.1) * s->cfg.anim_speed;
	if (water.rain) {
		sm->rain_owed += dt * fx_num(s, &fx, OPT_RAIN_RATE);
		while (sm->rain_owed >= 1) {
			sm->rain_owed -= 1;
			dent(sm, 2 + rnd() * (sm->gw - 4), 2 + rnd() * (sm->gh - 4),
				1.5 + rnd() * 2, 0.6 + rnd() * 0.8);
		}
	}
	sm->owed = fmin(sm->owed + dt * 60, 6);
	while (sm->owed >= 1 && sm->active) {
		sm->owed -= 1;
		sm->active = step(sm);
	}
	if (!sm->active) {
		memset(sm->h0, 0, sizeof(float) * sm->gw * sm->gh);
		memset(sm->h1, 0, sizeof(float) * sm->gw * sm->gh);
		sm->owed = 0;
	}
	upload(sm);

	mat4 id;
	m_ident(id);
	if (!gl_use(&prog_water, id)) {
		return;
	}
	glActiveTexture(GL_TEXTURE0);
	glBindTexture(GL_TEXTURE_2D, frame);
	glUniform1i(prog_water.tex, 0);
	glActiveTexture(GL_TEXTURE1);
	glBindTexture(GL_TEXTURE_2D, sm->tex);
	glUniform1i(prog_water.u[0], 1);
	glActiveTexture(GL_TEXTURE0);
	double k = 0.08 * fx_num(s, &fx, OPT_STRENGTH);
	glUniform2f(prog_water.u[1], k, k * pw / ph);
	gl_draw_fullscreen(&prog_water);
	glActiveTexture(GL_TEXTURE1);
	glBindTexture(GL_TEXTURE_2D, 0);
	glActiveTexture(GL_TEXTURE0);
}

static void add_drop(struct wz_server *s, double x, double y, float strength) {
	if (water.n_drops < MAX_DROPS) {
		water.drops[water.n_drops++] = (struct drop){ x, y, strength };
	}
	server_damage(s);
}

static bool button(struct wz_server *s, const struct wlr_pointer_button_event *e,
		uint32_t mods) {
	if (e->state == WL_POINTER_BUTTON_STATE_PRESSED && fx_bool(s, &fx, OPT_CLICK)) {
		add_drop(s, s->cursor->x, s->cursor->y, 2.5f);
	}
	return false; /* the click still goes where it was going */
}

static bool any_active(struct wz_server *s) {
	if (water.rain || water.n_drops) {
		return true;
	}
	struct wz_output *o;
	wl_list_for_each(o, &s->outputs, link) {
		struct sim *sm = get(o);
		if (sm && sm->active) {
			return true;
		}
	}
	return false;
}

static bool tick(struct wz_server *s, double dt) {
	return any_active(s);
}

static void output_destroy(struct wz_output *o) {
	struct sim *sm = get(o);
	if (!sm) {
		return;
	}
	free(sm->h0);
	free(sm->h1);
	free(sm->px);
	/* the GL texture goes with the renderer's context */
	free(sm);
	o->fx_data[fx.id] = NULL;
}

static void configure(struct wz_server *s) {
	water.rain = fx_on(s, &fx) && fx_bool(s, &fx, OPT_RAIN);
	if (!fx_on(s, &fx)) {
		water.n_drops = 0;
		struct wz_output *o;
		wl_list_for_each(o, &s->outputs, link) {
			struct sim *sm = get(o);
			if (sm) {
				sm->active = false;
			}
		}
	}
	server_damage(s);
}

static const char *const actions[] = { "water", "rain", NULL };

/* "water [X Y]" drops a ripple (at the pointer); "rain on|off|toggle" */
static bool action(struct wz_server *s, const char *name, const char *arg) {
	if (!strcmp(name, "rain")) {
		water.rain = !arg || !strcmp(arg, "toggle") ? !water.rain : !strcmp(arg, "on");
		server_damage(s);
		ipc_event_effect(s, &fx);
		return true;
	}
	double x = s->cursor->x, y = s->cursor->y;
	if (arg && sscanf(arg, "%lf %lf", &x, &y) != 2) {
		return false;
	}
	add_drop(s, x, y, 2.5f);
	return true;
}

static void status(struct wz_server *s, char *buf, size_t len) {
	snprintf(buf, len, "rain=%d", water.rain);
}

static struct wz_effect fx = {
	.name = "water",
	.label = "Water",
	.description = "Clicks drop ripples on the screen; rain can fall on it",
	.category = "Fun",
	.default_on = false,
	.order = 85,
	.options = options,
	.configure = configure,
	.tick = tick,
	.active = any_active,
	.post = post,
	.paint_post = paint_post,
	.button = button,
	.output_destroy = output_destroy,
	.actions = actions,
	.action = action,
	.status = status,
};
WZ_EFFECT(fx)
