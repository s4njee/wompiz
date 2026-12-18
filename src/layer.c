/*
 * Layer shell: panels, docks, wallpapers and overlays, and the usable area
 * they leave for windows.
 */
#define _POSIX_C_SOURCE 200809L
#include <stdlib.h>
#include "wompiz.h"

/* ---------------------------------------------------------------- hit test */

struct wz_layer *layer_at(struct wz_server *s, int layer, double lx, double ly,
		struct wlr_surface **surface, double *sx, double *sy) {
	struct wz_output *o;
	wl_list_for_each(o, &s->outputs, link) {
		struct wz_layer *l;
		wl_list_for_each(l, &o->layers[layer], link) {
			if (!l->mapped) {
				continue;
			}
			*surface = wlr_layer_surface_v1_surface_at(l->ls, lx - l->x, ly - l->y,
				sx, sy);
			if (*surface) {
				return l;
			}
		}
	}
	return NULL;
}

/* ------------------------------------------------------------ layer shell */

void arrange_layers(struct wz_output *o) {
	struct wlr_box full = o->box, usable = o->box;
	/* exclusive surfaces first so they shrink the usable area */
	for (int pass = 0; pass < 2; pass++) {
		for (int i = 3; i >= 0; i--) {
			struct wz_layer *l;
			wl_list_for_each(l, &o->layers[i], link) {
				struct wlr_layer_surface_v1 *ls = l->ls;
				if (!ls->initialized) {
					continue;
				}
				struct wlr_layer_surface_v1_state *st = &ls->current;
				bool exclusive = st->exclusive_zone > 0;
				if (exclusive != (pass == 0)) {
					continue;
				}
				struct wlr_box b = st->exclusive_zone == -1 ? full : usable;
				uint32_t a = st->anchor;
				int w = st->desired_width, h = st->desired_height;
				const uint32_t lr = ZWLR_LAYER_SURFACE_V1_ANCHOR_LEFT |
					ZWLR_LAYER_SURFACE_V1_ANCHOR_RIGHT;
				const uint32_t tb = ZWLR_LAYER_SURFACE_V1_ANCHOR_TOP |
					ZWLR_LAYER_SURFACE_V1_ANCHOR_BOTTOM;
				if (w == 0 && (a & lr) == lr) {
					w = b.width - st->margin.left - st->margin.right;
				}
				if (h == 0 && (a & tb) == tb) {
					h = b.height - st->margin.top - st->margin.bottom;
				}
				int x, y;
				if ((a & lr) == lr || !(a & lr)) {
					x = b.x + (b.width - w) / 2;
				} else if (a & ZWLR_LAYER_SURFACE_V1_ANCHOR_LEFT) {
					x = b.x + st->margin.left;
				} else {
					x = b.x + b.width - w - st->margin.right;
				}
				if ((a & tb) == tb || !(a & tb)) {
					y = b.y + (b.height - h) / 2;
				} else if (a & ZWLR_LAYER_SURFACE_V1_ANCHOR_TOP) {
					y = b.y + st->margin.top;
				} else {
					y = b.y + b.height - h - st->margin.bottom;
				}
				l->x = x;
				l->y = y;
				if (w > 0 && h > 0 && ((uint32_t)w != st->actual_width ||
						(uint32_t)h != st->actual_height || !ls->configured)) {
					wlr_layer_surface_v1_configure(ls, w, h);
				} else if (!ls->configured) {
					wlr_layer_surface_v1_configure(ls, w, h);
				}
				if (exclusive && l->mapped) {
					int z = st->exclusive_zone;
					switch (wlr_layer_surface_v1_get_exclusive_edge(ls)) {
					case WLR_EDGE_TOP:
						usable.y += z + st->margin.top;
						usable.height -= z + st->margin.top;
						break;
					case WLR_EDGE_BOTTOM:
						usable.height -= z + st->margin.bottom;
						break;
					case WLR_EDGE_LEFT:
						usable.x += z + st->margin.left;
						usable.width -= z + st->margin.left;
						break;
					case WLR_EDGE_RIGHT:
						usable.width -= z + st->margin.right;
						break;
					default:
						break;
					}
				}
			}
		}
	}
	bool changed = !wlr_box_equal(&usable, &o->usable);
	o->usable = usable;
	if (changed) {
		views_fit_outputs(o->server);
	}
	server_damage(o->server); /* layer surfaces may have moved */
}

static void layer_map(struct wl_listener *listener, void *data) {
	struct wz_layer *l = wl_container_of(listener, l, map);
	l->mapped = true;
	if (l->output) {
		arrange_layers(l->output);
	}
	if (l->ls->current.keyboard_interactive ==
			ZWLR_LAYER_SURFACE_V1_KEYBOARD_INTERACTIVITY_EXCLUSIVE ||
			(l->ls->current.keyboard_interactive &&
			l->ls->current.layer >= ZWLR_LAYER_SHELL_V1_LAYER_TOP)) {
		l->server->focused_layer = l;
		keyboard_enter(l->server, l->ls->surface);
	}
	server_damage(l->server);
}

static void layer_unmap(struct wl_listener *listener, void *data) {
	struct wz_layer *l = wl_container_of(listener, l, unmap);
	l->mapped = false;
	if (l->output) {
		arrange_layers(l->output);
	}
	if (l->server->focused_layer == l) {
		l->server->focused_layer = NULL;
		focus_top(l->server);
	}
	server_damage(l->server);
}

static void layer_commit(struct wl_listener *listener, void *data) {
	struct wz_layer *l = wl_container_of(listener, l, commit);
	if (!l->output) {
		return;
	}
	struct wlr_layer_surface_v1 *ls = l->ls;
	if (ls->initial_commit || ls->current.committed) {
		/* move to the right layer list if the layer changed */
		wl_list_remove(&l->link);
		wl_list_insert(&l->output->layers[ls->current.layer], &l->link);
		arrange_layers(l->output);
	}
}

static void layer_destroy(struct wl_listener *listener, void *data) {
	struct wz_layer *l = wl_container_of(listener, l, destroy);
	if (l->server->focused_layer == l) {
		l->server->focused_layer = NULL;
	}
	wl_list_remove(&l->link);
	wl_list_remove(&l->map.link);
	wl_list_remove(&l->unmap.link);
	wl_list_remove(&l->commit.link);
	wl_list_remove(&l->destroy.link);
	wl_list_remove(&l->new_popup.link);
	if (l->output) {
		arrange_layers(l->output);
	}
	free(l);
}

static void layer_new_popup(struct wl_listener *listener, void *data) {
	struct wz_layer *l = wl_container_of(listener, l, new_popup);
	struct wlr_xdg_popup *popup = data;
	popup->base->data = NULL;
	track_popup(popup);
	(void)l;
}

void server_new_layer_surface(struct wl_listener *listener, void *data) {
	struct wz_server *s = wl_container_of(listener, s, new_layer_surface);
	struct wlr_layer_surface_v1 *ls = data;
	if (!ls->output) {
		struct wz_output *o = output_at(s, s->cursor->x, s->cursor->y);
		if (!o) {
			wlr_layer_surface_v1_destroy(ls);
			return;
		}
		ls->output = o->wlr_output;
	}
	struct wz_layer *l = calloc(1, sizeof(*l));
	l->server = s;
	l->ls = ls;
	l->output = ls->output->data;
	ls->data = l;
	wl_list_insert(&l->output->layers[ls->pending.layer], &l->link);

	l->map.notify = layer_map;
	wl_signal_add(&ls->surface->events.map, &l->map);
	l->unmap.notify = layer_unmap;
	wl_signal_add(&ls->surface->events.unmap, &l->unmap);
	l->commit.notify = layer_commit;
	wl_signal_add(&ls->surface->events.commit, &l->commit);
	l->destroy.notify = layer_destroy;
	wl_signal_add(&ls->events.destroy, &l->destroy);
	l->new_popup.notify = layer_new_popup;
	wl_signal_add(&ls->events.new_popup, &l->new_popup);
}
