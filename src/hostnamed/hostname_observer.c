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
 * surface — see src/mDNSResponder/mDNSPosix/mDNSConfigStore.c
 * mDNSConfigStorePublishResolvedHostName). This observer subscribes to that
 * State: key and, on a resolved-name change, persists it into SCPreferences
 * /System/System ComputerName, when one is already set, commits and
 * applies - the same write the
 * hostnameprefset CI fixture performs. prefs_monitor's SCPrefs callback then republishes
 * Setup:/System + Setup:/Network/HostNames, and the vendored set-hostname.c
 * decision engine sets the kernel hostname. Convergence:
 *
 *   mDNS conflict -> State:/Network/HostNames = "foo-2"
 *     -> [this observer] SCPrefs ComputerName = "foo-2" + commit + apply
 *     -> prefs_monitor republishes Setup:/{System,Network/HostNames} = "foo-2"
 *     -> mDNSConfigStore re-adopts desired "foo-2", re-probes foo-2.local
 *        (now unique) -> no further rename -> no further State: write.
 *
 * NO-LOOP. We watch only State:/Network/HostNames. prefs_monitor writes
 * Setup: (not State:), and mDNSResponder rewrites State: only on an actual
 * conflict — which won't recur once the unique "-2" name is adopted. The
 * compare-before-write guard (resolved == current ComputerName -> skip) is
 * a belt-and-suspenders second line of defence.
 *
 * Apple-divergence note: #156 specifies persisting into ComputerName. Real
 * macOS only suffixes LocalHostName and leaves the user's ComputerName
 * untouched. Targeting ComputerName here is a deliberate choice for the
 * headless server port (ComputerName is the single name source the rest of
 * the chain keys off); flip the path string below to a LocalHostName pref
 * if Apple-exact semantics are wanted later.
 */

#include <SystemConfiguration/SCDynamicStore.h>
#include <SystemConfiguration/SCPreferences.h>
#include <SystemConfiguration/SCPreferencesGetSpecificPrivate.h>
#include <SystemConfiguration/SCPreferencesSetSpecific.h>
#include <SystemConfiguration/SCSchemaDefinitions.h>

#include <CoreFoundation/CoreFoundation.h>

#include <SystemConfiguration/SCPrivate.h>

#include <dispatch/dispatch.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>		/* sethostname */

#include "nextbsd_hostname_synth.h"

/* hostnamed.c's logger. */
extern void	xlog(const char *fmt, ...);

void	hostname_observer_forget_machine_rename(void);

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
static CFStringRef
read_state_local_hostname(SCDynamicStoreRef store)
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

/* Read the current SCPrefs ComputerName from /System/System, so we only
 * persist (and trigger the downstream republish chain) when the resolved
 * name actually differs. NULL if absent. Caller releases. */
static CFStringRef
read_prefs_computer_name(void)
{
	SCPreferencesRef prefs;
	CFStringRef path, name = NULL;
	CFDictionaryRef sysdict;

	prefs = SCPreferencesCreate(NULL,
	    CFSTR("com.apple.hostnamed.observer.read"), NULL);
	if (prefs == NULL)
		return (NULL);
	path = CFStringCreateWithCString(NULL, "/System/System",
	    kCFStringEncodingUTF8);
	if (path != NULL) {
		sysdict = SCPreferencesPathGetValue(prefs, path);
		CFRelease(path);
		if (sysdict != NULL &&
		    CFGetTypeID(sysdict) == CFDictionaryGetTypeID()) {
			CFStringRef v = CFDictionaryGetValue(sysdict,
			    CFSTR("ComputerName"));
			if (v != NULL && CFGetTypeID(v) == CFStringGetTypeID())
				name = CFStringCreateCopy(NULL, v);
		}
	}
	CFRelease(prefs);
	return (name);
}

/* Persist `name` into SCPreferences /System/System ComputerName, commit
 * and apply. Mirrors hostnameprefset.c. Returns 0 on success. The apply fires
 * prefs_monitor's SCPrefs callback, which republishes the Setup: keys the
 * set-hostname.c engine reads. */
static int
persist_computer_name(CFStringRef name)
{
	SCPreferencesRef prefs;
	CFStringRef path, key;
	CFMutableDictionaryRef dict;
	int rc = -1;

	prefs = SCPreferencesCreate(NULL,
	    CFSTR("com.apple.hostnamed.observer"), NULL);
	if (prefs == NULL) {
		xlog("hostname_observer: SCPreferencesCreate failed: %s",
		    SCErrorString(SCError()));
		return (-1);
	}
	path = CFStringCreateWithCString(NULL, "/System/System",
	    kCFStringEncodingUTF8);
	key = CFStringCreateWithCString(NULL, "ComputerName",
	    kCFStringEncodingUTF8);
	dict = CFDictionaryCreateMutable(NULL, 0,
	    &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
	if (path != NULL && key != NULL && dict != NULL) {
		CFDictionarySetValue(dict, key, name);
		if (!SCPreferencesPathSetValue(prefs, path, dict))
			xlog("hostname_observer: PathSetValue failed: %s",
			    SCErrorString(SCError()));
		else if (!SCPreferencesCommitChanges(prefs))
			xlog("hostname_observer: CommitChanges failed: %s",
			    SCErrorString(SCError()));
		else if (!SCPreferencesApplyChanges(prefs))
			xlog("hostname_observer: ApplyChanges failed: %s",
			    SCErrorString(SCError()));
		else
			rc = 0;
	}
	if (dict != NULL) CFRelease(dict);
	if (key != NULL) CFRelease(key);
	if (path != NULL) CFRelease(path);
	CFRelease(prefs);
	return (rc);
}

/*
 * Earlier versions saved the conflict rename of the last-resort name as the
 * ComputerName, which would keep such a machine "NextBSD-2" for good. A name
 * set in the settings comes with a LocalHostName; that one is left alone.
 */
void
hostname_observer_forget_machine_rename(void)
{
	SCPreferencesRef prefs;
	CFStringRef current, local;
	char buf[256];

	current = read_prefs_computer_name();
	if (current == NULL) {
		return;
	}
	if (!CFStringGetCString(current, buf, sizeof(buf),
	    kCFStringEncodingUTF8) || !nbhs_is_machine_rename(buf)) {
		CFRelease(current);
		return;
	}
	CFRelease(current);

	prefs = SCPreferencesCreate(NULL,
	    CFSTR("com.apple.hostnamed.observer.forget"), NULL);
	if (prefs == NULL) {
		xlog("hostname_observer: SCPreferencesCreate failed: %s",
		    SCErrorString(SCError()));
		return;
	}
	local = _SCPreferencesCopyLocalHostName(prefs);
	if (local != NULL) {
		CFRelease(local);
	} else if (!SCPreferencesSetComputerName(prefs, NULL,
	    kCFStringEncodingUTF8) ||
	    !SCPreferencesCommitChanges(prefs) ||
	    !SCPreferencesApplyChanges(prefs)) {
		xlog("hostname_observer: removing saved name '%s' failed: %s",
		    buf, SCErrorString(SCError()));
	} else {
		xlog("hostname_observer: removed machine-written name '%s'",
		    buf);
	}
	CFRelease(prefs);
}

/* Core action: read the resolved name from State:, and if it differs from
 * the current SCPrefs ComputerName, persist it. Shared by the initial
 * startup check and the SCDS change callback. */
static void
reconcile(SCDynamicStoreRef store)
{
	CFStringRef resolved, current;
	char rbuf[256];

	resolved = read_state_local_hostname(store);
	if (resolved == NULL)
		return;	/* no conflict-resolved name published (yet) */

	if (!CFStringGetCString(resolved, rbuf, sizeof(rbuf),
	    kCFStringEncodingUTF8))
		rbuf[0] = '\0';

	current = read_prefs_computer_name();
	if (current != NULL && CFEqual(current, resolved)) {
		/* Already persisted — nothing to do (loop guard). */
		CFRelease(current);
		CFRelease(resolved);
		return;
	}
	/*
	 * With no chosen name, saving the suffixed default would turn it into
	 * one that no later default could replace. Bonjour suffixes again on
	 * the next boot if the clash is still there.
	 */
	if (current == NULL) {
		if (rbuf[0] != '\0' &&
		    sethostname(rbuf, (int)strlen(rbuf)) != 0) {
			xlog("hostname_observer: sethostname('%s') failed", rbuf);
		}
		CFRelease(resolved);
		return;
	}
	CFRelease(current);

	if (persist_computer_name(resolved) == 0) {
		/*
		 * Persisting to SCPrefs is the durable record. Apply the resolved
		 * name to the kernel directly here as well, so it takes effect
		 * without waiting for set-hostname.c to run. set-hostname.c
		 * converges on the same value on its next run (ComputerName now
		 * equals rbuf), so this does not fight the engine.
		 */
		if (rbuf[0] != '\0' &&
		    sethostname(rbuf, (int)strlen(rbuf)) != 0)
			xlog("hostname_observer: sethostname('%s') failed", rbuf);
		xlog("hostname_observer: persisted + applied conflict-resolved "
		    "hostname '%s' (SCPrefs ComputerName + kernel)", rbuf);
	}
	CFRelease(resolved);
}

/* SCDS callback: State:/Network/HostNames changed (mDNSResponder published
 * a conflict-resolved name). Reconcile into SCPrefs. */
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

	/* Initial reconcile: if mDNSResponder already published a resolved
	 * name before this observer subscribed, persist it now. */
	reconcile(g_state.store);

	xlog("hostname_observer: watching State:/Network/HostNames for "
	    "Bonjour conflict-rename feedback (#156)");
	return (0);
}
