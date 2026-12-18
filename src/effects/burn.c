/*
 * Burn: closed windows go up in flames. A ragged burning edge eats the
 * window from the bottom up, charring what it is about to reach, and
 * sparks rise from it.
 *
 * The edge is a fragment shader over the window's last frame; the sparks
 * are a small particle system, simulated on the CPU and drawn in one batch
 * with additive blending.
 */
#include <math.h>
#include <stdlib.h>
#include <string.h>
#include "../wompiz.h"

enum { OPT_TIME, OPT_SPARKS, OPT_COLOR };
static const struct wz_option options[] = {
	[OPT_TIME] = { "time", "Duration", "Seconds a window takes to burn", WZ_OPT_FLOAT,
		"0.9", 0.1, 5 },
	[OPT_SPARKS] = { "sparks", "Sparks", "How many flames and sparks rise, per second "
		"and 100 pixels of window width", WZ_OPT_INT, "220", 0, 1000 },
	[OPT_COLOR] = { "color", "Flame colour", NULL, WZ_OPT_COLOR, "#ff6a10" },
	{ 0 },
};

static struct wz_effect fx;

#define MAX_SPARKS 1200

struct spark {
	float x, y, vx, vy;
	float life, max_life;
	float size; /* radius: small sparks, big soft flames */
};

struct fire {
	struct wl_list link;
	struct wz_snapshot *snap;
	double t; /* 0 -> 1: how far the edge has come */
	double spawn; /* sparks owed to the next tick */
	int n;
	struct spark sparks[MAX_SPARKS];
	unsigned seed;
};

static struct wl_list fires = { &fires, &fires };

/* fp: where in the window frame (0..1, y down) a texel is */
static struct gl_tex_progs prog_burn = GL_TEX_PROGS(
	"#ifdef GL_FRAGMENT_PRECISION_HIGH\n"
	"precision highp float;\n" /* the hash needs it */
	"#endif\n"
	"uniform float u_alpha;\n"
	"uniform float u_t;\n"
	"uniform vec4 u_map;\n"
	"uniform vec3 u_fire;\n"
	"float hash(vec2 p) {\n"
	"  return fract(sin(dot(p, vec2(127.1, 311.7))) * 43758.5453);\n"
	"}\n"
	"float noise(vec2 p) {\n"
	"  vec2 i = floor(p), f = fract(p);\n"
	"  f = f * f * (3.0 - 2.0 * f);\n"
	"  return mix(mix(hash(i), hash(i + vec2(1.0, 0.0)), f.x),\n"
	"             mix(hash(i + vec2(0.0, 1.0)), hash(i + vec2(1.0, 1.0)), f.x), f.y);\n"
	"}\n"
	"void main() {\n"
	"  vec4 c = tex(v_uv);\n"
	"  vec2 fp = u_map.xy + v_uv * u_map.zw;\n"
	"  float n = noise(fp * vec2(9.0, 6.0)) * 0.55 + noise(fp * vec2(27.0, 21.0)) * 0.3\n"
	"    + noise(fp * vec2(71.0, 63.0)) * 0.15;\n"
	"  float h = (1.0 - fp.y) * 0.75 + n * 0.25;\n"
	"  float x = h - (u_t * 1.25 - 0.12);\n"
	"  if (x < 0.0) discard;\n"
	"  float glow = 1.0 - smoothstep(0.0, 0.035, x);\n"
	"  float charred = 1.0 - smoothstep(0.0, 0.11, x);\n"
	"  vec3 col = mix(c.rgb, vec3(0.08, 0.04, 0.02) * c.a, charred * 0.85);\n"
	"  col += mix(u_fire, vec3(1.0, 0.95, 0.6), glow * glow) * glow * c.a;\n"
	"  gl_FragColor = vec4(col, c.a) * u_alpha;\n"
	"}\n",
	"u_t", "u_map", "u_fire");

/* sparks: a_pos is the centre and radius, a_uv the corner (0..3) and life
 * left */
static const char vs_spark[] =
	"attribute vec3 a_pos;\n"
	"attribute vec2 a_uv;\n"
	"uniform mat4 u_mvp;\n"
	"varying vec2 v_uv;\n"
	"varying float v_life;\n"
	"varying float v_big;\n"
	"void main() {\n"
	"  vec2 corner = vec2(mod(a_uv.x, 2.0), floor(a_uv.x / 2.0)) * 2.0 - 1.0;\n"
	"  v_uv = corner;\n"
	"  v_life = a_uv.y;\n"
	"  v_big = step(6.0, a_pos.z);\n"
	"  float s = a_pos.z * mix(0.35 + 0.65 * a_uv.y, 1.6 - 0.6 * a_uv.y, v_big);\n"
	"  gl_Position = u_mvp * vec4(a_pos.xy + corner * s, 0.0, 1.0);\n"
	"}\n";
static const char fs_spark[] =
	"precision mediump float;\n"
	"varying vec2 v_uv;\n"
	"varying float v_life;\n"
	"varying float v_big;\n"
	"uniform vec3 u_fire;\n"
	"void main() {\n"
	"  float d = 1.0 - clamp(length(v_uv), 0.0, 1.0);\n"
	"  vec3 hot = mix(u_fire, vec3(1.0, 0.85, 0.4), v_life * v_life);\n"
	"  vec3 flame = mix(vec3(0.5, 0.08, 0.0), u_fire, v_life) * 0.55;\n"
	"  vec3 c = mix(hot, flame, v_big);\n"
	"  gl_FragColor = vec4(c * d * d * v_life * v_life, 0.0);\n"
	"}\n";
static struct gl_prog prog_spark = GL_PROG_VS(vs_spark, fs_spark, "u_fire");

static double rnd(struct fire *f) {
	return rand_r(&f->seed) / (double)RAND_MAX;
}

static void fire_free(struct fire *f) {
	wl_list_remove(&f->link);
	snapshot_free(f->snap);
	free(f);
}

static void draw_part(struct wz_server *s, struct fire *f, const mat4 mvp,
		struct wlr_texture *tex, struct wlr_box part, const struct wz_deform *d) {
	struct gl_prog *p = gl_bind_tex_progs(&prog_burn, tex, mvp);
	if (!p) {
		return;
	}
	struct wlr_box fr = f->snap->frame;
	const float *fire = fx_opt(s, &fx, OPT_COLOR)->color;
	glUniform1f(p->alpha, f->snap->opacity);
	glUniform1f(p->u[0], f->t);
	glUniform4f(p->u[1], (part.x - fr.x) / (float)fr.width,
		(part.y - fr.y) / (float)fr.height, part.width / (float)fr.width,
		part.height / (float)fr.height);
	glUniform3f(p->u[2], fire[0], fire[1], fire[2]);
	gl_draw_mesh(p, d, part.x, part.y, part.width, part.height, 0, 0, 1, 1);
}

static void draw_sparks(struct wz_server *s, struct fire *f, const mat4 proj) {
	if (!f->n || !gl_use(&prog_spark, proj)) {
		return;
	}
	static float v[MAX_SPARKS * 6 * 5];
	const int corner[6] = { 0, 1, 2, 2, 1, 3 };
	int k = 0;
	for (int i = 0; i < f->n; i++) {
		struct spark *sp = &f->sparks[i];
		float life = sp->life / sp->max_life;
		for (int c = 0; c < 6; c++) {
			float *q = v + k++ * 5;
			q[0] = sp->x;
			q[1] = sp->y;
			q[2] = sp->size;
			q[3] = corner[c];
			q[4] = life;
		}
	}
	const float *fire = fx_opt(s, &fx, OPT_COLOR)->color;
	glUniform3f(prog_spark.u[0], fire[0], fire[1], fire[2]);
	glBlendFunc(GL_ONE, GL_ONE);
	gl_draw_tris(&prog_spark, k, v);
	glBlendFunc(GL_ONE, GL_ONE_MINUS_SRC_ALPHA);
}

static void paint_workspace(const struct wz_paint_ctx *pc, const mat4 proj,
		enum wz_paint_stage stage) {
	struct fire *f;
	wl_list_for_each_reverse(f, &fires, link) {
		struct wz_snapshot *sn = f->snap;
		if (sn->ws != pc->ws) {
			continue;
		}
		struct wz_deform d = snapshot_deform(sn);
		if (sn->deco_tex) {
			draw_part(pc->server, f, proj, sn->deco_tex, sn->deco_box, &d);
		}
		struct wlr_texture *tex = snapshot_texture(sn);
		if (tex) {
			draw_part(pc->server, f, proj, tex, (struct wlr_box){ 0, 0, sn->w, sn->h }, &d);
		}
		draw_sparks(pc->server, f, proj);
	}
}

static void window_event(struct wz_server *s, struct wz_view *v,
		struct wz_window_event *e) {
	if (e->type != WZ_WIN_UNMAP || v->minimized || e->claimed) {
		return;
	}
	struct wz_snapshot *sn = snapshot_take(s, v);
	if (!sn) {
		return;
	}
	struct fire *f = calloc(1, sizeof(*f));
	f->snap = sn;
	f->seed = (unsigned)(uintptr_t)f ^ v->id;
	wl_list_insert(&fires, &f->link);
	e->claimed = true;
}

/* Sparks start on the burning edge (where the shader's edge is, for an
 * average noise value) and drift up while they cool. */
static void fire_tick(struct wz_server *s, struct fire *f, double dt, double step) {
	struct wz_snapshot *sn = f->snap;
	struct wlr_box fr = sn->frame;
	for (int i = 0; i < f->n;) {
		struct spark *sp = &f->sparks[i];
		sp->life -= dt;
		if (sp->life <= 0) {
			*sp = f->sparks[--f->n];
			continue;
		}
		sp->vy -= 60 * dt; /* hot air rises */
		sp->vx += (rnd(f) - 0.5) * 300 * dt;
		sp->x += sp->vx * dt;
		sp->y += sp->vy * dt;
		i++;
	}
	if (f->t >= 1) {
		return;
	}
	double edge = 1 - (f->t * 1.25 - 0.12 - 0.125) / 0.75; /* frame y, 0..1 */
	if (edge < 0 || edge > 1) {
		return;
	}
	f->spawn += fx_num(s, &fx, OPT_SPARKS) * fr.width / 100.0 * dt;
	struct wz_deform d = snapshot_deform(sn);
	while (f->spawn >= 1 && f->n < MAX_SPARKS) {
		f->spawn -= 1;
		float p[2];
		double lx = fr.x + rnd(f) * fr.width;
		double ly = fr.y + clampd(edge + (rnd(f) - 0.5) * 0.08, 0, 1) * fr.height;
		deform_point(&d, lx, ly, p);
		struct spark *sp = &f->sparks[f->n++];
		if (rnd(f) < 0.55) { /* a tongue of flame: big, quick, soon gone */
			*sp = (struct spark){ .x = p[0], .y = p[1], .vx = (rnd(f) - 0.5) * 20,
				.vy = -60 - rnd(f) * 80, .size = 10 + rnd(f) * 12 };
			sp->max_life = sp->life = 0.2 + rnd(f) * 0.25;
		} else { /* a spark */
			*sp = (struct spark){ .x = p[0], .y = p[1], .vx = (rnd(f) - 0.5) * 60,
				.vy = -50 - rnd(f) * 140, .size = 2 + rnd(f) * 2.5 };
			sp->max_life = sp->life = 0.5 + rnd(f) * 0.9;
		}
	}
	if (f->spawn > 1) {
		f->spawn = 1;
	}
	(void)step;
}

static bool tick(struct wz_server *s, double dt) {
	double sp = s->cfg.anim_speed;
	double step = dt * sp / fx_num(s, &fx, OPT_TIME);
	bool busy = false;
	struct fire *f, *tmp;
	wl_list_for_each_safe(f, tmp, &fires, link) {
		f->t = fmin(1, f->t + step);
		fire_tick(s, f, dt * sp, step);
		if (f->t >= 1 && f->n == 0) {
			fire_free(f);
		} else {
			busy = true;
		}
	}
	return busy;
}

static bool active(struct wz_server *s) {
	return !wl_list_empty(&fires);
}

static void stop_all(struct wz_server *s) {
	struct fire *f, *tmp;
	wl_list_for_each_safe(f, tmp, &fires, link) {
		fire_free(f);
	}
}

static void configure(struct wz_server *s) {
	if (!fx_on(s, &fx)) {
		stop_all(s);
	}
}

static struct wz_effect fx = {
	.name = "burn",
	.label = "Burn",
	.description = "Closed windows go up in flames",
	.category = "Animation",
	.default_on = false,
	.order = 19,
	.options = options,
	.configure = configure,
	.finish = stop_all,
	.tick = tick,
	.active = active,
	.paint_workspace = paint_workspace,
	.window_event = window_event,
};
WZ_EFFECT(fx)
