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
 *   devices    /dev/sndstat: kernel devices (pcmN) and userspace ones
 *              (dsp.btN, a Bluetooth headset's mixer). Our own /dev/dsp is
 *              left out. It is read again only when something changes,
 *              never on a timer (nextbsd/nextbsd#1122): IOKit tells audiod
 *              when a pcm device attaches or detaches (first-match and
 *              terminated notifications on the kernel registry's "pcm"
 *              entries, as coreaudiod watches IOAudioEngine), when a
 *              display is plugged or unplugged (general interest on each
 *              IOFramebuffer: an HDMI pcm's "connected" follows it), and
 *              SCDynamicStore tells it when bluetoothd's headsets change.
 *   empty      an output whose dev.pcm.N.connected is 0 (an HDMI port
 *              with no display, Raspberry Pi 5) is neither chosen,
 *              built-in nor a fallback while an output that is connected
 *              exists; it is used again once a display is plugged in.
 *              Units without that sysctl count as connected. A display
 *              hotplug is a kIOMessageServicePropertyChange on the GPU's
 *              IOFramebuffer entry, and audiod looks again then.
 *   headsets   bluetoothd runs a mixer per headset and publishes it in
 *              State:/Bluetooth/Device/<addr>/Audio (Node "dsp.btN",
 *              HandsFree); the device's Name names it. With bluetoothd's
 *              AutoSwitchAudio (State:/Bluetooth, on unless turned off) a
 *              headset that connects becomes the output until it goes or
 *              a preference changes; then the chosen output is back.
 *              bluetoothd leaves /dev/dsp to audiod while audiod runs.
 *   mic        a headset with hands-free is an input too. Its microphone
 *              works only over HFP, which also turns its playback into
 *              call audio, so audiod asks for HFP (bluetooth(8) audio
 *              <addr> hfp) only while the headset is the input, and for
 *              A2DP again when it no longer is (nextbsd/nextbsd#784).
 *   mixer      /usr/sbin/virtual_oss -S -C 2 -c 2 -r 48000 -b 16 -s 16ms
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
#include <IOKit/IOKitLib.h>
#include <IOKit/IOMessage.h>
#include <SystemConfiguration/SystemConfiguration.h>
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
/* The kernel registry's class for a newbus sound device (pcmN). */
#define	PCM_CLASS	"pcm"
/* The GPU's display entry; connector hotplug arrives as property changes. */
#define	FB_CLASS	"IOFramebuffer"
/*
 * bluetoothd names a headset's mixer in the store before virtual_oss has
 * added it to /dev/sndstat. When that happens audiod looks again after
 * HEADSET_RETRY_MS, at most HEADSET_RETRIES times: a short, bounded wait
 * for one arrival, not a timer that runs while idle.
 */
#define	HEADSET_RETRY_MS	250
#define	HEADSET_RETRIES		20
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
	bool	connected;	/* dev.pcm.N.connected, true if it has none */
};

static struct device	devs[MAX_DEVICES];
static int		ndevs;
static bool		skip_empty;	/* a connected output exists */
static int		boot_unit = -1;	/* the kernel's default at start */
static char		want_out[176], want_in[176];	/* from the prefs */
static char		cur_out[64], cur_in[64];	/* the mixer's, dsp paths */
static char		cur_out_name[176], cur_in_name[176];
static pid_t		mixer_pid = -1;
static dispatch_source_t mixer_src;
static int		restart_ms = RESTART_MIN_MS;
static bool		stopping;

/* Bluetooth headsets (bluetoothd's mixers) */
#define	MAX_HEADSETS	8
struct headset {
	char	node[32];	/* "dsp.bt0" */
	char	name[160];	/* "Joseph's Beats Studio Pro" */
	char	addr[24];	/* "F8:73:DF:DF:1F:E9" */
	bool	handsfree;	/* hands-free is up: it can record */
	bool	hfp;		/* its audio is on HFP now */
};
static struct headset	heads[MAX_HEADSETS];
static int		nheads;
static bool		autoswitch = true;
static char		seen_bt[MAX_HEADSETS][32];	/* last scan's dsp.btN */
static int		nseen_bt;
static char		auto_node[32];	/* the headset we switched to */
static char		hfp_node[32];	/* the headset we put on HFP */
static char		hfp_addr[24];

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

/* ---- Bluetooth headsets (bluetoothd's dynamic store) ---- */

static bool
cf_cstr(CFTypeRef v, char *buf, size_t len)
{
	return (v != NULL && CFGetTypeID(v) == CFStringGetTypeID() &&
	    CFStringGetCString(v, buf, (CFIndex)len, kCFStringEncodingUTF8));
}

static bool
cf_true(CFTypeRef v)
{
	return (v != NULL && CFGetTypeID(v) == CFBooleanGetTypeID() &&
	    CFBooleanGetValue(v));
}

/*
 * Each headset bluetoothd plays to: its mixer node, the device's name and
 * whether it has a microphone now. And AutoSwitchAudio. No bluetoothd: no
 * headsets.
 */
static void
read_headsets(void)
{
	static SCDynamicStoreRef store;
	CFArrayRef pats = NULL;
	CFDictionaryRef all = NULL, bt;
	CFStringRef pat[2];
	CFIndex i, n;
	const void **keys = NULL, **vals = NULL;

	nheads = 0;
	if (store == NULL)
		store = SCDynamicStoreCreate(NULL, CFSTR("audiod"), NULL, NULL);
	if (store == NULL)
		return;
	pat[0] = CFSTR("State:/Bluetooth/Device/[^/]+/Audio");
	pat[1] = CFSTR("State:/Bluetooth/Device/[^/]+");
	pats = CFArrayCreate(NULL, (const void **)pat, 2,
	    &kCFTypeArrayCallBacks);
	if (pats == NULL)
		return;
	all = SCDynamicStoreCopyMultiple(store, NULL, pats);
	CFRelease(pats);
	bt = SCDynamicStoreCopyValue(store, CFSTR("State:/Bluetooth"));
	autoswitch = true;
	if (bt != NULL && CFGetTypeID(bt) == CFDictionaryGetTypeID()) {
		CFTypeRef v = CFDictionaryGetValue(bt,
		    CFSTR("AutoSwitchAudio"));

		if (v != NULL && CFGetTypeID(v) == CFBooleanGetTypeID())
			autoswitch = CFBooleanGetValue(v);
	}
	if (bt != NULL)
		CFRelease(bt);
	if (all == NULL)
		return;
	n = CFDictionaryGetCount(all);
	keys = calloc((size_t)n + 1, sizeof(*keys));
	vals = calloc((size_t)n + 1, sizeof(*vals));
	if (keys == NULL || vals == NULL)
		goto out;
	CFDictionaryGetKeysAndValues(all, keys, vals);
	for (i = 0; i < n && nheads < MAX_HEADSETS; i++) {
		struct headset *h = &heads[nheads];
		CFDictionaryRef a = vals[i], dev;
		CFStringRef dkey;
		char key[256], role[16];
		size_t kl;

		if (!cf_cstr(keys[i], key, sizeof(key)) ||
		    (kl = strlen(key)) < 6 || strcmp(key + kl - 6, "/Audio") != 0 ||
		    CFGetTypeID(a) != CFDictionaryGetTypeID())
			continue;
		if (!cf_true(CFDictionaryGetValue(a, CFSTR("Active"))) ||
		    !cf_cstr(CFDictionaryGetValue(a, CFSTR("Role")), role,
		    sizeof(role)) || strcmp(role, "Source") != 0 ||
		    !cf_cstr(CFDictionaryGetValue(a, CFSTR("Node")), h->node,
		    sizeof(h->node)) || strncmp(h->node, "dsp.bt", 6) != 0)
			continue;
		h->handsfree = cf_true(CFDictionaryGetValue(a,
		    CFSTR("HandsFree")));
		h->hfp = cf_cstr(CFDictionaryGetValue(a, CFSTR("Route")), role,
		    sizeof(role)) && strcmp(role, "HFP") == 0;
		h->name[0] = h->addr[0] = '\0';
		key[kl - 6] = '\0';
		dkey = CFStringCreateWithCString(NULL, key,
		    kCFStringEncodingUTF8);
		dev = dkey != NULL ? CFDictionaryGetValue(all, dkey) : NULL;
		if (dkey != NULL)
			CFRelease(dkey);
		if (dev != NULL && CFGetTypeID(dev) == CFDictionaryGetTypeID()) {
			(void)cf_cstr(CFDictionaryGetValue(dev, CFSTR("Name")),
			    h->name, sizeof(h->name));
			(void)cf_cstr(CFDictionaryGetValue(dev,
			    CFSTR("Address")), h->addr, sizeof(h->addr));
		}
		if (h->name[0] == '\0')
			strlcpy(h->name, "Bluetooth Headphones", sizeof(h->name));
		nheads++;
	}
out:
	free(keys);
	free(vals);
	CFRelease(all);
}

static const struct headset *
headset_for(const char *node)
{
	int i;

	for (i = 0; i < nheads; i++)
		if (strcmp(heads[i].node, node) == 0)
			return (&heads[i]);
	return (NULL);
}

/* ---- devices (/dev/sndstat) ---- */

/*
 * The Pi 5's vc4 HDMI driver registers a pcm for each port whether or not
 * a display is there; only this sysctl says which one has speakers behind
 * it. Drivers without it are taken at their word.
 */
static bool
unit_connected(int unit)
{
	char oid[64];
	int v;
	size_t len = sizeof(v);

	if (unit < 0)
		return (true);
	snprintf(oid, sizeof(oid), "dev.pcm.%d.connected", unit);
	if (sysctlbyname(oid, &v, &len, NULL, 0) != 0)
		return (true);
	return (v != 0);
}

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
		if (strncmp(d->ident, "dsp.bt", 6) == 0) {
			/*
			 * A headset's mixer says "virtual_oss device" and
			 * (play/rec) whatever it carries: name it and say
			 * what it does from bluetoothd. One bluetoothd isn't
			 * publishing (stopping) is left out.
			 */
			const struct headset *h = headset_for(d->ident);

			if (h == NULL)
				continue;
			strlcpy(d->desc, h->name, sizeof(d->desc));
			d->play = true;
			d->record = h->handsfree && h->addr[0] != '\0';
		}
		if (strncmp(d->ident, "pcm", 3) == 0) {
			d->unit = atoi(d->ident + 3);
			snprintf(d->dsp, sizeof(d->dsp), "/dev/dsp%d", d->unit);
			d->connected = unit_connected(d->unit);
		} else {
			d->unit = -1;
			d->connected = true;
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

/*
 * Whether empty outputs are skipped this scan, and a log line for each
 * unit whose port empties or fills, so audiod.log tells why one is passed
 * over without repeating it every scan.
 */
static void
note_connected(void)
{
	static uint64_t logged;	/* units logged as empty */
	uint64_t now = 0;
	int i;

	skip_empty = false;
	for (i = 0; i < ndevs; i++)
		if (devs[i].play && devs[i].connected)
			skip_empty = true;
	for (i = 0; i < ndevs; i++) {
		const struct device *d = &devs[i];

		if (!d->play || d->unit < 0 || d->unit >= 64)
			continue;
		if (!d->connected)
			now |= (uint64_t)1 << d->unit;
		if (((now ^ logged) & ((uint64_t)1 << d->unit)) == 0)
			continue;
		if (!d->connected)
			xlog("%s (%s): dev.pcm.%d.connected is 0, nothing on "
			    "its port; %s", d->ident, d->name, d->unit,
			    skip_empty ? "skipped as an output" :
			    "no output is connected, so not skipped");
		else
			xlog("%s (%s): dev.pcm.%d.connected is 1 again",
			    d->ident, d->name, d->unit);
	}
	logged = now;
}

/* An output with nothing on its port only when there's no other. */
static bool
usable(const struct device *d, bool play)
{
	if (!play)
		return (d->record);
	return (d->play && (d->connected || !skip_empty));
}

static const struct device *
find_by_name(const char *name, bool play)
{
	int i;

	if (name[0] == '\0')
		return (NULL);
	for (i = 0; i < ndevs; i++)
		if (usable(&devs[i], play) && strcmp(devs[i].name, name) == 0)
			return (&devs[i]);
	return (NULL);
}

static const struct device *
find_by_unit(int unit, bool play)
{
	int i;

	for (i = 0; i < ndevs; i++)
		if (devs[i].unit == unit && unit >= 0 &&
		    usable(&devs[i], play))
			return (&devs[i]);
	return (NULL);
}

static const struct device *
first(bool play)
{
	int i;

	for (i = 0; i < ndevs; i++)
		if (usable(&devs[i], play))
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
	    /*
	     * 16 ms blocks, as a headset's mixer (bluetoothd, -s 768): a
	     * virtual_oss device refuses a client whose buffer is shorter
	     * than its own block, so with 8 ms audiod couldn't record from
	     * a headset's /dev/dsp.btN.
	     */
	    "-b", "16", "-s", "16ms", "-P", cur_out, "-R", cur_in,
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

/* ---- headsets: switching to one, and its microphone ---- */

/*
 * A headset that wasn't there at the last scan, with AutoSwitchAudio on,
 * becomes the output; one we switched to that has gone is forgotten.
 */
static void
note_headsets(void)
{
	char now[MAX_HEADSETS][32];
	int i, j, n = 0;
	bool found = false;

	for (i = 0; i < ndevs && n < MAX_HEADSETS; i++) {
		if (strncmp(devs[i].ident, "dsp.bt", 6) != 0)
			continue;
		strlcpy(now[n++], devs[i].ident, sizeof(now[0]));
		if (strcmp(devs[i].ident, auto_node) == 0)
			found = true;
		for (j = 0; j < nseen_bt; j++)
			if (strcmp(seen_bt[j], devs[i].ident) == 0)
				break;
		if (j == nseen_bt && autoswitch) {
			xlog("%s (%s) connected: switching to it",
			    devs[i].name, devs[i].ident);
			strlcpy(auto_node, devs[i].ident, sizeof(auto_node));
			found = true;
		}
	}
	if (auto_node[0] != '\0' && !found) {
		xlog("%s went away", auto_node);
		auto_node[0] = '\0';
	}
	memcpy(seen_bt, now, sizeof(now));
	nseen_bt = n;
}

static const struct device *
find_by_ident(const char *ident)
{
	int i;

	for (i = 0; i < ndevs; i++)
		if (strcmp(devs[i].ident, ident) == 0)
			return (&devs[i]);
	return (NULL);
}

static void
bt_route(const char *addr, const char *route)
{
	char *argv[] = { "/usr/sbin/bluetooth", "audio", (char *)addr,
	    (char *)route, NULL };

	if (run_wait(argv) != 0)
		xlog("bluetooth audio %s %s failed", addr, route);
}

/*
 * The headset's microphone works over HFP only: ask for it while the
 * headset is the input, and give A2DP back when it no longer is.
 */
static void
headset_mic(const struct device *in)
{
	const struct headset *h;
	bool want = in != NULL && strncmp(in->ident, "dsp.bt", 6) == 0;

	if (hfp_node[0] != '\0' && (!want || strcmp(in->ident,
	    hfp_node) != 0)) {
		if ((h = headset_for(hfp_node)) != NULL && h->hfp) {
			xlog("%s is no longer the input: back to A2DP",
			    hfp_node);
			bt_route(hfp_addr, "a2dp");
		}
		hfp_node[0] = hfp_addr[0] = '\0';
	}
	if (want && hfp_node[0] == '\0' &&
	    (h = headset_for(in->ident)) != NULL) {
		strlcpy(hfp_node, h->node, sizeof(hfp_node));
		strlcpy(hfp_addr, h->addr, sizeof(hfp_addr));
		if (!h->hfp) {
			xlog("%s is the input: opening its microphone (HFP)",
			    h->node);
			bt_route(h->addr, "hfp");
		}
	}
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

	read_headsets();
	ndevs = scan_devices(devs, MAX_DEVICES);
	note_connected();
	note_headsets();
	o = auto_node[0] != '\0' ? find_by_ident(auto_node) : NULL;
	if (o == NULL)
		o = pick(want_out, true);
	i = pick(want_in, false);
	headset_mic(i);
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
		    auto_node[0] != '\0' ? " [headset]" :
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
	int i;

	stopping = true;
	if (mixer_pid > 0) {
		kill(mixer_pid, SIGTERM);	/* gives /dev/dsp back */
		/*
		 * A mixer retrying a device that hangs (a headset's going
		 * away) can sit out SIGTERM: two seconds, then SIGKILL.
		 */
		for (i = 0; i < 20 && waitpid(mixer_pid, NULL, WNOHANG) == 0;
		    i++)
			usleep(100000);
		if (i == 20) {
			kill(mixer_pid, SIGKILL);
			waitpid(mixer_pid, NULL, 0);
		}
	}
	unlink(STATE_PATH);
	exit(0);
}

/* ---- change notifications (nextbsd/nextbsd#1122) ---- */

static IONotificationPortRef	io_port;

/* Take the objects out of a notification's iterator; true if there were any. */
static bool
drain(io_iterator_t it)
{
	io_object_t o;
	bool any = false;

	while ((o = IOIteratorNext(it)) != IO_OBJECT_NULL) {
		IOObjectRelease(o);
		any = true;
	}
	return (any);
}

/* A pcm device attached or detached. */
static void
pcm_changed(void *refcon, io_iterator_t it)
{
	if (drain(it))
		resolve_and_apply((const char *)refcon);
}

/*
 * A display came or went on this framebuffer: an HDMI output's
 * dev.pcm.N.connected follows it.
 */
static void
fb_message(void *refcon, io_service_t svc, uint32_t type, void *arg)
{
	io_object_t *note = refcon;

	(void)svc;
	(void)arg;
	if (type == kIOMessageServicePropertyChange) {
		resolve_and_apply("display");
	} else if (type == kIOMessageServiceIsTerminated) {
		IOObjectRelease(*note);
		free(note);
	}
}

/* A framebuffer appeared: follow its hotplug. */
static void
fb_matched(void *refcon, io_iterator_t it)
{
	io_service_t svc;

	(void)refcon;
	while ((svc = IOIteratorNext(it)) != IO_OBJECT_NULL) {
		io_object_t *note = calloc(1, sizeof(*note));

		if (note != NULL && IOServiceAddInterestNotification(io_port,
		    svc, kIOGeneralInterest, fb_message, note, note) !=
		    KERN_SUCCESS) {
			free(note);
		}
		IOObjectRelease(svc);
	}
}

/*
 * Ask IOKit for pcm arrivals and departures and for display hotplug, on
 * the main queue with everything else. Each call consumes its matching
 * dictionary; the arming iterators are ours to drain and release. What is
 * there already was read by the start-up resolve_and_apply().
 */
static void
watch_devices(void)
{
	io_iterator_t it;

	io_port = IONotificationPortCreate(kIOMainPortDefault);
	if (io_port == NULL) {
		xlog("IONotificationPortCreate failed; devices that come and "
		    "go later will not be noticed");
		return;
	}
	IONotificationPortSetDispatchQueue(io_port, dispatch_get_main_queue());
	if (IOServiceAddMatchingNotification(io_port,
	    kIOFirstMatchNotification, IOServiceMatching(PCM_CLASS),
	    pcm_changed, (void *)"device added", &it) == KERN_SUCCESS) {
		(void)drain(it);
		IOObjectRelease(it);
	} else {
		xlog("no IOKit notification for %s arrivals", PCM_CLASS);
	}
	if (IOServiceAddMatchingNotification(io_port,
	    kIOTerminatedNotification, IOServiceMatching(PCM_CLASS),
	    pcm_changed, (void *)"device removed", &it) == KERN_SUCCESS) {
		(void)drain(it);
		IOObjectRelease(it);
	} else {
		xlog("no IOKit notification for %s departures", PCM_CLASS);
	}
	if (IOServiceAddMatchingNotification(io_port,
	    kIOFirstMatchNotification, IOServiceMatching(FB_CLASS),
	    fb_matched, NULL, &it) == KERN_SUCCESS) {
		fb_matched(NULL, it);
		IOObjectRelease(it);
	}
}

static int	headset_tries;
static bool	headset_retry_pending;

/* Does every active headset in the store have its mixer in /dev/sndstat? */
static bool
headsets_present(void)
{
	int i;

	for (i = 0; i < nheads; i++)
		if (find_by_ident(heads[i].node) == NULL)
			return (false);
	return (true);
}

/* Look again, briefly, for a headset mixer the store named first. */
static void
headset_retry(void)
{
	headset_retry_pending = false;
	resolve_and_apply("headsets");
	if (headsets_present() || ++headset_tries >= HEADSET_RETRIES)
		return;
	headset_retry_pending = true;
	dispatch_after(dispatch_time(DISPATCH_TIME_NOW,
	    (int64_t)HEADSET_RETRY_MS * 1000000), dispatch_get_main_queue(),
	    ^{ headset_retry(); });
}

static void
headsets_changed(SCDynamicStoreRef store, CFArrayRef changed, void *info)
{
	(void)store;
	(void)changed;
	(void)info;
	headset_tries = 0;
	/* A look already scheduled will see this change too. */
	if (!headset_retry_pending)
		headset_retry();
}

/* bluetoothd's headsets and AutoSwitchAudio, by SCDynamicStore notification. */
static void
watch_headsets(void)
{
	SCDynamicStoreRef store;
	CFStringRef key[1], pat[1];
	CFArrayRef keys, pats;

	store = SCDynamicStoreCreate(NULL, CFSTR("audiod-watch"),
	    headsets_changed, NULL);
	if (store == NULL) {
		xlog("no configd session; Bluetooth headsets that come and go "
		    "later will not be noticed");
		return;
	}
	key[0] = CFSTR("State:/Bluetooth");
	pat[0] = CFSTR("State:/Bluetooth/Device/.*");
	keys = CFArrayCreate(NULL, (const void **)key, 1,
	    &kCFTypeArrayCallBacks);
	pats = CFArrayCreate(NULL, (const void **)pat, 1,
	    &kCFTypeArrayCallBacks);
	if (keys == NULL || pats == NULL ||
	    !SCDynamicStoreSetNotificationKeys(store, keys, pats) ||
	    !SCDynamicStoreSetDispatchQueue(store, dispatch_get_main_queue()))
		xlog("cannot watch State:/Bluetooth");
	if (keys != NULL)
		CFRelease(keys);
	if (pats != NULL)
		CFRelease(pats);
}

int
main(void)
{
	dispatch_source_t sig;
	int token;

	signal(SIGTERM, SIG_IGN);
	signal(SIGPIPE, SIG_IGN);
	boot_unit = builtin_unit();
	xlog("starting; the built-in device is pcm%d", boot_unit);

	read_prefs();
	resolve_and_apply("start");

	notify_register_dispatch(PREFS_NOTIFY, &token,
	    dispatch_get_main_queue(), ^(int t) {
		char was[sizeof(want_out)];

		(void)t;
		strlcpy(was, want_out, sizeof(was));
		read_prefs();
		if (strcmp(was, want_out) != 0)
			auto_node[0] = '\0';	/* an output was chosen */
		resolve_and_apply("preferences");
	});
	watch_devices();
	watch_headsets();
	sig = dispatch_source_create(DISPATCH_SOURCE_TYPE_SIGNAL, SIGTERM, 0,
	    dispatch_get_main_queue());
	dispatch_source_set_event_handler(sig, ^{ on_term(); });
	dispatch_resume(sig);
	dispatch_main();
}
