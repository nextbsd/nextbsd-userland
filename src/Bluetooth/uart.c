/*
 * uart.c — controllers on a UART, through the btuart helper. See uart.h.
 *
 * Everything here runs on one serial dispatch queue: the child exit
 * callbacks, the readiness pipes' read sources and the restart timers. What
 * reaches the main loop is an arrival or a departure, posted through
 * iokit_watch_post() exactly like an IORegistry one.
 */
#include "uart.h"
#include "child.h"
#include "iokit_watch.h"
#include "ngstack.h"

#include <sys/types.h>
#include <sys/sysctl.h>
#include <sys/wait.h>

#include <dispatch/dispatch.h>

#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

/* Restart backoff: doubles from the first to the cap; resets after a run
 * that lasted. After this many quick failures in a row, stop trying. */
#define	BACKOFF_FIRST_MS	2000
#define	BACKOFF_CAP_MS		60000
#define	BACKOFF_RESET_MS	60000
#define	MAX_QUICK_FAILURES	6

struct btuart {
	bool			used;
	int			unit;
	char			node[32];	/* btuart<N> */
	struct child		*child;
	dispatch_source_t	rd;		/* readiness pipe */
	int			rfd;
	char			line[64];
	size_t			linelen;
	bool			arrived;
	bool			stopping;
	int			backoff_ms;
	int			failures;
	struct timespec		started;
};

static struct btuart		g_uarts[BTUART_MAX_UNITS];
static dispatch_queue_t		g_q;

static void	spawn(struct btuart *u);

static void
xlog(const char *fmt, ...)
{
	va_list ap;

	(void)fprintf(stderr, "bluetoothd[uart] ");
	va_start(ap, fmt);
	(void)vfprintf(stderr, fmt, ap);
	va_end(ap);
	(void)fputc('\n', stderr);
	(void)fflush(stderr);
}

static void
post(struct btuart *u, bt_iokit_event_kind_t kind)
{
	struct bt_iokit_event ev;

	(void)memset(&ev, 0, sizeof(ev));
	ev.kind = kind;
	ev.entry_id = BTUART_ENTRY_BASE | (uint64_t)u->unit;
	(void)strlcpy(ev.node, u->node, sizeof(ev.node));
	(void)strlcpy(ev.transport, "UART", sizeof(ev.transport));
	iokit_watch_post(&ev);
}

static void
close_pipe(struct btuart *u)
{
	if (u->rd != NULL) {
		dispatch_source_cancel(u->rd);
		dispatch_release(u->rd);
		u->rd = NULL;
	}
	/* The cancel handler closes rfd. */
	u->rfd = -1;
}

/* A line from btuart: "ready <node>". On g_q. */
static void
pipe_readable(void *arg)
{
	struct btuart *u = arg;
	char buf[64];
	ssize_t n;
	size_t i;

	n = read(u->rfd, buf, sizeof(buf));
	if (n <= 0) {
		/* EOF: btuart is exiting; the exit callback follows. */
		if (n == 0 || (errno != EAGAIN && errno != EINTR))
			close_pipe(u);
		return;
	}
	for (i = 0; i < (size_t)n; i++) {
		if (buf[i] != '\n') {
			if (u->linelen < sizeof(u->line) - 1)
				u->line[u->linelen++] = buf[i];
			continue;
		}
		u->line[u->linelen] = '\0';
		u->linelen = 0;
		if (strncmp(u->line, "ready ", 6) == 0 && !u->arrived) {
			(void)strlcpy(u->node, u->line + 6, sizeof(u->node));
			u->arrived = true;
			u->failures = 0;
			xlog("uart%d: controller ready on %s:", u->unit,
			    u->node);
			post(u, BT_IOKIT_ARRIVED);
		}
	}
}

static void
pipe_cancelled(void *arg)
{
	(void)close((int)(intptr_t)arg);
}

static void
restart(void *arg)
{
	struct btuart *u = arg;

	if (!u->stopping && u->child == NULL)
		spawn(u);
}

/* btuart exited. On g_q. */
static void
exited(void *ctx, struct child *c, int status)
{
	struct btuart *u = ctx;
	struct timespec now;
	long ran_ms;

	(void)c;
	u->child = NULL;
	close_pipe(u);
	if (u->arrived) {
		u->arrived = false;
		post(u, BT_IOKIT_DEPARTED);
	}
	if (u->stopping)
		return;

	(void)clock_gettime(CLOCK_MONOTONIC, &now);
	ran_ms = (now.tv_sec - u->started.tv_sec) * 1000 +
	    (now.tv_nsec - u->started.tv_nsec) / 1000000;
	if (ran_ms >= BACKOFF_RESET_MS) {
		u->backoff_ms = BACKOFF_FIRST_MS;
		u->failures = 0;
	} else if (++u->failures >= MAX_QUICK_FAILURES) {
		xlog("uart%d: btuart failed %d times in a row (last status "
		    "%d); not restarting it", u->unit, u->failures,
		    WIFEXITED(status) ? WEXITSTATUS(status) : -1);
		return;
	}
	xlog("uart%d: btuart exited (%s %d) after %ld ms; restarting in "
	    "%d ms", u->unit, WIFEXITED(status) ? "status" : "signal",
	    WIFEXITED(status) ? WEXITSTATUS(status) : WTERMSIG(status),
	    ran_ms, u->backoff_ms);
	dispatch_after_f(dispatch_time(DISPATCH_TIME_NOW,
	    (int64_t)u->backoff_ms * 1000000), g_q, u, restart);
	u->backoff_ms *= 2;
	if (u->backoff_ms > BACKOFF_CAP_MS)
		u->backoff_ms = BACKOFF_CAP_MS;
}

/* On g_q (or the main loop before the queue runs anything for `u`). */
static void
spawn(struct btuart *u)
{
	char unit[16];
	char *argv[] = { "btuart", "-u", unit, NULL };
	int p[2];

	(void)snprintf(unit, sizeof(unit), "%d", u->unit);
	if (pipe2(p, O_CLOEXEC | O_NONBLOCK) < 0) {
		xlog("uart%d: pipe: %s", u->unit, strerror(errno));
		return;
	}
	u->linelen = 0;
	(void)clock_gettime(CLOCK_MONOTONIC, &u->started);
	u->child = child_spawn_fd(BTUART_PATH, argv, g_q, exited, u, p[1]);
	(void)close(p[1]);
	if (u->child == NULL) {
		(void)close(p[0]);
		return;
	}
	u->rfd = p[0];
	u->rd = dispatch_source_create(DISPATCH_SOURCE_TYPE_READ,
	    (uintptr_t)p[0], 0, g_q);
	if (u->rd == NULL) {
		xlog("uart%d: no read source; the controller will not be "
		    "seen", u->unit);
		(void)close(p[0]);
		u->rfd = -1;
		return;
	}
	dispatch_set_context(u->rd, u);
	dispatch_source_set_event_handler_f(u->rd, pipe_readable);
	/* The cancel handler closes this descriptor, not u->rfd (reused). */
	{
		int fd = p[0];

		dispatch_source_set_cancel_handler(u->rd, ^{
			pipe_cancelled((void *)(intptr_t)fd);
		});
	}
	dispatch_resume(u->rd);
}

static void
start_all(void *arg)
{
	int i;

	(void)arg;
	/*
	 * btuart makes a netgraph node, and no kext has matched this
	 * hardware to bring netgraph in: load the stack first, or btuart
	 * fails ("cannot create netgraph node") until it is given up on.
	 */
	if (ngstack_load() < 0)
		xlog("the netgraph stack did not load; btuart may fail");
	for (i = 0; i < BTUART_MAX_UNITS; i++)
		if (g_uarts[i].used)
			spawn(&g_uarts[i]);
}

void
uart_transport_start(void)
{
	char name[64], compat[64];
	size_t len;
	int unit, n = 0;

	for (unit = 0; unit < BTUART_MAX_UNITS; unit++) {
		struct btuart *u = &g_uarts[unit];

		(void)snprintf(name, sizeof(name),
		    "dev.uart.%d.bluetooth.compat", unit);
		len = sizeof(compat) - 1;
		if (sysctlbyname(name, compat, &len, NULL, 0) < 0)
			continue;
		compat[len < sizeof(compat) ? len : sizeof(compat) - 1] = '\0';
		if (access(BTUART_PATH, X_OK) < 0) {
			xlog("uart%d: %s controller, but no %s", unit, compat,
			    BTUART_PATH);
			return;
		}
		(void)memset(u, 0, sizeof(*u));
		u->used = true;
		u->unit = unit;
		u->rfd = -1;
		u->backoff_ms = BACKOFF_FIRST_MS;
		(void)snprintf(u->node, sizeof(u->node), "btuart%d", unit);
		xlog("uart%d: %s controller; starting btuart", unit, compat);
		n++;
	}
	if (n == 0)
		return;
	g_q = dispatch_queue_create("org.nextbsd.bluetoothd.uart", NULL);
	if (g_q == NULL) {
		xlog("dispatch_queue_create failed; UART controllers off");
		return;
	}
	dispatch_async_f(g_q, NULL, start_all);
}

static void
stop_all(void *arg)
{
	int i;

	(void)arg;
	for (i = 0; i < BTUART_MAX_UNITS; i++) {
		struct btuart *u = &g_uarts[i];

		if (!u->used)
			continue;
		u->stopping = true;
		if (u->child != NULL)
			child_stop(u->child, 2000);
	}
}

void
uart_transport_stop(void)
{
	if (g_q == NULL)
		return;
	dispatch_sync_f(g_q, NULL, stop_all);
}
