/*
 * The desktop cube: workspaces are the faces of a prism that turns when
 * you switch (Super+Left/Right, Ctrl+Alt+drag, a three-finger swipe) and
 * zooms out while it turns, over a reflection on an imaginary floor.
 *
 * Where the prism points is workspace state (s->cube_angle, in the core);
 * this effect animates it and draws it. Without it, switches are instant.
 */
#include <math.h>
#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "../wompiz.h"

enum {
	OPT_REFLECTION, OPT_REFLECTION_ALPHA, OPT_ZOOM, OPT_SHAPE, OPT_INSIDE, OPT_CAP_IMAGE,
	OPT_WINDOWS_3D, OPT_LIFT, OPT_AUTO_ROTATE, OPT_AUTO_SPEED,
};
static const char *const shapes[] = { "cube", "cylinder", "sphere", NULL };
enum { SHAPE_CUBE, SHAPE_CYLINDER, SHAPE_SPHERE };
static const struct wz_option options[] = {
	[OPT_REFLECTION] = { "reflection", "Reflection",
		"Mirror the cube on the floor while it turns", WZ_OPT_BOOL, "yes" },
	[OPT_REFLECTION_ALPHA] = { "reflection_opacity", "Reflection opacity", NULL,
		WZ_OPT_FLOAT, "0.22", 0, 1 },
	[OPT_ZOOM] = { "zoom", "Zoom out", "How far the camera backs off while turning",
		WZ_OPT_FLOAT, "1.63", 0, 5 },
	[OPT_SHAPE] = { "shape", "Shape", "While it turns, the cube can round into a "
		"cylinder or a sphere", WZ_OPT_CHOICE, "cube", .choices = shapes },
	[OPT_INSIDE] = { "inside", "View from inside",
		"Turn the cube around you instead of in front of you", WZ_OPT_BOOL, "no" },
	[OPT_CAP_IMAGE] = { "cap_image", "Cap image",
		"An image on the top and bottom of the cube (empty: the aurora)",
		WZ_OPT_STRING, "" },
	[OPT_WINDOWS_3D] = { "windows_3d", "3D windows", "Lift windows off the faces "
		"while the cube turns, higher the nearer the top of the stack", WZ_OPT_BOOL,
		"no" },
	[OPT_LIFT] = { "lift", "Lift", "Pixels between stacked windows (3D windows)",
		WZ_OPT_FLOAT, "40", 0, 300 },
	[OPT_AUTO_ROTATE] = { "auto_rotate", "Rotate when idle", "Seconds without input "
		"before the cube starts turning on its own (0: never)", WZ_OPT_INT, "0", 0,
		3600 },
	[OPT_AUTO_SPEED] = { "auto_rotate_speed", "Idle rotation speed",
		"Degrees per second", WZ_OPT_FLOAT, "15", 1, 180 },
	{ 0 },
};

static struct wz_effect fx;

static double zoom; /* 0 = flat face, 1 = fully zoomed out */
static bool spinning; /* auto-rotating while idle */
static struct timespec spin_since;
static struct wl_event_source *idle_timer;
static struct wlr_texture *cap_tex;
static char *cap_path;
static bool reflecting; /* drawing the reflection: windows fade too */

static bool turning(struct wz_server *s) {
	return zoom > 0 || spinning || s->cube_held || s->cube_pitch != 0 ||
		s->cube_angle != s->cube_angle_target;
}

/* The cube is a prism with one face per workspace: an N-gon seen from
 * above. Faces are W wide, so the N-gon's apothem is (W/2) / tan(pi/N);
 * for 4 workspaces that is W/2, an actual cube. */
static void prism_size(int n, float W, float *apothem, float *radius) {
	*apothem = (W / 2) / tanf(M_PI / n);
	*radius = (W / 2) / sinf(M_PI / n);
}

/* What is drawn: n faces, each a grid of points, bent from the prism
 * towards the shape by `bend` (0..1). Points are in cube space, y up. */
#define GX 16
#define GY 12
struct body {
	int n, nx, ny, shape;
	float W, H, a, R;
	float bend;
	bool inside;
	float pts[MAX_WS][(GX + 1) * (GY + 1)][3];
};

static void body_point(const struct body *b, int face, float s, float t, float out[3]) {
	float th = face * 2 * M_PI / b->n, cs = cosf(th), sn = sinf(th);
	/* the prism: a flat face at distance a */
	float x = (s - 0.5f) * b->W, y = (0.5f - t) * b->H, z = b->a;
	if (b->shape != SHAPE_CUBE && b->bend > 0) {
		float rc = b->n * b->W / (2 * M_PI); /* same circumference */
		float phi = (s - 0.5f) * 2 * M_PI / b->n;
		float r = rc, sy = y;
		if (b->shape == SHAPE_SPHERE) {
			float psi = fmaxf(-1.45f, fminf(1.45f, (0.5f - t) * b->H / rc));
			r = rc * cosf(psi);
			sy = rc * sinf(psi);
		}
		x = lerp(x, r * sinf(phi), b->bend);
		z = lerp(z, r * cosf(phi), b->bend);
		y = lerp(y, sy, b->bend);
	}
	out[0] = x * cs + z * sn;
	out[1] = y;
	out[2] = -x * sn + z * cs;
	if (b->inside) {
		out[2] = -out[2]; /* mirrored, so faces read right from within */
	}
}

static void body_build(struct body *b, struct wz_output *o, float bend) {
	struct wz_server *s = o->server;
	b->n = s->num_ws;
	b->W = o->box.width;
	b->H = o->box.height;
	prism_size(b->n, b->W, &b->a, &b->R);
	b->shape = SHAPE_CUBE;
	const char *sh = fx_opt(s, &fx, OPT_SHAPE)->s;
	if (sh && !strcmp(sh, "cylinder")) {
		b->shape = SHAPE_CYLINDER;
	} else if (sh && !strcmp(sh, "sphere")) {
		b->shape = SHAPE_SPHERE;
	}
	b->bend = bend;
	b->inside = fx_bool(s, &fx, OPT_INSIDE);
	b->nx = b->shape == SHAPE_CUBE || bend <= 0 ? 1 : GX;
	b->ny = b->shape == SHAPE_SPHERE && bend > 0 ? GY : 1;
	for (int f = 0; f < b->n; f++) {
		for (int j = 0; j <= b->ny; j++) {
			for (int i = 0; i <= b->nx; i++) {
				body_point(b, f, (float)i / b->nx, (float)j / b->ny,
					b->pts[f][j * (b->nx + 1) + i]);
			}
		}
	}
}

static void sub3(const float a[3], const float b[3], float out[3]) {
	out[0] = a[0] - b[0];
	out[1] = a[1] - b[1];
	out[2] = a[2] - b[2];
}

static void cross3(const float a[3], const float b[3], float out[3]) {
	out[0] = a[1] * b[2] - a[2] * b[1];
	out[1] = a[2] * b[0] - a[0] * b[2];
	out[2] = a[0] * b[1] - a[1] * b[0];
}

/* How squarely a patch at ctr with normal nrm (cube space) faces the
 * camera; <= 0: turned away. The cube is convex (and from inside, every
 * line of sight meets one face), so drawing only patches that face the
 * camera is exactly right without sorting or depth. */
static float facing(const mat4 view, const float ctr[3], const float nrm[3]) {
	float vc[3], nv[3], oz[3], zero[3] = { 0 };
	m_transform_pt(view, ctr, vc);
	m_transform_pt(view, nrm, nv);
	m_transform_pt(view, zero, oz);
	float n3[3] = { nv[0] - oz[0], nv[1] - oz[1], nv[2] - oz[2] };
	float nl = sqrtf(n3[0] * n3[0] + n3[1] * n3[1] + n3[2] * n3[2]);
	float len = sqrtf(vc[0] * vc[0] + vc[1] * vc[1] + vc[2] * vc[2]);
	return -(n3[0] * vc[0] + n3[1] * vc[1] + n3[2] * vc[2]) / fmaxf(len * nl, 1e-6f);
}

static struct gl_tex_progs prog_cap = GL_TEX_PROGS(
	"uniform float u_alpha;\n"
	"uniform float u_dim;\n"
	"void main() {\n"
	"  vec4 c = tex(v_uv);\n"
	"  gl_FragColor = vec4(c.rgb * u_dim, c.a) * u_alpha;\n"
	"}\n", NULL);

static void draw_cap_tri(const struct body *b, const mat4 mvp, const float p0[3],
		const float p1[3], const float ctr[3], float alpha) {
	if (cap_tex) {
		struct gl_prog *p = gl_bind_tex_progs(&prog_cap, cap_tex, mvp);
		if (!p) {
			return;
		}
		glUniform1f(p->alpha, alpha);
		glUniform1f(p->dim, 1);
		float v[15];
		const float *q[3] = { p0, p1, ctr };
		for (int k = 0; k < 3; k++) {
			memcpy(v + k * 5, q[k], sizeof(float) * 3);
			v[k * 5 + 3] = q[k][0] / (2 * b->R) + 0.5f;
			v[k * 5 + 4] = q[k][2] / (2 * b->R) + 0.5f;
		}
		gl_draw_tris(p, 3, v);
	} else {
		float c[4][3];
		memcpy(c[0], p0, sizeof(c[0]));
		memcpy(c[1], p1, sizeof(c[1]));
		memcpy(c[2], ctr, sizeof(c[2]));
		memcpy(c[3], ctr, sizeof(c[3]));
		wallpaper_draw_aurora_quad(mvp, WALL_SPACE, c, 3.0f, alpha);
	}
}

static bool lift_windows(struct wz_server *s, const struct body *b) {
	return fx_bool(s, &fx, OPT_WINDOWS_3D) && !b->inside && b->nx == 1 && b->ny == 1;
}

/* Workspace ws's windows over its face, each lifted off the face by its
 * place in the stack. */
static void draw_face_windows(struct wz_output *o, const struct body *b, int ws,
		const mat4 mvp) {
	struct wz_server *s = o->server;
	const float *tl = b->pts[ws][0], *tr = b->pts[ws][1], *bl = b->pts[ws][2];
	float ex[3], ey[3], nz[3];
	sub3(tr, tl, ex);
	sub3(bl, tl, ey);
	cross3(ey, ex, nz);
	float nl = sqrtf(nz[0] * nz[0] + nz[1] * nz[1] + nz[2] * nz[2]);
	double lift = fx_num(s, &fx, OPT_LIFT);
	struct wz_paint_ctx pc = { .server = s, .output = o, .ws = ws, .live = false };
	int k = 0;
	struct wz_view *v;
	wl_list_for_each_reverse(v, &s->views, link) {
		if (!v->mapped || v->ws != ws || v->minimized) {
			continue;
		}
		k++;
		mat4 m;
		m_ident(m);
		for (int i = 0; i < 3; i++) {
			m[i] = ex[i] / b->W;
			m[4 + i] = ey[i] / b->H;
			m[8 + i] = nz[i] / nl;
			m[12 + i] = tl[i] - m[i] * o->box.x - m[4 + i] * o->box.y +
				m[8 + i] * lift * k;
		}
		mat4 wm;
		m_mul(wm, mvp, m);
		render_window(&pc, v, wm);
	}
}

static void draw_cube_body(struct wz_output *o, const struct body *b, const mat4 proj,
		const mat4 view, float alpha) {
	mat4 mvp;
	m_mul(mvp, proj, view);
	bool windows = lift_windows(o->server, b);
	int nxp = b->nx + 1;
	for (int f = 0; f < b->n; f++) {
		const float(*pts)[3] = b->pts[f];
		/* the sides: column by column, each lit by how it faces us */
		bool any = false;
		for (int c = 0; c < b->nx; c++) {
			int jm = b->ny / 2;
			float ctr[3], du[3], dv[3], nrm[3];
			for (int k = 0; k < 3; k++) {
				ctr[k] = (pts[jm * nxp + c][k] + pts[jm * nxp + c + 1][k] +
					pts[(jm + 1) * nxp + c][k] + pts[(jm + 1) * nxp + c + 1][k]) / 4;
			}
			sub3(pts[jm * nxp + c + 1], pts[jm * nxp + c], du);
			sub3(pts[(jm + 1) * nxp + c], pts[jm * nxp + c], dv);
			cross3(dv, du, nrm);
			float fc = facing(view, ctr, nrm);
			if (fc <= 0) {
				continue;
			}
			any = true;
			struct gl_prog *p = gl_bind_gl_texture(o->ws_tex[f], mvp, alpha,
				0.4f + 0.6f * fc);
			if (p) {
				gl_draw_grid(p, b->nx, b->ny, &pts[0][0], o->face_res, o->face_res, c,
					c + 1);
			}
		}
		if (any && windows) {
			draw_face_windows(o, b, f, mvp);
		}
		/* the caps: a triangle from each column's top and bottom edge to the
		 * middle of the cap */
		for (int cap = 0; cap < 2; cap++) {
			int row = cap ? b->ny : 0;
			float y = 0;
			for (int i = 0; i < nxp; i++) {
				y += pts[row * nxp + i][1] / nxp;
			}
			const float ctr[3] = { 0, y, 0 };
			float nrm[3] = { 0, cap ? -1.0f : 1.0f, 0 };
			if (b->inside) {
				nrm[1] = -nrm[1];
			}
			if (facing(view, ctr, nrm) <= 0) {
				continue;
			}
			for (int i = 0; i < b->nx; i++) {
				draw_cap_tri(b, mvp, pts[row * nxp + i], pts[row * nxp + i + 1], ctr,
					alpha * (0.4f + 0.6f * fmaxf(0, facing(view, ctr, nrm))));
			}
		}
	}
}

static void paint_output(struct wz_output *o) {
	struct wz_server *s = o->server;
	double z = ease(zoom);
	static struct body b;
	body_build(&b, o, z);
	const float fovy = 45;
	float d0 = (b.H / 2) / tanf(fovy * M_PI / 360);

	mat4 flat_bg;
	gl_output_proj(flat_bg, o);
	wallpaper_draw(s, flat_bg, WALL_SPACE, o->box.x, o->box.y, o->box.width,
		o->box.height, 1);

	mat4 proj, flip, view;
	m_ident(view);
	if (b.inside) {
		/* from the middle: a field of view that makes the front face fill
		 * the screen at rest, widening while it turns */
		float fov = 2 * atanf((b.H / 2) / b.a) * 180 / M_PI;
		fov = fminf(150, fov + z * 18 * fx_num(s, &fx, OPT_ZOOM));
		m_perspective(proj, fov, b.W / b.H, 1, 4 * b.R + 4 * b.W);
		m_rot_x(view, s->cube_pitch);
		m_rot_y(view, s->cube_angle);
	} else {
		/* the front face exactly fills the screen at rest; zoom out far
		 * enough to see the whole prism while it turns */
		float dist = b.a + d0 + z * b.R * fx_num(s, &fx, OPT_ZOOM);
		m_perspective(proj, fovy, b.W / b.H, 10, dist + 2 * b.R + 4 * b.W);
		m_translate(view, 0, 0, -dist);
		m_rot_x(view, s->cube_pitch + 12 * z);
		m_rot_y(view, -s->cube_angle);
	}
	m_ident(flip);
	flip[5] = -1; /* world y-up -> our y-down framebuffer */
	m_mul(proj, flip, proj);
	m_mul(proj, gl_output_transform(), proj);

	/* reflection on an imaginary floor */
	if (z > 0.01 && fx_bool(s, &fx, OPT_REFLECTION) && !b.inside) {
		mat4 refl;
		memcpy(refl, view, sizeof(mat4));
		float gap = b.H * 0.06f;
		m_translate(refl, 0, -b.H - 2 * gap, 0);
		m_scale(refl, 1, -1, 1);
		reflecting = true;
		draw_cube_body(o, &b, proj, refl, fx_num(s, &fx, OPT_REFLECTION_ALPHA) * z);
		reflecting = false;
	}
	draw_cube_body(o, &b, proj, view, 1);
}

/* 3D windows in the reflection fade like it */
static void paint_window(const struct wz_paint_ctx *pc, struct wz_view *v,
		struct wz_window_paint *wp) {
	if (reflecting && !pc->live) {
		wp->alpha *= fx_num(pc->server, &fx, OPT_REFLECTION_ALPHA) * ease(zoom);
	}
}

static bool faces(struct wz_output *o, float key[4]) {
	struct wz_server *s = o->server;
	if (effects_ws_animator(s) != &fx) {
		return false; /* another effect (the wall) animates switches */
	}
	key[0] = s->cube_angle;
	key[1] = zoom;
	key[2] = s->cube_pitch;
	if (!turning(s)) {
		return false;
	}
	const char *sh = fx_opt(s, &fx, OPT_SHAPE)->s;
	if (fx_bool(s, &fx, OPT_WINDOWS_3D) && !fx_bool(s, &fx, OPT_INSIDE) &&
			(!sh || !strcmp(sh, "cube"))) {
		o->face_flags |= WZ_FACES_NO_WINDOWS; /* drawn lifted, in 3D */
	}
	return true;
}

static bool tick(struct wz_server *s, double dt) {
	if (effects_ws_animator(s) != &fx) {
		zoom = 0;
		return false;
	}
	double sp = s->cfg.anim_speed;
	bool busy = false;
	if (spinning) {
		bool input = s->last_input.tv_sec > spin_since.tv_sec ||
			(s->last_input.tv_sec == spin_since.tv_sec &&
			 s->last_input.tv_nsec > spin_since.tv_nsec);
		if (input || s->locked || s->cube_held || s->overview) {
			/* back to the workspace we are on, the short way round */
			spinning = false;
			double step = ws_step(s), home = s->ws * step;
			s->cube_angle_target = home + 360 * round((s->cube_angle - home) / 360);
		} else {
			s->cube_angle += fx_num(s, &fx, OPT_AUTO_SPEED) * dt;
			s->cube_angle_target = s->cube_angle;
			busy = true;
		}
	}
	busy |= approach(&s->cube_angle, s->cube_angle_target, 7 * sp, dt, 0.05);
	busy |= approach(&s->cube_pitch, s->cube_pitch_target, 7 * sp, dt, 0.05);
	bool rotating = s->cube_held || spinning || s->cube_angle != s->cube_angle_target ||
		s->cube_pitch != 0;
	if (rotating && fabs(s->cube_angle - s->cube_angle_target) < 12 && !s->cube_held &&
			!spinning) {
		rotating = false; /* start zooming back in for the final stretch */
	}
	busy |= approach(&zoom, rotating ? 1 : 0, 6 * sp, dt, 0.002);
	if (!busy && !s->cube_held && !spinning) {
		double a = fmod(s->cube_angle_target, 360);
		if (a < 0) {
			a += 360;
		}
		s->cube_angle = s->cube_angle_target = a;
	}
	return busy;
}

static bool active(struct wz_server *s) {
	return effects_ws_animator(s) == &fx && turning(s);
}

/* Once a second: has the user been away long enough to start turning? */
static int idle_check(void *data) {
	struct wz_server *s = data;
	int after = (int)fx_num(s, &fx, OPT_AUTO_ROTATE);
	if (!fx_on(s, &fx) || after <= 0) {
		return 0;
	}
	if (!spinning && !s->locked && !s->idle_inhibited && !s->overview &&
			!s->cube_held && effects_ws_animator(s) == &fx &&
			ms_since(&s->last_input) >= after * 1000.0) {
		spinning = true;
		clock_gettime(CLOCK_MONOTONIC, &spin_since);
		server_damage(s);
	}
	wl_event_source_timer_update(idle_timer, 1000);
	return 0;
}

static void load_cap(struct wz_server *s) {
	const char *path = fx_opt(s, &fx, OPT_CAP_IMAGE)->s;
	char full[4096];
	if (path && path[0] == '~' && path[1] == '/' && getenv("HOME")) {
		snprintf(full, sizeof(full), "%s%s", getenv("HOME"), path + 1);
		path = full;
	}
	if (path && *path && cap_path && !strcmp(path, cap_path)) {
		return; /* already loaded */
	}
	if (cap_tex) {
		wlr_texture_destroy(cap_tex);
		cap_tex = NULL;
	}
	free(cap_path);
	cap_path = path && *path ? strdup(path) : NULL;
	if (cap_path && fx_on(s, &fx)) {
		cap_tex = wallpaper_load_image(s, cap_path);
	}
}

static void configure(struct wz_server *s) {
	if (!fx_on(s, &fx)) {
		/* switches are instant without the cube */
		s->cube_angle = s->cube_angle_target;
		s->cube_pitch = s->cube_pitch_target = 0;
		zoom = 0;
		spinning = false;
	}
	load_cap(s);
	if (idle_timer) {
		wl_event_source_timer_update(idle_timer,
			fx_on(s, &fx) && fx_num(s, &fx, OPT_AUTO_ROTATE) > 0 ? 1000 : 0);
	}
}

static void init(struct wz_server *s) {
	if (!s->last_input.tv_sec && !s->last_input.tv_nsec) {
		clock_gettime(CLOCK_MONOTONIC, &s->last_input);
	}
	idle_timer = wl_event_loop_add_timer(s->loop, idle_check, s);
	configure(s);
}

static void finish(struct wz_server *s) {
	if (idle_timer) {
		wl_event_source_remove(idle_timer);
		idle_timer = NULL;
	}
	if (cap_tex) {
		wlr_texture_destroy(cap_tex);
		cap_tex = NULL;
	}
	free(cap_path);
	cap_path = NULL;
}

static void workspace_changed(struct wz_server *s) {
	if (s->cube_angle == s->cube_angle_target && !s->cube_held) {
		zoom = 0; /* a jump (from expo): no cube */
	}
}

static const char *const actions[] = { "cube", NULL };

/* "cube ANGLE" holds the cube zoomed out at ANGLE degrees (tests,
 * screenshots); "cube release" lets go. */
static bool action(struct wz_server *s, const char *name, const char *arg) {
	if (!arg) {
		return false;
	}
	char *end;
	double angle = strtod(arg, &end);
	if (!strcmp(arg, "release")) {
		cube_drag_end(s);
	} else if (end == arg || *end) {
		return false; /* not an angle */
	} else {
		spinning = false;
		s->cube_held = true;
		s->cube_angle = s->cube_angle_target = angle;
		zoom = 1;
		server_damage(s);
	}
	return true;
}

static struct wz_effect fx = {
	.name = "cube",
	.label = "Desktop cube",
	.description = "Workspaces are the faces of a cube that turns when you switch",
	.category = "Workspaces",
	.default_on = true,
	.order = 50,
	.switches_workspaces = true,
	.options = options,
	.init = init,
	.finish = finish,
	.configure = configure,
	.tick = tick,
	.active = active,
	.faces = faces,
	.paint_output = paint_output,
	.paint_window = paint_window,
	.workspace_changed = workspace_changed,
	.actions = actions,
	.action = action,
};
WZ_EFFECT(fx)
