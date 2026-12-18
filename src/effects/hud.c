/*
 * The performance HUD (Super+Shift+P): what each frame costs, top left of
 * every output. Text is drawn with Pango into a texture a few times a
 * second; the graph shows the last frames' CPU (blue) and GPU (orange)
 * time against a 16.7 ms (60 Hz) line.
 */
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <drm_fourcc.h>
#include <pango/pangocairo.h>
#include <wlr/render/wlr_texture.h>
#include "../wompiz.h"

#define HUD_W 300
#define HUD_TEXT_H 92
#define HUD_GRAPH_H 64
#define HUD_H (HUD_TEXT_H + HUD_GRAPH_H + 12)
#define HUD_MARGIN 16

static struct wz_effect fx;

static struct {
	bool shown;
	struct wl_event_source *timer;
} hud;

struct output {
	struct wlr_texture *tex;
	struct timespec updated; /* when its text was last made */
};

static struct output *get(struct wz_output *o) {
	void **p = &o->fx_data[fx.id];
	if (!*p) {
		*p = calloc(1, sizeof(struct output));
	}
	return *p;
}

static struct wlr_box hud_box(struct wz_output *o) {
	return (struct wlr_box){ o->box.x + HUD_MARGIN, o->box.y + HUD_MARGIN, HUD_W, HUD_H };
}

static int hud_fps(struct wz_output *o) {
	struct timespec now;
	clock_gettime(CLOCK_MONOTONIC, &now);
	int n = 0;
	for (int i = 0; i < HUD_HISTORY; i++) {
		const struct timespec *t = &o->stats.frame_times[i];
		double age = (now.tv_sec - t->tv_sec) + (now.tv_nsec - t->tv_nsec) / 1e9;
		if ((t->tv_sec || t->tv_nsec) && age < 1.0) {
			n++;
		}
	}
	return n;
}

static bool prepare_output(struct wz_output *o) {
	if (!hud.shown) {
		return false;
	}
	struct wz_server *s = o->server;
	output_add_damage(o, hud_box(o)); /* the numbers change every frame */
	struct output *ho = get(o);
	/* new text four times a second is plenty, and costs a lot less */
	if (ho->tex && ms_since(&ho->updated) < 250) {
		return true;
	}
	clock_gettime(CLOCK_MONOTONIC, &ho->updated);
	const struct wz_frame_stats *st = &o->stats;
	char text[512];
	char gpu[96] = "gpu: no timer queries";
	if (render_gpu_timing()) {
		snprintf(gpu, sizeof(gpu), "gpu %6.2f ms  (cube/expo faces %.2f)",
			st->gpu_ms, st->gpu_faces_ms);
	}
	snprintf(text, sizeof(text),
		"%s  %dx%d  %d fps\n"
		"last frame: %s, %.0f%% redrawn\n"
		"cpu %6.2f ms\n"
		"%s\n"
		"frames %llu  partial %llu  scan-out %llu",
		o->wlr_output->name, o->wlr_output->width, o->wlr_output->height, hud_fps(o),
		st->mode, st->damage * 100, st->cpu_ms, gpu,
		(unsigned long long)st->frames, (unsigned long long)st->partial,
		(unsigned long long)st->scanouts);

	float scale = o->wlr_output->scale;
	int w = (int)ceilf(HUD_W * scale), h = (int)ceilf(HUD_TEXT_H * scale);
	cairo_surface_t *cs = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, w, h);
	cairo_t *cr = cairo_create(cs);
	cairo_scale(cr, scale, scale);
	PangoLayout *layout = pango_cairo_create_layout(cr);
	PangoFontDescription *font = pango_font_description_from_string("Monospace 9");
	pango_layout_set_font_description(layout, font);
	pango_layout_set_text(layout, text, -1);
	cairo_move_to(cr, 10, 8);
	cairo_set_source_rgba(cr, 1, 1, 1, 1);
	pango_cairo_show_layout(cr, layout);
	pango_font_description_free(font);
	g_object_unref(layout);
	cairo_destroy(cr);
	cairo_surface_flush(cs);
	if (ho->tex) {
		wlr_texture_destroy(ho->tex);
	}
	ho->tex = wlr_texture_from_pixels(s->renderer, DRM_FORMAT_ARGB8888,
		cairo_image_surface_get_stride(cs), w, h, cairo_image_surface_get_data(cs));
	cairo_surface_destroy(cs);
	return true;
}

static void paint_overlay(struct wz_output *o) {
	if (!hud.shown) {
		return;
	}
	mat4 proj;
	gl_output_proj(proj, o);
	struct wlr_box b = hud_box(o);
	gl_draw_color_rect(proj, b.x, b.y, b.width, b.height, 0.05, 0.06, 0.09, 0.82);
	struct output *ho = get(o);
	if (ho->tex) {
		struct wz_deform d = { .x = b.x, .y = b.y };
		gl_draw_texture(ho->tex, proj, &d, 0, 0, HUD_W, HUD_TEXT_H, NULL, 1, 1);
	}
	const struct wz_frame_stats *st = &o->stats;
	double gx = b.x + 10, gy = b.y + HUD_TEXT_H, gw = HUD_W - 20, gh = HUD_GRAPH_H;
	double px_per_ms = gh / 33.3, bar = gw / HUD_HISTORY;
	gl_draw_color_rect(proj, gx, gy, gw, gh, 1, 1, 1, 0.06);
	for (int i = 0; i < HUD_HISTORY; i++) {
		int k = (st->hist_pos + i) % HUD_HISTORY;
		double c = fmin(st->hist_cpu[k] * px_per_ms, gh);
		double g = fmin(st->hist_gpu[k] * px_per_ms, gh - c);
		double x = gx + i * bar;
		if (c > 0) {
			gl_draw_color_rect(proj, x, gy + gh - c, bar, c, 0.35, 0.65, 1.0, 0.9);
		}
		if (g > 0) {
			gl_draw_color_rect(proj, x, gy + gh - c - g, bar, g, 1.0, 0.6, 0.2, 0.9);
		}
	}
	gl_draw_color_rect(proj, gx, gy + gh - 16.7 * px_per_ms, gw, 1, 1, 1, 1, 0.5);
}

/* refreshes the numbers even when nothing else redraws */
static int timer_fired(void *data) {
	struct wz_server *s = data;
	if (hud.shown) {
		struct wz_output *o;
		wl_list_for_each(o, &s->outputs, link) {
			o->force_frame = true;
			wlr_output_schedule_frame(o->wlr_output);
		}
		wl_event_source_timer_update(hud.timer, 500);
	}
	return 0;
}

static void show(struct wz_server *s, bool on) {
	hud.shown = on;
	if (!hud.timer) {
		hud.timer = wl_event_loop_add_timer(s->loop, timer_fired, s);
	}
	wl_event_source_timer_update(hud.timer, on ? 500 : 0);
	struct wz_output *o;
	wl_list_for_each(o, &s->outputs, link) {
		struct wlr_box b = hud_box(o);
		damage_layout_box(s, &b);
	}
}

static void output_destroy(struct wz_output *o) {
	struct output *ho = o->fx_data[fx.id];
	if (ho && ho->tex) {
		wlr_texture_destroy(ho->tex);
	}
	free(ho);
	o->fx_data[fx.id] = NULL;
}

static void configure(struct wz_server *s) {
	if (!fx_on(s, &fx) && hud.shown) {
		show(s, false);
	}
}

static void finish(struct wz_server *s) {
	if (hud.timer) {
		wl_event_source_remove(hud.timer);
		hud.timer = NULL;
	}
}

static const char *const actions[] = { "hud", NULL };

static bool action(struct wz_server *s, const char *name, const char *arg) {
	show(s, !arg || !strcmp(arg, "toggle") ? !hud.shown : !strcmp(arg, "on"));
	return true;
}

static void status(struct wz_server *s, char *buf, size_t len) {
	snprintf(buf, len, "hud=%d", hud.shown);
}

static struct wz_effect fx = {
	.name = "hud",
	.label = "Performance HUD",
	.description = "Frame times and frame rate in a corner of each screen "
		"(Super+Shift+P shows it)",
	.category = "Utility",
	.default_on = true,
	.order = 100,
	.configure = configure,
	.finish = finish,
	.prepare_output = prepare_output,
	.paint_overlay = paint_overlay,
	.output_destroy = output_destroy,
	.actions = actions,
	.action = action,
	.status = status,
};
WZ_EFFECT(fx)
