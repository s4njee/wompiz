/*
 * Damage: what needs redrawing, in layout coordinates, turned into each
 * output's buffer pixels. Client commits redraw only what they changed.
 */
#define _POSIX_C_SOURCE 200809L
#include <math.h>
#include <stdlib.h>
#include <wlr/util/region.h>
#include <wlr/util/transform.h>
#include "wompiz.h"

/* Redraws everything. */
void server_damage(struct wz_server *s) {
	struct wz_output *o;
	wl_list_for_each(o, &s->outputs, link) {
		wlr_damage_ring_add_whole(&o->damage_ring);
		wlr_output_schedule_frame(o->wlr_output);
	}
}

void server_schedule_frame(struct wz_server *s) {
	struct wz_output *o;
	wl_list_for_each(o, &s->outputs, link) {
		wlr_output_schedule_frame(o->wlr_output);
	}
}

/* Adds damage in layout coordinates to each output it touches, converted
 * to that output's buffer pixels. */
static void damage_layout_region(struct wz_server *s, const pixman_region32_t *layout) {
	struct wz_output *o;
	wl_list_for_each(o, &s->outputs, link) {
		struct wlr_output *wo = o->wlr_output;
		pixman_region32_t r;
		pixman_region32_init(&r);
		pixman_region32_intersect_rect(&r, layout, o->box.x, o->box.y,
			o->box.width, o->box.height);
		if (pixman_region32_not_empty(&r)) {
			pixman_region32_translate(&r, -o->box.x, -o->box.y);
			wlr_region_scale(&r, &r, wo->scale);
			int tw, th;
			wlr_output_transformed_resolution(wo, &tw, &th);
			wlr_region_transform(&r, &r, wlr_output_transform_invert(wo->transform),
				tw, th);
			wlr_damage_ring_add(&o->damage_ring, &r);
			wlr_output_schedule_frame(wo);
		}
		pixman_region32_fini(&r);
	}
}

void damage_layout_box(struct wz_server *s, const struct wlr_box *box) {
	pixman_region32_t r;
	pixman_region32_init_rect(&r, box->x, box->y, box->width, box->height);
	damage_layout_region(s, &r);
	pixman_region32_fini(&r);
}

struct find_surface {
	struct wlr_surface *target;
	int sx, sy;
	bool found;
};

static void find_surface_iter(struct wlr_surface *surface, int sx, int sy, void *data) {
	struct find_surface *f = data;
	if (surface == f->target) {
		f->sx = sx;
		f->sy = sy;
		f->found = true;
	}
}

/* Where a surface is drawn on the current workspace, in layout
 * coordinates. False if it isn't drawn. *view gets its window, if any. */
static bool surface_drawn_at(struct wz_server *s, struct wlr_surface *surface,
		double *x, double *y, struct wz_view **view) {
	struct find_surface f = { .target = surface };
	*view = NULL;
	struct wz_view *v;
	wl_list_for_each(v, &s->views, link) {
		if (v->mapped && v->ws == s->ws && !v->minimized) {
			view_for_each_surface(v, find_surface_iter, &f);
			if (f.found) {
				*view = v;
				*x = v->x + f.sx;
				*y = v->y + f.sy;
				return true;
			}
		}
	}
	struct wz_unmanaged *u;
	wl_list_for_each(u, &s->unmanaged, link) {
		if (u->mapped && u->ws == s->ws && u->xw->surface) {
			wlr_surface_for_each_surface(u->xw->surface, find_surface_iter, &f);
			if (f.found) {
				*x = u->xw->x + f.sx;
				*y = u->xw->y + f.sy;
				return true;
			}
		}
	}
	struct wz_output *o;
	wl_list_for_each(o, &s->outputs, link) {
		for (int i = 0; i < 4; i++) {
			struct wz_layer *l;
			wl_list_for_each(l, &o->layers[i], link) {
				if (l->mapped) {
					wlr_layer_surface_v1_for_each_surface(l->ls, find_surface_iter, &f);
					if (f.found) {
						*x = l->x + f.sx;
						*y = l->y + f.sy;
						return true;
					}
				}
			}
		}
	}
	return false;
}

void damage_surface_commit(struct wz_server *s, struct wlr_surface *surface) {
	if (!render_is_plain(s)) {
		server_damage(s); /* moving, scaled or on a cube face: redraw it all */
		return;
	}
	double x, y;
	struct wz_view *v;
	if (!surface_drawn_at(s, surface, &x, &y, &v)) {
		return; /* not on screen */
	}
	if (v && surface == view_surface(v)) {
		/* a new size moves the title bar, border and shadow too */
		if (surface->current.width != v->damage_w ||
				surface->current.height != v->damage_h) {
			v->damage_w = surface->current.width;
			v->damage_h = surface->current.height;
			server_damage(s);
			return;
		}
	}
	pixman_region32_t r;
	pixman_region32_init(&r);
	wlr_surface_get_effective_damage(surface, &r);
	/* positions can be fractional and textures are filtered: cover the
	 * pixels around it too */
	pixman_region32_translate(&r, (int)floor(x), (int)floor(y));
	wlr_region_expand(&r, &r, 2);
	damage_layout_region(s, &r);
	pixman_region32_fini(&r);
	/* frame callbacks are answered even when nothing visible changed */
	server_schedule_frame(s);
}

/* Any surface commit anywhere means something may need repainting. */
struct surface_watch {
	struct wz_server *server;
	struct wlr_surface *surface;
	struct wl_listener commit, destroy;
};

static void surface_watch_commit(struct wl_listener *listener, void *data) {
	struct surface_watch *w = wl_container_of(listener, w, commit);
	damage_surface_commit(w->server, w->surface);
}

static void surface_watch_destroy(struct wl_listener *listener, void *data) {
	struct surface_watch *w = wl_container_of(listener, w, destroy);
	wl_list_remove(&w->commit.link);
	wl_list_remove(&w->destroy.link);
	server_damage(w->server);
	free(w);
}

void server_new_surface(struct wl_listener *listener, void *data) {
	struct wz_server *s = wl_container_of(listener, s, new_surface);
	struct wlr_surface *surface = data;
	struct surface_watch *w = calloc(1, sizeof(*w));
	w->server = s;
	w->surface = surface;
	w->commit.notify = surface_watch_commit;
	wl_signal_add(&surface->events.commit, &w->commit);
	w->destroy.notify = surface_watch_destroy;
	wl_signal_add(&surface->events.destroy, &w->destroy);
}
