/*
 * Copyright (C) 2026 The NextBSD Project
 * SPDX-License-Identifier: BSD-2-Clause
 *
 * serveradmin netboot: other computers start NextBSD's live ISO from this
 * one, over the wired network. netbootd(8), run by the org.nextbsd.netbootd
 * launchd job, does the serving; this fills its folder and turns it on.
 *
 *   netboot status
 *   netboot on desktop|server   (download what's missing or newer, turn on)
 *   netboot off                 (keeps the downloads)
 *   netboot remove              (off, and deletes the downloads)
 *
 * The folder holds the ISOs of one edition, for both architectures, from
 * NextBSD's own release, and three iPXE programs that start computers up to
 * the point where they can fetch an ISO. iPXE is GPLv2, so NextBSD doesn't
 * ship it: it comes from the iPXE project's release, pinned by its SHA-256.
 */

#include <sys/param.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/wait.h>

#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <spawn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "serveradmin.h"

#ifndef NETBOOT_DIR
#define	NETBOOT_DIR	"/var/netboot"
#endif
#ifndef NETBOOT_RELEASES
#define	NETBOOT_RELEASES "https://github.com/nextbsd/nextbsd/releases/download"
#endif
#define	NETBOOTD	"/usr/libexec/netbootd"
#define	NETBOOTD_JOB	"/System/Library/LaunchDaemons/org.nextbsd.netbootd.plist"
#define	NETBOOTD_ID	"org.nextbsd.netbootd"
#define	CURL		"/usr/bin/curl"
#define	SHA256		"/sbin/sha256"
#define	TAR		"/usr/bin/tar"

#define	IPXE_VERSION	"2.0.0"
#define	IPXE_URL	"https://github.com/ipxe/ipxe/releases/download/v" \
			IPXE_VERSION "/ipxeboot.tar.gz"
#define	IPXE_SHA256	\
	"01a526d4cc791fc30362259c609d6c506cc64a7bdff51b9a5eb788354e17eee1"

static const struct {
	const char *member, *file;
} ipxe[] = {
	/* These use the network driver the firmware already has. */
	{ "ipxeboot/x86_64/undionly.kpxe",	"undionly.kpxe" },
	{ "ipxeboot/x86_64/snponly.efi",	"ipxe-x86_64.efi" },
	{ "ipxeboot/arm64/snponly.efi",		"ipxe-arm64.efi" },
};
#define	NIPXE		(sizeof(ipxe) / sizeof(ipxe[0]))

static const char *const arches[] = { "amd64", "arm64" };
#define	NARCH		(sizeof(arches) / sizeof(arches[0]))

extern char **environ;

/* ---- what's in the folder ----------------------------------------------- */

/* NextBSD-<arch>.iso.name: the ISO's name in the release, such as
 * NextBSD-Desktop-amd64-27.1.0-13.iso, and its SHA-256 there. */
static bool
image_read(const char *arch, char *name, size_t nlen, char *sum, size_t slen)
{
	char p[MAXPATHLEN], l[512], *c;
	struct stat st;
	FILE *f;
	bool ok = false;

	name[0] = sum[0] = '\0';
	snprintf(p, sizeof(p), NETBOOT_DIR "/NextBSD-%s.iso", arch);
	if (stat(p, &st) == -1)
		return (false);
	strlcat(p, ".name", sizeof(p));
	if ((f = fopen(p, "r")) == NULL)
		return (false);
	if (fgets(l, sizeof(l), f) != NULL && (c = strchr(l, ' ')) != NULL) {
		*c++ = '\0';
		c[strcspn(c, "\n")] = '\0';
		strlcpy(sum, l, slen);
		strlcpy(name, c, nlen);
		ok = true;
	}
	fclose(f);
	return (ok);
}

static bool
have_ipxe(void)
{
	char p[MAXPATHLEN], v[32] = "";
	struct stat st;
	FILE *f;

	for (size_t i = 0; i < NIPXE; i++) {
		snprintf(p, sizeof(p), NETBOOT_DIR "/%s", ipxe[i].file);
		if (stat(p, &st) == -1)
			return (false);
	}
	if ((f = fopen(NETBOOT_DIR "/ipxe.version", "r")) == NULL)
		return (false);
	(void)fgets(v, sizeof(v), f);
	fclose(f);
	return (strcmp(v, IPXE_VERSION "\n") == 0);
}

static bool
serving(void)
{
	const char *a[] = { LAUNCHCTL, "list", NETBOOTD_ID, NULL };
	struct sa_out o;
	bool on = sa_run(a, &o) && strstr(o.out, "\"PID\"") != NULL;

	sa_out_free(&o);
	return (on);
}

static void
launchd(const char *verb)
{
	const char *a[] = { LAUNCHCTL, verb, "-w", NETBOOTD_JOB, NULL };
	struct sa_out o;

	(void)sa_run(a, &o);	/* unload of a job that isn't loaded fails */
	sa_out_free(&o);
}

static void
status(void)
{
	char ifn[32], addr[64], name[256], sum[80], p[MAXPATHLEN];
	const char *edition = "";
	struct stat st;
	bool conn, wired;

	j_obj();
	j_kbool("available", stat(NETBOOTD, &st) == 0 &&
	    stat(NETBOOTD_JOB, &st) == 0);
	j_kbool("on", serving());
	wired = sa_wired(ifn, sizeof(ifn), &conn) && conn;
	j_kbool("wired", wired);
	j_kstr("address", wired && sa_ipv4(ifn, addr, sizeof(addr)) ? addr : "");
	j_key("images");
	j_arr();
	for (size_t i = 0; i < NARCH; i++) {
		if (!image_read(arches[i], name, sizeof(name), sum, sizeof(sum)))
			continue;
		edition = strncmp(name, "NextBSD-Server-", 15) == 0 ? "server" :
		    "desktop";
		snprintf(p, sizeof(p), NETBOOT_DIR "/NextBSD-%s.iso", arches[i]);
		j_obj();
		j_kstr("arch", arches[i]);
		j_kstr("name", name);
		j_kint("size", stat(p, &st) == 0 ? st.st_size : 0);
		j_end();
	}
	j_aend();
	j_kstr("edition", edition);
	j_end();
	j_flush();
}

/* ---- downloading --------------------------------------------------------- */

struct dl {
	int	 n, of;		/* this file, of how many */
	int64_t	 done, total;	/* bytes of earlier files, and of all */
};

static void
tick(const struct dl *d, const char *what, int64_t got, int64_t size,
    int64_t rate)
{
	if (!sa_progress)
		return;
	printf("{\"progress\":{\"phase\":\"download\",\"n\":%d,\"of\":%d,"
	    "\"package\":\"%s\",\"bytes\":%jd,\"size\":%jd,\"done\":%jd,"
	    "\"total\":%jd,\"rate\":%jd,\"host\":\"github.com\"}}\n", d->n, d->of,
	    what, (intmax_t)got, (intmax_t)size, (intmax_t)(d->done + got),
	    (intmax_t)d->total, (intmax_t)rate);
	fflush(stdout);
}

/* The size of what url leads to, or 0. */
static int64_t
remote_size(const char *url)
{
	const char *a[] = { CURL, "-sfIL", "-m", "30", "-o", "/dev/null", "-w",
	    "%header{content-length}", url, NULL };
	struct sa_out o;
	int64_t n = 0;

	if (sa_run(a, &o))
		n = strtoll(o.out, NULL, 10);
	sa_out_free(&o);
	return (n);
}

/* url to path.part, going on from what an earlier try left. curl runs with
 * its output discarded; how far it is shows in the file. */
static void
download(const char *url, const char *part, const char *what, struct dl *d,
    int64_t size)
{
	const char *a[] = { CURL, "-sfL", "--retry", "3", "--speed-limit", "1",
	    "--speed-time", "60", "-C", "-", "-o", part, url, NULL };
	posix_spawn_file_actions_t fa;
	struct stat st;
	int64_t got = 0, last = -1, rate = 0;
	pid_t pid, w;
	int s = 0, e;

	posix_spawn_file_actions_init(&fa);
	posix_spawn_file_actions_addopen(&fa, 0, "/dev/null", O_RDONLY, 0);
	posix_spawn_file_actions_addopen(&fa, 1, "/dev/null", O_WRONLY, 0);
	posix_spawn_file_actions_addopen(&fa, 2, "/dev/null", O_WRONLY, 0);
	e = posix_spawn(&pid, a[0], &fa, NULL, (char *const *)a, environ);
	posix_spawn_file_actions_destroy(&fa);
	if (e != 0)
		sa_fail("failed", "%s: %s", a[0], strerror(e));
	for (;;) {
		while ((w = waitpid(pid, &s, WNOHANG)) == -1 && errno == EINTR)
			;
		got = stat(part, &st) == 0 ? st.st_size : 0;
		if (w != 0)
			break;
		if (sa_cancelled()) {
			(void)kill(pid, SIGTERM);
			while (waitpid(pid, &s, 0) == -1 && errno == EINTR)
				;
			sa_fail("cancelled", "Cancelled");
		}
		if (last >= 0) {
			int64_t r = got - last;

			rate = rate == 0 ? r : (rate * 6 + r * 4) / 10;
		}
		last = got;
		tick(d, what, got, size, rate);
		(void)usleep(1000000);
	}
	if (sa_cancelled())
		sa_fail("cancelled", "Cancelled");
	if (!WIFEXITED(s) || WEXITSTATUS(s) != 0)
		sa_fail("failed", "%s couldn't be downloaded. What arrived is kept "
		    "for next time.", what);
	tick(d, what, got, got, rate);
	d->done += got;
}

static bool
sum_ok(const char *path, const char *want)
{
	const char *a[] = { SHA256, "-q", path, NULL };
	struct sa_out o;
	bool ok = sa_run(a, &o) && strncmp(o.out, want, 64) == 0 &&
	    strlen(want) == 64;

	sa_out_free(&o);
	return (ok);
}

/* A file that must be whole before it's used: written aside, then renamed. */
static void
put_file(const char *path, const char *text)
{
	char tmp[MAXPATHLEN];
	size_t n = strlen(text);
	int fd;

	snprintf(tmp, sizeof(tmp), "%s.new", path);
	if ((fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC, 0644)) == -1 ||
	    write(fd, text, n) != (ssize_t)n || close(fd) == -1 ||
	    rename(tmp, path) == -1)
		sa_fail("failed", "%s: %s", path, strerror(errno));
}

static void
get_ipxe(void)
{
	const char *tgz = NETBOOT_DIR "/ipxe.tar.gz.part";
	struct dl d = { 1, 1, 0, 0 };
	char out[MAXPATHLEN], tmp[MAXPATHLEN];

	d.total = remote_size(IPXE_URL);
	download(IPXE_URL, tgz, "iPXE " IPXE_VERSION, &d, d.total);
	if (!sum_ok(tgz, IPXE_SHA256)) {
		(void)unlink(tgz);
		sa_fail("failed", "iPXE's download isn't the file it should be, "
		    "so it was deleted");
	}
	for (size_t i = 0; i < NIPXE; i++) {
		const char *a[] = { TAR, "-xzf", tgz, "-C", NETBOOT_DIR,
		    ipxe[i].member, NULL };

		sa_must("iPXE", a);
		snprintf(tmp, sizeof(tmp), NETBOOT_DIR "/%s", ipxe[i].member);
		snprintf(out, sizeof(out), NETBOOT_DIR "/%s", ipxe[i].file);
		if (chmod(tmp, 0644) == -1 || rename(tmp, out) == -1)
			sa_fail("failed", "%s: %s", out, strerror(errno));
	}
	(void)rmdir(NETBOOT_DIR "/ipxeboot/x86_64");
	(void)rmdir(NETBOOT_DIR "/ipxeboot/arm64");
	(void)rmdir(NETBOOT_DIR "/ipxeboot");
	(void)unlink(tgz);
	put_file(NETBOOT_DIR "/ipxe.version", IPXE_VERSION "\n");
}

struct image {
	char	name[128];	/* in the release */
	char	sum[65];
	int64_t	size;
	bool	need;
};

/* A line of the release's SHA256SUMS: only names built the way NextBSD's
 * are, since they go into a URL and a file name. */
static bool
sums_line(char *l, const char *edition, const char *arch, struct image *im)
{
	char pre[64];
	const char *name;
	size_t n;

	if (strspn(l, "0123456789abcdef") != 64 || l[64] != ' ')
		return (false);
	name = l + 64 + strspn(l + 64, " *");
	n = strlen(name);
	snprintf(pre, sizeof(pre), "NextBSD-%s-%s-",
	    strcmp(edition, "server") == 0 ? "Server" : "Desktop", arch);
	if (strncmp(name, pre, strlen(pre)) != 0 || n >= sizeof(im->name) ||
	    n < 5 || strcmp(name + n - 4, ".iso") != 0)
		return (false);
	for (const char *c = name; *c != '\0'; c++)
		if (!isalnum((unsigned char)*c) && strchr("-._", *c) == NULL)
			return (false);
	strlcpy(im->name, name, sizeof(im->name));
	strlcpy(im->sum, l, sizeof(im->sum));
	return (true);
}

/* Interrupted downloads. */
static void
delete_parts(void)
{
	const char *a[] = { "/usr/bin/find", NETBOOT_DIR, "-type", "f", "-name",
	    "NextBSD-*.part", "-delete", NULL };
	struct sa_out o;

	(void)sa_run(a, &o);
	sa_out_free(&o);
}

static void
turn_on(const char *edition)
{
	struct image im[NARCH];
	struct dl d = { 0, 0, 0, 0 };
	struct sa_out o;
	struct statvfs vf;
	struct stat st;
	char url[512], p[MAXPATHLEN], part[MAXPATHLEN], have[256], sum[80];
	char ifn[32], addr[64], **l;
	int64_t need = 0;
	bool conn;
	int n, step = 0, steps;

	if (stat(NETBOOTD, &st) == -1 || stat(NETBOOTD_JOB, &st) == -1)
		sa_fail("unsupported", "netbootd isn't installed");
	if (!sa_wired(ifn, sizeof(ifn), &conn) || !conn ||
	    !sa_ipv4(ifn, addr, sizeof(addr)))
		sa_fail("no-ethernet", "This computer has no connected Ethernet. "
		    "Computers can only start from it over a wired network.");
	if (mkdir(NETBOOT_DIR, 0755) == -1 && errno != EEXIST)
		sa_fail("failed", "%s: %s", NETBOOT_DIR, strerror(errno));
	sa_job_begin();
	memset(im, 0, sizeof(im));

	steps = have_ipxe() ? 3 : 4;
	sa_step("look", ++step, steps, "Look for the newest NextBSD");
	snprintf(url, sizeof(url), NETBOOT_RELEASES "/continuous-%s/SHA256SUMS",
	    edition);
	{
		const char *a[] = { CURL, "-sfL", "-m", "60", url, NULL };

		if (!sa_run(a, &o))
			sa_fail("failed", "NextBSD's downloads can't be reached. "
			    "Is this computer connected to the internet?");
	}
	l = sa_lines(o.out, &n);
	for (size_t i = 0; i < NARCH; i++) {
		for (int k = 0; k < n; k++)
			if (sums_line(l[k], edition, arches[i], &im[i]))
				break;
		if (im[i].name[0] == '\0')
			continue;
		im[i].need = !image_read(arches[i], have, sizeof(have), sum,
		    sizeof(sum)) || strcmp(have, im[i].name) != 0 ||
		    strcmp(sum, im[i].sum) != 0;
		if (!im[i].need)
			continue;
		snprintf(url, sizeof(url), NETBOOT_RELEASES "/continuous-%s/%s",
		    edition, im[i].name);
		im[i].size = remote_size(url);
		d.total += im[i].size;
		d.of++;
		snprintf(part, sizeof(part), NETBOOT_DIR "/%s.part", im[i].name);
		need += im[i].size - (stat(part, &st) == 0 ? st.st_size : 0);
	}
	free(l);
	sa_out_free(&o);
	if (im[0].name[0] == '\0' && im[1].name[0] == '\0')
		sa_fail("failed", "The release has no NextBSD ISO");
	/* The old ISO stays until the new one is whole. */
	if (statvfs(NETBOOT_DIR, &vf) == 0 && need + 256 * 1024 * 1024LL >
	    (int64_t)vf.f_bavail * (int64_t)vf.f_frsize)
		sa_fail("no-space", "This needs %jd MB of free space",
		    (intmax_t)(need / 1048576 + 256));

	if (steps == 4) {
		sa_step("ipxe", ++step, steps, "Download iPXE");
		get_ipxe();
	}
	sa_step("download", ++step, steps, "Download NextBSD");
	for (size_t i = 0; i < NARCH; i++) {
		char line[256];

		if (!im[i].need)
			continue;
		d.n++;
		snprintf(url, sizeof(url), NETBOOT_RELEASES "/continuous-%s/%s",
		    edition, im[i].name);
		snprintf(part, sizeof(part), NETBOOT_DIR "/%s.part", im[i].name);
		download(url, part, im[i].name, &d, im[i].size);
		if (!sum_ok(part, im[i].sum)) {
			(void)unlink(part);
			sa_fail("failed", "%s didn't arrive as it should, so it was "
			    "deleted. Try again.", im[i].name);
		}
		snprintf(p, sizeof(p), NETBOOT_DIR "/NextBSD-%s.iso", arches[i]);
		if (chmod(part, 0644) == -1 || rename(part, p) == -1)
			sa_fail("failed", "%s: %s", p, strerror(errno));
		strlcat(p, ".name", sizeof(p));
		snprintf(line, sizeof(line), "%s %s\n", im[i].sum, im[i].name);
		put_file(p, line);
	}
	/* An architecture this edition no longer has: not the other one's. */
	for (size_t i = 0; i < NARCH; i++)
		if (im[i].name[0] == '\0') {
			snprintf(p, sizeof(p), NETBOOT_DIR "/NextBSD-%s.iso",
			    arches[i]);
			(void)unlink(p);
			strlcat(p, ".name", sizeof(p));
			(void)unlink(p);
		}
	delete_parts();		/* of versions since replaced */
	sa_step("start", ++step, steps, "Turn on Network Boot");
	launchd("load");
	for (int i = 0; i < 10 && !serving(); i++)
		(void)usleep(500000);
	if (!serving())
		sa_fail("failed", "Network Boot didn't start. Another program may be "
		    "answering DHCP on this computer; see /var/log/netbootd.log.");
	status();
}

static void
delete_all(void)
{
	static const char *const extra[] = { "ipxe.version", "ipxe.tar.gz.part" };
	char p[MAXPATHLEN];

	for (size_t i = 0; i < NARCH; i++) {
		snprintf(p, sizeof(p), NETBOOT_DIR "/NextBSD-%s.iso", arches[i]);
		(void)unlink(p);
		strlcat(p, ".name", sizeof(p));
		(void)unlink(p);
	}
	for (size_t i = 0; i < NIPXE; i++) {
		snprintf(p, sizeof(p), NETBOOT_DIR "/%s", ipxe[i].file);
		(void)unlink(p);
	}
	for (size_t i = 0; i < 2; i++) {
		snprintf(p, sizeof(p), NETBOOT_DIR "/%s", extra[i]);
		(void)unlink(p);
	}
	delete_parts();
	(void)rmdir(NETBOOT_DIR);
}

void
cmd_netboot(int argc, char **argv)
{
	if (argc == 1 && strcmp(argv[0], "status") == 0) {
		status();
		return;
	}
	if (argc == 2 && strcmp(argv[0], "on") == 0) {
		if (strcmp(argv[1], "desktop") != 0 &&
		    strcmp(argv[1], "server") != 0)
			sa_usage("on takes desktop or server");
		turn_on(argv[1]);
		return;
	}
	if (argc == 1 && (strcmp(argv[0], "off") == 0 ||
	    strcmp(argv[0], "remove") == 0)) {
		launchd("unload");
		if (argv[0][0] == 'r')
			delete_all();
		status();
		return;
	}
	sa_usage("usage: serveradmin netboot status | on desktop|server | off | "
	    "remove");
}
