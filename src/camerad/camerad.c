/*-
 * Copyright (c) 2026, Joseph Maloney
 * SPDX-License-Identifier: BSD-2-Clause
 *
 * camerad - NextBSD's camera daemon (nextbsd/nextbsd#657).
 *
 *   /usr/sbin/camerad
 *   launchd job    org.nextbsd.camerad
 *   Mach service   org.nextbsd.camerad
 *   socket         /var/run/camerad.sock (events and frame buffers)
 *
 * camerad owns the cameras, as UVCAssistant and CoreMediaIO do on macOS:
 * programs never open a camera device. It finds USB video class cameras
 * through IOKit (iokit_watch.c), runs them over libusb with libuvc
 * (camera.c) while somebody watches, and hands frames to programs in shared
 * memory (client.c, mach.c; the protocol is CameraProtocol.h, the library
 * libCameraClient). Whether a program may use a camera is consent.c's to
 * say (#658).
 *
 *   camerad [-d] [-n service] [-s socket]
 *     -d	debug: log more
 *     -n	Mach service name (testing beside a running camerad)
 *     -s	socket path
 */

#include <errno.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "camerad.h"

dispatch_queue_t g_main_q;
int g_debug;
const char *g_socket_path = CAMERAD_SOCKET_PATH;

static void
vlog(const char *fmt, va_list ap)
{
	struct timespec ts;
	struct tm tm;
	char when[32];

	clock_gettime(CLOCK_REALTIME, &ts);
	localtime_r(&ts.tv_sec, &tm);
	strftime(when, sizeof(when), "%Y-%m-%d %H:%M:%S", &tm);
	fprintf(stderr, "%s.%03ld camerad: ", when, ts.tv_nsec / 1000000);
	vfprintf(stderr, fmt, ap);
	fputc('\n', stderr);
	fflush(stderr);
}

void
cam_log(const char *fmt, ...)
{
	va_list ap;

	va_start(ap, fmt);
	vlog(fmt, ap);
	va_end(ap);
}

void
cam_debug(const char *fmt, ...)
{
	va_list ap;

	if (!g_debug)
		return;
	va_start(ap, fmt);
	vlog(fmt, ap);
	va_end(ap);
}

static void
quit(void *arg)
{
	(void)arg;
	cam_log("exiting: cameras off");
	cameras_shutdown();
	(void)unlink(g_socket_path);
	exit(0);
}

static void
start_iokit(void *arg)
{
	(void)arg;
	if (iokit_watch_start() < 0)
		cam_log("no IOKit notifications: cameras won't be found");
}

static void
usage(void)
{
	fprintf(stderr, "usage: camerad [-d] [-n service] [-s socket]\n");
	exit(2);
}

int
main(int argc, char **argv)
{
	const char *service = CAMERAD_SERVICE_NAME;
	dispatch_source_t sig_term, sig_int;
	int ch;

	while ((ch = getopt(argc, argv, "dn:s:")) != -1) {
		switch (ch) {
		case 'd':
			g_debug = 1;
			break;
		case 'n':
			service = optarg;
			break;
		case 's':
			g_socket_path = optarg;
			break;
		default:
			usage();
		}
	}

	signal(SIGPIPE, SIG_IGN);
	signal(SIGTERM, SIG_IGN);
	signal(SIGINT, SIG_IGN);
	g_main_q = dispatch_get_main_queue();
	sig_term = dispatch_source_create(DISPATCH_SOURCE_TYPE_SIGNAL, SIGTERM,
	    0, g_main_q);
	sig_int = dispatch_source_create(DISPATCH_SOURCE_TYPE_SIGNAL, SIGINT,
	    0, g_main_q);
	dispatch_source_set_event_handler_f(sig_term, quit);
	dispatch_source_set_event_handler_f(sig_int, quit);
	dispatch_resume(sig_term);
	dispatch_resume(sig_int);

	cam_log("starting (protocol %d)", CAMERAD_PROTOCOL_VERSION);
	if (cameras_init() < 0)
		return (1);
	if (clients_init() < 0)
		return (1);
	if (mach_start(service) < 0)
		return (1);
	dispatch_async_f(g_main_q, NULL, start_iokit);
	dispatch_main();
}
