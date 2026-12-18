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

enum { OPT_REFLECTION, OPT_REFLECTION_ALPHA, OPT_ZOOM };
static const struct wz_option options[] = {
	[OPT_REFLECTION] = { "reflection", "Reflection",
		"Mirror the cube on the floor while it turns", WZ_OPT_BOOL, "yes" },
	[OPT_REFLECTION_ALPHA] = { "reflection_opacity", "Reflection opacity", NULL,
		WZ_OPT_FLOAT, "0.22", 0, 1 },
	[OPT_ZOOM] = { "zoom", "Zoom out", "How far the camera backs off while turning",
		WZ_OPT_FLOAT, "1.63", 0, 5 },
	{ 0 },
};

static struct wz_effect fx;

static double zoom; /* 0 = flat face, 1 = fully zoomed out */

static bool turning(struct wz_server *s) {
	return zoom > 0 || s->cube_held || s->cube_pitch != 0 ||
		s->cube_angle != s->cube_angle_target;
}

struct face {
	float c[4][3]; /* tl tr bl br in cube space */
	float n[3];
	int ws; /* -1 = cap */
	float depth;
};

static int face_cmp(const void *a, const void *b) {
	const struct face *fa = a, *fb = b;
	return fa->depth < fb->depth ? -1 : fa->depth > fb->depth;
}

/* The cube is a prism with one face per workspace: an N-gon seen from
 * above. Faces are W wide, so the N-gon's apothem is (W/2) / tan(pi/N);
 * for 4 workspaces that is W/2, an actual cube. */
static void prism_size(int n, float W, float *apothem, float *radius) {
	*apothem = (W / 2) / tanf(M_PI / n);
	*radius = (W / 2) / sinf(M_PI / n);
}

static void draw_cube_body(struct wz_output *o, const mat4 proj, const mat4 view,
		float alpha) {
	int n = o->server->num_ws;
	float W = o->box.width, H = o->box.height, a, R;
	prism_size(n, W, &a, &R);
	struct face faces[MAX_WS * 3];
	int nf = 0;
	for (int i = 0; i < n; i++) {
		/* face i is face 0 (facing +z) turned by i*360/n degrees around y */
		float ang = i * 2 * M_PI / n, cs = cosf(ang), sn = sinf(ang);
		float base[4][3] = { { -W / 2, H / 2, a }, { W / 2, H / 2, a },
			{ -W / 2, -H / 2, a }, { W / 2, -H / 2, a } };
		struct face *f = &faces[nf++];
		for (int k = 0; k < 4; k++) {
			f->c[k][0] = base[k][0] * cs + base[k][2] * sn;
			f->c[k][1] = base[k][1];
			f->c[k][2] = -base[k][0] * sn + base[k][2] * cs;
		}
		f->n[0] = sn;
		f->n[1] = 0;
		f->n[2] = cs;
		f->ws = i;
		/* the caps are N-gons: one triangle per face edge, drawn as a
		 * quad whose bottom edge collapses into the centre */
		for (int cap = 0; cap < 2; cap++) {
			int top = cap ? 2 : 0; /* corners on this cap's edge */
			struct face *t = &faces[nf++];
			memcpy(t->c[0], f->c[top], sizeof(t->c[0]));
			memcpy(t->c[1], f->c[top + 1], sizeof(t->c[1]));
			float y = cap ? -H / 2 : H / 2;
			const float ctr[3] = { 0, y, 0 };
			memcpy(t->c[2], ctr, sizeof(ctr));
			memcpy(t->c[3], ctr, sizeof(ctr));
			t->n[0] = 0;
			t->n[1] = cap ? -1 : 1;
			t->n[2] = 0;
			t->ws = -1;
		}
	}
	(void)R;
	for (int i = 0; i < nf; i++) {
		float ctr[3] = { 0 }, vc[3];
		for (int k = 0; k < 4; k++) {
			for (int j = 0; j < 3; j++) {
				ctr[j] += faces[i].c[k][j] / 4;
			}
		}
		m_transform_pt(view, ctr, vc);
		faces[i].depth = vc[2]; /* more negative = farther */
	}
	qsort(faces, nf, sizeof(faces[0]), face_cmp);

	mat4 mvp;
	m_mul(mvp, proj, view);
	for (int i = 0; i < nf; i++) {
		struct face *f = &faces[i];
		/* the cube is convex, so drawing only the faces that point at the
		 * camera is exactly right; light them by how squarely they do */
		float nv[3], zero[3] = { 0 }, oz[3], ctr[3] = { 0 }, vc[3];
		m_transform_pt(view, f->n, nv);
		m_transform_pt(view, zero, oz);
		for (int k = 0; k < 4; k++) {
			for (int j = 0; j < 3; j++) {
				ctr[j] += f->c[k][j] / 4;
			}
		}
		m_transform_pt(view, ctr, vc);
		float n3[3] = { nv[0] - oz[0], nv[1] - oz[1], nv[2] - oz[2] };
		float len = sqrtf(vc[0] * vc[0] + vc[1] * vc[1] + vc[2] * vc[2]);
		float facing = -(n3[0] * vc[0] + n3[1] * vc[1] + n3[2] * vc[2]) / fmaxf(len, 1);
		if (facing <= 0) {
			continue;
		}
		float dim = 0.4f + 0.6f * facing;
		if (f->ws >= 0) {
			gl_draw_gl_texture(o->ws_tex[f->ws], mvp, f->c, o->face_res, o->face_res,
				alpha, dim);
		} else {
			wallpaper_draw_aurora_quad(mvp, WALL_SPACE, f->c, 3.0f, alpha * dim);
		}
	}
}

static void paint_output(struct wz_output *o) {
	struct wz_server *s = o->server;
	float W = o->box.width, H = o->box.height, a, R;
	prism_size(s->num_ws, W, &a, &R);
	const float fovy = 45;
	float d0 = (H / 2) / tanf(fovy * M_PI / 360);
	double z = ease(zoom);
	/* the front face exactly fills the screen at rest; zoom out far enough
	 * to see the whole prism while it turns */
	float dist = a + d0 + z * R * fx_num(s, &fx, OPT_ZOOM);

	mat4 flat_bg;
	gl_output_proj(flat_bg, o);
	wallpaper_draw(s, flat_bg, WALL_SPACE, o->box.x, o->box.y, o->box.width,
		o->box.height, 1);

	mat4 proj, flip, view;
	m_perspective(proj, fovy, W / H, 10, dist + 2 * R + 4 * W);
	m_ident(flip);
	flip[5] = -1; /* world y-up -> our y-down framebuffer */
	m_mul(proj, flip, proj);
	m_mul(proj, gl_output_transform(), proj);

	m_ident(view);
	m_translate(view, 0, 0, -dist);
	m_rot_x(view, s->cube_pitch + 12 * z);
	m_rot_y(view, -s->cube_angle);

	/* reflection on an imaginary floor */
	if (z > 0.01 && fx_bool(s, &fx, OPT_REFLECTION)) {
		mat4 refl;
		memcpy(refl, view, sizeof(mat4));
		float gap = H * 0.06f;
		m_translate(refl, 0, -H - 2 * gap, 0);
		m_scale(refl, 1, -1, 1);
		draw_cube_body(o, proj, refl, fx_num(s, &fx, OPT_REFLECTION_ALPHA) * z);
	}
	draw_cube_body(o, proj, view, 1);
}

static bool faces(struct wz_output *o, float key[4]) {
	struct wz_server *s = o->server;
	key[0] = s->cube_angle;
	key[1] = zoom;
	key[2] = s->cube_pitch;
	return turning(s);
}

static bool tick(struct wz_server *s, double dt) {
	double sp = s->cfg.anim_speed;
	bool busy = false;
	busy |= approach(&s->cube_angle, s->cube_angle_target, 7 * sp, dt, 0.05);
	busy |= approach(&s->cube_pitch, s->cube_pitch_target, 7 * sp, dt, 0.05);
	bool rotating = s->cube_held || s->cube_angle != s->cube_angle_target ||
		s->cube_pitch != 0;
	if (rotating && fabs(s->cube_angle - s->cube_angle_target) < 12 && !s->cube_held) {
		rotating = false; /* start zooming back in for the final stretch */
	}
	busy |= approach(&zoom, rotating ? 1 : 0, 6 * sp, dt, 0.002);
	if (!busy && !s->cube_held) {
		double a = fmod(s->cube_angle_target, 360);
		if (a < 0) {
			a += 360;
		}
		s->cube_angle = s->cube_angle_target = a;
	}
	return busy;
}

static bool active(struct wz_server *s) {
	return turning(s);
}

static void configure(struct wz_server *s) {
	if (!fx_on(s, &fx)) {
		/* switches are instant without the cube */
		s->cube_angle = s->cube_angle_target;
		s->cube_pitch = s->cube_pitch_target = 0;
		zoom = 0;
	}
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
	if (!strcmp(arg, "release")) {
		cube_drag_end(s);
	} else {
		s->cube_held = true;
		s->cube_angle = s->cube_angle_target = atof(arg);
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
	.options = options,
	.configure = configure,
	.tick = tick,
	.active = active,
	.faces = faces,
	.paint_output = paint_output,
	.workspace_changed = workspace_changed,
	.actions = actions,
	.action = action,
};
WZ_EFFECT(fx)
