/*
 * Dim inactive windows: every window but the focused one is drawn a
 * little darker, so the one you type into stands out.
 *
 * Also the smallest example of an effect: a description, an option and
 * one hook. Add the file to meson.build and it is in the config file,
 * wompizctl and the settings app.
 */
#include "../wompiz.h"

enum { OPT_BRIGHTNESS };
static const struct wz_option options[] = {
	[OPT_BRIGHTNESS] = { "brightness", "Brightness",
		"How bright inactive windows are; 1 is not dimmed", WZ_OPT_FLOAT, "0.75", 0.2, 1 },
	{ 0 },
};

static struct wz_effect fx;

static void paint_window(const struct wz_paint_ctx *pc, struct wz_view *v,
		struct wz_window_paint *wp) {
	if (pc->live && v != focused_view(pc->server)) {
		wp->dim *= fx_num(pc->server, &fx, OPT_BRIGHTNESS);
	}
}

static struct wz_effect fx = {
	.name = "dim_inactive",
	.label = "Dim inactive windows",
	.description = "Windows other than the focused one are drawn darker",
	.category = "Appearance",
	.default_on = false,
	.order = 15,
	.options = options,
	.paint_window = paint_window,
};
WZ_EFFECT(fx)
