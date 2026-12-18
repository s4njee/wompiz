/*
 * The frame: what each output shows. wompiz does not use the wlroots scene
 * graph; it draws every surface itself with GLES2 (gl.c), so effects
 * (src/effects/) can bend windows, put workspaces on a cube and so on.
 *
 * Each window is drawn through a stack of effect transforms (struct
 * wz_window_paint): effects in hook order fade, scale and deform it, and
 * hit testing undoes the same stack, so clicks land where windows show.
 * An effect can also take over a whole output (cube, expo): every
 * workspace is then drawn into a texture first ("faces").
 */
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <EGL/egl.h>
#include <GLES2/gl2.h>
#include <GLES2/gl2ext.h>
#include <wlr/render/gles2.h>
#include <wlr/render/pass.h>
#include <wlr/types/wlr_buffer.h>
#include <wlr/types/wlr_gamma_control_v1.h>
#include <wlr/types/wlr_presentation_time.h>
#include <wlr/types/wlr_session_lock_v1.h>
#include <wlr/types/wlr_tearing_control_v1.h>
#include <wlr/util/log.h>
#include <wlr/util/region.h>
#include <wlr/util/transform.h>
#include "wompiz.h"

/* GL_EXT_disjoint_timer_query, for the HUD and "stats" */
static struct {
	bool have_timer;
	PFNGLGENQUERIESEXTPROC GenQueries;
	PFNGLBEGINQUERYEXTPROC BeginQuery;
	PFNGLENDQUERYEXTPROC EndQuery;
	PFNGLGETQUERYOBJECTUIVEXTPROC GetQueryObjectuiv;
	PFNGLGETQUERYOBJECTUI64VEXTPROC GetQueryObjectui64v;
} tq;

bool render_init(struct wz_server *server) {
	if (!wlr_renderer_is_gles2(server->renderer)) {
		wlr_log(WLR_ERROR, "wompiz needs the GLES2 renderer (WLR_RENDERER=gles2)");
		return false;
	}
	if (wlr_gles2_renderer_check_ext(server->renderer, "GL_EXT_disjoint_timer_query")) {
		tq.GenQueries = (void *)eglGetProcAddress("glGenQueriesEXT");
		tq.BeginQuery = (void *)eglGetProcAddress("glBeginQueryEXT");
		tq.EndQuery = (void *)eglGetProcAddress("glEndQueryEXT");
		tq.GetQueryObjectuiv = (void *)eglGetProcAddress("glGetQueryObjectuivEXT");
		tq.GetQueryObjectui64v = (void *)eglGetProcAddress("glGetQueryObjectui64vEXT");
		tq.have_timer = tq.GenQueries && tq.BeginQuery && tq.EndQuery &&
			tq.GetQueryObjectuiv && tq.GetQueryObjectui64v;
	}
	if (!tq.have_timer) {
		wlr_log(WLR_INFO, "no GPU timer queries: the HUD shows CPU times only");
	}
	return true;
}

/* ------------------------------------------------------------ surfaces */

struct surf_ctx {
	const float *mvp;
	struct wz_deform d;
	float alpha, dim;
};

static void draw_surface_iter(struct wlr_surface *surface, int sx, int sy, void *data) {
	struct surf_ctx *ctx = data;
	struct wlr_texture *tex = wlr_surface_get_texture(surface);
	if (!tex) {
		return;
	}
	struct wz_output *o = gl_current_output();
	if (o) {
		wlr_presentation_surface_textured_on_output(surface, o->wlr_output);
	}
	struct wlr_fbox src;
	wlr_surface_get_buffer_source_box(surface, &src);
	gl_draw_texture(tex, ctx->mvp, &ctx->d, sx, sy, surface->current.width,
		surface->current.height, &src, ctx->alpha, ctx->dim);
}

/* --------------------------------------------------------------- windows */

struct wlr_box view_frame_box(struct wz_view *v) {
	struct wlr_box geo = view_local_geo(v);
	struct wz_deco_ext ext = view_deco_ext(v);
	return (struct wlr_box){ geo.x - ext.left, geo.y - ext.top,
		geo.width + ext.left + ext.right, geo.height + ext.top + ext.bottom };
}

void view_paint_state(const struct wz_paint_ctx *pc, struct wz_view *v,
		struct wz_window_paint *wp) {
	struct wlr_surface *surface = view_surface(v);
	double w = surface ? surface->current.width : 0;
	double h = surface ? surface->current.height : 0;
	*wp = (struct wz_window_paint){
		.visible = v->mapped && !v->minimized,
		.alpha = v->opacity,
		.dim = 1,
		.m = { 1, 0, 0, 1, 0, 0 },
		.deform = { .x = v->x, .y = v->y, .w = w, .h = h },
	};
	effects_paint_window(pc, v, wp);
}

/* proj, then the window's affine transform */
static void paint_mvp(mat4 out, const mat4 proj, const struct wz_window_paint *wp) {
	mat4 a;
	m_ident(a);
	a[0] = wp->m[0];
	a[1] = wp->m[1];
	a[4] = wp->m[2];
	a[5] = wp->m[3];
	a[12] = wp->m[4];
	a[13] = wp->m[5];
	m_mul(out, proj, a);
}

void render_window(const struct wz_paint_ctx *pc, struct wz_view *v,
		const mat4 proj) {
	struct wz_server *s = pc->server;
	struct wlr_surface *surface = view_surface(v);
	if (!surface || surface->current.width <= 0 || surface->current.height <= 0) {
		return;
	}
	struct wz_window_paint wp;
	view_paint_state(pc, v, &wp);
	if (!wp.visible || wp.alpha <= 0) {
		return;
	}
	mat4 mvp;
	paint_mvp(mvp, proj, &wp);
	struct wlr_box geo = view_local_geo(v);
	struct wz_deco_ext ext = view_deco_ext(v);
	struct wlr_box frame = view_frame_box(v);
	const struct wz_deform *d = &wp.deform;
	float alpha = wp.alpha, dim = wp.dim;
	gl_set_color_matrix(wp.color);

	for (int i = 0; i < effects_count(); i++) {
		struct wz_effect *fx = effect_at(i);
		if (fx->paint_window_under && fx_on(s, fx)) {
			fx->paint_window_under(pc, v, &wp, mvp, frame);
		}
	}
	if (ext.top && v->deco_tex) {
		gl_draw_texture(v->deco_tex, mvp, d, frame.x, frame.y, frame.width, ext.top,
			NULL, alpha, dim);
		struct wlr_texture *px = s->deco_px[focused_view(s) == v];
		if (px && ext.left) {
			gl_draw_texture(px, mvp, d, frame.x, geo.y, ext.left,
				geo.height + ext.bottom, NULL, alpha, dim);
			gl_draw_texture(px, mvp, d, geo.x + geo.width, geo.y, ext.right,
				geo.height + ext.bottom, NULL, alpha, dim);
			gl_draw_texture(px, mvp, d, geo.x, geo.y + geo.height, geo.width,
				ext.bottom, NULL, alpha, dim);
		}
	}
	struct surf_ctx ctx = { .mvp = mvp, .d = *d, .alpha = alpha, .dim = dim };
	view_for_each_surface(v, draw_surface_iter, &ctx);
	gl_set_color_matrix(NULL);
	for (int i = 0; i < effects_count(); i++) {
		struct wz_effect *fx = effect_at(i);
		if (fx->paint_window_over && fx_on(s, fx)) {
			fx->paint_window_over(pc, v, &wp, mvp, frame);
		}
	}
}

/* Undoes the paint stack: the affine transform, then the deformation. */
bool view_unpaint(struct wz_server *s, struct wz_view *v, double lx, double ly,
		double *wx, double *wy) {
	struct wz_paint_ctx pc = { .server = s, .output = output_at(s, lx, ly),
		.ws = s->ws, .live = true };
	struct wz_window_paint wp;
	view_paint_state(&pc, v, &wp);
	if (!wp.visible || wp.alpha <= 0) {
		return false;
	}
	const double *m = wp.m;
	double det = m[0] * m[3] - m[1] * m[2];
	if (fabs(det) < 1e-9) {
		return false;
	}
	double px = lx - m[4], py = ly - m[5];
	double x = (m[3] * px - m[2] * py) / det;
	double y = (-m[1] * px + m[0] * py) / det;
	double ox, oy;
	if (!deform_invert(&wp.deform, x, y, &ox, &oy)) {
		return false;
	}
	*wx = v->x + ox;
	*wy = v->y + oy;
	return true;
}

struct wz_view *view_at_painted(struct wz_server *s, double lx, double ly) {
	struct wz_view *v;
	wl_list_for_each(v, &s->views, link) {
		double wx, wy;
		if (!v->mapped || v->ws != s->ws || !view_unpaint(s, v, lx, ly, &wx, &wy)) {
			continue;
		}
		struct wlr_box f = view_frame_box(v);
		f.x += v->x;
		f.y += v->y;
		if (wlr_box_contains_point(&f, wx, wy)) {
			return v;
		}
	}
	return NULL;
}

/* ------------------------------------------------------------ workspaces */

static void render_layer(struct wz_output *o, int layer, const mat4 proj) {
	struct wz_layer *l;
	wl_list_for_each_reverse(l, &o->layers[layer], link) {
		if (!l->mapped) {
			continue;
		}
		for (int i = 0; i < effects_count(); i++) {
			struct wz_effect *fx = effect_at(i);
			if (fx->paint_layer_under && fx_on(o->server, fx)) {
				fx->paint_layer_under(o, l, proj);
			}
		}
		struct surf_ctx ctx = { .mvp = proj, .d = { .x = l->x, .y = l->y },
			.alpha = 1, .dim = 1 };
		wlr_layer_surface_v1_for_each_surface(l->ls, draw_surface_iter, &ctx);
	}
}

void render_workspace(struct wz_output *o, int ws, const mat4 proj, bool live) {
	render_workspace_ex(o, ws, proj, live, true);
}

void render_workspace_ex(struct wz_output *o, int ws, const mat4 proj, bool live,
		bool windows) {
	struct wz_server *s = o->server;
	struct wz_paint_ctx pc = { .server = s, .output = o, .ws = ws, .live = live };
	wallpaper_draw(s, proj, ws % MAX_WS, o->box.x, o->box.y, o->box.width,
		o->box.height, 1);
	render_layer(o, ZWLR_LAYER_SHELL_V1_LAYER_BACKGROUND, proj);
	render_layer(o, ZWLR_LAYER_SHELL_V1_LAYER_BOTTOM, proj);

	struct wz_view *top = NULL;
	struct wz_view *v;
	wl_list_for_each_reverse(v, &s->views, link) {
		if (v->mapped && v->ws == ws && windows) {
			render_window(&pc, v, proj);
			if (!v->minimized) {
				top = v;
			}
		}
	}
	for (int i = 0; i < effects_count(); i++) {
		struct wz_effect *fx = effect_at(i);
		if (fx->paint_workspace && fx_on(s, fx)) {
			fx->paint_workspace(&pc, proj, WZ_STAGE_ABOVE_WINDOWS);
		}
	}
	if (!top || !top->fullscreen) {
		render_layer(o, ZWLR_LAYER_SHELL_V1_LAYER_TOP, proj);
	}
	struct wz_unmanaged *u;
	wl_list_for_each_reverse(u, &s->unmanaged, link) {
		if (u->mapped && u->ws == ws && u->xw->surface) {
			struct surf_ctx ctx = { .mvp = proj,
				.d = { .x = u->xw->x, .y = u->xw->y }, .alpha = 1, .dim = 1 };
			wlr_surface_for_each_surface(u->xw->surface, draw_surface_iter, &ctx);
		}
	}
	render_layer(o, ZWLR_LAYER_SHELL_V1_LAYER_OVERLAY, proj);
}

/* ------------------------------------------------------- offscreen faces */

static void ensure_fbos(struct wz_output *o, int w, int h, int n) {
	if (o->fbo_w == w && o->fbo_h == h && o->fbo_n == n && o->ws_fbo[0]) {
		return;
	}
	render_output_cleanup(o);
	glGenTextures(n, o->ws_tex);
	glGenFramebuffers(n, o->ws_fbo);
	for (int i = 0; i < n; i++) {
		glBindTexture(GL_TEXTURE_2D, o->ws_tex[i]);
		glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, w, h, 0, GL_RGBA,
			GL_UNSIGNED_BYTE, NULL);
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
		glBindFramebuffer(GL_FRAMEBUFFER, o->ws_fbo[i]);
		glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0,
			GL_TEXTURE_2D, o->ws_tex[i], 0);
	}
	glBindTexture(GL_TEXTURE_2D, 0);
	o->fbo_w = w;
	o->fbo_h = h;
	o->fbo_n = n;
}

void render_output_cleanup(struct wz_output *o) {
	if (o->ws_fbo[0]) {
		glDeleteFramebuffers(o->fbo_n, o->ws_fbo);
		glDeleteTextures(o->fbo_n, o->ws_tex);
	}
	memset(o->ws_fbo, 0, sizeof(o->ws_fbo));
	memset(o->ws_tex, 0, sizeof(o->ws_tex));
	o->fbo_w = o->fbo_h = o->fbo_n = 0;
	if (o->post_fbo[0]) {
		glDeleteFramebuffers(2, o->post_fbo);
		glDeleteTextures(2, o->post_tex);
	}
	memset(o->post_fbo, 0, sizeof(o->post_fbo));
	memset(o->post_tex, 0, sizeof(o->post_tex));
	o->post_w = o->post_h = 0;
}

/* Two buffer-sized targets for post-processing effects to pass the frame
 * between. */
static void ensure_post(struct wz_output *o, int w, int h) {
	if (o->post_fbo[0] && o->post_w == w && o->post_h == h) {
		return;
	}
	if (o->post_fbo[0]) {
		glDeleteFramebuffers(2, o->post_fbo);
		glDeleteTextures(2, o->post_tex);
	}
	glGenTextures(2, o->post_tex);
	glGenFramebuffers(2, o->post_fbo);
	for (int i = 0; i < 2; i++) {
		glBindTexture(GL_TEXTURE_2D, o->post_tex[i]);
		glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, w, h, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
		glBindFramebuffer(GL_FRAMEBUFFER, o->post_fbo[i]);
		glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D,
			o->post_tex[i], 0);
	}
	glBindTexture(GL_TEXTURE_2D, 0);
	o->post_w = w;
	o->post_h = h;
}

/* Each workspace is drawn upright (no output transform) into a texture
 * the size of the output as the user sees it. At reduced size (res < 1)
 * a face fills the texture's top-left part: o->face_res of it. */
static void render_faces(struct wz_output *o, GLint target_fb, int pw, int ph,
		float res) {
	int tw, th;
	wlr_output_transformed_resolution(o->wlr_output, &tw, &th);
	int n = o->server->num_ws;
	ensure_fbos(o, tw, th, n);
	mat4 proj;
	m_ortho_box(proj, &o->box);
	int vw = (int)ceilf(tw * res), vh = (int)ceilf(th * res);
	for (int i = 0; i < n && !(o->face_flags & WZ_FACES_NONE); i++) {
		glBindFramebuffer(GL_FRAMEBUFFER, o->ws_fbo[i]);
		glViewport(0, 0, vw, vh);
		glClearColor(0, 0, 0, 1);
		glClear(GL_COLOR_BUFFER_BIT);
		render_workspace_ex(o, i, proj, false,
			!(o->face_flags & WZ_FACES_NO_WINDOWS));
	}
	glBindFramebuffer(GL_FRAMEBUFFER, target_fb);
	glViewport(0, 0, pw, ph);
}

/* ---------------------------------------------------------------- output */

static void frame_done_iter(struct wlr_surface *surface, int sx, int sy, void *data) {
	wlr_surface_send_frame_done(surface, data);
}

static void send_frame_done(struct wz_output *o, bool all_ws) {
	struct wz_server *s = o->server;
	struct timespec now;
	clock_gettime(CLOCK_MONOTONIC, &now);
	if (o->lock_surface) {
		wlr_surface_for_each_surface(o->lock_surface->surface, frame_done_iter, &now);
	}
	struct wz_view *v;
	wl_list_for_each(v, &s->views, link) {
		if (v->mapped && (all_ws || v->ws == s->ws)) {
			view_for_each_surface(v, frame_done_iter, &now);
		}
	}
	struct wz_unmanaged *u;
	wl_list_for_each(u, &s->unmanaged, link) {
		if (u->mapped && u->xw->surface) {
			wlr_surface_for_each_surface(u->xw->surface, frame_done_iter, &now);
		}
	}
	for (int i = 0; i < 4; i++) {
		struct wz_layer *l;
		wl_list_for_each(l, &o->layers[i], link) {
			if (l->mapped) {
				wlr_layer_surface_v1_for_each_surface(l->ls, frame_done_iter, &now);
			}
		}
	}
}

/* While locked only the lock surface is drawn. Without a lock client (it
 * crashed) the screen stays red so nothing behind it can be seen. */
static void render_locked(struct wz_output *o) {
	mat4 proj;
	gl_output_proj(proj, o);
	struct wlr_session_lock_surface_v1 *ls = o->lock_surface;
	if (ls && ls->surface->mapped) {
		struct surf_ctx ctx = { .mvp = proj, .d = { .x = o->box.x, .y = o->box.y },
			.alpha = 1, .dim = 1 };
		wlr_surface_for_each_surface(ls->surface, draw_surface_iter, &ctx);
	} else if (!o->server->lock) {
		gl_draw_color_rect(proj, o->box.x, o->box.y, o->box.width, o->box.height,
			0.45, 0.02, 0.02, 1);
	}
}

/* Lets a fullscreen game ask for tearing (async page flips). */
static void maybe_tear(struct wz_output *o, struct wlr_output_state *state) {
	struct wz_server *s = o->server;
	struct wz_view *top = top_view(s);
	if (!top || !top->fullscreen || s->locked) {
		return;
	}
	struct wlr_box g = view_geo(top);
	if (!wlr_box_contains_point(&o->box, g.x + g.width / 2.0, g.y + g.height / 2.0)) {
		return;
	}
	if (wlr_tearing_control_manager_v1_surface_hint_from_surface(s->tearing,
			view_surface(top)) == WP_TEARING_CONTROL_V1_PRESENTATION_HINT_ASYNC) {
		state->tearing_page_flip = true;
		if (!wlr_output_test_state(o->wlr_output, state)) {
			state->tearing_page_flip = false;
		}
	}
}

bool render_gpu_timing(void) {
	return tq.have_timer;
}

bool render_is_plain(struct wz_server *s) {
	return !s->locked && !effects_any_active(s);
}

void render_frame_done(struct wz_output *o) {
	send_frame_done(o, !render_is_plain(o->server));
}

double ms_since(const struct timespec *t0) {
	struct timespec now;
	clock_gettime(CLOCK_MONOTONIC, &now);
	return (now.tv_sec - t0->tv_sec) * 1e3 + (now.tv_nsec - t0->tv_nsec) / 1e6;
}

/* The topmost window that shows on output o, if it is fullscreen there. */
bool view_on_output_fullscreen(struct wz_output *o, struct wz_view **out) {
	struct wz_server *s = o->server;
	struct wz_view *v;
	wl_list_for_each(v, &s->views, link) {
		if (!v->mapped || v->ws != s->ws || v->minimized) {
			continue;
		}
		struct wlr_box g = view_geo(v);
		struct wlr_box hit;
		if (!wlr_box_intersection(&hit, &g, &o->box)) {
			continue;
		}
		bool fs = v->fullscreen && wlr_box_contains_point(&o->box,
			g.x + g.width / 2.0, g.y + g.height / 2.0);
		if (fs && out) {
			*out = v;
		}
		return fs;
	}
	return false;
}

/* --------------------------------------------------------- direct scan-out
 * A fullscreen window whose buffer is exactly the output's can be shown
 * as it is: no copy, no compositing, and games get the lowest latency. */
static bool try_scanout(struct wz_output *o, struct wlr_output_state *state,
		bool overlay) {
	struct wz_server *s = o->server;
	struct wlr_output *wo = o->wlr_output;
	struct wz_view *v = NULL;
	if (!s->cfg.direct_scanout || !render_is_plain(s) || s->animating || overlay ||
			!view_on_output_fullscreen(o, &v)) {
		return false;
	}
	struct wlr_surface *surface = view_surface(v);
	if (!surface || !surface->buffer) {
		return false;
	}
	/* drawn as it is: no effect moves, bends or fades it */
	struct wz_paint_ctx pc = { .server = s, .output = o, .ws = s->ws, .live = true };
	struct wz_window_paint wp;
	view_paint_state(&pc, v, &wp);
	if (!wp.visible || wp.alpha < 1 || wp.dim < 1 || !wz_paint_is_identity(&wp)) {
		return false;
	}
	/* nothing else may show on top: subsurfaces, popups, X11 menus,
	 * overlay layers (closing windows make the effects active) */
	if (!wl_list_empty(&surface->current.subsurfaces_above) ||
			!wl_list_empty(&surface->current.subsurfaces_below) ||
			(v->xdg && !wl_list_empty(&v->xdg->base->popups))) {
		return false;
	}
	struct wz_layer *l;
	wl_list_for_each(l, &o->layers[ZWLR_LAYER_SHELL_V1_LAYER_OVERLAY], link) {
		if (l->mapped) {
			return false;
		}
	}
	struct wz_unmanaged *u;
	wl_list_for_each(u, &s->unmanaged, link) {
		if (u->mapped && u->ws == s->ws) {
			return false;
		}
	}
	/* the buffer must be the output, pixel for pixel */
	struct wlr_buffer *buf = &surface->buffer->base;
	struct wlr_fbox src;
	wlr_surface_get_buffer_source_box(surface, &src);
	if (buf->width != wo->width || buf->height != wo->height ||
			surface->current.transform != wo->transform ||
			src.x != 0 || src.y != 0 || src.width != buf->width ||
			src.height != buf->height ||
			surface->current.width != o->box.width ||
			surface->current.height != o->box.height ||
			v->x != o->box.x || v->y != o->box.y) {
		return false;
	}
	if (!wlr_output_is_direct_scanout_allowed(wo)) {
		return false;
	}
	struct wlr_output_state test;
	wlr_output_state_init(&test);
	wlr_output_state_copy(&test, state);
	wlr_output_state_set_buffer(&test, buf);
	bool ok = wlr_output_test_state(wo, &test);
	wlr_output_state_finish(&test);
	if (!ok) {
		return false;
	}
	wlr_output_state_set_buffer(state, buf);
	wlr_presentation_surface_scanned_out_on_output(surface, wo);
	return true;
}

/* ------------------------------------------------------------ GPU timing */

static void gpu_query_begin(struct wz_output *o, int section) {
	if (tq.have_timer && o->gpu_query[0][0]) {
		tq.BeginQuery(GL_TIME_ELAPSED_EXT, o->gpu_query[o->gpu_query_slot][section]);
	}
}

static void gpu_query_end(void) {
	if (tq.have_timer) {
		tq.EndQuery(GL_TIME_ELAPSED_EXT);
	}
}

/* Reads the queries of a frame a few frames back (they are done by now,
 * and reading them doesn't stall), then reuses its slot. */
static bool gpu_queries_start(struct wz_output *o) {
	if (!tq.have_timer) {
		return false;
	}
	if (!o->gpu_query[0][0]) {
		for (int i = 0; i < 4; i++) {
			tq.GenQueries(2, o->gpu_query[i]);
		}
	}
	o->gpu_query_slot = (o->gpu_query_slot + 1) % 4;
	int slot = o->gpu_query_slot;
	if (o->gpu_query_used[slot]) {
		GLuint avail = 0;
		tq.GetQueryObjectuiv(o->gpu_query[slot][1], GL_QUERY_RESULT_AVAILABLE_EXT, &avail);
		GLint disjoint = 0;
		glGetIntegerv(GL_GPU_DISJOINT_EXT, &disjoint);
		if (avail && !disjoint) {
			GLuint64 faces = 0, compose = 0;
			if (o->gpu_query_used[slot] > 1) {
				tq.GetQueryObjectui64v(o->gpu_query[slot][0], GL_QUERY_RESULT_EXT, &faces);
			}
			tq.GetQueryObjectui64v(o->gpu_query[slot][1], GL_QUERY_RESULT_EXT, &compose);
			o->stats.gpu_faces_ms = faces / 1e6;
			o->stats.gpu_ms = (faces + compose) / 1e6;
		} else if (!avail) {
			return false; /* still busy: skip timing this frame */
		}
	}
	return true;
}

static void paint_overlays(struct wz_output *o) {
	for (int i = 0; i < effects_count(); i++) {
		struct wz_effect *fx = effect_at(i);
		if (fx->paint_overlay && fx_on(o->server, fx)) {
			fx->paint_overlay(o);
		}
	}
}

void render_finish(struct wz_server *s) {
	/* outputs outlive the renderer at shutdown: effects free their
	 * textures now */
	struct wz_output *o;
	wl_list_for_each(o, &s->outputs, link) {
		effects_output_destroy(o);
	}
}

void output_add_damage(struct wz_output *o, struct wlr_box box) {
	struct wlr_output *wo = o->wlr_output;
	pixman_region32_t r;
	pixman_region32_init_rect(&r, box.x - o->box.x, box.y - o->box.y, box.width,
		box.height);
	wlr_region_scale(&r, &r, wo->scale);
	int tw, th;
	wlr_output_transformed_resolution(wo, &tw, &th);
	wlr_region_transform(&r, &r, wlr_output_transform_invert(wo->transform), tw, th);
	wlr_damage_ring_add(&o->damage_ring, &r);
	pixman_region32_fini(&r);
}

static void record_stats(struct wz_output *o, const char *mode, double damage,
		const struct timespec *t0, bool counted) {
	struct wz_frame_stats *st = &o->stats;
	st->mode = mode;
	st->damage = damage;
	st->cpu_ms = ms_since(t0);
	if (!counted) {
		return; /* an overlay refresh, not a real frame */
	}
	st->frames++;
	st->hist_cpu[st->hist_pos] = st->cpu_ms;
	st->hist_gpu[st->hist_pos] = st->gpu_ms;
	st->hist_pos = (st->hist_pos + 1) % HUD_HISTORY;
	clock_gettime(CLOCK_MONOTONIC, &st->frame_times[st->ft_pos]);
	st->ft_pos = (st->ft_pos + 1) % HUD_HISTORY;
}

/* The parts of the buffer to redraw, as scissor rectangles. Few rects
 * are drawn one by one; many are merged into their bounding box. */
static int damage_rects(const pixman_region32_t *damage, pixman_box32_t *out, int max) {
	int n;
	const pixman_box32_t *rects = pixman_region32_rectangles(damage, &n);
	if (n > max) {
		out[0] = *pixman_region32_extents(damage);
		return 1;
	}
	memcpy(out, rects, n * sizeof(*rects));
	return n;
}

void render_output(struct wz_output *o) {
	struct wz_server *s = o->server;
	struct wlr_output *wo = o->wlr_output;
	struct timespec t0;
	clock_gettime(CLOCK_MONOTONIC, &t0);
	/* a frame with real changes, not only an overlay refresh */
	bool counted = pixman_region32_not_empty(&o->damage_ring.current) ||
		wo->needs_frame || s->animating;
	o->force_frame = false;

	struct wlr_output_state state;
	wlr_output_state_init(&state);
	struct wlr_gamma_control_v1 *gamma = NULL;
	if (o->gamma_dirty) {
		gamma = wlr_gamma_control_manager_v1_get_control(s->gamma, wo);
		wlr_gamma_control_v1_apply(gamma, &state);
	}
	bool locked = s->locked;
	bool plain = render_is_plain(s);
	/* an effect that draws the whole output (cube, expo) */
	float key[4] = { 0 };
	struct wz_effect *painter = locked ? NULL : effects_output_painter(o, key);
	/* effects that change the whole finished frame (water, colour filters) */
	struct wz_effect *posts[WZ_MAX_EFFECTS];
	int npost = 0;
	for (int i = 0; i < effects_count() && !locked; i++) {
		struct wz_effect *fx = effect_at(i);
		if (fx->post && fx->paint_post && fx_on(s, fx) && fx->post(o)) {
			posts[npost++] = fx;
		}
	}
	output_update_vrr(o, &state);

	/* effects make their textures now: not possible inside a render pass */
	deco_prepare(s);
	struct timespec h0;
	clock_gettime(CLOCK_MONOTONIC, &h0);
	bool overlay = false;
	for (int i = 0; i < effects_count(); i++) {
		struct wz_effect *fx = effect_at(i);
		if (fx->prepare_output && fx_on(s, fx)) {
			overlay |= fx->prepare_output(o);
		}
	}
	double overlay_ms = ms_since(&h0); /* overlays (the HUD) don't count */

	if (!painter && !npost && try_scanout(o, &state, overlay)) {
		bool ok = wlr_output_commit_state(wo, &state);
		wlr_output_state_finish(&state);
		if (ok) {
			o->scanned_out = true;
			o->stats.scanouts++;
			record_stats(o, "scan-out", 0, &t0, counted);
			if (o->gamma_dirty) {
				o->gamma_dirty = false;
			}
			send_frame_done(o, false);
			return;
		}
		/* the commit failed after all: composite */
		wlr_output_state_init(&state);
		if (o->gamma_dirty && gamma) {
			wlr_gamma_control_v1_apply(gamma, &state);
		}
		o->vrr_on = !o->vrr_on; /* not committed: try again */
		output_update_vrr(o, &state);
	}
	if (o->scanned_out) {
		/* our buffers haven't seen what the client drew meanwhile */
		o->scanned_out = false;
		wlr_damage_ring_add_whole(&o->damage_ring);
	}
	if (!plain || s->animating || npost) {
		wlr_damage_ring_add_whole(&o->damage_ring);
	}

	/* faces: half size while the view moves, then full */
	float face_res = 1;
	if (painter) {
		if (memcmp(key, o->face_key, sizeof(key))) {
			memcpy(o->face_key, key, sizeof(key));
			o->face_moved = t0;
		}
		if (s->cfg.lowres_faces && ms_since(&o->face_moved) < 150) {
			face_res = 0.5;
		}
	}
	o->face_res = face_res;

	struct wlr_render_pass *pass = wlr_output_begin_render_pass(wo, &state, NULL);
	if (!pass) {
		wlr_output_state_finish(&state);
		return;
	}
	/* what changed since this buffer was last drawn */
	pixman_region32_t frame_damage, damage;
	pixman_region32_init(&frame_damage);
	pixman_region32_init(&damage);
	pixman_region32_copy(&frame_damage, &o->damage_ring.current);
	wlr_damage_ring_rotate_buffer(&o->damage_ring, state.buffer, &damage);
	pixman_region32_intersect_rect(&damage, &damage, 0, 0, wo->width, wo->height);
	pixman_region32_intersect_rect(&frame_damage, &frame_damage, 0, 0, wo->width,
		wo->height);
	double area = 0;
	int nrects;
	const pixman_box32_t *all = pixman_region32_rectangles(&damage, &nrects);
	for (int i = 0; i < nrects; i++) {
		area += (double)(all[i].x2 - all[i].x1) * (all[i].y2 - all[i].y1);
	}
	double share = area / ((double)wo->width * wo->height);
	bool whole = share > 0.999;

	gl_begin_output(o);
	if (gl_ready()) {
		GLint fb = 0;
		glGetIntegerv(GL_FRAMEBUFFER_BINDING, &fb);
		int pw = wo->width, ph = wo->height;
		bool timing = gpu_queries_start(o);
		glViewport(0, 0, pw, ph);
		glDisable(GL_SCISSOR_TEST);
		glDisable(GL_DEPTH_TEST);
		glDisable(GL_CULL_FACE);
		glEnable(GL_BLEND);
		glBlendFunc(GL_ONE, GL_ONE_MINUS_SRC_ALPHA);
		glBindBuffer(GL_ARRAY_BUFFER, 0);
		glClearColor(0, 0, 0, 1);
		/* with post-processing, the frame goes into a texture first */
		GLint draw_fb = fb;
		if (npost) {
			ensure_post(o, pw, ph);
			draw_fb = o->post_fbo[0];
			glBindFramebuffer(GL_FRAMEBUFFER, draw_fb);
		}

		if (locked) {
			if (timing) {
				gpu_query_begin(o, 1);
			}
			glClear(GL_COLOR_BUFFER_BIT);
			render_locked(o);
			paint_overlays(o);
		} else if (painter) {
			if (timing) {
				gpu_query_begin(o, 0);
			}
			render_faces(o, draw_fb, pw, ph, face_res);
			if (timing) {
				gpu_query_end();
				gpu_query_begin(o, 1);
			}
			glClear(GL_COLOR_BUFFER_BIT);
			painter->paint_output(o);
			if (!npost) {
				paint_overlays(o);
			}
		} else if (pixman_region32_not_empty(&damage)) {
			if (timing) {
				gpu_query_begin(o, 1);
			}
			mat4 proj;
			gl_output_proj(proj, o);
			for (int i = 0; i < effects_count(); i++) {
				struct wz_effect *fx = effect_at(i);
				if (fx->output_transform && fx_on(s, fx)) {
					fx->output_transform(o, proj);
				}
			}
			/* buffer rows are stored top first and drawn that way (see
			 * gl.c), so buffer coordinates are scissor coordinates as
			 * they are */
			pixman_box32_t rects[4];
			int n = whole ? 0 : damage_rects(&damage, rects, 4);
			if (n) {
				glEnable(GL_SCISSOR_TEST);
			}
			for (int i = 0; i < (n ? n : 1); i++) {
				if (n) {
					glScissor(rects[i].x1, rects[i].y1, rects[i].x2 - rects[i].x1,
						rects[i].y2 - rects[i].y1);
				}
				glClear(GL_COLOR_BUFFER_BIT);
				render_workspace(o, s->ws, proj, true);
				if (!npost) {
					paint_overlays(o);
				}
			}
			glDisable(GL_SCISSOR_TEST);
		} else {
			timing = false; /* nothing drawn */
		}
		/* each post effect draws the frame so far into the next target,
		 * the last one onto the output */
		for (int i = 0; i < npost; i++) {
			GLint dst = i == npost - 1 ? fb : (GLint)o->post_fbo[(i + 1) % 2];
			glBindFramebuffer(GL_FRAMEBUFFER, dst);
			glViewport(0, 0, pw, ph);
			glDisable(GL_SCISSOR_TEST);
			glClear(GL_COLOR_BUFFER_BIT);
			posts[i]->paint_post(o, o->post_tex[i % 2]);
			if (i == npost - 1) {
				paint_overlays(o);
			}
		}
		if (timing) {
			gpu_query_end();
			o->gpu_query_used[o->gpu_query_slot] = painter ? 2 : 1;
		} else {
			o->gpu_query_used[o->gpu_query_slot] = 0;
		}

		glBindFramebuffer(GL_FRAMEBUFFER, fb);
		glUseProgram(0);
		glActiveTexture(GL_TEXTURE0);
		glBindTexture(GL_TEXTURE_2D, 0);
		glBindBuffer(GL_ARRAY_BUFFER, 0);
		glViewport(0, 0, pw, ph);
	}
	gl_end_output();

	wlr_output_add_software_cursors_to_render_pass(wo, pass, &damage);
	if (!wlr_render_pass_submit(pass)) {
		pixman_region32_fini(&frame_damage);
		pixman_region32_fini(&damage);
		wlr_output_state_finish(&state);
		return;
	}
	wlr_output_state_set_damage(&state, &frame_damage);
	if (!locked && !painter) {
		maybe_tear(o, &state);
	}
	bool ok = wlr_output_commit_state(wo, &state);
	wlr_output_state_finish(&state);
	if (o->gamma_dirty) {
		o->gamma_dirty = false;
		if (!ok && gamma) {
			wlr_gamma_control_v1_send_failed_and_destroy(gamma);
		}
	}
	if (ok && locked) {
		session_lock_output_rendered(o);
	}
	if (!ok) {
		wlr_damage_ring_add_whole(&o->damage_ring);
	}
	const char *mode = locked ? "locked" : painter ? painter->name :
		whole ? "full" : "partial";
	if (!whole && plain && counted) {
		o->stats.partial++;
	}
	record_stats(o, mode, share, &t0, counted);
	o->stats.cpu_ms -= overlay_ms;
	if (counted) {
		int last = (o->stats.hist_pos + HUD_HISTORY - 1) % HUD_HISTORY;
		o->stats.hist_cpu[last] = o->stats.cpu_ms;
	}
	pixman_region32_fini(&frame_damage);
	pixman_region32_fini(&damage);
	send_frame_done(o, painter != NULL);
	if (face_res < 1) {
		/* draw the faces sharp once the view stops */
		wlr_damage_ring_add_whole(&o->damage_ring);
		wlr_output_schedule_frame(wo);
	}
}
