/*
 * wompizctl: sends one command to a running wompiz and prints the reply.
 *
 *   wompizctl reload
 *   wompizctl workspace 2
 *   wompizctl windows
 *   wompizctl effect wobbly off
 *   wompizctl set cube reflection no
 *   wompizctl '{"command": "effects"}'     a JSON request (see src/ipc.c)
 *   wompizctl subscribe window workspace   print events until interrupted
 *
 * The socket is $WOMPIZ_SOCK, or $XDG_RUNTIME_DIR/wompiz.$WAYLAND_DISPLAY.sock.
 * Exits 1 if wompiz answers with an error, 2 if it cannot be reached.
 */
#define _POSIX_C_SOURCE 200809L
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/socket.h>
#include <sys/un.h>

int main(int argc, char **argv) {
	if (argc < 2 || !strcmp(argv[1], "-h") || !strcmp(argv[1], "--help")) {
		fprintf(stderr, "usage: wompizctl COMMAND [ARGS...]\n"
			"commands: reload, expo|scale on|off|toggle, workspace N,\n"
			"  rotate left|right, zoom F, windows, outputs, state, quit,\n"
			"  effects, effect NAME on|off, set EFFECT OPTION VALUE,\n"
			"  subscribe [workspace|window|effect|config...], or a JSON request\n");
		return argc < 2 ? 2 : 0;
	}
	struct sockaddr_un addr = { .sun_family = AF_UNIX };
	const char *sock = getenv("WOMPIZ_SOCK");
	if (sock && *sock) {
		snprintf(addr.sun_path, sizeof(addr.sun_path), "%s", sock);
	} else {
		const char *rt = getenv("XDG_RUNTIME_DIR"), *wd = getenv("WAYLAND_DISPLAY");
		if (!rt || !wd) {
			fprintf(stderr, "wompizctl: is wompiz running? (no WOMPIZ_SOCK, "
				"XDG_RUNTIME_DIR or WAYLAND_DISPLAY)\n");
			return 2;
		}
		snprintf(addr.sun_path, sizeof(addr.sun_path), "%s/wompiz.%s.sock", rt, wd);
	}
	int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
	if (fd < 0 || connect(fd, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
		perror("wompizctl: cannot connect to wompiz");
		return 2;
	}
	char line[1024] = "";
	for (int i = 1; i < argc; i++) {
		if (strlen(line) + strlen(argv[i]) + 2 >= sizeof(line)) {
			fprintf(stderr, "wompizctl: command too long\n");
			return 2;
		}
		strcat(line, argv[i]);
		strcat(line, i + 1 < argc ? " " : "\n");
	}
	if (write(fd, line, strlen(line)) != (ssize_t)strlen(line)) {
		perror("wompizctl: write");
		return 2;
	}
	shutdown(fd, SHUT_WR); /* wompiz answers, then closes (subscribers: never) */
	bool subscribe = !strcmp(argv[1], "subscribe") || strstr(line, "\"subscribe\"");
	if (subscribe) {
		setvbuf(stdout, NULL, _IOLBF, 0); /* one event per line, as it comes */
	}
	char buf[4096];
	ssize_t n;
	int status = -1;
	while ((n = read(fd, buf, sizeof(buf))) > 0) {
		if (status < 0) {
			status = (n >= 5 && !strncmp(buf, "error", 5)) ||
				!strncmp(buf, "{\"ok\":false", 11);
		}
		fwrite(buf, 1, n, stdout);
	}
	close(fd);
	return status < 0 ? 2 : status;
}
