/*
 * Copyright (C) 2026 Joseph Maloney
 * SPDX-License-Identifier: BSD-2-Clause
 */

/*
 * serverd: org.nextbsd.serverd, the part of Server.app that has to be
 * there when the network changes.
 *
 * It waits for configd and does nothing else until configd tells it
 * something changed:
 *
 *   State:/Network/Interface/<if>/Link   a wired port's link came up:
 *                                        serveradmin jail linkup
 *   State:/Network/Interface/<if>/IPv4   a wired port's address changed:
 *                                        serveradmin crashdumps refresh
 *
 * serveradmin does the work, as it does for Server.app and in Terminal.
 * jail linkup starts the jails set to start the first time each boot and
 * after that only puts the port back into bridge0; it never stops or
 * restarts a running jail. crashdumps refresh does nothing unless this
 * computer sends its crash dumps somewhere.
 *
 * After the first jail linkup that worked, a link coming up again only
 * matters if an interface went away meanwhile (the kernel drops a port
 * that detaches from bridge0), so a cable going in and out, or a link
 * flapping, runs nothing.
 *
 * There is no polling and no timer. One serveradmin runs at a time;
 * changes that come in while it runs are folded into one more run after
 * it. Its memory is a configd session and a few flags, whatever happens.
 *
 * It runs only where there are jails or crash dumps are sent somewhere:
 * serveradmin loads and unloads org.nextbsd.serverd to match.
 *
 * At shutdown launchd sends SIGTERM: serverd lets a running serveradmin
 * finish, stops the jails with serveradmin jail stop --all and exits.
 *
 * configd restarts: the session goes with it, so serverd exits and
 * launchd's KeepAlive starts it again, as ipconfigd and
 * PreferencesMonitor do. The first read after subscribing catches up.
 */

#include <sys/types.h>
#include <sys/socket.h>
#include <sys/wait.h>

#include <net/if.h>
#include <net/if_dl.h>
#include <net/if_types.h>

#include <CoreFoundation/CoreFoundation.h>
#include <SystemConfiguration/SystemConfiguration.h>
#include <SystemConfiguration/SCPrivate.h>
#include <dispatch/dispatch.h>

#include <errno.h>
#include <ifaddrs.h>
#include <signal.h>
#include <spawn.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sysexits.h>
#include <time.h>
#include <unistd.h>

#define	SERVERADMIN	"/usr/sbin/serveradmin"
#define	ID		"org.nextbsd.serverd"
#define	PREFIX		"State:/Network/Interface/"
#define	LINK_PATTERN	PREFIX "[^/]+/Link"
#define	IPV4_PATTERN	PREFIX "[^/]+/IPv4"

extern char **environ;

static dispatch_queue_t	g_queue;
static SCDynamicStoreRef g_store;
static pid_t		g_child = -1;	/* the serveradmin that's running */
static const char	*g_what;	/* and what it's doing, for the log */
static bool		g_want_jails;	/* a wired link came up */
static bool		g_linked;	/* jail linkup has worked once */
static bool		g_departed;	/* an interface went away since */
static bool		g_want_dumps;	/* a wired address changed */
static bool		g_stopping;

static void	run_next(void);

static void
xlog(const char *fmt, ...)
{
	char when[32];
	time_t now = time(NULL);
	va_list ap;

	strftime(when, sizeof(when), "%Y-%m-%d %H:%M:%S", localtime(&now));
	fprintf(stderr, "%s serverd: ", when);
	va_start(ap, fmt);
	vfprintf(stderr, fmt, ap);
	va_end(ap);
	fputc('\n', stderr);
}

/*
 * A physical Ethernet port: the interfaces serveradmin would choose for
 * bridge0 (status.c skip_if), so not the jails' own epairs (sj...).
 */
static bool
wired(const char *ifn)
{
	static const char *const virt[] = {
		"lo", "bridge", "epair", "e0a_", "e0b_", "sj", "wlan", "tap",
		"tun", "pflog", "pfsync", "enc", "gif", "gre", "vlan", "lagg",
		NULL
	};
	struct ifaddrs *ifa, *i;
	bool ether = false;

	for (int k = 0; virt[k] != NULL; k++)
		if (strncmp(ifn, virt[k], strlen(virt[k])) == 0)
			return (false);
	if (getifaddrs(&ifa) == -1)
		return (false);
	for (i = ifa; i != NULL; i = i->ifa_next) {
		struct sockaddr_dl *sdl = (struct sockaddr_dl *)i->ifa_addr;

		if (sdl != NULL && sdl->sdl_family == AF_LINK &&
		    strcmp(i->ifa_name, ifn) == 0) {
			ether = sdl->sdl_type == IFT_ETHER;
			break;
		}
	}
	freeifaddrs(ifa);
	return (ether);
}

/* "State:/Network/Interface/re0/Link" -> "re0" and "Link". */
static bool
split_key(CFStringRef key, char *ifn, size_t ilen, char *entity, size_t elen)
{
	char k[256], *slash;

	if (!CFStringGetCString(key, k, sizeof(k), kCFStringEncodingUTF8) ||
	    strncmp(k, PREFIX, strlen(PREFIX)) != 0)
		return (false);
	strlcpy(ifn, k + strlen(PREFIX), ilen);
	if ((slash = strchr(ifn, '/')) == NULL)
		return (false);
	*slash = '\0';
	strlcpy(entity, k + strlen(PREFIX) + (slash - ifn) + 1, elen);
	return (true);
}

static bool
link_active(CFStringRef key)
{
	CFDictionaryRef d = SCDynamicStoreCopyValue(g_store, key);
	CFBooleanRef a;
	bool up = false;

	if (d == NULL)
		return (false);
	if (CFGetTypeID(d) == CFDictionaryGetTypeID() &&
	    (a = CFDictionaryGetValue(d, kSCPropNetLinkActive)) != NULL &&
	    CFGetTypeID(a) == CFBooleanGetTypeID())
		up = CFBooleanGetValue(a);
	CFRelease(d);
	return (up);
}

static bool
has_value(CFStringRef key)
{
	CFPropertyListRef v = SCDynamicStoreCopyValue(g_store, key);

	if (v == NULL)
		return (false);
	CFRelease(v);
	return (true);
}

static void
consider(CFArrayRef keys)
{
	CFIndex n = keys != NULL ? CFArrayGetCount(keys) : 0;

	for (CFIndex i = 0; i < n; i++) {
		CFStringRef key = CFArrayGetValueAtIndex(keys, i);
		char ifn[IFNAMSIZ + 1], entity[64];

		if (!split_key(key, ifn, sizeof(ifn), entity, sizeof(entity)))
			continue;
		/* Gone: it can't be looked up any more, so take any. */
		if (strcmp(entity, "Link") == 0 && !has_value(key)) {
			g_departed = true;
			continue;
		}
		if (!wired(ifn))
			continue;
		if (strcmp(entity, "Link") == 0 && link_active(key)) {
			if (g_linked && !g_departed)
				continue;
			if (!g_want_jails)
				xlog("%s: link up", ifn);
			g_want_jails = true;
			g_departed = false;
		} else if (strcmp(entity, "IPv4") == 0 && has_value(key)) {
			if (!g_want_dumps)
				xlog("%s: address changed", ifn);
			g_want_dumps = true;
		}
	}
}

static void
changed(SCDynamicStoreRef store, CFArrayRef keys, void *info)
{
	(void)store;
	(void)info;
	consider(keys);
	run_next();
}

/* Run serveradmin without waiting for it: SIGCHLD says when it's done. */
static bool g_running_jails;

static void
run(const char *what, const char *const argv[])
{
	int e;

	g_what = what;
	e = posix_spawn(&g_child, SERVERADMIN, NULL, NULL, (char **)argv,
	    environ);
	if (e != 0) {
		xlog("%s: can't run serveradmin: %s", what, strerror(e));
		g_child = -1;
	}
}

static void
run_next(void)
{
	if (g_child != -1 || g_stopping)
		return;
	if (g_want_jails) {
		const char *a[] = { "serveradmin", "jail", "linkup", NULL };

		g_want_jails = false;
		g_running_jails = true;
		run("jails", a);
	} else if (g_want_dumps) {
		const char *a[] = { "serveradmin", "crashdumps", "refresh", NULL };

		g_want_dumps = false;
		run("crash dumps", a);
	}
	if (g_child == -1 && (g_want_jails || g_want_dumps))
		run_next();
}

static void
stop_jails_and_exit(void)
{
	const char *a[] = { "serveradmin", "jail", "stop", "--all", NULL };
	pid_t pid;
	int st;

	xlog("stopping the jails");
	if (posix_spawn(&pid, SERVERADMIN, NULL, NULL, (char **)a,
	    environ) == 0)
		while (waitpid(pid, &st, 0) == -1 && errno == EINTR)
			;
	exit(0);
}

static void
child_exited(void)
{
	int st;

	if (g_child == -1 || waitpid(g_child, &st, WNOHANG) != g_child)
		return;
	if (WIFEXITED(st) && WEXITSTATUS(st) == 0) {
		if (g_running_jails)
			g_linked = true;
	} else if (WIFEXITED(st) && WEXITSTATUS(st) == EX_TEMPFAIL)
		xlog("%s: waiting for a connected Ethernet port", g_what);
	else
		xlog("%s: serveradmin failed (status %d)", g_what,
		    WIFEXITED(st) ? WEXITSTATUS(st) : -WTERMSIG(st));
	g_child = -1;
	g_running_jails = false;
	if (g_stopping)
		stop_jails_and_exit();
	run_next();
}

static void
terminate(void)
{
	g_stopping = true;
	if (g_child == -1)
		stop_jails_and_exit();
	/* else child_exited() finishes once serveradmin is done. */
}

static void
configd_gone(SCDynamicStoreRef store, void *info)
{
	(void)store;
	(void)info;
	xlog("configd went away; launchd will start serverd again");
	exit(1);
}

static dispatch_source_t
on_signal(int sig, void (*fn)(void))
{
	dispatch_source_t src;

	src = dispatch_source_create(DISPATCH_SOURCE_TYPE_SIGNAL, sig, 0,
	    g_queue);
	dispatch_source_set_event_handler(src, ^{ fn(); });
	dispatch_resume(src);
	return (src);
}

int
main(void)
{
	CFStringRef pats[2] = { CFSTR(LINK_PATTERN), CFSTR(IPV4_PATTERN) };
	CFArrayRef patterns;

	setvbuf(stderr, NULL, _IOLBF, 0);
	setvbuf(stdout, NULL, _IOLBF, 0);

	/* Before the sources, so the default actions can't race them. A
	 * SIGCHLD left at SIG_DFL is still reported to the source; SIG_IGN
	 * would reap the child before waitpid() sees it. */
	(void)signal(SIGTERM, SIG_IGN);
	(void)signal(SIGCHLD, SIG_DFL);

	g_queue = dispatch_queue_create(ID, NULL);
	(void)on_signal(SIGTERM, terminate);
	(void)on_signal(SIGCHLD, child_exited);

	/* configd's Mach service is registered by launchd before any job
	 * starts, so this waits for configd rather than failing. */
	g_store = SCDynamicStoreCreate(NULL, CFSTR(ID), changed, NULL);
	if (g_store == NULL) {
		xlog("no configd session: %s", SCErrorString(SCError()));
		return (1);
	}
	(void)_SCDynamicStoreSetServerDeathCallBack(g_store, configd_gone);

	patterns = CFArrayCreate(NULL, (const void **)pats, 2,
	    &kCFTypeArrayCallBacks);
	if (!SCDynamicStoreSetNotificationKeys(g_store, NULL, patterns) ||
	    !SCDynamicStoreSetDispatchQueue(g_store, g_queue)) {
		xlog("can't watch the network: %s", SCErrorString(SCError()));
		return (1);
	}
	CFRelease(patterns);

	/* A link that was up before we subscribed sends no change. */
	dispatch_async(g_queue, ^{
		CFArrayRef keys;

		xlog("started");
		if ((keys = SCDynamicStoreCopyKeyList(g_store,
		    CFSTR(LINK_PATTERN))) != NULL) {
			consider(keys);
			CFRelease(keys);
		}
		if ((keys = SCDynamicStoreCopyKeyList(g_store,
		    CFSTR(IPV4_PATTERN))) != NULL) {
			consider(keys);
			CFRelease(keys);
		}
		run_next();
	});

	dispatch_main();
}
