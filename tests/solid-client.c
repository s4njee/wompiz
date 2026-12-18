/*
 * solid-client: an xdg-shell window filled with one opaque colour, for
 * pixel tests.  Usage: solid-client WIDTH HEIGHT RRGGBB [TITLE]
 * Exits when the compositor closes the window.
 */
#define _GNU_SOURCE
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>
#include <wayland-client.h>
#include "xdg-shell-client-protocol.h"

static struct wl_compositor *compositor;
static struct wl_shm *shm;
static struct xdg_wm_base *wm_base;
static int width, height;
static uint32_t color;
static uint32_t alpha = 0xff; /* AARRGGBB given: a translucent ARGB buffer */
static bool running = true;
static struct wl_surface *surface;
static struct wl_buffer *buffer;

static struct wl_buffer *make_buffer(void) {
	int stride = width * 4, size = stride * height;
	int fd = memfd_create("solid-client", MFD_CLOEXEC);
	if (fd < 0 || ftruncate(fd, size) < 0) {
		perror("memfd");
		exit(1);
	}
	uint32_t *px = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
	/* premultiplied, as wl_shm ARGB is */
	uint32_t r = (color >> 16 & 0xff) * alpha / 255, g = (color >> 8 & 0xff) * alpha / 255;
	uint32_t b = (color & 0xff) * alpha / 255;
	for (int i = 0; i < width * height; i++) {
		px[i] = alpha << 24 | r << 16 | g << 8 | b;
	}
	munmap(px, size);
	struct wl_shm_pool *pool = wl_shm_create_pool(shm, fd, size);
	struct wl_buffer *buf = wl_shm_pool_create_buffer(pool, 0, width, height, stride,
		alpha == 0xff ? WL_SHM_FORMAT_XRGB8888 : WL_SHM_FORMAT_ARGB8888);
	wl_shm_pool_destroy(pool);
	close(fd);
	return buf;
}

static void wm_base_ping(void *data, struct xdg_wm_base *base, uint32_t serial) {
	xdg_wm_base_pong(base, serial);
}

static const struct xdg_wm_base_listener wm_base_listener = { .ping = wm_base_ping };

static void surface_configure(void *data, struct xdg_surface *xs, uint32_t serial) {
	xdg_surface_ack_configure(xs, serial);
	if (!buffer) {
		buffer = make_buffer();
	}
	wl_surface_attach(surface, buffer, 0, 0);
	wl_surface_damage_buffer(surface, 0, 0, width, height);
	wl_surface_commit(surface);
}

static const struct xdg_surface_listener surface_listener = {
	.configure = surface_configure,
};

static void toplevel_configure(void *data, struct xdg_toplevel *t, int32_t w,
		int32_t h, struct wl_array *states) {
	/* keep our own size: the tests depend on it */
}

static void toplevel_close(void *data, struct xdg_toplevel *t) {
	running = false;
}

static void toplevel_bounds(void *data, struct xdg_toplevel *t, int32_t w, int32_t h) {}

static void toplevel_caps(void *data, struct xdg_toplevel *t, struct wl_array *caps) {}

static const struct xdg_toplevel_listener toplevel_listener = {
	.configure = toplevel_configure,
	.close = toplevel_close,
	.configure_bounds = toplevel_bounds,
	.wm_capabilities = toplevel_caps,
};

static void registry_global(void *data, struct wl_registry *reg, uint32_t name,
		const char *iface, uint32_t version) {
	if (!strcmp(iface, wl_compositor_interface.name)) {
		compositor = wl_registry_bind(reg, name, &wl_compositor_interface, 4);
	} else if (!strcmp(iface, wl_shm_interface.name)) {
		shm = wl_registry_bind(reg, name, &wl_shm_interface, 1);
	} else if (!strcmp(iface, xdg_wm_base_interface.name)) {
		wm_base = wl_registry_bind(reg, name, &xdg_wm_base_interface, 1);
		xdg_wm_base_add_listener(wm_base, &wm_base_listener, NULL);
	}
}

static void registry_remove(void *data, struct wl_registry *reg, uint32_t name) {}

static const struct wl_registry_listener registry_listener = {
	.global = registry_global,
	.global_remove = registry_remove,
};

int main(int argc, char *argv[]) {
	if (argc < 4) {
		fprintf(stderr, "usage: %s WIDTH HEIGHT [AA]RRGGBB [TITLE]\n", argv[0]);
		return 1;
	}
	width = atoi(argv[1]);
	height = atoi(argv[2]);
	color = strtoul(argv[3], NULL, 16) & 0xffffff;
	if (strlen(argv[3]) == 8) {
		alpha = strtoul(argv[3], NULL, 16) >> 24;
	}
	struct wl_display *display = wl_display_connect(NULL);
	if (!display) {
		fprintf(stderr, "cannot connect to the Wayland display\n");
		return 1;
	}
	struct wl_registry *reg = wl_display_get_registry(display);
	wl_registry_add_listener(reg, &registry_listener, NULL);
	wl_display_roundtrip(display);
	if (!compositor || !shm || !wm_base) {
		fprintf(stderr, "missing globals\n");
		return 1;
	}
	surface = wl_compositor_create_surface(compositor);
	struct xdg_surface *xs = xdg_wm_base_get_xdg_surface(wm_base, surface);
	xdg_surface_add_listener(xs, &surface_listener, NULL);
	struct xdg_toplevel *top = xdg_surface_get_toplevel(xs);
	xdg_toplevel_add_listener(top, &toplevel_listener, NULL);
	xdg_toplevel_set_title(top, argc > 4 ? argv[4] : "solid-client");
	wl_surface_commit(surface);
	while (running && wl_display_dispatch(display) != -1) {
	}
	xdg_toplevel_destroy(top);
	xdg_surface_destroy(xs);
	wl_surface_destroy(surface);
	if (buffer) {
		wl_buffer_destroy(buffer);
	}
	wl_display_disconnect(display);
	return 0;
}
