/*-
 * Copyright (c) 2026, Joseph Maloney
 * SPDX-License-Identifier: BSD-2-Clause
 *
 * camerad-test - check camerad from the command line, through
 * libCameraClient.
 *
 *   camerad-test list
 *   camerad-test grab [-c camera] [-f yuyv|mjpeg] [-s WxH] [-r fps]
 *                     [-n frames] [-t seconds] [-o file]
 *   camerad-test watch [-t seconds]
 *
 * list shows the cameras and their modes. grab opens a stream, takes
 * frames (all of them into the -o file, one after another: raw YUYV, or
 * the JPEGs of an MJPEG stream) and prints the rate it got. watch prints
 * cameras as they are plugged in and out.
 */

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <time.h>
#include <unistd.h>

#include <CameraClient/CameraClient.h>

struct grab {
	uint32_t	stream;
	bool		running;
	bool		ended;
	int		error;
	camera_mode_t	mode;
	long		want;		/* frames, 0 = until -t */
	long		got;
	uint64_t	dropped;
	uint64_t	bytes;
	uint64_t	first_ns, last_ns;
	uint32_t	min_size, max_size;
	int		out;
};

static uint64_t
now_ns(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return ((uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec);
}

static void __dead2
usage(void)
{
	fprintf(stderr,
	    "usage: camerad-test list\n"
	    "       camerad-test grab [-c camera] [-f yuyv|mjpeg] [-s WxH] "
	    "[-r fps]\n"
	    "                         [-n frames] [-t seconds] [-o file]\n"
	    "       camerad-test watch [-t seconds]\n");
	exit(2);
}

static void
print_camera(camera_connection_t *c, const camera_info_t *cam, bool modes)
{
	camera_mode_t run;
	char f[5];
	size_t i;
	uint32_t k;

	printf("camera %u: %s (%s) %04x:%04x at %s, serial %s, "
	    "registry entry %llu, %zu modes\n", cam->id, cam->name,
	    cam->manufacturer, cam->vendor_id, cam->product_id, cam->location,
	    cam->serial[0] ? cam->serial : "-",
	    (unsigned long long)cam->registry_id, cam->format_count);
	if (!modes)
		return;
	if (camera_running_mode(c, cam->id, &run) == 1)
		printf("  running %s %ux%u at %g fps\n",
		    camera_format_name(run.format, f), run.width, run.height,
		    run.interval ? 10000000.0 / run.interval : 0.0);
	for (i = 0; i < cam->format_count; i++) {
		const camera_format_t *m = &cam->formats[i];

		printf("  %s %4ux%-4u fps:", camera_format_name(m->format, f),
		    m->width, m->height);
		for (k = 0; k < m->interval_count; k++)
			printf(" %g", m->intervals[k] ?
			    (double)(10000000.0 / m->intervals[k]) : 0.0);
		printf("\n");
	}
}

static int
cmd_list(camera_connection_t *c)
{
	size_t i, n = camera_count(c);

	if (n == 0)
		printf("no cameras\n");
	for (i = 0; i < n; i++)
		print_camera(c, camera_at(c, i), true);
	return (0);
}

static void
grab_event(camera_connection_t *c, const camera_event_t *ev, void *ctx)
{
	struct grab *g = ctx;
	const void *p;
	char f[5];

	switch (ev->type) {
	case CAMERA_EVENT_STREAM:
		if (ev->stream.stream != g->stream)
			break;
		if (ev->stream.state == CAMERA_STREAM_RUNNING) {
			g->running = true;
			g->mode = ev->stream.mode;
			printf("stream %u running: %s %ux%u at %.2f fps\n",
			    g->stream, camera_format_name(g->mode.format, f),
			    g->mode.width, g->mode.height,
			    g->mode.interval ? 1e7 / g->mode.interval : 0.0);
		} else if (ev->stream.state == CAMERA_STREAM_PENDING) {
			printf("stream %u: waiting for consent\n", g->stream);
		} else {
			g->ended = true;
			g->error = ev->stream.state == CAMERA_STREAM_DENIED ?
			    EPERM : ev->stream.error;
			printf("stream %u ended: %s\n", g->stream,
			    ev->stream.state == CAMERA_STREAM_DENIED ?
			    "denied" : strerror(ev->stream.error));
		}
		break;
	case CAMERA_EVENT_FRAME:
		if (ev->frame.stream != g->stream ||
		    (g->want > 0 && g->got >= g->want)) {
			camera_frame_release(c, &ev->frame);
			break;
		}
		p = camera_frame_data(c, &ev->frame);
		if (p != NULL && g->out >= 0 &&
		    write(g->out, p, ev->frame.size) != (ssize_t)ev->frame.size)
			perror("write");
		if (g->got == 0)
			g->first_ns = ev->frame.timestamp_ns;
		g->last_ns = ev->frame.timestamp_ns;
		if (g->got == 0 || ev->frame.size < g->min_size)
			g->min_size = ev->frame.size;
		if (ev->frame.size > g->max_size)
			g->max_size = ev->frame.size;
		g->got++;
		g->dropped += ev->frame.dropped;
		g->bytes += ev->frame.size;
		camera_frame_release(c, &ev->frame);
		break;
	case CAMERA_EVENT_REMOVED:
		printf("camera %u removed\n", ev->camera_id);
		break;
	case CAMERA_EVENT_ADDED:
		printf("camera %u added\n", ev->camera_id);
		break;
	}
}

static int
parse_format(const char *s)
{
	if (strcasecmp(s, "yuyv") == 0 || strcasecmp(s, "yuy2") == 0)
		return ((int)CAMERA_FORMAT_YUYV);
	if (strcasecmp(s, "mjpeg") == 0 || strcasecmp(s, "mjpg") == 0)
		return ((int)CAMERA_FORMAT_MJPEG);
	return (0);
}

static int
cmd_grab(camera_connection_t *c, int argc, char **argv)
{
	struct grab g;
	camera_mode_t mode;
	const camera_info_t *cam = NULL;
	uint32_t camera_id = 0, fps = 0;
	double seconds = 0, elapsed;
	const char *outpath = NULL;
	uint64_t start, deadline;
	struct pollfd pfd;
	int ch;

	memset(&g, 0, sizeof(g));
	memset(&mode, 0, sizeof(mode));
	g.out = -1;
	g.want = 0;
	while ((ch = getopt(argc, argv, "c:f:s:r:n:t:o:")) != -1) {
		switch (ch) {
		case 'c':
			camera_id = (uint32_t)strtoul(optarg, NULL, 10);
			break;
		case 'f':
			mode.format = (uint32_t)parse_format(optarg);
			if (mode.format == 0)
				usage();
			break;
		case 's':
			if (sscanf(optarg, "%ux%u", &mode.width,
			    &mode.height) != 2)
				usage();
			break;
		case 'r':
			fps = (uint32_t)strtoul(optarg, NULL, 10);
			break;
		case 'n':
			g.want = strtol(optarg, NULL, 10);
			break;
		case 't':
			seconds = strtod(optarg, NULL);
			break;
		case 'o':
			outpath = optarg;
			break;
		default:
			usage();
		}
	}
	if (g.want == 0 && seconds == 0)
		g.want = 100;
	if (seconds == 0)
		seconds = 60;	/* a bound, in case frames never come */
	if (fps != 0) {
		/* The camera's own interval for that rate, if it lists one. */
		mode.interval = CAMERA_INTERVAL_FPS(fps);
	}
	cam = camera_id ? camera_find(c, camera_id) : camera_at(c, 0);
	if (cam == NULL) {
		fprintf(stderr, "camerad-test: no such camera\n");
		return (1);
	}
	if (fps != 0) {
		size_t i;
		uint32_t k;

		for (i = 0; i < cam->format_count; i++) {
			const camera_format_t *m = &cam->formats[i];

			if ((mode.format && m->format != mode.format) ||
			    (mode.width && m->width != mode.width) ||
			    (mode.height && m->height != mode.height))
				continue;
			for (k = 0; k < m->interval_count; k++)
				if (m->intervals[k] &&
				    (10000000u + m->intervals[k] / 2) /
				    m->intervals[k] == fps)
					mode.interval = m->intervals[k];
			break;
		}
	}
	if (outpath != NULL) {
		g.out = open(outpath, O_WRONLY | O_CREAT | O_TRUNC, 0600);
		if (g.out < 0) {
			perror(outpath);
			return (1);
		}
	}
	print_camera(c, cam, false);
	start = now_ns();
	g.stream = camera_open(c, cam->id, &mode);
	if (g.stream == 0) {
		fprintf(stderr, "camerad-test: camera_open: %s\n",
		    strerror(errno));
		return (1);
	}
	printf("stream %u opened in %.0f ms\n", g.stream,
	    (now_ns() - start) / 1e6);
	deadline = start + (uint64_t)(seconds * 1e9);
	while (!g.ended && (g.want == 0 || g.got < g.want) &&
	    now_ns() < deadline) {
		pfd.fd = camera_connection_fd(c);
		pfd.events = POLLIN;
		pfd.revents = 0;
		if (poll(&pfd, 1, 200) < 0 && errno != EINTR)
			break;
		if (camera_dispatch(c, grab_event, &g) < 0) {
			fprintf(stderr, "camerad-test: lost camerad: %s\n",
			    strerror(errno));
			break;
		}
	}
	if (!g.ended)
		camera_close(c, g.stream);
	if (g.out >= 0)
		close(g.out);
	elapsed = g.got > 1 ? (g.last_ns - g.first_ns) / 1e9 : 0;
	printf("%ld frames, %llu dropped, %.2f s, %.2f fps; frame sizes "
	    "%u-%u bytes, %.1f MB in all%s%s\n", g.got,
	    (unsigned long long)g.dropped, elapsed,
	    elapsed > 0 ? (g.got - 1) / elapsed : 0.0, g.min_size, g.max_size,
	    g.bytes / 1e6, outpath ? ", written to " : "",
	    outpath ? outpath : "");
	return (g.got > 0 && (g.want == 0 || g.got >= g.want) ? 0 : 1);
}

static void
watch_event(camera_connection_t *c, const camera_event_t *ev, void *ctx)
{
	const camera_info_t *cam;

	(void)ctx;
	if (ev->type == CAMERA_EVENT_ADDED) {
		cam = camera_find(c, ev->camera_id);
		printf("added: ");
		if (cam != NULL)
			print_camera(c, cam, false);
		else
			printf("camera %u\n", ev->camera_id);
	} else if (ev->type == CAMERA_EVENT_REMOVED) {
		printf("removed: camera %u\n", ev->camera_id);
	}
	fflush(stdout);
}

static int
cmd_watch(camera_connection_t *c, int argc, char **argv)
{
	double seconds = 0;
	uint64_t deadline;
	struct pollfd pfd;
	int ch;

	while ((ch = getopt(argc, argv, "t:")) != -1) {
		if (ch == 't')
			seconds = strtod(optarg, NULL);
		else
			usage();
	}
	cmd_list(c);
	fflush(stdout);
	deadline = seconds > 0 ? now_ns() + (uint64_t)(seconds * 1e9) : 0;
	while (deadline == 0 || now_ns() < deadline) {
		pfd.fd = camera_connection_fd(c);
		pfd.events = POLLIN;
		pfd.revents = 0;
		if (poll(&pfd, 1, 500) < 0 && errno != EINTR)
			return (1);
		if (camera_dispatch(c, watch_event, NULL) < 0) {
			fprintf(stderr, "camerad-test: lost camerad: %s\n",
			    strerror(errno));
			return (1);
		}
	}
	return (0);
}

int
main(int argc, char **argv)
{
	camera_connection_t *c;
	const char *cmd;
	int r;

	if (argc < 2)
		usage();
	cmd = argv[1];
	c = camera_connect("camerad-test", 0);
	if (c == NULL) {
		fprintf(stderr, "camerad-test: can't reach camerad: %s\n",
		    strerror(errno));
		return (1);
	}
	setvbuf(stdout, NULL, _IOLBF, 0);
	argc--;
	argv++;
	if (strcmp(cmd, "list") == 0)
		r = cmd_list(c);
	else if (strcmp(cmd, "grab") == 0)
		r = cmd_grab(c, argc, argv);
	else if (strcmp(cmd, "watch") == 0)
		r = cmd_watch(c, argc, argv);
	else
		usage();
	camera_disconnect(c);
	return (r);
}
