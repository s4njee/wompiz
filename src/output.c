/*
 * Outputs: creation from the config file, frame scheduling, hotplug,
 * wlr-output-management (wlr-randr, kanshi), wlr-output-power-management
 * (DPMS), and telling surfaces which outputs they are on and at what scale.
 */
#define _POSIX_C_SOURCE 200809L
#include <math.h>
#include <stdlib.h>
#include <string.h>
#include <wlr/backend/headless.h>
#include <wlr/backend/multi.h>
#include <wlr/types/wlr_foreign_toplevel_management_v1.h>
#include <wlr/types/wlr_fractional_scale_v1.h>
#include <wlr/types/wlr_output_management_v1.h>
#include <wlr/types/wlr_output_power_management_v1.h>
#include <wlr/types/wlr_ext_workspace_v1.h>
#include <wlr/util/log.h>
#include "wompiz.h"

static bool in_layout(struct wz_output *o) {
	return wlr_output_layout_get(o->server->output_layout, o->wlr_output) != NULL;
}

static void update_output_boxes(struct wz_server *s) {
	struct wz_output *o;
	wl_list_for_each(o, &s->outputs, link) {
		wlr_output_layout_get_box(s->output_layout, o->wlr_output, &o->box);
		arrange_layers(o);
	}
}

/* ---------------------------------------------------------------- frames */

static void output_frame(struct wl_listener *listener, void *data) {
	struct wz_output *o = wl_container_of(listener, o, frame);
	struct wz_server *s = o->server;

	struct timespec now;
	clock_gettime(CLOCK_MONOTONIC, &now);
	double dt = (now.tv_sec - s->last_tick.tv_sec) +
		(now.tv_nsec - s->last_tick.tv_nsec) / 1e9;
	if (dt > 0.0005) {
		bool was_animating = s->animating;
		s->animating = effects_tick(s, clampd(dt, 0, 0.05));
		if (was_animating && !s->animating) {
			server_damage(s); /* draw where the animation came to rest */
		}
		s->last_tick = now;
		output_update_surfaces(s);
		session_tick(s);
		ipc_frame_tick(s);
	}
	if (s->animating) {
		wlr_damage_ring_add_whole(&o->damage_ring);
	}
	/* needs_frame: wlroots wants a commit, e.g. for screencopy */
	if (!pixman_region32_not_empty(&o->damage_ring.current) &&
			!o->wlr_output->needs_frame && !o->hud_tick) {
		o->stats.skipped++;
		render_frame_done(o); /* answer frame callbacks all the same */
	} else {
		render_output(o);
	}
	if (s->animating) {
		wlr_output_schedule_frame(o->wlr_output);
	}
}

/* software cursors and backend-specific damage */
static void output_damage(struct wl_listener *listener, void *data) {
	struct wz_output *o = wl_container_of(listener, o, damage);
	const struct wlr_output_event_damage *e = data;
	wlr_damage_ring_add(&o->damage_ring, e->damage);
	wlr_output_schedule_frame(o->wlr_output);
}

/* wlroots wants a new frame committed (screencopy, backend logic) */
static void output_needs_frame(struct wl_listener *listener, void *data) {
	struct wz_output *o = wl_container_of(listener, o, needs_frame);
	wlr_output_schedule_frame(o->wlr_output);
}

/* adaptive_sync = fullscreen: variable refresh only while a fullscreen
 * window (a game, a video) covers the output. Goes into the frame's own
 * commit. */
void output_update_vrr(struct wz_output *o, struct wlr_output_state *state) {
	struct wz_output_cfg *oc = config_find_output(&o->server->cfg, o->wlr_output->name);
	if (!oc || oc->adaptive_sync != 2 || o->vrr_unsupported) {
		return;
	}
	bool want = view_on_output_fullscreen(o, NULL);
	if (want == o->vrr_on) {
		return;
	}
	struct wlr_output_state test;
	wlr_output_state_init(&test);
	wlr_output_state_set_adaptive_sync_enabled(&test, want);
	bool ok = wlr_output_test_state(o->wlr_output, &test);
	wlr_output_state_finish(&test);
	if (!ok) {
		o->vrr_unsupported = true;
		wlr_log(WLR_INFO, "output %s: adaptive sync not supported", o->wlr_output->name);
		return;
	}
	wlr_output_state_set_adaptive_sync_enabled(state, want);
	o->vrr_on = want;
	wlr_log(WLR_INFO, "output %s: adaptive sync %s", o->wlr_output->name,
		want ? "on (fullscreen window)" : "off");
}

static void output_request_state(struct wl_listener *listener, void *data) {
	struct wz_output *o = wl_container_of(listener, o, request_state);
	const struct wlr_output_event_request_state *e = data;
	wlr_output_commit_state(o->wlr_output, e->state);
	update_output_boxes(o->server);
	server_damage(o->server);
}

/* ---------------------------------------------------------------- hotplug */

static void close_layers(struct wz_output *o) {
	for (int i = 0; i < 4; i++) {
		struct wz_layer *l, *tmp;
		wl_list_for_each_safe(l, tmp, &o->layers[i], link) {
			l->output = NULL;
			wl_list_remove(&l->link);
			wl_list_init(&l->link);
			wlr_layer_surface_v1_destroy(l->ls);
		}
	}
}

/* Re-reads every output's box from the layout and moves windows along with
 * the output they were on: when an output moves, changes size or scale, or
 * is gone (then onto a remaining output), keeping their relative position.
 * gone/gone_box describe an output that is no longer in s->outputs. */
static void relayout(struct wz_server *s, struct wz_output *gone, struct wlr_box gone_box) {
	struct wz_view *v;
	wl_list_for_each(v, &s->views, link) {
		struct wlr_box g = view_geo(v);
		double cx = g.x + g.width / 2.0, cy = g.y + g.height / 2.0;
		v->fit_from = NULL;
		if (gone && wlr_box_contains_point(&gone_box, cx, cy)) {
			v->fit_from = gone;
			v->fit_old = gone_box;
		} else {
			struct wz_output *o;
			wl_list_for_each(o, &s->outputs, link) {
				if (!wlr_box_empty(&o->box) && wlr_box_contains_point(&o->box, cx, cy)) {
					v->fit_from = o;
					v->fit_old = o->box;
					break;
				}
			}
		}
		v->fit_cx = cx;
		v->fit_cy = cy;
	}
	update_output_boxes(s);

	struct wz_output *fallback = NULL, *o;
	wl_list_for_each(o, &s->outputs, link) {
		if (in_layout(o)) {
			fallback = o;
			break;
		}
	}
	wl_list_for_each(v, &s->views, link) {
		struct wz_output *to = v->fit_from;
		if (!to) {
			continue;
		}
		if (to == gone || !in_layout(to)) {
			to = fallback;
		}
		if (!to || wlr_box_equal(&to->box, &v->fit_old)) {
			continue;
		}
		struct wlr_box old = v->fit_old;
		double nx = to->box.x + (v->fit_cx - old.x) / old.width * to->box.width;
		double ny = to->box.y + (v->fit_cy - old.y) / old.height * to->box.height;
		struct wlr_box g = view_geo(v);
		view_evacuate(v, to, nx - (g.x + g.width / 2.0), ny - (g.y + g.height / 2.0));
		v->fit_from = NULL;
	}
	server_damage(s);
}

/* Takes an output out of the layout (disabled or unplugged). */
static void take_offline(struct wz_output *o) {
	struct wz_server *s = o->server;
	struct wlr_box old = o->box;
	close_layers(o);
	s->layout_busy = true;
	wlr_output_layout_remove(s->output_layout, o->wlr_output);
	s->layout_busy = false;
	o->box = (struct wlr_box){ 0 };
	relayout(s, o, old);
}

static void output_destroy(struct wl_listener *listener, void *data) {
	struct wz_output *o = wl_container_of(listener, o, destroy);
	struct wz_server *s = o->server;
	wl_list_remove(&o->link);
	take_offline(o);
	wl_list_remove(&o->frame.link);
	wl_list_remove(&o->request_state.link);
	wl_list_remove(&o->destroy.link);
	wl_list_remove(&o->damage.link);
	wl_list_remove(&o->needs_frame.link);
	wlr_damage_ring_finish(&o->damage_ring);
	if (o->hud_tex) {
		wlr_texture_destroy(o->hud_tex);
	}
	o->wlr_output->data = NULL;
	free(o);
	output_manager_schedule_update(s);
}

/* -------------------------------------------------------------- creation */

static struct wlr_output_mode *find_mode(struct wlr_output *wo,
		const struct wz_output_cfg *oc) {
	struct wlr_output_mode *m, *best = NULL;
	wl_list_for_each(m, &wo->modes, link) {
		if (m->width != oc->width || m->height != oc->height) {
			continue;
		}
		if (!best) {
			best = m;
		} else if (oc->refresh > 0) {
			if (fabs(m->refresh / 1000.0 - oc->refresh) <
					fabs(best->refresh / 1000.0 - oc->refresh)) {
				best = m;
			}
		} else if (m->refresh > best->refresh) {
			best = m;
		}
	}
	return best;
}

/* Fills st from the config. Returns false if the output should stay off. */
static bool state_from_config(struct wlr_output *wo, const struct wz_output_cfg *oc,
		struct wlr_output_state *st, bool use_mode) {
	if (oc && oc->enabled == 0) {
		wlr_output_state_set_enabled(st, false);
		return false;
	}
	wlr_output_state_set_enabled(st, true);
	bool mode_set = false;
	if (use_mode && oc && oc->width > 0) {
		struct wlr_output_mode *m = find_mode(wo, oc);
		if (m) {
			wlr_output_state_set_mode(st, m);
			mode_set = true;
		} else if (wl_list_empty(&wo->modes)) {
			wlr_output_state_set_custom_mode(st, oc->width, oc->height,
				lround(oc->refresh * 1000));
			mode_set = true;
		} else {
			wlr_log(WLR_ERROR, "%s has no %dx%d mode, using its preferred one",
				wo->name, oc->width, oc->height);
		}
	}
	if (!mode_set) {
		struct wlr_output_mode *m = wlr_output_preferred_mode(wo);
		if (m) {
			wlr_output_state_set_mode(st, m);
		}
	}
	if (oc && oc->scale > 0) {
		wlr_output_state_set_scale(st, oc->scale);
	}
	if (oc && oc->transform >= 0) {
		wlr_output_state_set_transform(st, oc->transform);
	}
	if (oc && oc->adaptive_sync >= 0) {
		/* "fullscreen" starts off: output_update_vrr turns it on */
		wlr_output_state_set_adaptive_sync_enabled(st, oc->adaptive_sync == 1);
	}
	return true;
}

static void server_new_output(struct wl_listener *listener, void *data) {
	struct wz_server *s = wl_container_of(listener, s, new_output);
	struct wlr_output *wo = data;
	wlr_output_init_render(wo, s->allocator, s->renderer);

	struct wz_output_cfg *oc = config_find_output(&s->cfg, wo->name);
	struct wlr_output_state st;
	wlr_output_state_init(&st);
	bool enable = state_from_config(wo, oc, &st, true);
	if (!wlr_output_commit_state(wo, &st) && enable) {
		wlr_log(WLR_ERROR, "%s: config rejected, falling back to defaults", wo->name);
		wlr_output_state_finish(&st);
		wlr_output_state_init(&st);
		state_from_config(wo, NULL, &st, false);
		wlr_output_commit_state(wo, &st);
	}
	wlr_output_state_finish(&st);

	struct wz_output *o = calloc(1, sizeof(*o));
	o->wlr_output = wo;
	o->server = s;
	wo->data = o;
	for (int i = 0; i < 4; i++) {
		wl_list_init(&o->layers[i]);
	}
	wlr_damage_ring_init(&o->damage_ring);
	o->stats.mode = "none";
	o->face_res = 1;
	o->frame.notify = output_frame;
	wl_signal_add(&wo->events.frame, &o->frame);
	o->request_state.notify = output_request_state;
	wl_signal_add(&wo->events.request_state, &o->request_state);
	o->destroy.notify = output_destroy;
	wl_signal_add(&wo->events.destroy, &o->destroy);
	o->damage.notify = output_damage;
	wl_signal_add(&wo->events.damage, &o->damage);
	o->needs_frame.notify = output_needs_frame;
	wl_signal_add(&wo->events.needs_frame, &o->needs_frame);
	wl_list_insert(s->outputs.prev, &o->link);

	if (enable) {
		if (oc && oc->has_position) {
			wlr_output_layout_add(s->output_layout, wo, oc->x, oc->y);
		} else {
			wlr_output_layout_add_auto(s->output_layout, wo);
		}
	}
	if (s->workspace_group) {
		wlr_ext_workspace_group_handle_v1_output_enter(s->workspace_group, wo);
	}
	update_output_boxes(s);
	wlr_log(WLR_INFO, "output %s: %dx%d scale %.2f transform %s at %d,%d%s",
		wo->name, wo->width, wo->height, wo->scale,
		output_transform_name(wo->transform), o->box.x, o->box.y,
		enable ? "" : " (disabled)");
	server_damage(s);
	output_manager_schedule_update(s);
}

static bool output_cfg_equal(const struct wz_output_cfg *a,
		const struct wz_output_cfg *b) {
	if (!a || !b) {
		return a == b;
	}
	return a->enabled == b->enabled && a->width == b->width &&
		a->height == b->height && a->refresh == b->refresh && a->scale == b->scale &&
		a->transform == b->transform && a->has_position == b->has_position &&
		(!a->has_position || (a->x == b->x && a->y == b->y)) &&
		a->adaptive_sync == b->adaptive_sync;
}

/* After a config reload: re-applies the settings of outputs whose section
 * changed. Outputs whose section did not change keep what wlr-randr or
 * kanshi did to them. */
void output_config_changed(struct wz_server *s, struct wz_config *old) {
	struct wz_output *o;
	wl_list_for_each(o, &s->outputs, link) {
		struct wlr_output *wo = o->wlr_output;
		struct wz_output_cfg *oc = config_find_output(&s->cfg, wo->name);
		if (output_cfg_equal(oc, config_find_output(old, wo->name))) {
			continue;
		}
		struct wlr_output_state st;
		wlr_output_state_init(&st);
		bool enable = state_from_config(wo, oc, &st, true);
		if (!wlr_output_commit_state(wo, &st) && enable) {
			wlr_log(WLR_ERROR, "%s: new config rejected, keeping the old one",
				wo->name);
			wlr_output_state_finish(&st);
			continue;
		}
		wlr_output_state_finish(&st);
		if (!enable) {
			if (in_layout(o)) {
				take_offline(o);
			}
		} else if (oc && oc->has_position) {
			wlr_output_layout_add(s->output_layout, wo, oc->x, oc->y);
		} else if (!in_layout(o)) {
			wlr_output_layout_add_auto(s->output_layout, wo);
		}
		update_output_boxes(s);
		wlr_log(WLR_INFO, "output %s reconfigured: %dx%d scale %.2f transform %s",
			wo->name, wo->width, wo->height, wo->scale,
			output_transform_name(wo->transform));
	}
	output_manager_schedule_update(s);
	server_damage(s);
}

/* ------------------------------------------------- output management */

static void manager_update(void *data) {
	struct wz_server *s = data;
	s->output_update_idle = NULL;
	struct wlr_output_configuration_v1 *config = wlr_output_configuration_v1_create();
	struct wz_output *o;
	wl_list_for_each(o, &s->outputs, link) {
		struct wlr_output_configuration_head_v1 *h =
			wlr_output_configuration_head_v1_create(config, o->wlr_output);
		/* an output that is only powered off (DPMS) still counts as on */
		h->state.enabled = in_layout(o);
		h->state.x = o->box.x;
		h->state.y = o->box.y;
	}
	wlr_output_manager_v1_set_configuration(s->output_manager, config);
}

/* Coalesces updates: layout changes come in bursts and can fire while an
 * output is half destroyed. */
void output_manager_schedule_update(struct wz_server *s) {
	if (!s->output_update_idle && s->output_manager) {
		s->output_update_idle = wl_event_loop_add_idle(s->loop, manager_update, s);
	}
}

static void apply_config(struct wz_server *s, struct wlr_output_configuration_v1 *config,
		bool test) {
	bool ok = true;
	struct wlr_output_configuration_head_v1 *h;
	wl_list_for_each(h, &config->heads, link) {
		struct wlr_output *wo = h->state.output;
		struct wz_output *o = wo->data;
		struct wlr_output_state st;
		wlr_output_state_init(&st);
		wlr_output_head_v1_state_apply(&h->state, &st);
		ok = test ? wlr_output_test_state(wo, &st) : wlr_output_commit_state(wo, &st);
		wlr_output_state_finish(&st);
		if (!ok) {
			wlr_log(WLR_ERROR, "output configuration for %s %s", wo->name,
				test ? "would fail" : "failed");
			break;
		}
		if (test || !o) {
			continue;
		}
		if (h->state.enabled) {
			wlr_output_layout_add(s->output_layout, wo, h->state.x, h->state.y);
		} else if (in_layout(o)) {
			take_offline(o);
		}
	}
	if (ok) {
		wlr_output_configuration_v1_send_succeeded(config);
	} else {
		wlr_output_configuration_v1_send_failed(config);
	}
	wlr_output_configuration_v1_destroy(config);
	if (!test) {
		update_output_boxes(s);
		server_damage(s);
		output_manager_schedule_update(s);
	}
}

static void output_manager_apply(struct wl_listener *listener, void *data) {
	struct wz_server *s = wl_container_of(listener, s, output_manager_apply);
	apply_config(s, data, false);
}

static void output_manager_test(struct wl_listener *listener, void *data) {
	struct wz_server *s = wl_container_of(listener, s, output_manager_test);
	apply_config(s, data, true);
}

static void layout_change(struct wl_listener *listener, void *data) {
	struct wz_server *s = wl_container_of(listener, s, layout_change);
	if (s->layout_busy) {
		return;
	}
	relayout(s, NULL, (struct wlr_box){ 0 });
	output_manager_schedule_update(s);
	server_damage(s);
}

/* DPMS: switch the panel off but keep it in the layout */
static void output_power_set_mode(struct wl_listener *listener, void *data) {
	struct wz_server *s = wl_container_of(listener, s, output_power_set_mode);
	struct wlr_output_power_v1_set_mode_event *e = data;
	struct wlr_output_state st;
	wlr_output_state_init(&st);
	wlr_output_state_set_enabled(&st, e->mode == ZWLR_OUTPUT_POWER_V1_MODE_ON);
	if (!wlr_output_commit_state(e->output, &st)) {
		wlr_log(WLR_ERROR, "could not power %s %s", e->output->name,
			e->mode == ZWLR_OUTPUT_POWER_V1_MODE_ON ? "on" : "off");
	}
	wlr_output_state_finish(&st);
	server_damage(s);
}

/* ------------------------------------------------ surface outputs/scale */

struct enter_ctx {
	struct wlr_output *output;
	bool enter;
	float scale;
};

static void enter_iter(struct wlr_surface *surface, int sx, int sy, void *data) {
	struct enter_ctx *c = data;
	if (c->enter) {
		wlr_surface_send_enter(surface, c->output);
	} else {
		wlr_surface_send_leave(surface, c->output);
	}
}

static void scale_iter(struct wlr_surface *surface, int sx, int sy, void *data) {
	struct enter_ctx *c = data;
	wlr_fractional_scale_v1_notify_scale(surface, c->scale);
	wlr_surface_set_preferred_buffer_scale(surface, (int32_t)ceilf(c->scale));
}

/* Sends wl_surface.enter/leave and the preferred (fractional) scale. Cheap
 * enough to run once per frame: wlroots ignores repeats. */
void output_update_surfaces(struct wz_server *s) {
	struct wz_view *v;
	wl_list_for_each(v, &s->views, link) {
		if (!v->mapped) {
			continue;
		}
		struct wlr_box g = view_geo(v), tmp;
		float scale = 0;
		struct wz_output *o;
		wl_list_for_each(o, &s->outputs, link) {
			if (wlr_box_intersection(&tmp, &g, &o->box)) {
				scale = fmaxf(scale, o->wlr_output->scale);
			}
		}
		if (scale == 0) {
			continue; /* off every output: keep what it had */
		}
		wl_list_for_each(o, &s->outputs, link) {
			bool on = wlr_box_intersection(&tmp, &g, &o->box);
			struct enter_ctx c = { .output = o->wlr_output, .enter = on };
			view_for_each_surface(v, enter_iter, &c);
			if (v->ftl) {
				if (on) {
					wlr_foreign_toplevel_handle_v1_output_enter(v->ftl, o->wlr_output);
				} else {
					wlr_foreign_toplevel_handle_v1_output_leave(v->ftl, o->wlr_output);
				}
			}
		}
		struct enter_ctx c = { .scale = scale };
		view_for_each_surface(v, scale_iter, &c);
	}
	struct wz_output *o;
	wl_list_for_each(o, &s->outputs, link) {
		struct enter_ctx c = { .output = o->wlr_output, .enter = true,
			.scale = o->wlr_output->scale };
		for (int i = 0; i < 4; i++) {
			struct wz_layer *l;
			wl_list_for_each(l, &o->layers[i], link) {
				if (l->mapped) {
					wlr_layer_surface_v1_for_each_surface(l->ls, enter_iter, &c);
					wlr_layer_surface_v1_for_each_surface(l->ls, scale_iter, &c);
				}
			}
		}
		if (o->lock_surface) {
			wlr_surface_for_each_surface(o->lock_surface->surface, enter_iter, &c);
			wlr_surface_for_each_surface(o->lock_surface->surface, scale_iter, &c);
		}
	}
}

/* ---------------------------------------------------- test helpers (IPC) */

struct find_headless {
	struct wlr_backend *found;
};

static void find_headless_iter(struct wlr_backend *b, void *data) {
	struct find_headless *f = data;
	if (wlr_backend_is_headless(b)) {
		f->found = b;
	}
}

/* Adds a virtual output; only possible on the headless backend. */
bool output_add_headless(struct wz_server *s, int w, int h) {
	struct find_headless f = { 0 };
	if (wlr_backend_is_multi(s->backend)) {
		wlr_multi_for_each_backend(s->backend, find_headless_iter, &f);
	} else if (wlr_backend_is_headless(s->backend)) {
		f.found = s->backend;
	}
	return f.found && wlr_headless_add_output(f.found, w, h);
}

bool output_remove(struct wz_server *s, const char *name) {
	struct wz_output *o;
	wl_list_for_each(o, &s->outputs, link) {
		if (!strcmp(o->wlr_output->name, name)) {
			wlr_output_destroy(o->wlr_output);
			return true;
		}
	}
	return false;
}

void output_init(struct wz_server *s) {
	server_listen(s, &s->backend->events.new_output, &s->new_output,
		server_new_output);
	server_listen(s, &s->output_layout->events.change, &s->layout_change,
		layout_change);
	s->output_manager = wlr_output_manager_v1_create(s->display);
	server_listen(s, &s->output_manager->events.apply, &s->output_manager_apply,
		output_manager_apply);
	server_listen(s, &s->output_manager->events.test, &s->output_manager_test,
		output_manager_test);
	struct wlr_output_power_manager_v1 *power =
		wlr_output_power_manager_v1_create(s->display);
	server_listen(s, &power->events.set_mode, &s->output_power_set_mode,
		output_power_set_mode);
	wlr_fractional_scale_manager_v1_create(s->display, 1);
}
