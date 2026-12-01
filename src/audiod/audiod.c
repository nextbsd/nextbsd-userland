/*-
 * Copyright (c) 2026, Joseph Maloney
 * SPDX-License-Identifier: BSD-2-Clause
 *
 * audiod: NextBSD's system mixer (nextbsd/nextbsd#781).
 *
 * FreeBSD's /dev/dsp follows one kernel default (hw.snd.default_unit) for
 * playing and recording alike, and a change reaches only programs that
 * open the device afterwards. audiod runs base's virtual_oss as the one
 * mixer behind /dev/dsp, playing to the chosen output and recording from
 * the chosen input, which may be different devices (HDMI out, a webcam's
 * microphone in), and switches either through the mixer's control device
 * while programs keep their streams.
 *
 *   choice     /Local/Library/Preferences/org.nextbsd.audio.plist, keys
 *              Output and Input: a device's stable name, its /dev/sndstat
 *              description plus "#n" when several share it (four NVIDIA
 *              HDMI outputs). pcm numbers move as USB devices come and go,
 *              names don't. SettingsHelper writes it and posts
 *              org.nextbsd.audio.prefs.
 *   fallback   a chosen device that isn't there (a USB interface
 *              unplugged) gives way to the built-in one: the device the
 *              kernel picked as its default at boot, recorded in
 *              /var/run/audiod.builtin by audiod's first start (later
 *              ones read it, since audiod moves the default). When the
 *              chosen one comes back, audiod goes back to it.
 *   devices    /dev/sndstat, read again every two seconds: kernel devices
 *              (pcmN) and userspace ones (dsp.btN, a Bluetooth headset's
 *              mixer). Our own /dev/dsp is left out.
 *   mixer      /usr/sbin/virtual_oss -S -C 2 -c 2 -r 48000 -b 16 -s 8ms
 *                -P <output> -R <input> -d dsp -t dsp.ctl
 *              -d dsp takes /dev/dsp (virtual_oss turns
 *              hw.snd.basename_clone off, and on again as it exits).
 *              Restarted with a backoff if it exits. A change is
 *              virtual_oss_cmd /dev/dsp.ctl -P ... -R ...
 *   mixer dev  hw.snd.default_unit follows the output, so /dev/mixer is
 *              the output's mixer.
 *   published  /var/run/audiod.plist (Output, Input, and their devices),
 *              then notify(3) org.nextbsd.audio.route, for Sound.app and
 *              the Dock.
 */

#include <sys/types.h>
#include <sys/stat.h>
#include <sys/sysctl.h>
#include <sys/wait.h>

#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <spawn.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include <CoreFoundation/CoreFoundation.h>
#include <dispatch/dispatch.h>
#include <notify.h>

extern char **environ;

#define	PREFS_PATH	"/Local/Library/Preferences/org.nextbsd.audio.plist"
#define	STATE_PATH	"/var/run/audiod.plist"
#define	BOOT_UNIT_PATH	"/var/run/audiod.builtin"
#define	PREFS_NOTIFY	"org.nextbsd.audio.prefs"
#define	ROUTE_NOTIFY	"org.nextbsd.audio.route"
#define	MIXER		"/usr/sbin/virtual_oss"
#define	MIXER_CMD	"/usr/sbin/virtual_oss_cmd"
#define	MIXER_CTL	"/dev/dsp.ctl"
#define	SCAN_SECONDS	2
#define	RESTART_MIN_MS	500
#define	RESTART_MAX_MS	30000
#define	MAX_DEVICES	32

struct device {
	char	ident[32];	/* "pcm7", "dsp.bt0" */
	char	desc[160];	/* "Focusrite Scarlett Solo USB" */
	char	name[176];	/* desc, plus " #n" for the nth of a kind */
	char	dsp[64];	/* "/dev/dsp7" */
	int	unit;		/* pcm unit; -1 for a userspace device */
	bool	play;
	bool	record;
};

static struct device	devs[MAX_DEVICES];
static int		ndevs;
static int		boot_unit = -1;	/* the kernel's default at start */
static char		want_out[176], want_in[176];	/* from the prefs */
static char		cur_out[64], cur_in[64];	/* the mixer's, dsp paths */
static char		cur_out_name[176], cur_in_name[176];
static pid_t		mixer_pid = -1;
static dispatch_source_t mixer_src;
static int		restart_ms = RESTART_MIN_MS;
static bool		stopping;

static void	resolve_and_apply(const char *why);
static int	builtin_unit(void);

static void
xlog(const char *fmt, ...)
{
	char ts[32];
	time_t now = time(NULL);
	va_list ap;

	strftime(ts, sizeof(ts), "%Y-%m-%d %H:%M:%S", localtime(&now));
	fprintf(stderr, "%s audiod[%d] ", ts, getpid());
	va_start(ap, fmt);
	vfprintf(stderr, fmt, ap);
	va_end(ap);
	fputc('\n', stderr);
	fflush(stderr);
}

/* ---- devices (/dev/sndstat) ---- */

/*
 * "pcm7: <Focusrite Scarlett Solo USB> (play/rec) default" and, under
 * "Installed devices from userspace:", "dsp.bt0: <...> (play)".
 */
static int
scan_devices(struct device *out, int max)
{
	char line[512], *lt, *gt, *colon, *mode;
	FILE *f;
	int n = 0, i, same, np, nr;

	if ((f = fopen("/dev/sndstat", "r")) == NULL)
		return (0);
	while (fgets(line, sizeof(line), f) != NULL && n < max) {
		struct device *d = &out[n];

		if (line[0] == ' ' || line[0] == '\t' ||
		    (colon = strchr(line, ':')) == NULL ||
		    (lt = strchr(colon, '<')) == NULL ||
		    (gt = strrchr(lt, '>')) == NULL)
			continue;
		memset(d, 0, sizeof(*d));
		*colon = '\0';
		if (strcmp(line, "dsp") == 0)	/* our own mixer */
			continue;
		strlcpy(d->ident, line, sizeof(d->ident));
		*gt = '\0';
		strlcpy(d->desc, lt + 1, sizeof(d->desc));
		/* "(play/rec)", or with hw.snd.verbose "(1p:1v/1r:0v)" */
		mode = strchr(gt + 1, '(');
		if (mode != NULL && sscanf(mode, "(%dp:%*dv/%dr:", &np,
		    &nr) == 2) {
			d->play = np > 0;
			d->record = nr > 0;
		} else {
			d->play = mode != NULL && strstr(mode, "play") != NULL;
			d->record = mode != NULL && strstr(mode, "rec") != NULL;
		}
		if (strncmp(d->ident, "pcm", 3) == 0) {
			d->unit = atoi(d->ident + 3);
			snprintf(d->dsp, sizeof(d->dsp), "/dev/dsp%d", d->unit);
		} else {
			d->unit = -1;
			snprintf(d->dsp, sizeof(d->dsp), "/dev/%s", d->ident);
		}
		if (!d->play && !d->record)
			continue;
		/* "NVIDIA (HDMI/DP 8ch)" four times: name the 2nd "#2" */
		for (same = 0, i = 0; i < n; i++)
			if (strcmp(out[i].desc, d->desc) == 0)
				same++;
		if (same == 0)
			strlcpy(d->name, d->desc, sizeof(d->name));
		else
			snprintf(d->name, sizeof(d->name), "%s #%d", d->desc,
			    same + 1);
		n++;
	}
	fclose(f);
	return (n);
}

static const struct device *
find_by_name(const char *name, bool play)
{
	int i;

	if (name[0] == '\0')
		return (NULL);
	for (i = 0; i < ndevs; i++)
		if ((play ? devs[i].play : devs[i].record) &&
		    strcmp(devs[i].name, name) == 0)
			return (&devs[i]);
	return (NULL);
}

static const struct device *
find_by_unit(int unit, bool play)
{
	int i;

	for (i = 0; i < ndevs; i++)
		if (devs[i].unit == unit && unit >= 0 &&
		    (play ? devs[i].play : devs[i].record))
			return (&devs[i]);
	return (NULL);
}

static const struct device *
first(bool play)
{
	int i;

	for (i = 0; i < ndevs; i++)
		if (play ? devs[i].play : devs[i].record)
			return (&devs[i]);
	return (NULL);
}

/* The chosen device if it's there, else the built-in one, else any. */
static const struct device *
pick(const char *want, bool play)
{
	const struct device *d;

	if ((d = find_by_name(want, play)) != NULL)
		return (d);
	if ((d = find_by_unit(boot_unit, play)) != NULL)
		return (d);
	return (first(play));
}

/* ---- preferences ---- */

static void
read_prefs(void)
{
	CFDataRef data = NULL;
	CFPropertyListRef plist = NULL;
	CFStringRef s;
	char buf[8192];
	ssize_t len;
	int fd;

	want_out[0] = want_in[0] = '\0';
	if ((fd = open(PREFS_PATH, O_RDONLY)) < 0)
		return;
	len = read(fd, buf, sizeof(buf));
	close(fd);
	if (len <= 0)
		return;
	data = CFDataCreate(NULL, (const UInt8 *)buf, len);
	if (data != NULL)
		plist = CFPropertyListCreateWithData(NULL, data,
		    kCFPropertyListImmutable, NULL, NULL);
	if (plist != NULL && CFGetTypeID(plist) == CFDictionaryGetTypeID()) {
		s = CFDictionaryGetValue(plist, CFSTR("Output"));
		if (s != NULL && CFGetTypeID(s) == CFStringGetTypeID())
			CFStringGetCString(s, want_out, sizeof(want_out),
			    kCFStringEncodingUTF8);
		s = CFDictionaryGetValue(plist, CFSTR("Input"));
		if (s != NULL && CFGetTypeID(s) == CFStringGetTypeID())
			CFStringGetCString(s, want_in, sizeof(want_in),
			    kCFStringEncodingUTF8);
	}
	if (plist != NULL)
		CFRelease(plist);
	if (data != NULL)
		CFRelease(data);
}

/* ---- the published state ---- */

static void
xml_escape(FILE *f, const char *s)
{
	for (; *s != '\0'; s++)
		switch (*s) {
		case '&': fputs("&amp;", f); break;
		case '<': fputs("&lt;", f); break;
		case '>': fputs("&gt;", f); break;
		default: fputc(*s, f); break;
		}
}

static void
publish(void)
{
	char tmp[] = STATE_PATH ".XXXXXX";
	FILE *f;
	int fd;

	if ((fd = mkstemp(tmp)) < 0)
		return;
	fchmod(fd, 0644);
	f = fdopen(fd, "w");
	fputs("<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
	    "<!DOCTYPE plist PUBLIC \"-//Apple//DTD PLIST 1.0//EN\" "
	    "\"http://www.apple.com/DTDs/PropertyList-1.0.dtd\">\n"
	    "<plist version=\"1.0\">\n<dict>\n", f);
	fputs("\t<key>Output</key>\n\t<string>", f);
	xml_escape(f, cur_out_name);
	fputs("</string>\n\t<key>OutputDevice</key>\n\t<string>", f);
	xml_escape(f, cur_out);
	fputs("</string>\n\t<key>Input</key>\n\t<string>", f);
	xml_escape(f, cur_in_name);
	fputs("</string>\n\t<key>InputDevice</key>\n\t<string>", f);
	xml_escape(f, cur_in);
	fputs("</string>\n</dict>\n</plist>\n", f);
	fclose(f);
	rename(tmp, STATE_PATH);
	notify_post(ROUTE_NOTIFY);
}

/* ---- the mixer ---- */

static int
run_wait(char *const argv[])
{
	pid_t pid;
	int status;

	if (posix_spawn(&pid, argv[0], NULL, NULL, argv, environ) != 0)
		return (-1);
	while (waitpid(pid, &status, 0) < 0 && errno == EINTR)
		;
	return (WIFEXITED(status) ? WEXITSTATUS(status) : -1);
}

static void
set_default_unit(int unit)
{
	int cur;
	size_t len = sizeof(cur);

	if (unit < 0 ||
	    sysctlbyname("hw.snd.default_unit", &cur, &len, NULL, 0) != 0 ||
	    cur == unit)
		return;
	if (sysctlbyname("hw.snd.default_unit", NULL, NULL, &unit,
	    sizeof(unit)) != 0)
		xlog("hw.snd.default_unit=%d: %s", unit, strerror(errno));
}

static void mixer_start(void);

static void
mixer_exited(void)
{
	int status = 0;

	waitpid(mixer_pid, &status, WNOHANG);
	dispatch_source_cancel(mixer_src);
	dispatch_release(mixer_src);
	mixer_src = NULL;
	mixer_pid = -1;
	if (stopping)
		return;
	xlog("mixer exited (status 0x%x); again in %d ms", status, restart_ms);
	dispatch_after(dispatch_time(DISPATCH_TIME_NOW,
	    (int64_t)restart_ms * NSEC_PER_MSEC), dispatch_get_main_queue(), ^{
		if (mixer_pid < 0)
			resolve_and_apply("restart");
	});
	restart_ms = restart_ms * 2 > RESTART_MAX_MS ? RESTART_MAX_MS :
	    restart_ms * 2;
}

static void
mixer_start(void)
{
	char *argv[] = { MIXER, "-S", "-C", "2", "-c", "2", "-r", "48000",
	    "-b", "16", "-s", "8ms", "-P", cur_out, "-R", cur_in,
	    "-d", "dsp", "-t", "dsp.ctl", NULL };

	if (posix_spawn(&mixer_pid, MIXER, NULL, NULL, argv, environ) != 0) {
		xlog("can't start %s: %s", MIXER, strerror(errno));
		mixer_pid = -1;
		return;
	}
	xlog("mixer %d: output %s (%s), input %s (%s)", mixer_pid, cur_out,
	    cur_out_name, cur_in, cur_in_name);
	mixer_src = dispatch_source_create(DISPATCH_SOURCE_TYPE_PROC,
	    (uintptr_t)mixer_pid, DISPATCH_PROC_EXIT,
	    dispatch_get_main_queue());
	dispatch_source_set_event_handler(mixer_src, ^{ mixer_exited(); });
	dispatch_resume(mixer_src);
	/* healthy after a while: the next failure starts the backoff again */
	dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 10 * NSEC_PER_SEC),
	    dispatch_get_main_queue(), ^{
		if (mixer_pid > 0)
			restart_ms = RESTART_MIN_MS;
	});
}

/* Switch the running mixer; restart it if that fails. */
static void
mixer_switch(const char *out, const char *in)
{
	char *argv[] = { MIXER_CMD, MIXER_CTL, "-P", (char *)out, "-R",
	    (char *)in, NULL };

	if (run_wait(argv) == 0)
		return;
	xlog("%s failed; restarting the mixer", MIXER_CMD);
	if (mixer_pid > 0)
		kill(mixer_pid, SIGTERM);	/* mixer_exited restarts it */
}

/*
 * Work out the output and input (the chosen ones if they're there) and
 * make the mixer use them.
 */
static void
resolve_and_apply(const char *why)
{
	const struct device *o, *i;
	char out[64], in[64], out_name[176], in_name[176];
	bool changed;

	ndevs = scan_devices(devs, MAX_DEVICES);
	o = pick(want_out, true);
	i = pick(want_in, false);
	/*
	 * No device at all (a VM without sound): no mixer, and /dev/dsp is
	 * the kernel's, as without audiod; one appearing starts it. A mixer
	 * that's running keeps /dev/dsp on /dev/null until one is back, so
	 * programs that have it open carry on (silence). Only inputs (a
	 * webcam, no speakers): the mixer plays to /dev/null.
	 */
	if (o == NULL && i == NULL && mixer_pid < 0)
		return;
	strlcpy(out, o != NULL ? o->dsp : "/dev/null", sizeof(out));
	strlcpy(out_name, o != NULL ? o->name : "", sizeof(out_name));
	strlcpy(in, i != NULL ? i->dsp : "/dev/null", sizeof(in));
	strlcpy(in_name, i != NULL ? i->name : "", sizeof(in_name));
	changed = strcmp(out, cur_out) != 0 || strcmp(in, cur_in) != 0 ||
	    strcmp(out_name, cur_out_name) != 0 ||
	    strcmp(in_name, cur_in_name) != 0;
	if (!changed && mixer_pid > 0)
		return;
	if (changed)
		xlog("%s: output %s (%s)%s, input %s (%s)%s", why, out,
		    out_name, o == NULL || find_by_name(want_out, true) == o ? "" :
		    want_out[0] ? " [fallback]" : "", in, in_name,
		    i != NULL && find_by_name(want_in, false) == i ? "" :
		    want_in[0] ? " [fallback]" : "");
	if (o != NULL)
		set_default_unit(o->unit);
	if (mixer_pid > 0 && (strcmp(out, cur_out) != 0 ||
	    strcmp(in, cur_in) != 0))
		mixer_switch(out, in);
	strlcpy(cur_out, out, sizeof(cur_out));
	strlcpy(cur_in, in, sizeof(cur_in));
	strlcpy(cur_out_name, out_name, sizeof(cur_out_name));
	strlcpy(cur_in_name, in_name, sizeof(cur_in_name));
	if (mixer_pid < 0)
		mixer_start();
	publish();
}

/* ---- main ---- */

/*
 * The kernel's default unit at boot. audiod moves hw.snd.default_unit to
 * the output, so a restart (launchd's KeepAlive) can't read it back: the
 * first start of a boot records it in /var/run, which boot clears.
 */
static int
builtin_unit(void)
{
	char buf[16];
	size_t len;
	ssize_t n;
	int fd, unit = -1;

	if ((fd = open(BOOT_UNIT_PATH, O_RDONLY)) >= 0) {
		n = read(fd, buf, sizeof(buf) - 1);
		close(fd);
		if (n > 0) {
			buf[n] = '\0';
			return (atoi(buf));
		}
	}
	len = sizeof(unit);
	if (sysctlbyname("hw.snd.default_unit", &unit, &len, NULL, 0) != 0)
		return (-1);
	if ((fd = open(BOOT_UNIT_PATH, O_WRONLY | O_CREAT | O_TRUNC,
	    0644)) >= 0) {
		n = snprintf(buf, sizeof(buf), "%d\n", unit);
		(void)write(fd, buf, (size_t)n);
		close(fd);
	}
	return (unit);
}

static void
on_term(void)
{
	stopping = true;
	if (mixer_pid > 0) {
		kill(mixer_pid, SIGTERM);	/* gives /dev/dsp back */
		waitpid(mixer_pid, NULL, 0);
	}
	unlink(STATE_PATH);
	exit(0);
}

int
main(void)
{
	dispatch_source_t scan, sig;
	int token;

	signal(SIGTERM, SIG_IGN);
	signal(SIGPIPE, SIG_IGN);
	boot_unit = builtin_unit();
	xlog("starting; the built-in device is pcm%d", boot_unit);

	read_prefs();
	resolve_and_apply("start");

	notify_register_dispatch(PREFS_NOTIFY, &token,
	    dispatch_get_main_queue(), ^(int t) {
		(void)t;
		read_prefs();
		resolve_and_apply("preferences");
	});
	scan = dispatch_source_create(DISPATCH_SOURCE_TYPE_TIMER, 0, 0,
	    dispatch_get_main_queue());
	dispatch_source_set_timer(scan, dispatch_time(DISPATCH_TIME_NOW,
	    SCAN_SECONDS * NSEC_PER_SEC), SCAN_SECONDS * NSEC_PER_SEC,
	    NSEC_PER_SEC / 4);
	dispatch_source_set_event_handler(scan, ^{
		resolve_and_apply("devices");
	});
	dispatch_resume(scan);
	sig = dispatch_source_create(DISPATCH_SOURCE_TYPE_SIGNAL, SIGTERM, 0,
	    dispatch_get_main_queue());
	dispatch_source_set_event_handler(sig, ^{ on_term(); });
	dispatch_resume(sig);
	dispatch_main();
}
