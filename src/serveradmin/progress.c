/*
 * Copyright (C) 2026 Joseph Maloney <pkgdemonteam@gmail.com>
 * SPDX-License-Identifier: BSD-2-Clause
 *
 * serveradmin --progress (nextbsd-userland#711): while a long job runs,
 * print one line of JSON per step, package and transfer update, then the
 * usual answer last:
 *
 *   {"progress":{"step":"download","n":2,"of":4,"label":"Download packages"}}
 *   {"progress":{"phase":"download","n":23,"of":58,"package":"FreeBSD-runtime-15.1p8",
 *     "bytes":4194304,"size":11114905,"done":222298112,"total":509607936,
 *     "rate":7130317,"host":"pkg.FreeBSD.org"}}
 *   {"progress":{"phase":"install","n":12,"of":58,"package":"FreeBSD-clibs-15.1p4"}}
 *   {"progress":{"log":"[23/58] Fetching FreeBSD-runtime-15.1p8: .... done"}}
 *   {"ok":true}
 *
 * pkg reports what it does through EVENT_PIPE (JSON lines on a FIFO);
 * a dry run first gives the package count and the download size. Ticks
 * are passed on at most four times a second.
 *
 * serveradmin job cancel stops the job that's running (SIGTERM to the
 * process in /var/run/serveradmin-job.pid), which stops its pkg.
 */

#include <sys/types.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/wait.h>

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <spawn.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "serveradmin.h"

#define	JOB_PID		"/var/run/serveradmin-job.pid"

bool sa_progress;
static volatile sig_atomic_t cancelled;
/* The step to announce when pkg starts installing (sa_step_at_install). */
static const char *inst_id, *inst_label;
static int inst_n, inst_of;

static char *const pkg_env[] = {
	"PATH=/sbin:/usr/sbin:/bin:/usr/bin",
	"LANG=C",
	"LC_ALL=C",
	NULL
};

static double
now(void)
{
	struct timeval tv;

	gettimeofday(&tv, NULL);
	return (tv.tv_sec + tv.tv_usec / 1e6);
}

/* Strings in progress lines: pkg names, URLs and pkg's own messages. */
static void
put_str(FILE *f, const char *s)
{
	fputc('"', f);
	for (; *s != '\0'; s++) {
		unsigned char c = (unsigned char)*s;
		if (c == '"' || c == '\\')
			fprintf(f, "\\%c", c);
		else if (c < 0x20)
			fprintf(f, "\\u%04x", c);
		else
			fputc(c, f);
	}
	fputc('"', f);
}

void
sa_step(const char *id, int n, int of, const char *label)
{
	/* A cancel between steps stops here; sa_fail runs the job's undo. */
	if (cancelled)
		sa_fail("cancelled", "Cancelled");
	if (!sa_progress)
		return;
	printf("{\"progress\":{\"step\":");
	put_str(stdout, id);
	printf(",\"n\":%d,\"of\":%d,\"label\":", n, of);
	put_str(stdout, label);
	printf("}}\n");
	fflush(stdout);
}

void
sa_step_at_install(const char *id, int n, int of, const char *label)
{
	inst_id = id;
	inst_n = n;
	inst_of = of;
	inst_label = label;
}

static void
log_line(const char *s)
{
	if (*s == '\0')
		return;
	printf("{\"progress\":{\"log\":");
	put_str(stdout, s);
	printf("}}\n");
	fflush(stdout);
}

/* ---- the job: one at a time, cancellable -------------------------- */

static void
on_term(int sig)
{
	(void)sig;
	cancelled = 1;
}

static void
job_end(void)
{
	char b[32];
	FILE *f;

	if ((f = fopen(JOB_PID, "r")) == NULL)
		return;
	if (fgets(b, sizeof(b), f) != NULL && atoi(b) == (int)getpid())
		(void)unlink(JOB_PID);
	fclose(f);
}

void
sa_job_begin(void)
{
	FILE *f;

	signal(SIGTERM, on_term);
	signal(SIGHUP, on_term);
	if ((f = fopen(JOB_PID, "w")) != NULL) {
		fprintf(f, "%d\n", (int)getpid());
		fclose(f);
	}
	atexit(job_end);
}

bool
sa_cancelled(void)
{
	return (cancelled != 0);
}

void
cmd_job(int argc, char **argv)
{
	char b[32];
	FILE *f;
	pid_t pid = 0;

	if (argc != 1 || strcmp(argv[0], "cancel") != 0)
		sa_usage("usage: serveradmin job cancel");
	if ((f = fopen(JOB_PID, "r")) != NULL) {
		if (fgets(b, sizeof(b), f) != NULL)
			pid = (pid_t)atoi(b);
		fclose(f);
	}
	j_obj();
	j_kbool("cancelled", pid > 1 && kill(pid, SIGTERM) == 0);
	j_end();
	j_flush();
}

/* ---- pkg with events -------------------------------------------------- */

/* "486 MiB" -> bytes */
static int64_t
size_of(const char *num, const char *unit)
{
	double v = atof(num);

	if (strncmp(unit, "KiB", 3) == 0 || strncmp(unit, "kB", 2) == 0)
		v *= 1024.0;
	else if (strncmp(unit, "MiB", 3) == 0 || strncmp(unit, "MB", 2) == 0)
		v *= 1024.0 * 1024.0;
	else if (strncmp(unit, "GiB", 3) == 0 || strncmp(unit, "GB", 2) == 0)
		v *= 1024.0 * 1024.0 * 1024.0;
	return ((int64_t)v);
}

/* The same pkg command with -n after its verb: how many packages, and
 * how much to download. */
static void
plan(const char *const argv[], int *count, int64_t *bytes)
{
	const char *a[48];
	int k = 0;
	bool verb = false;
	struct sa_out o;
	char *l;

	*count = 0;
	*bytes = 0;
	for (int i = 0; argv[i] != NULL && k < 46; i++) {
		a[k++] = argv[i];
		if (!verb && (strcmp(argv[i], "install") == 0 ||
		    strcmp(argv[i], "upgrade") == 0)) {
			a[k++] = "-n";
			verb = true;
		}
	}
	a[k] = NULL;
	if (!verb)
		return;
	(void)sa_run(a, &o);	/* -n exits 1 when there's something to do */
	for (l = strtok(o.out, "\n"); l != NULL; l = strtok(NULL, "\n")) {
		const char *p;
		if (strncmp(l, "Number of packages to be ", 25) == 0 &&
		    (p = strchr(l, ':')) != NULL)
			*count += atoi(p + 1);
		else if ((p = strstr(l, " to be downloaded")) != NULL) {
			char num[32], unit[8];
			if (sscanf(l, "%31s %7s", num, unit) == 2)
				*bytes = size_of(num, unit);
		}
	}
	sa_out_free(&o);
}

struct track {
	int	 of;		/* packages planned */
	int	 fetched, installed;
	int64_t	 total;		/* bytes planned */
	int64_t	 done;		/* bytes of finished downloads */
	int64_t	 cur, cursize;	/* the download in flight */
	bool	 pkgfetch;	/* in flight is a package, not the catalogue */
	bool	 flight;	/* between FETCH_BEGIN and FETCH_FINISHED */
	char	 pkg[128];
	char	 host[128];
	double	 last;		/* last tick passed on */
	double	 rt;		/* rate sample start */
	int64_t	 rb;
	double	 rate;		/* bytes/s, smoothed */
};

/* "https://pkg.FreeBSD.org/FreeBSD:15:aarch64/base_release_1/./Hashed/FreeBSD-runtime-15.1p8~a65e843a4a.pkg" */
static void
from_url(struct track *t, const char *url)
{
	const char *h = strstr(url, "://"), *b = strrchr(url, '/');
	size_t n;
	char *tilde;

	t->host[0] = '\0';
	if (h != NULL) {
		h += 3;
		n = strcspn(h, "/:");
		if (n >= sizeof(t->host))
			n = sizeof(t->host) - 1;
		memcpy(t->host, h, n);
		t->host[n] = '\0';
	}
	strlcpy(t->pkg, b != NULL ? b + 1 : url, sizeof(t->pkg));
	t->pkgfetch = strlen(t->pkg) > 4 &&
	    strcmp(t->pkg + strlen(t->pkg) - 4, ".pkg") == 0 &&
	    strcmp(t->pkg, "data.pkg") != 0 && strcmp(t->pkg, "meta.pkg") != 0 &&
	    strcmp(t->pkg, "packagesite.pkg") != 0;
	if ((tilde = strchr(t->pkg, '~')) != NULL)
		*tilde = '\0';
	else if (t->pkgfetch)
		t->pkg[strlen(t->pkg) - 4] = '\0';
}

static void
emit_download(struct track *t)
{
	double n = now();

	if (t->rt == 0) {
		t->rt = n;
		t->rb = t->done + t->cur;
	} else if (n - t->rt >= 1.0) {
		double r = (t->done + t->cur - t->rb) / (n - t->rt);
		t->rate = t->rate == 0 ? r : 0.6 * t->rate + 0.4 * r;
		t->rt = n;
		t->rb = t->done + t->cur;
	}
	printf("{\"progress\":{\"phase\":\"%s\",\"n\":%d,\"of\":%d,\"package\":",
	    t->pkgfetch ? "download" : "catalogue",
	    t->fetched + (t->pkgfetch && t->flight ? 1 : 0), t->of);
	put_str(stdout, t->pkg);
	printf(",\"bytes\":%jd,\"size\":%jd,\"done\":%jd,\"total\":%jd,"
	    "\"rate\":%jd,\"host\":", (intmax_t)t->cur, (intmax_t)t->cursize,
	    (intmax_t)(t->done + t->cur), (intmax_t)t->total, (intmax_t)t->rate);
	put_str(stdout, t->host);
	printf("}}\n");
	fflush(stdout);
	t->last = n;
}

/* One line of pkg's EVENT_PIPE. Only the few keys we use are read. */
static void
event(struct track *t, const char *l)
{
	const char *p;
	char name[128] = "", ver[64] = "";

#define	TYPE(s)	(strstr(l, "\"type\": \"" s "\"") != NULL)
	if (TYPE("INFO_FETCH_BEGIN")) {
		if ((p = strstr(l, "\"url\": \"")) != NULL) {
			char url[1024];
			size_t n = strcspn(p + 8, "\"");
			if (n >= sizeof(url))
				n = sizeof(url) - 1;
			memcpy(url, p + 8, n);
			url[n] = '\0';
			from_url(t, url);
		}
		t->cur = 0;
		t->cursize = 0;
		t->flight = true;
		emit_download(t);
	} else if (TYPE("INFO_PROGRESS_TICK") && t->pkg[0] != '\0' &&
	    t->installed == 0) {
		long long cur = 0, tot = 0;
		if ((p = strstr(l, "\"current\":")) != NULL)
			cur = atoll(p + 10);
		if ((p = strstr(l, "\"total\" :")) != NULL ||
		    (p = strstr(l, "\"total\":")) != NULL)
			tot = atoll(strchr(p, ':') + 1);
		t->cur = cur;
		t->cursize = tot;
		if (now() - t->last >= 0.25 || cur == tot)
			emit_download(t);
	} else if (TYPE("INFO_FETCH_FINISHED")) {
		t->flight = false;
		if (t->pkgfetch) {
			t->fetched++;
			t->done += t->cursize > 0 ? t->cursize : t->cur;
		}
		t->cur = 0;
		t->cursize = 0;
		emit_download(t);
		t->pkg[0] = '\0';
	} else if (TYPE("INFO_INTEGRITYCHECK_BEGIN")) {
		printf("{\"progress\":{\"phase\":\"check\",\"of\":%d}}\n", t->of);
		fflush(stdout);
	} else if (TYPE("INFO_INSTALL_BEGIN") || TYPE("INFO_UPGRADE_BEGIN")) {
		if ((p = strstr(l, "\"pkgname\": \"")) != NULL)
			sscanf(p + 12, "%127[^\"]", name);
		if ((p = strstr(l, "\"pkgversion\": \"")) != NULL)
			sscanf(p + 15, "%63[^\"]", ver);
		if (t->installed == 0 && inst_id != NULL) {
			sa_step(inst_id, inst_n, inst_of, inst_label);
			inst_id = NULL;
		}
		t->installed++;
		printf("{\"progress\":{\"phase\":\"install\",\"n\":%d,\"of\":%d,"
		    "\"package\":", t->installed, t->of);
		if (ver[0] != '\0') {
			strlcat(name, "-", sizeof(name));
			strlcat(name, ver, sizeof(name));
		}
		put_str(stdout, name);
		printf("}}\n");
		fflush(stdout);
	} else if (TYPE("ERROR") && (p = strstr(l, "\"msg\": \"")) != NULL) {
		char msg[512];
		sscanf(p + 8, "%511[^\"]", msg);
		log_line(msg);
	}
#undef TYPE
}

/* Split a buffer into lines; keep the unfinished tail. */
static void
lines(char *buf, size_t *len, void (*fn)(void *, const char *), void *arg)
{
	char *s = buf, *nl;

	while ((nl = memchr(s, '\n', *len - (size_t)(s - buf))) != NULL) {
		*nl = '\0';
		if (nl > s && nl[-1] == '\r')
			nl[-1] = '\0';
		fn(arg, s);
		s = nl + 1;
	}
	*len -= (size_t)(s - buf);
	memmove(buf, s, *len);
}

static void
ev_fn(void *t, const char *l)
{
	event(t, l);
}

static void
log_fn(void *t, const char *l)
{
	(void)t;
	log_line(l);
}

/*
 * Run a pkg command line; with --progress, stream its progress. Like
 * sa_run, stdout and stderr end up in *o. Cancelling stops pkg and fails
 * the request with code "cancelled".
 */
bool
sa_run_pkg(const char *const argv[], struct sa_out *o)
{
	char dir[] = "/tmp/serveradmin.XXXXXX", fifo[64], evo[96];
	const char *a[50];
	struct track t;
	posix_spawn_file_actions_t fa;
	int op[2], ep[2], fd, st = 0, k = 0;
	pid_t pid;
	struct pollfd p[3];
	char ob[8192], eb[8192], fb[16384];
	size_t ol = 0, el = 0, fl = 0;
	ssize_t r;

	if (!sa_progress)
		return (sa_run(argv, o));
	memset(&t, 0, sizeof(t));
	/* The dry run is where pkg refreshes its repository catalogue, which
	 * takes a while inside a new jail (about 20 s on a VM) and printed
	 * nothing: Server showed "Getting ready…" with empty Details
	 * (nextbsd/apps-server#20). Say what's happening first. */
	printf("{\"progress\":{\"phase\":\"catalogue\"}}\n");
	fflush(stdout);
	log_line("Updating the list of packages and working out what's "
	    "needed...");
	plan(argv, &t.of, &t.total);
	if (t.of > 0) {
		char b[96];
		snprintf(b, sizeof(b), "%d package%s needed.", t.of,
		    t.of == 1 ? "" : "s");
		log_line(b);
	}
	if (mkdtemp(dir) == NULL)
		return (sa_run(argv, o));
	snprintf(fifo, sizeof(fifo), "%s/events", dir);
	if (mkfifo(fifo, 0600) == -1 ||
	    (fd = open(fifo, O_RDWR | O_NONBLOCK | O_CLOEXEC)) == -1) {
		(void)unlink(fifo);
		(void)rmdir(dir);
		return (sa_run(argv, o));
	}
	snprintf(evo, sizeof(evo), "EVENT_PIPE=%s", fifo);
	/* pkg [global options] -o EVENT_PIPE=... <verb> ...: the option goes
	 * right after argv[0], before the verb. */
	a[k++] = argv[0];
	a[k++] = "-o";
	a[k++] = evo;
	for (int i = 1; argv[i] != NULL && k < 49; i++)
		a[k++] = argv[i];
	a[k] = NULL;

	memset(o, 0, sizeof(*o));
	o->status = -1;
	o->out = strdup("");
	o->err = strdup("");
	if (pipe(op) == -1 || pipe(ep) == -1)
		sa_fail("failed", "pipe: %s", strerror(errno));
	posix_spawn_file_actions_init(&fa);
	posix_spawn_file_actions_addopen(&fa, 0, "/dev/null", O_RDONLY, 0);
	posix_spawn_file_actions_adddup2(&fa, op[1], 1);
	posix_spawn_file_actions_adddup2(&fa, ep[1], 2);
	posix_spawn_file_actions_addclose(&fa, op[0]);
	posix_spawn_file_actions_addclose(&fa, ep[0]);
	if (posix_spawn(&pid, a[0], &fa, NULL, (char *const *)a, pkg_env) != 0)
		sa_fail("failed", "%s: %s", a[0], strerror(errno));
	posix_spawn_file_actions_destroy(&fa);
	close(op[1]);
	close(ep[1]);
	p[0].fd = op[0]; p[0].events = POLLIN;
	p[1].fd = ep[0]; p[1].events = POLLIN;
	p[2].fd = fd;	 p[2].events = POLLIN;
	while (p[0].fd != -1 || p[1].fd != -1) {
		if (cancelled) {
			kill(pid, SIGTERM);
			cancelled = 2;
		}
		if (poll(p, 3, 500) == -1) {
			if (errno == EINTR)
				continue;
			break;
		}
		for (int i = 0; i < 3; i++) {
			char *b = i == 0 ? ob : i == 1 ? eb : fb;
			size_t *len = i == 0 ? &ol : i == 1 ? &el : &fl;
			size_t cap = i == 2 ? sizeof(fb) : sizeof(ob);

			if (p[i].fd == -1 || (p[i].revents & (POLLIN | POLLHUP)) == 0)
				continue;
			if (*len >= cap - 1)
				*len = 0;	/* an absurdly long line: drop it */
			r = read(p[i].fd, b + *len, cap - 1 - *len);
			if (r <= 0) {
				if (i < 2) {
					close(p[i].fd);
					p[i].fd = -1;
				}
				continue;
			}
			if (i < 2) {
				/* Keep what sa_run would have kept, too. */
				char **dst = i == 0 ? &o->out : &o->err;
				size_t dl = strlen(*dst);
				if (dl < 65536 && (*dst = realloc(*dst,
				    dl + (size_t)r + 1)) != NULL) {
					memcpy(*dst + dl, b + *len, (size_t)r);
					(*dst)[dl + (size_t)r] = '\0';
				}
			}
			*len += (size_t)r;
			lines(b, len, i == 2 ? ev_fn : log_fn, &t);
		}
	}
	while (waitpid(pid, &st, 0) == -1 && errno == EINTR)
		;
	/* The last events, written before pkg exited. */
	while ((r = read(fd, fb + fl, sizeof(fb) - 1 - fl)) > 0) {
		fl += (size_t)r;
		lines(fb, &fl, ev_fn, &t);
	}
	close(fd);
	(void)unlink(fifo);
	(void)rmdir(dir);
	o->outlen = strlen(o->out);
	o->status = WIFEXITED(st) ? WEXITSTATUS(st) : 128 + WTERMSIG(st);
	if (cancelled)
		sa_fail("cancelled", "Cancelled");
	return (o->status == 0);
}
