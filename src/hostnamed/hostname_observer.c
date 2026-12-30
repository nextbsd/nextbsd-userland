/*
 * hostname_observer.c — Bonjour conflict-rename feedback for hostnamed.
 * freebsd-launchd-mach iter 5, issue #156.
 *
 * THE LOOP THIS CLOSES
 *
 * mDNSResponder owns the dot-local host name on the link. When it probes
 * <name>.local and finds a collision, mDNSCore's conflict-rename
 * (mDNS_HostNameCallback -> IncrementLabelSuffix) bumps the label to
 * "<name>-2", "<name>-3", ... Through iter 4 that resolved name lived only
 * in mDNSResponder's memory; nothing persisted it, so the next boot would
 * collide again. (Apple's PosixDaemon.c left exactly this as an empty stub
 * with a comment: "On Mac OS X we store the current dot-local mDNS host
 * name in the SCPreferences store.")
 *
 * iter 5 fills that stub: mDNSResponder now writes the resolved label to
 * State:/Network/HostNames (the SCDynamicStore "actual name in use"
 * surface - see src/mDNSResponder/mDNSPosix/mDNSConfigStore.c
 * mDNSConfigStorePublishResolvedHostName). This observer subscribes to that
 * State: key and has the kernel hostname follow it:
 *
 *   mDNS conflict -> State:/Network/HostNames = "foo-2"
 *     -> [this observer] prefs_monitor republishes Setup:/System HostName
 *        = "foo-2" for set-hostname.c, and sethostname("foo-2")
 *   desired name changes -> mDNSResponder removes the State: key
 *     -> [this observer] everything follows the preferences again.
 *
 * Nothing is saved: as on Darwin, a clash never touches the ComputerName a
 * person chose, and a saved suffix could not be told from a chosen name once
 * the other machine is gone. Bonjour suffixes again on the next boot if the
 * clash is still there.
 *
 * NO-LOOP. We watch only State:/Network/HostNames. prefs_monitor writes
 * Setup: (not State:), and mDNSResponder leaves its own hostlabel alone as
 * long as the desired name in Setup: does not change.
 */

#include <SystemConfiguration/SCDynamicStore.h>
#include <SystemConfiguration/SCSchemaDefinitions.h>

#include <CoreFoundation/CoreFoundation.h>

#include <SystemConfiguration/SCPrivate.h>

#include <dispatch/dispatch.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>		/* sethostname */

/* hostnamed.c's logger. */
extern void	xlog(const char *fmt, ...);

/* prefs_monitor.c: publish the preferences' names again; the host name they
 * ask for, NULL when they hold none. */
extern CFStringRef	prefs_monitor_republish(void);

CFStringRef	hostname_observer_copy_resolved_name(SCDynamicStoreRef store);

/* Internal state — singleton per process. */
struct observer_state {
	SCDynamicStoreRef	store;
	dispatch_queue_t	queue;
};
static struct observer_state g_state;

/* Read the conflict-resolved LocalHostName from State:/Network/HostNames —
 * the key mDNSResponder writes after a Bonjour conflict-rename. NULL if the
 * key/value is absent (the common case: no conflict has occurred). Caller
 * releases. */
CFStringRef
hostname_observer_copy_resolved_name(SCDynamicStoreRef store)
{
	CFStringRef key, name = NULL;
	CFDictionaryRef dict;

	if (store == NULL)
		return (NULL);
	key = SCDynamicStoreKeyCreateNetworkGlobalEntity(NULL,
	    kSCDynamicStoreDomainState, CFSTR("HostNames"));
	if (key == NULL)
		return (NULL);
	dict = (CFDictionaryRef)SCDynamicStoreCopyValue(store, key);
	CFRelease(key);
	if (dict == NULL)
		return (NULL);
	if (CFGetTypeID(dict) == CFDictionaryGetTypeID()) {
		CFStringRef v = CFDictionaryGetValue(dict,
		    kSCPropNetLocalHostName);
		if (v != NULL && CFGetTypeID(v) == CFStringGetTypeID() &&
		    CFStringGetLength(v) > 0)
			name = CFStringCreateCopy(NULL, v);
	}
	CFRelease(dict);
	return (name);
}

/* Core action: have the kernel hostname follow the resolved name appearing
 * or going away. Shared by the initial startup check and the SCDS change
 * callback. */
static void
reconcile(SCDynamicStoreRef store)
{
	CFStringRef resolved, name;
	char buf[256];

	resolved = hostname_observer_copy_resolved_name(store);
	name = prefs_monitor_republish();
	/* With no chosen name the suffixed default is all there is. */
	if (name == NULL && resolved != NULL) {
		name = CFRetain(resolved);
	}
	/* set-hostname.c does not learn of every Setup: change from our
	 * configd, so the kernel is set here as well. */
	if (name != NULL && CFStringGetCString(name, buf, sizeof(buf),
	    kCFStringEncodingUTF8) && buf[0] != '\0') {
		if (sethostname(buf, (int)strlen(buf)) != 0) {
			xlog("hostname_observer: sethostname('%s') failed", buf);
		} else if (resolved != NULL) {
			xlog("hostname_observer: Bonjour renamed this host; "
			    "kernel hostname '%s', preferences untouched", buf);
		}
	}
	if (name != NULL) {
		CFRelease(name);
	}
	if (resolved != NULL) {
		CFRelease(resolved);
	}
}

/* SCDS callback: State:/Network/HostNames changed (mDNSResponder published
 * a conflict-resolved name, or removed it). */
static void
observer_cb(SCDynamicStoreRef store, CFArrayRef changedKeys, void *info)
{
	(void)changedKeys;
	(void)info;
	reconcile(store);
}

/* configd went away (#603), and with it Setup:/System and
 * Setup:/Network/HostNames, which prefs_monitor publishes at startup. On
 * Darwin a restarted configd loads the plugins that publish them again;
 * here launchd's KeepAlive relaunches hostnamed. Detected on this session
 * because the other one that has a notification port is the vendored
 * set-hostname.c's, which stays as Apple wrote it. */
static void
configd_gone(SCDynamicStoreRef store, void *info)
{
	(void)store;
	(void)info;
	xlog("hostname_observer: configd went away; exiting so that launchd "
	    "relaunches us");
	exit(0);
}

/* Entry: open SCDS, subscribe to State:/Network/HostNames on the supplied
 * dispatch queue, do an initial reconcile (covers a conflict already
 * published before we started). Returns 0 on success; non-zero on a
 * failure that prevents observation. The caller (hostnamed's main) keeps
 * `queue` alive for the daemon's lifetime. */
int
hostname_observer_start(dispatch_queue_t queue)
{
	CFMutableArrayRef keys;
	CFStringRef key;
	SCDynamicStoreContext sctx = {0, &g_state, NULL, NULL, NULL};

	memset(&g_state, 0, sizeof(g_state));
	g_state.queue = queue;
	g_state.store = SCDynamicStoreCreate(NULL,
	    CFSTR("com.apple.hostnamed.observer"), observer_cb, &sctx);
	if (g_state.store == NULL) {
		xlog("hostname_observer: SCDynamicStoreCreate failed");
		return (-1);
	}

	key = SCDynamicStoreKeyCreateNetworkGlobalEntity(NULL,
	    kSCDynamicStoreDomainState, CFSTR("HostNames"));
	if (key == NULL) {
		xlog("hostname_observer: key create failed");
		return (-1);
	}
	keys = CFArrayCreateMutable(NULL, 0, &kCFTypeArrayCallBacks);
	if (keys == NULL) {
		CFRelease(key);
		return (-1);
	}
	CFArrayAppendValue(keys, key);
	CFRelease(key);

	if (!SCDynamicStoreSetNotificationKeys(g_state.store, keys, NULL)) {
		xlog("hostname_observer: SetNotificationKeys failed");
		CFRelease(keys);
		return (-1);
	}
	CFRelease(keys);

	(void)_SCDynamicStoreSetServerDeathCallBack(g_state.store, configd_gone);

	if (!SCDynamicStoreSetDispatchQueue(g_state.store, queue)) {
		xlog("hostname_observer: SetDispatchQueue failed");
		return (-1);
	}

	/* Initial reconcile: mDNSResponder may have published a resolved
	 * name before this observer subscribed. */
	reconcile(g_state.store);

	xlog("hostname_observer: watching State:/Network/HostNames for "
	    "Bonjour conflict-rename feedback (#156)");
	return (0);
}
