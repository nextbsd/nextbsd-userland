/*
 * mDNSConfigStore.c — Apple-shape SCDynamicStore subscriber for
 * mDNSResponder. freebsd-launchd-mach iter K issue #62.
 *
 * BACKGROUND
 *
 * Apple's mDNSResponder reacts to network state changes via SCDS
 * notifications (PosixDaemon.c's interface walk on real macOS calls
 * out through SystemConfiguration on every kSCEntNetIPv4 / HostNames
 * change). On the open-source POSIX build, the routing-socket watcher
 * in mDNSPosix.c is the fallback when SCDS isn't available.
 *
 * Our build has SCDS via libSystemConfiguration + configd, so the
 * Apple-shape path is available. This file subscribes:
 *
 *   - pattern State:/Network/Service/.+/IPv4 — fires when ipconfigd
 *     publishes IPv4 for any interface (boot-time interface arrival
 *     under DHCP), or removes it on lease loss. mDNSResponder should
 *     re-walk its interface list, open / close mDNS sockets for the
 *     newly-bound / newly-gone interfaces.
 *
 *   - key Setup:/Network/HostNames — fires when prefs_monitor (in
 *     hostnamed) republishes it after an SCPrefs ComputerName change;
 *     mDNSResponder re-adopts the new LocalHostName and re-announces its
 *     Bonjour records under it. (Through iter 4 this watched
 *     State:/Network/HostNames, which nothing ever writes, so the
 *     recompute was dormant; iter 5 / #156 repoints it at the Setup:
 *     key that prefs_monitor actually writes.)
 *
 *   - key Setup:/System — the ComputerName, which is the default name of
 *     Bonjour services. A ComputerName change with an explicit
 *     LocalHostName touches only this key. Darwin watches it too
 *     (mDNSMacOSX.c NetworkChangedKey_Computername).
 *
 *   - key State:/Network/Global/IPv4 — fires when ipconfigd selects a
 *     new primary service / interface. mDNSResponder should re-pick
 *     its default-route interface for unicast DNS-SD fallback.
 *
 *   - patterns State:/Network/Interface/[^/]+/{IPv4,IPv6,AirPort} —
 *     the per-interface address keys configd's link monitor publishes
 *     from RTM_NEWADDR / RTM_DELADDR (config_link_monitor.c, #338), plus
 *     the AirPort entity. This is the set Darwin's mDNSResponder watches
 *     (mDNSMacOSX.c WatchForNetworkChanges); any change re-walks the
 *     interface list (#343).
 *
 * iter 1: registered the subscriptions and logged every callback,
 * plus the HostNames -> mDNS_SetFQDN re-announce path (Recompute
 * below). It proved the Apple-shape wire-up under our
 * libSystemConfiguration, on the same dispatch infrastructure
 * mDNSResponder already uses for AF_UNIX client requests, without
 * changing the existing routing-socket fallback path. The CI markers
 * MDNS-BOOT-OK / MDNS-ENGINE-OK / MDNS-DNSSD-OK keep working unchanged.
 *
 * iter 4 (this commit): wires the Global/IPv4 and Service/.+/IPv4
 * subscriptions into the actual interface-list re-walk. When ipconfigd
 * publishes (DHCP bind) or removes (lease loss) a service's IPv4, the
 * SCDS callback now re-walks mDNSResponder's interface list and
 * re-announces Bonjour records by calling
 * mDNSPlatformPosixRefreshInterfaceList — the same heavyweight
 * ClearInterfaceList + SetupInterfaceList the routing-socket watcher
 * (InterfaceChangeCallback in mDNSPosix.c) already drives. Both
 * triggers firing in parallel stays fine — the interface walk is
 * idempotent.
 *
 * iter 5 (#156): Bonjour conflict-rename feedback. Two changes. (1) The
 * HostNames watch moves from State: to Setup:/Network/HostNames (the key
 * prefs_monitor actually writes), so a ComputerName/LocalHostName change
 * re-probes the new dot-local name. (2) When mDNSCore's conflict-rename
 * (mDNS_HostNameCallback -> IncrementLabelSuffix) bumps m->hostlabel to
 * "<name>-2", PosixDaemon.c's mDNS_StatusCallback calls
 * mDNSConfigStorePublishResolvedHostName(), which writes the resolved
 * label to State:/Network/HostNames. hostnamed's observer watches that
 * State: key and persists the resolved name to SCPreferences. Setup: =
 * desired, State: = actual-after-conflict — Apple's split. Because mDNS
 * no longer watches State:, the write-back cannot re-trigger our own
 * recompute, and a g_desired_host guard keeps a later recompute from
 * clobbering the conflict suffix back to the un-suffixed desired name.
 *
 * THREADING. The mDNS core runs single-threaded on the daemon's MAIN
 * thread (PosixDaemon.c's mDNSPosixRunEventLoopOnce select loop). The
 * Posix mDNSPlatformLock/Unlock are no-ops — there is no real mutex —
 * so the only safe way to mutate core state is from the main thread.
 * Our SCDS callback, by contrast, runs on g_queue (a dedicated
 * dispatch queue). Calling mDNSPlatformPosixRefreshInterfaceList
 * straight from g_queue would tear down and rebuild the very socket
 * set the select loop is iterating, racing it. So we use a self-pipe:
 * the SCDS path (on g_queue) writes one wake byte to g_wake_wr; the
 * read end g_wake_rd is registered in the mDNS event loop via
 * mDNSPosixAddFDToEventLoop, so mDNSConfigStoreWake runs on the MAIN
 * thread, drains the pipe, and does the refresh there — matching where
 * InterfaceChangeCallback already runs (no mDNS_Lock).
 *
 * The hostname path uses the same pipe (#433). mDNS_SetFQDN and
 * mDNS_ConfigChanged both change core state, and the latter calls back
 * into uds_daemon to re-register services, so they run on the main thread
 * as well. The SCDS callback sets a bit in g_wake_reasons saying what to
 * do and writes the wake byte. It does no configd IPC of its own, so every
 * use of g_store now happens on the main thread.
 *
 * A live rename (#433). On any watched key the main thread rereads both
 * names, as Darwin's mDNSMacOSXNetworkChanged does through
 * UpdateInterfaceList. If either desired name changed it runs mDNS_SetFQDN
 * (moves <name>.local) and mDNS_ConfigChanged (udsserver_handle_configchange
 * re-registers services that use the default name). mDNS_SetFQDN sends no
 * goodbye for the old address records, and neither does Darwin: mDNSCore's
 * mDNS_Deregister_internal only starts goodbyes for shared records, and
 * those records are unique. Peers keep the old name until its TTL expires.
 *
 * The notify_register_dispatch("com.apple.system.hostname") hook the
 * plan describes is intentionally deferred until the libnotify
 * mig_get_special_reply_port hole is resolved (see task #39 Path B
 * memory + the same workaround skipping notify_register_dispatch in
 * hostnamed's vendored set-hostname.c).
 *
 * #343: watches the Interface/.+/{IPv4,IPv6,AirPort} keys above, and
 * ports Darwin's TENTATIVE guard (mDNSMacOSXNetworkChanged): when the
 * main thread is about to re-walk and any IPv6 address is still
 * IN6_IFF_TENTATIVE (DAD in progress), it reschedules the re-walk half a
 * second later instead of binding to an address that is not usable yet.
 * The retry is a one-shot dispatch_after_f on g_queue that posts another
 * wake byte, so the re-walk itself still happens on the main thread.
 * Unlike Darwin the wait is capped (TENTATIVE_WAIT_MAX): an address
 * whose DAD the kernel has not started (interface not running) can stay
 * TENTATIVE indefinitely, and that must not hold off every refresh.
 *
 * The routing-socket watcher in mDNSPosix.c remains as a parallel
 * trigger for interface state; the SCDS callback is now an additional,
 * Apple-shape trigger that fires off the same SystemConfiguration
 * publishes ipconfigd already emits. Both signals firing in parallel
 * is fine — the interface walk is idempotent.
 */

#include <sys/types.h>
#include <sys/ioctl.h>
#include <sys/socket.h>

#include <net/if.h>
#include <netinet/in.h>
#include <netinet6/in6_var.h>

#include <CoreFoundation/CoreFoundation.h>
#include <SystemConfiguration/SCDynamicStore.h>
#include <SystemConfiguration/SCSchemaDefinitions.h>
#include <dispatch/dispatch.h>
#include <errno.h>
#include <fcntl.h>
#include <ifaddrs.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

/* mDNSResponder core API for the re-announce path. */
#include "mDNSEmbeddedAPI.h"		/* mDNS, mDNS_SetFQDN, domainlabel */
#include "DNSCommon.h"			/* mDNS_Lock / mDNS_Unlock macros */
#include "mDNSPosix.h"			/* mDNSPlatformPosixRefreshInterfaceList,
					 * mDNSPosixAddFDToEventLoop — the
					 * mDNS-core event-loop FD registration */

/* PosixDaemon.c's global mDNS instance — the SCDS callback drives
 * a re-announce on it whenever Setup:/Network/HostNames or
 * Setup:/System/ComputerName changes. */
extern mDNS mDNSStorage;

/* Forward decl. mDNSResponder's logger; defined in mDNSDebug.c via
 * the LogMsg macro. We use plain fprintf(stderr) here to avoid pulling
 * the mDNS log macro chain through the SCDS subscriber. */

/* Singleton state — the daemon has exactly one SCDS subscriber. */
static SCDynamicStoreRef	g_store;
static dispatch_queue_t		g_queue;

/* Self-pipe used to hop work from the SCDS dispatch queue (g_queue) onto
 * the mDNS-core MAIN thread. The SCDS callback sets its reasons in
 * g_wake_reasons and writes one wake byte to g_wake_wr; mDNSConfigStoreWake,
 * registered on the mDNS event loop's read set, runs on the main thread,
 * drains the pipe, and does the work there. See the THREADING note at the
 * top of the file. -1 = not yet created. */
static int	g_wake_rd = -1;
static int	g_wake_wr = -1;

/* Why the main thread was woken. Reasons are kept apart from the wake byte
 * so that a full pipe can never lose one. */
#define WAKE_INTERFACES		0x1	/* re-walk the interface list */
#define WAKE_HOSTNAME		0x2	/* reread the names */
static unsigned int	g_wake_reasons;

/* TENTATIVE-IPv6 deferral state (#343). Darwin's mDNSMacOSXNetworkChanged
 * reschedules itself SetNetworkChanged(mDNSPlatformOneSecond / 2) while
 * any IPv6 address is TENTATIVE; TENTATIVE_RETRY_MS is that half second.
 * g_retry_pending is set (main thread) when a retry is queued and cleared
 * (g_queue) when it fires, so a burst of deferred wakes queues only one.
 * g_tentative_since is the main-thread tick the current deferral started
 * (0 = not deferring); after TENTATIVE_WAIT_MAX seconds we re-walk anyway. */
#define TENTATIVE_RETRY_MS	500
#define TENTATIVE_WAIT_MAX	10
static int	g_retry_pending;
static mDNSs32	g_tentative_since;

/* Cached Setup:/Network/HostNames and Setup:/System key strings (UTF-8).
 * Used to tell a name change from an interface change when classifying a
 * changed key in the SCDS callback. Empty if they couldn't be cached. */
static char	g_hostnames_key[256];
static char	g_computername_key[256];

/* Conflict-rename write-back state (#156). g_desired_host is the last
 * LocalHostName we adopted from Setup: (the user/prefs "desired" name);
 * mDNSConfigStoreRecompute compares against THIS, not m->hostlabel, so a
 * conflict-incremented hostlabel ("foo-2") is not clobbered back to "foo"
 * on the next unrelated recompute. Seeded in mDNSConfigStoreInit from the
 * boot hostlabel mDNS_Init adopted via gethostname(3). g_published_host is
 * the last resolved label we wrote to State:/Network/HostNames, making the
 * StatusCallback publisher idempotent (it fires on every successful
 * registration, not just hostname ones).
 *
 * g_desired_nice does for the ComputerName what g_desired_host does for the
 * LocalHostName, and is Darwin's m->p->usernicelabel. uds_daemon bumps
 * m->nicelabel to "foo (2)" when a default-named service conflicts, so
 * comparing against m->nicelabel would undo that on the next recompute and
 * mDNS_ConfigChanged would re-register into the same conflict (#433). All
 * three are used on the main thread only. */
static domainlabel	g_desired_host;
static domainlabel	g_desired_nice;
static domainlabel	g_published_host;

static const char *
key_kind(CFStringRef key)
{
	static char buf[256];

	if (key == NULL)
		return ("<NULL>");
	buf[0] = '\0';
	(void)CFStringGetCString(key, buf, sizeof(buf),
	    kCFStringEncodingUTF8);
	return (buf);
}

/* Read Setup:/Network/HostNames/LocalHostName into *out, returning
 * TRUE on success. The fallback chain is SCDS → gethostname(3). */
static Boolean
read_local_hostname(SCDynamicStoreRef store, char *out, size_t outsz)
{
	CFStringRef key;
	CFDictionaryRef dict;
	Boolean ok = FALSE;

	if (store == NULL || out == NULL || outsz == 0)
		return (FALSE);

	key = SCDynamicStoreKeyCreateHostNames(NULL);
	if (key != NULL) {
		dict = SCDynamicStoreCopyValue(store, key);
		CFRelease(key);
		if (dict != NULL) {
			CFStringRef name;

			if (CFGetTypeID(dict) == CFDictionaryGetTypeID()) {
				name = CFDictionaryGetValue(dict,
				    kSCPropNetLocalHostName);
				if (name != NULL &&
				    CFGetTypeID(name) == CFStringGetTypeID() &&
				    CFStringGetCString(name, out, outsz,
				    kCFStringEncodingUTF8) &&
				    out[0] != '\0')
					ok = TRUE;
			}
			CFRelease(dict);
		}
	}
	if (!ok) {
		/* Fallback: kernel hostname (launchd PID-1 set this to the
		 * synth value at early-init; later hostnamed refines it). */
		if (gethostname(out, outsz) == 0 && out[0] != '\0') {
			char *dot = strchr(out, '.');
			if (dot != NULL) *dot = '\0';
			ok = TRUE;
		}
	}
	return (ok);
}

/* Read Setup:/System/ComputerName, falling back to LocalHostName. */
static Boolean
read_computer_name(SCDynamicStoreRef store, char *out, size_t outsz)
{
	CFStringRef key;
	CFDictionaryRef dict;
	Boolean ok = FALSE;

	if (store == NULL || out == NULL || outsz == 0)
		return (FALSE);
	key = SCDynamicStoreKeyCreateComputerName(NULL);
	if (key != NULL) {
		dict = SCDynamicStoreCopyValue(store, key);
		CFRelease(key);
		if (dict != NULL) {
			CFStringRef name;
			if (CFGetTypeID(dict) == CFDictionaryGetTypeID()) {
				name = CFDictionaryGetValue(dict,
				    kSCPropSystemComputerName);
				if (name != NULL &&
				    CFGetTypeID(name) == CFStringGetTypeID() &&
				    CFStringGetCString(name, out, outsz,
				    kCFStringEncodingUTF8) &&
				    out[0] != '\0')
					ok = TRUE;
			}
			CFRelease(dict);
		}
	}
	if (!ok)
		return (read_local_hostname(store, out, outsz));
	return (ok);
}

/* Populate a domainlabel from a C string, mirroring mDNSPosix.c:969
 * GetUserSpecifiedRFC1034ComputerName (truncate at first dot, cap
 * at MAX_DOMAIN_LABEL). */
static void
fill_domainlabel(domainlabel *label, const char *s)
{
	int len = 0;

	label->c[0] = 0;
	if (s == NULL || s[0] == '\0')
		return;
	while (len < MAX_DOMAIN_LABEL && s[len] != '\0' && s[len] != '.') {
		label->c[len + 1] = (mDNSu8)s[len];
		len++;
	}
	label->c[0] = (mDNSu8)len;
}

/* Remove State:/Network/HostNames. hostname_observer reconciles that key
 * into ComputerName every time hostnamed starts, so a conflict-resolved name
 * left over from before a rename would otherwise override the rename. Fails
 * harmlessly with kSCStatusNoKey in the usual case where there is none. */
static void
remove_state_local_hostname(SCDynamicStoreRef store)
{
	CFStringRef key;

	if (store == NULL)
		return;
	key = SCDynamicStoreKeyCreateNetworkGlobalEntity(NULL,
	    kSCDynamicStoreDomainState, CFSTR("HostNames"));
	if (key == NULL)
		return;
	(void)SCDynamicStoreRemoveValue(store, key);
	CFRelease(key);
}

/* Reread the desired names and apply a change. Runs on the MAIN thread
 * (mDNSConfigStoreWake), and does nothing unless a desired name changed.
 *
 * The label compare and assignment happen under mDNS_Lock, but
 * mDNS_SetFQDN() and mDNS_ConfigChanged() are called AFTER mDNS_Unlock():
 * both end up taking the lock (mDNS_ConfigChanged through uds_daemon), so
 * calling them while already holding it is a double-lock. The core detects
 * it and logs
 *
 *   Lock failure: Lock, last lock holder still holds the lock -
 *     caller: mDNS_SetFQDN, last successful lock holder:
 *     mDNSConfigStoreRecompute
 *
 * and then leaves the daemon in a state where it keeps servicing the
 * network but stops accepting client connections — every client gets
 * -65563 kDNSServiceErr_ServiceNotRunning until the daemon restarts. */
static void
mDNSConfigStoreRecompute(void)
{
	mDNS *const m = &mDNSStorage;
	char host_cstr[MAX_DOMAIN_LABEL + 1] = "";
	char nice_cstr[MAX_DOMAIN_LABEL + 1] = "";
	domainlabel new_host, new_nice;
	Boolean host_changed = FALSE;
	Boolean nice_changed = FALSE;

	if (!read_local_hostname(g_store, host_cstr, sizeof(host_cstr)))
		return;
	if (!read_computer_name(g_store, nice_cstr, sizeof(nice_cstr)))
		(void)strncpy(nice_cstr, host_cstr, sizeof(nice_cstr) - 1);

	fill_domainlabel(&new_host, host_cstr);
	fill_domainlabel(&new_nice, nice_cstr);

	if (new_host.c[0] == 0)
		return;	/* read succeeded but empty label — skip */

	mDNS_Lock(m);
	/* Compare the new desired name against g_desired_host (the last
	 * desired name we applied), NOT against m->hostlabel. After a
	 * conflict-rename m->hostlabel is "foo-2" while the desired name is
	 * still "foo"; comparing against m->hostlabel would reset it to "foo"
	 * and re-trigger the same conflict forever. We only re-adopt + re-probe
	 * when the DESIRED name actually changes (#156). */
	if (!SameDomainLabelCS(g_desired_host.c, new_host.c)) {
		g_desired_host = new_host;
		m->hostlabel = new_host;
		host_changed = TRUE;
	}
	/* Likewise the desired ComputerName, not m->nicelabel: see
	 * g_desired_nice. */
	if (!SameDomainLabelCS(g_desired_nice.c, new_nice.c)) {
		g_desired_nice = new_nice;
		m->nicelabel = new_nice;
		nice_changed = TRUE;
	}
	mDNS_Unlock(m);

	if (!host_changed && !nice_changed)
		return;

	/* The conflict-resolved name belongs to the old desired name. */
	if (host_changed) {
		g_published_host.c[0] = 0;
		remove_state_local_hostname(g_store);
	}

	/* Outside the lock — both end up taking it. */
	(void)fprintf(stderr, "mDNSResponder mDNSConfigStore: "
	    "hostname change -> hostlabel='%s' nicelabel='%s' — "
	    "calling mDNS_SetFQDN + mDNS_ConfigChanged\n",
	    host_cstr, nice_cstr);
	(void)fflush(stderr);
	mDNS_SetFQDN(m);
	mDNS_ConfigChanged(m);
}

/* Convert a domainlabel (length-prefixed, label->c[0] = length) to a
 * NUL-terminated C string. */
static void
label_to_cstr(const domainlabel *label, char *out, size_t outsz)
{
	size_t n = label->c[0];

	if (outsz == 0)
		return;
	if (n > outsz - 1)
		n = outsz - 1;
	(void)memcpy(out, &label->c[1], n);
	out[n] = '\0';
}

/* Write the conflict-resolved LocalHostName to State:/Network/HostNames.
 * Apple's Setup:/State: split: Setup: carries the user/prefs DESIRED name
 * (owned by prefs_monitor); State: carries the ACTUAL name now in use after
 * mDNSResponder's conflict-rename. hostnamed's observer watches the State:
 * key and persists the resolved name back to SCPreferences (#156). */
static void
write_state_local_hostname(SCDynamicStoreRef store, const char *label)
{
	CFStringRef key, val;
	CFMutableDictionaryRef dict;

	if (store == NULL)
		return;
	key = SCDynamicStoreKeyCreateNetworkGlobalEntity(NULL,
	    kSCDynamicStoreDomainState, CFSTR("HostNames"));
	if (key == NULL)
		return;
	val = CFStringCreateWithCString(NULL, label, kCFStringEncodingUTF8);
	dict = CFDictionaryCreateMutable(NULL, 0,
	    &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
	if (val != NULL && dict != NULL) {
		CFDictionarySetValue(dict, kSCPropNetLocalHostName, val);
		if (!SCDynamicStoreSetValue(store, key, dict))
			(void)fprintf(stderr, "mDNSResponder mDNSConfigStore: "
			    "SetValue(State:/Network/HostNames) failed\n");
	}
	if (dict != NULL) CFRelease(dict);
	if (val != NULL) CFRelease(val);
	CFRelease(key);
}

/* Publish mDNSResponder's conflict-resolved dot-local host name to the
 * SCDynamicStore so hostnamed can persist it (#156). Called from
 * PosixDaemon.c's mDNS_StatusCallback on every successful registration
 * (mStatus_NoError); the guards below make it a no-op unless a real
 * conflict-rename produced a hostlabel that differs from the desired name
 * AND we have not already published that exact label.
 *
 * Runs on the mDNS-core MAIN thread (the StatusCallback caller). The only
 * shared object it touches is g_store via SCDynamicStoreSetValue — a
 * synchronous configd IPC independent of g_store's notification dispatch
 * queue, so it is safe from this thread. */
mDNSexport void
mDNSConfigStorePublishResolvedHostName(void)
{
	mDNS *const m = &mDNSStorage;
	char cur[MAX_DOMAIN_LABEL + 1];

	if (g_store == NULL || m->hostlabel.c[0] == 0)
		return;
	/* No conflict-rename: hostlabel still equals the desired name we
	 * adopted from Setup: (seeded from the boot hostlabel). Nothing to do. */
	if (SameDomainLabelCS(m->hostlabel.c, g_desired_host.c))
		return;
	/* Already published this exact resolved label — idempotent across the
	 * many NoError callbacks a single rename produces. */
	if (SameDomainLabelCS(m->hostlabel.c, g_published_host.c))
		return;
	g_published_host = m->hostlabel;
	label_to_cstr(&m->hostlabel, cur, sizeof(cur));
	write_state_local_hostname(g_store, cur);
	(void)fprintf(stderr, "mDNSResponder MDNS-RENAME-PUBLISHED: "
	    "conflict-resolved LocalHostName='%s' -> State:/Network/HostNames "
	    "(desired differed; hostnamed will persist)\n", cur);
	(void)fflush(stderr);
}

/* Post work from the SCDS dispatch queue to the mDNS-core main thread: set
 * the reasons, then write one wake byte to the self-pipe. Runs on g_queue.
 * Coalescing happens naturally on the read side: the main thread drains
 * every queued byte and takes every reason at once. EINTR is retried;
 * EAGAIN (pipe already full of pending wakes) is benign — a wake is already
 * pending and the reasons are already set, so dropping this byte loses
 * nothing. */
static void
mDNSConfigStorePostWake(unsigned int reasons)
{
	const char byte = 'w';
	ssize_t n;

	if (g_wake_wr < 0)
		return;
	(void)__atomic_fetch_or(&g_wake_reasons, reasons, __ATOMIC_RELEASE);
	do {
		n = write(g_wake_wr, &byte, 1);
	} while (n < 0 && errno == EINTR);
	if (n < 0 && errno != EAGAIN && errno != EWOULDBLOCK)
		(void)fprintf(stderr, "mDNSResponder mDNSConfigStore: "
		    "wake-pipe write failed: %s\n", strerror(errno));
}

/* Deferred-retry handler (#343). Runs on g_queue TENTATIVE_RETRY_MS after
 * mDNSConfigStoreWake found a TENTATIVE address; posts a fresh wake so the
 * main thread re-checks and, once DAD is done, re-walks. */
static void
mDNSConfigStoreTentativeRetry(void *context)
{
	(void)context;
	__atomic_store_n(&g_retry_pending, 0, __ATOMIC_RELEASE);
	mDNSConfigStorePostWake(WAKE_INTERFACES);
}

/* TRUE if any IPv6 address on the system is still IN6_IFF_TENTATIVE —
 * Darwin's mDNSMacOSXNetworkChanged check. It tests TENTATIVE, not
 * IN6_IFF_NOTREADY: a TENTATIVE address will shortly become ready, a
 * DUPLICATED one may never. The socket and the getifaddrs list are both
 * released before returning. */
static Boolean
mDNSConfigStoreIPv6Tentative(char *ifname, size_t ifnamesz)
{
	struct ifaddrs *list, *p;
	struct in6_ifreq ifr6;
	Boolean tentative = FALSE;
	int s;

	s = socket(AF_INET6, SOCK_DGRAM, 0);
	if (s < 0)
		return (FALSE);
	if (getifaddrs(&list) != 0) {
		(void)close(s);
		return (FALSE);
	}
	for (p = list; p != NULL; p = p->ifa_next) {
		if (p->ifa_addr == NULL || p->ifa_addr->sa_family != AF_INET6)
			continue;
		(void)memset(&ifr6, 0, sizeof(ifr6));
		(void)strlcpy(ifr6.ifr_name, p->ifa_name,
		    sizeof(ifr6.ifr_name));
		ifr6.ifr_addr = *(struct sockaddr_in6 *)(void *)p->ifa_addr;
		if (ioctl(s, SIOCGIFAFLAG_IN6, &ifr6) == 0 &&
		    (ifr6.ifr_ifru.ifru_flags6 & IN6_IFF_TENTATIVE) != 0) {
			(void)strlcpy(ifname, p->ifa_name, ifnamesz);
			tentative = TRUE;
			break;
		}
	}
	freeifaddrs(list);
	(void)close(s);
	return (tentative);
}

/* mDNS event-loop read callback for the self-pipe read end. Runs on the
 * MAIN thread (mDNSPosixRunEventLoopOnce's select loop), so it may
 * mutate mDNS-core state directly. Drains every queued wake byte, applies
 * any name change, then re-walks the interface list once if asked to —
 * matching InterfaceChangeCallback in mDNSPosix.c, which also calls
 * RefreshInterfaceList from the event loop without mDNS_Lock (the Posix
 * lock is a no-op).
 *
 * Before re-walking, Darwin's TENTATIVE guard (#343): while any IPv6
 * address is still in DAD, queue one retry TENTATIVE_RETRY_MS out and
 * return without refreshing, for at most TENTATIVE_WAIT_MAX seconds. */
static void
mDNSConfigStoreWake(int fd, void *context)
{
	char drain[64];
	char ifname[IFNAMSIZ];
	ssize_t n;
	mDNSs32 now;
	unsigned int reasons;

	(void)context;

	/* Drain the pipe — coalesce a burst of wakes into one refresh. Take
	 * the reasons after draining: a reason set after this point comes
	 * with a byte that wakes us again. */
	do {
		n = read(fd, drain, sizeof(drain));
	} while (n > 0 || (n < 0 && errno == EINTR));
	reasons = __atomic_exchange_n(&g_wake_reasons, 0, __ATOMIC_ACQUIRE);

	/* A rename must not wait for DAD, so it goes before the guard below. */
	if ((reasons & WAKE_HOSTNAME) != 0)
		mDNSConfigStoreRecompute();
	if ((reasons & WAKE_INTERFACES) == 0)
		return;

	now = mDNSPlatformRawTime();
	if (now == 0)
		now = 1;	/* 0 means "not deferring" */
	if (mDNSConfigStoreIPv6Tentative(ifname, sizeof(ifname)) &&
	    (g_tentative_since == 0 || now - g_tentative_since <
	    TENTATIVE_WAIT_MAX * mDNSPlatformOneSecond)) {
		if (g_tentative_since == 0) {
			g_tentative_since = now;
			(void)fprintf(stderr, "mDNSResponder mDNSConfigStore: "
			    "IPv6 address on %s TENTATIVE, deferring interface "
			    "re-walk\n", ifname);
			(void)fflush(stderr);
		}
		if (!__atomic_exchange_n(&g_retry_pending, 1,
		    __ATOMIC_ACQ_REL))
			dispatch_after_f(dispatch_time(DISPATCH_TIME_NOW,
			    (int64_t)TENTATIVE_RETRY_MS * NSEC_PER_MSEC),
			    g_queue, NULL, mDNSConfigStoreTentativeRetry);
		return;
	}
	g_tentative_since = 0;

	(void)fprintf(stderr, "mDNSResponder mDNSConfigStore: "
	    "MDNS-IFWATCH-OK: interface/service address change -> "
	    "re-walking interface list (RefreshInterfaceList)\n");
	(void)fflush(stderr);

	(void)mDNSPlatformPosixRefreshInterfaceList(&mDNSStorage);
}

/* SCDS callback — every registered key + pattern routes here. Runs on
 * g_queue, so it only logs the change(s) and wakes the main thread: always
 * to reread the names, and also to re-walk the interface list when an
 * interface / service address key changed.
 *
 * The names are reread on every key, as on Darwin, where every watched key
 * goes through SetNetworkChanged to mDNSMacOSXNetworkChanged and
 * UpdateInterfaceList rereads both labels. The reread is idempotent: the
 * desired-name guards make it a no-op unless a desired name changed. */
static void
mDNSConfigStoreCallback(SCDynamicStoreRef store, CFArrayRef changedKeys,
    void *info)
{
	CFIndex i, count;
	Boolean interface_changed = FALSE;

	(void)store;
	(void)info;
	if (changedKeys == NULL)
		return;
	count = CFArrayGetCount(changedKeys);
	for (i = 0; i < count; i++) {
		CFStringRef key = CFArrayGetValueAtIndex(changedKeys, i);
		const char *kk = key_kind(key);

		(void)fprintf(stderr, "mDNSResponder mDNSConfigStore: "
		    "key changed -> %s\n", kk);

		/* Anything that is not one of the name keys is an interface /
		 * service address change (State:/Network/Global/IPv4, the
		 * State:/Network/Service/.+/IPv4 pattern, or one of the
		 * State:/Network/Interface/.+/{IPv4,IPv6,AirPort} patterns) and
		 * drives the interface re-walk. The names are reread
		 * unconditionally below, so no separate hostname flag is kept. */
		if (!(g_hostnames_key[0] != '\0' &&
		    strcmp(kk, g_hostnames_key) == 0) &&
		    !(g_computername_key[0] != '\0' &&
		    strcmp(kk, g_computername_key) == 0))
			interface_changed = TRUE;
	}
	(void)fflush(stderr);

	mDNSConfigStorePostWake(WAKE_HOSTNAME |
	    (interface_changed ? WAKE_INTERFACES : 0));
}

/* Build the watch lists per SCDynamicStoreSetNotificationKeys's
 * contract — `keys` is exact-match, `patterns` carries the kSCCompAnyRegex
 * placeholder ("[^/]+") substituted into a service-UUID-shaped path. */
static Boolean
mDNSConfigStoreSubscribe(SCDynamicStoreRef store)
{
	CFMutableArrayRef	keys;
	CFMutableArrayRef	patterns;
	CFStringRef		key;
	Boolean			ok;

	keys = CFArrayCreateMutable(NULL, 0, &kCFTypeArrayCallBacks);
	patterns = CFArrayCreateMutable(NULL, 0, &kCFTypeArrayCallBacks);
	if (keys == NULL || patterns == NULL) {
		if (keys != NULL) CFRelease(keys);
		if (patterns != NULL) CFRelease(patterns);
		return (FALSE);
	}

	/* Setup:/Network/HostNames — the DESIRED Bonjour LocalHostName,
	 * written by prefs_monitor and read by read_local_hostname. Watching
	 * this (not the State: key, which nothing writes) is what makes a
	 * ComputerName/LocalHostName change re-probe the new dot-local name
	 * (#156). Cache its string form so the callback can tell the hostname
	 * path from the interface path (see g_hostnames_key). */
	key = SCDynamicStoreKeyCreateHostNames(NULL);
	if (key != NULL) {
		(void)CFStringGetCString(key, g_hostnames_key,
		    sizeof(g_hostnames_key), kCFStringEncodingUTF8);
		CFArrayAppendValue(keys, key);
		CFRelease(key);
	}

	/* Setup:/System — the ComputerName, read by read_computer_name. */
	key = SCDynamicStoreKeyCreateComputerName(NULL);
	if (key != NULL) {
		(void)CFStringGetCString(key, g_computername_key,
		    sizeof(g_computername_key), kCFStringEncodingUTF8);
		CFArrayAppendValue(keys, key);
		CFRelease(key);
	}

	/* State:/Network/Global/IPv4 — primary service / interface. */
	key = SCDynamicStoreKeyCreateNetworkGlobalEntity(NULL,
	    kSCDynamicStoreDomainState, kSCEntNetIPv4);
	if (key != NULL) {
		CFArrayAppendValue(keys, key);
		CFRelease(key);
	}

	/* Pattern State:/Network/Service/[^/]+/IPv4 — per-interface
	 * IPv4 publish on DHCP bind / lease loss. */
	key = SCDynamicStoreKeyCreateNetworkServiceEntity(NULL,
	    kSCDynamicStoreDomainState, kSCCompAnyRegex, kSCEntNetIPv4);
	if (key != NULL) {
		CFArrayAppendValue(patterns, key);
		CFRelease(key);
	}

	/* Patterns State:/Network/Interface/[^/]+/{IPv4,IPv6,AirPort} — the
	 * per-interface keys Darwin's WatchForNetworkChanges watches. configd's
	 * link monitor publishes IPv4 / IPv6 on every address add / remove
	 * (#338); AirPort is a literal pattern, as on Darwin, since there is no
	 * kSCEntNetAirPort here. */
	key = SCDynamicStoreKeyCreateNetworkInterfaceEntity(NULL,
	    kSCDynamicStoreDomainState, kSCCompAnyRegex, kSCEntNetIPv4);
	if (key != NULL) {
		CFArrayAppendValue(patterns, key);
		CFRelease(key);
	}
	key = SCDynamicStoreKeyCreateNetworkInterfaceEntity(NULL,
	    kSCDynamicStoreDomainState, kSCCompAnyRegex, kSCEntNetIPv6);
	if (key != NULL) {
		CFArrayAppendValue(patterns, key);
		CFRelease(key);
	}
	CFArrayAppendValue(patterns,
	    CFSTR("State:/Network/Interface/[^/]+/AirPort"));

	ok = SCDynamicStoreSetNotificationKeys(store, keys, patterns);
	CFRelease(keys);
	CFRelease(patterns);
	return (ok);
}

/* Mark a descriptor non-blocking + close-on-exec. We want the write end
 * non-blocking so a wake from g_queue can never stall the dispatch
 * queue, and both ends close-on-exec so they don't leak into children.
 * Returns TRUE on success. */
static Boolean
set_nonblock_cloexec(int fd)
{
	int fl;

	fl = fcntl(fd, F_GETFL, 0);
	if (fl < 0 || fcntl(fd, F_SETFL, fl | O_NONBLOCK) < 0)
		return (FALSE);
	fl = fcntl(fd, F_GETFD, 0);
	if (fl < 0 || fcntl(fd, F_SETFD, fl | FD_CLOEXEC) < 0)
		return (FALSE);
	return (TRUE);
}

/* Create the cross-thread wake pipe and register its read end on the
 * mDNS event loop so mDNSConfigStoreWake fires on the main thread. On
 * any failure we tear the pipe back down and return FALSE; the caller
 * treats that as non-fatal (interface refresh then relies solely on the
 * routing-socket watcher, exactly as before iter 4). */
static Boolean
mDNSConfigStoreSetupWakePipe(void)
{
	int fds[2];

	if (pipe(fds) != 0) {
		(void)fprintf(stderr, "mDNSResponder mDNSConfigStore: "
		    "wake-pipe pipe() failed: %s\n", strerror(errno));
		return (FALSE);
	}
	if (!set_nonblock_cloexec(fds[0]) || !set_nonblock_cloexec(fds[1])) {
		(void)fprintf(stderr, "mDNSResponder mDNSConfigStore: "
		    "wake-pipe fcntl() failed: %s\n", strerror(errno));
		(void)close(fds[0]);
		(void)close(fds[1]);
		return (FALSE);
	}
	g_wake_rd = fds[0];
	g_wake_wr = fds[1];

	if (mDNSPosixAddFDToEventLoop(g_wake_rd, mDNSConfigStoreWake, NULL)
	    != mStatus_NoError) {
		(void)fprintf(stderr, "mDNSResponder mDNSConfigStore: "
		    "mDNSPosixAddFDToEventLoop(wake) failed\n");
		(void)close(g_wake_rd);
		(void)close(g_wake_wr);
		g_wake_rd = -1;
		g_wake_wr = -1;
		return (FALSE);
	}
	return (TRUE);
}

/* Entry point called from PosixDaemon.c main() AFTER mDNS_Init has
 * returned successfully — we want the daemon engine up before we
 * start dispatching SCDS callbacks. Failure is non-fatal: the
 * routing-socket watcher in mDNSPosix.c continues to drive interface
 * state. Returns 0 on success, non-zero on failure. */
int
mDNSConfigStoreInit(void)
{
	SCDynamicStoreContext	ctx = {0, NULL, NULL, NULL, NULL};

	/* Seed the desired-name guard with the boot hostlabel mDNS_Init just
	 * adopted from gethostname(3) (PosixDaemon.c calls us right after
	 * mDNS_Init, before the event loop concludes the first probe). The
	 * conflict-rename publisher compares m->hostlabel against this, so it
	 * fires only when a real rename changes the name — never for the
	 * un-conflicted boot name. */
	g_desired_host = mDNSStorage.hostlabel;
	g_desired_nice = mDNSStorage.nicelabel;

	g_queue = dispatch_queue_create("com.apple.mDNSResponder.scds",
	    NULL);
	if (g_queue == NULL) {
		(void)fprintf(stderr, "mDNSResponder mDNSConfigStore: "
		    "dispatch_queue_create failed\n");
		return (-1);
	}

	/* Cross-thread wake pipe for the name and interface work. Set up BEFORE
	 * the SCDS dispatch queue starts delivering callbacks, so the read
	 * end is already on the main-thread event loop the first time the
	 * callback writes to it. Non-fatal on failure: the routing-socket
	 * watcher in mDNSPosix.c still drives interface changes, and the
	 * write side guards on g_wake_wr < 0. A rename then waits for the
	 * next restart. */
	if (!mDNSConfigStoreSetupWakePipe())
		(void)fprintf(stderr, "mDNSResponder mDNSConfigStore: "
		    "wake pipe unavailable — interface refresh falls back to "
		    "the routing-socket watcher only, and live renames are "
		    "not applied\n");

	g_store = SCDynamicStoreCreate(NULL,
	    CFSTR("com.apple.mDNSResponder.config"),
	    mDNSConfigStoreCallback, &ctx);
	if (g_store == NULL) {
		(void)fprintf(stderr, "mDNSResponder mDNSConfigStore: "
		    "SCDynamicStoreCreate failed (configd not up?)\n");
		return (-1);
	}

	/* mDNSCore seeds nicelabel from gethostname(3), and the callback only
	 * runs on a change: without this read, a restarted daemon announces
	 * the host name where the computer name belongs. Before the dispatch
	 * queue starts, so nothing else touches the labels yet. */
	{
		char nice_cstr[MAX_DOMAIN_LABEL + 1];

		if (read_computer_name(g_store, nice_cstr, sizeof(nice_cstr))) {
			fill_domainlabel(&g_desired_nice, nice_cstr);
			mDNSStorage.nicelabel = g_desired_nice;
		}
	}

	if (!mDNSConfigStoreSubscribe(g_store)) {
		(void)fprintf(stderr, "mDNSResponder mDNSConfigStore: "
		    "SCDynamicStoreSetNotificationKeys failed\n");
		CFRelease(g_store);
		g_store = NULL;
		return (-1);
	}

	if (!SCDynamicStoreSetDispatchQueue(g_store, g_queue)) {
		(void)fprintf(stderr, "mDNSResponder mDNSConfigStore: "
		    "SCDynamicStoreSetDispatchQueue failed\n");
		CFRelease(g_store);
		g_store = NULL;
		return (-1);
	}

	(void)fprintf(stderr, "mDNSResponder MDNS-SCDS-OK: SCDynamicStore "
	    "subscriber up (HostNames + Global/IPv4 + Service/.+/IPv4 + "
	    "Interface/.+/{IPv4,IPv6,AirPort})%s\n",
	    g_wake_wr >= 0 ? "; iter-4 interface watcher armed" : "");
	(void)fflush(stderr);
	return (0);
}
